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
 *   - the integer arithmetic (PEM 4.2.1, 4.2.5 and 6), against a model on numbers: every
 *     pair of bytes, edges and random values of the wider elements; SAT of each element
 *     alone, and sticky; CR6; shift counts beyond the element; the whole-register shifts,
 *     also where the architecture leaves them undefined; results that overwrite an operand
 *   - what the vector helper reads and writes, among ops of the same block that touch the
 *     same registers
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

/* ---- the integer arithmetic: its instructions and a model ------------------------- */

/* Each instruction as the GNU assembler encodes "name 2,1,3"; its element width in bits and
 * whether its elements are signed. O_WSL, O_WSR: the whole register, by the bits (width 0)
 * or the bytes (width 1) that vB's last byte names. */
enum op_kind { O_ADD, O_SUB, O_ADDS, O_SUBS, O_ADDC, O_SUBC, O_AVG, O_MAX, O_MIN, O_EQ, O_GT, O_SL, O_SR,
               O_RL, O_WSL, O_WSR };
static const struct op { const char *name; uint32_t insn; enum op_kind kind; unsigned w; bool sgn; } ops[] = {
    { "vaddubm", 0x10411800u, O_ADD, 8, false }, { "vadduhm", 0x10411840u, O_ADD, 16, false },
    { "vadduwm", 0x10411880u, O_ADD, 32, false }, { "vaddubs", 0x10411A00u, O_ADDS, 8, false },
    { "vadduhs", 0x10411A40u, O_ADDS, 16, false }, { "vadduws", 0x10411A80u, O_ADDS, 32, false },
    { "vaddsbs", 0x10411B00u, O_ADDS, 8, true }, { "vaddshs", 0x10411B40u, O_ADDS, 16, true },
    { "vaddsws", 0x10411B80u, O_ADDS, 32, true }, { "vsububm", 0x10411C00u, O_SUB, 8, false },
    { "vsubuhm", 0x10411C40u, O_SUB, 16, false }, { "vsubuwm", 0x10411C80u, O_SUB, 32, false },
    { "vsububs", 0x10411E00u, O_SUBS, 8, false }, { "vsubuhs", 0x10411E40u, O_SUBS, 16, false },
    { "vsubuws", 0x10411E80u, O_SUBS, 32, false }, { "vsubsbs", 0x10411F00u, O_SUBS, 8, true },
    { "vsubshs", 0x10411F40u, O_SUBS, 16, true }, { "vsubsws", 0x10411F80u, O_SUBS, 32, true },
    { "vaddcuw", 0x10411980u, O_ADDC, 32, false }, { "vsubcuw", 0x10411D80u, O_SUBC, 32, false },
    { "vavgub", 0x10411C02u, O_AVG, 8, false }, { "vavguh", 0x10411C42u, O_AVG, 16, false },
    { "vavguw", 0x10411C82u, O_AVG, 32, false }, { "vavgsb", 0x10411D02u, O_AVG, 8, true },
    { "vavgsh", 0x10411D42u, O_AVG, 16, true }, { "vavgsw", 0x10411D82u, O_AVG, 32, true },
    { "vmaxub", 0x10411802u, O_MAX, 8, false }, { "vmaxuh", 0x10411842u, O_MAX, 16, false },
    { "vmaxuw", 0x10411882u, O_MAX, 32, false }, { "vmaxsb", 0x10411902u, O_MAX, 8, true },
    { "vmaxsh", 0x10411942u, O_MAX, 16, true }, { "vmaxsw", 0x10411982u, O_MAX, 32, true },
    { "vminub", 0x10411A02u, O_MIN, 8, false }, { "vminuh", 0x10411A42u, O_MIN, 16, false },
    { "vminuw", 0x10411A82u, O_MIN, 32, false }, { "vminsb", 0x10411B02u, O_MIN, 8, true },
    { "vminsh", 0x10411B42u, O_MIN, 16, true }, { "vminsw", 0x10411B82u, O_MIN, 32, true },
    { "vcmpequb", 0x10411806u, O_EQ, 8, false }, { "vcmpequh", 0x10411846u, O_EQ, 16, false },
    { "vcmpequw", 0x10411886u, O_EQ, 32, false }, { "vcmpgtub", 0x10411A06u, O_GT, 8, false },
    { "vcmpgtuh", 0x10411A46u, O_GT, 16, false }, { "vcmpgtuw", 0x10411A86u, O_GT, 32, false },
    { "vcmpgtsb", 0x10411B06u, O_GT, 8, true }, { "vcmpgtsh", 0x10411B46u, O_GT, 16, true },
    { "vcmpgtsw", 0x10411B86u, O_GT, 32, true }, { "vcmpequb.", 0x10411C06u, O_EQ, 8, false },
    { "vcmpequh.", 0x10411C46u, O_EQ, 16, false }, { "vcmpequw.", 0x10411C86u, O_EQ, 32, false },
    { "vcmpgtub.", 0x10411E06u, O_GT, 8, false }, { "vcmpgtuh.", 0x10411E46u, O_GT, 16, false },
    { "vcmpgtuw.", 0x10411E86u, O_GT, 32, false }, { "vcmpgtsb.", 0x10411F06u, O_GT, 8, true },
    { "vcmpgtsh.", 0x10411F46u, O_GT, 16, true }, { "vcmpgtsw.", 0x10411F86u, O_GT, 32, true },
    { "vslb", 0x10411904u, O_SL, 8, false }, { "vslh", 0x10411944u, O_SL, 16, false },
    { "vslw", 0x10411984u, O_SL, 32, false }, { "vsrb", 0x10411A04u, O_SR, 8, false },
    { "vsrh", 0x10411A44u, O_SR, 16, false }, { "vsrw", 0x10411A84u, O_SR, 32, false },
    { "vsrab", 0x10411B04u, O_SR, 8, true }, { "vsrah", 0x10411B44u, O_SR, 16, true },
    { "vsraw", 0x10411B84u, O_SR, 32, true }, { "vrlb", 0x10411804u, O_RL, 8, false },
    { "vrlh", 0x10411844u, O_RL, 16, false }, { "vrlw", 0x10411884u, O_RL, 32, false },
    { "vsl", 0x104119C4u, O_WSL, 0, false }, { "vsr", 0x10411AC4u, O_WSR, 0, false },
    { "vslo", 0x10411C0Cu, O_WSL, 1, false }, { "vsro", 0x10411C4Cu, O_WSR, 1, false },
};
#define N_OPS UAM_ARRAY_LEN(ops)
#define VXR_RC 0x400u

