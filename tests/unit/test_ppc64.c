/*
 * test_ppc64.c - The 64-bit PowerPC descriptor (uam_isa_ppc64) in real mode (with
 * translation on: test_ppc64_mmu.c).
 *
 * Every integer instruction that is new at 64 bits, and every one whose word form leaves
 * something in a GPR's high half, hand-encoded and run through lifted code on the
 * interpreter and the JIT (lifted_pin.h) over edge operands: shift counts of 0, 63, 64 and
 * more, masks that wrap, division by zero and overflow, carries across bit 32 and out of
 * bit 0, the record and OE forms. The expected values come from a model of its own below,
 * which works bit by bit or in 128 bits as the books' definitions do. All of that in
 * 64-bit and in 32-bit mode, from the same code addresses, so that translated code is
 * told apart by the mode. Then loads and stores at addresses above 4 GiB, what wraps at
 * 4 GiB in 32-bit mode, mode switches inside and between blocks, the conversions between
 * doublewords and floating point, every interrupt's SRR0, SRR1, MSR, DAR and DSISR from
 * both modes and both privilege states, rfid, a system call answered by an exception
 * observer, reservations, branches, traps and interrupts, the MSR, the CPU
 * model's refusals, the "spr" space, a snapshot, a 64-bit big-endian ELF image, and
 * its function symbols in both versions of the ELF ABI.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "lifted_pin.h"
#include "test_machine.h"
#include "uam/isa/ppc.h"
#include "uam/loader.h"
#include "uam/snapshot.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond) && n_failed++ < 40) {                                  \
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

__extension__ typedef __int128 s128;
__extension__ typedef unsigned __int128 u128;

#define HIGH UINT64_C(0x100000000)      /* RAM above 4 GiB */
#define CODE UINT64_C(0x10000)
#define SR_MSR 0x1000u
#define MSR_SF (UINT64_C(1) << 63)
#define MSR_HV (UINT64_C(1) << 60)
#define MSR_EE 0x8000u
#define MSR_PR 0x4000u
#define MSR_FP 0x2000u
#define MSR_ME 0x1000u
#define MSR_IR 0x20u
#define MSR_DR 0x10u
#define MSR_RI 0x2u
#define TOP UINT64_C(0xFFFFF000)        /* the last page below 4 GiB, RAM too */
#define TRAP_WORD 0x7FE00008u

enum { R_F = 32, R_PC = 64, R_MSR, R_CR, R_LR, R_CTR, R_XER, R_FPSCR };   /* the debugger's numbers */

typedef struct mach { uam_machine *m; lp_ctx lp; int jit; } mach;
static mach M[2];
static bool m32;                          /* the machines are in 32-bit mode */

static uint64_t reg(uam_machine *m, unsigned n)
{
    uint64_t v = 0;
    uam_cpu *c = uam_machine_cpu(m, 0);
    CHECK(c->isa->gdb->read_reg(c, n, &v), "register %u", n);
    return v;
}
static void set(uam_machine *m, unsigned n, uint64_t v)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    CHECK(c->isa->gdb->write_reg(c, n, v), "register %u", n);
    uam_cpu_regs_written(c);
}
static void mode(bool narrow)
{
    m32 = narrow;
    for (int k = 0; k < 2; k++)
        set(M[k].m, R_MSR, narrow ? 0 : MSR_SF);
}
static uint64_t sysr(uam_machine *m, uint32_t id)
{
    uint64_t v = 0;
    uam_cpu *c = uam_machine_cpu(m, 0);
    c->isa->sysreg_read(c, id, &v);
    return v;
}
static void be32(uint8_t *b, uint32_t w)
{
    for (int k = 0; k < 4; k++)
        b[k] = (uint8_t)(w >> (24 - 8 * k));
}
static void put(uam_machine *m, uint64_t pa, unsigned n, uint64_t v)
{
    uint8_t b[8];
    for (unsigned k = 0; k < n; k++)
        b[k] = (uint8_t)(v >> (8 * (n - 1 - k)));
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, b, n) == UAM_OK, "load");
}
static uint64_t get(uam_machine *m, uint64_t pa)
{
    uint64_t v = 0;
    CHECK(uam_bus_read(uam_machine_bus(m), pa, 8, UAM_ACC_BE | UAM_ACC_PHYS | UAM_ACC_DEBUG, &v) == UAM_OK, "peek");
    return v;
}

static uam_machine *machine(const uam_ppc_config *cfg, int jit)
{
    uam_machine *m = tm_new(&uam_isa_ppc64);
    if (!m || uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 4 << 20) != UAM_OK
        || uam_bus_map_ram(uam_machine_bus(m), "high", HIGH, 1 << 20) != UAM_OK
        || uam_bus_map_ram(uam_machine_bus(m), "top", TOP, 0x1000) != UAM_OK
        || (cfg && uam_ppc_configure(uam_machine_hart(m, 0), cfg) != UAM_OK)
        || (jit && !uam_machine_set_jit(m, true))) {
        fprintf(stderr, "machine init failed\n");
        exit(1);
    }
    for (uint32_t v = 0x100; v <= 0xD00; v += 0x100)
        put(m, v, 4, 0x48000000u);   /* b . */
    put(m, 0x380, 4, 0x48000000u);
    put(m, 0x480, 4, 0x48000000u);
    put(m, 0x1000, 4, 0x48000000u);
    return tm_seal_at(m, 0x1000);
}

/* ---- one instruction on both backends ---------------------------------------- */

typedef struct in { uint64_t a, b, d; unsigned so, ca; } in;      /* r4, r5, r3; XER */
typedef struct out { uint64_t d; unsigned so, ov, ca; int cr; unsigned skip_ov; } out;   /* cr: -1 none */

/* rD = r3, operands r4 and r5. cr is the field `crf`'s expected value. */
static void one(const char *name, uint32_t insn, in x, out want, unsigned crf)
{
    for (int k = 0; k < 2; k++) {
        uam_machine *m = M[k].m;
        uint8_t c[4], stop[4];
        be32(c, insn);
        be32(stop, TRAP_WORD);
        const uint64_t at = lp_place(&M[k].lp, c, 4, stop, 4);
        set(m, 3, x.d); set(m, 4, x.a); set(m, 5, x.b);
        set(m, R_CR, 0x55555555u);
        set(m, R_XER, (uint64_t)x.so << 31 | (uint64_t)x.ca << 29);
        const int r = lp_run(&M[k].lp, at, at + 4);
        const uint64_t d = reg(m, 3), xer = reg(m, R_XER), cr = reg(m, R_CR);
        const uint64_t wxer = (uint64_t)want.so << 31 | (uint64_t)want.ov << 30 | (uint64_t)want.ca << 29;
        uint64_t wcr = 0x55555555u;
        if (want.cr >= 0)
            wcr = (wcr & ~(UINT64_C(0xF) << (28 - 4 * crf))) | (uint64_t)want.cr << (28 - 4 * crf);
        CHECK(r == LP_DONE && d == want.d && xer == wxer && cr == wcr,
              "%s-%d %s (%08x) a=%016llx b=%016llx d=%016llx: run %d, %016llx xer %08llx cr %08llx, want "
              "%016llx xer %08llx cr %08llx", k ? "jit" : "interp", m32 ? 32 : 64, name, insn, (unsigned long long)x.a,
              (unsigned long long)x.b, (unsigned long long)x.d, r, (unsigned long long)d,
              (unsigned long long)xer, (unsigned long long)cr, (unsigned long long)want.d,
              (unsigned long long)wxer, (unsigned long long)wcr);
    }
}

/* A result against 0: in 32-bit mode its low word. */
static int cr_of(int64_t v, unsigned so) { v = m32 ? (int32_t)v : v; return (v < 0 ? 8 : v > 0 ? 4 : 2) | (int)so; }

/* The insn with and without Rc. */
static void both_rc(const char *name, uint32_t insn, in x, out w)
{
    w.cr = -1;
    one(name, insn, x, w, 0);
    w.cr = cr_of((int64_t)w.d, w.so);
    one(name, insn | 1, x, w, 0);
}

static const uint64_t V[] = {
    0, 1, 2, 63, 64, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x100000000, 0x7FFFFFFFFFFFFFFF,
    0x8000000000000000, 0xFFFFFFFF80000000, 0xFFFFFFFFFFFFFFFF, 0x8000000080000001, 0x123456789ABCDEF0,
};
#define NV UAM_ARRAY_LEN(V)

/* XO form rD=3 rA=4 rB=5; X form with rA=3 the target, rS=4, rB=5. */
static uint32_t XO(unsigned xo) { return 31u << 26 | 3 << 21 | 4 << 16 | 5 << 11 | xo << 1; }
static uint32_t X(unsigned xo) { return 31u << 26 | 4 << 21 | 3 << 16 | 5 << 11 | xo << 1; }
#define OE_BIT 0x400u

static void test_addsub(void)
{
    static const struct { const char *n; unsigned xo; bool inv; int b; int c; bool ca; } T[] = {
        /* b: 0 rB, 1 zero, 2 all ones; c: 0, 1, 2 = CA */
        { "add", 266, 0, 0, 0, 0 },  { "addc", 10, 0, 0, 0, 1 },   { "adde", 138, 0, 0, 2, 1 },
        { "addme", 234, 0, 2, 2, 1 }, { "addze", 202, 0, 1, 2, 1 }, { "subf", 40, 1, 0, 1, 0 },
        { "subfc", 8, 1, 0, 1, 1 },  { "subfe", 136, 1, 0, 2, 1 }, { "subfme", 232, 1, 2, 2, 1 },
        { "subfze", 200, 1, 1, 2, 1 }, { "neg", 104, 1, 1, 1, 0 },
    };
    for (size_t t = 0; t < UAM_ARRAY_LEN(T); t++)
        for (size_t i = 0; i < NV; i++) for (size_t j = 0; j < NV; j++) for (unsigned f = 0; f < 4; f++) {
            in x = { V[i], V[j], 0x1111, f & 1, f >> 1 };
            const uint32_t insn = XO(T[t].xo) & ~(T[t].b ? 31u << 11 : 0);   /* no rB: the field is 0 */
            uint64_t a = T[t].inv ? ~x.a : x.a, b = T[t].b == 0 ? x.b : T[t].b == 1 ? 0 : ~UINT64_C(0);
            unsigned c = T[t].c == 2 ? x.ca : (unsigned)T[t].c;
            u128 u = (u128)a + b + c;
            s128 s = (s128)(int64_t)a + (int64_t)b + c;
            out w = { .d = (uint64_t)u, .so = x.so };
            bool ov = s != (int64_t)(uint64_t)u;
            if (m32) {      /* CA and OV of the low words */
                u = (u128)(uint32_t)a + (uint32_t)b + c;
                s = (s128)(int32_t)a + (int32_t)b + c;
                ov = s != (int32_t)(uint32_t)u;
            }
            w.ca = T[t].ca ? (unsigned)(u >> (m32 ? 32 : 64)) : x.ca;
            both_rc(T[t].n, insn, x, w);
            w.ov = ov;
            w.so |= w.ov;
            both_rc(T[t].n, insn | OE_BIT, x, w);
        }
#define CA(a, b, c) (m32 ? (unsigned)(((uint64_t)(uint32_t)(a) + (uint32_t)(b) + (c)) >> 32) \
                       : (unsigned)(((u128)(uint64_t)(a) + (uint64_t)(b) + (c)) >> 64))
    /* the immediates: SIMM is sign-extended to 64 bits, addis' shifted word too */
    static const uint32_t S[] = { 0, 1, 0x7FFF, 0x8000, 0xFFFF };
    for (size_t i = 0; i < NV; i++) for (size_t j = 0; j < UAM_ARRAY_LEN(S); j++) {
        in x = { V[i], 0, 0, 1, 0 };
        const uint64_t si = (uint64_t)(int64_t)(int16_t)S[j], f = 3u << 21 | 4u << 16 | S[j];
        out w = { .so = 1, .cr = -1 };
        w.d = x.a + si; one("addi", 14u << 26 | (uint32_t)f, x, w, 0);
        w.d = x.a + si * 65536; one("addis", 15u << 26 | (uint32_t)f, x, w, 0);
        w.d = (uint64_t)((s128)(int64_t)x.a * (int64_t)si); one("mulli", 7u << 26 | (uint32_t)f, x, w, 0);
        u128 u = (u128)x.a + si;
        w.d = (uint64_t)u; w.ca = CA(x.a, si, 0u); one("addic", 12u << 26 | (uint32_t)f, x, w, 0);
        w.cr = cr_of((int64_t)w.d, 1); one("addic.", 13u << 26 | (uint32_t)f, x, w, 0);
        w.cr = -1;
        u = (u128)(uint64_t)~x.a + si + 1;
        w.d = (uint64_t)u; w.ca = CA(~x.a, si, 1u); one("subfic", 8u << 26 | (uint32_t)f, x, w, 0);
    }
}

