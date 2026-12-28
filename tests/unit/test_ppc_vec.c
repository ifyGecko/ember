/*
 * test_ppc_vec.c - The PowerPC vector facility (uam_isa_ppc32v, isa/ppc32/ppc_vec.c), on
 * the interpreter and the JIT with hand-assembled programs.
 *
 * Expected values are written out from the AltiVec Technology Programming Environments
 * Manual (PEM), Rev. 3, or come from a model of its own that works on registers as sixteen
 * bytes, element 0 first, and shares nothing with the lifter:
 *
 *   - the vector-unavailable interrupt (PEM 2.4, 5.4): every instruction but the
 *     data-stream touches, SRR0, SRR1, the MSR after it, rfi putting MSR[VEC] back
 *   - loads and stores at every offset of a quadword (the low address bits are ignored,
 *     PEM 3.1.1), the elements they name, at a page's end and into an unmapped one
 *   - lvsl and lvsr for the sixteen shifts, vspltis* for the 32 immediates
 *   - the logical instructions and vsel, every bit combination
 *   - the VSCR's image and its reserved bits; VRSAVE in problem state with MSR[VEC] = 0
 *   - random programs of all of these with registers and memory that overlap
 *   - snapshots, the debugger view, uam_ppc_configure's refusals, and a hart without the
 *     facility (both descriptors)
 */
#include <stdio.h>
#include <string.h>

#include "test_machine.h"
#include "uam/debug.h"
#include "uam/isa/ppc.h"
#include "uam/snapshot.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

#define EQ64(got, want, what) do {                                         \
        uint64_t g_ = (got), w_ = (want);                                  \
        CHECK(g_ == w_, "%s: got 0x%llx want 0x%llx", what,                \
              (unsigned long long)g_, (unsigned long long)w_);             \
    } while (0)

#define SR_MSR   0x1000u
#define SPR_DSISR 18u
#define SPR_DAR  19u
#define SPR_SRR0 26u
#define SPR_SRR1 27u

#define MSR_VEC 0x02000000u
#define MSR_EE  0x8000u
#define MSR_PR  0x4000u
#define MSR_FP  0x2000u
#define MSR_ME  0x1000u
#define MSR_DR  0x0010u

/* The register file of ppc32v (isa/ppc32/ppc.h): byte element k of VR n. */
#define OFF_VSCR   408u
#define OFF_VRSAVE 412u
#define OFF_VB(n, k) (416u + 16u * (n) + 15u - (k))

#define B_SELF 0x48000000u
#define RFI    0x4C000064u
static uint32_t MFSPR(unsigned rd, unsigned n) { return 0x7C0002A6u | rd << 21 | (n & 31) << 16 | (n >> 5) << 11; }
static uint32_t MTSPR(unsigned n, unsigned rs) { return 0x7C0003A6u | rs << 21 | (n & 31) << 16 | (n >> 5) << 11; }
/* opcode 31, X form; opcode 4, VX and VA forms */
static uint32_t X(unsigned xo, unsigned d, unsigned a, unsigned b) { return 31u << 26 | d << 21 | a << 16 | b << 11 | xo << 1; }
static uint32_t VX(unsigned xo, unsigned d, unsigned a, unsigned b) { return 4u << 26 | d << 21 | a << 16 | b << 11 | xo; }
static uint32_t VSEL(unsigned d, unsigned a, unsigned b, unsigned c) { return 4u << 26 | d << 21 | a << 16 | b << 11 | c << 6 | 42; }

enum { LVSL = 6, LVEBX = 7, LVSR = 38, LVEHX = 39, LVEWX = 71, LVX = 103, STVEBX = 135, STVEHX = 167,
       STVEWX = 199, STVX = 231, DST = 342, LVXL = 359, DSTST = 374, STVXL = 487, DSS = 822 };
enum { VSPLTISB = 780, VSPLTISH = 844, VSPLTISW = 908, VAND = 1028, VANDC = 1092, VOR = 1156,
       VXOR = 1220, VNOR = 1284, MFVSCR = 1540, MTVSCR = 1604 };

static uam_cpu *cpu0(uam_machine *m) { return uam_machine_cpu(m, 0); }

static void put32(uam_machine *m, uint64_t pa, uint32_t w)
{
    uint8_t b[4] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, b, 4) == UAM_OK, "load word at 0x%llx", (unsigned long long)pa);
}

static uint8_t mem8(uam_machine *m, uint64_t pa)
{
    uint64_t v = 0;
    CHECK(uam_bus_read(uam_machine_bus(m), pa, 1, UAM_ACC_BE | UAM_ACC_DEBUG, &v) == UAM_OK, "read byte");
    return (uint8_t)v;
}