static bool op_compares(const struct op *o) { return o->kind == O_EQ || o->kind == O_GT; }
static bool op_records(const struct op *o) { return op_compares(o) && (o->insn & VXR_RC); }
static bool op_saturates(const struct op *o) { return o->kind == O_ADDS || o->kind == O_SUBS; }
static uint32_t enc(const struct op *o, unsigned d, unsigned a, unsigned b)
{
    return (o->insn & 0xFC0007FFu) | d << 21 | a << 16 | b << 11;
}

/* Element k (0 first) of w bits, as the number it stands for; and put back. */
static int64_t elem(const vec *v, unsigned k, unsigned w, bool sgn)
{
    int64_t x = 0;
    for (unsigned i = 0; i < w / 8; i++)
        x = x * 256 + v->b[k * w / 8 + i];
    return sgn && x >= INT64_C(1) << (w - 1) ? x - (INT64_C(1) << w) : x;
}
static void set_elem(vec *v, unsigned k, unsigned w, int64_t x)
{
    for (unsigned i = w / 8; i-- > 0; x >>= 8)
        v->b[k * w / 8 + i] = (uint8_t)x;
}

/* One element, on numbers rather than bit patterns: shifts multiply and divide. */
static int64_t op_elem(const struct op *o, int64_t x, int64_t y, bool *sat)
{
    const int64_t mod = INT64_C(1) << o->w, max = o->sgn ? mod / 2 - 1 : mod - 1, min = o->sgn ? -(mod / 2) : 0;
    const int64_t pow = INT64_C(1) << ((y % o->w + o->w) % o->w);
    int64_t r;
    switch (o->kind) {
    case O_ADD: return x + y;
    case O_SUB: return x - y;
    case O_ADDS: case O_SUBS:
        r = o->kind == O_ADDS ? x + y : x - y;
        *sat = *sat || r > max || r < min;
        return r > max ? max : r < min ? min : r;
    case O_ADDC: return x + y >= mod;
    case O_SUBC: return x - y >= 0;
    case O_AVG:  /* rounded up: the floor of (x + y + 1) / 2 */
        r = x + y + 1;
        return (r - ((r % 2 + 2) % 2)) / 2;
    case O_MAX: return x > y ? x : y;
    case O_MIN: return x < y ? x : y;
    case O_EQ:  return x == y ? -1 : 0;
    case O_GT:  return x > y ? -1 : 0;
    case O_SL:  return x * pow;
    case O_SR:  return (x - (x % pow + pow) % pow) / pow;
    default:    return x * pow + x * pow / mod;   /* O_RL: what leaves on the left enters on the right */
    }
}