static void test_muldiv(void)
{
    for (size_t i = 0; i < NV; i++) for (size_t j = 0; j < NV; j++) for (unsigned so = 0; so < 2; so++) {
        in x = { V[i], V[j], 0x2222, so, 1 };
        const int64_t a = (int64_t)x.a, b = (int64_t)x.b;
        const int32_t aw = (int32_t)x.a, bw = (int32_t)x.b;
        const uint64_t ones = ~UINT64_C(0);
        const s128 p = (s128)a * b;
        const u128 q = (u128)x.a * x.b;
        const bool dz = b == 0, dov = x.a == UINT64_C(1) << 63 && b == -1;
        const bool wz = bw == 0, wov = (uint32_t)aw == 0x80000000u && bw == -1;
        const struct { const char *n; unsigned xo; uint64_t d; int ov; } T[] = {
            { "mulld", 233, (uint64_t)p, p != (int64_t)p },
            { "mulhd", 73, (uint64_t)(p >> 64), -1 },
            { "mulhdu", 9, (uint64_t)(q >> 64), -1 },
            { "divd", 489, dz ? ones : dov ? x.a : (uint64_t)(a / b), dz || dov },
            { "divdu", 457, dz ? ones : x.a / x.b, dz },
            { "mullw", 235, (uint64_t)((int64_t)aw * bw), (int64_t)aw * bw != (int32_t)((int64_t)aw * bw) },
            /* undefined by the architecture, chosen here: a zero high half, the quotients */
            { "mulhw", 75, (uint32_t)(((int64_t)aw * bw) >> 32), -1 },
            { "mulhwu", 11, ((uint64_t)(uint32_t)aw * (uint32_t)bw) >> 32, -1 },
            { "divw", 491, wz ? 0xFFFFFFFFu : wov ? 0x80000000u : (uint32_t)(aw / bw), wz || wov },
            { "divwu", 459, wz ? 0xFFFFFFFFu : (uint32_t)aw / (uint32_t)bw, wz },
        };
        for (size_t t = 0; t < UAM_ARRAY_LEN(T); t++) {
            out w = { .d = T[t].d, .so = so, .ca = 1 };
            both_rc(T[t].n, XO(T[t].xo), x, w);
            if (T[t].ov >= 0) {
                w.ov = (unsigned)T[t].ov;
                w.so |= w.ov;
                both_rc(T[t].n, XO(T[t].xo) | OE_BIT, x, w);
            }
        }
    }
}

/* Bit n of a doubleword as the books number them; the mask from mb to me, wrapping. */
static uint64_t bit(unsigned n) { return UINT64_C(1) << (63 - n); }
static uint64_t mask(unsigned mb, unsigned me)
{
    uint64_t m = 0;
    for (unsigned n = mb;; n = (n + 1) & 63) {
        m |= bit(n);
        if (n == me)
            return m;
    }
}
static uint64_t rot(uint64_t v, unsigned n)
{
    while (n--)
        v = v << 1 | v >> 63;
    return v;
}
static uint64_t rot32(uint64_t v, unsigned n) { v = (uint32_t)v; return rot(v << 32 | v, n); }

static uint32_t MD(unsigned xo, unsigned sh, unsigned mbe)
{
    return 30u << 26 | 4 << 21 | 3 << 16 | (sh & 31) << 11 | (mbe & 31) << 6 | (mbe >> 5) << 5 | xo << 2 | (sh >> 5) << 1;
}

static void test_rotates(void)
{
    static const unsigned N[] = { 0, 1, 31, 32, 33, 62, 63 }, W[] = { 0, 1, 15, 16, 30, 31 };
    static const uint64_t VR[] = { 0x8000000000000001, 0x123456789ABCDEF0, 0xFFFFFFFF00000000, 0x80000001 };
    const uint64_t old = 0xA5A5A5A55A5A5A5A;
    for (size_t v = 0; v < UAM_ARRAY_LEN(VR); v++) {
        for (size_t i = 0; i < UAM_ARRAY_LEN(N); i++) for (size_t j = 0; j < UAM_ARRAY_LEN(N); j++) {
            const unsigned sh = N[i], m = N[j];
            in x = { VR[v], 0, old, 0, 1 };
            out w = { .ca = 1 };
            const uint64_t r = rot(x.a, sh), k = mask(m, 63 - sh);
            w.d = r & mask(m, 63); both_rc("rldicl", MD(0, sh, m), x, w);
            w.d = r & mask(0, m); both_rc("rldicr", MD(1, sh, m), x, w);
            w.d = r & k; both_rc("rldic", MD(2, sh, m), x, w);
            w.d = (r & k) | (old & ~k); both_rc("rldimi", MD(3, sh, m), x, w);
            x.b = sh | 0xFFFFFFFFFFFFFFC0;     /* only the low six bits count */
            w.d = r & mask(m, 63); both_rc("rldcl", MD(4, 5, m), x, w);
            w.d = r & mask(0, m); both_rc("rldcr", MD(4, 5, m) | 2, x, w);
        }
        for (size_t i = 0; i < UAM_ARRAY_LEN(W); i++) for (size_t j = 0; j < UAM_ARRAY_LEN(W); j++)
            for (size_t l = 0; l < UAM_ARRAY_LEN(W); l++) {
                const unsigned sh = W[i], mb = W[j], me = W[l];
                in x = { VR[v], sh | 0xFFFFFFE0u, old, 0, 0 };
                const uint32_t f = 4u << 21 | 3u << 16 | mb << 6 | me << 1;
                const uint64_t r = rot32(x.a, sh), k = mask(mb + 32, me + 32);
                out w = { .d = r & k };
                both_rc("rlwinm", 21u << 26 | f | sh << 11, x, w);
                both_rc("rlwnm", 23u << 26 | f | 5u << 11, x, w);
                w.d = (r & k) | (old & ~k);
                both_rc("rlwimi", 20u << 26 | f | sh << 11, x, w);
            }
    }
}

static void test_shifts(void)
{
    static const uint64_t N[] = { 0, 1, 31, 32, 33, 63, 64, 65, 127, 128, 0xFFFFFFFFFFFFFF80 };
    for (size_t i = 0; i < NV; i++) for (size_t j = 0; j < UAM_ARRAY_LEN(N); j++) {
        in x = { V[i], N[j], 0, 0, j & 1 };
        out w = { .ca = x.ca };
        const unsigned n = x.b & 127, nw = x.b & 63;
        const uint32_t lo = (uint32_t)x.a;
        w.d = n > 63 ? 0 : x.a << n; both_rc("sld", X(27), x, w);
        w.d = n > 63 ? 0 : x.a >> n; both_rc("srd", X(539), x, w);
        w.d = nw > 31 ? 0 : (uint32_t)(lo << nw); both_rc("slw", X(24), x, w);
        w.d = nw > 31 ? 0 : lo >> nw; both_rc("srw", X(536), x, w);
        /* arithmetic: floor of the division by 2^n; CA where a negative one was inexact */
        s128 s = (int64_t)x.a, q = s >> n;
        w.d = (uint64_t)q; w.ca = s < 0 && (u128)q << n != (u128)s;
        both_rc("srad", X(794), x, w);
        if (j < 6)
            both_rc("sradi", 31u << 26 | 4 << 21 | 3 << 16 | (n & 31) << 11 | 413 << 2 | (n >> 5) << 1, x, w);
        s = (int32_t)lo; q = s >> nw;
        w.d = (uint64_t)q; w.ca = s < 0 && (u128)q << nw != (u128)s;
        both_rc("sraw", X(792), x, w);
        if (nw < 32)
            both_rc("srawi", 31u << 26 | 4 << 21 | 3 << 16 | nw << 11 | 824 << 1, x, w);
    }
}

static unsigned lead(uint64_t v, unsigned w)
{
    unsigned n = 0;
    while (n < w && !(v >> (w - 1 - n) & 1))
        n++;
    return n;
}

static void test_logical(void)
{
    for (size_t i = 0; i < NV; i++) {
        in x = { V[i], 0, 0, 1, 1 };
        out w = { .so = 1, .ca = 1 };
        w.d = (uint64_t)(int64_t)(int8_t)x.a; both_rc("extsb", X(954) & ~(31u << 11), x, w);
        w.d = (uint64_t)(int64_t)(int16_t)x.a; both_rc("extsh", X(922) & ~(31u << 11), x, w);
        w.d = (uint64_t)(int64_t)(int32_t)x.a; both_rc("extsw", X(986) & ~(31u << 11), x, w);
        w.d = lead(x.a, 64); both_rc("cntlzd", X(58) & ~(31u << 11), x, w);
        w.d = lead((uint32_t)x.a, 32); both_rc("cntlzw", X(26) & ~(31u << 11), x, w);
        for (size_t j = 0; j < NV; j++) {
            x.b = V[j];
            const uint64_t a = x.a, b = x.b;
            w.d = a & b; both_rc("and", X(28), x, w);
            w.d = a & ~b; both_rc("andc", X(60), x, w);
            w.d = a | b; both_rc("or", X(444), x, w);
            w.d = a | ~b; both_rc("orc", X(412), x, w);
            w.d = a ^ b; both_rc("xor", X(316), x, w);
            w.d = ~(a & b); both_rc("nand", X(476), x, w);
            w.d = ~(a | b); both_rc("nor", X(124), x, w);
            w.d = ~(a ^ b); both_rc("eqv", X(284), x, w);
        }
        /* the immediates are zero-extended */
        const uint32_t f = 4u << 21 | 3u << 16 | 0x8001;
        w.cr = -1;
        w.d = x.a | 0x8001; one("ori", 24u << 26 | f, x, w, 0);
        w.d = x.a | 0x80010000u; one("oris", 25u << 26 | f, x, w, 0);
        w.d = x.a ^ 0x80010000u; one("xoris", 27u << 26 | f, x, w, 0);
        w.d = x.a & 0x80010000u; w.cr = cr_of((int64_t)w.d, 1); one("andis.", 29u << 26 | f, x, w, 0);
    }
}

static void test_compare(void)
{
    static const uint32_t S[] = { 0, 1, 0x7FFF, 0x8000, 0xFFFF };
    for (size_t i = 0; i < NV; i++) {
        const uint64_t a = V[i];
        for (size_t j = 0; j < NV; j++) {
            const uint64_t b = V[j];
            in x = { a, b, 7, 1, 0 };
            out w = { .d = 7, .so = 1 };
#define C3(p, q) (((p) < (q) ? 8 : (p) > (q) ? 4 : 2) | 1)
            const uint32_t f = 31u << 26 | 3u << 23 | 4u << 16 | 5u << 11, L = 1u << 21;
            w.cr = C3((int64_t)a, (int64_t)b); one("cmpd", f | L, x, w, 3);
            w.cr = C3((int32_t)a, (int32_t)b); one("cmpw", f, x, w, 3);
            w.cr = C3(a, b); one("cmpld", f | L | 32 << 1, x, w, 3);
            w.cr = C3((uint32_t)a, (uint32_t)b); one("cmplw", f | 32 << 1, x, w, 3);
        }
        for (size_t j = 0; j < UAM_ARRAY_LEN(S); j++) {
            const int64_t s = (int16_t)S[j];
            const uint64_t u = S[j];
            in x = { a, 0, 7, 1, 0 };
            out w = { .d = 7, .so = 1 };
            const uint32_t f = 3u << 23 | 4u << 16 | S[j], L = 1u << 21;
            w.cr = C3((int64_t)a, s); one("cmpdi", 11u << 26 | f | L, x, w, 3);
            w.cr = C3((int32_t)a, s); one("cmpwi", 11u << 26 | f, x, w, 3);
            w.cr = C3(a, u); one("cmpldi", 10u << 26 | f | L, x, w, 3);
            w.cr = C3((uint32_t)a, u); one("cmplwi", 10u << 26 | f, x, w, 3);
        }
    }
}

/* ---- sequences ----------------------------------------------------------------- */

/* Run `n` words and the trap after them on machine k; LP_* as lp_run says. */
static int seq(int k, const uint32_t *w, unsigned n, uint64_t *at)
{
    uint8_t c[128], stop[4];
    for (unsigned i = 0; i < n; i++)
        be32(c + 4 * i, w[i]);
    be32(stop, TRAP_WORD);
    const uint64_t a = lp_place(&M[k].lp, c, 4 * n, stop, 4);
    if (at)
        *at = a;
    return lp_run(&M[k].lp, a, a + 4 * n);
}