static uint32_t gpr(uam_machine *m, unsigned r) { return (uint32_t)uam_cpu_reg_read(cpu0(m), r * 4, 32); }
static void set_gpr(uam_machine *m, unsigned r, uint32_t v) { uam_cpu_reg_write(cpu0(m), r * 4, 32, v); }
static void sysw(uam_machine *m, uint32_t id, uint32_t v) { cpu0(m)->isa->sysreg_write(cpu0(m), id, v); }
static uint32_t sysr(uam_machine *m, uint32_t id)
{
    uint64_t v = 0;
    cpu0(m)->isa->sysreg_read(cpu0(m), id, &v);
    return (uint32_t)v;
}

typedef struct vec { uint8_t b[16]; } vec;

static vec get_vr(uam_machine *m, unsigned n)
{
    vec v;
    for (unsigned k = 0; k < 16; k++)
        v.b[k] = (uint8_t)uam_cpu_reg_read(cpu0(m), OFF_VB(n, k), 8);
    return v;
}

static void set_vr(uam_machine *m, unsigned n, vec v)
{
    for (unsigned k = 0; k < 16; k++)
        uam_cpu_reg_write(cpu0(m), OFF_VB(n, k), 8, v.b[k]);
}

static vec words(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    const uint32_t w[4] = { a, b, c, d };
    vec v;
    for (unsigned k = 0; k < 16; k++)
        v.b[k] = (uint8_t)(w[k / 4] >> (24 - 8 * (k % 4)));
    return v;
}

static void eqv(uam_machine *m, unsigned n, vec want, const char *what, unsigned arg)
{
    const vec got = get_vr(m, n);
    char g[33], w[33];
    for (unsigned k = 0; k < 16; k++) {
        snprintf(g + 2 * k, 3, "%02x", got.b[k]);
        snprintf(w + 2 * k, 3, "%02x", want.b[k]);
    }
    CHECK(!memcmp(&got, &want, 16), "%s (%u): vr%u = %s want %s", what, arg, n, g, w);
}

/* RAM at 0 (1 MiB), a spin at every vector; MSR = ME | VEC. */
static uam_machine *machine_of(const uam_isa *isa, const uam_ppc_config *cfg, bool jit)
{
    uam_machine *m = tm_new(isa);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 20) == UAM_OK, "map ram");
    if (cfg)
        CHECK(uam_ppc_configure(uam_machine_hart(m, 0), cfg) == UAM_OK, "configure");
    for (uint32_t v = 0x100; v <= 0xF00; v += 0x100)
        put32(m, v, B_SELF);
    put32(m, 0xF20, B_SELF);
    tm_seal_at(m, 0x1000);
    sysw(m, SR_MSR, MSR_ME | MSR_VEC);
    return m;
}

static uam_machine *vec_machine(bool jit) { return machine_of(&uam_isa_ppc32v, NULL, jit); }

/* Run the instructions of `code` (a spin after them) at the next free address, so that no
 * run finds the code of another there. Returns where they were put. */
static uint32_t next_code;
static uint32_t exec(uam_machine *m, const uint32_t *code, unsigned n)
{
    if (next_code < 0x1000 || next_code + 4 * n + 4 > 0x20000)
        next_code = 0x1000;
    const uint32_t at = next_code;
    for (unsigned k = 0; k < n; k++)
        put32(m, at + 4 * k, code[k]);
    put32(m, at + 4 * n, B_SELF);
    next_code += 4 * n + 4;
    cpu0(m)->pc = at;
    uam_machine_run(m, n + 2);
    return at;
}
static uint32_t exec1(uam_machine *m, uint32_t insn) { return exec(m, &insn, 1); }

static uint64_t rng = 0x123456789ABCDEFull;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}

/* ---- availability --------------------------------------------------------------- */

static const struct { const char *name; uint32_t insn; } all_insns[] = {
    { "lvebx", 0x7C41180Eu }, { "lvehx", 0x7C41184Eu }, { "lvewx", 0x7C41188Eu },
    { "lvx", 0x7C4118CEu }, { "lvxl", 0x7C411ACEu }, { "lvsl", 0x7C41180Cu }, { "lvsr", 0x7C41184Cu },
    { "stvebx", 0x7C41190Eu }, { "stvehx", 0x7C41194Eu }, { "stvewx", 0x7C41198Eu },
    { "stvx", 0x7C4119CEu }, { "stvxl", 0x7C411BCEu },
    { "mfvscr", 0x10400604u }, { "mtvscr", 0x10001E44u },
    { "vand", 0x10411C04u }, { "vandc", 0x10411C44u }, { "vor", 0x10411C84u }, { "vxor", 0x10411CC4u },
    { "vnor", 0x10411D04u }, { "vsel", 0x1041192Au },
    { "vspltisb", 0x105F030Cu }, { "vspltish", 0x105F034Cu }, { "vspltisw", 0x105F038Cu },
};
static const struct { const char *name; uint32_t insn; } streams[] = {
    { "dst", 0x7C011AACu }, { "dstt", 0x7E011AACu }, { "dstst", 0x7C011AECu }, { "dststt", 0x7E011AECu },
    { "dss", 0x7C00066Cu }, { "dssall", 0x7E00066Cu },
};

