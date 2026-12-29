/*
 * jit_x86.c - The x86-64 code generator of the native backend (jit.h, jit_impl.h).
 *
 * Compiles one verified, optimized block, analysed by jit.c, to a host function
 *
 *     void code(uam_jit_ctx *jc);
 *
 * that leaves the cpu in exactly the state uam_interp_block would and writes the
 * block's outcome into jc->res. Every op is emitted inline except where C must run
 * anyway: memory accesses the inline data-TLB path cannot do go through execops.h,
 * sysregs and helpers through the ISA, and POPCNT on a host without it through the
 * interpreter's evaluator (ir_eval.h). test_jitdiff checks the two backends agree.
 * Only a block whose code overflows the scratch buffer runs interpreted
 * (uam_jit_compile sets UAM_JIT_INTERP).
 *
 * Host register use (System V AMD64):
 *   rbx = jc    rbp = jc->temps    r14 = jc->cpu    r15 = jc->cpu->regfile
 *   r13 = icount - jc->ic_base (cpu->icount is brought up to date before bridges and
 *         at the epilogue)
 *   r12, rsi, rdi, r8, r9, r10 = guest temporaries (register allocation, jit.c)
 *   rax, rcx, rdx, r11 = scratch
 * The fixed ones and r12 are callee-saved, so they survive bridge calls. Temporaries
 * are kept zero-extended to their width (the interpreter's invariant) in a register or,
 * when spilled, in jc->temps[]; they are dead at every block exit, so only the register
 * file, memory and icount are guest-visible state.
 * jc->ic_base is cpu->icount_stop (exit_request ? 0 : icount_deadline, set on entry and
 * zeroed by uam_cpu_request_exit) as native code last read it: on entry and after every
 * bridge, the only places it can change under a running block. So r13 is negative until
 * the block must stop, and every IMARK that may stop counts and tests in one add and an
 * untaken branch to an out-of-line stub, with nothing read from memory.
 *
 * Layout of a compiled block: prologue | body | epilogue | link slots. Every block
 * keeps the same frame and register assignment, so a chained jump (jit.h) goes from an
 * EXIT straight to the next block's body, skipping its prologue; the last block's
 * epilogue returns to the run loop.
 *
 * This file builds only on x86-64 (jit_a64.c is the AArch64 one).
 */
#include "jit_impl.h"

#if defined(__x86_64__)

#include <cpuid.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "uam/fp.h"
#include "uam/hot.h"
#include "vop.h"

/* ---- the compiler ------------------------------------------------------ */

/* Host registers. */
enum { RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7, R8 = 8, R9 = 9,
       R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15 };

/* Registers that hold temps (register allocation, jit.c), r12 first: it is
 * callee-saved, so its value survives bridge calls; the others are saved around a call
 * while they hold a value still needed after it. rax, rcx, rdx and r11 stay scratch:
 * templates compute in rax, shifts count in cl, mul/div use rdx, and the memory fast
 * paths use rdx (address) and r11 (store value). */
#define RA_POOL_MAX 6
static const int ra_regs[RA_POOL_MAX] = { R12, RSI, RDI, R8, R9, R10 };

static void g8(uam_jit *j, uint8_t b)
{
    if (j->n < CBUF_MAX)
        j->cb[j->n] = b;
    else
        j->overflow = true;
    j->n++;
}
static void g32(uam_jit *j, uint32_t v) { for (int i = 0; i < 4; i++) g8(j, (uint8_t)(v >> (8 * i))); }
static void g64(uam_jit *j, uint64_t v) { for (int i = 0; i < 8; i++) g8(j, (uint8_t)(v >> (8 * i))); }

static void rex(uam_jit *j, int w, int r, int x, int b)
{
    if (w || r || x || b)
        g8(j, (uint8_t)(0x40 | (w << 3) | (r << 2) | (x << 1) | b));
}
static void modrm_reg(uam_jit *j, int reg, int rm) { g8(j, (uint8_t)(0xC0 | ((reg & 7) << 3) | (rm & 7))); }

static void modrm_mem(uam_jit *j, int reg, int base, int32_t disp)
{
    int b = base & 7;
    int mod = (disp == 0 && b != 5) ? 0 : (disp >= -128 && disp <= 127) ? 1 : 2;
    int sib = (b == 4);
    g8(j, (uint8_t)((mod << 6) | ((reg & 7) << 3) | (sib ? 4 : b)));
    if (sib)
        g8(j, (uint8_t)(0x20 | b));         /* scale 0, index none, base b */
    if (mod == 1)
        g8(j, (uint8_t)(int8_t)disp);
    else if (mod == 2)
        g32(j, (uint32_t)disp);
}

/* [base + index<<scale + disp]; caller emits REX (r=reg>=8, x=index>=8, b=base>=8). */
static void modrm_sib(uam_jit *j, int reg, int base, int index, int scale, int32_t disp)
{
    int b = base & 7;
    int mod = (disp == 0 && b != 5) ? 0 : (disp >= -128 && disp <= 127) ? 1 : 2;
    g8(j, (uint8_t)((mod << 6) | ((reg & 7) << 3) | 4));
    g8(j, (uint8_t)((scale << 6) | ((index & 7) << 3) | b));
    if (mod == 1)
        g8(j, (uint8_t)(int8_t)disp);
    else if (mod == 2)
        g32(j, (uint32_t)disp);
}

/* mov reg64, [base + disp] */
static void ld_mem(uam_jit *j, int reg, int base, int32_t disp)
{
    rex(j, 1, reg >= 8, 0, base >= 8);
    g8(j, 0x8B);
    modrm_mem(j, reg, base, disp);
}
/* mov [base + disp], reg64 */
static void st_mem(uam_jit *j, int reg, int base, int32_t disp)
{
    rex(j, 1, reg >= 8, 0, base >= 8);
    g8(j, 0x89);
    modrm_mem(j, reg, base, disp);
}
static void movabs(uam_jit *j, int reg, uint64_t imm)
{
    rex(j, 1, 0, 0, reg >= 8);
    g8(j, (uint8_t)(0xB8 + (reg & 7)));
    g64(j, imm);
}
static void mov_rr(uam_jit *j, int dst, int src)   /* mov dst64, src64 */
{
    rex(j, 1, src >= 8, 0, dst >= 8);
    g8(j, 0x89);
    modrm_reg(j, src, dst);
}
static void st_temp(uam_jit *j, uint32_t idx, int reg) { st_mem(j, reg, RBP, (int32_t)(8 * idx)); }

/* ---- operands ------------------------------------------------------------------- */

/* Where an IR operand lives: an immediate, a host register, or a temp's slot in
 * jc->temps (a temp not allocated a register, or spilled). */
enum { O_IMM, O_MEM, O_REG };
typedef struct opnd { int kind; uint64_t imm; int32_t disp; int reg; } opnd;

static opnd opnd_of(const uam_jit *j, const uam_block *blk, uam_ref r, unsigned w)
{
    if (uam_ref_is_imm(r))
        return (opnd){ O_IMM, blk->imm[uam_ref_index(r)] & uam_mask(w), 0, 0 };
    if (j->reg_of[r] >= 0)
        return (opnd){ O_REG, 0, 0, j->reg_of[r] };
    return (opnd){ O_MEM, 0, (int32_t)(8 * r), 0 };
}

/* mov dst32, src32 (zero-extends) */
static void mov_rr32(uam_jit *j, int dst, int src)
{
    rex(j, 0, src >= 8, 0, dst >= 8);
    g8(j, 0x89);
    modrm_reg(j, src, dst);
}

static bool fits_s32(uint64_t v) { return (int64_t)v == (int32_t)v; }
static bool fits_s8(int64_t v) { return v >= -128 && v <= 127; }

/* reg = v without touching the host flags (no xor-zeroing): the shortest of
 * mov r32,imm32 (zero-extends), mov r64,simm32 and movabs. */
static void mov_imm(uam_jit *j, int reg, uint64_t v)
{
    if (v <= 0xFFFFFFFFu) {
        rex(j, 0, 0, 0, reg >= 8);
        g8(j, (uint8_t)(0xB8 + (reg & 7)));
        g32(j, (uint32_t)v);
    } else if (fits_s32(v)) {
        rex(j, 1, 0, 0, reg >= 8);
        g8(j, 0xC7); modrm_reg(j, 0, reg);
        g32(j, (uint32_t)v);
    } else {
        movabs(j, reg, v);
    }
}

/* reg = the operand, a value of width w (temps are kept zero-extended, so a 32-bit
 * load of a narrow one is enough). */
static void load(uam_jit *j, int reg, opnd o, unsigned w)
{
    if (o.kind == O_IMM) {
        mov_imm(j, reg, o.imm);
    } else if (o.kind == O_REG) {
        if (o.reg != reg) {
            if (w <= 32) mov_rr32(j, reg, o.reg);
            else         mov_rr(j, reg, o.reg);
        }
    } else if (w <= 32) {
        rex(j, 0, reg >= 8, 0, 0);
        g8(j, 0x8B); modrm_mem(j, reg, RBP, o.disp);           /* mov r32, [rbp+d] */
    } else {
        ld_mem(j, reg, RBP, o.disp);
    }
}

static void load_operand(uam_jit *j, int reg, const uam_block *blk, uam_ref r, unsigned w)
{
    load(j, reg, opnd_of(j, blk, r, w), w);
}

/* Prefixes for an instruction at operand size os (8/16/32/64) with ModRM reg `r` and
 * rm `rm` (a register if rm_reg, else a memory base). Byte access to rsp..rdi as
 * registers needs a REX prefix. */
static void opsize(uam_jit *j, unsigned os, int r, int rm, bool rm_reg)
{
    if (os == 16)
        g8(j, 0x66);
    int w = os == 64, R = r >= 8, B = rm >= 8;
    bool byte_rex = os == 8 && ((r >= 4 && r < 8) || (rm_reg && rm >= 4 && rm < 8));
    if (w || R || B || byte_rex)
        g8(j, (uint8_t)(0x40 | (w << 3) | (R << 2) | B));
}

/* x86 group-1 ALU operations (the /digit of opcodes 0x80..0x83). */
enum { ALU_ADD = 0, ALU_OR = 1, ALU_SBB = 3, ALU_AND = 4, ALU_SUB = 5, ALU_XOR = 6, ALU_CMP = 7 };

static void alu_rr(uam_jit *j, int op, unsigned os, int dst, int src)
{
    opsize(j, os, src, dst, true);
    g8(j, (uint8_t)((op << 3) | (os == 8 ? 0 : 1)));        /* op r/m, r */
    modrm_reg(j, src, dst);
}

/* reg = reg OP operand, at operand size os. */
static void alu(uam_jit *j, int op, unsigned os, int reg, opnd o)
{
    if (o.kind == O_REG) {
        alu_rr(j, op, os, reg, o.reg);
        return;
    }
    if (o.kind == O_MEM) {
        opsize(j, os, reg, RBP, false);
        g8(j, (uint8_t)((op << 3) | (os == 8 ? 2 : 3)));    /* op r, [rbp+d] */
        modrm_mem(j, reg, RBP, o.disp);
        return;
    }
    if (os == 64 && !fits_s32(o.imm)) {
        int s = reg == RCX ? RDX : RCX;
        movabs(j, s, o.imm);
        alu_rr(j, op, os, reg, s);
        return;
    }
    opsize(j, os, 0, reg, true);
    if (os == 8) {
        g8(j, 0x80); modrm_reg(j, op, reg); g8(j, (uint8_t)o.imm);
        return;
    }
    int64_t sv = uam_sext(o.imm, os);
    if (fits_s8(sv)) {
        g8(j, 0x83); modrm_reg(j, op, reg); g8(j, (uint8_t)sv);
    } else {
        g8(j, 0x81); modrm_reg(j, op, reg);
        if (os == 16) { g8(j, (uint8_t)o.imm); g8(j, (uint8_t)(o.imm >> 8)); }
        else g32(j, (uint32_t)o.imm);
    }
}

/* reg = reg * operand (imul), at operand size 32 or 64. */
static void imul(uam_jit *j, unsigned os, int reg, opnd o)
{
    if (o.kind == O_REG) {
        opsize(j, os, reg, o.reg, true);
        g8(j, 0x0F); g8(j, 0xAF); modrm_reg(j, reg, o.reg);
    } else if (o.kind == O_MEM) {
        opsize(j, os, reg, RBP, false);
        g8(j, 0x0F); g8(j, 0xAF); modrm_mem(j, reg, RBP, o.disp);
    } else if (os == 64 && !fits_s32(o.imm)) {
        movabs(j, RCX, o.imm);
        opsize(j, os, reg, RCX, true);
        g8(j, 0x0F); g8(j, 0xAF); modrm_reg(j, reg, RCX);
    } else {
        int64_t sv = uam_sext(o.imm, os);
        opsize(j, os, reg, reg, true);
        if (fits_s8(sv)) { g8(j, 0x6B); modrm_reg(j, reg, reg); g8(j, (uint8_t)sv); }
        else { g8(j, 0x69); modrm_reg(j, reg, reg); g32(j, (uint32_t)o.imm); }
    }
}

/* Shift group (C1 /digit ib) by an immediate, at operand size os. */
enum { SH_ROR = 1, SH_SHL = 4, SH_SHR = 5, SH_SAR = 7 };
static void shift_imm(uam_jit *j, int op, unsigned os, int reg, unsigned n)
{
    opsize(j, os, 0, reg, true);
    g8(j, os == 8 ? 0xC0 : 0xC1); modrm_reg(j, op, reg); g8(j, (uint8_t)n);
}

/* The REX prefix of a 32-bit instruction with ModRM reg `r` and the register `rm`, which
 * it reads as a byte if rm_byte (sil, dil need the prefix then). */
static void rex_rb(uam_jit *j, int r, int rm, bool rm_byte)
{
    if (r >= 8 || rm >= 8 || (rm_byte && rm >= 4))
        g8(j, (uint8_t)(0x40 | ((r >= 8) << 2) | (rm >= 8)));
}
/* dst = the low `w` bits of src, zero-extended to 64 bits (w = 64: a 64-bit move). */
static void zext_rr(uam_jit *j, int dst, int src, unsigned w)
{
    switch (w) {
    case 8:  rex_rb(j, dst, src, true); g8(j, 0x0F); g8(j, 0xB6); modrm_reg(j, dst, src); break; /* movzx r32,r8 */
    case 16: rex_rb(j, dst, src, false); g8(j, 0x0F); g8(j, 0xB7); modrm_reg(j, dst, src); break; /* movzx r32,r16 */
    case 32: mov_rr32(j, dst, src); break;
    case 1:
        if (dst != src) mov_rr32(j, dst, src);
        rex_rb(j, 0, dst, false); g8(j, 0x83); modrm_reg(j, 4, dst); g8(j, 1);          /* and r32,1 */
        break;
    default:
        if (dst != src) mov_rr(j, dst, src);
        break;
    }
}
/* Zero-extend the low `w` bits of reg to 64 bits (mask to width). */
static void mask_reg(uam_jit *j, int reg, unsigned w) { zext_rr(j, reg, reg, w); }
/* Sign-extend the low `w` bits of `reg` to 64 bits. A 1-bit value is 0 or 1 (temps are
 * masked to their width), so negating it sign-extends it. */
static void sext_reg(uam_jit *j, int reg, unsigned w)
{
    const int b = reg >= 8;
    switch (w) {
    case 1:  rex(j, 1, 0, 0, b); g8(j, 0xF7); modrm_reg(j, 3, reg); break;              /* neg */
    case 8:  rex(j, 1, b, 0, b); g8(j, 0x0F); g8(j, 0xBE); modrm_reg(j, reg, reg); break; /* movsx */
    case 16: rex(j, 1, b, 0, b); g8(j, 0x0F); g8(j, 0xBF); modrm_reg(j, reg, reg); break;
    case 32: rex(j, 1, b, 0, b); g8(j, 0x63); modrm_reg(j, reg, reg); break;              /* movsxd */
    default: break;
    }
}
/* reg = 1 if the condition cc (the low nibble of its jcc opcode) holds, else 0. Leaves
 * the flags alone. */
static void setcc(uam_jit *j, int reg, uint8_t cc)
{
    rex_rb(j, 0, reg, true); g8(j, 0x0F); g8(j, 0x90 | cc); modrm_reg(j, 0, reg);       /* setcc r8 */
    zext_rr(j, reg, reg, 8);
}

/* lea rd, [base + disp] / [base + index], at operand size os (32 zero-extends). */
static void lea_disp(uam_jit *j, unsigned os, int rd, int base, int32_t disp)
{
    rex(j, os == 64, rd >= 8, 0, base >= 8);
    g8(j, 0x8D); modrm_mem(j, rd, base, disp);
}
static void lea_index(uam_jit *j, unsigned os, int rd, int base, int index)
{
    rex(j, os == 64, rd >= 8, index >= 8, base >= 8);
    g8(j, 0x8D); modrm_sib(j, rd, base, index, 0, 0);
}

static size_t jmp_fwd(uam_jit *j);
static size_t jcc_fwd(uam_jit *j, uint8_t cc);
static void   patch(uam_jit *j, size_t pos);

/* Set ZF from a boolean operand (temp or slot): test r32,r32 / cmp byte [slot],0. */
static void test_bool(uam_jit *j, opnd o)
{
    if (o.kind == O_REG) {
        opsize(j, 32, o.reg, o.reg, true);
        g8(j, 0x85); modrm_reg(j, o.reg, o.reg);
    } else {
        g8(j, 0x80); modrm_mem(j, 7, RBP, o.disp); g8(j, 0);
    }
}

/* call fn (through rax); --jit-code writes the move of its address as its name */
#define call_bridge(j, fn) call_bridge_((j), (fn), #fn)
static void call_bridge_(uam_jit *j, const void *fn, const char *name)
{
    const size_t at = j->n;
    mov_imm(j, RAX, (uint64_t)(uintptr_t)fn);
    if (__builtin_expect(j->code_out != NULL, 0))   /* only while --jit-code writes */
        jit_reloc(j, at, name);
    g8(j, 0xFF); modrm_reg(j, 2, RAX);             /* call rax */
}

/* rd = [rcx + ra], `size` bytes, zero-extended; byte-swapped if big-endian. */
static void emit_fast_load(uam_jit *j, unsigned size, bool be, int rd, int ra)
{
    const int r = rd >= 8, x = ra >= 8;
    switch (size) {
    case 1: rex(j, 0, r, x, 0); g8(j, 0x0F); g8(j, 0xB6); modrm_sib(j, rd, RCX, ra, 0, 0); break; /* movzx r32,byte */
    case 2:
        rex(j, 0, r, x, 0); g8(j, 0x0F); g8(j, 0xB7); modrm_sib(j, rd, RCX, ra, 0, 0);    /* movzx r32,word */
        if (be) { g8(j, 0x66); rex(j, 0, 0, 0, r); g8(j, 0xC1); modrm_reg(j, 0, rd); g8(j, 8); } /* rol r16,8 */
        break;
    case 4:
        rex(j, 0, r, x, 0); g8(j, 0x8B); modrm_sib(j, rd, RCX, ra, 0, 0);                 /* mov r32,[..] */
        if (be) { rex(j, 0, 0, 0, r); g8(j, 0x0F); g8(j, (uint8_t)(0xC8 + (rd & 7))); }   /* bswap r32 */
        break;
    default:
        rex(j, 1, r, x, 0); g8(j, 0x8B); modrm_sib(j, rd, RCX, ra, 0, 0);                 /* mov r64,[..] */
        if (be) { rex(j, 1, 0, 0, r); g8(j, 0x0F); g8(j, (uint8_t)(0xC8 + (rd & 7))); }   /* bswap r64 */
        break;
    }
}

/* [rcx + ra] = rv, `size` bytes. A big-endian store swaps rv in place first: the caller
 * passes r11 then, a copy. */
static void emit_fast_store(uam_jit *j, unsigned size, bool be, int rv, int ra)
{
    const int r = rv >= 8, x = ra >= 8;
    switch (size) {
    case 1:
        if (r || x || rv >= 4)                                 /* sil, dil need the prefix */
            g8(j, (uint8_t)(0x40 | (r << 2) | (x << 1)));
        g8(j, 0x88); modrm_sib(j, rv, RCX, ra, 0, 0);          /* mov [..],r8 */
        break;
    case 2:
        if (be) { g8(j, 0x66); rex(j, 0, 0, 0, r); g8(j, 0xC1); modrm_reg(j, 0, rv); g8(j, 8); } /* rol r16,8 */
        g8(j, 0x66); rex(j, 0, r, x, 0); g8(j, 0x89); modrm_sib(j, rv, RCX, ra, 0, 0);    /* mov [..],r16 */
        break;
    case 4:
        if (be) { rex(j, 0, 0, 0, r); g8(j, 0x0F); g8(j, (uint8_t)(0xC8 + (rv & 7))); }   /* bswap r32 */
        rex(j, 0, r, x, 0); g8(j, 0x89); modrm_sib(j, rv, RCX, ra, 0, 0);                 /* mov [..],r32 */
        break;
    default:
        if (be) { rex(j, 1, 0, 0, r); g8(j, 0x0F); g8(j, (uint8_t)(0xC8 + (rv & 7))); }   /* bswap r64 */
        rex(j, 1, r, x, 0); g8(j, 0x89); modrm_sib(j, rv, RCX, ra, 0, 0);                 /* mov [..],r64 */
        break;
    }
}

/* Can a store of the constant v be one instruction with an immediate? (A 64-bit one
 * takes a sign-extended 32-bit immediate; byte-swapped, only 0 and -1 stay that.) */
static bool store_imm_ok(uint64_t v, unsigned size, bool be)
{
    return size < 8 || (be ? v == 0 || v == UINT64_MAX : fits_s32(v));
}

