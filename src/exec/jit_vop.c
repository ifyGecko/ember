/*
 * jit_vop.c - Native V ops (docs/uam-isa.md section 7.9), the part no host instruction set
 * matters to: which host vector register holds which slot of the register file. The
 * instructions are jit_x86_vop.c's and jit_a64_vop.c's (jit_host_vop and its neighbours in
 * jit_impl.h).
 *
 * A slot a V op read or wrote stays in its host register for the V ops after it in the block.
 * The register file is never behind: a result is stored where it is computed, so that nothing
 * about where a block may stop, fault or be observed changes, and what is known is only that
 * a register equals its slot. It is forgotten when something else writes the slot (a PUT, done
 * or deferred), and altogether at an op whose code may call C, which keeps none of these
 * registers; the bridge path of a load or store, which rejoins the code of the inline path,
 * loads them again (jit_vop_refill).
 */
#include "jit_impl.h"

#if defined(UAM_JIT_HOST)

#include <stdlib.h>
#include <string.h>

#define NO_SLOT 0xFFFFu
#define EACH_REG(j, x) for (int x = (j)->v.first; x <= (j)->v.last; x++)

unsigned uam_jit_vlevel(const uam_jit *j) { return j ? j->v.level : 0; }
void uam_jit_vops(const uam_jit *j, unsigned long *native, unsigned long *called)
{
    *native = j ? j->v.n_native : 0;
    *called = j ? j->v.n_called : 0;
}

void jit_vop_init(uam_jit *j, bool baseline)
{
    jit_host_vop_init(j, baseline);
    const char *e = getenv("UAM_JIT_VNATIVE");
    if (e && *e && strtoul(e, NULL, 0) < j->v.level)
        j->v.level = (unsigned)strtoul(e, NULL, 0);
}

/* Whether the last write of a slot was no whole one: two PUTs, a function's. A host can
 * forward those only to a load by halves while they are on their way to memory. */
static bool halves(const uam_jit *j, uint32_t slot)
{
    return j->v.halves[slot / 16 / 64] >> (slot / 16 % 64) & 1;
}
static void set_halves(uam_jit *j, uint32_t slot, bool yes)
{
    const uint64_t bit = UINT64_C(1) << (slot / 16 % 64);
    uint64_t *w = &j->v.halves[slot / 16 / 64];
    *w = yes ? *w | bit : *w & ~bit;
}

/* A register for a slot: a free one, else the one used longest ago by an earlier op. */
static int take(const uam_jit *j)
{
    int best = -1;
    EACH_REG(j, x) {
        if (j->v.slot[x] == NO_SLOT && j->v.used[x] != j->v.now)
            return x;
        if (j->v.used[x] != j->v.now && (best < 0 || j->v.used[x] < j->v.used[best]))
            best = x;
    }
    return best;   /* an op holds four at most */
}

/* The register that holds slot `slot`, loaded if none does; not to be written. */
static int src(uam_jit *j, uint32_t slot)
{
    int at = -1;
    EACH_REG(j, x)
        if (j->v.slot[x] == slot)
            at = x;
    if (at < 0) {
        at = take(j);
        jit_host_vop_load(j, at, slot, halves(j, slot));
        j->v.slot[at] = (uint16_t)slot;
        j->v.held = true;
    }
    j->v.used[at] = j->v.now;
    return at;
}

static void drop(uam_jit *j, uint32_t slot)
{
    EACH_REG(j, x)
        if (j->v.slot[x] == slot)
            j->v.slot[x] = NO_SLOT;
}

void jit_vop_begin(uam_jit *j)
{
    memset(j->v.slot, 0xFF, sizeof(j->v.slot));
    memset(j->v.used, 0, sizeof(j->v.used));
    memset(j->v.halves, 0, sizeof(j->v.halves));
    j->v.now = 0;
    j->v.held = false;
}

void jit_vop_forget(uam_jit *j)
{
    memset(j->v.slot, 0xFF, sizeof(j->v.slot));
    j->v.held = false;
}

/* Something other than a V op writes `width` bits of the register file at `off`. */
static void put(uam_jit *j, uint32_t off, unsigned width)
{
    const uint32_t end = off + (width + 7) / 8;
    for (uint32_t s = off & ~15u; s < end && s < 4096; s += 16) {
        drop(j, s);
        set_halves(j, s, true);
    }
}

void jit_vop_called(uam_jit *j, const uam_insn *in)
{
    jit_vop_forget(j);
    set_halves(j, uam_vop_slot(in, 0), true);   /* how the compiler stores is not known */
}

void jit_vop_refill(uam_jit *j)
{
    if (j->v.held)
        EACH_REG(j, x)
            if (j->v.slot[x] != NO_SLOT)
                jit_host_vop_load(j, x, j->v.slot[x], false);
}

bool jit_vop_native(uam_jit *j, const uam_insn *in, int rd)
{
    if (j->v.level < jit_host_vop_level(in)) {
        j->v.n_called++;
        return false;
    }
    const uam_vopinfo *vi = &uam_vopinfo_table[uam_vop_kind(in)];
    const uint32_t slot = uam_vop_slot(in, 0);
    int s[3] = { -1, -1, -1 };
    j->v.now++;
    j->v.n_native++;
    for (unsigned k = 0; k < vi->n_src; k++)
        s[k] = src(j, uam_vop_slot(in, k + 1));
    const int d = take(j);
    j->v.slot[d] = NO_SLOT;
    j->v.used[d] = j->v.now;
    jit_host_vop(j, in, rd, d, s[0], s[1], s[2]);
    jit_host_vop_store(j, d, slot);
    drop(j, slot);
    j->v.slot[d] = (uint16_t)slot;
    j->v.held = true;
    set_halves(j, slot, false);
    return true;
}

void jit_vop_after(uam_jit *j, const uam_insn *in)
{
    switch ((uam_opcode)in->op) {
    case UAM_OP_PUT:
        put(j, in->aux, in->width);
        return;
    case UAM_OP_VOP:                                      /* saw to it itself */
    case UAM_OP_LD:                                       /* its bridge path refills */
    case UAM_OP_IMARK: case UAM_OP_COST: case UAM_OP_GET: case UAM_OP_FENCE: case UAM_OP_FENV:
    case UAM_OP_EXIT:                                     /* a taken one does not come back */
        return;
    case UAM_OP_ST:
        if (!(in->flags & UAM_ACC_X))                     /* as LD; a conditional one is a call */
            return;
        break;
    default:
        if (!(uam_opinfo_table[in->op].props & (UAM_P_EFFECT | UAM_P_GUARD))
            && jit_host_pure_inline(j, (uam_opcode)in->op))
            return;
        break;
    }
    jit_vop_forget(j);   /* its code may call C, or use the vector registers itself */
}

#endif /* UAM_JIT_HOST */