static void test_unavailable(bool jit)
{
    uam_machine *m = vec_machine(jit);
    set_gpr(m, 1, 0x30000);
    set_gpr(m, 3, 0x40);
    const vec v2 = words(1, 2, 3, 4);
    const uint32_t st = MSR_ME | MSR_EE | MSR_FP | MSR_PR;
    for (unsigned k = 0; k < UAM_ARRAY_LEN(all_insns); k++) {
        set_vr(m, 2, v2);
        sysw(m, SR_MSR, st);
        uint32_t at = exec1(m, all_insns[k].insn);
        EQ64(cpu0(m)->pc, 0xF20, all_insns[k].name);
        EQ64(sysr(m, SPR_SRR0), at, "SRR0: the instruction");
        EQ64(sysr(m, SPR_SRR1), st, "SRR1: the MSR");
        EQ64(sysr(m, SR_MSR), MSR_ME, "the MSR after it");
        eqv(m, 2, v2, all_insns[k].name, 0);
        sysw(m, SR_MSR, MSR_ME | MSR_VEC);
        at = exec1(m, all_insns[k].insn);
        EQ64(cpu0(m)->pc, at + 4, all_insns[k].name);
    }
    for (unsigned k = 0; k < UAM_ARRAY_LEN(streams); k++) {   /* never unavailable, no access */
        set_gpr(m, 1, 0x7FFFFF00u);
        sysw(m, SR_MSR, MSR_ME | (k & 1 ? MSR_PR : 0));
        uint32_t at = exec1(m, streams[k].insn);
        EQ64(cpu0(m)->pc, at + 4, streams[k].name);
    }

    /* an interrupt saves and clears VEC, and rfi puts it back */
    sysw(m, SR_MSR, MSR_ME | MSR_VEC);
    put32(m, 0xC00, RFI);
    const uint32_t code[] = { 0x44000002u /* sc */, VX(VOR, 5, 2, 2) };
    set_vr(m, 2, v2);
    cpu0(m)->pc = 0x1000;
    put32(m, 0x1000, code[0]);
    put32(m, 0x1004, code[1]);
    put32(m, 0x1008, B_SELF);
    uam_machine_run(m, 1);
    EQ64(sysr(m, SR_MSR), MSR_ME, "in the handler: VEC off");
    EQ64(sysr(m, SPR_SRR1), MSR_ME | MSR_VEC, "saved");
    uam_machine_run(m, 5);
    EQ64(cpu0(m)->pc, 0x1008, "back");
    EQ64(sysr(m, SR_MSR), MSR_ME | MSR_VEC, "VEC on again");
    eqv(m, 5, v2, "the vector instruction after rfi", 0);

    /* one block's address with VEC on and off: each state has its own code */
    for (unsigned k = 0; k < 6; k++) {
        sysw(m, SR_MSR, MSR_ME | (k & 1 ? MSR_VEC : 0));
        cpu0(m)->pc = 0x1004;
        uam_machine_run(m, 4);
        EQ64(cpu0(m)->pc, k & 1 ? 0x1008 : 0xF20, "VEC decides");
    }

    /* a vector instruction that does not exist: illegal */
    sysw(m, SR_MSR, MSR_ME | MSR_VEC);
    exec1(m, VX(2047, 1, 2, 3));
    EQ64(cpu0(m)->pc, 0x700, "opcode 4, no such form");
    EQ64(sysr(m, SPR_SRR1) & 0xFFFF0000u, 0x00080000u | MSR_VEC, "illegal instruction");
    tm_free(m);
}

/* ---- loads and stores ------------------------------------------------------------ */

static uint8_t pattern(uint32_t a) { return (uint8_t)(a * 37 + (a >> 8) * 11 + 5); }

static void fill(uam_machine *m, uint32_t from, uint32_t len)
{
    uint8_t b[256];
    for (uint32_t k = 0; k < len; k++)
        b[k] = pattern(from + k);
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), from, b, len) == UAM_OK, "fill");
}