/* [rcx + ra] = v, `size` bytes (store_imm_ok), the bytes in guest order if big-endian. */
static void emit_fast_store_imm(uam_jit *j, unsigned size, bool be, uint64_t v, int ra)
{
    const int x = ra >= 8;
    if (be && size == 2) v = __builtin_bswap16((uint16_t)v);
    if (be && size == 4) v = __builtin_bswap32((uint32_t)v);
    if (size == 2) g8(j, 0x66);
    rex(j, size == 8, 0, x, 0);
    g8(j, size == 1 ? 0xC6 : 0xC7); modrm_sib(j, 0, RCX, ra, 0, 0);                       /* mov [..],imm */
    if (size == 1) g8(j, (uint8_t)v);
    else if (size == 2) { g8(j, (uint8_t)v); g8(j, (uint8_t)(v >> 8)); }
    else g32(j, (uint32_t)v);
}

/* Emit the data-TLB probe of the access at the address in register ra (rdx, or a temp's
 * register: preserved). On a hit, rcx = host base (data at [rcx + ra]) and control falls
 * through; on a miss, jumps are taken to be patched to the bridge path. `tag_off`/
 * `base_off` select the read or write set. Returns miss-jump positions in miss[] (up to
 * 2) and their count in *n_miss.
 *
 * The entry is that of the first byte's page, and the tag compared with it the page of
 * the last byte: an access that crosses into the next page finds another tag there (an
 * entry's tag is a page of that entry's index, or none) and misses, with no test of its
 * own. An access that must be aligned (ACC_ALIGNED) cannot cross a page once it is
 * aligned, so that test is all it needs. */
_Static_assert(UAM_DTLB_STRIDE == 8, "the probe indexes the data-TLB arrays scaled by 8");

/* The offset in uam_cpu of array a of data-TLB set s. */
static int32_t dtlb_off(unsigned s, unsigned a)
{
    return CPU(dtlb) + (int32_t)UAM_DTLB_ARRAY(s, a);
}

static void emit_dtlb_probe(uam_jit *j, unsigned size, bool aligned, int32_t tag_off,
                            int32_t base_off, const opnd *addr, int ra, size_t *miss,
                            unsigned *n_miss)
{
    /* Uses only rax and rcx as scratch; ra and r11 (a store's value) are preserved, and
     * so is every register that holds a temp. rcx ends holding the host base. */
    *n_miss = 0;
    if (addr->kind == O_IMM) {
        /* A constant address: its entry, page and alignment are known, so the probe
         * is one compare with that entry's tag (the caller sends a page-crossing or
         * misaligned constant access straight to the bridge). */
        const uint64_t vpage = addr->imm >> UAM_PAGE_SHIFT;
        const int32_t e = (int32_t)UAM_DTLB_STRIDE * (int32_t)(vpage & (UAM_DTLB_SIZE - 1));
        if (fits_s32(vpage)) {
            rex(j, 1, 0, 0, 1); g8(j, 0x81); modrm_mem(j, 7, R14, tag_off + e); g32(j, (uint32_t)vpage);
        } else {                                           /* cmp qword [tag], vpage */
            movabs(j, RAX, vpage);
            rex(j, 1, 0, 0, 1); g8(j, 0x3B); modrm_mem(j, RAX, R14, tag_off + e);
        }
        miss[(*n_miss)++] = jcc_fwd(j, 0x85);              /* jne miss */
        ld_mem(j, RCX, R14, base_off + e);                 /* rcx = host base */
        return;
    }
    if (size > 1 && !aligned) {
        lea_disp(j, 64, RAX, ra, (int32_t)size - 1);       /* rax = the last byte's address */
        rex(j, 1, 0, 0, 0); g8(j, 0xC1); modrm_reg(j, 5, RAX); g8(j, UAM_PAGE_SHIFT); /* shr rax,12 */
        mov_rr32(j, RCX, ra);                              /* ecx = addr (index bits) */
        g8(j, 0xC1); modrm_reg(j, 5, RCX); g8(j, UAM_PAGE_SHIFT);                 /* shr ecx,12 */
    } else {
        mov_rr(j, RAX, ra);                                /* rax = addr */
        rex(j, 1, 0, 0, 0); g8(j, 0xC1); modrm_reg(j, 5, RAX); g8(j, UAM_PAGE_SHIFT); /* shr rax,12 (vpage) */
        g8(j, 0x89); modrm_reg(j, RAX, RCX);               /* mov ecx, eax */
    }
    g8(j, 0x81); modrm_reg(j, 4, RCX); g32(j, UAM_DTLB_SIZE - 1);  /* and ecx, SIZE-1 (index) */
    rex(j, 1, 0, 0, 1); g8(j, 0x3B); modrm_sib(j, RAX, R14, RCX, 3, tag_off);  /* cmp rax,[r14+rcx*8+tag] */
    miss[(*n_miss)++] = jcc_fwd(j, 0x85);                  /* jne miss */
    if (size > 1 && aligned) {
        rex(j, 0, 0, 0, ra >= 8); g8(j, 0xF7); modrm_reg(j, 0, ra); g32(j, size - 1); /* test r32, size-1 */
        miss[(*n_miss)++] = jcc_fwd(j, 0x85);              /* jne miss (misaligned) */
    }
    rex(j, 1, 0, 0, 1); g8(j, 0x8B); modrm_sib(j, RCX, R14, RCX, 3, base_off);  /* mov rcx,[r14+rcx*8+base] */
}

/*
 * After a write-set miss (rdx = addr, r11 = value): the page may be one that holds
 * translated code (tag vpage | DTLB_CODE, see dtlb_fill). Hit if so, and the store
 * neither crosses the page nor (ACC_ALIGNED) is misaligned, and none of its bytes is in
 * a 64-byte line holding code (the bus's mask, read now: a write there must go through
 * the bus, which drops that code). Then rcx = host base as after emit_dtlb_probe; else
 * jumps are taken to be patched to the bridge path. Uses rax and rcx only.
 */
static void emit_code_probe(uam_jit *j, unsigned set, unsigned size, bool aligned,
                            size_t *miss, unsigned *n_miss)
{
    *n_miss = 0;
    mov_rr(j, RAX, RDX);                                   /* rax = addr */
    rex(j, 1, 0, 0, 0); g8(j, 0xC1); modrm_reg(j, 5, RAX); g8(j, UAM_PAGE_SHIFT); /* shr rax,12 */
    g8(j, 0x89); modrm_reg(j, RAX, RCX);                   /* mov ecx, eax */
    g8(j, 0x81); modrm_reg(j, 4, RCX); g32(j, UAM_DTLB_SIZE - 1);  /* and ecx, SIZE-1 (index) */
    rex(j, 1, 0, 0, 0); g8(j, 0x0F); g8(j, 0xBA); modrm_reg(j, 5, RAX); g8(j, 62);  /* bts rax, 62 */
    rex(j, 1, 0, 0, 1); g8(j, 0x3B); modrm_sib(j, RAX, R14, RCX, 3, dtlb_off(set, UAM_DTLB_WT)); /* cmp rax,[tag] */
    miss[(*n_miss)++] = jcc_fwd(j, 0x85);                  /* jne miss */
    if (size > 1) {
        g8(j, 0x89); modrm_reg(j, RDX, RAX);               /* mov eax, edx */
        g8(j, 0x25); g32(j, UAM_PAGE_SIZE - 1);            /* and eax, 0xfff */
        g8(j, 0x3D); g32(j, UAM_PAGE_SIZE - size);         /* cmp eax, 0x1000-size */
        miss[(*n_miss)++] = jcc_fwd(j, 0x87);              /* ja miss (page cross) */
        if (aligned) {
            g8(j, 0xF7); modrm_reg(j, 0, RDX); g32(j, size - 1);       /* test edx, size-1 */
            miss[(*n_miss)++] = jcc_fwd(j, 0x85);          /* jne miss (misaligned) */
        }
    }
    rex(j, 1, 0, 0, 0); g8(j, 0x8B); modrm_sib(j, RAX, RBX, RCX, 3,
                                                 OFF(clines) + (int32_t)(8 * UAM_DTLB_SIZE * set));   /* rax = lines */
    rex(j, 1, 0, 0, 0); g8(j, 0x8B); modrm_mem(j, RAX, RAX, 0);        /* rax = [rax] (mask) */
    /* the lines of the first and the last byte (bt takes the bit number mod 64) */
    g8(j, 0x89); modrm_reg(j, RDX, RCX);                   /* mov ecx, edx */
    g8(j, 0xC1); modrm_reg(j, 5, RCX); g8(j, 6);           /* shr ecx, 6 */
    rex(j, 1, 0, 0, 0); g8(j, 0x0F); g8(j, 0xA3); modrm_reg(j, RCX, RAX);   /* bt rax, rcx */
    miss[(*n_miss)++] = jcc_fwd(j, 0x82);                  /* jc miss (code) */
    if (size > 1) {
        g8(j, 0x8D); modrm_mem(j, RCX, RDX, (int32_t)size - 1);         /* lea ecx, [rdx+size-1] */
        g8(j, 0xC1); modrm_reg(j, 5, RCX); g8(j, 6);       /* shr ecx, 6 */
        rex(j, 1, 0, 0, 0); g8(j, 0x0F); g8(j, 0xA3); modrm_reg(j, RCX, RAX);   /* bt rax, rcx */
        miss[(*n_miss)++] = jcc_fwd(j, 0x82);              /* jc miss (code) */
    }
    mov_rr(j, RAX, RDX);
    rex(j, 1, 0, 0, 0); g8(j, 0xC1); modrm_reg(j, 5, RAX); g8(j, UAM_PAGE_SHIFT); /* shr rax,12 */
    g8(j, 0x25); g32(j, UAM_DTLB_SIZE - 1);                /* and eax, SIZE-1 */
    rex(j, 1, 0, 0, 1); g8(j, 0x8B); modrm_sib(j, RCX, R14, RAX, 3, dtlb_off(set, UAM_DTLB_WB)); /* rcx = base */
}

/* Which code-page store stub serves a store of `size` bytes. */
static unsigned code_stub(unsigned size, bool be, bool aligned)
{
    unsigned s = size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3;
    return s << 2 | (unsigned)be << 1 | (unsigned)aligned;
}

/*
 * The stores to pages that hold code, shared by all blocks (called from a store's miss
 * path, so a store site costs a call and a branch): emit_code_probe, then the store.
 * Return with ZF set if the store was done, clear if it must take the bridge (rdx and
 * r11 unchanged). One stub per data-TLB set, size, byte order and alignment rule, placed
 * at the start of the arena by uam_jit_create.
 */
static void fn_thunks(uam_jit *j, size_t off[UAM_JIT_FTHUNKS]);

void jit_host_stubs(uam_jit *j, size_t off[UAM_DTLB_SETS][16])
{
    for (unsigned w = 0; w < 16 * UAM_DTLB_SETS; w++) {
        const unsigned v = w % 16, set = w / 16;
        const unsigned size = 1u << (v >> 2);
        const bool be = v & 2, aligned = v & 1;
        while (j->n & 15)
            g8(j, 0xCC);
        off[set][v] = j->n;
        size_t miss[5];
        unsigned n_miss;
        emit_code_probe(j, set, size, aligned, miss, &n_miss);
        emit_fast_store(j, size, be, R11, RDX);
        g8(j, 0x31); modrm_reg(j, RAX, RAX);               /* xor eax, eax (ZF = 1) */
        g8(j, 0xC3);                                       /* ret */
        for (unsigned k = 0; k < n_miss; k++)
            patch(j, miss[k]);
        g8(j, 0x85); modrm_reg(j, RSP, RSP);               /* test esp, esp (ZF = 0) */
        g8(j, 0xC3);                                       /* ret */
    }
    fn_thunks(j, j->fthunk_off);
}

/* Forward jump: emit opcode(s) + rel32 placeholder; returns the patch position. */
static size_t jmp_fwd(uam_jit *j) { g8(j, 0xE9); size_t p = j->n; g32(j, 0); return p; }
static size_t jcc_fwd(uam_jit *j, uint8_t cc) { g8(j, 0x0F); g8(j, cc); size_t p = j->n; g32(j, 0); return p; }
static void patch(uam_jit *j, size_t pos)
{
    int32_t rel = (int32_t)(j->n - (pos + 4));
    if (pos + 4 <= CBUF_MAX)
        memcpy(&j->cb[pos], &rel, 4);
}

/* cpu->icount = r13 + jc->ic_base: before a bridge (it may read time) and at the
 * epilogue. Clobbers rax. */
static void ic_flush(uam_jit *j)
{
    ld_mem(j, RAX, RBX, OFF(ic_base));
    rex(j, 1, 1, 0, 0); g8(j, 0x01); modrm_reg(j, R13, RAX);       /* add rax, r13 */
    st_mem(j, RAX, R14, CPU(icount));
}
/* After a bridge, which may have asked the block to stop (uam_cpu_request_exit): take
 * cpu->icount_stop as the new jc->ic_base, r13 following. Clobbers rcx, not rax (the
 * bridge's result). */
static void ic_rebase(uam_jit *j)
{
    rex(j, 1, 1, 0, 0); g8(j, 0x03); modrm_mem(j, R13, RBX, OFF(ic_base));   /* add r13, [ic_base] */
    ld_mem(j, RCX, R14, CPU(icount_stop));
    st_mem(j, RCX, RBX, OFF(ic_base));
    g8(j, 0x49); g8(j, 0x29); g8(j, 0xCD);                         /* sub r13, rcx */
}

/*
 * The cycle form (REDESIGN 19.7, form L; j->cyc): r13 = cycles - ic_base at the start of
 * the current instruction, whose static cost j->cp is pending, and j->ck IMARKs whose
 * count cpu->icount does not hold yet. Each way out of native code settles both.
 */

/* r13 += c: inc for 1, else add; lea (keeps the host flags) if `flags` */
static void r13_add(uam_jit *j, int64_t c, bool flags)
{
    if (!c)
        return;
    if (flags) {
        g8(j, 0x4D); g8(j, 0x8D);                                  /* lea r13, [r13+c] */
        if (fits_s8(c)) { g8(j, 0x6D); g8(j, (uint8_t)c); }
        else { g8(j, 0xAD); g32(j, (uint32_t)c); }
    } else if (c == 1) {
        g8(j, 0x49); g8(j, 0xFF); modrm_reg(j, 0, R13);            /* inc r13 */
    } else {
        g8(j, 0x49);
        if (fits_s8(c)) { g8(j, 0x83); modrm_reg(j, 0, R13); g8(j, (uint8_t)c); }   /* add r13, c */
        else { g8(j, 0x81); modrm_reg(j, 0, R13); g32(j, (uint32_t)c); }
    }
}
/* add qword [r14+icount], k */
static void icount_add(uam_jit *j, int64_t k)
{
    if (!k)
        return;
    g8(j, 0x49);
    if (fits_s8(k)) { g8(j, 0x83); modrm_mem(j, 0, R14, CPU(icount)); g8(j, (uint8_t)k); }
    else { g8(j, 0x81); modrm_mem(j, 0, R14, CPU(icount)); g32(j, (uint32_t)k); }
}
/* A way out of native code: the pending cost and count settled (the emitter's own stay
 * pending: the code that follows is on another path). */
static void cyc_settle(uam_jit *j)
{
    r13_add(j, j->cp, false);
    icount_add(j, j->ck);
}
/* Before a bridge: cpu->cycles = ic_base + r13 + d, the count settled; d the pending cost
 * cp, or for an access at an offset the offset less what r13 holds of the cost
 * (jit_cyc_disp). Clobbers rax. */
static void cyc_flush(uam_jit *j)
{
    const int64_t d = jit_cyc_disp(j);
    ld_mem(j, RAX, RBX, OFF(ic_base));
    if (d) {                                                       /* lea rax, [rax+r13+d] */
        g8(j, 0x4A); g8(j, 0x8D);
        if (fits_s8(d)) { g8(j, 0x44); g8(j, 0x28); g8(j, (uint8_t)d); }
        else { g8(j, 0x84); g8(j, 0x28); g32(j, (uint32_t)d); }
    } else {
        rex(j, 1, 1, 0, 0); g8(j, 0x01); modrm_reg(j, R13, RAX);   /* add rax, r13 */
    }
    st_mem(j, RAX, R14, CPU(cycles));
    icount_add(j, j->ck);
}
/* After a bridge (the reloading rebase): r13 = cpu->cycles - cpu->icount_stop, so that
 * whatever the bridge did to the hart's time (a stall, an exit request) is seen at the
 * next stop test. Clobbers rcx, not rax (the bridge's result). */
static void cyc_reload(uam_jit *j)
{
    ld_mem(j, R13, R14, CPU(cycles));
    ld_mem(j, RCX, R14, CPU(icount_stop));
    st_mem(j, RCX, RBX, OFF(ic_base));
    g8(j, 0x49); g8(j, 0x29); g8(j, 0xCD);                         /* sub r13, rcx */
}
/* After a bridge's fault test (the epilogue takes the settled state): a path that joins
 * one which did not call the bridge (an inline access, a false guard) has the cost and
 * count pending again (repend: r13 taken back by what the flush added); otherwise nothing
 * is pending from here on, or after an access at an offset the cost less the offset (r13
 * taken back instead where the offset is past the static cost). */
static void cyc_after(uam_jit *j, bool repend)
{
    const uint32_t off = j->boff - 1;
    if (repend) {
        r13_add(j, -jit_cyc_disp(j), false);
        icount_add(j, -(int64_t)j->ck);
    } else if (!j->boff) {
        j->cp = j->ck = 0;
    } else if (off <= j->cst) {
        j->cp = j->cst - off;
        j->ck = 0;
    } else {
        r13_add(j, -jit_cyc_disp(j), false);
        j->ck = 0;
    }
}
/* Around a bridge that may read time: the form's flush and rebase. */
static void br_flush(uam_jit *j)
{
    if (j->cyc)
        cyc_flush(j);
    else
        ic_flush(j);
}
static void br_rebase(uam_jit *j)
{
    if (j->cyc)
        cyc_reload(j);
    else
        ic_rebase(j);
}

/* Before a bridge call that may fault: jc->site = the current instruction's site
 * record (one per instruction, emitted after the code). Clobbers rax. */
static void emit_site(uam_jit *j)
{
    g8(j, 0x48); g8(j, 0x8D); g8(j, 0x05);              /* lea rax, [rip + site] */
    if (!jit_site_ref(j, j->n))
        return;
    g32(j, 0);
    st_mem(j, RAX, RBX, OFF(site));
}

/*
 * UAM_OP_COV A, B (docs/uam-isa.md section 7.5; uam_cov_count in cpu.h is the
 * reference), inline: no bridge, so chained blocks count too. cpu->cov is read at run
 * time (NULL: nothing), but its history shape (depth, rot, bits) is compiled in: it is
 * fixed while coverage is on, and uam_exec_set_coverage, the only way to change it,
 * flushes every translation. The default shape (depth <= 1, no rotation) is the
 * classic edge, about ten host instructions; deeper histories unroll with immediate
 * shifts. skip_repeat adds a compare of last_pc with the instruction's pc. Clobbers
 * rax, rcx, rdx, r11 (scratch between ops).
 */
/*
 * With block contexts (cs->contexts), a COV first tests cs->pending and, when it is set,
 * calls uam_cov_count_slow instead (a resume or split to skip, an interrupt context to
 * restore). With a touched list (cs->touched), a bucket whose byte went from 0 to 1 is
 * appended to it inline: cmp the byte with 1, then n < cap ? idx[n++] = eax : overflow.
 */
