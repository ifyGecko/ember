/*
 * test_ppc_vec.c - The PowerPC vector facility (isa/ppc32/ppc_vec.c), on the interpreter
 * and the JIT with hand-assembled programs: on uam_isa_ppc32v, and all of it again on
 * uam_isa_ppc64 with the facility, in 64-bit and in 32-bit mode.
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
 *   - permutes, merges, splats, packs, unpacks, multiplies, multiply-sums and sums across
 *     (PEM 4.2.1, 4.2.5 and 6), against a model that moves bytes and bits by the numbers
 *     the PEM gives them and computes on numbers; every vsldoi count and splat element,
 *     vperm's ignored index bits, the pixel formats bit by bit, where a sum lands, and that
 *     only a whole sum saturates
 *   - the floating point (PEM 3.2 and 6) with VSCR[NJ] = 0 and 1, against a model that rounds
 *     on the host's own unit where IEEE 754 defines the result: every pair, and for the
 *     multiply-adds every triple, of the values where the rules change (zeros, denormals,
 *     the ends of the normal range, infinities, NaNs with payloads, ties), random ones, the
 *     conversions at each scale's limits; what the manual's tables say, written out; the
 *     bounds of the estimates' errors; the FPSCR left alone; and one digest of all results,
 *     which every host has to give
 *   - the unaligned loads and stores of UAM_PPC_EXTRA_VLX at every offset, the memory they
 *     leave alone, their faults and the access they do not make
 *   - what the vector helper reads and writes, among ops of the same block that touch the
 *     same registers
 *   - random programs of all of these with registers and memory that overlap
 *   - snapshots, the debugger view, uam_ppc_configure's refusals, and a hart without the
 *     facility (every descriptor)
 *   - effective addresses above 4 GiB in 64-bit mode, and none in 32-bit mode
 */
#include <math.h>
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
#define MSR_IR  0x0020u
#define MSR_DR  0x0010u

#define MSR_SF  (UINT64_C(1) << 63)

/* What the tests run on: ppc32v, or ppc64 in 64-bit or (narrow) 32-bit mode. */
static bool wide, narrow;
/* Problem state, which on ppc64 has interrupts and translation on (map64). */
static uint32_t user_pr(void) { return wide ? MSR_PR | MSR_EE | MSR_IR | MSR_DR : MSR_PR; }
static const uam_isa *the_isa(void) { return wide ? &uam_isa_ppc64 : &uam_isa_ppc32v; }

/* The register files of ppc32v and ppc64 (isa/ppc32/ppc.h): byte element k of VR n. */
#define OFF_VSCR   (wide ? 544u : 408u)
#define OFF_VRSAVE (wide ? 548u : 412u)
#define OFF_VB(n, k) ((wide ? 560u : 416u) + 16u * (n) + 15u - (k))

#define B_SELF 0x48000000u
#define RFI    (wide ? 0x4C000024u : 0x4C000064u)   /* rfid */
static uint32_t MFSPR(unsigned rd, unsigned n) { return 0x7C0002A6u | rd << 21 | (n & 31) << 16 | (n >> 5) << 11; }
static uint32_t MTSPR(unsigned n, unsigned rs) { return 0x7C0003A6u | rs << 21 | (n & 31) << 16 | (n >> 5) << 11; }
/* opcode 31, X form; opcode 4, VX and VA forms */
static uint32_t X(unsigned xo, unsigned d, unsigned a, unsigned b) { return 31u << 26 | d << 21 | a << 16 | b << 11 | xo << 1; }
static uint32_t VX(unsigned xo, unsigned d, unsigned a, unsigned b) { return 4u << 26 | d << 21 | a << 16 | b << 11 | xo; }
static uint32_t VSEL(unsigned d, unsigned a, unsigned b, unsigned c) { return 4u << 26 | d << 21 | a << 16 | b << 11 | c << 6 | 42; }

enum { LVSL = 6, LVEBX = 7, LVSR = 38, LVEHX = 39, LVEWX = 71, LVX = 103, STVEBX = 135, STVEHX = 167,
       STVEWX = 199, LVLX = 519, LVRX = 551, STVLX = 647, STVRX = 679, LVLXL = 775, LVRXL = 807,
       STVLXL = 903, STVRXL = 935, STVX = 231, DST = 342, LVXL = 359, DSTST = 374, STVXL = 487, DSS = 822 };
enum { VSPLTISB = 780, VSPLTISH = 844, VSPLTISW = 908, VAND = 1028, VANDC = 1092, VOR = 1156,
       VXOR = 1220, VNOR = 1284, MFVSCR = 1540, MTVSCR = 1604 };

static uam_cpu *cpu0(uam_machine *m) { return uam_machine_cpu(m, 0); }

static void put32(uam_machine *m, uint64_t pa, uint32_t w)
{
    uint8_t b[4] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, b, 4) == UAM_OK, "load word at 0x%llx", (unsigned long long)pa);
}

static void put8(uam_machine *m, uint64_t pa, uint8_t v)
{
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, &v, 1) == UAM_OK, "load byte");
}

static uint8_t mem8(uam_machine *m, uint64_t pa)
{
    uint64_t v = 0;
    CHECK(uam_bus_read(uam_machine_bus(m), pa, 1, UAM_ACC_BE | UAM_ACC_DEBUG, &v) == UAM_OK, "read byte");
    return (uint8_t)v;
}

static uint32_t gpr(uam_machine *m, unsigned r) { return (uint32_t)uam_cpu_reg_read(cpu0(m), r * (wide ? 8 : 4), 32); }
/* In 32-bit mode the high half, which no address may use, is not zero. */
static void set_gpr(uam_machine *m, unsigned r, uint32_t v)
{
    if (wide)
        uam_cpu_reg_write(cpu0(m), r * 8, 64, (narrow ? UINT64_C(0xDEADBEEF) << 32 : 0) | v);
    else
        uam_cpu_reg_write(cpu0(m), r * 4, 32, v);
}
static void sysw(uam_machine *m, uint32_t id, uint32_t v)
{
    cpu0(m)->isa->sysreg_write(cpu0(m), id, v | (wide && !narrow && id == SR_MSR ? MSR_SF : 0));
}
/* the low half: MSR[SF] and what else is above it is not of interest here */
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

#define HIGH UINT64_C(0x100000000)

/* ppc64: n pages from ea on mapped to pa on with the protection bits PP, in segment 0 (VSID
 * 0, with which a page's group in the table at HIGH is its number). */
static void map64(uam_machine *m, uint32_t ea, unsigned n, uint32_t pa, unsigned pp)
{
    for (unsigned k = 0; k < n; k++) {
        const uint64_t pte = HIGH + ((ea >> 12) + k) * 128u;
        put32(m, pte, 0);
        put32(m, pte + 4, 1);                          /* V */
        put32(m, pte + 8, 0);
        put32(m, pte + 12, (pa + k * 0x1000u) | pp);
    }
}
static void unmap64(uam_machine *m)
{
    for (unsigned k = 0; k < 256; k++)
        put32(m, HIGH + k * 128u + 4, 0);
    uam_hart_flush(uam_machine_hart(m, 0));
    cpu0(m)->isa->sysreg_write(cpu0(m), 25, HIGH);     /* SDR1: every translation goes */
}

/* RAM at 0 (1 MiB; on ppc64 also at HIGH, with a page table that maps the other to itself), a spin at every vector; MSR = ME | VEC. */
static uam_machine *machine_of(const uam_isa *isa, const uam_ppc_config *cfg, bool jit)
{
    uam_machine *m = tm_new(isa);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 20) == UAM_OK, "map ram");
    if (isa == &uam_isa_ppc64)
        CHECK(uam_bus_map_ram(uam_machine_bus(m), "high", HIGH, 1 << 20) == UAM_OK, "map high ram");
    if (cfg)
        CHECK(uam_ppc_configure(uam_machine_hart(m, 0), cfg) == UAM_OK, "configure");
    for (uint32_t v = 0x100; v <= 0xF00; v += 0x100)
        put32(m, v, B_SELF);
    put32(m, 0xF20, B_SELF);
    tm_seal_at(m, 0x1000);
    if (isa == &uam_isa_ppc64) {
        put32(m, 0x1000, 0x7C602B24u);                 /* slbmte r3,r5 */
        put32(m, 0x1004, B_SELF);
        uam_cpu_reg_write(cpu0(m), 5 * 8, 64, 0x08000000u);   /* segment 0, valid, entry 0 */
        uam_machine_run(m, 2);
        cpu0(m)->isa->sysreg_write(cpu0(m), 25, HIGH);
        map64(m, 0, 256, 0, 2);
        uam_cpu_reg_write(cpu0(m), 5 * 8, 64, 0);
    }
    sysw(m, SR_MSR, MSR_ME | MSR_VEC);
    return m;
}

/* The descriptor's reference identity with the facility, and `extras` */
static uam_ppc_config vec_config(unsigned extras)
{
    uam_ppc_config c = wide ? uam_ppc64_ref : uam_ppc_vec_ref;
    c.altivec = true;
    c.extras = extras;
    return c;
}

static uam_machine *vec_machine(bool jit)
{
    const uam_ppc_config c = vec_config(0);
    return machine_of(the_isa(), wide ? &c : NULL, jit);
}

/* ... with the unaligned loads and stores */
static uam_machine *vlx_machine(bool jit)
{
    const uam_ppc_config c = vec_config(UAM_PPC_EXTRA_VLX);
    return machine_of(the_isa(), &c, jit);
}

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

/* Each instruction as the GNU assembler encodes "name 2,1,3", with vC = 4 where it has one;
 * its (source) element width in bits and whether its (vA's) elements are signed. From O_PERM
 * on `x` says more: the immediate's field (O_SLDOI, O_SPLAT: see enc), low half (O_MRG,
 * O_UPK, O_UPKPX), signed results (O_PACK), odd elements (O_MUL), bits a sum takes in
 * (O_SUM), saturating (O_MSUM), rounding (O_HADD). O_WSL, O_WSR: the whole register, by the bits (width 0)
 * or the bytes (width 1) that vB's last byte names. */
enum op_kind { O_ADD, O_SUB, O_ADDS, O_SUBS, O_ADDC, O_SUBC, O_AVG, O_MAX, O_MIN, O_EQ, O_GT, O_SL, O_SR,
               O_RL, O_WSL, O_WSR, O_PERM, O_SLDOI, O_SPLAT, O_MRG, O_PACKM, O_PACK, O_PACKPX, O_UPK, O_UPKPX,
               O_MUL, O_SUM, O_MSUM, O_HADD, O_LADD,
               /* floating point (float_elem); the conversions have a scale where vA is */
               O_FADD, O_FSUB, O_FMADD, O_FNMSUB, O_FMAX, O_FMIN, O_FEQ, O_FGE, O_FGT, O_FBOUNDS,
               O_FROUND, O_FROMINT, O_TOINT, O_FRECIP, O_FRSQRT, O_FEXP, O_FLOG };