static void test_memory(bool jit)
{
    static const struct { unsigned ld, st, size; } f[] = {
        { LVEBX, STVEBX, 1 }, { LVEHX, STVEHX, 2 }, { LVEWX, STVEWX, 4 }, { LVX, STVX, 16 }, { LVXL, STVXL, 16 },
    };
    uam_machine *m = vec_machine(jit);
    const vec s = words(0xA0A1A2A3u, 0xA4A5A6A7u, 0xA8A9AAABu, 0xACADAEAFu);
    for (unsigned k = 0; k < UAM_ARRAY_LEN(f); k++) {
        for (unsigned o = 0; o < 64; o++) {
            /* the last quadwords of a page and the first of the next */
            const uint32_t ea = 0x30FE0u + o, al = ea & ~(f[k].size - 1), base = 0x30FC0u;
            fill(m, base, 128);
            vec want = { { 0 } };   /* elements an element load does not name: 0 here */
            for (unsigned i = 0; i < f[k].size; i++)
                want.b[(al + i) & 15] = pattern(al + i);
            set_vr(m, 7, s);
            set_gpr(m, 4, ea - 0x1234);
            set_gpr(m, 5, 0x1234);
            exec1(m, X(f[k].ld, 7, 4, 5));
            eqv(m, 7, want, "load, rA + rB", o);
            set_vr(m, 31, s);
            set_gpr(m, 0, 0x5555);
            set_gpr(m, 5, ea);
            exec1(m, X(f[k].ld, 31, 0, 5));
            eqv(m, 31, want, "load, rA = 0", o);

            set_vr(m, 8, s);
            exec1(m, X(f[k].st, 8, 0, 5));
            eqv(m, 8, s, "a store leaves its register", o);
            bool ok = true;
            for (uint32_t a = base; a < base + 128; a++)
                ok = ok && mem8(m, a) == (a - al < f[k].size ? s.b[a & 15] : pattern(a));
            CHECK(ok, "store of %u bytes at offset %u: the element there, nothing else", f[k].size, o);
        }
    }

    /* the sum wraps at 32 bits */
    fill(m, 0x30000, 16);
    set_gpr(m, 4, 0xFFFFFFF0u);
    set_gpr(m, 5, 0x30013u);
    exec1(m, X(LVX, 9, 4, 5));
    CHECK(get_vr(m, 9).b[0] == pattern(0x30000) && get_vr(m, 9).b[15] == pattern(0x3000F), "EA wraps");
    tm_free(m);
}

/* Data translation on: 0x40000-0x5FFFF through a BAT to 0x80000, read/write, and
 * 0xA0000-0xBFFFF read only; nothing maps 0x60000. */
static void test_faults(bool jit)
{
    uam_machine *m = vec_machine(jit);
    sysw(m, 536, 0x00040000u | 0x3u);
    sysw(m, 537, 0x00080000u | 0x2u);
    sysw(m, 538, 0x000A0000u | 0x3u);
    sysw(m, 539, 0x000A0000u | 0x1u);
    fill(m, 0x9FFE0, 32);
    const vec s = words(1, 2, 3, 4);
    vec want;
    for (unsigned k = 0; k < 16; k++)
        want.b[k] = pattern(0x9FFF0 + k);

    sysw(m, SR_MSR, MSR_ME | MSR_VEC | MSR_DR);
    set_gpr(m, 5, 0x5FFFFu);   /* the last byte mapped: its quadword is */
    exec1(m, X(LVX, 3, 0, 5));
    eqv(m, 3, want, "lvx at the mapping's end", 0);

    static const struct { unsigned xo; uint32_t ea, dar, dsisr; } f[] = {
        { LVX,    0x6000Bu, 0x60000u, 0x40000000u }, { LVXL,   0x6001Fu, 0x60010u, 0x40000000u },
        { LVEBX,  0x60003u, 0x60003u, 0x40000000u }, { LVEHX,  0x60003u, 0x60002u, 0x40000000u },
        { LVEWX,  0x60007u, 0x60004u, 0x40000000u }, { STVX,   0x6000Bu, 0x60000u, 0x42000000u },
        { STVEBX, 0x60001u, 0x60001u, 0x42000000u }, { STVEHX, 0xA0007u, 0xA0006u, 0x0A000000u },
        { STVEWX, 0xA0007u, 0xA0004u, 0x0A000000u }, { STVXL,  0xA0018u, 0xA0010u, 0x0A000000u },
    };
    fill(m, 0xA0000, 32);
    for (unsigned k = 0; k < UAM_ARRAY_LEN(f); k++) {
        set_vr(m, 3, s);
        set_gpr(m, 5, f[k].ea);
        sysw(m, SR_MSR, MSR_ME | MSR_VEC | MSR_DR);
        const uint32_t at = exec1(m, X(f[k].xo, 3, 0, 5));
        EQ64(cpu0(m)->pc, 0x300, "data storage interrupt");
        EQ64(sysr(m, SPR_SRR0), at, "at the instruction");
        EQ64(sysr(m, SPR_DAR), f[k].dar, "DAR: the aligned address");
        EQ64(sysr(m, SPR_DSISR), f[k].dsisr, "DSISR");
        eqv(m, 3, s, "the register is as it was", f[k].xo);
    }
    bool same = true;
    for (uint32_t a = 0xA0000; a < 0xA0020; a++)
        same = same && mem8(m, a) == pattern(a);
    CHECK(same, "and so is what it may not write");
    /* a data-stream touch of the unmapped page takes nothing */
    sysw(m, SR_MSR, MSR_ME | MSR_VEC | MSR_DR);
    set_gpr(m, 5, 0x60000u);
    const uint32_t at = exec1(m, X(DST, 0, 5, 5));
    EQ64(cpu0(m)->pc, at + 4, "dst of an unmapped page");
    tm_free(m);
}