static void emit_cov(uam_jit *j, uint64_t pc, uint32_t a, uint32_t b)
{
    const uam_cov_state *cs = j->x->cpu->cov;
    const uint32_t d = cs && cs->depth > 1 ? cs->depth : 1;
    ld_mem(j, RCX, R14, CPU(cov));                         /* rcx = cpu->cov */
    rex(j, 1, 0, 0, 0); g8(j, 0x85); modrm_reg(j, RCX, RCX); /* test rcx, rcx */
    size_t off = jcc_fwd(j, 0x84);                         /* jz skip */
    size_t slow = 0;
    if (cs && cs->contexts) {
        g8(j, 0x80); modrm_mem(j, 7, RCX, COV(pending)); g8(j, 0); /* cmp byte [pending], 0 */
        slow = jcc_fwd(j, 0x85);                           /* jne slow */
    }
    size_t rep = 0;
    if (cs && cs->skip_repeat) {
        mov_imm(j, RAX, pc);                                /* rax = pc */
        rex(j, 1, 0, 0, 0); g8(j, 0x39); modrm_mem(j, RAX, RCX, COV(last_pc)); /* cmp last_pc, rax */
        rep = jcc_fwd(j, 0x84);                            /* je skip: the same site again */
        st_mem(j, RAX, RCX, COV(last_pc));                 /* last_pc = pc */
    }
    if (d == 1 && !(cs && cs->rot[0])) {
        g8(j, 0x8B); modrm_mem(j, RAX, RCX, COV(prev));    /* eax = prev */
        g8(j, 0x35); g32(j, a);                            /* xor eax, A */
    } else {
        g8(j, 0xB8); g32(j, a);                            /* eax = A */
        for (uint32_t k = 0; k < d; k++) {
            unsigned r = cs->rot[k];
            g8(j, 0x8B); modrm_mem(j, RDX, RCX, COV(hist) + 4 * (int32_t)k); /* edx = hist[k] */
            if (r) {                                       /* rotl within bits, & mask */
                rex(j, 0, 0, 0, 1); g8(j, 0x89); modrm_reg(j, RDX, R11);   /* r11d = edx */
                g8(j, 0xC1); modrm_reg(j, 4, RDX); g8(j, (uint8_t)r);            /* shl edx, r */
                rex(j, 0, 0, 0, 1); g8(j, 0xC1); modrm_reg(j, 5, R11);
                g8(j, (uint8_t)(cs->bits - r));                                  /* shr r11d, bits-r */
                rex(j, 0, 1, 0, 0); g8(j, 0x09); modrm_reg(j, R11, RDX);   /* edx |= r11d */
                g8(j, 0x23); modrm_mem(j, RDX, RCX, COV(mask)); /* edx &= mask */
            }
            g8(j, 0x31); modrm_reg(j, RDX, RAX);           /* eax ^= edx */
        }
    }
    g8(j, 0x23); modrm_mem(j, RAX, RCX, COV(mask));        /* and eax, mask (zero-extends) */
    ld_mem(j, RDX, RCX, COV(map));                         /* rdx = map */
    g8(j, 0x80); modrm_sib(j, 0, RDX, RAX, 0, 0); g8(j, 1);  /* add byte [rdx+rax], 1 */
    g8(j, 0x80); modrm_sib(j, 3, RDX, RAX, 0, 0); g8(j, 0);  /* sbb byte [rdx+rax], 0: saturate */
    if (cs && cs->touched) {
        g8(j, 0x80); modrm_sib(j, 7, RDX, RAX, 0, 0); g8(j, 1);  /* cmp byte [rdx+rax], 1 */
        size_t t1 = jcc_fwd(j, 0x85);                      /* jne: not a new bucket */
        ld_mem(j, RDX, RCX, COV(touched));                 /* rdx = touched */
        rex(j, 1, 0, 0, 0); g8(j, 0x85); modrm_reg(j, RDX, RDX); /* test rdx, rdx */
        size_t t2 = jcc_fwd(j, 0x84);                      /* jz */
        rex(j, 0, 1, 0, 0); g8(j, 0x8B); modrm_mem(j, R11, RDX, TOUCH(n));   /* r11d = n */
        rex(j, 0, 1, 0, 0); g8(j, 0x3B); modrm_mem(j, R11, RDX, TOUCH(cap)); /* cmp r11d, cap */
        size_t t3 = jcc_fwd(j, 0x83);                      /* jae: full */
        g8(j, 0xFF); modrm_mem(j, 0, RDX, TOUCH(n));       /* inc dword [n] */
        ld_mem(j, RDX, RDX, TOUCH(idx));                   /* rdx = idx */
        rex(j, 0, 0, 1, 0); g8(j, 0x89); modrm_sib(j, RAX, RDX, R11, 2, 0); /* [rdx+r11*4] = eax */
        size_t t4 = jmp_fwd(j);
        patch(j, t3);
        g8(j, 0xC6); modrm_mem(j, 0, RDX, TOUCH(overflow)); g8(j, 1); /* overflow = 1 */
        patch(j, t1);
        patch(j, t2);
        patch(j, t4);
    }
    for (uint32_t k = d - 1; k > 0; k--) {                 /* hist[k] = hist[k-1] */
        g8(j, 0x8B); modrm_mem(j, RDX, RCX, COV(hist) + 4 * (int32_t)(k - 1));
        g8(j, 0x89); modrm_mem(j, RDX, RCX, COV(hist) + 4 * (int32_t)k);
    }
    g8(j, 0xC7); modrm_mem(j, 0, RCX, COV(prev)); g32(j, b); /* hist[0] = B */
    if (slow) {
        size_t done = jmp_fwd(j);
        patch(j, slow);                                    /* slow: uam_cov_count_slow */
        jit_ra_save(j, false);
        ld_mem(j, RDI, R14, CPU(cov));
        mov_imm(j, RSI, pc);
        mov_imm(j, RDX, a);
        mov_imm(j, RCX, b);
        call_bridge(j, uam_cov_count_slow);
        jit_ra_save(j, true);
        patch(j, done);
    }
    patch(j, off);
    if (rep)
        patch(j, rep);
}

/* COV with UAM_COV_SPLIT: cs->skip_pc = next, cs->pending = 1 (uam_cov_skip_at); with
 * UAM_COV_ERET (eret): cs->eret = 1, cs->pending = 1 (uam_cov_eret). */
static void emit_cov_mark(uam_jit *j, bool eret, uint64_t next)
{
    ld_mem(j, RCX, R14, CPU(cov));                         /* rcx = cpu->cov */
    rex(j, 1, 0, 0, 0); g8(j, 0x85); modrm_reg(j, RCX, RCX); /* test rcx, rcx */
    size_t off = jcc_fwd(j, 0x84);                         /* jz skip */
    if (eret) {
        g8(j, 0xC6); modrm_mem(j, 0, RCX, COV(eret)); g8(j, 1);
    } else {
        mov_imm(j, RAX, next);
        st_mem(j, RAX, RCX, COV(skip_pc));
    }
    g8(j, 0xC6); modrm_mem(j, 0, RCX, COV(pending)); g8(j, 1);
    patch(j, off);
}

/*
 * UAM_OP_CMPLOG (docs/uam-isa.md section 7.6; uam_cmp_note in cmp.h is the reference):
 * cpu->cmp is read at run time, so with nothing attached it costs a load and an untaken
 * branch; otherwise a call to uam_cmp_note through jit_br_cmplog, with the live temps
 * saved around it. The operands go to rdx and rcx (scratch) before rsi and rdi (temp
 * registers, already saved and read) are written. It cannot fault, stop the block or read
 * time, so icount is not flushed.
 */
static void emit_cmplog(uam_jit *j, const uam_block *blk, const uam_insn *in)
{
    const unsigned W = in->width;
    ld_mem(j, RAX, R14, CPU(cmp));                         /* rax = cpu->cmp */
    rex(j, 1, 0, 0, 0); g8(j, 0x85); modrm_reg(j, RAX, RAX); /* test rax, rax */
    size_t off = jcc_fwd(j, 0x84);                         /* jz skip */
    jit_ra_save(j, false);
    load_operand(j, RDX, blk, in->a, W);
    load_operand(j, RCX, blk, in->b, W);
    mov_imm(j, RSI, (uint64_t)in->aux | (uint64_t)(W | (unsigned)in->flags << 8) << 32);
    ld_mem(j, RDI, R14, CPU(cmp));
    call_bridge(j, jit_br_cmplog);
    jit_ra_save(j, true);
    patch(j, off);
}

/*
 * UAM_OP_FRAME (docs/uam-isa.md section 7.7; uam_frame_call and uam_frame_ret in frames.c
 * are the reference). Inline: a call pushes its frame at `top` unless the stack is full;
 * a return whose target is the innermost frame's return address pops it (the sentinel
 * below the first frame matches nothing, so an empty stack needs no test). Everything
 * else - a full stack, a return that matches no innermost frame, an exception return -
 * is jit_br_frame(frames, flags, a, c) with the live temps saved around it. The pass
 * only exists while cpu->frames is set, so that is not tested. With the exit's guard
 * false nothing happens.
 */
static void emit_frame(uam_jit *j, const uam_block *blk, const uam_insn *in)
{
    const unsigned W = in->width;
    const bool guarded = !uam_ref_is_imm(in->b);
    size_t skip = 0, slow = 0, done = 0;
    if (guarded) {
        load_operand(j, RAX, blk, in->b, 1);
        g8(j, 0xA8); g8(j, 1);                             /* test al, 1 */
        skip = jcc_fwd(j, 0x84);
    }
    const bool fast = !(in->flags & UAM_FRAME_ERET);
    if (fast) {
        ld_mem(j, RAX, R14, CPU(frames));                  /* rax = cpu->frames */
        ld_mem(j, RCX, RAX, FRM(top));                     /* rcx = top */
        if (in->flags & UAM_FRAME_CALL) {
            rex(j, 1, 0, 0, 0); g8(j, 0x3B); modrm_mem(j, RCX, RAX, FRM(end));   /* cmp rcx, [end] */
            slow = jcc_fwd(j, 0x83);                       /* jae: full */
            mov_imm(j, RDX, blk->imm[uam_ref_index(in->a)] & uam_mask(W));
            st_mem(j, RDX, RCX, (int32_t)offsetof(uam_frame, ret));
            load_operand(j, RDX, blk, in->c, W);
            st_mem(j, RDX, RCX, (int32_t)offsetof(uam_frame, callee));
            g8(j, 0x48); g8(j, 0x83); g8(j, 0xC1); g8(j, (uint8_t)sizeof(uam_frame));   /* add rcx, 16 */
        } else {
            load_operand(j, RDX, blk, in->a, W);
            rex(j, 1, 0, 0, 0); g8(j, 0x3B);               /* cmp rdx, [rcx - 16 + ret] */
            modrm_mem(j, RDX, RCX, (int32_t)offsetof(uam_frame, ret) - (int32_t)sizeof(uam_frame));
            slow = jcc_fwd(j, 0x85);                       /* jne: not the innermost frame's */
            g8(j, 0x48); g8(j, 0x83); g8(j, 0xE9); g8(j, (uint8_t)sizeof(uam_frame));   /* sub rcx, 16 */
        }
        st_mem(j, RCX, RAX, FRM(top));
        done = jmp_fwd(j);
        patch(j, slow);
    }
    jit_ra_save(j, false);
    load_operand(j, RDX, blk, in->a, W);
    load_operand(j, RCX, blk, in->c, W);
    mov_imm(j, RSI, in->flags);
    ld_mem(j, RDI, R14, CPU(frames));
    call_bridge(j, jit_br_frame);
    jit_ra_save(j, true);
    if (fast)
        patch(j, done);
    if (guarded)
        patch(j, skip);
}

/*
 * An F op but FENV (docs/uam-isa.md section 7.8; REDESIGN 20.8, the reference path): a
 * call of the core's entry point fn(&cpu->fp, env, a, b, c, aux), its result into rd. Not
 * a bridge: the core touches nothing but cpu->fp (the flag words, REPORT's included, are
 * the entry point's), cannot fault, stop the block or change what chain_check watches,
 * so icount is not flushed, no site is recorded and no fault test follows. The live temps
 * in caller-saved registers are saved around it. Every argument register but rdx and rcx
 * is a temp register an operand may be in: the operands go first to rdx, rcx and r11
 * (scratch), then c to r8, and only then are rsi, rdi and r9 written. Out of line and cold:
 * no ISA a default board runs emits one.
 */
static void emit_fop_call(uam_jit *j, const uam_block *blk, uint32_t i, const jit_fop *fp)
{
    const jit_fop f = *fp;
    jit_ra_save(j, false);
    load_operand(j, RDX, blk, f.a, f.aw);
    if (!uam_ref_is_none(f.b))
        load_operand(j, RCX, blk, f.b, f.bw);
    const bool env_reg = !uam_ref_is_none(f.env) && !uam_ref_is_imm(f.env);
    if (env_reg)
        load_operand(j, R11, blk, f.env, 32);
    if (!uam_ref_is_none(f.c))
        load_operand(j, R8, blk, f.c, blk->insn[i].width);
    if (env_reg)
        mov_rr32(j, RSI, R11);
    else
        mov_imm(j, RSI, uam_ref_is_none(f.env) ? 0 : blk->imm[uam_ref_index(f.env)] & 0xFFFFFFFFu);
    mov_imm(j, R9, blk->insn[i].aux);
    lea_disp(j, 64, RDI, R14, CPU(fp));                    /* rdi = &cpu->fp */
    call_bridge_(j, (const void *)f.fn, f.name);
    jit_ra_save(j, true);
}

/*
 * The native path of an F op (REDESIGN 20.4 and 20.8): a host SSE2 instruction (FMA3 for
 * FMA) in place of the core's call, for an op that meets 20.4's four rules and two more
 * checks of its own, rules 1 and 3 when the block is compiled, the others at run time
 * (fop_native, emit_fop_native):
 *
 *   1. FADD, FSUB, FMUL, FDIV, FSQRT and FMA (with a host fused multiply-add) at their own
 *      width (no RF32), FCVT binary64 to binary32 (with WIDEN too: the binary32 result
 *      widened again is exact and raises nothing), FFROMI (but from an unsigned 64-bit
 *      integer, which SSE2 cannot convert);
 *   2. env's rounding field (bits 0 to 2) is round to nearest, toward zero, up or down (0
 *      to 3), a test of those bits: nearest inline, the others through the op's form's
 *      routine (fn_thunk: FMA at binary32 only; FMUL, FDIV and FSQRT at binary64 only with
 *      a host fused multiply-add); its flush, denormals-are-zero and wrap fields (bits 3 to
 *      7) and the ignored bits 8 to 31 are what they may be (below); the host thread's
 *      MXCSR is the default (round to nearest, no flush, no denormals-are-zero, every
 *      exception masked) when the block is compiled. MXCSR is never written: a directed
 *      mode is computed from round to nearest (fn_op_dir);
 *   3. no report: none of REPORT, REPORT_OR, RCLASS, RCMP;
 *   4. the result's exponent field (in the result's format) is neither 0, 1 nor all ones.
 *      In a directed mode, on the host's result s in round to nearest: its field is lo to
 *      max - 2 (lo 3, or p + 3 where fn_op_dir's error term needs it), so that the result,
 *      s or a neighbour, has a field of 2 to max - 1 (FFROMI: on the result itself);
 *   5. the hart's accumulator already holds INEXACT and ROUNDED_UP. Of the core's flags
 *      those two are all an op kept by the other rules can raise (IEEE 754 fixes the
 *      result and whether it is inexact; the core also records whether it rounded up in
 *      magnitude, PowerPC's FR and the x87's C1, in acc as in last), so the native op
 *      need not raise any: ORing them in again changes nothing. The host's MXCSR is never
 *      read or written. In a directed mode the op knows which it raises (fn_op_dir: the
 *      sign of x - s, x the exact result): acc must hold INEXACT, and ROUNDED_UP where the
 *      result is inexact and rounded up in magnitude, which is up for a positive one and
 *      down for a negative one (a negated fused result: the other way), never toward zero;
 *   6. no float operand is subnormal (nor the smallest normal of zero fraction, which the
 *      cheap test takes along): every rule set raises DENORMAL for one where the result is
 *      finite and nonzero (SSE's DEN_YIELD gives way only to a NaN operand, INVALID or
 *      DIVZERO). FCVT needs no test: a subnormal binary64 is a zero in binary32 (rule 4).
 *
 * Any op that fails a run-time test is redone by the core from the same operands (the
 * reference path's call: its result and flags all that stand; counted in jc->fp_cold
 * under uam_jit_fp_count).
 * Why the host's result is the core's where all hold: with zero or normal operands and a
 * result whose exponent field is 2 to max-1 (so neither zero, subnormal, tiny under either
 * tininess rule, overflowed nor a NaN), IEEE 754 fixes the result bits in round to
 * nearest, and the core raises nothing but INEXACT and ROUNDED_UP. A NaN operand gives a
 * NaN, an infinite one an infinity, a NaN or a zero, and a zero operand a zero or exactly
 * the other operand (a sum) or the addend (a fused sum): rule 4 sends each of these to the
 * core but the last kind, which is exact on both. MIPS's legacy NaNs and Xtensa's ones are
 * NaNs to the host too, so their results go cold.
 * Why rule 2 needs only the rounding field: the host computes without flush, wrap or
 * denormals-are-zero, and rule 4 tests the host's result. A kept result r has an exponent
 * field of 2 or more, so r >= 2^(emin+1); rounding is monotonic and 2^emin is a value of
 * the format, so the exact result is at least 2^emin (were it below, r would be at most
 * 2^emin): not tiny under tininess before rounding nor after it (rounded with an unbounded
 * exponent it is still at least 2^emin), and r is not subnormal. A kept r is finite, so
 * nothing overflowed (round to nearest overflows only to an infinity). In the core
 * (uam_fpi_round, uam_fpi_round_short) the flush rules act only on a tiny result
 * (UAM_FP_FTZ_TINY) or one rounded to a nonzero subnormal (UAM_FP_FTZ_SUBNORMAL: MIPS's
 * FS), a flush field of 3 is neither, the underflow wrap only on a tiny one and the
 * overflow wrap only on an overflow; denormals-are-zero only reads a subnormal operand
 * (unpack; uam_fp_compare's and the conversions' reads), which rule 6 excludes for the
 * float operands (FCVT's subnormal binary64 is a zero result in binary32, FFROMI's operand
 * an integer), and so does SSE's denormal rule (DEN_YIELD's "not under daz" concerns a
 * subnormal operand only); bits 8 to 31 the core never reads (ctx_of). So on a kept op
 * every value of bits 3 to 31 gives the core's env-0 result and flags. Where the core does
 * flush or wrap, the host's result (a zero, a subnormal, the smallest normal binade or an
 * infinity) is one rule 4 sends cold.
 * In a directed mode the same holds of its result r with rule 4's bounds on s: a field of
 * at most max - 2 puts s below 2^emax by at least two places of its binade, and x within
 * half a place of s, so x < 2^emax: no mode overflows (a directed one would give the
 * largest finite value, a field of max - 1, which rule 4's "not all ones" cannot tell from
 * a true one); a field of at least 3 puts s at 2^(emin+2) or more and x above 2^emin, so
 * nothing is tiny, and r, s or its neighbour below, has a field of 2 or more. The
 * argument for rule 2's other fields then runs as for nearest, on r.
 */
static bool fn_low(uint64_t v, unsigned w)   /* rule 6's test of an immediate operand */
{
    return w == 64 ? ((v << 1) - 1) >> 53 == 0 : ((uint32_t)(v << 1) - 1u) >> 24 == 0;
}

static bool host_mxcsr_default(void)
{
    uint32_t m;
    __asm__ volatile("stmxcsr %0" : "=m"(m));
    return (m & 0xFFFFFFC0u) == 0x1F80u;
}

/* A native op's branches to its cold path: rel8 where the op's code is short enough
 * (emit_fop_native tries that first: j->fn_short), else rel32. fn_jcc's cc is the second
 * byte of the rel32 form (0x8x, or 0xE9: jmp); fn_patch marks j->fn_bad where rel8 cannot
 * reach. */
static size_t fn_jcc(uam_jit *j, uint8_t cc)
{
    if (!j->fn_short)
        return cc == 0xE9 ? jmp_fwd(j) : jcc_fwd(j, cc);
    g8(j, cc == 0xE9 ? 0xEB : (uint8_t)(cc - 0x10));
    g8(j, 0);
    return j->n - 1;
}
static void fn_patch(uam_jit *j, size_t pos)
{
    if (!j->fn_short) {
        patch(j, pos);
        return;
    }
    const size_t d = j->n - (pos + 1);
    if (d > 127)
        j->fn_bad = true;
    else if (pos < CBUF_MAX)
        j->cb[pos] = (uint8_t)d;
}

/* Whether a directed mode has a native form for insn `in`: FMA at binary32 only, and the
 * binary64 multiply, divide and square root only with a host fused multiply-add (fn_op_dir). */
static bool fn_dir_ok(const uam_jit *j, const uam_insn *in)
{
    switch (in->op) {
    case UAM_OP_FMA:
        return in->width == 32;
    case UAM_OP_FMUL: case UAM_OP_FDIV: case UAM_OP_FSQRT:
        return in->width == 32 || (j->fnative & UAM_JIT_FN_FMA);
    default:
        return true;
    }
}

/* Rules 1 and 3 (and 2's MXCSR) for insn i (f: its arguments, jit_fop_args), when the block
 * is compiled. An immediate env or operand that rule 2 or 6 would send cold at every run
 * leaves the op on the reference path. */
static bool fop_native(const uam_jit *j, const uam_block *blk, uint32_t i, const jit_fop *f)
{
    const uam_insn *in = &blk->insn[i];
    const uint32_t aux = in->aux;
    if (!(j->fnative & UAM_JIT_FN_ON)
        || (aux & (UAM_F_REPORT | UAM_F_REPORT_OR | UAM_F_RCLASS | UAM_F_RCMP)))
        return false;
    bool floats = true;   /* the operands are float values */
    switch (in->op) {
    case UAM_OP_FADD: case UAM_OP_FSUB: case UAM_OP_FMUL: case UAM_OP_FDIV: case UAM_OP_FSQRT:
        if (aux & UAM_F_RF32)
            return false;
        break;
    case UAM_OP_FMA:
        if (!(j->fnative & UAM_JIT_FN_FMA) || (aux & UAM_F_RF32))
            return false;
        break;
    case UAM_OP_FCVT:
        if (in->width != 64)
            return false;
        floats = false;   /* rule 6 is rule 4's there */
        break;
    case UAM_OP_FFROMI: {
        const int s = uam_f_scale(aux);
        if (((aux & UAM_F_I64) && !(aux & UAM_F_SIGNED)) || (in->width == 32 && s < -126))
            return false;
        floats = false;
        break;
    }
    default:
        return false;
    }
    if (uam_ref_is_imm(f->env)) {   /* a directed mode needs a form of its own */
        const unsigned rm = blk->imm[uam_ref_index(f->env)] & 7;
        if (rm > UAM_FP_RDN || (rm != UAM_FP_RNE && !fn_dir_ok(j, in)))
            return false;
    }
    const uam_ref ops[3] = { f->a, f->b, f->c };
    for (unsigned k = 0; floats && k < 3; k++)
        if (uam_ref_is_imm(ops[k]) && fn_low(blk->imm[uam_ref_index(ops[k])], in->width))
            return false;
    return host_mxcsr_default();
}