static void test_traps(void)
{
    for (size_t i = 0; i < NV; i++) for (size_t j = 0; j < NV; j++) for (unsigned to = 0; to < 32; to++) {
        const uint64_t a = V[i], b = V[j];
        const int64_t s = (int16_t)b;
        const uint32_t aw = (uint32_t)a, bw = (uint32_t)b;
#define TO(sa, sb, ua, ub) (((to & 16) && (sa) < (sb)) || ((to & 8) && (sa) > (sb)) || ((to & 4) && (ua) == (ub)) \
                            || ((to & 2) && (ua) < (ub)) || ((to & 1) && (ua) > (ub)))
        const struct { const char *n; uint32_t insn; bool hit; } T[] = {
            { "td", 31u << 26 | to << 21 | 4 << 16 | 5 << 11 | 68 << 1, TO((int64_t)a, (int64_t)b, a, b) },
            { "tw", 31u << 26 | to << 21 | 4 << 16 | 5 << 11 | 4 << 1, TO((int32_t)aw, (int32_t)bw, aw, bw) },
            { "tdi", 2u << 26 | to << 21 | 4 << 16 | (uint16_t)b, TO((int64_t)a, s, a, (uint64_t)s) },
        };
        for (size_t t = 0; t < UAM_ARRAY_LEN(T); t++) for (int k = 0; k < 2; k++) {
            set(M[k].m, 4, a);
            set(M[k].m, 5, b);
            const int r = seq(k, &T[t].insn, 1, NULL);
            CHECK(r == (T[t].hit ? LP_FAULT : LP_DONE), "%s to=%u %llx %llx: %d", T[t].n, to,
                  (unsigned long long)a, (unsigned long long)b, r);
        }
    }
}

static uint32_t D(unsigned op, unsigned rt, unsigned ra, unsigned d) { return op << 26 | rt << 21 | ra << 16 | (d & 0xFFFF); }
static uint32_t XM(unsigned xo) { return 31u << 26 | 3 << 21 | 4 << 16 | 5 << 11 | xo << 1; }

static void test_memory(void)
{
    /* The two high bits of an effective address do not reach the bus; the rest does. In
     * 32-bit mode no bit of the high half does, and an update form still writes all 64. */
    const uint64_t base = m32 ? 0x8000 : HIGH, junk = m32 ? UINT64_C(0xDEADBEEF00000000) : UINT64_C(3) << 62;
    const uint64_t pa = base + 0x200, ea = pa | junk, D1 = 0x8182838485868788, D2 = 0xF1F2F3F4F5F6F7F8;
    static const struct { const char *n; uint32_t i, x; uint64_t want; bool upd; } L[] = {
        { "ld", 58, 21, 0x8182838485868788, 0 },  { "ldu", 58, 53, 0x8182838485868788, 1 },
        { "lwa", 58, 341, 0xFFFFFFFF81828384, 0 }, { "lwz", 32, 23, 0x81828384, 0 },
        { "lwzu", 33, 55, 0x81828384, 1 },         { "lha", 42, 343, 0xFFFFFFFFFFFF8182, 0 },
        { "lhau", 43, 375, 0xFFFFFFFFFFFF8182, 1 }, { "lhz", 40, 279, 0x8182, 0 },
        { "lbz", 34, 87, 0x81, 0 },
    };
    for (int k = 0; k < 2; k++) {
        uam_machine *m = M[k].m;
        for (size_t t = 0; t < UAM_ARRAY_LEN(L); t++) for (int x = 0; x < 2; x++) for (int off = -8; off <= 8; off += 16) {
            const unsigned ds = !strcmp(L[t].n, "ldu") ? 1 : !strcmp(L[t].n, "lwa") ? 2 : 0;
            uint32_t w = x ? XM(L[t].x) : (D(L[t].i, 3, 4, (unsigned)off) | ds);
            put(m, pa, 8, D1);
            set(m, 4, ea - (uint64_t)(int64_t)off);
            set(m, 5, (uint64_t)(int64_t)off);
            CHECK(seq(k, &w, 1, NULL) == LP_DONE, "%s ran", L[t].n);
            EQ64(reg(m, 3), L[t].want, L[t].n);
            EQ64(reg(m, 4), L[t].upd ? ea : ea - (uint64_t)(int64_t)off, "rA");
        }
        uint32_t w = XM(373);   /* lwaux */
        set(m, 4, ea - 8); set(m, 5, 8);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "lwaux ran");
        EQ64(reg(m, 3), 0xFFFFFFFF81828384, "lwaux");
        EQ64(reg(m, 4), ea, "lwaux rA");
        static const struct { const char *n; uint32_t w; bool upd; uint64_t want; } S[] = {
            { "std", 62u << 26 | 3 << 21 | 4 << 16 | 8, 0, 0xF1F2F3F4F5F6F7F8 },
            { "stdu", 62u << 26 | 3 << 21 | 4 << 16 | 9, 1, 0xF1F2F3F4F5F6F7F8 },
            { "stdx", 31u << 26 | 3 << 21 | 4 << 16 | 5 << 11 | 149 << 1, 0, 0xF1F2F3F4F5F6F7F8 },
            { "stdux", 31u << 26 | 3 << 21 | 4 << 16 | 5 << 11 | 181 << 1, 1, 0xF1F2F3F4F5F6F7F8 },
            { "stw", 36u << 26 | 3 << 21 | 4 << 16 | 8, 0, 0xF5F6F7F885868788 },
            { "stwbrx", 31u << 26 | 3 << 21 | 4 << 16 | 5 << 11 | 662 << 1, 0, 0xF8F7F6F585868788 },
        };
        for (size_t t = 0; t < UAM_ARRAY_LEN(S); t++) {
            put(m, pa, 8, D1);
            set(m, 3, D2); set(m, 4, ea - 8); set(m, 5, 8);
            CHECK(seq(k, &S[t].w, 1, NULL) == LP_DONE, "%s ran", S[t].n);
            EQ64(get(m, pa), S[t].want, S[t].n);
            EQ64(reg(m, 4), S[t].upd ? ea : ea - 8, "rA");
        }
        /* rA = 0 is no base, and the address may wrap through 2^64 */
        put(m, 0x208, 8, D1);
        w = 31u << 26 | 3 << 21 | 5 << 11 | 21 << 1;   /* ldx r3,0,r5 */
        set(m, 0, 0x123456); set(m, 5, 0x208);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "ldx 0 ran");
        EQ64(reg(m, 3), D1, "ldx r3,0,r5");
        w = XM(21);
        set(m, 4, ~UINT64_C(0)); set(m, 5, 0x209);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "ldx wrap ran");
        EQ64(reg(m, 3), D1, "ldx through 2^64");
        /* lmw, lswi, lswx clear the high halves */
        put(m, pa, 8, D1);
        for (unsigned r = 28; r < 32; r++) set(m, r, ~UINT64_C(0));
        set(m, 4, ea);
        w = D(46, 30, 4, 0);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "lmw ran");
        EQ64(reg(m, 30), 0x81828384, "lmw r30"); EQ64(reg(m, 31), 0x85868788, "lmw r31");
        w = 31u << 26 | 28 << 21 | 4 << 16 | 6 << 11 | 597 << 1;
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "lswi ran");
        EQ64(reg(m, 28), 0x81828384, "lswi first"); EQ64(reg(m, 29), 0x85860000, "lswi last");
        set(m, 28, ~UINT64_C(0)); set(m, 29, ~UINT64_C(0)); set(m, 5, 0); set(m, R_XER, 7);
        w = 31u << 26 | 28 << 21 | 4 << 16 | 5 << 11 | 533 << 1;
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "lswx ran");
        EQ64(reg(m, 28), 0x81828384, "lswx first"); EQ64(reg(m, 29), 0x85868700, "lswx last");
        w = 31u << 26 | 28 << 21 | 4 << 16 | 5 << 11 | 661 << 1;   /* stswx at +0x10 */
        set(m, 5, 0x10); put(m, pa + 0x10, 8, 0);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "stswx ran");
        EQ64(get(m, pa + 0x10), 0x8182838485868700, "stswx");
        /* dcbz: 128 bytes */
        for (unsigned o = 0; o < 0x180; o += 8) put(m, base + 0x400 + o, 8, D1);
        w = 31u << 26 | 4 << 16 | 5 << 11 | 1014 << 1;
        set(m, 4, (base + 0x4C5) | junk); set(m, 5, 0);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "dcbz ran");
        EQ64(get(m, base + 0x478), D1, "before the block"); EQ64(get(m, base + 0x480), 0, "its start");
        EQ64(get(m, base + 0x4F8), 0, "its end"); EQ64(get(m, base + 0x500), D1, "after it");
    }
}

static void test_reservation(void)
{
    const uint64_t base = m32 ? 0x8000 : HIGH, junk = m32 ? UINT64_C(0xDEADBEEF00000000) : 0;
    const uint32_t ldarx = XM(84), stdcx = 31u << 26 | 6 << 21 | 4 << 16 | 5 << 11 | 214 << 1 | 1;
    for (int k = 0; k < 2; k++) {
        uam_machine *m = M[k].m;
        put(m, base + 0x600, 8, 0x1122334455667788);
        set(m, 4, base | junk); set(m, 5, 0x600); set(m, 6, 0x99AABBCCDDEEFF00); set(m, R_XER, 0x80000000u); set(m, R_CR, 0);
        const uint32_t p[] = { ldarx, stdcx };
        CHECK(seq(k, p, 2, NULL) == LP_DONE, "ldarx stdcx.");
        EQ64(reg(m, 3), 0x1122334455667788, "ldarx");
        EQ64(get(m, base + 0x600), 0x99AABBCCDDEEFF00, "stdcx. stored");
        EQ64(reg(m, R_CR) >> 28, 3, "stdcx.: EQ and SO");
        set(m, 6, 1);
        const uint32_t q[] = { ldarx, stdcx, stdcx };
        CHECK(seq(k, q, 3, NULL) == LP_DONE, "a second stdcx.");
        EQ64(reg(m, R_CR) >> 28, 1, "the reservation was used");
        set(m, 5, 0x604);
        CHECK(seq(k, &ldarx, 1, NULL) == LP_FAULT, "ldarx at a multiple of 4");
        EQ64(M[k].lp.exc.kind, UAM_EXC_LOAD_MISALIGNED, "alignment");
    }
}

static void test_brx(void)
{
    const uint32_t l = XM(532), s = XM(660);
    for (int k = 0; k < 2; k++) {
        CHECK(seq(k, &l, 1, NULL) == LP_FAULT, "ldbrx is illegal without its extra");
        CHECK(seq(k, &s, 1, NULL) == LP_FAULT, "stdbrx too");
        uam_ppc_config c = uam_ppc64_ref;
        c.extras = UAM_PPC_EXTRA_DBRX;
        mach old = M[k];
        M[k].m = machine(&c, k);
        lp_init(&M[k].lp, M[k].m, CODE, 1 << 20, 0);
        uam_machine *m = M[k].m;
        put(m, HIGH, 8, 0x0102030405060708);
        set(m, 4, HIGH); set(m, 5, 0);
        CHECK(seq(k, &l, 1, NULL) == LP_DONE, "ldbrx");
        EQ64(reg(m, 3), 0x0807060504030201, "ldbrx");
        set(m, 3, 0x1122334455667788);
        CHECK(seq(k, &s, 1, NULL) == LP_DONE, "stdbrx");
        EQ64(get(m, HIGH), 0x8877665544332211, "stdbrx");
        lp_fini(&M[k].lp);
        tm_free(m);
        M[k] = old;
    }
}

/* mtspr / mfspr, the CR fields, and what a 32-bit register gives a GPR. */
static uint32_t SPR(unsigned xo, unsigned r, unsigned n) { return 31u << 26 | r << 21 | (n & 31) << 16 | (n >> 5) << 11 | xo << 1; }

static void test_registers(void)
{
    const uint64_t P = 0xFEDCBA9876543210;
    static const unsigned full[] = { 8, 9, 19, 26, 27, 272, 275, 1008 }, word[] = { 18 };
    for (int k = 0; k < 2; k++) {
        uam_machine *m = M[k].m;
        for (size_t i = 0; i < UAM_ARRAY_LEN(full) + UAM_ARRAY_LEN(word); i++) {
            const bool wd = i >= UAM_ARRAY_LEN(full);
            const unsigned n = wd ? word[i - UAM_ARRAY_LEN(full)] : full[i];
            const uint32_t w[] = { SPR(467, 4, n), SPR(339, 3, n) };
            set(m, 4, P);
            CHECK(seq(k, w, 2, NULL) == LP_DONE, "spr %u ran", n);
            EQ64(reg(m, 3), wd ? (uint32_t)P : P, "an SPR's width");
        }
        uint32_t w = 31u << 26 | 3 << 21 | 19 << 1;     /* mfcr */
        set(m, R_CR, 0x87654321u); set(m, 3, P);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "mfcr");
        EQ64(reg(m, 3), 0x87654321u, "mfcr zero-extends");
        w = 31u << 26 | 3 << 21 | 1 << 20 | 0x04 << 12 | 19 << 1;   /* mfocrf r3,cr5 */
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "mfocrf");
        EQ64((reg(m, 3) >> 8) & 0xF, 3, "mfocrf: the field asked for");
        w = 31u << 26 | 4 << 21 | 1 << 20 | 0x04 << 12 | 144 << 1;  /* mtocrf cr5,r4 */
        set(m, 4, 0xFFFFFFFF00000C00);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "mtocrf");
        EQ64(reg(m, R_CR), 0x87654C21u, "mtocrf: that field alone");
        w = 31u << 26 | 3 << 21 | 1 << 16 | 339 << 1;   /* mfxer */
        set(m, R_XER, 0xE0000012u);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "mfxer");
        EQ64(reg(m, 3), 0xE0000012u, "mfxer zero-extends");
        w = 31u << 26 | 3 << 21 | 4 << 16 | 5 << 11 | 15 << 1;      /* isel r3,r4,r5,0 */
        set(m, 4, P); set(m, 5, ~P); set(m, R_CR, 0x80000000u);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "isel");
        EQ64(reg(m, 3), P, "isel");
        /* the time base: 64 bits in TB (268), its high half in TBU */
        uam_cpu *c = uam_machine_cpu(m, 0);
        c->isa->sysreg_write(c, 285, 5);
        w = SPR(371, 3, 268);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "mftb");
        EQ64(reg(m, 3) >> 32, 5, "mftb gives 64 bits");
        w = SPR(371, 3, 269);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "mftbu");
        EQ64(reg(m, 3), 5, "mftbu");
    }
}