static const struct op {
    const char *name; uint32_t insn; enum op_kind kind; unsigned w; bool sgn; unsigned x;
} ops[] = {
    { "vaddubm", 0x10411800u, O_ADD, 8, false, 0 }, { "vadduhm", 0x10411840u, O_ADD, 16, false, 0 },
    { "vadduwm", 0x10411880u, O_ADD, 32, false, 0 }, { "vaddubs", 0x10411A00u, O_ADDS, 8, false, 0 },
    { "vadduhs", 0x10411A40u, O_ADDS, 16, false, 0 }, { "vadduws", 0x10411A80u, O_ADDS, 32, false, 0 },
    { "vaddsbs", 0x10411B00u, O_ADDS, 8, true, 0 }, { "vaddshs", 0x10411B40u, O_ADDS, 16, true, 0 },
    { "vaddsws", 0x10411B80u, O_ADDS, 32, true, 0 }, { "vsububm", 0x10411C00u, O_SUB, 8, false, 0 },
    { "vsubuhm", 0x10411C40u, O_SUB, 16, false, 0 }, { "vsubuwm", 0x10411C80u, O_SUB, 32, false, 0 },
    { "vsububs", 0x10411E00u, O_SUBS, 8, false, 0 }, { "vsubuhs", 0x10411E40u, O_SUBS, 16, false, 0 },
    { "vsubuws", 0x10411E80u, O_SUBS, 32, false, 0 }, { "vsubsbs", 0x10411F00u, O_SUBS, 8, true, 0 },
    { "vsubshs", 0x10411F40u, O_SUBS, 16, true, 0 }, { "vsubsws", 0x10411F80u, O_SUBS, 32, true, 0 },
    { "vaddcuw", 0x10411980u, O_ADDC, 32, false, 0 }, { "vsubcuw", 0x10411D80u, O_SUBC, 32, false, 0 },
    { "vavgub", 0x10411C02u, O_AVG, 8, false, 0 }, { "vavguh", 0x10411C42u, O_AVG, 16, false, 0 },
    { "vavguw", 0x10411C82u, O_AVG, 32, false, 0 }, { "vavgsb", 0x10411D02u, O_AVG, 8, true, 0 },
    { "vavgsh", 0x10411D42u, O_AVG, 16, true, 0 }, { "vavgsw", 0x10411D82u, O_AVG, 32, true, 0 },
    { "vmaxub", 0x10411802u, O_MAX, 8, false, 0 }, { "vmaxuh", 0x10411842u, O_MAX, 16, false, 0 },
    { "vmaxuw", 0x10411882u, O_MAX, 32, false, 0 }, { "vmaxsb", 0x10411902u, O_MAX, 8, true, 0 },
    { "vmaxsh", 0x10411942u, O_MAX, 16, true, 0 }, { "vmaxsw", 0x10411982u, O_MAX, 32, true, 0 },
    { "vminub", 0x10411A02u, O_MIN, 8, false, 0 }, { "vminuh", 0x10411A42u, O_MIN, 16, false, 0 },
    { "vminuw", 0x10411A82u, O_MIN, 32, false, 0 }, { "vminsb", 0x10411B02u, O_MIN, 8, true, 0 },
    { "vminsh", 0x10411B42u, O_MIN, 16, true, 0 }, { "vminsw", 0x10411B82u, O_MIN, 32, true, 0 },
    { "vcmpequb", 0x10411806u, O_EQ, 8, false, 0 }, { "vcmpequh", 0x10411846u, O_EQ, 16, false, 0 },
    { "vcmpequw", 0x10411886u, O_EQ, 32, false, 0 }, { "vcmpgtub", 0x10411A06u, O_GT, 8, false, 0 },
    { "vcmpgtuh", 0x10411A46u, O_GT, 16, false, 0 }, { "vcmpgtuw", 0x10411A86u, O_GT, 32, false, 0 },
    { "vcmpgtsb", 0x10411B06u, O_GT, 8, true, 0 }, { "vcmpgtsh", 0x10411B46u, O_GT, 16, true, 0 },
    { "vcmpgtsw", 0x10411B86u, O_GT, 32, true, 0 }, { "vcmpequb.", 0x10411C06u, O_EQ, 8, false, 0 },
    { "vcmpequh.", 0x10411C46u, O_EQ, 16, false, 0 }, { "vcmpequw.", 0x10411C86u, O_EQ, 32, false, 0 },
    { "vcmpgtub.", 0x10411E06u, O_GT, 8, false, 0 }, { "vcmpgtuh.", 0x10411E46u, O_GT, 16, false, 0 },
    { "vcmpgtuw.", 0x10411E86u, O_GT, 32, false, 0 }, { "vcmpgtsb.", 0x10411F06u, O_GT, 8, true, 0 },
    { "vcmpgtsh.", 0x10411F46u, O_GT, 16, true, 0 }, { "vcmpgtsw.", 0x10411F86u, O_GT, 32, true, 0 },
    { "vslb", 0x10411904u, O_SL, 8, false, 0 }, { "vslh", 0x10411944u, O_SL, 16, false, 0 },
    { "vslw", 0x10411984u, O_SL, 32, false, 0 }, { "vsrb", 0x10411A04u, O_SR, 8, false, 0 },
    { "vsrh", 0x10411A44u, O_SR, 16, false, 0 }, { "vsrw", 0x10411A84u, O_SR, 32, false, 0 },
    { "vsrab", 0x10411B04u, O_SR, 8, true, 0 }, { "vsrah", 0x10411B44u, O_SR, 16, true, 0 },
    { "vsraw", 0x10411B84u, O_SR, 32, true, 0 }, { "vrlb", 0x10411804u, O_RL, 8, false, 0 },
    { "vrlh", 0x10411844u, O_RL, 16, false, 0 }, { "vrlw", 0x10411884u, O_RL, 32, false, 0 },
    { "vsl", 0x104119C4u, O_WSL, 0, false, 0 }, { "vsr", 0x10411AC4u, O_WSR, 0, false, 0 },
    { "vslo", 0x10411C0Cu, O_WSL, 1, false, 0 }, { "vsro", 0x10411C4Cu, O_WSR, 1, false, 0 },
    { "vperm", 0x1041192Bu, O_PERM, 8, false, 0 }, { "vsldoi", 0x1041196Cu, O_SLDOI, 8, false, 0 },
    { "vspltb", 0x10471A0Cu, O_SPLAT, 8, false, 0 }, { "vmrghb", 0x1041180Cu, O_MRG, 8, false, 0 },
    { "vmrglb", 0x1041190Cu, O_MRG, 8, false, 1 }, { "vsplth", 0x10471A4Cu, O_SPLAT, 16, false, 0 },
    { "vmrghh", 0x1041184Cu, O_MRG, 16, false, 0 }, { "vmrglh", 0x1041194Cu, O_MRG, 16, false, 1 },
    { "vspltw", 0x10431A8Cu, O_SPLAT, 32, false, 0 }, { "vmrghw", 0x1041188Cu, O_MRG, 32, false, 0 },
    { "vmrglw", 0x1041198Cu, O_MRG, 32, false, 1 }, { "vpkuhum", 0x1041180Eu, O_PACKM, 16, false, 0 },
    { "vpkuwum", 0x1041184Eu, O_PACKM, 32, false, 0 }, { "vpkuhus", 0x1041188Eu, O_PACK, 16, false, 0 },
    { "vpkshus", 0x1041190Eu, O_PACK, 16, true, 0 }, { "vpkshss", 0x1041198Eu, O_PACK, 16, true, 1 },
    { "vpkuwus", 0x104118CEu, O_PACK, 32, false, 0 }, { "vpkswus", 0x1041194Eu, O_PACK, 32, true, 0 },
    { "vpkswss", 0x104119CEu, O_PACK, 32, true, 1 }, { "vpkpx", 0x10411B0Eu, O_PACKPX, 32, false, 0 },
    { "vupkhsb", 0x10401A0Eu, O_UPK, 8, true, 0 }, { "vupkhsh", 0x10401A4Eu, O_UPK, 16, true, 0 },
    { "vupklsb", 0x10401A8Eu, O_UPK, 8, true, 1 }, { "vupklsh", 0x10401ACEu, O_UPK, 16, true, 1 },
    { "vupkhpx", 0x10401B4Eu, O_UPKPX, 16, false, 0 }, { "vupklpx", 0x10401BCEu, O_UPKPX, 16, false, 1 },
    { "vmuleub", 0x10411A08u, O_MUL, 8, false, 0 }, { "vmuloub", 0x10411808u, O_MUL, 8, false, 1 },
    { "vmulesb", 0x10411B08u, O_MUL, 8, true, 0 }, { "vmulosb", 0x10411908u, O_MUL, 8, true, 1 },
    { "vmuleuh", 0x10411A48u, O_MUL, 16, false, 0 }, { "vmulouh", 0x10411848u, O_MUL, 16, false, 1 },
    { "vmulesh", 0x10411B48u, O_MUL, 16, true, 0 }, { "vmulosh", 0x10411948u, O_MUL, 16, true, 1 },
    { "vsum4ubs", 0x10411E08u, O_SUM, 8, false, 32 }, { "vsum4sbs", 0x10411F08u, O_SUM, 8, true, 32 },
    { "vsum4shs", 0x10411E48u, O_SUM, 16, true, 32 }, { "vsum2sws", 0x10411E88u, O_SUM, 32, true, 64 },
    { "vsumsws", 0x10411F88u, O_SUM, 32, true, 128 }, { "vmsumubm", 0x10411924u, O_MSUM, 8, false, 0 },
    { "vmsummbm", 0x10411925u, O_MSUM, 8, true, 0 }, { "vmsumuhm", 0x10411926u, O_MSUM, 16, false, 0 },
    { "vmsumuhs", 0x10411927u, O_MSUM, 16, false, 1 }, { "vmsumshm", 0x10411928u, O_MSUM, 16, true, 0 },
    { "vmsumshs", 0x10411929u, O_MSUM, 16, true, 1 }, { "vmhaddshs", 0x10411920u, O_HADD, 16, true, 0 },
    { "vmhraddshs", 0x10411921u, O_HADD, 16, true, 0x4000 }, { "vmladduhm", 0x10411922u, O_LADD, 16, false, 0 },
    { "vaddfp", 0x1041180Au, O_FADD, 32, false, 0 }, { "vsubfp", 0x1041184Au, O_FSUB, 32, false, 0 },
    { "vmaddfp", 0x1041192Eu, O_FMADD, 32, false, 0 }, { "vnmsubfp", 0x1041192Fu, O_FNMSUB, 32, false, 0 },
    { "vmaxfp", 0x10411C0Au, O_FMAX, 32, false, 0 }, { "vminfp", 0x10411C4Au, O_FMIN, 32, false, 0 },
    { "vcmpeqfp", 0x104118C6u, O_FEQ, 32, false, 0 }, { "vcmpgefp", 0x104119C6u, O_FGE, 32, false, 0 },
    { "vcmpgtfp", 0x10411AC6u, O_FGT, 32, false, 0 }, { "vcmpbfp", 0x10411BC6u, O_FBOUNDS, 32, false, 0 },
    { "vcmpeqfp.", 0x10411CC6u, O_FEQ, 32, false, 0 }, { "vcmpgefp.", 0x10411DC6u, O_FGE, 32, false, 0 },
    { "vcmpgtfp.", 0x10411EC6u, O_FGT, 32, false, 0 }, { "vcmpbfp.", 0x10411FC6u, O_FBOUNDS, 32, false, 0 },
    { "vrfin", 0x10401A0Au, O_FROUND, 32, false, 'n' }, { "vrfiz", 0x10401A4Au, O_FROUND, 32, false, 'z' },
    { "vrfip", 0x10401A8Au, O_FROUND, 32, false, 'p' }, { "vrfim", 0x10401ACAu, O_FROUND, 32, false, 'm' },
    { "vcfux", 0x10471B0Au, O_FROMINT, 32, false, 0 }, { "vcfsx", 0x10471B4Au, O_FROMINT, 32, true, 0 },
    { "vctuxs", 0x10471B8Au, O_TOINT, 32, false, 0 }, { "vctsxs", 0x10471BCAu, O_TOINT, 32, true, 0 },
    { "vrefp", 0x1040190Au, O_FRECIP, 32, false, 0 }, { "vrsqrtefp", 0x1040194Au, O_FRSQRT, 32, false, 0 },
    { "vexptefp", 0x1040198Au, O_FEXP, 32, false, 0 }, { "vlogefp", 0x104019CAu, O_FLOG, 32, false, 0 },
};
#define N_OPS UAM_ARRAY_LEN(ops)
#define VXR_RC 0x400u

static bool op_compares(const struct op *o) { return o->kind == O_EQ || o->kind == O_GT; }
static bool op_records(const struct op *o) { return op_compares(o) && (o->insn & VXR_RC); }
static bool op_saturates(const struct op *o) { return o->kind == O_ADDS || o->kind == O_SUBS; }
static bool op_in_lanes(const struct op *o) { return o->kind < O_WSL; }   /* element by element */
static bool op_has_c(const struct op *o) { return o->insn & 0x20u; }      /* a VA form */
static bool op_float(const struct op *o) { return o->kind >= O_FADD; }
static bool op_scaled(const struct op *o) { return o->kind == O_FROMINT || o->kind == O_TOINT; }
static bool op_float_compares(const struct op *o) { return o->kind >= O_FEQ && o->kind <= O_FBOUNDS; }
/* c is the third source register, for vsldoi its count; a is a splat's element number, a
 * conversion's scale. */