/* movq xmm_x, o (w 64) or movd xmm_x, o (w 32). An immediate goes through rax. */
static void fn_to_xmm(uam_jit *j, int x, opnd o, unsigned w)
{
    if (o.kind == O_IMM) {
        mov_imm(j, RAX, o.imm);
        o = (opnd){ O_REG, 0, 0, RAX };
    }
    g8(j, 0x66);
    if (o.kind == O_REG) {
        rex(j, w == 64, x >= 8, 0, o.reg >= 8);
        g8(j, 0x0F); g8(j, 0x6E); modrm_reg(j, x, o.reg);
    } else {
        rex(j, w == 64, x >= 8, 0, 0);
        g8(j, 0x0F); g8(j, 0x6E); modrm_mem(j, x, RBP, o.disp);
    }
}

/* Rule 6 on the operand o (not an immediate): rax = 2 * o - 1, shifted right past the
 * exponent field's low bit: zero for a subnormal o, or the smallest normal of zero
 * fraction (a zero gives all ones, so it stays). Adds the jz to cold. */
static void fn_low_check(uam_jit *j, opnd o, unsigned w, size_t *cold, unsigned *nc)
{
    if (o.kind == O_REG) {
        rex(j, w == 64, 0, o.reg >= 8, o.reg >= 8);
        g8(j, 0x8D); modrm_sib(j, RAX, o.reg, o.reg, 0, 0);          /* lea rax, [r + r] */
    } else {
        load(j, RAX, o, w);
        alu_rr(j, ALU_ADD, w, RAX, RAX);
    }
    alu(j, ALU_SUB, w, RAX, (opnd){ O_IMM, 1, 0, 0 });
    shift_imm(j, SH_SHR, w, RAX, w == 64 ? 53 : 24);
    cold[(*nc)++] = fn_jcc(j, 0x84);                                /* jz cold */
}

/* op xmm_d, xmm_s with prefix pfx (0: none; 0x66, 0xF2, 0xF3), xmm0..7 */
static void sse_rr(uam_jit *j, uint8_t pfx, uint8_t opc, int d, int s)
{
    if (pfx)
        g8(j, pfx);
    g8(j, 0x0F); g8(j, opc); modrm_reg(j, d, s);
}
/* movq r64, xmm_x (w 64) or movd r32, xmm_x */
static void fn_from_xmm(uam_jit *j, int r, int x, unsigned w)
{
    g8(j, 0x66); rex(j, w == 64, x >= 8, 0, r >= 8); g8(j, 0x0F); g8(j, 0x7E); modrm_reg(j, x, r);
}
/* a VEX fused multiply-add, form 213 (opc A9 vfmadd, AB vfmsub, AD vfnmadd, AF vfnmsub):
 * xmm_d = +-(xmm_v * xmm_d) +- xmm_s, binary64 (w 64) or binary32 */
static void vfma213(uam_jit *j, unsigned w, uint8_t opc, int d, int v, int s)
{
    g8(j, 0xC4); g8(j, 0xE2); g8(j, (uint8_t)((w == 64 ? 0x80 : 0) | (~v & 15) << 3 | 1));
    g8(j, opc); modrm_reg(j, d, s);
}
/* the two FMA forms of a*b + c with the product's and the addend's signs: the vf* opcode;
 * a negated result is the same sum with both negated (rounded in the mirrored mode) */
static uint8_t fn_fma_opc(const uam_insn *in, bool *np_out, bool *na_out)
{
    const unsigned neg = in->aux >> UAM_F_FMA_SHIFT & 0xFu;
    unsigned np = neg & UAM_FP_NEG_PRODUCT ? 1 : 0, na = neg & UAM_FP_NEG_ADDEND ? 1 : 0;
    if (neg & UAM_FP_NEG_RESULT) {
        np ^= 1;
        na ^= 1;
    }
    if (np_out) {
        *np_out = np;
        *na_out = na;
    }
    return (uint8_t)(0xA9 + 2 * (na | np << 1));
}

/* Rule 4 on the result in rax (its format rw): the exponent field in [lo, hi], else the jae
 * to cold (rcx scratch). */
static void fn_range(uam_jit *j, unsigned rw, unsigned lo, unsigned hi, size_t *cold, unsigned *nc)
{
    rex(j, rw == 64, 0, 0, 0);
    g8(j, 0x8D); modrm_sib(j, RCX, RAX, RAX, 0, 0);                   /* lea rcx, [rax + rax] */
    shift_imm(j, SH_SHR, rw, RCX, rw == 64 ? 53 : 24);
    alu(j, ALU_SUB, 32, RCX, (opnd){ O_IMM, lo, 0, 0 });
    alu(j, ALU_CMP, 32, RCX, (opnd){ O_IMM, hi - lo + 1, 0, 0 });
    cold[(*nc)++] = fn_jcc(j, 0x83);                                /* jae cold */
}

/* The host instruction(s) of insn `in` in round to nearest on xmm0 (a), xmm1 (b), xmm2 (c)
 * or rdx (FFROMI's integer), the result in rax; rule 4 on it. */
static void fn_op(uam_jit *j, const uam_insn *in, size_t *cold, unsigned *nc)
{
    const unsigned W = in->width;
    const uint8_t pfx = W == 64 ? 0xF2 : 0xF3;   /* the sd and ss forms */
    unsigned rw = W;                              /* the result's format */
    switch (in->op) {
    case UAM_OP_FADD: case UAM_OP_FSUB: case UAM_OP_FMUL: case UAM_OP_FDIV: {
        static const uint8_t opc[4] = { 0x58, 0x5C, 0x59, 0x5E };
        sse_rr(j, pfx, opc[in->op - UAM_OP_FADD], 0, 1);
        break;
    }
    case UAM_OP_FSQRT:
        sse_rr(j, pfx, 0x51, 0, 0);                                  /* sqrts? xmm0, xmm0 */
        break;
    case UAM_OP_FMA:   /* vf[n]madd/vf[n]msub213s?: xmm0 = +-(xmm1 * xmm0) +- xmm2 */
        vfma213(j, W, fn_fma_opc(in, NULL, NULL), 0, 1, 2);
        break;
    case UAM_OP_FCVT:
        sse_rr(j, 0xF2, 0x5A, 0, 0);                                 /* cvtsd2ss xmm0, xmm0 */
        rw = 32;
        break;
    case UAM_OP_FFROMI: {
        const bool src64 = (in->aux & UAM_F_I64) || !(in->aux & UAM_F_SIGNED);
        sse_rr(j, 0x66, 0xEF, 0, 0);                                 /* pxor xmm0, xmm0 */
        g8(j, pfx); rex(j, src64, 0, 0, 0);
        g8(j, 0x0F); g8(j, 0x2A); modrm_reg(j, 0, RDX);              /* cvtsi2s? xmm0, rdx */
        const int s = uam_f_scale(in->aux);
        if (s) {   /* times 2^s: exact wherever rule 4 keeps the result */
            mov_imm(j, RAX, W == 64 ? (uint64_t)(1023 + s) << 52 : (uint64_t)(127 + s) << 23);
            fn_to_xmm(j, 1, (opnd){ O_REG, 0, 0, RAX }, W);
            sse_rr(j, pfx, 0x59, 0, 1);                              /* muls? xmm0, xmm1 */
        }
        break;
    }
    default:
        break;
    }
    fn_from_xmm(j, RAX, 0, rw);                                      /* mov? rax, xmm0 */
    /* rule 4: the exponent field 2 to max - 1 */
    fn_range(j, rw, 2, rw == 64 ? 0x7FE : 0xFE, cold, nc);
}

/* The x86's precision of binary32 and binary64 */
#define FN_P(w) ((w) == 64 ? 53u : 24u)

/*
 * Insn `in` in the directed mode rm (fn_dir_ok holds; in a routine, fn_thunk_emit) without
 * touching MXCSR: the host's result s in round to nearest, then the sign of x - s (x the
 * exact result; zero when s is exact) from an exact error term e, and s moved one place
 * where the mode and that sign say (the tail below). Operands as fn_op has them; the
 * result in rax; rule 4 on s, its exponent field in [lo, max - 2] so that the result's is
 * in [lo - 1, max - 1]:
 *
 *   FADD, FSUB      the 2Sum error (a - av) + (b - bv), bv = s - a, av = s - bv (for a - b:
 *                   w = a - s, av = s + w, (a - av) + (w - b)): exact for every finite s
 *                   (no step overflows when s is finite), subnormal included; lo 3
 *   FMUL (64)       fma(a, b, -s) = ab - s; lo p + 3: below, ab - s could lie under half
 *                   the smallest subnormal and round to zero (it is a multiple of
 *                   2^(ea + eb - 2p + 2), and ea + eb >= es - 1); its sign is all that is
 *                   used, and rounding keeps a sign
 *   FDIV            fma(-q, b, a) = a - qb, x - q of b's sign times it; a's exponent field
 *                   at least p + 3 (a - qb is a multiple of 2^(ea - p + 1) or of
 *                   2^(eq + eb - 2p + 2), and eq + eb >= ea - 1)
 *   FSQRT           fma(-s, s, a) = a - s^2, x - s of its sign; a's field at least p + 3
 *                   (2es >= ea - 1)
 *   FMUL (32), and FDIV, FSQRT (32) without a host fused multiply-add: the same op in
 *                   binary64 on the operands widened (exact), d;
 *                   d - s (exact: d and s are within a factor of two). d is x for a
 *                   product, and d == s only if x == s for a quotient or a square root
 *                   (x - s is at least 2^-49 of s there, more than half of binary64's
 *                   place); d != s has the sign of x - s (both rounding to nearest are
 *                   monotonic and fix s)
 *   FMA (32)        P = ab in binary64 (exact), d = +-P +- c and its 2Sum error; d - s when
 *                   it is not zero, else the 2Sum error (then x - s = x - d)
 *   FCVT            d - s widened (exact, both binary64)
 *   FFROMI          n - (integer of s), wrapping at n's width (s = 2^63 or 2^31, out of the
 *                   integer's range, wraps to the right difference); s adjusted, then times
 *                   2^scale (aux's, in xmm12; exact wherever rule 4 keeps the result), rule
 *                   4 on that
 */
static void fn_op_dir(uam_jit *j, const uam_insn *in, unsigned rm, size_t *cold, unsigned *nc)
{
    /* rule 4 on s (format w) as soon as it is there, before its error term */
#define FN_S_CHECK(w) do {                                                                \
        fn_from_xmm(j, RAX, 0, (w));                                                      \
        fn_range(j, (w), lo, ((w) == 64 ? 0x7FF : 0xFF) - 2, cold, nc);                   \
    } while (0)
    const unsigned W = in->width;
    const uint8_t pfx = W == 64 ? 0xF2 : 0xF3;
    const unsigned P = FN_P(W), top = W == 64 ? 0x7FF : 0xFF;
    unsigned rw = W, ew = 64, lo = 3, xsign = 0;   /* e's width; xsign: b's sign into e's */
    int ex = 3;                                     /* the xmm register e is in */
    bool mirror = false;
    switch (in->op) {
    case UAM_OP_FADD:
        sse_rr(j, 0, 0x28, 3, 0);                                    /* movaps xmm3, xmm0 */
        sse_rr(j, pfx, 0x58, 0, 1);                                  /* s = a + b */
        FN_S_CHECK(W);
        sse_rr(j, 0, 0x28, 4, 0); sse_rr(j, pfx, 0x5C, 4, 3);       /* bv = s - a */
        sse_rr(j, 0, 0x28, 5, 0); sse_rr(j, pfx, 0x5C, 5, 4);       /* av = s - bv */
        sse_rr(j, pfx, 0x5C, 3, 5);                                  /* a - av */
        sse_rr(j, 0, 0x28, 5, 1); sse_rr(j, pfx, 0x5C, 5, 4);       /* b - bv */
        sse_rr(j, pfx, 0x58, 3, 5);
        ew = W;
        break;
    case UAM_OP_FSUB:
        sse_rr(j, 0, 0x28, 3, 0);                                    /* movaps xmm3, xmm0 */
        sse_rr(j, pfx, 0x5C, 0, 1);                                  /* s = a - b */
        FN_S_CHECK(W);
        sse_rr(j, 0, 0x28, 4, 3); sse_rr(j, pfx, 0x5C, 4, 0);       /* w = a - s */
        sse_rr(j, 0, 0x28, 5, 0); sse_rr(j, pfx, 0x58, 5, 4);       /* av = s + w */
        sse_rr(j, pfx, 0x5C, 3, 5);                                  /* a - av */
        sse_rr(j, pfx, 0x5C, 4, 1);                                  /* w - b */
        sse_rr(j, pfx, 0x58, 3, 4);
        ew = W;
        break;
    case UAM_OP_FMUL: case UAM_OP_FDIV: case UAM_OP_FSQRT: {
        const uint8_t opc = in->op == UAM_OP_FMUL ? 0x59 : in->op == UAM_OP_FDIV ? 0x5E : 0x51;
        const int src = in->op == UAM_OP_FSQRT ? 0 : 1;
        if (W == 32 && (in->op == UAM_OP_FMUL || !(j->fnative & UAM_JIT_FN_FMA))) {
            sse_rr(j, 0xF3, 0x5A, 3, 0);                             /* cvtss2sd xmm3, xmm0 */
            if (src)
                sse_rr(j, 0xF3, 0x5A, 4, 1);                         /* cvtss2sd xmm4, xmm1 */
            sse_rr(j, 0xF3, opc, 0, src);                            /* s */
            FN_S_CHECK(32);
            sse_rr(j, 0xF2, opc, 3, in->op == UAM_OP_FSQRT ? 3 : 4); /* d */
            sse_rr(j, 0xF3, 0x5A, 5, 0);                             /* cvtss2sd xmm5, xmm0 */
            sse_rr(j, 0xF2, 0x5C, 3, 5);                             /* d - s */
            break;
        }
        if (in->op != UAM_OP_FMUL) {   /* a's exponent field at least p + 3 */
            fn_from_xmm(j, RAX, 0, W);
            alu_rr(j, ALU_ADD, W, RAX, RAX);
            shift_imm(j, SH_SHR, W, RAX, W == 64 ? 53 : 24);
            alu(j, ALU_CMP, 32, RAX, (opnd){ O_IMM, P + 3, 0, 0 });
            cold[(*nc)++] = fn_jcc(j, 0x82);                        /* jb cold */
        } else {
            lo = P + 3;
        }
        sse_rr(j, 0, 0x28, 3, 0);                                    /* movaps xmm3, xmm0 */
        sse_rr(j, pfx, opc, 0, src);                                 /* s */
        FN_S_CHECK(W);
        if (in->op == UAM_OP_FMUL) {
            vfma213(j, W, 0xAB, 3, 1, 0);                            /* xmm3 = b * a - s */
        } else {
            sse_rr(j, 0, 0x28, 4, 0);                                /* movaps xmm4, xmm0 */
            vfma213(j, W, 0xAD, 4, src == 1 ? 1 : 0, 3);            /* xmm4 = a - b * q, a - s * s */
            ex = 4;
            xsign = in->op == UAM_OP_FDIV;
        }
        ew = W;
        break;
    }
    case UAM_OP_FMA: {   /* binary32 */
        bool np, na;
        const uint8_t opc = fn_fma_opc(in, &np, &na);
        mirror = (in->aux >> UAM_F_FMA_SHIFT & UAM_FP_NEG_RESULT) != 0;
        sse_rr(j, 0xF3, 0x5A, 3, 0);                                 /* a, b, c in binary64 */
        sse_rr(j, 0xF3, 0x5A, 4, 1);
        sse_rr(j, 0xF3, 0x5A, 5, 2);
        vfma213(j, 32, opc, 0, 1, 2);                                /* s */
        FN_S_CHECK(32);
        sse_rr(j, 0xF2, 0x59, 3, 4);                                 /* P = ab, exact */
        if (np) {
            sse_rr(j, 0x66, 0xEF, 4, 4); sse_rr(j, 0xF2, 0x5C, 4, 3); sse_rr(j, 0, 0x28, 3, 4);
        }
        if (na) {
            sse_rr(j, 0x66, 0xEF, 4, 4); sse_rr(j, 0xF2, 0x5C, 4, 5); sse_rr(j, 0, 0x28, 5, 4);
        }
        sse_rr(j, 0, 0x28, 4, 3); sse_rr(j, 0xF2, 0x58, 4, 5);      /* d = P + C */
        sse_rr(j, 0, 0x28, 6, 4); sse_rr(j, 0xF2, 0x5C, 6, 3);      /* bv = d - P */
        sse_rr(j, 0, 0x28, 7, 4); sse_rr(j, 0xF2, 0x5C, 7, 6);      /* av = d - bv */
        sse_rr(j, 0xF2, 0x5C, 3, 7);                                 /* P - av */
        sse_rr(j, 0xF2, 0x5C, 5, 6);                                 /* C - bv */
        sse_rr(j, 0xF2, 0x58, 3, 5);                                 /* the 2Sum error */
        sse_rr(j, 0xF3, 0x5A, 5, 0);                                 /* s in binary64 */
        sse_rr(j, 0xF2, 0x5C, 4, 5);                                 /* d - s */
        ex = -1;   /* e = d - s, or the error where that is zero: into rdx below */
        break;
    }
    case UAM_OP_FCVT:
        sse_rr(j, 0, 0x28, 3, 0);                                    /* movaps xmm3, xmm0 */
        sse_rr(j, 0xF2, 0x5A, 0, 0);                                 /* cvtsd2ss xmm0, xmm0 */
        FN_S_CHECK(32);
        sse_rr(j, 0xF3, 0x5A, 4, 0);                                 /* cvtss2sd xmm4, xmm0 */
        sse_rr(j, 0xF2, 0x5C, 3, 4);                                 /* d - s */
        rw = 32;
        break;
    case UAM_OP_FFROMI: {
        const bool src64 = (in->aux & UAM_F_I64) || !(in->aux & UAM_F_SIGNED);
        sse_rr(j, 0x66, 0xEF, 0, 0);                                 /* pxor xmm0, xmm0 */
        g8(j, pfx); rex(j, src64, 0, 0, 0);
        g8(j, 0x0F); g8(j, 0x2A); modrm_reg(j, 0, RDX);              /* cvtsi2s? xmm0, rdx */
        g8(j, pfx); rex(j, src64, 1, 0, 0);
        g8(j, 0x0F); g8(j, 0x2C); modrm_reg(j, R11, 0);              /* cvtts?2si r11, xmm0 */
        alu_rr(j, ALU_SUB, src64 ? 64 : 32, RDX, R11);               /* n - its value */
        ew = src64 ? 64 : 32;
        ex = -2;   /* e in rdx already */
        break;
    }
    default:
        break;
    }
    if (in->op == UAM_OP_FFROMI)
        fn_from_xmm(j, RAX, 0, rw);                                  /* s (else there) */
    if (ex >= 0) {
        fn_from_xmm(j, RDX, ex, ew);
    } else if (ex == -1) {   /* FMA: d - s, or the 2Sum error where that is zero */
        fn_from_xmm(j, RDX, 4, 64);
        fn_from_xmm(j, R11, 3, 64);
        mov_rr(j, RCX, RDX);
        alu_rr(j, ALU_ADD, 64, RCX, RCX);
        rex(j, 1, 0, 0, 1); g8(j, 0x0F); g8(j, 0x44); modrm_reg(j, RDX, R11); /* cmovz rdx, r11 */
    }
    if (xsign)   /* b, for its sign */
        fn_from_xmm(j, R11, 1, W);
    /*
     * rax = s, rdx = e (ew bits): the result is s or its neighbour on x's side, one place up
     * in magnitude where e's sign is s's (x beyond s), down where it is not. The mode (env's,
     * mirrored for a negated fused result) steps toward that neighbour where e is not zero
     * and: toward zero, x lies below s in magnitude; up, x lies above s in value (e > 0);
     * down, below it (e < 0). Up, an inexact positive result is above x in magnitude, and
     * down a negative one, stepped or not: what the core records as ROUNDED_UP, so acc must
     * hold it (rule 5's other half), else cold. Toward zero never rounds up in magnitude.
     * Branch-free but for that test: nz = e != 0, se and ss the signs, cond whether the
     * mode steps.
     */
    unsigned mm = rm;
    if (mirror && rm != UAM_FP_RTZ)
        mm ^= UAM_FP_RUP ^ UAM_FP_RDN;
    rex(j, ew == 64, 0, 0, 0);
    g8(j, 0x8D); modrm_sib(j, RCX, RDX, RDX, 0, 0);                  /* lea rcx, [rdx + rdx] */
    rex(j, 1, 0, 0, 0); g8(j, 0xF7); modrm_reg(j, 3, RCX);           /* neg rcx: CF = nz */
    alu_rr(j, ALU_SBB, 32, RCX, RCX);                                /* ecx = -nz */
    shift_imm(j, SH_SHR, ew, RDX, ew - 1);                           /* se */
    if (xsign) {   /* FDIV: x - q has the sign of a - qb times b's */
        shift_imm(j, SH_SHR, W, R11, W - 1);
        alu_rr(j, ALU_XOR, 32, RDX, R11);
    }
    mov_rr(j, R11, RAX);
    shift_imm(j, SH_SHR, rw, R11, rw - 1);                           /* ss */
    if (mm == UAM_FP_RTZ) {   /* cond = (se != ss) & nz: down in magnitude */
        alu_rr(j, ALU_XOR, 32, RDX, R11);
        alu_rr(j, ALU_AND, 32, RDX, RCX);
        alu_rr(j, ALU_SUB, 64, RAX, RDX);
    } else {
        if (mm == UAM_FP_RUP)
            alu(j, ALU_XOR, 32, RDX, (opnd){ O_IMM, 1, 0, 0 });      /* e > 0 */
        alu_rr(j, ALU_AND, 32, RDX, RCX);                            /* cond */
        alu_rr(j, ALU_AND, 32, R11, RDX);                            /* cond & ss */
        if (mm == UAM_FP_RUP) {   /* + cond - 2 (cond & ss) */
            alu_rr(j, ALU_ADD, 64, RAX, RDX);
            alu_rr(j, ALU_SUB, 64, RAX, R11);
            alu_rr(j, ALU_SUB, 64, RAX, R11);
        } else {                  /* - cond + 2 (cond & ss) */
            alu_rr(j, ALU_SUB, 64, RAX, RDX);
            alu_rr(j, ALU_ADD, 64, RAX, R11);
            alu_rr(j, ALU_ADD, 64, RAX, R11);
        }
        /* ROUNDED_UP: cold where nz, ss is 0 (up) or 1 (down) and acc lacks it (the
         * result's sign is s's) */
        mov_rr(j, R11, RAX);
        shift_imm(j, SH_SHR, rw, R11, rw - 1);
        if (mm == UAM_FP_RUP)
            alu(j, ALU_XOR, 32, R11, (opnd){ O_IMM, 1, 0, 0 });
        alu_rr(j, ALU_AND, 32, R11, RCX);
        const int32_t acc = CPU(fp) + (int32_t)offsetof(uam_cpu_fp, acc);
        rex(j, 0, 0, 0, 1); g8(j, 0xF6); modrm_mem(j, 0, R14, acc);
        g8(j, (uint8_t)UAM_FP_ROUNDED_UP);                           /* test byte acc, imm8 */
        g8(j, 0x0F); g8(j, 0x94); g8(j, 0xC2);                       /* setz dl */
        g8(j, 0x44); g8(j, 0x20); g8(j, 0xDA);                       /* and dl, r11b */
        cold[(*nc)++] = fn_jcc(j, 0x85);                            /* jnz cold */
    }
    if (in->op == UAM_OP_FFROMI) {   /* times 2^scale (aux in xmm12): exact where rule 4 keeps it */
        fn_from_xmm(j, RCX, 12, 32);
        shift_imm(j, SH_SHR, 32, RCX, 8);
        g8(j, 0x0F); g8(j, 0xBE); g8(j, 0xC9);                       /* movsx ecx, cl */
        alu(j, ALU_ADD, 32, RCX, (opnd){ O_IMM, W == 64 ? 1023 : 127, 0, 0 });
        shift_imm(j, SH_SHL, W, RCX, W == 64 ? 52 : 23);
        fn_to_xmm(j, 1, (opnd){ O_REG, 0, 0, RCX }, W);
        fn_to_xmm(j, 0, (opnd){ O_REG, 0, 0, RAX }, W);
        sse_rr(j, pfx, 0x59, 0, 1);                                  /* muls? xmm0, xmm1 */
        fn_from_xmm(j, RAX, 0, W);
        fn_range(j, W, 2, top - 1, cold, nc);
    }