static unsigned bit(const vec *v, unsigned n) { return v->b[n / 8] >> (7 - n % 8) & 1u; }

/* The result; *vscr gets SAT, *cr6 a record form's field (LT GT EQ SO). */
static vec op_model(const struct op *o, vec a, vec b, uint32_t *vscr, unsigned *cr6)
{
    vec r = { { 0 } };
    if (o->kind == O_WSL || o->kind == O_WSR) {
        const unsigned n = o->w ? 8 * (b.b[15] >> 3 & 15u) : b.b[15] & 7u;
        for (unsigned i = 0; i < 128; i++) {
            const unsigned from = o->kind == O_WSL ? i + n : i - n;   /* none when it is off either end */
            if (from < 128)
                r.b[i / 8] |= (uint8_t)(bit(&a, from) << (7 - i % 8));
        }
        return r;
    }
    bool sat = false;
    unsigned n_true = 0, n = 128 / o->w;
    for (unsigned k = 0; k < n; k++) {
        const int64_t e = op_elem(o, elem(&a, k, o->w, o->sgn), elem(&b, k, o->w, o->sgn), &sat);
        n_true += e != 0;
        set_elem(&r, k, o->w, e);
    }
    if (sat)
        *vscr |= 1u;
    if (op_records(o))
        *cr6 = n_true == n ? 8u : n_true == 0 ? 2u : 0u;
    return r;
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
    for (unsigned k = 0; k < UAM_ARRAY_LEN(all_insns) + N_OPS; k++) {
        const struct op *o = k < UAM_ARRAY_LEN(all_insns) ? NULL : &ops[k - UAM_ARRAY_LEN(all_insns)];
        const char *name = o ? o->name : all_insns[k].name;
        const uint32_t insn = o ? o->insn : all_insns[k].insn;
        set_vr(m, 2, v2);
        sysw(m, SR_MSR, st);
        uint32_t at = exec1(m, insn);
        EQ64(cpu0(m)->pc, 0xF20, name);
        EQ64(sysr(m, SPR_SRR0), at, "SRR0: the instruction");
        EQ64(sysr(m, SPR_SRR1), st, "SRR1: the MSR");
        EQ64(sysr(m, SR_MSR), MSR_ME, "the MSR after it");
        eqv(m, 2, v2, name, 0);
        sysw(m, SR_MSR, MSR_ME | MSR_VEC);
        at = exec1(m, insn);
        EQ64(cpu0(m)->pc, at + 4, name);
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

/* ---- the integer arithmetic ---------------------------------------------------------- */

#define OFF_CR(f) (144u + (f))
static uint32_t MFCR(unsigned rd) { return 0x7C000026u | rd << 21; }
static uint32_t MTCRF(unsigned mask, unsigned rs) { return 0x7C000120u | rs << 21 | mask << 12; }

/* The program exec() put at `at`, once more. */
static void again(uam_machine *m, uint32_t at, unsigned n)
{
    cpu0(m)->pc = at;
    uam_machine_run(m, n + 2);
}

static vec rnd_vec(void) { return words(rnd(), rnd(), rnd(), rnd()); }

/* What an element meets the edges of its range, of a signed one's and of a shift with. */
static unsigned edges(unsigned w, int64_t *e)
{
    const int64_t mod = INT64_C(1) << w, half = mod / 2;
    const int64_t all[] = { 0, 1, 2, 3, w / 2, w - 1, w, w + 1, 2 * w - 1, 2 * w, half - 2, half - 1, half, half + 1,
                            half + 2, mod - w, mod - 3, mod - 2, mod - 1, 0x55555555 % mod };
    memcpy(e, all, sizeof all);
    return UAM_ARRAY_LEN(all);
}

/* Every element-wise instruction of width w in one program, on vr0 and vr1. */
static void test_elements(bool jit, unsigned w)
{
    uam_machine *m = vec_machine(jit);
    const struct op *sel[30];
    uint32_t code[30];
    unsigned n = 0;
    for (unsigned k = 0; k < N_OPS; k++)
        if (ops[k].w == w && !op_records(&ops[k])) {
            CHECK(n < 30, "registers for the results");
            sel[n] = &ops[k];
            code[n] = enc(&ops[k], 2 + n, 0, 1);
            n++;
        }
    int64_t e[32];
    const unsigned ne = edges(w, e), lanes = 128 / w;
    /* bytes: every pair of values; the others: every pair of edges, then random ones */
    const unsigned pairs = w == 8 ? 65536 : ne * ne, rounds = (pairs + lanes - 1) / lanes;
    uint32_t at = 0;
    for (unsigned round = 0; round < rounds + (w == 8 ? 0 : 400) && n_failed <= 20; round++) {
        vec a = rnd_vec(), b = rnd_vec();
        for (unsigned k = 0; k < lanes && round < rounds; k++) {
            const unsigned p = (round * lanes + k) % pairs;
            set_elem(&a, k, w, w == 8 ? p >> 8 : e[p / ne]);
            set_elem(&b, k, w, w == 8 ? p & 255 : e[p % ne]);
        }
        set_vr(m, 0, a);
        set_vr(m, 1, b);
        uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, 0);
        uam_cpu_reg_write(cpu0(m), OFF_CR(6), 8, 5);
        if (round == 0)
            at = exec(m, code, n);
        else
            again(m, at, n);
        EQ64(cpu0(m)->pc, at + 4 * n, "the program ran");
        uint32_t vscr = 0;
        unsigned cr6 = 5;
        for (unsigned k = 0; k < n; k++)
            eqv(m, 2 + k, op_model(sel[k], a, b, &vscr, &cr6), sel[k]->name, round);
        EQ64(uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), vscr, "VSCR");
        EQ64(uam_cpu_reg_read(cpu0(m), OFF_CR(6), 8), 5, "CR6: no record form");
    }
    tm_free(m);
}