static uint32_t enc(const struct op *o, unsigned d, unsigned a, unsigned b, unsigned c)
{
    return (o->insn & (op_has_c(o) ? 0xFC00003Fu : 0xFC0007FFu)) | d << 21 | a << 16 | b << 11
         | (op_has_c(o) ? c << 6 : 0);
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

static int64_t limit(int64_t v, unsigned w, bool sgn, bool *sat)
{
    const int64_t max = (INT64_C(1) << (sgn ? w - 1 : w)) - 1, min = sgn ? -max - 1 : 0;
    *sat = *sat || v > max || v < min;
    return v > max ? max : v < min ? min : v;
}

/* The bits of a 32-bit pixel, 0 the leftmost, that make the 16-bit one (PEM figure 6-86). */
static const uint8_t pixel_bits[16] = { 7, 8, 9, 10, 11, 12, 16, 17, 18, 19, 20, 24, 25, 26, 27, 28 };
static void set_bit(vec *v, unsigned n) { v->b[n / 8] |= (uint8_t)(0x80u >> n % 8); }

/* The instructions from O_PERM on. `insn` has the immediates. */
static vec wide_model(const struct op *o, uint32_t insn, vec a, vec b, vec c, bool *sat)
{
    const unsigned w = o->w, n = 128 / w, size = w / 8;
    vec r = { { 0 } };
    uint8_t ab[32];   /* vA and vB together */
    memcpy(ab, a.b, 16);
    memcpy(ab + 16, b.b, 16);
    switch (o->kind) {
    case O_PERM:
        for (unsigned i = 0; i < 16; i++)
            r.b[i] = ab[c.b[i] % 32];
        break;
    case O_SLDOI:
        memcpy(r.b, ab + (insn >> 6) % 16, 16);
        break;
    case O_SPLAT:
        for (unsigned i = 0; i < 16; i++)
            r.b[i] = b.b[(insn >> 16) % n * size + i % size];
        break;
    case O_MRG:   /* elements 0, 2, ... from vA, 1, 3, ... from vB */
        for (unsigned i = 0; i < 16; i++)
            r.b[i] = ab[(i / size % 2 ? 16 : 0) + (o->x ? 8 : 0) + i / (2 * size) * size + i % size];
        break;
    case O_PACKM:
        for (unsigned i = 0; i < 16; i++)
            r.b[i] = ab[i / (size / 2) * size + size / 2 + i % (size / 2)];
        break;
    case O_PACK:
        for (unsigned k = 0; k < 2 * n; k++)
            set_elem(&r, k, w / 2, limit(elem(k < n ? &a : &b, k % n, w, o->sgn), w / 2, o->x, sat));
        break;
    case O_PACKPX:
        for (unsigned i = 0; i < 128; i++)
            if (bit(i < 64 ? &a : &b, i / 16 % 4 * 32 + pixel_bits[i % 16]))
                set_bit(&r, i);
        break;
    case O_UPK:
        for (unsigned k = 0; k < n / 2; k++)
            set_elem(&r, k, 2 * w, elem(&b, k + (o->x ? n / 2 : 0), w, true));
        break;
    case O_UPKPX:   /* bit 0 to a whole byte, fields of five to the right of theirs */
        for (unsigned k = 0; k < 4; k++)
            for (unsigned i = 0; i < 16; i++) {
                if (!bit(&b, (o->x ? 64 : 0) + 16 * k + i))
                    continue;
                for (unsigned j = 0; j < 8 && i == 0; j++)
                    set_bit(&r, 32 * k + j);
                if (i > 0)
                    set_bit(&r, 32 * k + pixel_bits[i] + 3);
            }
        break;
    case O_MUL:
        for (unsigned k = o->x; k < n; k += 2)
            set_elem(&r, k / 2, 2 * w, elem(&a, k, w, o->sgn) * elem(&b, k, w, o->sgn));
        break;
    case O_SUM:
        for (unsigned k = 1; k <= 128 / o->x; k++) {
            const unsigned last = k * (o->x / 32) - 1;
            int64_t v = elem(&b, last, 32, o->sgn);
            for (unsigned i = 0; i < n; i++)
                v += i * w / o->x == k - 1 ? elem(&a, i, w, o->sgn) : 0;
            set_elem(&r, last, 32, limit(v, 32, o->sgn, sat));
        }
        break;
    case O_MSUM:
        for (unsigned k = 0; k < 4; k++) {
            int64_t v = elem(&c, k, 32, o->sgn);
            for (unsigned i = 0; i < n; i++)   /* a byte of vB is never signed */
                v += i * w / 32 == k ? elem(&a, i, w, o->sgn) * elem(&b, i, w, o->sgn && w == 16) : 0;
            set_elem(&r, k, 32, o->x ? limit(v, 32, o->sgn, sat) : v);
        }
        break;
    case O_HADD:
        for (unsigned k = 0; k < 8; k++) {
            const int64_t p = elem(&a, k, 16, true) * elem(&b, k, 16, true) + o->x;
            const int64_t high = (p - (p % 32768 + 32768) % 32768) / 32768;   /* rounded down */
            set_elem(&r, k, 16, limit(high + elem(&c, k, 16, true), 16, true, sat));
        }
        break;
    default:   /* O_LADD */
        for (unsigned k = 0; k < 8; k++)
            set_elem(&r, k, 16, elem(&a, k, 16, false) * elem(&b, k, 16, false) + elem(&c, k, 16, false));
        break;
    }
    return r;
}

/* ---- the floating point's model: values, on the host's unit in round to nearest ---- */

#define F_SIGN 0x80000000u
#define F_INF  0x7F800000u
#define F_DNAN 0x7FC00000u

static float to_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t of_f(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* What a NaN's class says; the host's comparisons are not asked. */
static bool f_nan(uint32_t u) { return (u & F_INF) == F_INF && (u & 0x007FFFFFu); }

/* A result that is no operand's NaN: the default NaN for the host's, a zero of its sign when
 * it is less than 2^-126 before rounding (`tiny`) and NJ is set. */
static uint32_t f_result(float r, bool tiny, bool nj)
{
    if (isnan(r))
        return F_DNAN;
    return tiny && nj ? of_f(r) & F_SIGN : of_f(r);
}

/* x * y + z on the host, one rounding. The product is exact in binary64 and `s` and `rest`
 * together are the exact sum (Knuth's two-sum), which says whether it is tiny. */
static float f_fused(float x, float y, float z, bool *tiny)
{
    const float r = fmaf(x, y, z);
    if (!isfinite(r)) {
        *tiny = false;
        return r;
    }
    const volatile double p = (double)x * y, b = z, s = p + b, b1 = s - p, p1 = s - b1, db = b - b1, dp = p - p1;
    const double rest = dp + db, least = 0x1p-126, m = fabs(s);
    *tiny = s != 0 && (m < least || (m == least && rest != 0 && (rest < 0) != (s < 0)));
    return r;
}

/* One element. `scale` is a conversion's. */
static uint32_t float_elem(const struct op *o, unsigned scale, uint32_t a, uint32_t b, uint32_t c, bool nj, bool *sat)
{
    const bool two = o->kind <= O_FBOUNDS, three = o->kind == O_FMADD || o->kind == O_FNMSUB;
    const double pow = (double)(UINT64_C(1) << scale);
    if (o->kind == O_FROMINT)
        return of_f((float)((o->sgn ? (double)(int32_t)b : (double)b) / pow));
    /* NaNs: vA's first, then vB's, then vC's */
    const uint32_t nan = two && f_nan(a) ? a : f_nan(b) ? b : three && f_nan(c) ? c : 0;
    if (nan) {
        switch (o->kind) {
        case O_FEQ: case O_FGE: case O_FGT: case O_TOINT: return 0;
        case O_FBOUNDS: return 0xC0000000u;
        default: return nan | 0x00400000u;
        }
    }
    if (nj) {   /* a denormal operand is a zero */
        a = a & F_INF ? a : a & F_SIGN;
        b = b & F_INF ? b : b & F_SIGN;
        c = c & F_INF ? c : c & F_SIGN;
    }
    const float x = to_f(a), y = to_f(b), z = to_f(c);
    volatile float r;
    bool tiny = false;
    switch (o->kind) {
    /* a sum below 2^-126 is a multiple of 2^-149, so exact: tiny before rounding is after it */
    case O_FADD: r = x + y; return f_result(r, fabsf(r) < 0x1p-126f, nj);
    case O_FSUB: r = x - y; return f_result(r, fabsf(r) < 0x1p-126f, nj);
    case O_FMADD: r = f_fused(x, z, y, &tiny); return f_result(r, tiny, nj);
    case O_FNMSUB: r = -f_fused(x, z, -y, &tiny); return f_result(r, tiny, nj);
    case O_FMAX: return x > y ? a : x < y ? b : a == F_SIGN ? b : a;   /* equal: +0 if either is */
    case O_FMIN: return x < y ? a : x > y ? b : a == F_SIGN ? a : b;
    case O_FEQ: return x == y ? ~0u : 0;
    case O_FGE: return x >= y ? ~0u : 0;
    case O_FGT: return x > y ? ~0u : 0;
    case O_FBOUNDS: return (x <= y ? 0 : 0x80000000u) + (x >= -y ? 0 : 0x40000000u);
    case O_FROUND: return of_f(o->x == 'n' ? rintf(y) : o->x == 'z' ? truncf(y) : o->x == 'p' ? ceilf(y) : floorf(y));
    case O_TOINT: {
        const double v = trunc((double)y * pow), min = o->sgn ? -0x1p31 : 0, max = o->sgn ? 0x1p31 - 1 : 0x1p32 - 1;
        *sat = *sat || v < min || v > max;
        return (uint32_t)(int64_t)(v < min ? min : v > max ? max : v);
    }
    case O_FRECIP: r = 1.0f / y; return f_result(r, fabsf(y) > 0x1p126f && isfinite(y), nj);
    case O_FRSQRT: r = sqrtf(y); r = 1.0f / r; return f_result(r, false, nj);
    /* binary64's 2^x and log2, whose errors are too small to reach a tie of binary32 */
    case O_FEXP: r = (float)exp2((double)y); return f_result(r, y < -126 && isfinite(y), nj);
    default: r = (float)log2((double)y); return f_result(r, false, nj);
    }
}

static vec float_model(const struct op *o, uint32_t insn, vec a, vec b, vec c, uint32_t *vscr, unsigned *cr6)
{
    vec r;
    bool sat = false, all_ones = true, all_zeros = true;
    for (unsigned k = 0; k < 4; k++) {
        const uint32_t e = float_elem(o, insn >> 16 & 31, (uint32_t)elem(&a, k, 32, false), (uint32_t)elem(&b, k, 32, false),
                                      (uint32_t)elem(&c, k, 32, false), *vscr >> 16 & 1, &sat);
        set_elem(&r, k, 32, e);
        all_ones = all_ones && e == ~0u;
        all_zeros = all_zeros && e == 0;
    }
    *vscr |= sat;
    if (op_float_compares(o) && (insn & VXR_RC))   /* vcmpbfp.: only "all within bounds" */
        *cr6 = (o->kind != O_FBOUNDS && all_ones ? 8u : 0) + (all_zeros ? 2u : 0);
    return r;
}

/* The result; *vscr gets SAT, *cr6 a record form's field (LT GT EQ SO). */
static vec op_model(const struct op *o, uint32_t insn, vec a, vec b, vec c, uint32_t *vscr, unsigned *cr6)
{
    vec r = { { 0 } };
    if (op_float(o))
        return float_model(o, insn, a, b, c, vscr, cr6);
    if (o->kind >= O_PERM) {
        bool any = false;
        r = wide_model(o, insn, a, b, c, &any);
        *vscr |= any;
        return r;
    }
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
    const uint32_t st = MSR_ME | MSR_EE | MSR_FP | user_pr();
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
        sysw(m, SR_MSR, MSR_ME | (k & 1 ? user_pr() : 0));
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

    /* the sum wraps at 32 bits, but not in 64-bit mode */
    const uint64_t sum = wide && !narrow ? HIGH + 0x30000 : 0x30000;
    fill(m, 0x30000, 16);
    if (wide)
        for (unsigned k = 0; k < 16; k++)
            put8(m, HIGH + 0x30000 + k, (uint8_t)~pattern(0x30000 + k));
    set_gpr(m, 4, 0xFFFFFFF0u);
    set_gpr(m, 5, 0x30013u);
    exec1(m, X(LVX, 9, 4, 5));
    for (unsigned k = 0; k < 16; k++)
        EQ64(get_vr(m, 9).b[k], mem8(m, sum + k), "the sum's width: lvx");
    for (unsigned k = 0; k < 4; k++) {
        static const struct { unsigned xo, size; } st[] = { { STVX, 16 }, { STVEBX, 1 }, { STVEHX, 2 }, { STVEWX, 4 } };
        set_vr(m, 9, words(0x01020304u * (k + 1), ~0x01020304u, 0x55AA00FFu - k, k));
        exec1(m, X(st[k].xo, 9, 4, 5));
        const unsigned al = 3 & ~(st[k].size - 1);
        for (unsigned i = al; i < al + st[k].size; i++)
            EQ64(mem8(m, sum + i), get_vr(m, 9).b[i], "the sum's width: a store");
    }
    tm_free(m);
}

/* Data translation on: 0x40000-0x5FFFF through a BAT (ppc64: the page table) to 0x80000,
 * read/write, and 0xA0000-0xBFFFF read only; nothing maps 0x60000. */
static void map_for_faults(uam_machine *m)
{
    if (wide) {
        unmap64(m);
        map64(m, 0x40000, 32, 0x80000, 2);
        map64(m, 0xA0000, 32, 0xA0000, 3);
        return;
    }
    sysw(m, 536, 0x00040000u | 0x3u);
    sysw(m, 537, 0x00080000u | 0x2u);
    sysw(m, 538, 0x000A0000u | 0x3u);
    sysw(m, 539, 0x000A0000u | 0x1u);
}

static void test_faults(bool jit)
{
    uam_machine *m = vec_machine(jit);
    map_for_faults(m);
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
    sysw(m, SR_MSR, MSR_ME | user_pr());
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

#define OFF_CR(f) ((wide ? 280u : 144u) + (f))
static uint32_t MFCR(unsigned rd) { return 0x7C000026u | rd << 21; }
static uint32_t MTCRF(unsigned mask, unsigned rs) { return 0x7C000120u | rs << 21 | mask << 12; }

/* The program exec() put at `at`, once more. */
static void again(uam_machine *m, uint32_t at, unsigned n)
{
    cpu0(m)->pc = at;
    uam_machine_run(m, n + 2);
}

static vec rnd_vec(void)   /* the draws in order, on every host */
{
    const uint32_t a = rnd(), b = rnd(), c = rnd(), d = rnd();
    return words(a, b, c, d);
}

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
        if (ops[k].w == w && op_in_lanes(&ops[k]) && !op_records(&ops[k])) {
            CHECK(n < 30, "registers for the results");
            sel[n] = &ops[k];
            code[n] = enc(&ops[k], 2 + n, 0, 1, 0);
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
            eqv(m, 2 + k, op_model(sel[k], code[k], a, b, b, &vscr, &cr6), sel[k]->name, round);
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
            eqv(m, 2, op_model(o, o->insn, a, b, b, &vscr, &cr6), o->name, p);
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
            eqv(m, 2, op_model(o, o->insn, x, y, y, &vscr, &cr6), o->name, c);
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

/* ---- permutes, packs, multiplies, sums ------------------------------------------------ */

/* An operand for elements of w bits: random, or at the edges of their ranges, or one such
 * element alone among zeros. */
static vec wide_operand(unsigned w, unsigned how)
{
    int64_t e[32];
    const unsigned ne = edges(w, e), n = 128 / w, one = rnd() % n;
    vec v = how == 0 ? rnd_vec() : words(0, 0, 0, 0);
    for (unsigned k = 0; k < n && how; k++)
        if (how == 1 || k == one)
            set_elem(&v, k, w, e[rnd() % ne]);
    return v;
}

static void test_wide(bool jit)
{
    uam_machine *m = vec_machine(jit);
    for (unsigned k = 0; k < N_OPS && n_failed <= 20; k++) {
        const struct op *o = &ops[k];
        if (o->kind < O_PERM || op_float(o))
            continue;
        const uint32_t at = exec1(m, o->insn);
        const unsigned wb = o->kind == O_SUM ? 32 : o->w;
        unsigned n_sat = 0, n_not = 0;
        for (unsigned p = 0; p < 3000 && n_failed <= 20; p++) {
            const vec a = wide_operand(o->w, p % 3), b = wide_operand(wb, p / 3 % 3);
            const vec c = wide_operand(o->kind == O_MSUM ? 32 : o->w, p / 9 % 3);
            const uint32_t nj = p & 1 ? 0x10000u : 0;
            uint32_t vscr = nj;
            unsigned cr6 = 0;
            set_vr(m, 1, a);
            set_vr(m, 3, b);
            set_vr(m, 4, c);
            uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, nj);
            uam_cpu_reg_write(cpu0(m), OFF_CR(6), 8, 5);
            again(m, at, 1);
            eqv(m, 2, op_model(o, o->insn, a, b, c, &vscr, &cr6), o->name, p);
            EQ64(uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), vscr, o->name);
            EQ64(uam_cpu_reg_read(cpu0(m), OFF_CR(6), 8), 5, "CR6: none of these");
            n_sat += vscr & 1;
            n_not += !(vscr & 1);
        }
        const bool saturates = o->kind == O_PACK || o->kind == O_SUM || o->kind == O_HADD || (o->kind == O_MSUM && o->x);
        CHECK(n_not > 20 && (saturates ? n_sat > 100 : n_sat == 0), "%s: saturated %u times, not %u", o->name, n_sat, n_not);
        uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, 1);   /* sticky */
        for (unsigned v = 1; v < 5; v++)
            set_vr(m, v, words(0, 0, 0, 0));
        again(m, at, 1);
        EQ64(uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), 1, "SAT is sticky");
    }

    /* every immediate, those with ignored bits set too (vsldoi has no more than its count) */
    const vec a = words(0x00010203u, 0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu);
    const vec b = words(0x10111213u, 0x14151617u, 0x18191A1Bu, 0x1C1D1E1Fu);
    set_vr(m, 1, a);
    set_vr(m, 3, b);
    for (unsigned n = 0; n < 32; n++) {
        vec w;
        if (n < 16) {
            for (unsigned i = 0; i < 16; i++)
                w.b[i] = (uint8_t)(n + i);
            exec1(m, 0x1041182Cu | n << 6);
            eqv(m, 2, w, "vsldoi", n);
        }
        memset(&w, (int)(0x10 + n % 16), 16);
        exec1(m, VX(524, 2, n, 3));
        eqv(m, 2, w, "vspltb", n);
        const uint32_t h = 0x1011u + 0x0202u * (n % 8), x = 0x10111213u + 0x04040404u * (n % 4);
        exec1(m, VX(588, 2, n, 3));
        eqv(m, 2, words(h * 0x10001u, h * 0x10001u, h * 0x10001u, h * 0x10001u), "vsplth", n);
        exec1(m, VX(652, 2, n, 3));
        eqv(m, 2, words(x, x, x, x), "vspltw", n);
    }

    /* vperm: every index value in every place; bits 0 to 2 of it do not count */
    for (unsigned n = 0; n < 256; n++) {
        vec c, w;
        for (unsigned i = 0; i < 16; i++) {
            c.b[i] = (uint8_t)(n + 17 * i);
            w.b[i] = c.b[i] & 31;
        }
        set_vr(m, 4, c);
        exec1(m, 0x1041192Bu);
        eqv(m, 2, w, "vperm", n);
    }

    /* the pixel formats, one bit at a time: field by field as the PEM's text has it */
    for (unsigned n = 0; n < 32; n++) {
        const uint32_t p = 0x80000000u >> n;   /* bit n */
        const uint32_t h = n == 7 ? 0x8000u : n >= 8 && n <= 12 ? 0x4000u >> (n - 8)
                         : n >= 16 && n <= 20 ? 0x0200u >> (n - 16) : n >= 24 && n <= 28 ? 0x0010u >> (n - 24) : 0;
        set_vr(m, 1, words(p, 0, 0, p));
        set_vr(m, 3, words(0, p, 0, 0));
        exec1(m, 0x10411B0Eu);
        eqv(m, 2, words(h << 16, h, h, 0), "vpkpx", n);
    }
    for (unsigned n = 0; n < 16; n++) {
        const uint32_t h = 0x8000u >> n;
        const uint32_t p = n == 0 ? 0xFF000000u : n <= 5 ? 0x00100000u >> (n - 1) : n <= 10 ? 0x00001000u >> (n - 6)
                                                                                 : 0x00000010u >> (n - 11);
        set_vr(m, 3, words(h << 16, h, h, h << 16));
        exec1(m, 0x10401B4Eu);
        eqv(m, 2, words(p, 0, 0, p), "vupkhpx", n);
        exec1(m, 0x10401BCEu);
        eqv(m, 2, words(0, p, p, 0), "vupklpx", n);
    }
    tm_free(m);
}