static void test_branches(void)
{
    const uint64_t far = HIGH + 0x8000;
    for (int k = 0; k < 2; k++) {
        uam_machine *m = M[k].m;
        uam_cpu *c = uam_machine_cpu(m, 0);
        put(m, far, 4, 0x4E800020u);      /* blr */
        uint64_t at;
        /* bcctrl to above 4 GiB, back through a 64-bit LR; the two low bits are dropped */
        const uint32_t p[] = { SPR(467, 4, 9), 0x4E800421u };
        set(m, 4, far | 3 | UINT64_C(1) << 63);
        CHECK(seq(k, p, 2, &at) == LP_DONE, "bctrl");
        EQ64(c->pc, at + 8, "bctrl and back");
        EQ64(reg(m, R_LR), at + 8, "LR");
        /* a call placed high links high */
        put(m, far + 0x100, 4, 0x48000005u);   /* bl +4 */
        put(m, far + 0x104, 4, TRAP_WORD);
        CHECK(lp_run(&M[k].lp, far + 0x100, far + 0x104) == LP_DONE, "bl");
        EQ64(reg(m, R_LR), far + 0x104, "bl's LR");
        /* CTR counts and compares all 64 bits: 2^32 is not 1 */
        const uint32_t bdnz = 0x42000008u, bdz = 0x42400008u;
        static const struct { uint64_t ctr; bool z; } T[] = {
            { 1, true }, { 0x100000001, false }, { 0x100000000, false }, { 0, false }, { 2, false } };
        for (size_t t = 0; t < UAM_ARRAY_LEN(T); t++) for (int z = 0; z < 2; z++) {
            const uint32_t w[] = { z ? bdz : bdnz, TRAP_WORD, 0x60000000u };
            set(m, R_CTR, T[t].ctr);
            seq(k, w, 3, &at);
            EQ64(c->pc, (T[t].z == (z != 0)) ? at + 12 : at + 4, z ? "bdz" : "bdnz");
            EQ64(reg(m, R_CTR), T[t].ctr - 1, "CTR");
        }
    }
}

static void test_illegal(void)
{
    static const struct { const char *n; uint32_t w; } T[] = {
        { "rfi", 0x4C000064u },
        { "mfsr", 0x7C6004A6u }, { "mtsr", 0x7C6001A4u }, { "mfsrin", 0x7C602D26u }, { "mtsrin", 0x7C6029E4u },
        { "ldu r3,8(0)", 0xE8600009u }, { "stdux r3,0,r5", 0x7C60296Au },
        { "58 with 3", 0xE8640003u }, { "62 with 2", 0xF8640002u }, { "30 with 5", 0x78830014u },
        { "vector", 0x10000000u }, { "lvx", 0x7C6428CEu },
    };
    for (int k = 0; k < 2; k++) for (size_t t = 0; t < UAM_ARRAY_LEN(T); t++) {
        CHECK(seq(k, &T[t].w, 1, NULL) == LP_FAULT, "%s is illegal", T[t].n);
        EQ64(M[k].lp.exc.tval, T[t].w, "the instruction in tval");
    }
}

/* ---- 32-bit mode --------------------------------------------------------------------- */

#define MTMSRD(r, l) (0x7C000164u | (uint32_t)(r) << 21 | (uint32_t)(l) << 16)
#define NOP 0x60000000u
static uint32_t ADDI(unsigned d, unsigned a, int v) { return D(14, d, a, (unsigned)v); }

static void place(uam_machine *m, uint64_t pa, const uint32_t *w, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        put(m, pa + 4 * i, 4, w[i]);
}

/* Branches, LR and CTR in 32-bit mode. */
static void test_narrow_branches(void)
{
    const uint64_t junk = UINT64_C(0xABCDEF0100000000);
    for (int k = 0; k < 2; k++) {
        uam_machine *m = M[k].m;
        uam_cpu *c = uam_machine_cpu(m, 0);
        uint64_t at;
        put(m, 0x9000, 4, 0x4E800020u);                          /* blr */
        const uint32_t p[] = { SPR(467, 4, 9), 0x4E800421u, SPR(339, 3, 9) };   /* mtctr bctrl mfctr */
        set(m, 4, junk | 0x9003);
        CHECK(seq(k, p, 3, &at) == LP_DONE, "bctrl in 32-bit mode");
        EQ64(reg(m, R_LR), at + 8, "LR");
        EQ64(reg(m, 3), junk | 0x9003, "CTR keeps its high half");
        /* blr drops LR's high half; blrl links */
        const uint32_t q[] = { SPR(467, 4, 8), 0x4E800021u };
        set(m, 4, junk | 0x9000);
        put(m, 0x9000, 4, 0x4E800020u);
        CHECK(seq(k, q, 2, &at) == LP_DONE, "blrl in 32-bit mode");
        EQ64(reg(m, R_LR), at + 8, "blrl's LR");
        /* CTR: all of it counts, its low word is tested */
        static const struct { uint64_t ctr; bool z; } T[] = {
            { 1, true }, { 0x100000001, true }, { 0x100000000, false }, { 0, false }, { 0xFFFFFFFF00000002, false } };
        for (size_t t = 0; t < UAM_ARRAY_LEN(T); t++) for (int z = 0; z < 2; z++) {
            const uint32_t w[] = { z ? 0x42400008u : 0x42000008u, TRAP_WORD, NOP };
            set(m, R_CTR, T[t].ctr);
            seq(k, w, 3, &at);
            EQ64(c->pc, (T[t].z == (z != 0)) ? at + 12 : at + 4, z ? "bdz" : "bdnz");
            EQ64(reg(m, R_CTR), T[t].ctr - 1, "CTR");
        }
    }
}

/* What runs through 4 GiB: at HIGH in 64-bit mode, at 0 in 32-bit mode. */
static void test_wrap(void)
{
    const uint64_t after = m32 ? 0 : HIGH, junk = m32 ? UINT64_C(0x7777777700000000) : 0;
    const uint64_t D1 = 0x8182838485868788, D2 = 0x9192939495969798, D3 = 0xA1A2A3A4A5A6A7A8;
    for (int k = 0; k < 2; k++) {
        uam_machine *m = M[k].m;
        const uint32_t tail[] = { ADDI(3, 3, 2), ADDI(3, 3, 3) }, zero[] = { ADDI(3, 3, 0x10), TRAP_WORD },
                       high[] = { ADDI(3, 3, 0x20), TRAP_WORD };
        uam_hart_flush(uam_machine_hart(m, 0));
        place(m, TOP + 0xFF8, tail, 2); place(m, 0, zero, 2); place(m, HIGH, high, 2);
        for (int rep = 0; rep < 3; rep++) {
            set(m, 3, 0);
            CHECK(lp_run(&M[k].lp, TOP + 0xFF8, after + 4) == LP_DONE, "falling through 4 GiB");
            EQ64(reg(m, 3), m32 ? 0x15 : 0x25, "the code after 4 GiB");
        }
        /* a call from the last word: its target and its LR */
        const uint32_t call[] = { NOP, 0x48000009u };                    /* bl +8, to 4 */
        place(m, TOP + 0xFF8, call, 2);
        CHECK(lp_run(&M[k].lp, TOP + 0xFF8, after + 4) == LP_DONE, "bl past 4 GiB");
        EQ64(reg(m, R_LR), after, "its LR");
        /* backwards from 0, and an absolute target sign-extended */
        const uint32_t back[] = { 0x4BFFFFF8u, TRAP_WORD };              /* b -8 */
        place(m, after, back, 2);
        put(m, TOP + 0xFF8, 4, TRAP_WORD);
        CHECK(lp_run(&M[k].lp, after, TOP + 0xFF8) == LP_DONE, "b backwards through 4 GiB");
        if (m32) {
            put(m, after, 4, 0x4BFFFFFAu);                               /* ba -8 */
            CHECK(lp_run(&M[k].lp, after, TOP + 0xFF8) == LP_DONE, "ba -8");
        }
        /* data: every form that can straddle */
        put(m, TOP + 0xFF8, 8, D1); put(m, 0, 8, D2); put(m, HIGH, 8, D3);
        const uint64_t next = m32 ? D2 : D3, ea = junk | (TOP + 0xFFC);
        const uint64_t str = D1 << 32 | next >> 32;
        static const struct { const char *n; uint32_t w; unsigned sh, wd; } L[] = {
            { "ld", 0xE8640000u, 0, 64 }, { "ldx", 0x7C64282Au, 0, 64 }, { "ldu", 0xE8640001u, 0, 64 },
        };
        for (size_t t = 0; t < UAM_ARRAY_LEN(L); t++) {
            set(m, 4, ea); set(m, 5, 0);
            CHECK(seq(k, &L[t].w, 1, NULL) == LP_DONE, "%s ran", L[t].n);
            EQ64(reg(m, 3), str, L[t].n);
        }
        uint32_t w = D(32, 3, 4, 2);                                       /* lwz at -2 */
        set(m, 4, ea);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "lwz across");
        EQ64(reg(m, 3), (uint32_t)(D1 << 16 | next >> 48), "lwz across 4 GiB");
        w = D(46, 28, 4, 0);                                               /* lmw r28: 4 words */
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "lmw across");
        EQ64(reg(m, 28), (uint32_t)D1, "lmw before"); EQ64(reg(m, 29), next >> 32, "lmw after");
        EQ64(reg(m, 30), (uint32_t)next, "lmw after");
        w = 31u << 26 | 28 << 21 | 4 << 16 | 8 << 11 | 597 << 1;           /* lswi r28,r4,8 */
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "lswi across");
        EQ64(reg(m, 28), (uint32_t)D1, "lswi before"); EQ64(reg(m, 29), next >> 32, "lswi after");
        w = 31u << 26 | 28 << 21 | 4 << 16 | 5 << 11 | 533 << 1;           /* lswx */
        set(m, R_XER, 8); set(m, 29, 0);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "lswx across");
        EQ64(reg(m, 29), next >> 32, "lswx after");
        w = 50u << 26 | 1 << 21 | 4 << 16;                                 /* lfd f1 */
        set(m, R_MSR, (m32 ? 0 : MSR_SF) | MSR_FP);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "lfd across");
        EQ64(reg(m, R_F + 1), str, "lfd across 4 GiB");
        w = 54u << 26 | 1 << 21 | 4 << 16;                                 /* stfd f1 */
        set(m, R_F + 1, 0x1112131415161718);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "stfd across");
        EQ64(get(m, after) >> 32, 0x15161718, "stfd's second word"); EQ64(get(m, m32 ? HIGH : 0), m32 ? D3 : D2, "the other place");
        mode(m32);
        w = 62u << 26 | 3 << 21 | 4 << 16;                                 /* std r3 */
        set(m, 3, 0x2122232425262728);
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "std across");
        EQ64(get(m, TOP + 0xFF8), (D1 & ~UINT64_C(0xFFFFFFFF)) | 0x21222324, "std before");
        EQ64(get(m, after) >> 32, 0x25262728, "std after"); EQ64(get(m, m32 ? HIGH : 0), m32 ? D3 : D2, "the other place");
        /* the effective address itself wraps */
        w = D(32, 3, 4, 0x100);
        put(m, after + 0x80, 8, D1);
        set(m, 4, junk | (TOP + 0xF80));
        CHECK(seq(k, &w, 1, NULL) == LP_DONE, "lwz past");
        EQ64(reg(m, 3), D1 >> 32, "an address past 4 GiB");
        put(m, 0, 8, 0); put(m, HIGH, 8, 0);
    }
}