/* Some results written out, independent of any model (the figures of the PEM's text: carry
 * is the complement of the borrow, averages round up, saturation ends at the type's range). */
static void test_written_out(bool jit)
{
    static const struct { const char *name; uint32_t a, b, r; bool sat; } t[] = {
        { "vaddubm", 0xFF7F8001u, 0x01018001u, 0x00800002u, false },
        { "vaddubs", 0xFF7F8001u, 0x01018001u, 0xFF80FF02u, true },
        { "vaddsbs", 0xFF7F8001u, 0x01018001u, 0x007F8002u, true },
        { "vsububs", 0x00108001u, 0x01107F02u, 0x00000100u, true },
        { "vsubsbs", 0x007F8000u, 0x80FF0180u, 0x7F7F807Fu, true },
        { "vsubshs", 0x80007FFFu, 0x00018000u, 0x80007FFFu, true },
        { "vaddshs", 0x7FFE8001u, 0x0001FFFFu, 0x7FFF8000u, false },
        { "vaddsws", 0x7FFFFFFFu, 0x00000001u, 0x7FFFFFFFu, true },
        { "vsubsws", 0x80000000u, 0x00000001u, 0x80000000u, true },
        { "vsubuws", 0x00000000u, 0x00000001u, 0x00000000u, true },
        { "vadduws", 0xFFFFFFFEu, 0x00000001u, 0xFFFFFFFFu, false },
        { "vsubuhm", 0x00000001u, 0x00010002u, 0xFFFFFFFFu, false },
        { "vaddcuw", 0xFFFFFFFFu, 0x00000001u, 0x00000001u, false },
        { "vaddcuw", 0xFFFFFFFEu, 0x00000001u, 0x00000000u, false },
        { "vsubcuw", 0x00000005u, 0x00000005u, 0x00000001u, false },
        { "vsubcuw", 0x00000004u, 0x00000005u, 0x00000000u, false },
        { "vavgub", 0x00FF01FFu, 0x01FF02FEu, 0x01FF02FFu, false },
        { "vavgsb", 0x00FFFF80u, 0x01FE007Fu, 0x01FF0000u, false },
        { "vavgsw", 0x80000000u, 0x80000001u, 0x80000001u, false },
        { "vmaxsb", 0x80FF7F00u, 0x7F000001u, 0x7F007F01u, false },
        { "vmaxub", 0x80FF7F00u, 0x7F000001u, 0x80FF7F01u, false },
        { "vminsh", 0x8000FFFFu, 0x7FFF0000u, 0x8000FFFFu, false },
        { "vminuh", 0x8000FFFFu, 0x7FFF0000u, 0x7FFF0000u, false },
        { "vcmpgtsw", 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, false },
        { "vcmpgtuw", 0x00000000u, 0xFFFFFFFFu, 0x00000000u, false },
        { "vcmpequb", 0x00010100u, 0x00000101u, 0xFF00FF00u, false },
        { "vslb", 0xFFFFFF81u, 0x00070809u, 0xFF80FF02u, false },   /* 8 is 0, 9 is 1 */
        { "vsrab", 0x80808040u, 0x01070F0Eu, 0xC0FFFF01u, false },
        { "vsrh", 0x8000FFFFu, 0x000F0014u, 0x00010FFFu, false },
        { "vslw", 0x00000001u, 0x0000003Fu, 0x80000000u, false },
        { "vsraw", 0x80000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, false },
        { "vrlw", 0x80000001u, 0x00000021u, 0x00000003u, false },
        { "vrlh", 0x12348001u, 0x00040011u, 0x23410003u, false },
    };
    uam_machine *m = vec_machine(jit);
    for (unsigned k = 0; k < UAM_ARRAY_LEN(t); k++) {
        const struct op *o = ops;
        while (o < ops + N_OPS && strcmp(o->name, t[k].name))
            o++;
        CHECK(o < ops + N_OPS, "%s is in the table", t[k].name);
        if (o == ops + N_OPS)
            continue;
        set_vr(m, 1, words(t[k].a, t[k].a, t[k].a, t[k].a));
        set_vr(m, 3, words(t[k].b, t[k].b, t[k].b, t[k].b));
        uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, 0);
        exec1(m, o->insn);
        eqv(m, 2, words(t[k].r, t[k].r, t[k].r, t[k].r), t[k].name, k);
        EQ64(uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), t[k].sat, t[k].name);
    }
    tm_free(m);
}