/* ---- registers --------------------------------------------------------------------- */

static void test_shift_controls(bool jit)
{
    uam_machine *m = vec_machine(jit);
    for (unsigned sh = 0; sh < 16; sh++) {
        vec l, r;
        for (unsigned k = 0; k < 16; k++) {
            l.b[k] = (uint8_t)(sh + k);
            r.b[k] = (uint8_t)(16 - sh + k);
        }
        set_gpr(m, 4, 0xDEAD0000u);   /* no access: any address */
        set_gpr(m, 5, 0xBEE0u + sh);
        exec1(m, X(LVSL, 1, 4, 5));
        exec1(m, X(LVSR, 2, 4, 5));
        eqv(m, 1, l, "lvsl", sh);
        eqv(m, 2, r, "lvsr", sh);
        exec1(m, X(LVSL, 3, 0, 5));
        eqv(m, 3, l, "lvsl, rA = 0", sh);
    }
    /* two of the PEM's rows as printed */
    set_gpr(m, 5, 3);
    exec1(m, X(LVSL, 1, 0, 5));
    eqv(m, 1, words(0x03040506u, 0x0708090Au, 0x0B0C0D0Eu, 0x0F101112u), "lvsl", 3);
    exec1(m, X(LVSR, 1, 0, 5));
    eqv(m, 1, words(0x0D0E0F10u, 0x11121314u, 0x15161718u, 0x191A1B1Cu), "lvsr", 3);

    for (int i = -16; i < 16; i++) {
        const uint32_t b = (uint8_t)i, h = (uint16_t)i, w = (uint32_t)i;
        exec1(m, VX(VSPLTISB, 9, (unsigned)i & 31, 0));
        eqv(m, 9, words(b * 0x01010101u, b * 0x01010101u, b * 0x01010101u, b * 0x01010101u), "vspltisb", b);
        exec1(m, VX(VSPLTISH, 9, (unsigned)i & 31, 0));
        eqv(m, 9, words(h * 0x10001u, h * 0x10001u, h * 0x10001u, h * 0x10001u), "vspltish", b);
        exec1(m, VX(VSPLTISW, 9, (unsigned)i & 31, 0));
        eqv(m, 9, words(w, w, w, w), "vspltisw", b);
    }
    tm_free(m);
}

static void test_logical(bool jit)
{
    uam_machine *m = vec_machine(jit);
    const vec a = words(0x00FF00FFu, 0x0F0F0F0Fu, 0x33333333u, 0x12345678u);
    const vec b = words(0x0000FFFFu, 0x00FF00FFu, 0x55555555u, 0x9ABCDEF0u);
    const vec c = words(0xFF00FF00u, 0x33333333u, 0x0F0F0F0Fu, 0x0F1E2D3Cu);
    for (unsigned alias = 0; alias < 4; alias++) {   /* vD apart, vA, vB, vC */
        const unsigned d = alias == 0 ? 20 : alias;
        static const unsigned op[] = { VAND, VANDC, VOR, VXOR, VNOR, 0 };
        for (unsigned k = 0; k < 6; k++) {
            set_vr(m, 1, a);
            set_vr(m, 2, b);
            set_vr(m, 3, c);
            exec1(m, op[k] ? VX(op[k], d, 1, 2) : VSEL(d, 1, 2, 3));
            vec w;
            for (unsigned i = 0; i < 16; i++) {
                const uint8_t x = a.b[i], y = b.b[i], z = c.b[i];
                const uint8_t r[] = { (uint8_t)(x & y), (uint8_t)(x & ~y), (uint8_t)(x | y), (uint8_t)(x ^ y),
                                      (uint8_t)~(x | y), (uint8_t)((x & ~z) | (y & z)) };
                w.b[i] = r[k];
            }
            eqv(m, d, w, "logical", k);
        }
    }
    tm_free(m);
}