#undef FN_S_CHECK
}

/* FCVT's WIDEN: the binary32 result in rax as the binary64 of the same value. */
static void fn_widen(uam_jit *j, const uam_insn *in, bool dir)
{
    if (in->op == UAM_OP_FCVT && (in->aux & UAM_F_WIDEN)) {
        if (dir)
            fn_to_xmm(j, 0, (opnd){ O_REG, 0, 0, RAX }, 32);
        sse_rr(j, 0xF3, 0x5A, 0, 0);                                 /* cvtss2sd xmm0, xmm0 */
        fn_from_xmm(j, RAX, 0, 64);                                  /* movq rax, xmm0 */
    }
}

/* Rules 5 and 6 and the operands into xmm0..2 (rdx for FFROMI), then fn_op: insn i in
 * round to nearest; o: where its operands a, b, c and env are (fn_opnds). */
static void fn_seq(uam_jit *j, const uam_block *blk, uint32_t i, const jit_fop *f, const opnd *o,
                   size_t *cold, unsigned *nc)
{
    const uam_insn *in = &blk->insn[i];
    const unsigned W = in->width;
    const int32_t acc = CPU(fp) + (int32_t)offsetof(uam_cpu_fp, acc);
    /* rule 5: (~acc & (INEXACT | ROUNDED_UP)) == 0 */
    rex(j, 0, 0, 0, 1); g8(j, 0x8B); modrm_mem(j, RAX, R14, acc);   /* mov eax, acc */
    g8(j, 0xF7); g8(j, 0xD0);                                        /* not eax */
    g8(j, 0xA8); g8(j, (uint8_t)(UAM_FP_INEXACT | UAM_FP_ROUNDED_UP)); /* test al, imm8 */
    cold[(*nc)++] = fn_jcc(j, 0x85);                                /* jnz cold */
    if (in->op == UAM_OP_FFROMI) {
        load(j, RDX, o[0], f->aw);
    } else {
        const uam_ref ops[3] = { f->a, f->b, f->c };
        for (unsigned k = 0; k < 3; k++)
            if (!uam_ref_is_none(ops[k]) && in->op != UAM_OP_FCVT && o[k].kind != O_IMM)
                fn_low_check(j, o[k], W, cold, nc);                  /* rule 6 */
        for (unsigned k = 0; k < 3; k++)
            if (!uam_ref_is_none(ops[k]))
                fn_to_xmm(j, (int)k, o[k], W);
    }
    fn_op(j, in, cold, nc);
    fn_widen(j, in, false);
}

/*
 * The directed modes' code is shared (jit_host_stubs puts it at the start of the arena,
 * where it stays in the caches): one routine per form, jc->fthunk[fn_thunk(...)], called
 * with the operands in xmm0..2 (FFROMI's integer in rdx), env in ecx and aux in eax; it
 * returns the op's result in rax. In it: rule 2 (env's rounding field 1 to 3), rule 5's
 * INEXACT, rule 6 on the float operands, then fn_op_dir in that mode; where a rule fails,
 * the core's call, as the reference path makes it (saving the pool's caller-saved
 * registers around it, and counting it under uam_jit_fp_count). It clobbers rax, rcx, rdx,
 * r11 and xmm0..12, as the inline code does rax..r11 (the V ops', which alone keep values in
 * xmm registers between ops, know that an F op takes them: jit_vop_after). A block gives
 * each op the call alone: the bytes it runs per op are few.
 */
static int fn_thunk(const uam_jit *j, const uam_insn *in)
{
    if (!fn_dir_ok(j, in))
        return -1;
    switch (in->op) {
    case UAM_OP_FADD: case UAM_OP_FSUB: case UAM_OP_FMUL: case UAM_OP_FDIV: case UAM_OP_FSQRT:
        return 2 * (in->op - UAM_OP_FADD) + (in->width == 64);
    case UAM_OP_FMA:   /* binary32: by the negations */
        return 10 + (int)(in->aux >> UAM_F_FMA_SHIFT & 7);
    case UAM_OP_FCVT:   /* and with WIDEN */
        return (in->aux & UAM_F_WIDEN) ? 25 : 18;
    case UAM_OP_FFROMI:   /* by the integer: signed 32, signed 64, unsigned 32 */
        return 19 + 3 * (in->width == 64)
               + ((in->aux & UAM_F_SIGNED) ? ((in->aux & UAM_F_I64) ? 1 : 0) : 2);
    default:
        return -1;
    }
}

/* The routine of a form (fn_thunk), given an insn of the form `in` */
static void fn_thunk_emit(uam_jit *j, const uam_insn *in)
{
    size_t cold[64];
    unsigned nc = 0;
    const unsigned W = in->width;
    const unsigned n = in->op == UAM_OP_FSQRT || in->op == UAM_OP_FCVT ? 1
                       : in->op == UAM_OP_FMA ? 3 : 2;   /* float operands */
    const int32_t acc = CPU(fp) + (int32_t)offsetof(uam_cpu_fp, acc);
    /* the arguments kept for the core: a, b, c in xmm8..10, env in xmm11, aux in xmm12 */
    if (in->op == UAM_OP_FFROMI) {
        fn_to_xmm(j, 8, (opnd){ O_REG, 0, 0, RDX }, 64);
    } else {
        for (unsigned k = 0; k < n; k++) {
            g8(j, 0x44); g8(j, 0x0F); g8(j, 0x28); g8(j, (uint8_t)(0xC0 | k << 3 | k)); /* movaps xmm8+k, xmmk */
        }
    }
    fn_to_xmm(j, 11, (opnd){ O_REG, 0, 0, RCX }, 32);
    fn_to_xmm(j, 12, (opnd){ O_REG, 0, 0, RAX }, 32);
    alu(j, ALU_AND, 32, RCX, (opnd){ O_IMM, 7, 0, 0 });
    alu(j, ALU_CMP, 32, RCX, (opnd){ O_IMM, UAM_FP_RUP, 0, 0 });
    const size_t to_rtz = jcc_fwd(j, 0x82);                          /* jb: toward zero */
    const size_t to_rup = jcc_fwd(j, 0x84);                          /* je: up */
    alu(j, ALU_CMP, 32, RCX, (opnd){ O_IMM, UAM_FP_RDN, 0, 0 });
    cold[nc++] = fn_jcc(j, 0x85);                                    /* 0, 4 to 7: cold */
    static const unsigned mode[3] = { UAM_FP_RDN, UAM_FP_RTZ, UAM_FP_RUP };
    for (unsigned m = 0; m < 3; m++) {
        if (mode[m] == UAM_FP_RTZ)
            patch(j, to_rtz);
        else if (mode[m] == UAM_FP_RUP)
            patch(j, to_rup);
        rex(j, 0, 0, 0, 1); g8(j, 0xF6); modrm_mem(j, 0, R14, acc);
        g8(j, (uint8_t)UAM_FP_INEXACT);                              /* test byte acc, imm8 */
        cold[nc++] = fn_jcc(j, 0x84);                                /* jz cold */
        if (in->op != UAM_OP_FCVT && in->op != UAM_OP_FFROMI) {      /* rule 6 */
            for (unsigned k = 0; k < n; k++) {
                fn_from_xmm(j, RAX, (int)k, W);
                fn_low_check(j, (opnd){ O_REG, 0, 0, RAX }, W, cold, &nc);
            }
        }
        fn_op_dir(j, in, mode[m], cold, &nc);
        fn_widen(j, in, true);
        g8(j, 0xC3);                                                 /* ret */
    }
    /* cold: the core's call (emit_fop_call's arguments) */
    for (unsigned k = 0; k < nc; k++)
        fn_patch(j, cold[k]);
    g8(j, 0x80); modrm_mem(j, 7, RBX, OFF(fp_counting)); g8(j, 0);  /* cmp byte [counting], 0 */
    const size_t no_count = jcc_fwd(j, 0x84);
    rex(j, 1, 0, 0, 0); g8(j, 0xFF); modrm_mem(j, 0, RBX, OFF(fp_cold)); /* inc [fp_cold] */
    patch(j, no_count);
    g8(j, 0x56); g8(j, 0x57);                                        /* push rsi, rdi */
    g8(j, 0x41); g8(j, 0x50); g8(j, 0x41); g8(j, 0x51); g8(j, 0x41); g8(j, 0x52); /* r8..r10 */
    static const int argr[3] = { RDX, RCX, R8 };
    for (unsigned k = 0; k < (in->op == UAM_OP_FFROMI ? 1 : n); k++)
        fn_from_xmm(j, argr[k], 8 + (int)k, 64);
    fn_from_xmm(j, RSI, 11, 32);                                     /* env */
    fn_from_xmm(j, R9, 12, 32);                                      /* aux */
    lea_disp(j, 64, RDI, R14, CPU(fp));                              /* rdi = &cpu->fp */
    call_bridge_(j, (const void *)uam_fpj_entry((uam_opcode)in->op, W, in->aux), "fp_cold");
    g8(j, 0x41); g8(j, 0x5A); g8(j, 0x41); g8(j, 0x59); g8(j, 0x41); g8(j, 0x58); /* pop r10..r8 */
    g8(j, 0x5F); g8(j, 0x5E);                                        /* pop rdi, rsi */
    g8(j, 0xC3);                                                     /* ret */
}

/* Every form's routine (jit_host_stubs), its offset in off[] (0: none) */
static void fn_thunks(uam_jit *j, size_t off[UAM_JIT_FTHUNKS])
{
    for (unsigned t = 0; t < UAM_JIT_FTHUNKS; t++)
        off[t] = 0;
    if (!(j->fnative & UAM_JIT_FN_ON))
        return;
    static const uint8_t ops[5] = { UAM_OP_FADD, UAM_OP_FSUB, UAM_OP_FMUL, UAM_OP_FDIV,
                                    UAM_OP_FSQRT };
    uam_insn forms[UAM_JIT_FTHUNKS];
    unsigned n = 0;
    for (unsigned k = 0; k < 5; k++)
        for (unsigned w = 32; w <= 64; w += 32)
            forms[n++] = (uam_insn){ .op = ops[k], .width = (uint8_t)w };
    for (unsigned neg = 0; neg < 8; neg++)
        forms[n++] = (uam_insn){ .op = UAM_OP_FMA, .width = 32, .aux = neg << UAM_F_FMA_SHIFT };
    forms[n++] = (uam_insn){ .op = UAM_OP_FCVT, .width = 64 };
    forms[n++] = (uam_insn){ .op = UAM_OP_FCVT, .width = 64, .aux = UAM_F_WIDEN };
    static const uint32_t src[3] = { UAM_F_SIGNED, UAM_F_SIGNED | UAM_F_I64, 0 };
    for (unsigned w = 32; w <= 64; w += 32)
        for (unsigned k = 0; k < 3; k++)
            forms[n++] = (uam_insn){ .op = UAM_OP_FFROMI, .width = (uint8_t)w, .aux = src[k] };
    for (unsigned k = 0; k < n; k++) {
        const int t = fn_thunk(j, &forms[k]);
        if (t < 0)
            continue;
        while (j->n & 15)
            g8(j, 0xCC);
        off[t] = j->n;
        fn_thunk_emit(j, &forms[k]);
    }
}

/* Insn i in a directed mode (fn_thunk gives it a routine): the operands into xmm0..2 (rdx
 * for FFROMI), env into ecx, aux into eax, and the call; the result in rax. */
static void fn_dir_call(uam_jit *j, const uam_block *blk, uint32_t i, const jit_fop *f,
                        const opnd *o)
{
    const uam_insn *in = &blk->insn[i];
    if (in->op == UAM_OP_FFROMI) {
        load(j, RDX, o[0], f->aw);
    } else {
        const uam_ref ops[3] = { f->a, f->b, f->c };
        for (unsigned k = 0; k < 3; k++)
            if (!uam_ref_is_none(ops[k]))
                fn_to_xmm(j, (int)k, o[k], in->width);   /* an immediate through rax */
    }
    load(j, RCX, o[3], 32);
    g8(j, 0xB8); g32(j, in->aux);                                    /* mov eax, aux */
    g8(j, 0xE8);                                                     /* call routine (rel32) */
    if (jit_grow(j, &j->frel, &j->cap_frel, j->n_frel + 1, sizeof(*j->frel)))
        j->frel[j->n_frel++] = (__typeof__(*j->frel)){ (uint32_t)j->n, (uint32_t)fn_thunk(j, in) };
    else
        j->overflow = true;
    g32(j, 0);
}

/* Where insn i's operands a, b, c and env are (an absent one: immediate 0), their registers
 * given in reg (-1: none, so a slot or an immediate). */
static void fn_opnds(const uam_block *blk, const jit_fop *f, unsigned W, const int8_t *reg,
                     opnd *o)
{
    const uam_ref r[4] = { f->a, f->b, f->c, f->env };
    const unsigned w[4] = { f->aw, W, W, 32 };
    for (unsigned k = 0; k < 4; k++) {
        if (uam_ref_is_none(r[k]))
            o[k] = (opnd){ O_IMM, 0, 0, 0 };
        else if (uam_ref_is_imm(r[k]))
            o[k] = (opnd){ O_IMM, blk->imm[uam_ref_index(r[k])] & uam_mask(w[k]), 0, 0 };
        else if (reg[k] >= 0)
            o[k] = (opnd){ O_REG, 0, 0, reg[k] };
        else
            o[k] = (opnd){ O_MEM, 0, (int32_t)(8 * r[k]), 0 };
    }
}

/* emit_fop_native's code, with rel8 branches where j->fn_short (j->fn_bad if one cannot
 * reach) */
static void fn_native(uam_jit *j, const uam_block *blk, uint32_t i, const jit_fop *f)
{
    size_t cold[16];
    unsigned nc = 0;
    const uam_insn *in = &blk->insn[i];
    const bool env_reg = !uam_ref_is_none(f->env) && !uam_ref_is_imm(f->env);
    const unsigned imm_rm = uam_ref_is_imm(f->env) ? blk->imm[uam_ref_index(f->env)] & 7 : 0;
    const uam_ref r[4] = { f->a, f->b, f->c, f->env };
    int8_t reg[4];
    for (unsigned k = 0; k < 4; k++)
        reg[k] = (int8_t)(uam_ref_is_none(r[k]) || uam_ref_is_imm(r[k]) ? -1 : j->reg_of[r[k]]);
    opnd o[4];
    fn_opnds(blk, f, in->width, reg, o);
    if (imm_rm) {   /* a directed mode, known now: the routine does it all */
        fn_dir_call(j, blk, i, f, o);
        return;
    }
    size_t to_dir = 0, join_dir = 0;
    const bool dir = env_reg && fn_thunk(j, in) >= 0;
    if (env_reg) {   /* rule 2 at run time: env's rounding field zero, else directed */
        if (o[3].kind == O_REG) {
            rex_rb(j, 0, o[3].reg, true); g8(j, 0xF6); modrm_reg(j, 0, o[3].reg); g8(j, 0x07);
        } else {
            g8(j, 0xF6); modrm_mem(j, 0, RBP, o[3].disp); g8(j, 0x07);  /* test byte [env], 7 */
        }
        to_dir = fn_jcc(j, 0x85);                                    /* jnz directed */
        if (!dir)    /* no routine for the form: the reference path */
            cold[nc++] = to_dir;
    }
    fn_seq(j, blk, i, f, o, cold, &nc);
    const size_t join = fn_jcc(j, 0xE9);
    if (dir) {   /* the directed modes: the call to the form's routine */
        fn_patch(j, to_dir);
        fn_dir_call(j, blk, i, f, o);
        join_dir = fn_jcc(j, 0xE9);
    }
    for (unsigned k = 0; k < nc; k++)
        fn_patch(j, cold[k]);
    /* cold: the reference path */
    if (j->fnative & UAM_JIT_FN_COUNT) {   /* tests only: a chain of stores to one place */
        rex(j, 1, 0, 0, 0); g8(j, 0xFF); modrm_mem(j, 0, RBX, OFF(fp_cold)); /* inc [fp_cold] */
    }
    emit_fop_call(j, blk, i, f);
    fn_patch(j, join);
    if (dir)
        fn_patch(j, join_dir);
}

/* Insn i natively (fop_native holds), its result into rd: in round to nearest, or in a
 * directed mode (an immediate env's) alone. With env in a register or slot a directed mode
 * branches past the round-to-nearest code and the cold path to its call, which ends at the
 * join: the code round to nearest runs through is the same either way. Short branches
 * where they reach, else the same with rel32 ones. */
static void emit_fop_native(uam_jit *j, const uam_block *blk, uint32_t i, int rd, const jit_fop *f)
{
    const size_t at = j->n;
    const uint32_t at_frel = j->n_frel;
    j->fn_short = true;
    j->fn_bad = false;
    fn_native(j, blk, i, f);
    if (j->fn_bad) {
        j->n = at;
        j->n_frel = at_frel;
        j->fn_short = false;
        fn_native(j, blk, i, f);
    }
    j->fn_short = false;
    if (rd != RAX)
        mov_rr(j, rd, RAX);
}

static __attribute__((noinline, cold)) void emit_fop(uam_jit *j, const uam_block *blk,
                                                     uint32_t i, int rd)
{
    jit_fop f;
    jit_fop_args(blk, i, &f);
    if (fop_native(j, blk, i, &f)) {
        emit_fop_native(j, blk, i, rd, &f);
        return;
    }
    emit_fop_call(j, blk, i, &f);
    if (rd != RAX)
        mov_rr(j, rd, RAX);
}

/*
 * A V op (docs/uam-isa.md section 7.9): host vector instructions (jit_x86_vop.c), or where
 * the host has none for it a call of its function in vop.c on the addresses of its slots,
 * fn(d, a, b, c, imm), and its summary, if it has one, into rd. No bridge, as an F op's call
 * is none: nothing but the slots is touched and nothing fails. The arguments are no temps,
 * so nothing is moved before they are written. Those the operation does not read are left as
 * they are.
 */
static __attribute__((noinline, cold)) void emit_vop(uam_jit *j, const uam_insn *in, int rd)
{
    if (jit_vop_native(j, in, rd))
        return;
    static const int arg[4] = { RDI, RSI, RDX, RCX };
    const uam_vopinfo *vi = &uam_vopinfo_table[uam_vop_kind(in)];
    const uam_vop_entry *e = uam_vop_entry_of(in);
    jit_ra_save(j, false);
    for (unsigned k = 0; k <= vi->n_src; k++)
        lea_disp(j, 64, arg[k], R15, (int32_t)uam_vop_slot(in, k));
    if (vi->imm != UAM_VI_NONE)
        mov_imm(j, R8, uam_vop_imm(in));
    call_bridge_(j, (const void *)e->fn, e->name);
    jit_ra_save(j, true);
    jit_vop_called(j, in);
    if (!uam_ref_is_none(in->dst))
        mov_rr32(j, rd, RAX);
}