/* One element at the edges, the others at 0: SAT is that element's; it stays set, and NJ
 * stays as it is. */
static void test_saturation(bool jit)
{
    uam_machine *m = vec_machine(jit);
    for (unsigned k = 0; k < N_OPS && n_failed <= 20; k++) {
        const struct op *o = &ops[k];
        if (!op_saturates(o))
            continue;
        int64_t e[32];
        const unsigned ne = edges(o->w, e);
        const uint32_t at = exec1(m, o->insn);
        for (unsigned p = 0; p < ne * ne; p++) {
            vec a = { { 0 } }, b = { { 0 } };
            const unsigned lane = p % (128 / o->w);
            set_elem(&a, lane, o->w, e[p / ne]);
            set_elem(&b, lane, o->w, e[p % ne]);
            const uint32_t nj = p & 1 ? 0x10000u : 0;
            uint32_t vscr = nj;
            unsigned cr6 = 0;
            set_vr(m, 1, a);
            set_vr(m, 3, b);
            uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, nj);
            again(m, at, 1);
            eqv(m, 2, op_model(o, a, b, &vscr, &cr6), o->name, p);
            EQ64(uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), vscr, o->name);
        }
        set_vr(m, 1, words(0, 0, 0, 0));   /* sticky */
        set_vr(m, 3, words(0, 0, 0, 0));
        uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, 1);
        again(m, at, 1);
        EQ64(uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), 1, "SAT is sticky");
    }
    tm_free(m);
}