/* Results written out: where elements and sums land, the edges of saturation and rounding,
 * and that a sum may leave the range on the way without saturating. */
static void test_wide_written_out(bool jit)
{
    static const struct { const char *name; uint32_t a[4], b[4], c[4], r[4]; bool sat; } t[] = {
        /* the PEM's example of vperm (figure 6-85) */
        { "vperm", { 0x00010203u, 0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu }, { 0x10111213u, 0x14151617u, 0x18191A1Bu, 0x1C1D1E1Fu },
          { 0x01141810u, 0x1615191Au, 0x1C1C1C13u, 0x081D1B0Eu }, { 0x01141810u, 0x1615191Au, 0x1C1C1C13u, 0x081D1B0Eu }, false },
        { "vmrghb", { 0x00010203u, 0x04050607u, 0, 0 }, { 0x10111213u, 0x14151617u, 0, 0 }, { 0 },
          { 0x00100111u, 0x02120313u, 0x04140515u, 0x06160717u }, false },
        { "vmrglh", { 0, 0, 0x00010002u, 0x00030004u }, { 0, 0, 0x80018002u, 0x80038004u }, { 0 },
          { 0x00018001u, 0x00028002u, 0x00038003u, 0x00048004u }, false },
        { "vmrghw", { 1, 2, 3, 4 }, { 5, 6, 7, 8 }, { 0 }, { 1, 5, 2, 6 }, false },
        { "vmrglw", { 1, 2, 3, 4 }, { 5, 6, 7, 8 }, { 0 }, { 3, 7, 4, 8 }, false },
        { "vpkuhum", { 0x01020304u, 0x05060708u, 0x090A0B0Cu, 0x0D0E0F10u }, { 0x11121314u, 0x15161718u, 0x191A1B1Cu, 0x1D1E1F20u },
          { 0 }, { 0x02040608u, 0x0A0C0E10u, 0x12141618u, 0x1A1C1E20u }, false },
        { "vpkuwum", { 0x00010002u, 0x00030004u, 0x00050006u, 0x00070008u }, { 0x0009000Au, 0x000B000Cu, 0x000D000Eu, 0x000F0010u },
          { 0 }, { 0x00020004u, 0x00060008u, 0x000A000Cu, 0x000E0010u }, false },
        { "vpkuhus", { 0x00FF0000u, 0, 0, 0 }, { 0, 0, 0, 0x000000FFu }, { 0 }, { 0xFF000000u, 0, 0, 0x000000FFu }, false },
        { "vpkuhus", { 0x0100FFFFu, 0, 0, 0 }, { 0 }, { 0 }, { 0xFFFF0000u, 0, 0, 0 }, true },
        { "vpkshus", { 0xFFFF00FFu, 0, 0, 0 }, { 0 }, { 0 }, { 0x00FF0000u, 0, 0, 0 }, true },
        { "vpkshus", { 0x01007FFFu, 0, 0, 0 }, { 0 }, { 0 }, { 0xFFFF0000u, 0, 0, 0 }, true },
        { "vpkshss", { 0x007FFF80u, 0, 0, 0 }, { 0 }, { 0 }, { 0x7F800000u, 0, 0, 0 }, false },
        { "vpkshss", { 0x0080FF7Fu, 0, 0, 0 }, { 0 }, { 0 }, { 0x7F800000u, 0, 0, 0 }, true },
        { "vpkswss", { 0x00007FFFu, 0xFFFF8000u, 0, 0 }, { 0, 0, 0, 0xFFFFFFFFu }, { 0 }, { 0x7FFF8000u, 0, 0, 0x0000FFFFu }, false },
        { "vpkswss", { 0x00008000u, 0xFFFF7FFFu, 0, 0 }, { 0 }, { 0 }, { 0x7FFF8000u, 0, 0, 0 }, true },
        { "vpkswus", { 0x0000FFFFu, 0, 0, 0 }, { 0 }, { 0 }, { 0xFFFF0000u, 0, 0, 0 }, false },
        { "vpkswus", { 0x00010000u, 0x80000000u, 0, 0 }, { 0 }, { 0 }, { 0xFFFF0000u, 0, 0, 0 }, true },
        { "vpkuwus", { 0x80000000u, 0x0000FFFFu, 0, 0 }, { 0 }, { 0 }, { 0xFFFFFFFFu, 0, 0, 0 }, true },
        { "vupkhsb", { 0 }, { 0x807F00FFu, 0x01020304u, 0x55555555u, 0x55555555u }, { 0 }, { 0xFF80007Fu, 0x0000FFFFu, 0x00010002u, 0x00030004u }, false },
        { "vupklsh", { 0 }, { 0x55555555u, 0x55555555u, 0x80007FFFu, 0xFFFF0001u }, { 0 }, { 0xFFFF8000u, 0x00007FFFu, 0xFFFFFFFFu, 1 }, false },
        { "vmuleub", { 0xFF010203u, 0, 0, 0 }, { 0xFF010203u, 0, 0, 0 }, { 0 }, { 0xFE010004u, 0, 0, 0 }, false },
        { "vmulosb", { 0x00800080u, 0, 0, 0 }, { 0x0080007Fu, 0, 0, 0 }, { 0 }, { 0x4000C080u, 0, 0, 0 }, false },
        { "vmulesh", { 0x80000001u, 0, 0, 0 }, { 0x80000001u, 0, 0, 0 }, { 0 }, { 0x40000000u, 0, 0, 0 }, false },
        { "vmulouh", { 0x0001FFFFu, 0, 0, 0 }, { 0x0001FFFFu, 0, 0, 0 }, { 0 }, { 0xFFFE0001u, 0, 0, 0 }, false },
        /* -128 * 255 four times: vA's bytes signed, vB's not */
        { "vmsummbm", { 0x80808080u, 0, 0, 0 }, { 0xFFFFFFFFu, 0, 0, 0 }, { 1, 2, 3, 4 }, { 0xFFFE0201u, 2, 3, 4 }, false },
        { "vmsumubm", { 0xFFFFFFFFu, 0, 0, 0 }, { 0xFFFFFFFFu, 0, 0, 0 }, { 0xFFFFFFFFu, 0, 0, 0 }, { 0x0003F803u, 0, 0, 0 }, false },
        { "vmsumuhs", { 0xFFFFFFFFu, 0x00010000u, 0, 0 }, { 0xFFFFFFFFu, 0x00010000u, 0, 0 }, { 0, 0xFFFFFFFEu, 0, 0 }, { 0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0 }, true },
        { "vmsumshs", { 0x80008000u, 0, 0, 0 }, { 0x80008000u, 0, 0, 0 }, { 0 }, { 0x7FFFFFFFu, 0, 0, 0 }, true },
        { "vmsumshm", { 0x80008000u, 0, 0, 0 }, { 0x80008000u, 0, 0, 0 }, { 0 }, { 0x80000000u, 0, 0, 0 }, false },
        /* vC + 1 leaves the range, and the second product, -1, brings it back */
        { "vmsumshs", { 0x00010001u, 0, 0, 0 }, { 0x0001FFFFu, 0, 0, 0 }, { 0x7FFFFFFFu, 0, 0, 0 }, { 0x7FFFFFFFu, 0, 0, 0 }, false },
        { "vsumsws", { 0x7FFFFFFFu, 1, 0x80000000u, 5 }, { 9, 9, 9, 0xFFFFFFFFu }, { 0 }, { 0, 0, 0, 4 }, false },
        { "vsumsws", { 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu }, { 0, 0, 0, 0x7FFFFFFFu }, { 0 }, { 0, 0, 0, 0x7FFFFFFFu }, true },
        { "vsumsws", { 0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u }, { 0, 0, 0, 0x80000000u }, { 0 }, { 0, 0, 0, 0x80000000u }, true },
        { "vsum2sws", { 1, 2, 3, 4 }, { 100, 10, 100, 20 }, { 0 }, { 0, 13, 0, 27 }, false },
        { "vsum2sws", { 0x80000000u, 0xFFFFFFFFu, 0, 0 }, { 0, 1, 0, 0 }, { 0 }, { 0, 0x80000000u, 0, 0 }, false },
        { "vsum2sws", { 0x80000000u, 0xFFFFFFFFu, 0, 0 }, { 0, 0, 0, 0 }, { 0 }, { 0, 0x80000000u, 0, 0 }, true },
        { "vsum4ubs", { 0xFFFFFFFFu, 0x01020304u, 0, 0 }, { 0xFFFFFC03u, 5, 6, 7 }, { 0 }, { 0xFFFFFFFFu, 15, 6, 7 }, false },
        { "vsum4ubs", { 0xFFFFFFFFu, 0, 0, 0 }, { 0xFFFFFC04u, 0, 0, 0 }, { 0 }, { 0xFFFFFFFFu, 0, 0, 0 }, true },
        { "vsum4sbs", { 0x80808080u, 0x7F7F7F7Fu, 0, 0 }, { 0x80000200u, 0x7FFFFE03u, 0, 0 }, { 0 }, { 0x80000000u, 0x7FFFFFFFu, 0, 0 }, false },
        { "vsum4shs", { 0x7FFF8000u, 0x80008000u, 0, 0 }, { 1, 0x8000FFFFu, 0, 0 }, { 0 }, { 0, 0x80000000u, 0, 0 }, true },
        /* -1 * -1: 1.0 does not fit, unless vC takes from it */
        { "vmhaddshs", { 0x80008000u, 0, 0, 0 }, { 0x80008000u, 0, 0, 0 }, { 0x0000FFFFu, 0, 0, 0 }, { 0x7FFF7FFFu, 0, 0, 0 }, true },
        { "vmhaddshs", { 0x80000000u, 0, 0, 0 }, { 0x80000000u, 0, 0, 0 }, { 0xFFFF0000u, 0, 0, 0 }, { 0x7FFF0000u, 0, 0, 0 }, false },
        { "vmhaddshs", { 0x80000001u, 0, 0, 0 }, { 0x7FFFFFFFu, 0, 0, 0 }, { 0xFFFF0000u, 0, 0, 0 }, { 0x8000FFFFu, 0, 0, 0 }, false },
        { "vmhraddshs", { 0x00010001u, 0x0001FFFFu, 0, 0 }, { 0x3FFF4000u, 0xC0004001u, 0, 0 }, { 0 }, { 0x00000001u, 0x0000FFFFu, 0, 0 }, false },
        { "vmladduhm", { 0xFFFF0100u, 0, 0, 0 }, { 0xFFFF0100u, 0, 0, 0 }, { 0x00020003u, 0, 0, 0 }, { 0x00030003u, 0, 0, 0 }, false },
    };
    uam_machine *m = vec_machine(jit);
    for (unsigned k = 0; k < UAM_ARRAY_LEN(t); k++) {
        const struct op *o = ops;
        while (o < ops + N_OPS && strcmp(o->name, t[k].name))
            o++;
        CHECK(o < ops + N_OPS, "%s is in the table", t[k].name);
        if (o == ops + N_OPS)
            continue;
        set_vr(m, 1, words(t[k].a[0], t[k].a[1], t[k].a[2], t[k].a[3]));
        set_vr(m, 3, words(t[k].b[0], t[k].b[1], t[k].b[2], t[k].b[3]));
        set_vr(m, 4, words(t[k].c[0], t[k].c[1], t[k].c[2], t[k].c[3]));
        uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, 0);
        exec1(m, o->insn);
        eqv(m, 2, words(t[k].r[0], t[k].r[1], t[k].r[2], t[k].r[3]), t[k].name, k);
        EQ64(uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), t[k].sat, t[k].name);
    }
    tm_free(m);
}