/* Store a block result into jc and jump to the epilogue. */
static void set_res_pc(uam_jit *j, uint32_t kind, const uam_block *blk, uam_ref target, unsigned aw)
{
    load_operand(j, RAX, blk, target, aw);
    st_mem(j, RAX, RBX, RES(pc));
    g8(j, 0xC7); modrm_mem(j, 0, RBX, RES(kind)); g32(j, kind);  /* mov dword[jc+res.kind], kind */
}
static void set_res_pc_imm(uam_jit *j, uint32_t kind, uint64_t pc)
{
    if (fits_s32(pc)) {
        g8(j, 0x48); g8(j, 0xC7); modrm_mem(j, 0, RBX, RES(pc)); g32(j, (uint32_t)pc); /* mov qword */
    } else {
        mov_imm(j, RAX, pc);
        st_mem(j, RAX, RBX, RES(pc));
    }
    g8(j, 0xC7); modrm_mem(j, 0, RBX, RES(kind)); g32(j, kind);
}

/*
 * An EXIT to `target` (its pc operand): jump straight into the next block if its link is
 * current and the run loop has nothing to do (jit.h); else store the block's result,
 * res = (NEXT, pc), and go to the epilogue. Only those ways out store the result: a
 * chained jump leaves none behind. A miss also records the slot in jc->link_slot so
 * uam_jit_run can link it. For a constant target the slot only ever links that pc, and
 * the path taken reads its two fields rip-relative. A computed one's slot caches its
 * first target of the epoch (compared against the pc, in rcx); any other target is
 * looked up in, and on a miss linked into, the jump table.
 */
static void emit_chain(uam_jit *j, const uam_block *blk, uam_ref target, unsigned aw,
                       size_t *epi, unsigned *n_epi)
{
    const bool fixed = uam_ref_is_imm(target);
    const uint64_t pc = fixed ? blk->imm[uam_ref_index(target)] & uam_mask(blk->addr_width) : LINK_NONE;
    size_t miss[4];
    unsigned n_miss = 0;
    j->slot_pc[j->n_slots++] = pc;
    if (!fixed)
        load_operand(j, RCX, blk, target, aw);                      /* rcx = the target pc */
    /* if (icount >= icount_stop (exit request or deadline)) goto out */
    size_t stop;
    if (j->cyc && j->cp) {   /* the cycle form: settled, the test is the next one's start */
        icount_add(j, j->ck);
        r13_add(j, j->cp, false);
        stop = jcc_fwd(j, 0x8D);                                    /* jge */
    } else {
        if (j->cyc)
            icount_add(j, j->ck);
        g8(j, 0x4D); g8(j, 0x85); g8(j, 0xED);                      /* test r13, r13 */
        stop = jcc_fwd(j, 0x89);                                    /* jns */
    }
    /* if (!chain_left--) goto spent: the hop is counted here, and given back on a miss */
    const size_t hop = j->n;
    g8(j, 0x83); modrm_mem(j, 5, RBX, OFF(chain_left)); g8(j, 1);   /* sub dword [chain_left], 1 */
    const size_t spent = jcc_fwd(j, 0x82);                          /* jb */
    if (fixed) {
        /* the link: a direct jump, to the next block's body once linked (jit_host_link),
         * until then to the miss path right after it */
        g8(j, 0xE9);                                                /* jmp rel32 */
        j->slot_site[j->n_slots - 1] = j->n;
        g32(j, 0);
        g8(j, 0x48); g8(j, 0x8D); g8(j, 0x05);                      /* lea rax, [rip + slot] */
        jit_slot_ref(j, j->n, 0); g32(j, 0);
    } else {
        g8(j, 0x48); g8(j, 0x8D); g8(j, 0x05);                      /* lea rax, [rip + slot] */
        jit_slot_ref(j, j->n, 0); g32(j, 0);
        ld_mem(j, RDX, RBX, OFF(epoch));
        rex(j, 1, 0, 0, 0); g8(j, 0x3B); modrm_mem(j, RCX, RAX, SLOT(pc));       /* cmp rcx, [slot.pc] */
        size_t other = jcc_fwd(j, 0x85);
        rex(j, 1, 0, 0, 0); g8(j, 0x3B); modrm_mem(j, RDX, RAX, SLOT(epoch));    /* cmp rdx, [slot.epoch] */
        miss[n_miss++] = jcc_fwd(j, 0x85);
        g8(j, 0xFF); modrm_mem(j, 4, RAX, SLOT(entry));             /* jmp [slot.entry] */
        /* Another target: if the slot is unused this epoch, link it there. */
        patch(j, other);
        rex(j, 1, 0, 0, 0); g8(j, 0x3B); modrm_mem(j, RDX, RAX, SLOT(epoch));    /* cmp rdx, [slot.epoch] */
        miss[n_miss++] = jcc_fwd(j, 0x85);
        /* rax = &jtab[(uint32_t)(pc * JTAB_HASH) >> (32 - bits)] */
        g8(j, 0x69); g8(j, 0xC1); g32(j, JTAB_HASH);                    /* imul eax, ecx, JTAB_HASH */
        g8(j, 0xC1); g8(j, 0xE8); g8(j, (uint8_t)(32 - j->jtab_bits));  /* shr eax, 32 - bits */
        g8(j, 0x48); g8(j, 0x8D); g8(j, 0x04); g8(j, 0x40);             /* lea rax, [rax + rax*2] */
        _Static_assert(sizeof(jit_slot) == 24, "the jump table index is scaled by 24");
        g8(j, 0x48); g8(j, 0x8D); g8(j, 0x84); g8(j, 0xC3);             /* lea rax, [rbx + rax*8 + jtab] */
        g32(j, (uint32_t)OFF(jtab));
        rex(j, 1, 0, 0, 0); g8(j, 0x3B); modrm_mem(j, RCX, RAX, SLOT(pc));       /* cmp rcx, [e.pc] */
        miss[n_miss++] = jcc_fwd(j, 0x85);
        rex(j, 1, 0, 0, 0); g8(j, 0x3B); modrm_mem(j, RDX, RAX, SLOT(epoch));    /* cmp rdx, [e.epoch] */
        miss[n_miss++] = jcc_fwd(j, 0x85);
        g8(j, 0xFF); modrm_mem(j, 4, RAX, SLOT(entry));             /* jmp [e.entry] */
        for (unsigned k = 0; k < n_miss; k++)
            patch(j, miss[k]);
    }
    /* a miss: no hop after all; rax = the slot, or the jump table entry, to link */
    g8(j, 0xFF); modrm_mem(j, 0, RBX, OFF(chain_left));             /* inc dword [chain_left] */
    st_mem(j, RAX, RBX, OFF(link_slot));
    const size_t missed = jmp_fwd(j);
    patch(j, spent);
    if (j->cyc) {   /* the cycle form: a budget under the instruction bound may be refilled */
        if (!fixed)
            st_mem(j, RCX, RBX, OFF(scratch));                      /* keep the target pc */
        mov_rr(j, RDI, RBX);
        call_bridge(j, jit_br_refill);
        if (!fixed)
            ld_mem(j, RCX, RBX, OFF(scratch));
        g8(j, 0x85); modrm_reg(j, RAX, RAX);                        /* test eax, eax */
        const size_t again = jcc_fwd(j, 0x85);                      /* jnz hop */
        const int32_t rel = (int32_t)hop - (int32_t)(again + 4);
        if (again + 4 <= CBUF_MAX)
            memcpy(&j->cb[again], &rel, 4);
    }
    g8(j, 0xC7); modrm_mem(j, 0, RBX, OFF(chain_left)); g32(j, 0);  /* chain_left = 0 again */
    patch(j, stop);
    patch(j, missed);
    /* out: res = (NEXT, pc) */
    if (fixed) {
        set_res_pc_imm(j, UAM_BR_NEXT, pc);
    } else {
        st_mem(j, RCX, RBX, RES(pc));
        g8(j, 0xC7); modrm_mem(j, 0, RBX, RES(kind)); g32(j, UAM_BR_NEXT);
    }
    epi[(*n_epi)++] = jmp_fwd(j);
}

/*
 * Pure opcodes the native compiler emits inline; any other pure op is a call to
 * jit_br_eval. Only POPCNT depends on an optional host feature.
 */
bool jit_host_pure_inline(const uam_jit *j, uam_opcode op)
{
    switch (op) {
    case UAM_OP_POPCNT:
        return j->popcnt;
    case UAM_OP_COV: case UAM_OP_CMPLOG: case UAM_OP_FRAME: case UAM_OP__COUNT:
        return false;
    default:
        return true;
    }
}

static bool op_supported(const uam_jit *j, uam_opcode op)
{
    switch (op) {
    case UAM_OP_COST:   /* only on a block of a hart that charges costs (ir.h) */
        return j->cyc;
    case UAM_OP_IMARK: case UAM_OP_GET: case UAM_OP_PUT: case UAM_OP_LD: case UAM_OP_ST:
    case UAM_OP_EXIT: case UAM_OP_COV: case UAM_OP_CMPLOG: case UAM_OP_FRAME:
        return true;
    case UAM_OP_SYSRD: case UAM_OP_SYSWR: case UAM_OP_TRAP: case UAM_OP_WAIT:
    case UAM_OP_HELPER: case UAM_OP_AMO: case UAM_OP_CAS: case UAM_OP_FENCE:
        return true;
    case UAM_OP_FADD: case UAM_OP_FSUB: case UAM_OP_FMUL: case UAM_OP_FDIV:
    case UAM_OP_FSQRT: case UAM_OP_FMA: case UAM_OP_FCVT: case UAM_OP_FTOI:
    case UAM_OP_FFROMI: case UAM_OP_FCMP: case UAM_OP_FCLASS: case UAM_OP_FENV:
        return true;   /* the F profile: calls of the core (emit_fop) */
    case UAM_OP_VOP:
        return true;   /* the V profile (emit_vop) */
    default:
        break;
    }
    /* pure ops (inline or via jit_br_eval) */
    const uam_opinfo *oi = &uam_opinfo_table[op];
    return !(oi->props & (UAM_P_EFFECT | UAM_P_GUARD)) && op != UAM_OP_GET;
}

/* The register of the pool an operand is in, or -1. */
static int reg_of_ref(const uam_jit *j, uam_ref r)
{
    return uam_ref_is_none(r) || uam_ref_is_imm(r) ? -1 : j->reg_of[r];
}

/* The registers an insn's result is best left in, if they are free for it (jit_ra_dst):
 * where an operand is that a two-operand instruction can then work on in place. */
static void dst_wants(const uam_jit *j, const uam_insn *in, int *w0, int *w1)
{
    switch ((uam_opcode)in->op) {
    case UAM_OP_ADD: case UAM_OP_AND: case UAM_OP_OR: case UAM_OP_XOR: case UAM_OP_MUL:
        *w0 = reg_of_ref(j, in->a);
        *w1 = reg_of_ref(j, in->b);
        break;
    case UAM_OP_SELECT:
        *w0 = reg_of_ref(j, in->c);
        *w1 = reg_of_ref(j, in->b);
        break;
    default:
        *w0 = reg_of_ref(j, in->a);
        *w1 = -1;
        break;
    }
}

/* Emit a pure op; its W-bit result is left in rd: rax, or a register of the pool, which
 * may be that of an operand read here for the last time (jit_ra_dst) - so every template
 * writes rd only after it has read the operands it still needs, or computes in rax and
 * moves the result at the end. A fused compare (j->fuse) leaves only the flags. */
static void emit_pure(uam_jit *j, const uam_block *blk, const uam_insn *in, int rd)
{
    const uam_opcode op = (uam_opcode)in->op;
    const unsigned W = in->width;
    const unsigned n_src = uam_opinfo_table[op].n_src;
    unsigned src_w = W;
    if (op == UAM_OP_ZEXT || op == UAM_OP_SEXT || op == UAM_OP_TRUNC)
        src_w = uam_ref_is_imm(in->a) ? W : blk->temp_width[in->a];

    if (!jit_host_pure_inline(j, op)) {
        /* call jit_br_eval(jc, packed, a, b, c); r8 (a temp register) is written last,
         * after its own value is saved */
        jit_ra_save(j, false);
        load_operand(j, RDX, blk, in->a, op == UAM_OP_SELECT ? 1 : src_w);
        if (n_src > 1) load_operand(j, RCX, blk, in->b, W); else mov_imm(j, RCX, 0);
        if (n_src > 2) load_operand(j, R8, blk, in->c, W); else mov_imm(j, R8, 0);
        mov_rr(j, RDI, RBX);
        mov_imm(j, RSI, (uint32_t)op | (W << 8) | (src_w << 16));
        call_bridge(j, jit_br_eval);
        jit_ra_save(j, true);
        zext_rr(j, rd, RAX, W);
        return;
    }

    /* A compare, carry or overflow whose answer the flags already hold (jit_hf): a
     * set-on-condition, which leaves them as they are. */
    static const uint8_t hc_cc[HC__N] = {
        [HC_EQ] = 0x4, [HC_NE] = 0x5, [HC_ULT] = 0x2, [HC_UGE] = 0x3, [HC_ULE] = 0x6, [HC_UGT] = 0x7,
        [HC_SLT] = 0xC, [HC_SGE] = 0xD, [HC_SLE] = 0xE, [HC_SGT] = 0xF, [HC_OVF] = 0x0,
        [HC_NEG] = 0x8, [HC_CARRY] = 0x2,
    };
    jit_hcond hc;
    if (jit_hf_cond(&j->hf_in, blk, in, &hc)) {
        if (j->fuse)
            j->flag_cc = hc_cc[hc];
        else
            setcc(j, rd, hc_cc[hc]);
        j->hf = j->hf_in;
        return;
    }

    /* Natural operand size: 32-bit operations zero-extend their result, so only
     * narrower widths need masking after an add, sub or multiply. AND/OR/XOR of
     * zero-extended values never need it. */
    const unsigned os = W == 64 ? 64 : 32;
    switch (op) {
    case UAM_OP_ADD: case UAM_OP_SUB: case UAM_OP_AND: case UAM_OP_OR: case UAM_OP_XOR: {
        static const int alu_op[] = { [UAM_OP_ADD] = ALU_ADD, [UAM_OP_SUB] = ALU_SUB,
                                      [UAM_OP_AND] = ALU_AND, [UAM_OP_OR] = ALU_OR,
                                      [UAM_OP_XOR] = ALU_XOR };
        const opnd a = opnd_of(j, blk, in->a, W), b = opnd_of(j, blk, in->b, W);
        /* an add whose flags a following op reads is an add, not a lea */
        const bool flags = W >= 32 && (op == UAM_OP_ADD || op == UAM_OP_SUB);
        const bool lea = op == UAM_OP_ADD && W >= 32 && a.kind == O_REG && !jit_hf_wanted(j, blk, (uint32_t)(in - blk->insn));
        bool set = true;
        if (a.kind == O_REG && a.reg == rd) {
            alu(j, alu_op[op], os, rd, b);                   /* in place */
        } else if (b.kind == O_REG && b.reg == rd) {
            if (op == UAM_OP_SUB) {                          /* rd holds the subtrahend */
                load(j, RAX, a, W);
                alu(j, ALU_SUB, os, RAX, b);
                load(j, rd, (opnd){ O_REG, 0, 0, RAX }, W);
            } else {
                alu(j, alu_op[op], os, rd, a);               /* commutative: in place */
            }
        } else if (lea && b.kind == O_REG) {
            lea_index(j, os, rd, a.reg, b.reg);
            set = false;
        } else if (lea && b.kind == O_IMM && (os == 32 || fits_s32(b.imm))) {
            lea_disp(j, os, rd, a.reg, (int32_t)b.imm);
            set = false;
        } else {
            load(j, rd, a, W);
            alu(j, alu_op[op], os, rd, b);
        }
        if ((op == UAM_OP_ADD || op == UAM_OP_SUB) && W < 32)
            mask_reg(j, rd, W);
        if (flags && set)   /* the flags of the W-bit a + b or a - b, and nothing since */
            j->hf = (jit_hf){ .kind = op == UAM_OP_SUB ? HF_SUB : HF_ADD, .w = (uint8_t)W,
                              .a = in->a, .b = in->b, .r = in->dst };
        return;
    }
    case UAM_OP_MUL: {
        const opnd a = opnd_of(j, blk, in->a, W), b = opnd_of(j, blk, in->b, W);
        if (b.kind == O_REG && b.reg == rd && !(a.kind == O_REG && a.reg == rd)) {
            imul(j, os, rd, a);                              /* commutative: in place */
        } else {
            load(j, rd, a, W);
            imul(j, os, rd, b);
        }
        if (W < 32)
            mask_reg(j, rd, W);
        return;
    }
    case UAM_OP_EQ: case UAM_OP_NE: case UAM_OP_ULT: case UAM_OP_ULE:
    case UAM_OP_SLT: case UAM_OP_SLE: {
        /* compare at width W itself: the signed conditions then see W-bit values */
        const opnd a = opnd_of(j, blk, in->a, W);
        int ra = RAX;
        if (a.kind == O_REG)
            ra = a.reg;
        else
            load(j, RAX, a, W);
        alu(j, ALU_CMP, W == 1 ? 8 : W, ra, opnd_of(j, blk, in->b, W));
        uint8_t cc = op == UAM_OP_EQ ? 0x4 : op == UAM_OP_NE ? 0x5 : op == UAM_OP_ULT ? 0x2
                   : op == UAM_OP_ULE ? 0x6 : op == UAM_OP_SLT ? 0xC : 0xE;
        if (j->fuse)
            j->flag_cc = cc;                                       /* the reader tests the flags */
        else
            setcc(j, rd, cc);
        if (W >= 8)
            j->hf = (jit_hf){ .kind = HF_SUB, .w = (uint8_t)W, .a = in->a, .b = in->b, .r = UAM_REF_NONE };
        return;
    }
    case UAM_OP_ZEXT:   /* the source temp is already zero-extended */
        load_operand(j, rd, blk, in->a, src_w);
        j->hf = j->hf_in;                                          /* a move */
        return;
    case UAM_OP_TRUNC: {
        const opnd a = opnd_of(j, blk, in->a, src_w);
        if (a.kind == O_REG) {
            zext_rr(j, rd, a.reg, W);
        } else {
            load(j, rd, a, src_w);
            mask_reg(j, rd, W);
        }
        return;
    }
    case UAM_OP_SEXT: {
        const opnd a = opnd_of(j, blk, in->a, src_w);
        if (src_w == 1 || a.kind == O_IMM) {
            load(j, rd, a, src_w);
            sext_reg(j, rd, src_w);
        } else {                                       /* movsx/movsxd rd, reg / [rbp+d] */
            rex(j, 1, rd >= 8, 0, a.kind == O_REG && a.reg >= 8);
            if (src_w == 32) g8(j, 0x63);
            else { g8(j, 0x0F); g8(j, src_w == 8 ? 0xBE : 0xBF); }
            if (a.kind == O_REG) modrm_reg(j, rd, a.reg);
            else                 modrm_mem(j, rd, RBP, a.disp);
        }
        mask_reg(j, rd, W);
        return;
    }
    case UAM_OP_SELECT: {
        const opnd c = opnd_of(j, blk, in->a, 1);
        opnd x = opnd_of(j, blk, in->b, W);
        opnd y = opnd_of(j, blk, in->c, W);
        if (c.kind == O_IMM) {
            load(j, rd, c.imm ? x : y, W);
            return;
        }
        /* The condition first (rd may be its register); the moves leave the flags. */
        uint8_t cc = 0x5;                                            /* ne: cond != 0 */
        if (in->a == j->flag_temp) {
            cc = j->flag_cc;                                         /* cond is in the flags */
            j->flag_temp = UAM_REF_NONE;
        } else {
            test_bool(j, c);
        }
        if (x.kind == O_REG && x.reg == rd) {                        /* rd = x: take y if false */
            const opnd t = x;
            x = y;
            y = t;
            cc ^= 1;
        }
        load(j, rd, y, W);                                           /* the default */
        if (x.kind == O_IMM) {
            mov_imm(j, RCX, x.imm);
            x = (opnd){ O_REG, 0, 0, RCX };
        }
        rex(j, 1, rd >= 8, 0, x.kind == O_REG && x.reg >= 8);
        g8(j, 0x0F); g8(j, 0x40 | cc);                               /* cmovcc rd, x */
        if (x.kind == O_REG) modrm_reg(j, rd, x.reg);
        else                 modrm_mem(j, rd, RBP, x.disp);
        return;
    }
    case UAM_OP_SHL: case UAM_OP_LSHR: case UAM_OP_ASHR: {
        if (!uam_ref_is_imm(in->b)) {
            /* Variable amount y (a W-bit value, so possibly >= 64): shift by cl (the
             * host uses cl & 63), then fix up y >= W. For SHL/LSHR an amount in
             * [W, 64) already gives 0 in the low W bits; beyond, select 0. ASHR clamps
             * the amount to 63, which fills with the sign for any y >= W - 1. */
            load_operand(j, RAX, blk, in->a, W);
            load_operand(j, RCX, blk, in->b, W);
            if (op == UAM_OP_ASHR) {
                sext_reg(j, RAX, W);
                g8(j, 0xBA); g32(j, 63);                                  /* mov edx, 63 */
                g8(j, 0x48); g8(j, 0x83); g8(j, 0xF9); g8(j, 63);         /* cmp rcx, 63 */
                g8(j, 0x48); g8(j, 0x0F); g8(j, 0x47); g8(j, 0xCA);       /* cmova rcx, rdx */
                g8(j, 0x48); g8(j, 0xD3); g8(j, 0xF8);                    /* sar rax, cl */
            } else {
                g8(j, 0x48); g8(j, 0xD3); g8(j, op == UAM_OP_SHL ? 0xE0 : 0xE8); /* shl/shr rax, cl */
                g8(j, 0x31); g8(j, 0xD2);                                 /* xor edx, edx */
                g8(j, 0x48); g8(j, 0x83); g8(j, 0xF9); g8(j, (uint8_t)W); /* cmp rcx, W */
                g8(j, 0x48); g8(j, 0x0F); g8(j, 0x43); g8(j, 0xC2);       /* cmovae rax, rdx */
            }
            mask_reg(j, RAX, W);
                break;
        }
        uint64_t n = blk->imm[uam_ref_index(in->b)];   /* any amount >= W shifts everything out */
        if (n >= W) {
            if (op == UAM_OP_ASHR) {
                load_operand(j, rd, blk, in->a, W);
                sext_reg(j, rd, W);
                shift_imm(j, SH_SAR, 64, rd, 63);
                mask_reg(j, rd, W);
            } else {
                mov_imm(j, rd, 0);
            }
            return;
        }
        load_operand(j, rd, blk, in->a, W);
        if (op == UAM_OP_SHL) {
            shift_imm(j, SH_SHL, os, rd, (unsigned)n);
            if (W < 32)
                mask_reg(j, rd, W);
        } else if (op == UAM_OP_LSHR) {
            shift_imm(j, SH_SHR, os, rd, (unsigned)n);      /* zero-extended: nothing to mask */
        } else if (W >= 32) {
            shift_imm(j, SH_SAR, os, rd, (unsigned)n);      /* sar r32 zero-extends the result */
        } else {
            rex_rb(j, rd, rd, W == 8);
            g8(j, 0x0F); g8(j, W == 8 ? 0xBE : 0xBF); modrm_reg(j, rd, rd);   /* movsx r32, r8/r16 */
            shift_imm(j, SH_SAR, 32, rd, (unsigned)n);
            mask_reg(j, rd, W);
        }
        return;
    }
    case UAM_OP_CARRY: case UAM_OP_SCARRY: case UAM_OP_SBORROW: {
        /* The W-bit add/sub sets the host's CF/OF exactly as section 7.2 defines
         * carry and signed overflow (operands are zero-extended W-bit values). */
        load_operand(j, RAX, blk, in->a, W);
        load_operand(j, RCX, blk, in->b, W);
        const bool sub = op == UAM_OP_SBORROW;
        if (W == 16) g8(j, 0x66);
        if (W == 64) g8(j, 0x48);
        g8(j, (uint8_t)((sub ? 0x28 : 0x00) | (W == 8 ? 0 : 1)));    /* add/sub al|ax|eax|rax, cl.. */
        modrm_reg(j, RCX, RAX);
        const uint8_t cc = op == UAM_OP_CARRY ? 0x2 : 0x0;             /* c / o */
        if (j->fuse)
            j->flag_cc = cc;
        else
            setcc(j, rd, cc);                                          /* setc/seto */
        j->hf = (jit_hf){ .kind = sub ? HF_SUB : HF_ADD, .w = (uint8_t)W, .a = in->a, .b = in->b,
                          .r = UAM_REF_NONE };
        return;
    }
    case UAM_OP_POPCNT:
        load_operand(j, RAX, blk, in->a, W);
        g8(j, 0xF3); g8(j, 0x48); g8(j, 0x0F); g8(j, 0xB8); modrm_reg(j, RAX, RAX); /* popcnt rax, rax */
        break;
    case UAM_OP_CLZ:
        load_operand(j, RAX, blk, in->a, W);
        if (W < 64) {
            /* bsr of 2x+1 is (index of x's top bit) + 1, or 0 for x = 0: clz = W - that */
            g8(j, 0x48); g8(j, 0x8D); g8(j, 0x44); g8(j, 0x00); g8(j, 0x01); /* lea rax, [rax+rax+1] */
            g8(j, 0x48); g8(j, 0x0F); g8(j, 0xBD); modrm_reg(j, RAX, RAX);    /* bsr rax, rax */
            g8(j, 0x48); g8(j, 0xF7); g8(j, 0xD8);                            /* neg rax */
            g8(j, 0x48); g8(j, 0x83); g8(j, 0xC0); g8(j, (uint8_t)W);         /* add rax, W */
        } else {
            g8(j, 0x48); g8(j, 0xC7); g8(j, 0xC1); g32(j, 0xFFFFFFFFu);       /* mov rcx, -1 */
            g8(j, 0x48); g8(j, 0x0F); g8(j, 0xBD); modrm_reg(j, RAX, RAX);    /* bsr rax, rax */
            g8(j, 0x48); g8(j, 0x0F); g8(j, 0x44); g8(j, 0xC1);               /* cmovz rax, rcx */
            g8(j, 0x48); g8(j, 0xF7); g8(j, 0xD8);                            /* neg rax */
            g8(j, 0x48); g8(j, 0x83); g8(j, 0xC0); g8(j, 63);                 /* add rax, 63 */
        }
        break;
    case UAM_OP_CTZ:
        load_operand(j, RAX, blk, in->a, W);
        if (W < 64) {
            g8(j, 0x48); g8(j, 0x0F); g8(j, 0xBA); g8(j, 0xE8); g8(j, (uint8_t)W); /* bts rax, W */
            g8(j, 0x48); g8(j, 0x0F); g8(j, 0xBC); modrm_reg(j, RAX, RAX);    /* bsf rax, rax */
        } else {
            g8(j, 0xB9); g32(j, 64);                                          /* mov ecx, 64 */
            g8(j, 0x48); g8(j, 0x0F); g8(j, 0xBC); modrm_reg(j, RAX, RAX);    /* bsf rax, rax */
            g8(j, 0x48); g8(j, 0x0F); g8(j, 0x44); g8(j, 0xC1);               /* cmovz rax, rcx */
        }
        break;
    case UAM_OP_BSWAP:
        load_operand(j, RAX, blk, in->a, W);
        if (W == 16) { g8(j, 0x66); g8(j, 0xC1); modrm_reg(j, 0, RAX); g8(j, 8); } /* rol ax, 8 */
        else if (W == 32) { g8(j, 0x0F); g8(j, 0xC8); }                     /* bswap eax */
        else { g8(j, 0x48); g8(j, 0x0F); g8(j, 0xC8); }                     /* bswap rax */
        break;
    case UAM_OP_ROTR: {
        /* ror at width W: the host rotates by (count & 31 or 63) mod W, which is
         * the amount mod W for every W, as section 7.1 defines */
        load_operand(j, RAX, blk, in->a, W);
        const bool imm = uam_ref_is_imm(in->b);
        if (!imm)
            load_operand(j, RCX, blk, in->b, W);
        if (W == 16) g8(j, 0x66);
        if (W == 64) g8(j, 0x48);
        if (imm) {
            g8(j, W == 8 ? 0xC0 : 0xC1); modrm_reg(j, 1, RAX);
            g8(j, (uint8_t)(blk->imm[uam_ref_index(in->b)] % W));         /* ror r, imm8 */
        } else {
            g8(j, W == 8 ? 0xD2 : 0xD3); modrm_reg(j, 1, RAX);            /* ror r, cl */
        }
        mask_reg(j, RAX, W);
        break;
    }
    case UAM_OP_MULHU: case UAM_OP_MULHS:
        load_operand(j, RAX, blk, in->a, W);
        load_operand(j, RCX, blk, in->b, W);
        if (W < 64) {
            /* the 2W-bit product fits in 64 bits */
            if (op == UAM_OP_MULHS) { sext_reg(j, RAX, W); sext_reg(j, RCX, W); }
            g8(j, 0x48); g8(j, 0x0F); g8(j, 0xAF); modrm_reg(j, RAX, RCX);    /* imul rax, rcx */
            g8(j, 0x48); g8(j, 0xC1); modrm_reg(j, op == UAM_OP_MULHS ? 7 : 5, RAX);
            g8(j, (uint8_t)W);                                                /* sar/shr rax, W */
            mask_reg(j, RAX, W);
        } else {
            g8(j, 0x48); g8(j, 0xF7); modrm_reg(j, op == UAM_OP_MULHS ? 5 : 4, RCX); /* imul/mul rcx */
            mov_rr(j, RAX, RDX);                                              /* rax = high half */
        }
        break;
    case UAM_OP_UDIV: case UAM_OP_UREM: case UAM_OP_SDIV: case UAM_OP_SREM: {
        /* Section 7.1: x / 0 = all ones, x % 0 = x; SMIN / -1 = SMIN, SMIN % -1 = 0.
         * Signed ops divide the sign-extended operands at 64 bits, where only
         * W = 64 can overflow (y = -1: the quotient is -x mod 2^64, the remainder 0). */
        const bool sgn = op == UAM_OP_SDIV || op == UAM_OP_SREM;
        const bool rem = op == UAM_OP_UREM || op == UAM_OP_SREM;
        load_operand(j, RAX, blk, in->a, W);
        load_operand(j, RCX, blk, in->b, W);
        if (sgn) { sext_reg(j, RAX, W); sext_reg(j, RCX, W); }
        g8(j, 0x48); g8(j, 0x85); modrm_reg(j, RCX, RCX);                    /* test rcx, rcx */
        size_t by_zero = jcc_fwd(j, 0x84);                                    /* jz */
        size_t by_m1 = 0;
        if (sgn && W == 64) {
            g8(j, 0x48); g8(j, 0x83); g8(j, 0xF9); g8(j, 0xFF);               /* cmp rcx, -1 */
            by_m1 = jcc_fwd(j, 0x84);                                         /* je */
        }
        if (sgn) {
            g8(j, 0x48); g8(j, 0x99);                                         /* cqo */
            g8(j, 0x48); g8(j, 0xF7); modrm_reg(j, 7, RCX);                   /* idiv rcx */
        } else {
            g8(j, 0x31); g8(j, 0xD2);                                         /* xor edx, edx */
            if (W == 64) g8(j, 0x48);
            g8(j, 0xF7); modrm_reg(j, 6, RCX);                                /* div ecx / rcx */
        }
        if (rem)
            mov_rr(j, RAX, RDX);
        size_t done = jmp_fwd(j);
        patch(j, by_zero);
        if (!rem)
            mov_imm(j, RAX, uam_mask(W));                                      /* x / 0 */
        size_t done0 = rem ? 0 : jmp_fwd(j);                                  /* x % 0 = x: rax */
        if (by_m1) {
            if (rem) { done0 = jmp_fwd(j); }
            patch(j, by_m1);
            if (rem) { g8(j, 0x31); g8(j, 0xC0); }                            /* xor eax, eax */
            else { g8(j, 0x48); g8(j, 0xF7); g8(j, 0xD8); }                   /* neg rax */
        }
        patch(j, done);
        if (done0)
            patch(j, done0);
        mask_reg(j, RAX, W);
        break;
    }
    default:
        break;
    }
    /* computed in rax */
    if (rd != RAX)
        load(j, rd, (opnd){ O_REG, 0, 0, RAX }, W);
}