/* The compares: all true, none, every single element true or false; CR6 and only CR6, from
 * the record forms alone. */
static void test_compares(bool jit)
{
    uam_machine *m = vec_machine(jit);
    for (unsigned k = 0; k < N_OPS && n_failed <= 20; k++) {
        const struct op *o = &ops[k];
        if (!op_compares(o))
            continue;
        const uint32_t at = exec1(m, o->insn);
        const unsigned n = 128 / o->w;
        for (unsigned c = 0; c < 2 * n + 2; c++) {
            /* bit i of `yes`: element i true. 5 > 3 and 3 > 5, 5 = 5 and 5 = 3 */
            const uint32_t all = (UINT32_C(1) << n) - 1;
            const uint32_t yes = c < n ? UINT32_C(1) << c : c < 2 * n ? all ^ UINT32_C(1) << (c - n) : c & 1 ? all : 0;
            vec a, b, want;
            for (unsigned i = 0; i < n; i++) {
                const bool y = yes >> i & 1u;
                set_elem(&a, i, o->w, o->kind == O_EQ || y ? 5 : 3);
                set_elem(&b, i, o->w, (o->kind == O_EQ) == y ? 5 : 3);
                set_elem(&want, i, o->w, y ? -1 : 0);
            }
            set_vr(m, 1, a);
            set_vr(m, 3, b);
            for (unsigned f = 0; f < 8; f++)
                uam_cpu_reg_write(cpu0(m), OFF_CR(f), 8, 0xF - f);
            again(m, at, 1);
            eqv(m, 2, want, o->name, yes);
            for (unsigned f = 0; f < 8; f++)
                EQ64(uam_cpu_reg_read(cpu0(m), OFF_CR(f), 8),
                     f == 6 && op_records(o) ? (yes == all ? 8u : yes == 0 ? 2u : 0u) : 0xF - f, o->name);
        }
    }
    tm_free(m);
}

/* vsl, vsr, vslo, vsro: every count; then what the architecture leaves undefined, three low
 * bits that are not the same in every byte of vB: the last byte's count. */
static void test_whole_shifts(bool jit)
{
    uam_machine *m = vec_machine(jit);
    const vec a = words(0x80112233u, 0x44556677u, 0x8899AABBu, 0xCCDDEE01u);
    set_vr(m, 1, a);
    vec b = words(0x03030303u, 0x03030303u, 0x03030303u, 0x03030303u);
    set_vr(m, 3, b);
    exec1(m, VX(452, 2, 1, 3));
    eqv(m, 2, words(0x0089119Au, 0x22AB33BCu, 0x44CD55DEu, 0x66EF7008u), "vsl by 3", 0);
    exec1(m, VX(708, 2, 1, 3));
    eqv(m, 2, words(0x10022446u, 0x688AACCEu, 0xF1133557u, 0x799BBDC0u), "vsr by 3", 0);
    b.b[15] = 9 << 3;
    set_vr(m, 3, b);
    exec1(m, VX(1036, 2, 1, 3));
    eqv(m, 2, words(0x99AABBCCu, 0xDDEE0100u, 0, 0), "vslo by 9", 0);
    exec1(m, VX(1100, 2, 1, 3));
    eqv(m, 2, words(0, 0, 0x00801122u, 0x33445566u), "vsro by 9", 0);

    for (unsigned k = 0; k < N_OPS; k++) {
        const struct op *o = &ops[k];
        if (o->kind != O_WSL && o->kind != O_WSR)
            continue;
        const uint32_t at = exec1(m, o->insn);
        for (unsigned c = 0; c < 1024; c++) {
            const vec x = c < 256 ? a : rnd_vec();
            vec y = rnd_vec();   /* the counts apart: c = 256.. */
            for (unsigned i = 0; i < 16 && c < 256; i++)
                y.b[i] = (uint8_t)c;
            uint32_t vscr = 0;
            unsigned cr6 = 0;
            set_vr(m, 1, x);
            set_vr(m, 3, y);
            again(m, at, 1);
            eqv(m, 2, op_model(o, x, y, &vscr, &cr6), o->name, c);
        }
    }

    /* the pair shifts by 0 to 127 bits */
    const uint32_t left[] = { VX(1036, 2, 1, 3), VX(452, 2, 2, 3) }, right[] = { VX(1100, 4, 1, 3), VX(708, 4, 4, 3) };
    const uint32_t l = exec(m, left, 2), r = exec(m, right, 2);
    set_vr(m, 1, a);
    for (unsigned n = 0; n < 128; n++) {
        vec y, wl = { { 0 } }, wr = { { 0 } };
        memset(&y, (int)n, sizeof y);
        set_vr(m, 3, y);
        for (unsigned i = 0; i < 128; i++) {
            if (i + n < 128)
                wl.b[i / 8] |= (uint8_t)(bit(&a, i + n) << (7 - i % 8));
            if (i >= n)
                wr.b[i / 8] |= (uint8_t)(bit(&a, i - n) << (7 - i % 8));
        }
        again(m, l, 2);
        again(m, r, 2);
        eqv(m, 2, wl, "vslo, vsl", n);
        eqv(m, 4, wr, "vsro, vsr", n);
    }
    tm_free(m);
}