/* ---- floating point ------------------------------------------------------------------ */

/* Where the rules change. */
static const uint32_t f_edges[] = {
    0x00000000u, 0x00000001u, 0x00000003u, 0x00400000u, 0x007FFFFFu,   /* 0, denormals */
    0x00800000u, 0x00800001u, 0x01000000u, 0x0C000000u,                /* 2^-126 .., 2^-103 */
    0x1F800000u, 0x207FFFFFu, 0x33000000u, 0x33800000u, 0x34000000u,   /* 2^-64, below 2^-62, 2^-25 .. 2^-23 */
    0x3EFFFFFFu, 0x3F000000u, 0x3F000001u, 0x3F7FFFFFu, 0x3F800000u,   /* about 0.5 and 1 */
    0x3F800001u, 0x3FC00000u, 0x40200000u, 0x40490FDBu,                /* 1.5, 2.5, pi */
    0x4AFFFFFFu, 0x4B000001u, 0x4B800000u, 0x4EFFFFFFu, 0x4F000000u,   /* 2^23 - 0.5 .. 2^24, 2^31 */
    0x4F7FFFFFu, 0x4F800000u, 0x7E800000u, 0x7E800001u, 0x7F000000u,   /* 2^32, 2^126, 2^127 */
    0x7F7FFFFFu, 0x7F800000u, 0x7F800001u, 0x7FA12345u, 0x7FC00000u,   /* the greatest, infinity, NaNs */
    0x7FD54321u, 0x7FFFFFFFu,
};
#define N_FE (2 * UAM_ARRAY_LEN(f_edges))
static uint32_t f_edge(unsigned n) { return f_edges[n / 2] | (n & 1 ? F_SIGN : 0); }

/* how 0: any bits; 1: edges; 2: exponents near one another, so that sums cancel and round;
 * 3: near the ends of the normal range. */
static vec float_operand(unsigned how)
{
    vec v;
    for (unsigned k = 0; k < 4; k++) {
        const uint32_t r = rnd(), e = rnd() >> 8;
        set_elem(&v, k, 32, how == 0 ? r : how == 1 ? f_edge(r % N_FE)
                            : how == 2 ? (r & 0x807FFFFFu) | (112 + e % 32) << 23
                                       : (r & 0x807FFFFFu) | (r >> 24 & 1 ? 248 + e % 7 : e % 7) << 23);
    }
    return v;
}

/* Of every result, VSCR and CR6 of test_float. */
#define F_DIGEST UINT64_C(0x16C7AB64C97FFAD3)
static uint64_t f_digest;
static void f_run(uam_machine *m, const struct op *o, uint32_t insn, uint32_t at, vec a, vec b, vec c, bool nj, unsigned arg)
{
    const uint32_t before = nj ? 0x10000u : 0;
    uint32_t vscr = before;
    unsigned cr6 = 5;
    set_vr(m, 1, a);
    set_vr(m, 3, b);
    set_vr(m, 4, c);
    uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, before);
    uam_cpu_reg_write(cpu0(m), OFF_CR(6), 8, 5);
    again(m, at, 1);
    const vec want = op_model(o, insn, a, b, c, &vscr, &cr6), got = get_vr(m, 2);
    if (memcmp(&got, &want, 16))   /* say with what */
        CHECK(false, "%s, NJ = %d: of %08x %08x %08x %08x, %08x %08x %08x %08x, %08x %08x %08x %08x", o->name, nj,
              (unsigned)elem(&a, 0, 32, false), (unsigned)elem(&a, 1, 32, false), (unsigned)elem(&a, 2, 32, false),
              (unsigned)elem(&a, 3, 32, false), (unsigned)elem(&b, 0, 32, false), (unsigned)elem(&b, 1, 32, false),
              (unsigned)elem(&b, 2, 32, false), (unsigned)elem(&b, 3, 32, false), (unsigned)elem(&c, 0, 32, false),
              (unsigned)elem(&c, 1, 32, false), (unsigned)elem(&c, 2, 32, false), (unsigned)elem(&c, 3, 32, false));
    eqv(m, 2, want, o->name, arg);
    const uint32_t v = (uint32_t)uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), f = (uint32_t)uam_cpu_reg_read(cpu0(m), OFF_CR(6), 8);
    EQ64(v, vscr, o->name);
    EQ64(f, cr6, o->name);
    for (unsigned k = 0; k < 16; k++)
        f_digest = (f_digest ^ got.b[k]) * UINT64_C(0x100000001B3);
    f_digest = (f_digest ^ v ^ f) * UINT64_C(0x100000001B3);
}