/* mov [r15 + aux], v (width w) */
static void emit_put(uam_jit *j, uint32_t aux, unsigned w, opnd v)
{
    if (v.kind == O_IMM && (w < 64 || fits_s32(v.imm))) {
        if (w == 16) g8(j, 0x66);
        rex(j, w == 64, 0, 0, 1);
        g8(j, w == 8 ? 0xC6 : 0xC7);                     /* mov [r15+off], imm */
        modrm_mem(j, 0, R15, (int32_t)aux);
        if (w == 8) g8(j, (uint8_t)v.imm);
        else if (w == 16) { g8(j, (uint8_t)v.imm); g8(j, (uint8_t)(v.imm >> 8)); }
        else g32(j, (uint32_t)v.imm);
        return;
    }
    /* store straight from the temp's register (the REX prefix r15 needs also makes
     * sil/dil addressable as bytes) */
    int src = RAX;
    if (v.kind == O_REG)
        src = v.reg;
    else
        load(j, RAX, v, w);
    if (w == 16) g8(j, 0x66);
    rex(j, w == 64, src >= 8, 0, 1);
    g8(j, w == 8 ? 0x88 : 0x89);                         /* mov [r15+off], src */
    modrm_mem(j, src, R15, (int32_t)aux);
}

/* Replay, here, what soft point i needs: compute its cold ops into their slots (in
 * program order, so each finds its cold operands there), then do its pending writes,
 * each under its guard. The temps it reads are where opnd_of says (an IMARK stub sets
 * that up). Uses rax, rcx and rdx (the cold ops) and the flags; returns whether rcx and
 * rdx were touched. `back` is the region kind to resume in the op map. */
static bool emit_replays(uam_jit *j, const uam_block *blk, uint32_t i, unsigned back)
{
    if (j->obs_start[i] == j->obs_start[i + 1])
        return false;
    jit_mark(j, MK_REPLAY, i);
    const bool fuse = j->fuse;
    const uam_ref ft = j->flag_temp;
    j->fuse = false;                   /* every result to rax, nothing held in the flags */
    const jit_hf hf = j->hf, hf_in = j->hf_in;   /* a cold path's flags are its own */
    j->hf_in.kind = HF_NONE;
    j->flag_temp = UAM_REF_NONE;
    for (uint32_t e = j->clo_start[i]; e < j->clo_start[i + 1]; e++) {
        const uam_insn *c = &blk->insn[j->clo_list[e]];
        emit_pure(j, blk, c, RAX);
        st_temp(j, c->dst, RAX);
    }
    j->fuse = fuse;
    j->flag_temp = ft;
    j->hf = hf;
    j->hf_in = hf_in;
    for (uint32_t e = j->obs_start[i]; e < j->obs_start[i + 1]; e++) {
        const uam_insn *d = &blk->insn[j->obs_list[e]];
        size_t skip = 0;
        if (jit_guard_temp(d)) {
            test_bool(j, opnd_of(j, blk, d->guard, 1));
            skip = jcc_fwd(j, 0x84);                         /* je: guard false */
        }
        emit_put(j, d->aux, d->width, opnd_of(j, blk, d->a, d->width));
        if (skip)
            patch(j, skip);
    }
    jit_mark(j, back, i);
    return j->clo_start[i] != j->clo_start[i + 1];
}