/* vD the same register as vA, as vB, as both. */
static void test_aliases(bool jit)
{
    uam_machine *m = vec_machine(jit);
    for (unsigned k = 0; k < N_OPS; k++)
        for (unsigned c = 0; c < 4; c++) {
            const unsigned ra = c == 3 ? 2 : 1, rb = c == 1 ? 1 : 2, rd = c == 0 ? ra : rb;
            const vec v1 = rnd_vec(), v2 = rnd_vec();
            uint32_t vscr = 0;
            unsigned cr6 = 0;
            set_vr(m, 1, v1);
            set_vr(m, 2, v2);
            exec1(m, enc(&ops[k], rd, ra, rb));
            eqv(m, rd, op_model(&ops[k], ra == 1 ? v1 : v2, rb == 1 ? v1 : v2, &vscr, &cr6), ops[k].name, c);
        }
    tm_free(m);
}

/*
 * A helper reads and writes the register file behind the IR's back. In one block with it:
 * a register written before it is what it reads though the block writes the register again
 * after it, and what the block knew of a register, of the VSCR or of CR6 is forgotten.
 */
static void test_helper_state(bool jit)
{
    uam_machine *m = vec_machine(jit);
    const vec s5 = words(0x05050505u, 0x05050505u, 0x05050505u, 0x05050505u);
    const vec s7 = words(0x07070707u, 0x07070707u, 0x07070707u, 0x07070707u);
    const vec s10 = words(0x0A0A0A0Au, 0x0A0A0A0Au, 0x0A0A0A0Au, 0x0A0A0A0Au);
    const vec full = words(~0u, ~0u, ~0u, ~0u);
    set_vr(m, 1, full);
    set_vr(m, 3, full);
    uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, 0);
    const uint32_t regs[] = {
        VX(VSPLTISB, 1, 5, 0),     /* read by the helper alone, then overwritten */
        VX(VSPLTISB, 3, 1, 0),     /* overwritten by the helper */
        VX(VOR, 5, 1, 1),
        VX(MFVSCR, 6, 0, 0),
        VX(512, 3, 1, 1),          /* vaddubs vr3,vr1,vr1: 10 */
        VX(VSPLTISB, 1, 7, 0),
        VX(VOR, 4, 3, 3),          /* the helper's vr3, not the splat's */
        VX(VSPLTISB, 7, 31, 0),
        VX(512, 7, 7, 7),          /* vaddubs of -1 and -1: SAT */
        VX(MFVSCR, 8, 0, 0),
        VX(VSPLTISB, 3, 7, 0),
    };
    exec(m, regs, UAM_ARRAY_LEN(regs));
    eqv(m, 5, s5, "written before", 0);
    eqv(m, 4, s10, "the helper's result, from what was written before it", 0);
    eqv(m, 1, s7, "written after", 0);
    eqv(m, 3, s7, "written after the helper", 0);
    eqv(m, 6, words(0, 0, 0, 0), "VSCR before", 0);
    eqv(m, 7, full, "saturated", 0);
    eqv(m, 8, words(0, 0, 0, 1), "VSCR after", 0);

    set_gpr(m, 5, 0x50);
    set_gpr(m, 6, 0x60);
    const uint32_t cr[] = {
        MTCRF(0x02, 5), MFCR(20), VX(518 | VXR_RC, 9, 1, 4),   /* vcmpgtub. 7 > 10: none */
        MFCR(21), VX(518 | VXR_RC, 9, 4, 1), MFCR(22),         /* 10 > 7: all */
        MTCRF(0x02, 6), MFCR(23), VX(6 | VXR_RC, 9, 1, 1), MFCR(24),   /* vcmpequb. */
    };
    for (unsigned f = 0; f < 8; f++)
        uam_cpu_reg_write(cpu0(m), OFF_CR(f), 8, 0);
    exec(m, cr, UAM_ARRAY_LEN(cr));
    EQ64(gpr(m, 20), 0x50, "CR before");
    EQ64(gpr(m, 21), 0x20, "CR6: none");
    EQ64(gpr(m, 22), 0x80, "CR6: all");
    EQ64(gpr(m, 23), 0x60, "CR6: mtcrf");
    EQ64(gpr(m, 24), 0x80, "CR6: vcmpequb.");
    tm_free(m);
}