static void test_status(bool jit)
{
    uam_machine *m = vec_machine(jit);
    EQ64(uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), 0, "VSCR after reset");
    set_vr(m, 4, words(0x11111111u, 0x22222222u, 0x33333333u, 0x00010001u));
    exec1(m, VX(MTVSCR, 0, 0, 4));
    exec1(m, VX(MFVSCR, 5, 0, 0));
    eqv(m, 5, words(0, 0, 0, 0x00010001u), "NJ and SAT, right-justified", 0);
    set_vr(m, 4, words(0, 0, 0, 0xFFFFFFFFu));
    const uint32_t both[] = { VX(MTVSCR, 0, 0, 4), VX(MFVSCR, 5, 0, 0) };   /* in one block */
    exec(m, both, 2);
    eqv(m, 5, words(0, 0, 0, 0x00010001u), "the reserved bits read 0", 0);
    set_vr(m, 4, words(~0u, ~0u, ~0u, 0));
    exec(m, both, 2);
    eqv(m, 5, words(0, 0, 0, 0), "cleared", 0);

    /* VRSAVE (SPR 256): a user register MSR[VEC] does not protect */
    sysw(m, SR_MSR, MSR_ME | MSR_PR);
    set_gpr(m, 6, 0x89ABCDEFu);
    const uint32_t save[] = { MTSPR(256, 6), MFSPR(7, 256) };
    const uint32_t at = exec(m, save, 2);
    EQ64(cpu0(m)->pc, at + 8, "problem state, VEC = 0: no interrupt");
    EQ64(gpr(m, 7), 0x89ABCDEFu, "VRSAVE");
    EQ64(uam_cpu_reg_read(cpu0(m), OFF_VRSAVE, 32), 0x89ABCDEFu, "in the register file");
    uam_machine_reset(m, 0x1000);
    EQ64(uam_cpu_reg_read(cpu0(m), OFF_VRSAVE, 32), 0, "a reset clears it");
    EQ64(sysr(m, SR_MSR) & MSR_VEC, 0, "and MSR[VEC]");
    tm_free(m);
}

/* ---- random programs ---------------------------------------------------------------- */

/* The state the programs work on: few registers and little memory, so that they overlap. */
#define NR 6u
#define MEM 0x30000u
typedef struct model { vec v[NR]; uint8_t mem[64]; uint32_t vscr; } model;

/* One random instruction, done to the model. Its address is r8 (MEM) + r<9 + k>, r9.. r16
 * holding offs[]. */
static uint32_t step(model *s, const uint32_t *offs)
{
    const unsigned d = rnd() % NR, a = rnd() % NR, b = rnd() % NR, c = rnd() % NR, k = rnd() % 8;
    const uint32_t o = offs[k];
    vec r = { { 0 } };
    static const struct { unsigned ld, st, size; } f[] = {
        { LVEBX, STVEBX, 1 }, { LVEHX, STVEHX, 2 }, { LVEWX, STVEWX, 4 }, { LVX, STVX, 16 },
    };
    const unsigned what = rnd() % 14;
    if (what < 8) {
        const unsigned size = f[what / 2].size;
        const uint32_t al = o & ~(size - 1);
        for (unsigned i = 0; i < size; i++) {
            if (what & 1)
                s->mem[al + i] = s->v[d].b[(al + i) & 15];
            else
                r.b[(al + i) & 15] = s->mem[al + i];
        }
        if (!(what & 1))
            s->v[d] = r;
        return X(what & 1 ? f[what / 2].st : f[what / 2].ld, d, 8, 9 + k);
    }
    if (what == 8) {
        const bool right = rnd() & 1;
        for (unsigned i = 0; i < 16; i++)
            r.b[i] = (uint8_t)(i + (right ? 16 - (o & 15) : (o & 15)));
        s->v[d] = r;
        return X(right ? LVSR : LVSL, d, 8, 9 + k);
    }
    if (what == 9) {
        r = words(0, 0, 0, s->vscr);
        s->v[d] = r;
        return VX(MFVSCR, d, 0, 0);
    }
    if (what == 10) {
        s->vscr = (s->v[b].b[13] & 1u) << 16 | (s->v[b].b[15] & 1u);
        return VX(MTVSCR, 0, 0, b);
    }
    if (what == 11) {
        const int i = (int)(rnd() % 32) - 16;
        s->v[d] = words((uint32_t)i, (uint32_t)i, (uint32_t)i, (uint32_t)i);
        return VX(VSPLTISW, d, (unsigned)i & 31, 0);
    }
    if (what == 12) {
        for (unsigned i = 0; i < 16; i++)
            r.b[i] = (uint8_t)((s->v[a].b[i] & ~s->v[c].b[i]) | (s->v[b].b[i] & s->v[c].b[i]));
        s->v[d] = r;
        return VSEL(d, a, b, c);
    }
    const bool nor = rnd() & 1;
    for (unsigned i = 0; i < 16; i++)
        r.b[i] = (uint8_t)(nor ? ~(s->v[a].b[i] | s->v[b].b[i]) : s->v[a].b[i] ^ s->v[b].b[i]);
    s->v[d] = r;
    return VX(nor ? VNOR : VXOR, d, a, b);
}