/* mtmsrd: what it writes, and the mode of the code after it, in one block and across. */
static void test_mode_switch(void)
{
    for (int k = 0; k < 2; k++) {
        uam_machine *m = M[k].m;
        /* 2^31 + 2^31 is 2^32: positive in 64-bit mode; 0, with a carry, in 32-bit mode. */
        const uint32_t addc = 31u << 26 | 3 << 21 | 4 << 16 | 5 << 11 | 10 << 1 | 1;     /* addc. r3,r4,r5 */
        const uint32_t adde = 31u << 26 | 10 << 21 | 10 << 16 | 202 << 1, add7 = 31u << 26 | 11 << 21 | 11 << 16 | 7 << 11 | 266 << 1;
        const uint32_t mfcr = 31u << 26 | 7 << 21 | 19 << 1;
        const uint32_t in_[] = { SPR(467, 9, 9), MTMSRD(6, 0), addc, adde, mfcr, add7, MTMSRD(8, 0), addc, adde, mfcr,
                                add7, 0x42000000u | (0xFFFC & (0u - 40)) };              /* bdnz to the first mtmsrd */
        const uint32_t f[] = { addc, adde, mfcr, add7, 0x4E800020u };
        place(m, 0x9100, f, 5);
        const uint32_t out_[] = { SPR(467, 9, 9), MTMSRD(6, 0), 0x48009103u, MTMSRD(8, 0), 0x48009103u,   /* bla 0x9100 */
                                  0x42000000u | (0xFFFC & (0u - 16)) };
        for (int far = 0; far < 2; far++) {
            mode(false);
            set(m, 4, 0x80000000u); set(m, 5, 0x80000000u); set(m, 6, 0); set(m, 8, MSR_SF);
            set(m, 9, 60); set(m, 10, 0); set(m, 11, 0); set(m, R_CR, 0); set(m, R_XER, 0);
            uint64_t at;
            CHECK((far ? seq(k, out_, 6, &at) : seq(k, in_, 12, &at)) == LP_DONE, "a loop of two modes");
            EQ64(reg(m, 10), 60, "a carry in each 32-bit half of it");
            EQ64(reg(m, 11), UINT64_C(60) * 0x60000000, "CR0 by mode");
            EQ64(sysr(m, SR_MSR), MSR_SF | MSR_HV, "back in 64-bit mode");
        }
        /* from above 4 GiB: the next instruction is at the low half of the address */
        const uint32_t sw = MTMSRD(6, 0);
        put(m, HIGH + 0x9200, 4, sw); put(m, HIGH + 0x9204, 4, 0x48000000u); put(m, 0x9204, 4, TRAP_WORD);
        CHECK(lp_run(&M[k].lp, HIGH + 0x9200, 0x9204) == LP_DONE, "mtmsrd above 4 GiB to 32-bit mode");
        mode(false);
        put(m, HIGH + 0x9210, 4, sw); put(m, HIGH + 0x9214, 4, TRAP_WORD);
        set(m, 6, MSR_SF >> 1);              /* bit 1 sets SF as bit 0 does */
        CHECK(lp_run(&M[k].lp, HIGH + 0x9210, HIGH + 0x9214) == LP_DONE, "mtmsrd above 4 GiB to 64-bit mode");
        /* the bits it writes: not HV, not ME; L = 1: EE and RI alone */
        static const struct { uint64_t was, rs; unsigned l; uint64_t want; } T[] = {
            { MSR_SF | MSR_ME, MSR_FP, 0, MSR_HV | MSR_ME | MSR_FP },
            { MSR_SF, MSR_SF | MSR_ME | MSR_RI, 0, MSR_SF | MSR_HV | MSR_RI },
            { 0, MSR_SF >> 1, 0, MSR_SF | MSR_HV },
            { MSR_SF, MSR_SF | MSR_PR, 0, MSR_SF | MSR_HV | MSR_PR | MSR_EE | MSR_IR | MSR_DR },
            { MSR_SF | MSR_FP | MSR_ME, MSR_EE | MSR_RI | MSR_PR, 1, MSR_SF | MSR_HV | MSR_FP | MSR_ME | MSR_EE | MSR_RI },
            { MSR_EE | MSR_RI, MSR_SF, 1, MSR_HV },
        };
        for (size_t t = 0; t < UAM_ARRAY_LEN(T); t++) {
            uint64_t at;
            const uint32_t w = MTMSRD(3, T[t].l);
            seq(k, &w, 1, &at);             /* places it */
            set(m, R_MSR, T[t].was); set(m, 3, T[t].rs);
            uam_machine_cpu(m, 0)->pc = at;
            uam_machine_run(m, 1);
            EQ64(sysr(m, SR_MSR), T[t].want, "mtmsrd");
            EQ64(uam_machine_cpu(m, 0)->pc, at + 4, "mtmsrd: the next instruction");
        }
        mode(false);
    }
}

/* ---- the conversions between doublewords and floating point ------------------------ */

#define F_FX  0x80000000u
#define F_XX  0x02000000u
#define F_XSN 0x01000000u
#define F_FR  0x00040000u
#define F_FI  0x00020000u
#define F_CVI 0x00000100u
#define F_FPRF 0x0001F000u
#define F_INV 0x01F80700u

/* Whether to round a magnitude up: rem of 2^cut left over, below it an odd or even one. */
static bool up(unsigned rn, bool neg, bool odd, u128 rem, u128 half)
{
    switch (rn) {
    case 0:  return rem > half || (rem == half && odd);
    case 1:  return false;
    case 2:  return rem != 0 && !neg;
    default: return rem != 0 && neg;
    }
}

/* The FPSCR after an operation from f with exceptions `ex`, FR, FI and (class) FPRF. */
static uint32_t fpscr_after(uint32_t f, uint32_t ex, bool fr, bool fi, int fprf)
{
    if (ex & ~f)
        f |= F_FX;
    f = (f | ex) & ~(F_FR | F_FI);
    f |= (fr ? F_FR : 0) | (fi ? F_FI : 0);
    if (fprf >= 0)
        f = (f & ~F_FPRF) | (uint32_t)fprf << 12;
    f &= ~0x60000000u;
    if (f & F_INV)
        f |= 0x20000000u;
    if (((f & 0x20000000u) && (f & 0x80)) || ((f >> 25 & 0x1F) & (f >> 3 & 0x1F) & 0xF))
        f |= 0x40000000u;
    return f;
}

static uint64_t m_fcfid(int64_t v, uint32_t f, uint32_t *fo)
{
    const bool neg = v < 0;
    const uint64_t a = neg ? 0 - (uint64_t)v : (uint64_t)v;
    if (!a) {
        *fo = fpscr_after(f, 0, false, false, 2);
        return 0;
    }
    unsigned len = 64 - lead(a, 64), e = len - 1;
    uint64_t q = len <= 53 ? a << (53 - len) : a >> (len - 53);
    bool fr = false, fi = false;
    if (len > 53) {
        const unsigned cut = len - 53;
        const uint64_t rem = a & ((UINT64_C(1) << cut) - 1);
        fi = rem != 0;
        fr = up(f & 3, neg, q & 1, rem, UINT64_C(1) << (cut - 1));
        q += fr;
        if (q >> 53) { q >>= 1; e++; }
    }
    *fo = fpscr_after(f, fi ? F_XX : 0, fr, fi, neg ? 8 : 4);
    return (uint64_t)neg << 63 | (uint64_t)(e + 1023) << 52 | (q & ((UINT64_C(1) << 52) - 1));
}

/* false: an enabled invalid operation, frD stays. */
static bool m_fctid(uint64_t x, bool trunc, uint32_t f, uint32_t *fo, uint64_t *r)
{
    const bool neg = x >> 63;
    const int e = (int)(x >> 52 & 0x7FF);
    const uint64_t m = (x & ((UINT64_C(1) << 52) - 1)) | (uint64_t)(e != 0) << 52;
    const unsigned rn = trunc ? 1 : f & 3;
    uint32_t ex = F_CVI;
    u128 n = 0;
    bool fr = false, fi = false, ok = false;
    if (e == 0x7FF && m << 12) {
        if (!(m >> 51 & 1))
            ex |= F_XSN;
        *r = UINT64_C(1) << 63;
    } else {
        const int s = (e ? e : 1) - 1075;                 /* m * 2^s */
        if (s >= 12) {
            n = (u128)1 << 100;
        } else if (s >= 0) {
            n = (u128)m << s;
        } else {
            const unsigned c = s < -64 ? 64 : (unsigned)-s;  /* below 2^-11: any nonzero rest */
            const u128 one = (u128)1 << c, rem = m & (one - 1);
            n = m >> (c > 63 ? 63 : c);
            fi = rem != 0;
            fr = up(rn, neg, n & 1, rem, one >> 1);
            n += fr;
        }
        ok = n <= (u128)INT64_MAX + neg;
        *r = ok ? (neg ? 0 - (uint64_t)n : (uint64_t)n) : (uint64_t)INT64_MAX + neg;
    }
    if (ok) {
        *fo = fpscr_after(f, fi ? F_XX : 0, fr, fi, -1);
        return true;
    }
    *fo = fpscr_after(f, ex, false, false, -1);
    return !(f & 0x80);
}