#define OFF_FPSCR (wide ? 272u : 136u)
static void test_float(bool jit)
{
    uam_machine *m = vec_machine(jit);
    /* toward minus infinity, every exception enabled, the non-IEEE mode, some already raised:
     * none of it matters, and none of it changes */
    const uint32_t fpscr = 0x9A0120FFu;
    uam_cpu_reg_write(cpu0(m), OFF_FPSCR, 32, fpscr);
    f_digest = UINT64_C(0xCBF29CE484222325);
    rng = 0x123456789ABCDEFull;
    for (unsigned k = 0; k < N_OPS && n_failed <= 20; k++) {
        const struct op *o = &ops[k];
        if (!op_float(o))
            continue;
        const bool two = o->kind <= O_FBOUNDS, three = op_has_c(o);
        const unsigned cases = three ? N_FE * N_FE * N_FE : two ? N_FE * N_FE : N_FE;
        for (unsigned nj = 0; nj < 2; nj++) {
            for (unsigned u = 0; u < (op_scaled(o) ? 32u : 1u); u++) {
                const uint32_t insn = op_scaled(o) ? enc(o, 2, u, 3, 0) : o->insn, at = exec1(m, insn);
                vec a = rnd_vec(), b = rnd_vec(), c = rnd_vec();
                for (unsigned p = 0; p < cases && n_failed <= 20; p += 4) {
                    for (unsigned i = 0; i < 4; i++) {
                        const unsigned q = (p + i) % cases;
                        set_elem(&b, i, 32, f_edge(q % N_FE));
                        if (two)
                            set_elem(&a, i, 32, f_edge(q / N_FE % N_FE));
                        if (three)
                            set_elem(&c, i, 32, f_edge(q / N_FE / N_FE));
                    }
                    f_run(m, o, insn, at, a, b, c, nj, p);
                }
                if (o->kind == O_TOINT)   /* about +-2^31 / 2^u and +-2^32 / 2^u, and 1 / 2^u */
                    for (unsigned p = 0; p < 6; p++) {
                        const uint32_t one = 0x3F800000u - (u << 23) + (p % 3 == 0 ? 31u << 23 : p % 3 == 1 ? 32u << 23 : 0);
                        const uint32_t e = one | (p < 3 ? 0 : F_SIGN);
                        f_run(m, o, insn, at, a, words(e - 1, e, e + 1, e + 2), c, nj, p);
                    }
                for (unsigned p = 0; p < (op_scaled(o) ? 60u : 2000u) && n_failed <= 20; p++) {
                    a = float_operand(p % 4);
                    b = float_operand(p % 3 ? p % 4 : 3 - p % 4);
                    c = float_operand(p / 4 % 4);
                    f_run(m, o, insn, at, a, b, c, nj, p);
                }
            }
        }
    }
    EQ64(uam_cpu_reg_read(cpu0(m), OFF_FPSCR, 32), fpscr, "the FPSCR is as it was");
    CHECK(!cpu0(m)->fp.acc && !cpu0(m)->fp.last && !cpu0(m)->fp.res, "and nothing waits to be folded into it");
    /* the same on every host */
    EQ64(f_digest, F_DIGEST, "digest of the floating-point results");
    tm_free(m);
}