static void test_random(bool jit)
{
    uam_machine *m = vec_machine(jit);
    rng = 0x123456789ABCDEFull;
    for (unsigned round = 0; round < 1500; round++) {
        model s;
        uint32_t offs[8], code[24];
        for (unsigned n = 0; n < NR; n++) {
            s.v[n] = words(rnd(), rnd(), rnd(), rnd());
            set_vr(m, n, s.v[n]);
        }
        for (unsigned k = 0; k < 64; k++)
            s.mem[k] = (uint8_t)rnd();
        CHECK(uam_bus_load_bytes(uam_machine_bus(m), MEM, s.mem, 64) == UAM_OK, "memory");
        s.vscr = 0;
        uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, 0);
        set_gpr(m, 8, MEM);
        for (unsigned k = 0; k < 8; k++)
            set_gpr(m, 9 + k, offs[k] = rnd() % 64);
        const unsigned n = 4 + rnd() % 21;
        for (unsigned k = 0; k < n; k++)
            code[k] = step(&s, offs);
        const uint32_t at = exec(m, code, n);
        EQ64(cpu0(m)->pc, at + 4 * n, "the program ran");
        for (unsigned k = 0; k < NR; k++)
            eqv(m, k, s.v[k], "random program", round);
        bool same = true;
        for (unsigned k = 0; k < 64; k++)
            same = same && mem8(m, MEM + k) == s.mem[k];
        CHECK(same, "random program %u: memory", round);
        EQ64(uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), s.vscr, "VSCR");
        if (n_failed > 20)
            break;
    }
    tm_free(m);
}

/* ---- snapshots, the debugger, configuration ------------------------------------------ */

static vec numbered(unsigned n) { return words(n * 0x01010101u, ~n, n << 20 | 0x55u, 0xF0000000u + n); }

static void check_numbered(uam_machine *m, const char *what)
{
    for (unsigned n = 0; n < 32; n++)
        eqv(m, n, numbered(n), what, n);
    EQ64(uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), 0x00010001u, what);
    EQ64(uam_cpu_reg_read(cpu0(m), OFF_VRSAVE, 32), 0xC0000003u, what);
    EQ64(sysr(m, SR_MSR), MSR_ME | MSR_VEC, what);
}

static void test_snapshot(bool jit)
{
    uam_machine *m = vec_machine(jit);
    for (unsigned n = 0; n < 32; n++)
        set_vr(m, n, numbered(n));
    uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, 0x00010001u);
    uam_cpu_reg_write(cpu0(m), OFF_VRSAVE, 32, 0xC0000003u);
    put32(m, 0x1000, VX(VOR, 1, 2, 2));
    put32(m, 0x1004, B_SELF);
    cpu0(m)->pc = 0x1000;
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "take");
    for (unsigned n = 0; n < 32; n++)
        set_vr(m, n, words(9, 9, 9, 9));
    uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, 0);
    uam_cpu_reg_write(cpu0(m), OFF_VRSAVE, 32, 0);
    sysw(m, SR_MSR, 0);
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore");
    check_numbered(m, "restored");
    uam_machine_run(m, 2);
    EQ64(cpu0(m)->pc, 0x1004, "it runs on with MSR[VEC]");
    eqv(m, 1, numbered(2), "vor after the restore", 0);

    uam_machine *o = vec_machine(!jit);   /* a second machine, the other backend */
    sysw(o, SR_MSR, 0);
    CHECK(uam_snapshot_restore(o, s) == UAM_OK, "restore into another machine");
    check_numbered(o, "in another machine");
    tm_free(o);
    o = machine_of(&uam_isa_ppc32, NULL, jit);
    fprintf(stderr, "test_ppc_vec: a refused restore follows\n");
    CHECK(uam_snapshot_restore(o, s) != UAM_OK, "a hart without vector registers refuses it");
    tm_free(o);
    uam_snapshot_free(s);
    tm_free(m);
}