static uint64_t rng(uint64_t *s)
{
    uint64_t z = (*s += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}

static void test_conversions(void)
{
    static const uint64_t FP[] = {
        0, 1ull << 63, 1, 0x800FFFFFFFFFFFFF, 0x3FE0000000000000, 0xBFE0000000000000, 0x3FE0000000000001,
        0x3FDFFFFFFFFFFFFF, 0x3FF0000000000000, 0x3FF8000000000000, 0xBFF8000000000000, 0x4004000000000000,
        0xC004000000000000, 0x4330000000000001, 0x4320000000000001, 0x4320000000000003, 0x432FFFFFFFFFFFFF,
        0x43DFFFFFFFFFFFFF, 0x43E0000000000000, 0xC3DFFFFFFFFFFFFF, 0xC3E0000000000000, 0xC3E0000000000001,
        0x43F0000000000000, 0x7FEFFFFFFFFFFFFF, 0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000000000,
        0xFFF8000000000123, 0x7FF0000000000001, 0xFFF4000000000000, 0x41DFFFFFFFE00000, 0x41E0000000000000,
    };
    static const uint64_t IV[] = {
        0, 1, ~0ull, 0x20000000000000, 0x20000000000001, 0x20000000000002, 0x20000000000003, 0x3FFFFFFFFFFFFF,
        0x7FFFFFFFFFFFFFFF, 0x7FFFFFFFFFFFFC00, 0x7FFFFFFFFFFFFBFF, 0x7FFFFFFFFFFFFE00, 0x7FFFFFFFFFFFFDFF,
        0x8000000000000000, 0x8000000000000001, 0x8000000000000200, 0x8000000000000201, 0xFFE0000000000001,
        0xFFDFFFFFFFFFFFFF, 0xFFDFFFFFFFFFFFFD, 0x100000000, 0x80000000, 0xFFFFFFFF80000000,
    };
    /* nothing enabled and clear; sticky bits; XE and VE enabled (MSR[FE0,FE1] = 0: no trap) */
    static const uint32_t env[] = { 0, 0x82011000, 0x000000F8, 0x00064000 };
    static const struct { const char *n; unsigned xo; } T[] = { { "fctid", 814 }, { "fctidz", 815 }, { "fcfid", 846 } };
    uint64_t s = 1;
    for (int k = 0; k < 2; k++)
        set(M[k].m, R_MSR, MSR_SF | MSR_FP);
    for (unsigned t = 0; t < 3; t++) for (unsigned i = 0; i < 700; i++) {
        uint64_t x = rng(&s);
        if (t == 2) {
            x = i < UAM_ARRAY_LEN(IV) ? IV[i] : (uint64_t)((int64_t)x >> (rng(&s) & 63));
            if (i % 5 == 0 && i >= UAM_ARRAY_LEN(IV))
                x = (x & ~UINT64_C(0x7FF)) | 0x400;          /* a tie, for 64 bits' length */
        } else if (i < UAM_ARRAY_LEN(FP)) {
            x = FP[i];
        } else if (i % 8) {
            x = (x & ~(UINT64_C(0x7FF) << 52)) | (1015 + rng(&s) % 76) << 52;
            if (i & 1)
                x &= ~UINT64_C(0) << (rng(&s) % 53);
        }
        for (unsigned rn = 0; rn < 4; rn++) for (unsigned e = 0; e < UAM_ARRAY_LEN(env); e++) for (unsigned rc = 0; rc < 2; rc++) {
            const uint32_t f = env[e] | rn, w = 63u << 26 | 2 << 21 | 1 << 11 | T[t].xo << 1 | rc;
            const uint64_t old = 0x5A5A5A5A5A5A5A5A;
            uint32_t wf;
            uint64_t want = old, v;
            if (t == 2)
                want = m_fcfid((int64_t)x, f, &wf);
            else if (m_fctid(x, t == 1, f, &wf, &v))
                want = v;
            for (int k = 0; k < 2; k++) {
                uam_machine *m = M[k].m;
                set(m, R_F + 1, x); set(m, R_F + 2, old); set(m, R_FPSCR, f); set(m, R_CR, 0x55555555u);
                const int r = seq(k, &w, 1, NULL);
                uam_cpu_fp_fold(uam_machine_cpu(m, 0));
                const uint64_t d = reg(m, R_F + 2), g = reg(m, R_FPSCR), cr = reg(m, R_CR);
                CHECK(r == LP_DONE && d == want && g == wf && cr == (rc ? 0x50555555u | (wf >> 28) << 24 : 0x55555555u),
                      "%s %s%s %016llx fpscr %08x: run %d, %016llx %08llx cr %08llx, want %016llx %08x", k ? "jit" : "interp",
                      T[t].n, rc ? "." : "", (unsigned long long)x, f, r, (unsigned long long)d, (unsigned long long)g,
                      (unsigned long long)cr, (unsigned long long)want, wf);
            }
        }
    }
    /* enabled and MSR[FE0]: the program interrupt */
    for (int k = 0; k < 2; k++) {
        const uint32_t w = 63u << 26 | 2 << 21 | 1 << 11 | 815 << 1;
        set(M[k].m, R_MSR, MSR_SF | MSR_FP | 0x800);
        set(M[k].m, R_F + 1, 0x7FF8000000000000); set(M[k].m, R_F + 2, 77); set(M[k].m, R_FPSCR, 0x80);
        CHECK(seq(k, &w, 1, NULL) == LP_FAULT, "an enabled invalid conversion traps");
        EQ64(reg(M[k].m, R_F + 2), 77, "frD stays");
        set(M[k].m, R_FPSCR, 0);
    }
    /* without MSR[FP] they are unavailable */
    mode(false);
    for (int k = 0; k < 2; k++) for (unsigned t = 0; t < 3; t++) {
        const uint32_t w = 63u << 26 | 2 << 21 | 1 << 11 | T[t].xo << 1;
        CHECK(seq(k, &w, 1, NULL) == LP_FAULT, "%s without MSR[FP]", T[t].n);
    }
}

/* ---- interrupts and the MSR ------------------------------------------------------ */

static void test_interrupts(void)
{
    for (int jit = 0; jit < 2; jit++) {
        uam_machine *m = machine(NULL, jit);
        uam_cpu *c = uam_machine_cpu(m, 0);
        const uint64_t base = MSR_SF | MSR_HV;
        EQ64(sysr(m, SR_MSR), base, "MSR at reset");
        EQ64(sysr(m, 287), uam_ppc64_ref.pvr, "PVR");
        /* sc from above 4 GiB: SRR0 and SRR1 in full, vector 0xC00 */
        put(m, HIGH + 0x40, 4, 0x44000002u);
        set(m, R_MSR, MSR_SF | MSR_EE | MSR_FP | MSR_ME);
        c->pc = HIGH + 0x40;
        uam_machine_run(m, 3);
        EQ64(c->pc, 0xC00, "sc"); EQ64(sysr(m, 26), HIGH + 0x44, "sc: SRR0");
        EQ64(sysr(m, 27), base | MSR_EE | MSR_FP | MSR_ME, "sc: SRR1");
        EQ64(sysr(m, SR_MSR), base | MSR_ME, "the MSR an interrupt leaves");
        /* illegal: SRR1 bit 44 */
        put(m, HIGH + 0x40, 4, 0);
        c->pc = HIGH + 0x40;
        uam_machine_run(m, 3);
        EQ64(c->pc, 0x700, "illegal"); EQ64(sysr(m, 27), base | MSR_ME | 0x80000, "illegal: SRR1");
        /* ldarx misaligned: DAR in full */
        put(m, HIGH + 0x40, 4, 0x7C6020A8u);   /* ldarx r3,0,r4 */
        set(m, 4, UINT64_C(0xC000000100000804));
        c->pc = HIGH + 0x40;
        uam_machine_run(m, 3);
        EQ64(c->pc, 0x600, "alignment"); EQ64(sysr(m, 19), UINT64_C(0xC000000100000804), "alignment: DAR");
        /* nothing at the address: a machine check, or a checkstop without ME */
        put(m, HIGH + 0x40, 4, 0xE8640000u);   /* ld r3,0(r4) */
        set(m, 4, UINT64_C(0x3000000000000000));
        c->pc = HIGH + 0x40;
        uam_machine_run(m, 3);
        EQ64(c->pc, 0x200, "machine check"); EQ64(sysr(m, SR_MSR), base, "ME cleared");
        /* translation on: the SLB is empty */
        set(m, R_MSR, MSR_SF | MSR_DR | MSR_ME);
        c->pc = HIGH + 0x40;
        uam_machine_run(m, 3);
        EQ64(c->pc, 0x380, "MSR[DR]: a data segment interrupt"); EQ64(sysr(m, 19), UINT64_C(0x3000000000000000), "its DAR");
        set(m, R_MSR, MSR_SF | MSR_IR | MSR_ME);
        c->pc = HIGH + 0x40;
        uam_machine_run(m, 3);
        EQ64(c->pc, 0x480, "MSR[IR]: an instruction segment interrupt"); EQ64(sysr(m, 27), base | MSR_IR | MSR_ME, "its SRR1");
        /* from 32-bit mode: a high half of 0 in SRR0 and DAR, SF saved and set */
        put(m, 0x9300, 4, 0x44000002u);
        set(m, R_MSR, MSR_ME);
        c->pc = 0x9300;
        uam_machine_run(m, 2);
        EQ64(c->pc, 0xC00, "sc in 32-bit mode"); EQ64(sysr(m, 26), 0x9304, "its SRR0");
        EQ64(sysr(m, 27), MSR_HV | MSR_ME, "its SRR1"); EQ64(sysr(m, SR_MSR), base | MSR_ME, "in 64-bit mode");
        put(m, TOP + 0xFFC, 4, 0x44000002u);
        set(m, R_MSR, MSR_ME);
        c->pc = TOP + 0xFFC;
        uam_machine_run(m, 2);
        EQ64(sysr(m, 26), 0, "sc in the last word below 4 GiB: SRR0");
        put(m, 0x9300, 4, 0x7C6020A8u);   /* ldarx r3,0,r4 */
        set(m, R_MSR, MSR_ME);
        c->pc = 0x9300;
        set(m, 4, UINT64_C(0xC000000100000804));
        uam_machine_run(m, 2);
        EQ64(c->pc, 0x600, "alignment in 32-bit mode"); EQ64(sysr(m, 19), 0x804, "its DAR");
        /* problem state (which a debugger may set untranslated) */
        put(m, HIGH + 0x40, 4, 0x7C6000A6u);   /* mfmsr */
        set(m, R_MSR, MSR_SF | MSR_PR | MSR_ME);
        c->pc = HIGH + 0x40;
        uam_machine_run(m, 3);
        EQ64(c->pc, 0x700, "mfmsr in problem state"); EQ64(sysr(m, 27), base | MSR_PR | MSR_ME | 0x40000, "privileged");
        /* mtmsr: neither the high half nor ME; PR brings EE, IR and DR */
        put(m, HIGH + 0x40, 4, 0x7C600124u);   /* mtmsr r3 */
        set(m, R_MSR, MSR_SF | MSR_ME);
        set(m, 3, MSR_FP | MSR_EE);
        c->pc = HIGH + 0x40;
        uam_machine_run(m, 1);
        EQ64(sysr(m, SR_MSR), base | MSR_ME | MSR_FP | MSR_EE, "mtmsr");
        set(m, 3, MSR_PR);
        c->pc = HIGH + 0x40;
        uam_machine_run(m, 1);
        EQ64(sysr(m, SR_MSR), base | MSR_ME | MSR_PR | MSR_EE | MSR_IR | MSR_DR, "mtmsr to problem state");
        /* the external interrupt and the decrementer */
        set(m, R_MSR, MSR_SF | MSR_EE | MSR_ME);
        c->pc = 0x1000;
        uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_INT(3), 1);
        uam_machine_run(m, 5);
        EQ64(c->pc, 0x500, "external"); EQ64(sysr(m, 26), 0x1000, "external: SRR0");
        uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_INT(3), 0);
        c->isa->sysreg_write(c, 22, 20);
        set(m, R_MSR, MSR_SF | MSR_EE | MSR_ME);
        c->pc = 0x1000;
        uam_machine_run(m, 60);
        EQ64(c->pc, 0x900, "decrementer");
        tm_free(m);
    }
}

#define MSR_FE0 0x800u
#define MSR_SE 0x400u
#define MSR_BE 0x200u
#define RFID 0x4C000024u
#define SPIN 0x48000000u

/* Every interrupt from 64-bit and 32-bit mode, supervisor and problem state (which a
 * debugger may set untranslated): SRR0, SRR1, the MSR left, DAR and DSISR. */
static void test_vectors(void)
{
    enum { K_INSN, K_EXT, K_DEC, K_SRESET, K_MCP };
    enum { S = 1, U = 2, SU = 3 };          /* the states a case is for */
    static const struct {
        const char *n; uint32_t w; uint32_t msr; unsigned states, vec, next; uint32_t srr1; uint32_t dsisr; bool dar; int how;
    } T[] = {
        { "sc", 0x44000002u, 0, SU, 0xC00, 4, 0, 0, 0, 0 },
        { "sc 1", 0x44000022u, 0, SU, 0xC00, 4, 0, 0, 0, 0 },
        { "illegal", 0, 0, SU, 0x700, 0, 0x80000, 0, 0, 0 },
        { "slbia", 0x7C0003E4u, 0, U, 0x700, 0, 0x40000, 0, 0, 0 },
        { "slbmte", 0x7C602B24u, 0, U, 0x700, 0, 0x40000, 0, 0, 0 },
        { "tlbiel", 0x7C002A24u, 0, U, 0x700, 0, 0x40000, 0, 0, 0 },
        { "tw 31", TRAP_WORD, 0, SU, 0x700, 0, 0x20000, 0, 0, 0 },
        { "tdi 31", 0x0BE00000u, 0, SU, 0x700, 0, 0x20000, 0, 0, 0 },
        { "mfmsr", 0x7C6000A6u, 0, U, 0x700, 0, 0x40000, 0, 0, 0 },
        { "mtmsr", 0x7C600124u, 0, U, 0x700, 0, 0x40000, 0, 0, 0 },
        { "mtmsrd", 0x7C600164u, 0, U, 0x700, 0, 0x40000, 0, 0, 0 },
        { "rfid", RFID, 0, U, 0x700, 0, 0x40000, 0, 0, 0 },
        { "mtsrr0", 0x7C7A03A6u, 0, U, 0x700, 0, 0x40000, 0, 0, 0 },
        { "mfsprg0", 0x7C7042A6u, 0, U, 0x700, 0, 0x40000, 0, 0, 0 },
        { "mtdec", 0x7C7603A6u, 0, U, 0x700, 0, 0x40000, 0, 0, 0 },
        { "ldarx", 0x7C6020A8u, 0, SU, 0x600, 0, 0, 0x460, 1, 0 },
        { "stdcx.", 0x7CC021ADu, 0, SU, 0x600, 0, 0, 0x10CC0, 1, 0 },
        { "lmw", 0xBBC40000u, 0, SU, 0x600, 0, 0, 0x1FC4, 1, 0 },
        { "ld, MSR[DR]", 0xE8640000u, MSR_DR, SU, 0x380, 0, 0, 0x2222, 1, 0 },
        { "std, MSR[DR]", 0xF8640000u, MSR_DR, SU, 0x380, 0, 0, 0x2222, 1, 0 },
        { "lswx, MSR[DR]", 0x7C642C2Au, MSR_DR, SU, 0x380, 0, 0, 0x2222, 1, 5 },
        { "a fetch, MSR[IR]", NOP, MSR_IR, SU, 0x480, 0, 0, 0, 0, 0 },
        { "fmr without FP", 0xFC200890u, 0, SU, 0x800, 0, 0, 0, 0, 0 },
        { "fctid of a NaN, VE", 0xFC400E5Cu, MSR_FP | MSR_FE0, SU, 0x700, 0, 0x100000, 0, 0, 0 },
        { "ld from nothing", 0xE8640000u, 0, SU, 0x200, 0, 0, 0, 0, 6 },
        { "nop, SE", NOP, MSR_SE, SU, 0xD00, 4, 0, 0, 0, 0 },
        { "bl, BE", 0x48000005u, MSR_BE, SU, 0xD00, 4, 0, 0, 0, 0 },
        { "external", NOP, MSR_EE, SU, 0x500, 0, 0, 0, 0, K_EXT },
        { "decrementer", NOP, MSR_EE, SU, 0x900, 0, 0, 0, 0, K_DEC },
        { "soft reset", NOP, 0, SU, 0x100, 0, 0, 0, 0, K_SRESET },
        { "machine check pin", NOP, 0, SU, 0x200, 0, 0, 0, 0, K_MCP },
    };
    for (int jit = 0; jit < 2; jit++) {
        uam_machine *m = machine(NULL, jit);
        uam_cpu *c = uam_machine_cpu(m, 0);
        for (size_t t = 0; t < UAM_ARRAY_LEN(T); t++) for (int sf = 0; sf < 2; sf++) for (int pr = 0; pr < 2; pr++) {
            if (!(T[t].states & (pr ? U : S)))
                continue;
            const uint64_t at = sf ? HIGH + 0x9400 : 0x9400;
            const uint64_t msr = MSR_HV | MSR_ME | MSR_RI | (sf ? MSR_SF : 0) | (pr ? MSR_PR : 0) | T[t].msr;
            /* an address nothing answers at in either mode; or one that is not aligned */
            const uint64_t ea = T[t].how == 6 ? UINT64_C(0x0000300070000000) : UINT64_C(0xC000000100000802);
            put(m, at, 4, T[t].w); put(m, at + 4, 4, SPIN);
            uam_hart_flush(uam_machine_hart(m, 0));
            c->isa->sysreg_write(c, 22, 0x7FFFFFFF);
            c->isa->sysreg_write(c, 19, 0x1111); c->isa->sysreg_write(c, 18, 0x2222);
            for (unsigned g = 3; g < 8; g++) set(m, g, ea);
            set(m, 5, 0); set(m, R_XER, 4);
            set(m, R_F + 1, 0x7FF8000000000000); set(m, R_FPSCR, 0x80);
            if (T[t].how == K_DEC) {
                set(m, R_MSR, MSR_SF);
                c->isa->sysreg_write(c, 22, 0xFFFFFFFFu);       /* its sign set by the write */
            }
            set(m, R_MSR, msr);
            c->pc = at;
            const unsigned line = T[t].how == K_EXT ? UAM_PPC_IRQ_INT(2) : T[t].how == K_SRESET ? UAM_PPC_IRQ_SRESET
                                                                                               : UAM_PPC_IRQ_MCP;
            const bool pin = T[t].how == K_EXT || T[t].how == K_SRESET || T[t].how == K_MCP;
            if (pin)
                uam_cpu_irq_sink(uam_machine_hart(m, 0), line, 1);
            uam_machine_run(m, 3);
            if (pin)
                uam_cpu_irq_sink(uam_machine_hart(m, 0), line, 0);
            char what[96];
            snprintf(what, sizeof what, "%s, %s-bit mode, %s", T[t].n, sf ? "64" : "32", pr ? "problem state" : "supervisor");
#define W(got, want, x) CHECK((got) == (want), "%s: %s 0x%llx, want 0x%llx", what, x, (unsigned long long)(got), (unsigned long long)(want))
            W(c->pc, T[t].vec, "vector");
            W(sysr(m, 26), at + T[t].next, "SRR0");
            W(sysr(m, 27), msr | T[t].srr1, "SRR1");
            W(sysr(m, SR_MSR), MSR_SF | MSR_HV | (T[t].vec == 0x200 ? 0 : MSR_ME), "MSR");
            W(sysr(m, 19), T[t].dar ? (sf ? ea : (uint32_t)ea) : 0x1111, "DAR");
            W(sysr(m, 18), T[t].dar ? T[t].dsisr : 0x2222u, "DSISR");
#undef W
        }
        tm_free(m);
    }
}