/* What the manual says in words and tables, the values worked out by hand. */
static void test_float_written_out(bool jit)
{
    enum { ANY = 2 };   /* with NJ = 0 and with 1 */
    static const struct { const char *name; uint32_t nj, a, b, c, r; } t[] = {
        /* rounding: a tie goes to the even neighbour; the greatest number and half its last place */
        { "vaddfp", ANY, 0x3F800000u, 0x33800000u, 0, 0x3F800000u }, { "vaddfp", ANY, 0x3F800001u, 0x33800000u, 0, 0x3F800002u },
        { "vaddfp", ANY, 0x7F7FFFFFu, 0x73000000u, 0, 0x7F800000u }, { "vaddfp", ANY, 0x7F7FFFFFu, 0x72FFFFFFu, 0, 0x7F7FFFFFu },
        { "vaddfp", ANY, 0x80000000u, 0x80000000u, 0, 0x80000000u }, { "vaddfp", ANY, 0x3F800000u, 0xBF800000u, 0, 0x00000000u },
        /* gradual underflow, and none (3.2.1.2) */
        { "vaddfp", 0, 0x00000001u, 0x00000001u, 0, 0x00000002u }, { "vaddfp", 1, 0x00000001u, 0x00000001u, 0, 0x00000000u },
        { "vsubfp", 0, 0x00800000u, 0x00800001u, 0, 0x80000001u }, { "vsubfp", 1, 0x00800000u, 0x00800001u, 0, 0x80000000u },
        { "vaddfp", 1, 0x80000001u, 0x80000001u, 0, 0x80000000u }, { "vsubfp", 1, 0x3F800000u, 0x007FFFFFu, 0, 0x3F800000u },
        /* invalid operations (3.2.4.2) */
        { "vaddfp", ANY, 0x7F800000u, 0xFF800000u, 0, 0x7FC00000u }, { "vsubfp", ANY, 0xFF800000u, 0xFF800000u, 0, 0x7FC00000u },
        { "vmaddfp", ANY, 0x7F800000u, 0x3F800000u, 0x80000000u, 0x7FC00000u },
        { "vmaddfp", 1, 0xFF800000u, 0x3F800000u, 0x00000001u, 0x7FC00000u }, /* a zero as it is read */
        { "vmaddfp", 0, 0xFF800000u, 0x3F800000u, 0x00000001u, 0xFF800000u },
        /* NaNs: vA, vB, vC, quieted, the sign kept (3.2.4.1); inf * 0 plus a NaN is that NaN */
        { "vaddfp", ANY, 0xFF812345u, 0x7FC11111u, 0, 0xFFC12345u }, { "vsubfp", ANY, 0x3F800000u, 0x7FA00001u, 0, 0x7FE00001u },
        { "vmaddfp", ANY, 0x7FC00001u, 0x7FC00002u, 0x7FC00003u, 0x7FC00001u },
        { "vmaddfp", ANY, 0x3F800000u, 0x7F800002u, 0x7FC00003u, 0x7FC00002u },
        { "vmaddfp", ANY, 0x3F800000u, 0x3F800000u, 0x7F800003u, 0x7FC00003u },
        { "vmaddfp", ANY, 0x7F800000u, 0x7FC00002u, 0x00000000u, 0x7FC00002u },
        { "vnmsubfp", ANY, 0x3F800000u, 0x7F800002u, 0xFFC00003u, 0x7FC00002u }, /* not negated */
        { "vmaxfp", ANY, 0x7F800000u, 0xFF800007u, 0, 0xFFC00007u }, { "vminfp", ANY, 0x7F800009u, 0xFFC00007u, 0, 0x7FC00009u },
        /* one rounding: (1 + 2^-12)^2 = 1 + 2^-11 + 2^-24, a tie, which 2^-60 decides and which
         * two roundings would lose */
        { "vmaddfp", ANY, 0x3F800800u, 0x21800000u, 0x3F800800u, 0x3F801001u },
        { "vmaddfp", ANY, 0x3F800800u, 0x80000000u, 0x3F800800u, 0x3F801000u },
        { "vmaddfp", ANY, 0x3F800800u, 0xBF801000u, 0x3F800800u, 0x33800000u },   /* 2^-24 is left */
        { "vnmsubfp", ANY, 0x3F800800u, 0x3F801000u, 0x3F800800u, 0xB3800000u },
        { "vnmsubfp", ANY, 0x40000000u, 0x40C00000u, 0x40400000u, 0x80000000u },   /* -(6 - 6) */
        { "vmaddfp", ANY, 0x80000000u, 0x80000000u, 0x3F800000u, 0x80000000u },   /* -0 * 1 + -0 */
        { "vmaddfp", ANY, 0x80000000u, 0x00000000u, 0x3F800000u, 0x00000000u },
        /* 2^-126 (1 - 2^-46): tiny before it is rounded to 2^-126 (3.2.4.6) */
        { "vmaddfp", 0, 0x3F800001u, 0x80000000u, 0x007FFFFFu, 0x00800000u },
        { "vmaddfp", 0, 0x1F800001u, 0x80000000u, 0x207FFFFEu, 0x00800000u },
        { "vmaddfp", 1, 0x1F800001u, 0x80000000u, 0x207FFFFEu, 0x00000000u },
        { "vnmsubfp", 1, 0x1F800001u, 0x80000000u, 0x207FFFFEu, 0x80000000u },
        /* zeros in vmaxfp and vminfp */
        { "vmaxfp", ANY, 0x80000000u, 0x00000000u, 0, 0x00000000u }, { "vmaxfp", ANY, 0x00000000u, 0x80000000u, 0, 0x00000000u },
        { "vmaxfp", ANY, 0x80000000u, 0x80000000u, 0, 0x80000000u }, { "vminfp", ANY, 0x00000000u, 0x80000000u, 0, 0x80000000u },
        { "vminfp", ANY, 0x80000000u, 0x00000000u, 0, 0x80000000u }, { "vminfp", ANY, 0x00000000u, 0x00000000u, 0, 0x00000000u },
        { "vmaxfp", 0, 0x00000005u, 0x80000000u, 0, 0x00000005u }, { "vmaxfp", 1, 0x80000005u, 0x80000000u, 0, 0x80000000u },
        { "vminfp", 1, 0x00000005u, 0x80000005u, 0, 0x80000000u }, { "vmaxfp", 1, 0x00000005u, 0xBF800000u, 0, 0x00000000u },
        /* compares */
        { "vcmpeqfp", ANY, 0x80000000u, 0x00000000u, 0, 0xFFFFFFFFu }, { "vcmpeqfp", ANY, 0x7FC00000u, 0x7FC00000u, 0, 0 },
        { "vcmpeqfp", 0, 0x00000001u, 0x80000001u, 0, 0 }, { "vcmpeqfp", 1, 0x00000001u, 0x80000001u, 0, 0xFFFFFFFFu },
        { "vcmpgtfp", 0, 0x00000001u, 0x00000000u, 0, 0xFFFFFFFFu }, { "vcmpgtfp", 1, 0x00000001u, 0x00000000u, 0, 0 },
        { "vcmpgefp", ANY, 0x3F800000u, 0x3F800000u, 0, 0xFFFFFFFFu }, { "vcmpgefp", ANY, 0x3F800000u, 0x7FC00000u, 0, 0 },
        { "vcmpbfp", ANY, 0x3F800000u, 0x3F800000u, 0, 0 }, { "vcmpbfp", ANY, 0xBF800000u, 0x3F800000u, 0, 0 },
        { "vcmpbfp", ANY, 0x40000000u, 0x3F800000u, 0, 0x80000000u }, { "vcmpbfp", ANY, 0xC0000000u, 0x3F800000u, 0, 0x40000000u },
        { "vcmpbfp", ANY, 0x00000000u, 0xBF800000u, 0, 0xC0000000u }, { "vcmpbfp", ANY, 0x7FC00000u, 0x3F800000u, 0, 0xC0000000u },
        { "vcmpbfp", ANY, 0x3F800000u, 0xFFC00000u, 0, 0xC0000000u }, { "vcmpbfp", ANY, 0x00000000u, 0x80000000u, 0, 0 },
        /* to integers */
        { "vrfin", ANY, 0, 0x3F000000u, 0, 0x00000000u }, { "vrfin", ANY, 0, 0x3FC00000u, 0, 0x40000000u },
        { "vrfin", ANY, 0, 0xC0200000u, 0, 0xC0000000u }, { "vrfin", ANY, 0, 0xBF000000u, 0, 0x80000000u },
        { "vrfiz", ANY, 0, 0xBF7FFFFFu, 0, 0x80000000u }, { "vrfip", ANY, 0, 0xBF7FFFFFu, 0, 0x80000000u },
        { "vrfim", ANY, 0, 0xBF7FFFFFu, 0, 0xBF800000u }, { "vrfip", ANY, 0, 0x3F800001u, 0, 0x40000000u },
        { "vrfin", ANY, 0, 0xFF800000u, 0, 0xFF800000u }, { "vrfim", ANY, 0, 0x7F800001u, 0, 0x7FC00001u },
        { "vrfip", 0, 0, 0x00000001u, 0, 0x3F800000u }, { "vrfip", 1, 0, 0x00000001u, 0, 0x00000000u },
        { "vrfim", 0, 0, 0x80000001u, 0, 0xBF800000u }, { "vrfim", 1, 0, 0x80000001u, 0, 0x80000000u },
        /* the estimates' tables 6-5 to 6-8 */
        { "vrefp", ANY, 0, 0xFF800000u, 0, 0x80000000u }, { "vrefp", ANY, 0, 0x80000000u, 0, 0xFF800000u },
        { "vrefp", ANY, 0, 0x00000000u, 0, 0x7F800000u }, { "vrefp", ANY, 0, 0x7F800000u, 0, 0x00000000u },
        { "vrefp", ANY, 0, 0xFFA00000u, 0, 0xFFE00000u }, { "vrefp", ANY, 0, 0x40400000u, 0, 0x3EAAAAABu },
        { "vrefp", 0, 0, 0x7F000000u, 0, 0x00400000u }, { "vrefp", 1, 0, 0xFF000000u, 0, 0x80000000u },
        { "vrefp", 0, 0, 0x00400000u, 0, 0x7F000000u }, { "vrefp", 0, 0, 0x00200000u, 0, 0x7F800000u },
        { "vrefp", 1, 0, 0x80400000u, 0, 0xFF800000u },
        { "vrsqrtefp", ANY, 0, 0xFF800000u, 0, 0x7FC00000u }, { "vrsqrtefp", ANY, 0, 0xBF800000u, 0, 0x7FC00000u },
        { "vrsqrtefp", ANY, 0, 0x80000000u, 0, 0xFF800000u }, { "vrsqrtefp", ANY, 0, 0x00000000u, 0, 0x7F800000u },
        { "vrsqrtefp", ANY, 0, 0x7F800000u, 0, 0x00000000u }, { "vrsqrtefp", ANY, 0, 0x7F812345u, 0, 0x7FC12345u },
        { "vrsqrtefp", ANY, 0, 0x40800000u, 0, 0x3F000000u }, { "vrsqrtefp", 0, 0, 0x80000001u, 0, 0x7FC00000u },
        { "vrsqrtefp", 1, 0, 0x80000001u, 0, 0xFF800000u }, { "vrsqrtefp", 0, 0, 0x00080000u, 0, 0x60000000u },
        { "vexptefp", ANY, 0, 0xFF800000u, 0, 0x00000000u }, { "vexptefp", ANY, 0, 0x80000000u, 0, 0x3F800000u },
        { "vexptefp", ANY, 0, 0x00000000u, 0, 0x3F800000u }, { "vexptefp", ANY, 0, 0x7F800000u, 0, 0x7F800000u },
        { "vexptefp", ANY, 0, 0xFF812345u, 0, 0xFFC12345u }, { "vexptefp", ANY, 0, 0x3F000000u, 0, 0x3FB504F3u },
        { "vexptefp", ANY, 0, 0xC2FC0000u, 0, 0x00800000u }, { "vexptefp", ANY, 0, 0x42FE0000u, 0, 0x7F000000u },
        { "vexptefp", ANY, 0, 0x43000000u, 0, 0x7F800000u }, { "vexptefp", ANY, 0, 0x7F7FFFFFu, 0, 0x7F800000u },
        { "vexptefp", ANY, 0, 0xFF7FFFFFu, 0, 0x00000000u }, { "vexptefp", 0, 0, 0xC3150000u, 0, 0x00000001u },
        { "vexptefp", 1, 0, 0xC2FE0000u, 0, 0x00000000u }, { "vexptefp", 0, 0, 0xC3160000u, 0, 0x00000000u },
        { "vlogefp", ANY, 0, 0xFF800000u, 0, 0x7FC00000u }, { "vlogefp", ANY, 0, 0xBF800000u, 0, 0x7FC00000u },
        { "vlogefp", ANY, 0, 0x80000000u, 0, 0xFF800000u }, { "vlogefp", ANY, 0, 0x00000000u, 0, 0xFF800000u },
        { "vlogefp", ANY, 0, 0x7F800000u, 0, 0x7F800000u }, { "vlogefp", ANY, 0, 0x7F800001u, 0, 0x7FC00001u },
        { "vlogefp", ANY, 0, 0x3F800000u, 0, 0x00000000u }, { "vlogefp", ANY, 0, 0x41000000u, 0, 0x40400000u },
        { "vlogefp", 0, 0, 0x00000001u, 0, 0xC3150000u }, { "vlogefp", 1, 0, 0x00000001u, 0, 0xFF800000u },
        { "vlogefp", 0, 0, 0x80000001u, 0, 0x7FC00000u }, { "vlogefp", 1, 0, 0x80000001u, 0, 0xFF800000u },
    };
    /* the conversions, with their scale; the last column says whether SAT is set */
    static const struct { const char *name; unsigned scale; uint32_t b, r; bool sat; } u[] = {
        { "vcfux", 0, 0xFFFFFFFFu, 0x4F800000u, false }, { "vcfsx", 0, 0xFFFFFFFFu, 0xBF800000u, false },
        { "vcfux", 31, 0x80000000u, 0x3F800000u, false }, { "vcfsx", 31, 0x80000000u, 0xBF800000u, false },
        { "vcfux", 0, 0x01000001u, 0x4B800000u, false }, { "vcfux", 1, 0x01000003u, 0x4B000002u, false },   /* ties */
        { "vcfux", 7, 0, 0, false }, { "vcfsx", 31, 1, 0x30000000u, false },
        { "vctsxs", 0, 0x4EFFFFFFu, 0x7FFFFF80u, false }, { "vctsxs", 0, 0x4F000000u, 0x7FFFFFFFu, true },
        { "vctsxs", 0, 0xCF000000u, 0x80000000u, false }, { "vctsxs", 0, 0xCF000001u, 0x80000000u, true },
        { "vctsxs", 0, 0xBFC00000u, 0xFFFFFFFFu, false }, { "vctsxs", 1, 0xBFC00000u, 0xFFFFFFFDu, false },
        { "vctsxs", 31, 0xBF800000u, 0x80000000u, false }, { "vctsxs", 31, 0x3F800000u, 0x7FFFFFFFu, true },
        { "vctsxs", 31, 0x7F000000u, 0x7FFFFFFFu, true }, { "vctsxs", 5, 0xFF800000u, 0x80000000u, true },
        { "vctsxs", 5, 0x7F800000u, 0x7FFFFFFFu, true }, { "vctsxs", 5, 0xFFC00000u, 0, false }, { "vctsxs", 5, 0x7F800001u, 0, false },
        { "vctuxs", 0, 0x4F7FFFFFu, 0xFFFFFF00u, false }, { "vctuxs", 0, 0x4F800000u, 0xFFFFFFFFu, true },
        { "vctuxs", 0, 0xBF7FFFFFu, 0, false }, { "vctuxs", 0, 0xBF800000u, 0, true }, { "vctuxs", 1, 0xBF000000u, 0, true },
        { "vctuxs", 4, 0x80000000u, 0, false }, { "vctuxs", 31, 0x007FFFFFu, 0, false }, { "vctuxs", 0, 0x80000001u, 0, false },
        { "vctuxs", 9, 0xFF800000u, 0, true }, { "vctuxs", 9, 0x7F800000u, 0xFFFFFFFFu, true }, { "vctuxs", 9, 0x7FFFFFFFu, 0, false },
    };
    uam_machine *m = vec_machine(jit);
    for (unsigned k = 0; k < UAM_ARRAY_LEN(t) + UAM_ARRAY_LEN(u); k++) {
        const bool conv = k >= UAM_ARRAY_LEN(t);
        const unsigned n = conv ? k - (unsigned)UAM_ARRAY_LEN(t) : k;
        const char *name = conv ? u[n].name : t[n].name;
        const struct op *o = ops;
        while (o < ops + N_OPS && strcmp(o->name, name))
            o++;
        CHECK(o < ops + N_OPS, "%s is in the table", name);
        if (o == ops + N_OPS)
            continue;
        const uint32_t a = conv ? 0 : t[n].a, b = conv ? u[n].b : t[n].b, c = conv ? 0 : t[n].c, r = conv ? u[n].r : t[n].r;
        for (uint32_t nj = 0; nj < 2; nj++) {
            if (!conv && t[n].nj != ANY && t[n].nj != nj)
                continue;
            set_vr(m, 1, words(a, a, a, a));
            set_vr(m, 3, words(b, b, b, b));
            set_vr(m, 4, words(c, c, c, c));
            uam_cpu_reg_write(cpu0(m), OFF_VSCR, 32, nj << 16);
            exec1(m, conv ? enc(o, 2, u[n].scale, 3, 0) : o->insn);
            eqv(m, 2, words(r, r, r, r), name, k);
            EQ64(uam_cpu_reg_read(cpu0(m), OFF_VSCR, 32), nj << 16 | (conv && u[n].sat), name);
        }
    }

    /* CR6 of the record forms: each word alone in or out */
    set_vr(m, 3, words(0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u));
    for (unsigned y = 0; y < 16; y++) {
        const uint32_t in = 0x3F800000u, out = 0xC0000000u;   /* 1; -2: less, not equal, out of bounds */
        set_vr(m, 1, words(y & 1 ? in : out, y & 2 ? in : out, y & 4 ? in : out, y & 8 ? in : out));
        for (unsigned k = 0; k < N_OPS; k++) {
            const struct op *o = &ops[k];
            if (!op_float_compares(o) || !(o->insn & VXR_RC) || o->kind == O_FGT)
                continue;
            exec1(m, o->insn);
            EQ64(uam_cpu_reg_read(cpu0(m), OFF_CR(6), 8),
                 o->kind == O_FBOUNDS ? (y == 15 ? 2u : 0u) : y == 15 ? 8u : y == 0 ? 2u : 0u, o->name);
        }
    }

    /* how far the estimates may be off (6, vrefp, vrsqrtefp, vexptefp, vlogefp) */
    const uint32_t est[] = { VX(266, 5, 0, 3), VX(330, 6, 0, 3), VX(394, 7, 0, 3), VX(458, 8, 0, 3) };
    const uint32_t at = exec(m, est, 4);
    for (unsigned p = 0; p < 4000; p++) {
        const uint32_t r = rnd(), x = p & 1 ? (r & 0x007FFFFFu) | (1 + (rnd() >> 8) % 252) << 23
                                            : of_f((float)(int32_t)r * 0x1p-25f);
        set_vr(m, 3, words(x, x, x, x));
        again(m, at, 4);
        double g[4];
        for (unsigned i = 0; i < 4; i++) {
            const vec v = get_vr(m, 5 + i);
            g[i] = to_f((uint32_t)elem(&v, 0, 32, false));
        }
        const double d = to_f(x);
        if (d == 0)
            continue;
        CHECK(fabs(g[0] * d - 1) <= 1.0 / 4096, "vrefp of %08x", x);
        CHECK(d < 0 || fabs(g[1] * sqrt(d) - 1) <= 1.0 / 4096, "vrsqrtefp of %08x", x);
        CHECK(fabs(d) > 125 || fabs(g[2] / exp2(d) - 1) <= 1.0 / 16, "vexptefp of %08x", x);
        CHECK(d < 0 || fabs(g[3] - log2(d)) <= 1.0 / 32, "vlogefp of %08x", x);
        CHECK(d < 0 || fabs(d - 1) <= 1.0 / 8 || fabs(g[3] / log2(d) - 1) <= 1.0 / 8, "vlogefp of %08x: relative", x);
    }
    tm_free(m);
}