/* ---- random programs ---------------------------------------------------------------- */

/* The state the programs work on: few registers and little memory, so that they overlap. */
#define NR 6u
#define MEM 0x30000u
typedef struct model { vec v[NR]; uint8_t mem[64]; uint32_t vscr, r17; unsigned cr6; } model;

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
    const unsigned what = rnd() % 28;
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
    if (what > 14) {
        const struct op *p = &ops[rnd() % N_OPS];
        s->v[d] = op_model(p, s->v[a], s->v[b], &s->vscr, &s->cr6);
        return enc(p, d, a, b);
    }
    if (what == 14) {
        s->r17 = s->cr6 << 4;   /* the other fields are 0 */
        return MFCR(17);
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
    for (unsigned round = 0; round < 4000; round++) {
        model s;
        uint32_t offs[8], code[24];
        for (unsigned n = 0; n < NR; n++) {
            s.v[n] = words(rnd(), rnd(), rnd(), rnd());
            set_vr(m, n, s.v[n]);
        }
        for (unsigned k = 0; k < 64; k++)
            s.mem[k] = (uint8_t)rnd();
        CHECK(uam_bus_load_bytes(uam_machine_bus(m), MEM, s.mem, 64) == UAM_OK, "memory");
        s.vscr = s.cr6 = s.r17 = 0;
        for (unsigned f = 0; f < 8; f++)
            uam_cpu_reg_write(cpu0(m), OFF_CR(f), 8, 0);
        set_gpr(m, 17, 0);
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
        EQ64(uam_cpu_reg_read(cpu0(m), OFF_CR(6), 8), s.cr6, "CR6");
        EQ64(gpr(m, 17), s.r17, "mfcr");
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
        const uint32_t insns[] = { VX(VOR, 1, 1, 1), X(LVX, 1, 0, 5), X(DSS, 0, 0, 0), VX(MFVSCR, 1, 0, 0),
                                   ops[0].insn, ops[3].insn };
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
        for (unsigned w = 8; w <= 32; w *= 2)
            test_elements(jit, w);
        test_written_out(jit);
        test_saturation(jit);
        test_compares(jit);
        test_whole_shifts(jit);
        test_aliases(jit);
        test_helper_state(jit);
        test_random(jit);
        test_snapshot(jit);
        test_config(jit);
    }
    test_debugger();
    printf("test_ppc_vec: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