static void test_rfid(void)
{
    const uint64_t own = 0x783F0000;    /* SRR1's bits that are the interrupt's */
    static const struct { uint64_t was, srr0, srr1, pc, msr; } T[] = {
        { MSR_SF | MSR_ME, HIGH + 0x123, MSR_SF | MSR_ME | MSR_RI, HIGH + 0x120, MSR_SF | MSR_ME | MSR_RI },
        { MSR_SF, HIGH + 0x120, MSR_SF | MSR_ME, HIGH + 0x120, MSR_SF | MSR_ME },              /* ME on ... */
        { MSR_SF | MSR_ME, 0x120, MSR_SF, 0x120, MSR_SF },                                    /* ... and off */
        { MSR_SF, HIGH + 0x121, 0, 0x120, 0 },                                                /* to 32-bit mode */
        { MSR_SF, HIGH + 0x120, MSR_SF >> 1, HIGH + 0x120, MSR_SF },                          /* bit 1 for bit 0 */
        { 0, HIGH + 0x120, MSR_SF | MSR_FP, HIGH + 0x120, MSR_SF | MSR_FP },                  /* from 32-bit mode */
        { MSR_SF | MSR_EE | MSR_FP, 0x120, MSR_SF | MSR_PR, 0x120, MSR_SF | MSR_PR | MSR_EE | MSR_IR | MSR_DR },
        { MSR_SF, 0x120, MSR_PR, 0x120, MSR_PR | MSR_EE | MSR_IR | MSR_DR },
        { MSR_SF, 0x120, MSR_SF | MSR_DR, 0x120, MSR_SF | MSR_DR },
    };
    for (int jit = 0; jit < 2; jit++) {
        uam_machine *m = machine(NULL, jit);
        uam_cpu *c = uam_machine_cpu(m, 0);
        put(m, 0x9500, 4, RFID);
        for (size_t t = 0; t < UAM_ARRAY_LEN(T); t++) for (int k = 0; k < 2; k++) {
            c->isa->sysreg_write(c, 26, T[t].srr0);
            c->isa->sysreg_write(c, 27, T[t].srr1 | (k ? own : 0));
            set(m, R_MSR, T[t].was);
            c->pc = 0x9500;
            uam_machine_run(m, 1);
            EQ64(c->pc, T[t].pc, "rfid: pc");
            EQ64(sysr(m, SR_MSR), T[t].msr | MSR_HV, "rfid: MSR");
        }
        /* a loop above 4 GiB that calls into 32-bit mode by rfid, and is returned to by it */
        const uint32_t addc = 31u << 26 | 3 << 21 | 4 << 16 | 5 << 11 | 10 << 1, addze = 31u << 26 | 10 << 21 | 10 << 16 | 202 << 1;
        const uint32_t wide[] = { SPR(467, 6, 26), SPR(467, 7, 27), RFID, addc, addze, 0x42000000u | (0xFFFC & (0u - 20)), SPIN };
        const uint32_t low[] = { addc, addze, SPR(467, 8, 26), SPR(467, 9, 27), RFID };
        place(m, HIGH + 0x9600, wide, 7); place(m, 0x9700, low, 5);
        set(m, 4, 0x80000000u); set(m, 5, 0x80000000u); set(m, 10, 0); set(m, R_CTR, 60);
        set(m, 6, UINT64_C(0xAAAA000000009700)); set(m, 7, MSR_ME); set(m, 8, HIGH + 0x960C); set(m, 9, MSR_SF | MSR_ME);
        set(m, R_MSR, MSR_SF);
        c->pc = HIGH + 0x9600;
        uam_machine_run(m, 700);
        EQ64(c->pc, HIGH + 0x9618, "the loop's end"); EQ64(reg(m, R_CTR), 0, "its count");
        EQ64(reg(m, 10), 60, "a carry in each 32-bit half of it");
        EQ64(sysr(m, SR_MSR), MSR_SF | MSR_HV | MSR_ME, "its MSR");
        /* it is not traced; what it returns to is */
        put(m, 0x9500, 4, RFID); put(m, 0x9800, 4, NOP);
        c->isa->sysreg_write(c, 26, 0x9800); c->isa->sysreg_write(c, 27, MSR_SF | MSR_SE);
        set(m, R_MSR, MSR_SF | MSR_SE | MSR_BE);
        c->pc = 0x9500;
        uam_machine_run(m, 1);
        EQ64(c->pc, 0x9800, "rfid is not traced");
        uam_machine_run(m, 2);
        EQ64(c->pc, 0xD00, "the next instruction is"); EQ64(sysr(m, 26), 0x9804, "SRR0");
        /* a reservation lives through an interrupt and rfid */
        const uint32_t held[] = { 0x7C6020A8u, 0x44000002u, 0x7CC021ADu, SPIN };   /* ldarx sc stdcx. */
        place(m, 0x9900, held, 4); put(m, 0xC00, 4, RFID); put(m, 0x9A00, 8, 11);
        uam_hart_flush(uam_machine_hart(m, 0));
        set(m, 4, 0x9A00); set(m, 6, 12); set(m, R_CR, 0); set(m, R_XER, 0); set(m, R_MSR, MSR_SF);
        c->pc = 0x9900;
        uam_machine_run(m, 6);
        EQ64(reg(m, 3), 11, "ldarx"); EQ64(reg(m, R_CR) >> 28, 2, "stdcx. after the interrupt"); EQ64(get(m, 0x9A00), 12, "stored");
        tm_free(m);
    }
}

/* An observer that answers sc 1 and lets every other exception be taken. */
typedef struct calls { unsigned n, other; uint64_t lev; } calls;
static uam_hook_action answer(void *ctx, uam_cpu *c, const uam_exception *e)
{
    calls *k = ctx;
    (void)c;
    if (e->kind != UAM_EXC_TRAP || e->cause != UAM_PPC_CAUSE_SC || e->tval != 1) {
        k->other++;
        k->lev = e->tval;
        return UAM_HOOK_CONTINUE;
    }
    k->n++;
    return UAM_HOOK_STOP;
}

static void test_syscall_hook(void)
{
    for (int jit = 0; jit < 2; jit++) {
        uam_machine *m = machine(NULL, jit);
        uam_cpu *c = uam_machine_cpu(m, 0);
        calls k = { 0 };
        CHECK(uam_machine_add_exc_hook(m, answer, &k) >= 0, "hook");
        const uint32_t p[] = { ADDI(3, 0, 5), 0x44000022u, ADDI(3, 3, 1), 0x44000FE2u };   /* sc 1, sc 127 */
        place(m, 0x9500, p, 4);
        c->isa->sysreg_write(c, 26, 0x77);
        set(m, R_MSR, MSR_SF | MSR_ME);
        c->pc = 0x9500;
        CHECK(uam_machine_run(m, 100) == UAM_STOP_EXC_HOOK && k.n == 1, "sc 1 stops the run");
        EQ64(c->pc, 0x9504, "at the sc"); EQ64(reg(m, 3), 5, "r3"); EQ64(sysr(m, 26), 0x77, "no interrupt was taken");
        set(m, 3, 40);
        c->pc += 4;
        uam_machine_run(m, 4);
        EQ64(c->pc, 0xC00, "sc 127 is the guest's"); EQ64(k.lev, 127, "its LEV"); EQ64(reg(m, 3), 41, "the answer");
        EQ64(k.other, 1, "exceptions"); EQ64(sysr(m, 26), 0x9510, "SRR0");
        tm_free(m);
    }
}

static void test_dec_write(void)
{
    uam_machine *m = machine(NULL, 0);
    uam_cpu *c = uam_machine_cpu(m, 0);
    static const struct { uint32_t was, now; bool taken; } T[] = {
        { 0x7FFFFFFF, 0x80000000u, true }, { 0x7FFFFFFF, 0x7FFFFFF0, false }, { 0xFFFF0000u, 0x80000000u, false },
        { 0xFFFF0000u, 0x7FFFFFFF, false },
    };
    for (size_t t = 0; t < UAM_ARRAY_LEN(T); t++) {
        set(m, R_MSR, MSR_SF);
        c->isa->sysreg_write(c, 22, T[t].was);
        set(m, R_MSR, MSR_SF | MSR_EE);
        c->pc = 0x1000;
        uam_machine_run(m, 3);             /* a request the first write made is taken */
        set(m, R_MSR, MSR_SF);
        c->isa->sysreg_write(c, 22, T[t].now);
        set(m, R_MSR, MSR_SF | MSR_EE);
        c->pc = 0x1000;
        uam_machine_run(m, 3);
        EQ64(c->pc, T[t].taken ? 0x900 : 0x1000, "a write of DEC");
    }
    tm_free(m);
}

/* ---- the CPU model, the "spr" space, snapshots, the loader ----------------------- */

static void test_config(void)
{
    uam_machine *m = tm_new(&uam_isa_ppc64), *n = tm_new(&uam_isa_ppc32);
    uam_hart *h = uam_machine_hart(m, 0), *g = uam_machine_hart(n, 0);
    uam_ppc_config c = uam_ppc64_ref;
    CHECK(uam_ppc_is(uam_machine_cpu(m, 0)->isa) && uam_ppc_is(uam_machine_cpu(n, 0)->isa), "uam_ppc_is");
    EQ64(uam_ppc_configure(h, &c), UAM_OK, "its own model");
    EQ64(uam_ppc_configure(h, &uam_ppc_ref), UAM_ERR_INVALID, "a 32-bit model");
    EQ64(uam_ppc_configure(h, &uam_ppc_booke_ref), UAM_ERR_INVALID, "Book E");
    EQ64(uam_ppc_configure(g, &c), UAM_ERR_INVALID, "the 64-bit model on a 32-bit hart");
    c.extras = 0x80; EQ64(uam_ppc_configure(h, &c), UAM_ERR_INVALID, "an unknown extra");
    c = uam_ppc64_ref; c.bat_pairs = 4; EQ64(uam_ppc_configure(h, &c), UAM_ERR_INVALID, "BATs");
    c = uam_ppc64_ref; c.reset_ip = true; EQ64(uam_ppc_configure(h, &c), UAM_ERR_INVALID, "MSR[IP]");
    c = uam_ppc_ref; c.extras = UAM_PPC_EXTRA_DBRX;
    EQ64(uam_ppc_configure(g, &c), UAM_ERR_INVALID, "an extra on a 32-bit hart");
    tm_free(n);
    CHECK(tm_seal_at(m, 0) != NULL, "seal");
    uam_ppc_set_gpr(h, 7, 0x123456789ABCDEF0);
    EQ64(uam_ppc_gpr(h, 7), 0x123456789ABCDEF0, "uam_ppc_gpr");
    EQ64(reg(m, 7), 0x123456789ABCDEF0, "the debugger's r7");
    tm_free(m);
}