/* The unaligned loads and stores: what each does at every offset; the pairs that move a
 * quadword; no access where there is none to make; illegal without UAM_PPC_EXTRA_VLX. */
static void test_unaligned(bool jit)
{
    static const struct { unsigned ld, st; bool right; } f[] = {
        { LVLX, STVLX, false }, { LVRX, STVRX, true }, { LVLXL, STVLXL, false }, { LVRXL, STVRXL, true },
    };
    uam_machine *m = vlx_machine(jit);
    const vec s = words(0xA0A1A2A3u, 0xA4A5A6A7u, 0xA8A9AAABu, 0xACADAEAFu);
    for (unsigned k = 0; k < UAM_ARRAY_LEN(f); k++)
        for (unsigned eb = 0; eb < 16; eb++) {
            const uint32_t q = 0x30FF0u, ea = q + eb, base = q - 32;   /* a page's last quadword */
            fill(m, base, 64);
            vec want = { { 0 } };
            for (unsigned i = 0; i < 16; i++)
                if (f[k].right ? i >= 16 - eb : i < 16 - eb)
                    want.b[i] = pattern(f[k].right ? ea - 16 + i : ea + i);
            set_vr(m, 7, s);
            set_gpr(m, 4, ea - 0x1234);
            set_gpr(m, 5, 0x1234);
            exec1(m, X(f[k].ld, 7, 4, 5));
            eqv(m, 7, want, "unaligned load", k * 16 + eb);
            set_gpr(m, 5, ea);
            set_vr(m, 8, s);
            exec1(m, X(f[k].st, 8, 0, 5));
            eqv(m, 8, s, "a store leaves its register", eb);
            for (uint32_t a = base; a < base + 64; a++) {
                const bool in = f[k].right ? a >= q && a < ea : a >= ea && a < q + 16;
                EQ64(mem8(m, a), in ? s.b[f[k].right ? a + 16 - ea : a - ea] : pattern(a), "unaligned store: its bytes alone");
            }
        }

    /* a copy between any two alignments: lvlx, lvrx 16 on, vor; stvlx, stvrx 16 on */
    set_gpr(m, 6, 16);
    for (unsigned n = 0; n < 256; n++) {
        const uint32_t from = 0x31FF0u + n % 16, to = 0x33FF0u + n / 16;
        fill(m, 0x31FF0u, 64);
        fill(m, 0x33FF0u, 64);
        set_gpr(m, 4, from);
        set_gpr(m, 5, to);
        const uint32_t copy[] = { X(LVLX, 1, 0, 4), X(LVRX, 2, 4, 6), VX(VOR, 1, 1, 2), X(STVLX, 1, 0, 5), X(STVRX, 1, 5, 6) };
        exec(m, copy, UAM_ARRAY_LEN(copy));
        bool ok = true;
        for (uint32_t a = 0x33FF0u; a < 0x33FF0u + 64; a++)
            ok = ok && mem8(m, a) == pattern(a - to < 16 ? from + (a - to) : a);
        CHECK(ok, "unaligned copy from offset %u to %u", n % 16, n / 16);
    }

    /* 0x40000-0x5FFFF mapped to 0x80000; nothing at 0x60000 */
    map_for_faults(m);
    for (unsigned k = 0; k < UAM_ARRAY_LEN(f); k++)
        for (unsigned st = 0; st < 2; st++)
            for (unsigned eb = 0; eb < 2; eb++) {
                const bool none = f[k].right && eb == 0;   /* no byte before an aligned address */
                set_vr(m, 3, s);
                set_gpr(m, 5, 0x60000u + eb);
                sysw(m, SR_MSR, MSR_ME | MSR_VEC | MSR_DR);
                const uint32_t at = exec1(m, X(st ? f[k].st : f[k].ld, 3, 0, 5));
                EQ64(cpu0(m)->pc, none ? at + 4 : 0x300, "unaligned access of an unmapped page");
                eqv(m, 3, none && !st ? words(0, 0, 0, 0) : s, "its register", k);
                if (none)
                    continue;
                EQ64(sysr(m, SPR_SRR0), at, "at the instruction");
                EQ64(sysr(m, SPR_DAR), 0x60000u + (st && !f[k].right ? eb : 0), "DAR: a load's quadword, a store's first byte");
                EQ64(sysr(m, SPR_DSISR), st ? 0x42000000u : 0x40000000u, "DSISR");
            }

    /* availability is as the other vector instructions' */
    sysw(m, SR_MSR, MSR_ME);
    for (unsigned k = 0; k < 2 * UAM_ARRAY_LEN(f); k++) {
        exec1(m, X(k & 1 ? f[k / 2].st : f[k / 2].ld, 3, 0, 5));
        EQ64(cpu0(m)->pc, 0xF20, "MSR[VEC] = 0: unavailable");
        sysw(m, SR_MSR, MSR_ME);
    }
    tm_free(m);
    m = vec_machine(jit);
    for (unsigned k = 0; k < 2 * UAM_ARRAY_LEN(f); k++) {
        exec1(m, X(k & 1 ? f[k / 2].st : f[k / 2].ld, 3, 0, 5));
        EQ64(cpu0(m)->pc, 0x700, "without the extra: illegal");
        sysw(m, SR_MSR, MSR_ME | MSR_VEC);
    }
    tm_free(m);
}

/* vD the same register as vA, as vB, as both, as vC, as all. */
static void test_aliases(bool jit)
{
    uam_machine *m = vec_machine(jit);
    for (unsigned k = 0; k < N_OPS; k++)
        for (unsigned c = 0; c < 6; c++) {
            const unsigned ra = c == 3 ? 2 : 1, rb = c == 1 || c == 5 ? 1 : 2, rc = c == 5 ? 1 : 4;
            const unsigned rd = c == 4 ? rc : c == 0 ? ra : rb;
            const uint32_t insn = enc(&ops[k], rd, ra, rb, rc);
            const vec v1 = rnd_vec(), v2 = rnd_vec(), v4 = rnd_vec();
            uint32_t vscr = 0;
            unsigned cr6 = 0;
            set_vr(m, 1, v1);
            set_vr(m, 2, v2);
            set_vr(m, 4, v4);
            exec1(m, insn);
            eqv(m, rd, op_model(&ops[k], insn, ra == 1 ? v1 : v2, rb == 1 ? v1 : v2, rc == 1 ? v1 : v4, &vscr, &cr6),
                ops[k].name, c);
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
    const unsigned what = rnd() % 38;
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
    if (what > 33) {   /* the unaligned forms, by the bytes from o or before it */
        const bool store = what & 1, right = rnd() & 1;
        const unsigned eb = o % 16, n = right ? eb : 16 - eb, m0 = right ? o - eb : o, r0 = right ? 16 - eb : 0;
        for (unsigned i = 0; i < n; i++) {
            if (store)
                s->mem[m0 + i] = s->v[d].b[r0 + i];
            else
                r.b[r0 + i] = s->mem[m0 + i];
        }
        if (!store)
            s->v[d] = r;
        return X(store ? (right ? STVRX : STVLX) : right ? LVRX : LVLX, d, 8, 9 + k);
    }
    if (what > 14) {
        const struct op *p = &ops[rnd() % N_OPS];
        /* a splat's element number and a conversion's scale are where vA is, vsldoi's count where vC is */
        const uint32_t insn = enc(p, d, p->kind == O_SPLAT || op_scaled(p) ? rnd() % 32 : a, b,
                                  p->kind == O_SLDOI ? rnd() % 16 : c);
        s->v[d] = op_model(p, insn, s->v[a], s->v[b], s->v[c], &s->vscr, &s->cr6);
        return insn;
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
    uam_machine *m = vlx_machine(jit);
    rng = 0x123456789ABCDEFull;
    for (unsigned round = 0; round < 8000; round++) {
        model s;
        uint32_t offs[8], code[24];
        for (unsigned n = 0; n < NR; n++) {
            s.v[n] = round & 1 ? float_operand(rnd() % 4) : rnd_vec();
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
    o = wide ? machine_of(&uam_isa_ppc64, &uam_ppc64_ref, jit) : machine_of(&uam_isa_ppc32, NULL, jit);
    fprintf(stderr, "test_ppc_vec: a refused restore follows\n");
    CHECK(uam_snapshot_restore(o, s) != UAM_OK, "a hart without the facility refuses it");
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
    const unsigned w = wide ? 8 : 4;
    const struct { const char *name; unsigned no, size; } t[] = {
        { "r0", 0, w }, { "r31", 31, w }, { "f0", 32, 8 }, { "f31", 63, 8 }, { "pc", 64, w },
        { "msr", 65, w }, { "cr", 66, 4 }, { "lr", 67, w }, { "ctr", 68, w }, { "xer", 69, 4 }, { "fpscr", 70, 4 }, { "vr0", 71, 16 }, { "vr31", 102, 16 },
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
    c.extras = UAM_PPC_EXTRA_VLX;
    EQ64(uam_ppc_configure(uam_machine_hart(m, 0), &c), UAM_ERR_INVALID, "nor the extra vector instructions");
    c.extras = 0;
    CHECK(uam_ppc_is(&uam_isa_ppc32) && uam_ppc_is(&uam_isa_ppc32v), "both are PowerPC");
    c.altivec = true;
    EQ64(uam_ppc_configure(uam_machine_hart(m, 0), &c), UAM_ERR_INVALID, "ppc32 has no vector registers");
    tm_free(m);
    m = tm_new(&uam_isa_ppc32v);
    EQ64(uam_ppc_configure(uam_machine_hart(m, 0), &uam_ppc_booke_ref), UAM_ERR_INVALID, "ppc32v is classic");
    c = uam_ppc_ref;
    c.extras = UAM_PPC_EXTRA_VLX;
    EQ64(uam_ppc_configure(uam_machine_hart(m, 0), &c), UAM_ERR_INVALID, "extra vector instructions without the facility");
    c = uam_ppc_vec_ref;
    c.extras = UAM_PPC_EXTRA_VLX | 0x80000000u;
    EQ64(uam_ppc_configure(uam_machine_hart(m, 0), &c), UAM_ERR_INVALID, "an unknown extra");
    tm_free(m);
    m = tm_new(&uam_isa_ppc64);
    c = uam_ppc64_ref;
    c.extras = UAM_PPC_EXTRA_VLX;
    EQ64(uam_ppc_configure(uam_machine_hart(m, 0), &c), UAM_ERR_INVALID, "ppc64: without the facility");
    c.altivec = true;
    c.extras = UAM_PPC_EXTRA_VLX | UAM_PPC_EXTRA_DBRX;
    EQ64(uam_ppc_configure(uam_machine_hart(m, 0), &c), UAM_OK, "ppc64: both extras");
    c = uam_ppc_vec_ref;
    EQ64(uam_ppc_configure(uam_machine_hart(m, 0), &c), UAM_ERR_INVALID, "a 32-bit model on ppc64");
    tm_free(m);

    /* a hart without the facility, on any descriptor: MSR[VEC] stays 0, everything is
     * illegal, the data-stream touches too, and SPR 256 is an SPR like any other */
    for (unsigned k = 0; k < 3; k++) {
        wide = k == 2;
        m = machine_of(k == 2 ? &uam_isa_ppc64 : k ? &uam_isa_ppc32v : &uam_isa_ppc32,
                       wide ? &uam_ppc64_ref : &uam_ppc_ref, jit);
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
        sysw(m, SR_MSR, MSR_ME | user_pr());
        exec1(m, MFSPR(7, 256));
        EQ64(cpu0(m)->pc, 0x700, "problem state: illegal");
        tm_free(m);
    }
    wide = false;
}

int main(void)
{
    for (unsigned run = 0; run < 6; run++) {
        const bool jit = run & 1;
        wide = run >= 2;
        narrow = run >= 4;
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
        test_wide(jit);
        test_wide_written_out(jit);
        test_float(jit);
        test_float_written_out(jit);
        test_unaligned(jit);
        test_aliases(jit);
        test_helper_state(jit);
        test_random(jit);
        test_snapshot(jit);
        if (!wide)
            test_config(jit);
        else if (!narrow)
            test_debugger();
    }
    wide = narrow = false;
    test_debugger();
    printf("test_ppc_vec: digest of the floating point 0x%016llx\n", (unsigned long long)f_digest);
    printf("test_ppc_vec: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