static void test_debugger(void)
{
    uam_machine *m = vec_machine(false);
    uam_cpu *c = cpu0(m);
    unsigned r = 0;
    EQ64(uam_debug_reg_count(c), 105, "registers of the view");
    static const struct { const char *name; unsigned no, size; } t[] = {
        { "r0", 0, 4 }, { "r31", 31, 4 }, { "f0", 32, 8 }, { "f31", 63, 8 }, { "pc", 64, 4 },
        { "msr", 65, 4 }, { "xer", 69, 4 }, { "fpscr", 70, 4 }, { "vr0", 71, 16 }, { "vr31", 102, 16 },
        { "vscr", 103, 4 }, { "vrsave", 104, 4 },
    };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(t); k++) {
        CHECK(uam_isa_reg_by_name(c->isa, t[k].name, &r) && r == t[k].no, "%s: number %u", t[k].name, r);
        EQ64(uam_debug_reg_size(c, t[k].no), t[k].size, t[k].name);
    }
    const vec v = words(0x00112233u, 0x44556677u, 0x8899AABBu, 0xCCDDEEFFu);
    uint8_t buf[UAM_DEBUG_REG_MAX] = { 0 };
    CHECK(uam_debug_reg_write(c, 71 + 17, 0, v.b), "write vr17");
    eqv(m, 17, v, "vr17, element 0 first", 0);
    CHECK(uam_debug_reg_read(c, 71 + 17, NULL, buf) && !memcmp(buf, v.b, 16), "read vr17");
    uint64_t x = 0;
    CHECK(uam_debug_reg_write(c, 103, 0xFFFFFFFFu, NULL) && uam_debug_reg_read(c, 103, &x, NULL), "vscr");
    EQ64(x, 0x00010001u, "vscr: its defined bits");
    CHECK(uam_debug_reg_write(c, 104, 0x12345678u, NULL) && uam_debug_reg_read(c, 104, &x, NULL), "vrsave");
    EQ64(x, 0x12345678u, "vrsave");
    CHECK(uam_debug_reg_write(c, 65, MSR_ME, NULL), "msr");
    set_gpr(m, 5, 0);
    exec1(m, X(LVSL, 1, 0, 5));
    EQ64(c->pc, 0xF20, "MSR[VEC] cleared by a debugger holds at once");
    tm_free(m);
}

static void test_config(bool jit)
{
    uam_machine *m = tm_new(&uam_isa_ppc32);
    uam_ppc_config c = uam_ppc_ref;
    CHECK(uam_ppc_is(&uam_isa_ppc32) && uam_ppc_is(&uam_isa_ppc32v), "both are PowerPC");
    c.altivec = true;
    EQ64(uam_ppc_configure(uam_machine_hart(m, 0), &c), UAM_ERR_INVALID, "ppc32 has no vector registers");
    tm_free(m);
    m = tm_new(&uam_isa_ppc32v);
    EQ64(uam_ppc_configure(uam_machine_hart(m, 0), &uam_ppc_booke_ref), UAM_ERR_INVALID, "ppc32v is classic");
    tm_free(m);

    /* a hart without the facility, on either descriptor: MSR[VEC] stays 0, everything is
     * illegal, the data-stream touches too, and SPR 256 is an SPR like any other */
    for (unsigned k = 0; k < 2; k++) {
        m = machine_of(k ? &uam_isa_ppc32v : &uam_isa_ppc32, &uam_ppc_ref, jit);
        EQ64(sysr(m, SR_MSR), MSR_ME, "no MSR[VEC]");
        const uint32_t insns[] = { VX(VOR, 1, 1, 1), X(LVX, 1, 0, 5), X(DSS, 0, 0, 0), VX(MFVSCR, 1, 0, 0) };
        for (unsigned i = 0; i < UAM_ARRAY_LEN(insns); i++) {
            exec1(m, insns[i]);
            EQ64(cpu0(m)->pc, 0x700, "illegal");
        }
        set_gpr(m, 6, 0x1357);
        const uint32_t spr[] = { MTSPR(256, 6), MFSPR(7, 256) };
        exec(m, spr, 2);
        EQ64(gpr(m, 7), 0x1357, "supervisor: storage");
        sysw(m, SR_MSR, MSR_ME | MSR_PR);
        exec1(m, MFSPR(7, 256));
        EQ64(cpu0(m)->pc, 0x700, "problem state: illegal");
        tm_free(m);
    }
}

int main(void)
{
    for (unsigned jit = 0; jit < 2; jit++) {
        next_code = 0x1000;
        test_unavailable(jit);
        test_memory(jit);
        test_faults(jit);
        test_shift_controls(jit);
        test_logical(jit);
        test_status(jit);
        test_random(jit);
        test_snapshot(jit);
        test_config(jit);
    }
    test_debugger();
    printf("test_ppc_vec: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