bool jit_host_compile(uam_jit *j, const uam_block *blk)
{
    const unsigned aw = blk->addr_width;
    j->v.active = false;
    for (uint32_t i = 0; i < blk->n_insn; i++) {
        uam_opcode op = (uam_opcode)blk->insn[i].op;
        if (!op_supported(j, op))
            return false;
        if (op == UAM_OP_VOP)
            j->v.active = true;
    }
    if (j->v.active)
        jit_vop_begin(j);

    /* prologue */
    jit_mark(j, MK_PROLOGUE, 0);
    g8(j, 0x53);                                   /* push rbx */
    g8(j, 0x55);                                   /* push rbp */
    g8(j, 0x41); g8(j, 0x54);                      /* push r12 */
    g8(j, 0x41); g8(j, 0x55);                      /* push r13 */
    g8(j, 0x41); g8(j, 0x56);                      /* push r14 */
    g8(j, 0x41); g8(j, 0x57);                      /* push r15 */
    g8(j, 0x48); g8(j, 0x83); g8(j, 0xEC); g8(j, 0x08);  /* sub rsp, 8 (align) */
    mov_rr(j, RBX, RDI);                           /* rbx = jc */
    ld_mem(j, RBP, RBX, OFF(temps));
    ld_mem(j, R14, RBX, OFF(cpu));
    ld_mem(j, R15, RBX, OFF(regfile));
    if (j->cyc)
        ld_mem(j, R13, R14, CPU(cycles));          /* r13 = cycles - ic_base */
    else
        ld_mem(j, R13, R14, CPU(icount));          /* r13 = icount - ic_base (kept in a register) */
    rex(j, 1, 1, 0, 0); g8(j, 0x2B); modrm_mem(j, R13, RBX, OFF(ic_base));
    j->body_off = j->n;                            /* chained jumps enter here */

    /* epilogue jumps: at most 1 per op */
    size_t *epi = malloc(sizeof(size_t) * (blk->n_insn + 1));
    if (!epi || !jit_defer_analyze(j, blk) || !jit_ra_begin(j, blk)) {
        free(epi);
        return false;
    }
    unsigned n_epi = 0;
    bool first = true;
    j->hf.kind = HF_NONE;
    uint64_t imark_pc = blk->guest_pc;   /* the pc of the instruction being emitted */

    for (uint32_t i = 0; i < blk->n_insn && !j->overflow; i++) {
        const uam_insn *in = &blk->insn[i];
        const uam_opcode op = (uam_opcode)in->op;
        const unsigned W = in->width;
        const bool has_dst = !uam_ref_is_none(in->dst);
        j->cur_i = i;
        if (j->dfr[i] || j->cold[i]) {
            if (j->v.active)
                jit_vop_after(j, in);
            continue;                          /* replayed on the cold paths, if at all */
        }
        j->fuse = jit_fusable(j, blk, i);
        jit_mark(j, MK_OP, i);
        /* the flags' value (jit_hf) is gone unless this op's template keeps it; a guard
         * tested first takes it away */
        j->hf_in = j->hf;
        j->hf.kind = HF_NONE;
        if (!uam_ref_is_none(in->guard) && !uam_ref_is_imm(in->guard))
            j->hf_in.kind = HF_NONE;
        /* where the result goes: picked now, as it may spill a register */
        int rd = RAX;
        if (has_dst && !j->fuse) {
            int w0, w1;
            dst_wants(j, in, &w0, &w1);
            rd = jit_ra_dst(j, in->dst, w0, w1);
        }

        /* A cycle translation's guarded constant cost that the EXIT after it takes along. */
        const uint32_t fold = j->cyc ? jit_cost_folds(j, blk, i) : 0;
        if (fold) {
            j->cfold = fold;
            jit_ra_free_dead(j, blk);
            continue;
        }

        /* An access at its offset (bus timing): the flush and the pending cost around its
         * bridge take it (cyc_flush, cyc_after). */
        j->boff = j->cyc ? uam_insn_offset(in) : 0;

        /* Guard on an effectful op. */
        size_t guard_skip = 0;
        bool guarded = false;
        if (!uam_ref_is_none(in->guard)) {
            if (uam_ref_is_imm(in->guard)) {
                if (!(blk->imm[uam_ref_index(in->guard)] & 1)) {
                    jit_ra_free_dead(j, blk);  /* guard false: op does nothing, dst = 0 */
                    if (has_dst) {
                        mov_imm(j, rd, 0);
                        jit_ra_def(j, in->dst, rd);
                    }
                    continue;
                }
                /* guard true: fall through unguarded */
            } else {
                if (in->guard == j->flag_temp) {  /* the guard is in the flags */
                    guard_skip = jcc_fwd(j, (uint8_t)(0x80 | (j->flag_cc ^ 1)));   /* j!cc skip */
                    j->flag_temp = UAM_REF_NONE;
                } else {
                    test_bool(j, opnd_of(j, blk, in->guard, 1));
                    guard_skip = jcc_fwd(j, 0x84);    /* je skip */
                }
                guarded = true;
            }
        }

        switch (op) {
        case UAM_OP_IMARK: {
            uint64_t pc = blk->imm[uam_ref_index(in->a)];
            bool cont = in->flags & UAM_IMARK_CONT;
            imark_pc = pc;
            const bool brk = in->flags & UAM_IMARK_BREAK;
            const bool check = !first && !cont && !brk;
            if (!first && !cont && brk) {
                if (j->cyc)
                    cyc_settle(j);
                set_res_pc_imm(j, UAM_BR_INTERRUPTED, pc);
                epi[n_epi++] = jmp_fwd(j);
            }
            const bool at_first = first;
            first = false;
            /* A continuation keeps the parent of the instruction it continues. */
            j->cur.parent_pc = cont ? j->cur.parent_pc : pc;
            j->cur.pc = pc;
            j->cur.cont = cont;
            j->cur_emitted = false;
            jit_mark(j, MK_IMARK_PC, i);
            if (j->cyc) {
                /* The cycle form: the previous instruction's cost makes r13 this one's
                 * start, which the stop test compares (stop if start >= stop); this one's
                 * cost is pending until the next IMARK. The first adds nothing (its start
                 * is the block's); a bridge before leaves nothing pending (cp 0). */
                if (at_first) {
                } else if (!check) {
                    r13_add(j, j->cp, j->flag_temp != UAM_REF_NONE);
                } else if (j->cp) {
                    r13_add(j, j->cp, false);                        /* inc / add r13, cp */
                    jit_stub_add(j, blk, jcc_fwd(j, 0x8D), pc, i);   /* jge */
                } else {
                    g8(j, 0x4D); g8(j, 0x85); g8(j, 0xED);           /* test r13, r13 */
                    jit_stub_add(j, blk, jcc_fwd(j, 0x89), pc, i);   /* jns */
                }
                j->cp = j->cst = uam_imark_cost(in);
                j->ck++;
                break;
            }
            if (j->flag_temp != UAM_REF_NONE) {   /* keep the flags (a CONT imark: no check) */
                g8(j, 0x4D); g8(j, 0x8D); g8(j, 0x6D); g8(j, 0x01);  /* lea r13, [r13+1] */
            } else {
                g8(j, 0x49); g8(j, 0xFF); modrm_reg(j, 0, R13);      /* inc r13 (icount) */
            }
            /* if (icount >= icount_stop) stop here, before this instruction: r13 was not
             * negative, so it is positive now. An out-of-line stub, which takes the count
             * back and replays the deferred writes still pending. */
            if (check)
                jit_stub_add(j, blk, jcc_fwd(j, 0x8F), pc, i);       /* jg */
            break;
        }
        case UAM_OP_COST: {   /* a cycle translation only (op_supported): r13 += a. No
                               * compare's flags live across it (jit_fusable), so an add. */
            const opnd o = opnd_of(j, blk, in->a, W);
            if (o.kind == O_IMM && o.imm <= INT32_MAX) {
                r13_add(j, (int64_t)o.imm, false);
            } else {
                const int r = o.kind == O_REG ? o.reg : RAX;
                if (o.kind != O_REG)
                    load(j, RAX, o, W);
                rex(j, 1, r >= 8, 0, 1); g8(j, 0x01); modrm_reg(j, r, R13);   /* add r13, r */
            }
            break;
        }
        case UAM_OP_GET:
            if (W == 1) {
                mov_imm(j, rd, 0);
            } else {
                rex(j, W == 64, rd >= 8, 0, 1);
                if (W == 8) { g8(j, 0x0F); g8(j, 0xB6); }            /* movzx r32, byte [r15+aux] */
                else if (W == 16) { g8(j, 0x0F); g8(j, 0xB7); }      /* movzx r32, word */
                else g8(j, 0x8B);                                    /* mov r32 / r64 */
                modrm_mem(j, rd, R15, (int32_t)in->aux);
            }
            j->hf = j->hf_in;                                        /* a move */
            break;
        case UAM_OP_PUT:
            emit_put(j, in->aux, W, opnd_of(j, blk, in->a, W));
            j->hf = j->hf_in;                                        /* moves only */
            break;
        case UAM_OP_LD: {
            unsigned size = W / 8;
            bool be = in->flags & UAM_ACC_BE;
            bool fast = !(in->flags & (UAM_ACC_X | UAM_ACC_PHYS | UAM_ACC_UNPRIV));
            const opnd ao = opnd_of(j, blk, in->a, aw);
            fast = fast && !(ao.kind == O_IMM && jit_const_slow(ao.imm, size, in->flags));
            /* the address: in its own register on the inline path, in rdx for the bridge */
            const int ra = fast && ao.kind == O_REG ? ao.reg : RDX;
            if (ra == RDX)
                load(j, RDX, ao, aw);
            size_t done = 0, miss[2]; unsigned n_miss = 0;
            if (fast) {
                emit_dtlb_probe(j, size, in->flags & UAM_ACC_ALIGNED, dtlb_off(jit_dset(j), UAM_DTLB_RT),
                                dtlb_off(jit_dset(j), UAM_DTLB_RB),
                                &ao, ra, miss, &n_miss);
                emit_fast_load(j, size, be, rd, ra);    /* rd = value: its last instruction,
                                                         * as rd may be the address's register */
                done = jmp_fwd(j);
                for (unsigned k = 0; k < n_miss; k++)
                    patch(j, miss[k]);
            }
            jit_mark(j, MK_SLOW, i);
            br_flush(j);                                /* the bridge may read time */
            if (emit_replays(j, blk, i, MK_SLOW) || ra != RDX)
                load(j, RDX, ao, aw);                   /* rdx = addr (again) */
            emit_site(j);
            jit_ra_save(j, false);
            mov_rr(j, RSI, RDX);                        /* miss / slow path: the bridge */
            mov_rr(j, RDI, RBX);
            mov_imm(j, RDX, in->flags);
            mov_imm(j, RCX, size);
            if (j->bus)   /* a bus-timed hart's: due timers fire before a device access */
                call_bridge(j, jit_br_load_bus);
            else
                call_bridge(j, jit_br_load);
            br_rebase(j);
            g8(j, 0x85); modrm_reg(j, RAX, RAX);        /* test eax, eax */
            epi[n_epi++] = jcc_fwd(j, 0x85);            /* jnz epilogue (fault) */
            if (j->cyc)
                cyc_after(j, fast || guarded);
            jit_ra_save(j, true);
            if (j->v.active)
                jit_vop_refill(j);
            ld_mem(j, rd, RBX, OFF(scratch));
            if (fast)
                patch(j, done);
            break;
        }
        case UAM_OP_ST:
            if (in->flags & UAM_ACC_X) {               /* store-conditional: always the bridge */
                load_operand(j, R11, blk, in->b, W);
                load_operand(j, RDX, blk, in->a, aw);
                br_flush(j);
                emit_site(j);
                jit_ra_save(j, false);
                mov_rr(j, RSI, RDX);
                mov_rr(j, RDX, R11);
                mov_rr(j, RDI, RBX);
                mov_imm(j, RCX, in->flags);
                mov_imm(j, R8, W / 8);
                call_bridge(j, jit_br_store_x);
                br_rebase(j);
                g8(j, 0x85); modrm_reg(j, RAX, RAX);        /* test eax, eax */
                epi[n_epi++] = jcc_fwd(j, 0x85);
                if (j->cyc)
                    cyc_after(j, guarded);
                jit_ra_save(j, true);
                if (has_dst)
                    ld_mem(j, rd, RBX, OFF(scratch));
                break;
            }
            {
            unsigned size = W / 8;
            bool be = in->flags & UAM_ACC_BE;
            bool fast = !(in->flags & (UAM_ACC_X | UAM_ACC_PHYS | UAM_ACC_UNPRIV));
            const opnd vo = opnd_of(j, blk, in->b, W);
            const opnd ao = opnd_of(j, blk, in->a, aw);
            fast = fast && !(ao.kind == O_IMM && jit_const_slow(ao.imm, size, in->flags));
            /* On the inline path the address and the value stay where they are: a
             * temp's register, an immediate in the store itself. A big-endian store of a
             * register swaps a copy, in r11. The stubs and the bridge take them in rdx
             * and r11. */
            const bool swap = be && size > 1;
            const bool vimm = fast && vo.kind == O_IMM && store_imm_ok(vo.imm, size, be);
            const int ra = fast && ao.kind == O_REG ? ao.reg : RDX;
            const int rv = fast && vo.kind == O_REG && !swap ? vo.reg : R11;
            if (rv == R11 && !vimm)
                load(j, R11, vo, W);
            if (ra == RDX)
                load(j, RDX, ao, aw);
            size_t done = 0, done_code = 0, miss[2]; unsigned n_miss = 0;
            if (fast) {
                emit_dtlb_probe(j, size, in->flags & UAM_ACC_ALIGNED, dtlb_off(jit_dset(j), UAM_DTLB_WT),
                                dtlb_off(jit_dset(j), UAM_DTLB_WB),
                                &ao, ra, miss, &n_miss);
                if (vimm)
                    emit_fast_store_imm(j, size, be, vo.imm, ra);
                else
                    emit_fast_store(j, size, be, rv, ra);
                done = jmp_fwd(j);
                for (unsigned k = 0; k < n_miss; k++)
                    patch(j, miss[k]);
                /* not in the write set: maybe a page that holds code, away from it */
                jit_mark(j, MK_CODE_ST, i);
                if (rv != R11 || vimm)
                    load(j, R11, vo, W);
                if (ra != RDX)
                    load(j, RDX, ao, aw);
                g8(j, 0xFF); modrm_mem(j, 2, RBX, OFF(cstub) + 8 * 16 * (int32_t)jit_dset(j) /* call [jc.cstub[set][v]] */
                                       + 8 * (int32_t)code_stub(size, be, in->flags & UAM_ACC_ALIGNED));
                done_code = jcc_fwd(j, 0x84);                      /* je done */
            }
            jit_mark(j, MK_SLOW, i);
            br_flush(j);
            if (emit_replays(j, blk, i, MK_SLOW))       /* r11 (the value) is kept */
                load(j, RDX, ao, aw);                   /* rdx = addr again */
            emit_site(j);
            jit_ra_save(j, false);
            mov_rr(j, RSI, RDX);                        /* r11 still holds the unswapped value */
            mov_rr(j, RDX, R11);
            mov_rr(j, RDI, RBX);
            mov_imm(j, RCX, in->flags);
            mov_imm(j, R8, size);
            if (j->bus)
                call_bridge(j, jit_br_store_bus);
            else
                call_bridge(j, jit_br_store);
            br_rebase(j);
            g8(j, 0x85); modrm_reg(j, RAX, RAX);        /* test eax, eax */
            epi[n_epi++] = jcc_fwd(j, 0x85);
            if (j->cyc)
                cyc_after(j, fast || guarded);
            jit_ra_save(j, true);
            if (j->v.active)
                jit_vop_refill(j);
            if (fast) {
                patch(j, done);
                patch(j, done_code);
            }
            break;
            }
        case UAM_OP_AMO:
        case UAM_OP_CAS: {
            const bool cas = op == UAM_OP_CAS;
            load_operand(j, RDX, blk, in->b, W);        /* operand / expected */
            if (cas)
                load_operand(j, RCX, blk, in->c, W);    /* new value */
            else
                mov_imm(j, RCX, 0);
            load_operand(j, R11, blk, in->a, aw);       /* addr */
            br_flush(j);
            emit_site(j);
            jit_ra_save(j, false);
            mov_rr(j, RSI, R11);
            mov_imm(j, R8, in->flags);
            mov_imm(j, R9, (uint32_t)op | (cas ? 0 : (uint32_t)in->aux << 8) | (uint32_t)W << 16);
            mov_rr(j, RDI, RBX);
            call_bridge(j, jit_br_rmw);
            br_rebase(j);
            g8(j, 0x85); modrm_reg(j, RAX, RAX);        /* test eax, eax */
            epi[n_epi++] = jcc_fwd(j, 0x85);
            if (j->cyc)
                cyc_after(j, guarded);
            jit_ra_save(j, true);
            if (has_dst)
                ld_mem(j, rd, RBX, OFF(scratch));
            break;
        }
        case UAM_OP_FENCE:
            /* Ordering is a no-op: a hart's blocks run one at a time and harts are
             * interleaved only between blocks. FENCE.INSN needs nothing either: code
             * writes invalidate translations and the block ends here (see interp.c). */
            break;
        case UAM_OP_EXIT: {
            /* a cost folded into it (jit_cost_folds) is pending on its way out only */
            const uint32_t cp = j->cp;
            j->cp += j->cfold;
            j->cfold = 0;
            jit_mark(j, MK_CHAIN, i);
            if (j->n_slots < MAX_SLOTS) {
                emit_chain(j, blk, in->a, aw, epi, &n_epi);
            } else {
                if (j->cyc)
                    cyc_settle(j);
                set_res_pc(j, UAM_BR_NEXT, blk, in->a, aw);
                epi[n_epi++] = jmp_fwd(j);
            }
            j->cp = cp;
            break;
        }
        case UAM_OP_SYSRD:
            br_flush(j);
            emit_site(j);
            jit_ra_save(j, false);
            mov_rr(j, RDI, RBX);
            mov_imm(j, RSI, in->aux);
            call_bridge(j, jit_br_sysrd);
            br_rebase(j);
            g8(j, 0x85); modrm_reg(j, RAX, RAX);        /* test eax, eax */
            epi[n_epi++] = jcc_fwd(j, 0x85);          /* jnz epilogue (fault) */
            if (j->cyc)
                cyc_after(j, guarded);
            jit_ra_save(j, true);
            ld_mem(j, rd, RBX, OFF(scratch));
            mask_reg(j, rd, W);
            break;
        case UAM_OP_SYSWR:
            load_operand(j, RDX, blk, in->a, W);
            br_flush(j);
            emit_site(j);
            jit_ra_save(j, false);
            mov_rr(j, RDI, RBX);
            mov_imm(j, RSI, in->aux);
            call_bridge(j, jit_br_syswr);
            br_rebase(j);
            g8(j, 0x85); modrm_reg(j, RAX, RAX);        /* test eax, eax */
            epi[n_epi++] = jcc_fwd(j, 0x85);
            if (j->cyc)
                cyc_after(j, guarded);
            jit_ra_save(j, true);
            break;
        case UAM_OP_HELPER: {
            /* the arguments go to rdx, rcx, r8: r8 (a temp register) is written last,
             * after the live registers are saved */
            const uam_ref args[3] = { in->a, in->b, in->c };
            const int regs[3] = { RDX, RCX, R8 };
            br_flush(j);
            emit_site(j);
            jit_ra_save(j, false);
            for (unsigned k = 0; k < 3; k++) {
                if (uam_ref_is_none(args[k]))
                    mov_imm(j, regs[k], 0);
                else
                    load_operand(j, regs[k], blk, args[k], 64);
            }
            mov_rr(j, RDI, RBX);
            mov_imm(j, RSI, in->aux);
            call_bridge(j, jit_br_helper);
            br_rebase(j);
            g8(j, 0x85); modrm_reg(j, RAX, RAX);        /* test eax, eax */
            epi[n_epi++] = jcc_fwd(j, 0x85);          /* jnz epilogue (fault) */
            if (j->cyc)
                cyc_after(j, guarded);
            jit_ra_save(j, true);
            if (has_dst)
                ld_mem(j, rd, RBX, OFF(scratch));
            break;
        }
        case UAM_OP_TRAP:
            /* res = { TRAP, class, exc{TRAP, flags=cont, pc, parent_pc, cause, tval} } */
            mov_imm(j, RAX, j->cur.pc);         st_mem(j, RAX, RBX, RES(pc));
            st_mem(j, RAX, RBX, REXC(pc));
            mov_imm(j, RAX, j->cur.parent_pc);  st_mem(j, RAX, RBX, REXC(parent_pc));
            g8(j, 0xC7); modrm_mem(j, 0, RBX, REXC(flags)); g32(j, j->cur.cont ? UAM_EXC_F_CONT : 0);
            load_operand(j, RAX, blk, in->a, aw); st_mem(j, RAX, RBX, REXC(cause));
            load_operand(j, RAX, blk, in->b, aw); st_mem(j, RAX, RBX, REXC(tval));
            g8(j, 0xC7); modrm_mem(j, 0, RBX, REXC(kind)); g32(j, UAM_EXC_TRAP);
            g8(j, 0xC7); modrm_mem(j, 0, RBX, RES(trap_class)); g32(j, in->aux);
            g8(j, 0xC7); modrm_mem(j, 0, RBX, RES(kind)); g32(j, UAM_BR_TRAP);
            if (j->cyc)
                cyc_settle(j);
            epi[n_epi++] = jmp_fwd(j);
            break;
        case UAM_OP_WAIT:
            set_res_pc(j, UAM_BR_WAIT, blk, in->a, aw);
            if (j->cyc)
                cyc_settle(j);
            epi[n_epi++] = jmp_fwd(j);
            break;
        case UAM_OP_COV:
            if (in->flags)
                emit_cov_mark(j, in->flags & UAM_COV_ERET, blk->imm[uam_ref_index(in->a)]);
            else
                emit_cov(j, imark_pc, (uint32_t)blk->imm[uam_ref_index(in->a)],
                         (uint32_t)blk->imm[uam_ref_index(in->b)]);
            break;
        case UAM_OP_CMPLOG:
            emit_cmplog(j, blk, in);
            break;
        case UAM_OP_FRAME:
            emit_frame(j, blk, in);
            break;
        case UAM_OP_FADD: case UAM_OP_FSUB: case UAM_OP_FMUL: case UAM_OP_FDIV:
        case UAM_OP_FSQRT: case UAM_OP_FMA: case UAM_OP_FCVT: case UAM_OP_FTOI:
        case UAM_OP_FFROMI: case UAM_OP_FCMP: case UAM_OP_FCLASS:
            emit_fop(j, blk, i, rd);
            break;
        case UAM_OP_VOP:
            emit_vop(j, in, rd);
            break;
        case UAM_OP_FENV:   /* nothing: its FMA, right after it, reads its operand */
            break;
        default:
            emit_pure(j, blk, in, rd);
            break;
        }

        if (guarded) {
            /* guard false: no effect, dst = 0 (section 4.1) */
            if (has_dst) {
                size_t over = jmp_fwd(j);
                patch(j, guard_skip);
                mov_imm(j, rd, 0);
                patch(j, over);
            } else {
                patch(j, guard_skip);
            }
        }
        if (j->v.active)
            jit_vop_after(j, in);
        /* the paths have joined: free what this insn read last, define its result */
        jit_ra_free_dead(j, blk);
        if (j->fuse)
            j->flag_temp = in->dst;              /* in the flags, not in a register */
        else if (has_dst)
            jit_ra_def(j, in->dst, rd);
    }
    j->boff = 0;   /* (no access of the block is emitted from here on) */

    /* out-of-line stops at IMARKs */
    jit_mark(j, MK_STUB, 0);
    for (uint32_t k = 0; k < j->n_stubs; k++) {
        patch(j, j->stubs[k].pos);
        if (j->cyc) {   /* r13 is this instruction's start: the count of those before it */
            icount_add(j, j->stubs[k].ck);
        } else {
            g8(j, 0x49); g8(j, 0xFF); modrm_reg(j, 1, R13);          /* dec r13: not executed */
        }
        /* the replay, with the temps it reads where they were at the IMARK (a replay of
         * immediates reads none) */
        jit_stub_regs(j, k, true);
        emit_replays(j, blk, j->stubs[k].i, MK_STUB);
        jit_stub_regs(j, k, false);
        set_res_pc_imm(j, UAM_BR_INTERRUPTED, j->stubs[k].pc);
        epi[n_epi++] = jmp_fwd(j);
    }


    /* epilogue */
    for (unsigned k = 0; k < n_epi; k++)
        patch(j, epi[k]);
    free(epi);
    jit_mark(j, MK_EPILOGUE, 0);
    if (j->cyc) {   /* cpu->cycles = r13 + ic_base; the count is settled on every path */
        ld_mem(j, RAX, RBX, OFF(ic_base));
        rex(j, 1, 1, 0, 0); g8(j, 0x01); modrm_reg(j, R13, RAX);   /* add rax, r13 */
        st_mem(j, RAX, R14, CPU(cycles));
    } else {
        ic_flush(j);
    }
    g8(j, 0x48); g8(j, 0x83); g8(j, 0xC4); g8(j, 0x08);  /* add rsp, 8 */
    g8(j, 0x41); g8(j, 0x5F);                            /* pop r15 */
    g8(j, 0x41); g8(j, 0x5E);                            /* pop r14 */
    g8(j, 0x41); g8(j, 0x5D);                            /* pop r13 */
    g8(j, 0x41); g8(j, 0x5C);                            /* pop r12 */
    g8(j, 0x5D);                                         /* pop rbp */
    g8(j, 0x5B);                                         /* pop rbx */
    g8(j, 0xC3);                                         /* ret */

    /* link slots, 8-byte aligned after the code (the code itself starts 16-aligned) */
    jit_mark(j, MK_SLOTS, 0);
    while (j->n & 7)
        g8(j, 0xCC);                                     /* int3 padding */
    for (unsigned k = 0; k < j->n_slot_refs; k++) {
        const size_t pos = j->slot_ref[k].pos;
        int32_t rel = (int32_t)(j->n + sizeof(jit_slot) * j->slot_ref[k].slot + j->slot_ref[k].off
                                - (pos + 4));
        if (pos + 4 <= CBUF_MAX)
            memcpy(&j->cb[pos], &rel, 4);
    }
    j->slots_off = j->n;
    for (unsigned k = 0; k < j->n_slots; k++) {
        const bool fixed = j->slot_pc[k] != LINK_NONE;
        g64(j, 0);                                       /* entry (constant: jit.c sets the site) */
        g64(j, fixed ? LINK_DIRECT : LINK_NONE);         /* epoch: never linked */
        g64(j, j->slot_pc[k]);                           /* pc */
    }
    /* fault sites (8-aligned too: slots are 24 bytes) */
    size_t sites_at = j->n;
    for (uint32_t k = 0; k < j->n_sites; k++) {
        g64(j, j->sites[k].pc);
        g64(j, j->sites[k].parent_pc);
        g64(j, j->sites[k].cont);
    }
    for (uint32_t k = 0; k < j->n_site_refs; k++) {
        int32_t rel = (int32_t)(sites_at + sizeof(jit_site) * j->site_refs[k].site
                                - (j->site_refs[k].pos + 4));
        if (j->site_refs[k].pos + 4 <= CBUF_MAX)
            memcpy(&j->cb[j->site_refs[k].pos], &rel, 4);
    }

    return !j->overflow;
}

/* ---- the interface to jit.c ---------------------------------------------------- */

bool jit_host_init(uam_jit *j)
{
    const char *base = getenv("UAM_JIT_BASELINE");
    __builtin_cpu_init();
    const bool baseline = base && *base && strcmp(base, "0") != 0;
    j->popcnt = __builtin_cpu_supports("popcnt") && !baseline;
    /* The native F ops (REDESIGN 20.8): SSE2, always there; FMA3 where CPUID says so and
     * the OS saves the AVX state (XCR0 bits 1 and 2). UAM_JIT_FNATIVE=0 turns them off. */
    const char *fn = getenv("UAM_JIT_FNATIVE");
    j->fnative = fn && strcmp(fn, "0") == 0 ? 0 : UAM_JIT_FN_ON;
    unsigned a, b, c, d;
    if (j->fnative && !baseline && __get_cpuid(1, &a, &b, &c, &d)
        && (c & (1u << 12 | 1u << 27 | 1u << 28)) == (1u << 12 | 1u << 27 | 1u << 28)) {
        uint32_t lo, hi;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        if ((lo & 6) == 6)
            j->fnative |= UAM_JIT_FN_FMA;
    }
    jit_vop_init(j, baseline);
    j->pool = ra_regs;
    j->pool_max = RA_POOL_MAX;
    j->pool_kept = 1;                              /* r12 */
    j->res_reg = RAX;
    return true;
}

bool jit_host_link_site(const uint8_t *site) { return site[-1] == 0xE9; }   /* jmp rel32 */

UAM_HOT("40_jit_host")
void jit_host_link(uint8_t *site, const uint8_t *target)
{
    /* site is the rel32 of a jmp: 0 falls through to the miss path */
    const int32_t rel = target ? (int32_t)(target - (site + 4)) : 0;
    memcpy(site, &rel, 4);
}

void jit_host_spill(uam_jit *j, uint32_t t, int reg) { st_temp(j, t, reg); }
void jit_host_fill(uam_jit *j, uint32_t t, int reg) { ld_mem(j, reg, RBP, (int32_t)(8 * t)); }

#endif /* __x86_64__ */