static uint64_t spr_off, spr_val;
static unsigned spr_size;
static uam_status spr_read(uam_device *d, uint64_t off, unsigned size, uint64_t *v)
{
    (void)d; spr_off = off; spr_size = size; *v = spr_val;
    return UAM_OK;
}
static uam_status spr_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)d; spr_off = off; spr_size = size; spr_val = v;
    return UAM_OK;
}
static const uam_device_ops spr_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-sprs", .flags = UAM_BRICK_STATELESS },
    .impl_min = 8, .impl_max = 8, .read = spr_read, .write = spr_write,
};

static void test_spr_space(void)
{
    for (int jit = 0; jit < 2; jit++) {
        uam_machine *m = tm_new(&uam_isa_ppc64);
        CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 20) == UAM_OK, "ram");
        uam_space *s = uam_hart_reg_space(uam_machine_hart(m, 0), "spr");
        CHECK(s && !uam_hart_reg_space(uam_machine_hart(m, 0), "dcr"), "spr and no dcr");
        uam_device d;
        memset(&d, 0, sizeof d);
        uam_device_init(&d, &spr_ops, "hid");
        CHECK(uam_space_map_device(s, &d, 8 * 1008, 8, NULL) == UAM_OK, "SPR 1008 at 8 * 1008");
        CHECK(!jit || uam_machine_set_jit(m, true), "jit");
        put(m, 0x1000, 4, SPR(467, 4, 1008));
        put(m, 0x1004, 4, SPR(339, 3, 1008));
        put(m, 0x1008, 4, 0x48000000u);
        tm_seal_at(m, 0x1000);
        set(m, 4, 0x0102030405060708);
        uam_machine_run(m, 5);
        EQ64(spr_val, 0x0102030405060708, "all 64 bits reach the device");
        EQ64(spr_size, 8, "one 8-byte access"); EQ64(spr_off, 0, "at its place");
        EQ64(reg(m, 3), 0x0102030405060708, "and come back");
        tm_free(m);
    }
}

static void test_snapshot(void)
{
    uam_machine *m = machine(NULL, 0), *n = machine(NULL, 0);
    static const unsigned S[] = { 19, 26, 27, 272, 273, 274, 275, 1008 };
    uam_cpu *c = uam_machine_cpu(m, 0);
    for (unsigned r = 0; r < 32; r++) set(m, r, UINT64_C(0x1000000100000001) * r);
    set(m, R_LR, ~UINT64_C(5)); set(m, R_CTR, ~UINT64_C(6)); set(m, R_MSR, MSR_FP | MSR_ME);   /* 32-bit mode */
    for (size_t i = 0; i < UAM_ARRAY_LEN(S); i++) c->isa->sysreg_write(c, S[i], UINT64_C(0xA000000B00000000) + S[i]);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take");
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore");
    uam_snapshot *t = NULL;
    char path[] = "test_ppc64_XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0 && close(fd) == 0 && uam_snapshot_save(s, path) == UAM_OK, "save");
    CHECK(uam_snapshot_load(path, &t) == UAM_OK && uam_snapshot_restore(n, t) == UAM_OK, "into another machine");
    remove(path);
    for (unsigned r = 0; r < 70; r++) EQ64(reg(n, r), reg(m, r), "a register restored");
    for (size_t i = 0; i < UAM_ARRAY_LEN(S); i++) EQ64(sysr(n, S[i]), UINT64_C(0xA000000B00000000) + S[i], "an SPR restored");
    uam_ppc_config x = uam_ppc64_ref;
    x.extras = UAM_PPC_EXTRA_DBRX;
    uam_machine *o = machine(&x, 0);
    CHECK(uam_snapshot_restore(o, t) != UAM_OK, "not into a hart with other instructions");
    uam_snapshot_free(s); uam_snapshot_free(t);
    tm_free(m); tm_free(n); tm_free(o);
}

/* A big-endian ELF64 image of machine 21 with one segment above 4 GiB. */
static void test_elf(void)
{
    uint8_t e[64 + 56 + 8] = { 0x7F, 'E', 'L', 'F', 2, 2, 1 };
    const uint64_t at = HIGH + 0x3000;
    e[17] = 2; e[19] = 21; e[23] = 1;                           /* EXEC, PPC64, version */
    be32(e + 24, (uint32_t)(at >> 32)); be32(e + 28, (uint32_t)at + 4);   /* e_entry */
    e[39] = 64; e[53] = 64; e[55] = 56; e[57] = 1;              /* phoff, ehsize, phentsize, phnum */
    uint8_t *p = e + 64;
    p[3] = 1; p[7] = 5; p[15] = 120;                            /* LOAD, R+X, offset */
    be32(p + 16, (uint32_t)(at >> 32)); be32(p + 20, (uint32_t)at);
    be32(p + 24, (uint32_t)(at >> 32)); be32(p + 28, (uint32_t)at);
    p[39] = 8; p[47] = 8; p[55] = 8;
    be32(e + 120, 0x60000000u); be32(e + 124, 0x48000000u);
    char path[] = "test_ppc64_XXXXXX";
    FILE *f = NULL;
    int fd = mkstemp(path);
    if (fd >= 0) f = fdopen(fd, "wb");
    CHECK(f && fwrite(e, 1, sizeof e, f) == sizeof e, "write the image");
    if (f) fclose(f);
    uam_machine *m = machine(NULL, 0);
    uam_image_info info = { 0 };
    CHECK(uam_load_elf(uam_machine_space(m), uam_machine_hart(m, 0), path, &info) == UAM_OK, "load");
    EQ64(info.entry, at + 4, "entry"); EQ64(info.elf_class, 64, "class"); EQ64(info.elf_machine, 21, "machine");
    EQ64(get(m, at), 0x6000000048000000, "contents");
    remove(path);
    tm_free(m);
}

/* The function symbols of a 64-bit PowerPC image, by a file with a segment of code at 0x3000,
 * a .opd and two functions in the sections: `abi` 1, "f" is a descriptor; 2, "f" has its
 * local entry 8 bytes in. "g" is an assembly label without a type; e_entry names f. */
static void put64(uint8_t *p, uint64_t v) { be32(p, (uint32_t)(v >> 32)); be32(p + 4, (uint32_t)v); }
static void test_elf_symbols(unsigned abi, bool broken)
{
    enum { CODE_OFF = 0x100, OPD_OFF = 0x140, SYM_OFF = 0x180, STR_OFF = 0x1E0, SH_OFF = 0x200 };
    uint8_t e[SH_OFF + 5 * 64] = { 0x7F, 'E', 'L', 'F', 2, 2, 1 };
    e[17] = 2; e[19] = 21; e[23] = 1; e[51] = (uint8_t)abi;
    put64(e + 24, abi == 1 ? 0x4010 : 0x3000);                  /* e_entry */
    e[39] = 64; put64(e + 40, SH_OFF); e[53] = 64; e[55] = 56; e[57] = 1;
    e[59] = 64; e[61] = 5; e[63] = 4;                           /* shentsize, shnum, shstrndx */
    uint8_t *p = e + 64;
    p[3] = 1; p[7] = 5; put64(p + 8, CODE_OFF); put64(p + 16, 0x3000); put64(p + 24, 0x3000);
    put64(p + 32, 0x40); put64(p + 40, 0x40);
    put64(e + OPD_OFF + 0x10, 0x3004);                          /* f's descriptor */
    static const char str[] = "\0f\0g\0.opd";                   /* the names, sections' too */
    memcpy(e + STR_OFF, str, sizeof str);
    /* sections: 1 code, 2 .opd, 3 symbols, 4 strings */
    static const struct { uint32_t name, type; uint64_t addr, off, size; uint32_t link; } S[5] = {
        { 0, 0, 0, 0, 0, 0 }, { 0, 1, 0x3000, CODE_OFF, 0x40, 0 }, { 5, 1, 0x4000, OPD_OFF, 0x28, 0 },
        { 0, 2, 0, SYM_OFF, 3 * 24, 4 }, { 0, 3, 0, STR_OFF, sizeof str, 0 },
    };
    for (unsigned i = 1; i < 5; i++) {
        uint8_t *h = e + SH_OFF + 64 * i;
        be32(h, S[i].name); be32(h + 4, S[i].type); put64(h + 16, S[i].addr); put64(h + 24, S[i].off);
        put64(h + 32, broken && i == 2 ? UINT64_C(0xFFFFFFFFFFFFFFF0) : S[i].size); be32(h + 40, S[i].link);
        put64(h + 56, 24);
    }
    uint8_t *y = e + SYM_OFF + 24;
    y[3] = 1; y[4] = 0x12; y[5] = abi == 2 ? 3 << 5 : 0; y[7] = abi == 1 ? 2 : 1;
    put64(y + 8, abi == 1 ? 0x4010 : 0x3000); put64(y + 16, 0x20);
    y += 24;
    y[3] = 3; y[4] = 0x10; y[5] = 3 << 5; y[7] = 1; put64(y + 8, 0x3030);
    char path[] = "test_ppc64_XXXXXX";
    FILE *f = NULL;
    int fd = mkstemp(path);
    if (fd >= 0) f = fdopen(fd, "wb");
    CHECK(f && fwrite(e, 1, sizeof e, f) == sizeof e, "write the image");
    if (f) fclose(f);

    uam_machine *m = machine(NULL, 0);
    uam_image_info info = { 0 };
    CHECK(uam_load_elf(uam_machine_space(m), uam_machine_hart(m, 0), path, &info) == UAM_OK, "load");
    const uint64_t code = broken ? 0x4010 : abi == 1 ? 0x3004 : 0x3000;
    EQ64(info.entry, code, "the entry point, a descriptor's code");
    uint64_t v = 0, n = 0;
    CHECK(uam_elf_symbol(path, "f", &v, &n, NULL) == UAM_OK, "f");
    EQ64(v, abi == 2 ? 0x3008 : code, "where every call of f goes"); EQ64(n, abi == 2 ? 0x18 : 0x20, "its size from there");
    CHECK(uam_elf_symbol_extent(path, "f", &v, &n, NULL) == UAM_OK, "f's extent");
    EQ64(v, code, "f's first instruction"); EQ64(n, 0x20, "its size");
    CHECK(uam_elf_symbol(path, "g", &v, &n, NULL) == UAM_OK, "g");
    EQ64(v, 0x3030, "a label is what it says");
    uam_symtab *t = uam_elf_symtab(path);
    const char *name = "";
    CHECK(t && uam_symtab_find(t, code + 0x10, &name, &v), "an address in f");
    EQ64(v, 0x10, "its offset"); CHECK(!strcmp(name, "f"), "named %s", name);
    uam_symtab_free(t);
    remove(path);
    tm_free(m);
}

int main(void)
{
    for (int k = 0; k < 2; k++) {
        M[k].m = machine(NULL, k);
        M[k].jit = k;
        lp_init(&M[k].lp, M[k].m, CODE, (4 << 20) - CODE, 0);
    }
    for (int n = 0; n < 2; n++) {
        mode(n);
        test_addsub();
        test_muldiv();
        test_rotates();
        test_shifts();
        test_logical();
        test_compare();
        test_traps();
        test_memory();
        test_reservation();
        test_wrap();
    }
    test_narrow_branches();
    mode(false);
    test_mode_switch();
    test_conversions();
    test_brx();
    test_registers();
    test_branches();
    test_illegal();
    for (int k = 0; k < 2; k++) {
        CHECK(lp_backend_held(&M[k].lp, k), "the blocks did not run on the %s", k ? "JIT" : "interpreter");
        lp_fini(&M[k].lp);
        tm_free(M[k].m);
    }
    test_interrupts();
    test_vectors();
    test_rfid();
    test_syscall_hook();
    test_dec_write();
    test_config();
    test_spr_space();
    test_snapshot();
    test_elf();
    test_elf_symbols(1, false);
    test_elf_symbols(2, false);
    test_elf_symbols(1, true);
    printf("test_ppc64: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
