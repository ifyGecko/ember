/*
 * test_bus_offsets.c - Access offsets: bus timing's contract on the IR (ir.h, "An access's
 * offset"; REDESIGN 23.3, stage T1).
 *
 * No ISA in the tree gives its accesses offsets yet, so a toy instruction set does (rv32's
 * hart with a lifter of its own, its descriptor's bus_timing set here only): each of its
 * instructions is a template of steps (accesses at an offset or at today's rule, dynamic
 * costs constant, guarded or computed, before and after the accesses), and a model of the
 * contract, written here, says at which cycle each access reaches the probe device and
 * where each instruction ends. Checked, on the interpreter and on the JIT (the cycle form,
 * native):
 *   - every device access at the model's time and the hart's cycles the model's, with the
 *     JIT's bridge paths that join an inline path (repend: an access that may be inline or
 *     guarded) and those that do not (a physical access: the pending cost the cost less the
 *     offset, or r13 taken back where the offset is past the static cost), with accesses
 *     at today's rule and at offsets mixed in one instruction, with stalls returned by the
 *     device (moving every later access and the end), blocks of one instruction and of
 *     many, at a clock ratio of 1 and of 2/3;
 *   - interpreter = JIT: the same accesses, times, registers and cycles on every case;
 *   - a hart without bus timing whose lifter calls uam_bus_at anyway: today's times (its
 *     blocks carry no offset);
 *   - the instruction clock ignoring an offset in aux, on both executors (a lifter that
 *     writes aux itself, the verifier off);
 *   - the builder (uam_lift_bus, uam_bus_at one access at a time, uam_imark dropping one
 *     not taken, store-conditionals taking none) and the printer;
 *   - the verifier's refusals: an offset in a block built without bus timing, an offset at
 *     or past its instruction's end (the static cost and the costs that can run after it;
 *     a cost before it, a cost under a false constant guard, counting nothing), an offset on
 *     a store-conditional; and a cycle hart without bus timing whose lifter writes aux
 *     refused at translation with the verifier on;
 *   - the brick's refusals at sealing, each naming the hart: an ISA without schedules, the
 *     instruction clock, unit cost, a machine of two harts; set after sealing;
 *   - snapshots of a bus-timed hart taken mid-run: the run in two is the run whole, and a
 *     restored run goes on to the same end.
 * `test_bus_offsets --bench` reports what an access at an offset costs on a loop of device
 * accesses (interpreter and JIT), against the same loop on a hart without bus timing.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/isa/riscv.h"
#include "uam/snapshot.h"

static int n_checks, n_failed;
static bool jit_on;          /* the cases' machines run on the JIT */
static const char *where = "";

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s%s): ", __FILE__, __LINE__,     \
                    jit_on ? "jit" : "interpreter", where);                \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

#define DEV_BASE  0x8000u   /* the probe: 16 word registers */
#define RAM_DATA  0x2000u   /* data in RAM */

/* ---- the toy instruction set ---------------------------------------------------------- */

/* A template's step. */
enum { S_END, S_LD, S_ST, S_COST, S_COSTG, S_COSTT };
enum { F_PHYS = 1, F_GUARD = 2, F_RAM = 4 };
typedef struct step {
    uint8_t kind;
    int8_t  off;     /* LD, ST: the offset; -1: none (today's rule) */
    uint8_t flags;   /* LD, ST: F_*; physical (the JIT's bridge always), guarded on x[r] */
    uint8_t slot;    /* LD, ST: the probe's register (or the RAM word) */
    uint8_t n;       /* COST, COSTG: cycles; COSTG, COSTT, F_GUARD: the register r */
    uint8_t r;
} step;
typedef struct tmpl {
    uint16_t cost;   /* static */
    step     s[6];
} tmpl;

/* One 32-bit word per instruction: op | r << 8 | imm << 16. op < 0x80: template op. */
enum { O_ADDI = 0x80, O_XORI, O_DBNZ, O_HALT };
#define INSN(op, r, imm) ((uint32_t)(op) | (uint32_t)(r) << 8 | (uint32_t)((imm) & 0xffff) << 16)

static const tmpl *T;        /* the templates the toy runs */
static bool raw_aux;         /* the lifter writes aux itself, whatever the block */
static bool careless;        /* the lifter calls uam_bus_at not only behind uam_lift_bus */

#define R(n) (4u * (n))      /* rv32 x[n]'s offset in the register file */

static uam_ref lift_access(uam_builder *b, const step *s, uam_ref val)
{
    const unsigned flags = UAM_ACC_LE | (s->flags & F_PHYS ? UAM_ACC_PHYS : 0);
    const uint32_t addr = (s->flags & F_RAM ? RAM_DATA : DEV_BASE) + 4u * s->slot;
    const uam_ref g = s->flags & F_GUARD
        ? uam_binop(b, UAM_OP_NE, 32, uam_get(b, 32, R(s->r)), uam_imm(b, 0)) : UAM_REF_NONE;
    const uint32_t aux = s->off >= 0 ? (uint32_t)s->off + 1 : 0;
    if (raw_aux) {
        if (s->kind == S_LD)
            return uam_emit(b, UAM_OP_LD, 32, flags, aux, g, uam_imm(b, addr), UAM_REF_NONE,
                            UAM_REF_NONE, 32);
        uam_emit(b, UAM_OP_ST, 32, flags, aux, g, uam_imm(b, addr), val, UAM_REF_NONE, 0);
        return UAM_REF_NONE;
    }
    if (s->off >= 0 && (careless || uam_lift_bus(b)))
        uam_bus_at(b, (unsigned)s->off);
    if (s->kind == S_LD)
        return uam_ld(b, 32, flags, uam_imm(b, addr), g);
    uam_st(b, 32, flags, uam_imm(b, addr), val, g);
    return UAM_REF_NONE;
}

static uam_status toy_lift(uam_lift_ctx *lc)
{
    uam_builder *b = lc->b;
    uint64_t pc = lc->pc;
    for (unsigned n = 0; n < lc->max_insns && n < 8; n++, pc += 4) {
        uint64_t w;
        if (lc->fetch(lc, pc, 4, &w) != UAM_OK) {
            if (!n)
                return UAM_ERR_FAULT;
            break;
        }
        const unsigned op = w & 0xff, r = (w >> 8) & 0xf;
        const uint32_t imm = (uint32_t)(w >> 16) & 0xffff;
        uam_imark(b, pc, 4);
        if (op < O_ADDI) {   /* a template: its accesses, then x5 += what they read */
            const tmpl *t = &T[op];
            uam_cost(b, t->cost);
            uam_ref sum = uam_get(b, 32, R(5));
            const uam_ref val = sum;
            for (const step *s = t->s; s->kind != S_END; s++) {
                switch (s->kind) {
                case S_LD:
                    sum = uam_binop(b, UAM_OP_ADD, 32, sum, lift_access(b, s, val));
                    break;
                case S_ST:
                    lift_access(b, s, val);
                    break;
                case S_COST:
                    uam_cost_dyn(b, uam_imm(b, s->n), UAM_REF_NONE);
                    break;
                case S_COSTG:
                    uam_cost_dyn(b, uam_imm(b, s->n), uam_binop(b, UAM_OP_NE, 32,
                                 uam_get(b, 32, R(s->r)), uam_imm(b, 0)));
                    break;
                case S_COSTT:
                    if (uam_lift_cycles(b))
                        uam_cost_dyn(b, uam_get(b, 32, R(s->r)), UAM_REF_NONE);
                    break;
                }
            }
            uam_put(b, 32, R(5), sum, UAM_REF_NONE);
            continue;
        }
        switch (op) {
        case O_ADDI:
            uam_put(b, 32, R(r), uam_binop(b, UAM_OP_ADD, 32, uam_get(b, 32, R(r)),
                                           uam_imm(b, (uint32_t)(int16_t)imm)), UAM_REF_NONE);
            break;
        case O_XORI:
            uam_put(b, 32, R(r), uam_binop(b, UAM_OP_XOR, 32, uam_get(b, 32, R(r)),
                                           uam_imm(b, imm)), UAM_REF_NONE);
            break;
        case O_DBNZ: {   /* x[r]--, and to pc + 4 * simm while not 0 */
            uam_ref v = uam_binop(b, UAM_OP_SUB, 32, uam_get(b, 32, R(r)), uam_imm(b, 1));
            uam_put(b, 32, R(r), v, UAM_REF_NONE);
            uam_exit(b, uam_binop(b, UAM_OP_NE, 32, v, uam_imm(b, 0)),
                     uam_imm(b, pc + 4 * (int64_t)(int16_t)imm), UAM_EXIT_JUMP);
            uam_exit(b, UAM_REF_NONE, uam_imm(b, pc + 4), UAM_EXIT_JUMP);
            return UAM_OK;
        }
        case O_HALT:
            uam_trap(b, UAM_REF_NONE, UAM_TRAP_HALT, uam_imm(b, 0), uam_imm(b, 0));
            return UAM_OK;
        default:
            return UAM_ERR_INVALID;
        }
    }
    uam_exit(b, UAM_REF_NONE, uam_imm(b, pc), UAM_EXIT_JUMP);
    return UAM_OK;
}

static bool toy_take(uam_cpu *cpu)
{
    (void)cpu;
    return false;
}

static uam_isa toy, toy_plain;   /* with schedules (bus_timing), and without */

static void toy_init(void)
{
    toy = uam_isa_rv32;
    toy.name = "toy";
    toy.lift = toy_lift;
    toy.irq_take = toy_take;
    toy.bus_timing = true;
    toy_plain = toy;
    toy_plain.name = "toy-plain";
    toy_plain.bus_timing = false;
}

/* ---- the probe: every access's time, kind and register ------------------------------- */

#define LOG_MAX 4096
typedef struct acc { uint64_t t; uint8_t write, slot; } acc;

typedef struct probedev {
    uam_device dev;
    uint64_t   stall;   /* cycles each access stalls */
    uint64_t   reads, writes, hash;
    unsigned   n;
    acc        log[LOG_MAX];
} probedev;

static void note(probedev *p, bool write, uint64_t off)
{
    const uint64_t t = uam_device_now(&p->dev);
    if (p->n < LOG_MAX)
        p->log[p->n++] = (acc){ t, write, (uint8_t)(off / 4) };
    p->hash = (p->hash ^ (t << 8 | (uint64_t)write << 7 | off)) * 0x100000001b3ull;
    if (p->stall)
        uam_device_stall(&p->dev, p->stall);
}

static uam_status probe_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    probedev *p = UAM_CONTAINER_OF(dev, probedev, dev);
    (void)size;
    note(p, false, off);
    *val = ++p->reads * 7 + off;
    return UAM_OK;
}

static uam_status probe_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    probedev *p = UAM_CONTAINER_OF(dev, probedev, dev);
    (void)size;
    (void)val;
    p->writes++;
    note(p, true, off);
    return UAM_OK;
}

static void probe_save(uam_brick *b, uam_state_writer *w)
{
    probedev *p = UAM_CONTAINER_OF(b, probedev, dev.brick);
    uam_state_put_u64(w, p->reads);
    uam_state_put_u64(w, p->writes);
    uam_state_put_u64(w, p->hash);
}

static void probe_restore(uam_brick *b, uam_state_reader *r)
{
    probedev *p = UAM_CONTAINER_OF(b, probedev, dev.brick);
    p->reads = uam_state_get_u64(r);
    p->writes = uam_state_get_u64(r);
    p->hash = uam_state_get_u64(r);
    p->n = 0;   /* the log is the test's, not state */
}

static const uam_device_ops probe_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-bus-probe", .save = probe_save,
               .restore = probe_restore },
    .read = probe_read, .write = probe_write,
};

/* ---- machines ------------------------------------------------------------------------ */

typedef struct rig {
    uam_machine *m;
    uam_hart    *h;
    probedev    *p;
} rig;

typedef struct cfg {
    uint32_t mul, div;   /* the cycle clock's ratio; mul 0: the instruction clock */
    bool     bus;        /* bus timing placed */
    uint64_t stall;
    uint32_t max_block;  /* 0: the default */
    bool     verify;
} cfg;

static rig rig_new(const uam_isa *isa, const cfg *c, const uint32_t *code, size_t n)
{
    rig g = { 0 };
    g.m = tm_new(isa);
    CHECK(g.m, "the machine");
    g.h = uam_machine_hart(g.m, 0);
    uam_space *sp = uam_machine_space(g.m);
    CHECK(uam_space_map_ram(sp, "ram", 0, 0x4000) == UAM_OK, "ram");
    g.p = uam_device_new(g.m, "probe", sizeof(probedev), &probe_ops);
    g.p->stall = c->stall;
    CHECK(uam_space_map_device(sp, &g.p->dev, DEV_BASE, 0x40, NULL) == UAM_OK, "probe");
    if (c->mul) {
        uam_clock *cc = uam_cycle_clock(g.m, "hart0.cycles", uam_machine_clock(g.m), c->mul, c->div);
        CHECK(cc && uam_hart_set_clock(g.h, cc) == UAM_OK, "the hart on a cycle clock");
    }
    CHECK(uam_hart_set_bus_timing(g.h, c->bus) == UAM_OK, "bus timing %d", c->bus);
    if (!tm_seal_at(g.m, 0)) {
        fprintf(stderr, "FAIL: sealing the test's machine\n");
        exit(1);
    }
    for (size_t i = 0; i < n; i++)
        uam_space_write(sp, 4 * i, 4, UAM_ACC_LE, code[i]);
    if (c->max_block)
        uam_machine_set_max_block(g.m, c->max_block);
    uam_machine_set_verify(g.m, c->verify);
    if (jit_on)
        CHECK(uam_machine_set_jit(g.m, true), "the JIT");
    return g;
}

static uint32_t reg(const rig *g, unsigned r)
{
    uint64_t v = 0;
    uam_cpu *cpu = uam_machine_cpu(g->m, 0);
    v = uam_cpu_reg_read(cpu, R(r), 32);
    return (uint32_t)v;
}

/* ---- the model ------------------------------------------------------------------------ */

/* Runs `code` as the contract says (bus: offsets taken; otherwise today's rule), from cycle
 * 0, for at most `max` instructions: the device accesses' cycles in *log, the end's cycles
 * and instructions returned. */
typedef struct mrun { uint64_t cycles, icount; unsigned n; acc log[LOG_MAX]; } mrun;

static void model(const uint32_t *code, bool bus, uint64_t stall, uint64_t max, mrun *out)
{
    uint32_t x[16] = { 0 };
    uint64_t cyc = 0, ic = 0, pc = 0;
    out->n = 0;
    while (ic < max) {
        const uint32_t w = code[pc / 4];
        const unsigned op = w & 0xff, r = (w >> 8) & 0xf;
        const uint32_t imm = w >> 16;
        ic++;
        if (op < O_ADDI) {
            const tmpl *t = &T[op];
            const uint64_t start = cyc, cost = t->cost ? t->cost : 1;
            uint64_t dyn = 0, st = 0;
            for (const step *s = t->s; s->kind != S_END; s++) {
                switch (s->kind) {
                case S_COST:  dyn += s->n; break;
                case S_COSTG: dyn += x[s->r] ? s->n : 0; break;
                case S_COSTT: dyn += x[s->r]; break;
                default:
                    if ((s->flags & F_GUARD) && !x[s->r])
                        break;
                    if (s->flags & F_RAM)
                        break;
                    if (out->n < LOG_MAX)
                        out->log[out->n++] = (acc){ start + dyn + st + (bus && s->off >= 0
                                                    ? (uint64_t)s->off : cost),
                                                    s->kind == S_ST, s->slot };
                    st += stall;
                }
            }
            cyc = start + cost + dyn + st;
            pc += 4;
            continue;
        }
        cyc++;
        switch (op) {
        case O_ADDI: x[r] += (uint32_t)(int16_t)imm; pc += 4; break;
        case O_XORI: x[r] ^= imm; pc += 4; break;
        case O_DBNZ: pc = --x[r] ? pc + 4 * (int64_t)(int16_t)imm : pc + 4; break;
        case O_HALT: out->cycles = cyc; out->icount = ic; return;
        }
    }
    out->cycles = cyc;
    out->icount = ic;
}

/* tick(c) of a clock at mul/div of the root from 0, 0 */
static uint64_t m_tick(uint64_t c, uint32_t mul, uint32_t div)
{
    return (c * div + mul - 1) / mul;
}

/* ---- the cases --------------------------------------------------------------------------- */

/* The templates, `phys` making every access but the guarded and RAM ones physical (the
 * JIT's bridge, joining no inline path). */
static tmpl set_a[8], set_b[8], set_c[8];

static void templates(void)
{
    const tmpl a[8] = {
        /* two accesses at offsets */
        { 4, { { S_LD, 1, 0, 0, 0, 0 }, { S_ST, 3, 0, 1, 0, 0 } } },
        /* a read, a dummy write and a write, at the last three cycles */
        { 6, { { S_LD, 2, 0, 2, 0, 0 }, { S_ST, 3, 0, 2, 0, 0 }, { S_ST, 5, 0, 2, 0, 0 } } },
        /* a cost before the access (moves it), a guarded one after (does not) */
        { 3, { { S_COST, 0, 0, 0, 2, 0 }, { S_LD, 2, 0, 0, 0, 0 }, { S_COSTG, 0, 0, 0, 1, 7 } } },
        /* an offset past the static cost, before a cost that follows it */
        { 2, { { S_LD, 3, 0, 3, 0, 0 }, { S_COST, 0, 0, 0, 2, 0 } } },
        /* today's rule, then an offset, in one instruction */
        { 5, { { S_LD, -1, 0, 0, 0, 0 }, { S_LD, 1, 0, 1, 0, 0 }, { S_ST, -1, 0, 3, 0, 0 },
               { S_ST, 0, 0, 3, 0, 0 } } },
        /* a computed cost first; an offset; today's rule */
        { 3, { { S_COSTT, 0, 0, 0, 0, 6 }, { S_ST, 0, 0, 1, 0, 0 }, { S_LD, -1, 0, 0, 0, 0 } } },
        /* a guarded access; RAM (inline in the JIT once in its data TLB); a device write */
        { 4, { { S_LD, 2, F_GUARD, 0, 0, 7 }, { S_ST, 3, F_RAM, 1, 0, 0 },
               { S_LD, 1, F_RAM, 1, 0, 0 }, { S_ST, 3, 0, 1, 0, 0 } } },
        /* a guarded access past the static cost, with the guarded cost after it */
        { 3, { { S_LD, 0, 0, 4, 0, 0 }, { S_ST, 5, F_GUARD, 4, 0, 7 }, { S_COSTG, 0, 0, 0, 4, 7 } } },
    };
    memcpy(set_a, a, sizeof(a));
    memcpy(set_b, a, sizeof(a));
    memcpy(set_c, a, sizeof(a));
    for (unsigned i = 0; i < 8; i++)
        for (step *s = set_b[i].s; s->kind != S_END; s++)
            if ((s->kind == S_LD || s->kind == S_ST) && !(s->flags & (F_GUARD | F_RAM)))
                s->flags |= F_PHYS;
    for (unsigned i = 0; i < 8; i++)   /* every other access physical */
        for (unsigned k = 0; set_c[i].s[k].kind != S_END; k++)
            if ((set_c[i].s[k].kind == S_LD || set_c[i].s[k].kind == S_ST) && (i + k) % 2)
                set_c[i].s[k].flags |= F_PHYS;
}

static const uint32_t prog[] = {
    INSN(O_ADDI, 1, 40),          /* 40 passes */
    INSN(0, 0, 0), INSN(1, 0, 0), INSN(2, 0, 0), INSN(O_XORI, 7, 1), INSN(3, 0, 0),
    INSN(O_ADDI, 6, 1), INSN(4, 0, 0), INSN(5, 0, 0), INSN(6, 0, 0), INSN(7, 0, 0),
    INSN(O_DBNZ, 1, -10),
    INSN(O_HALT, 0, 0),
};

typedef struct ending {
    uint64_t cycles, icount, reads, writes, hash;
    uint32_t x5, x6, x7;
    unsigned n;
    acc      log[LOG_MAX];
} ending;

static void end_of(const rig *g, ending *e)
{
    e->cycles = uam_hart_cycles(g->h);
    e->icount = uam_hart_icount(g->h);
    e->reads = g->p->reads;
    e->writes = g->p->writes;
    e->hash = g->p->hash;
    e->x5 = reg(g, 5);
    e->x6 = reg(g, 6);
    e->x7 = reg(g, 7);
    e->n = g->p->n;
    memcpy(e->log, g->p->log, sizeof(acc) * g->p->n);
}

static bool same_end(const ending *a, const ending *b)
{
    return a->cycles == b->cycles && a->icount == b->icount && a->reads == b->reads
        && a->writes == b->writes && a->hash == b->hash && a->x5 == b->x5 && a->x6 == b->x6
        && a->x7 == b->x7 && a->n == b->n && !memcmp(a->log, b->log, sizeof(acc) * a->n);
}

static ending ends[2];   /* the interpreter's, the JIT's, of the case running */

/* Runs prog with the templates on c, both executors; each against the model, and the two
 * alike. */
static void run_case(const char *name, const tmpl *set, const cfg *c)
{
    char w[160];
    snprintf(w, sizeof(w), ", %s, %u/%u%s stall %llu block %u", name, c->mul, c->div,
             c->bus ? " bus" : "", ULL(c->stall), c->max_block);
    where = w;
    T = set;
    static mrun m;
    model(prog, c->bus, c->stall, UINT64_MAX, &m);
    for (int k = 0; k < 2; k++) {
        jit_on = k;
        rig g = rig_new(&toy, c, prog, UAM_ARRAY_LEN(prog));
        const uam_stop_reason why = uam_machine_run(g.m, 0);
        CHECK(why == UAM_STOP_HALT, "halts (%s)", uam_stop_reason_str(why));
        ending *e = &ends[k];
        end_of(&g, e);
        if (c->mul) {
            CHECK(e->cycles == m.cycles, "cycles %llu, the model's %llu", ULL(e->cycles),
                  ULL(m.cycles));
            CHECK(e->icount == m.icount, "icount %llu, the model's %llu", ULL(e->icount),
                  ULL(m.icount));
            CHECK(e->n == m.n, "%u device accesses, the model's %u", e->n, m.n);
            unsigned bad = 0;
            for (unsigned i = 0; i < e->n && i < m.n; i++) {
                const uint64_t want = m_tick(m.log[i].t, c->mul, c->div);
                if (e->log[i].t != want || e->log[i].write != m.log[i].write
                    || e->log[i].slot != m.log[i].slot) {
                    if (!bad++)
                        CHECK(false, "access %u: %c%u at %llu, the model's %c%u at %llu "
                              "(cycle %llu)", i, e->log[i].write ? 'w' : 'r', e->log[i].slot,
                              ULL(e->log[i].t), m.log[i].write ? 'w' : 'r', m.log[i].slot,
                              ULL(want), ULL(m.log[i].t));
                }
            }
            if (!bad)
                CHECK(true, "every access at the model's time");
        }
        uam_exec_stats st;
        uam_hart_get_stats(g.h, &st);
        CHECK(jit_on ? st.blocks_native > 0 && !st.blocks_interp : !st.blocks_native,
              "on the %s (%llu native, %llu interpreted)", jit_on ? "JIT" : "interpreter",
              ULL(st.blocks_native), ULL(st.blocks_interp));
        tm_free(g.m);
    }
    jit_on = false;
    CHECK(same_end(&ends[0], &ends[1]), "the interpreter's end is the JIT's (cycles %llu %llu, "
          "accesses %u %u, x5 %u %u)", ULL(ends[0].cycles), ULL(ends[1].cycles), ends[0].n,
          ends[1].n, ends[0].x5, ends[1].x5);
    where = "";
}

static void test_offsets(void)
{
    const tmpl *sets[3] = { set_a, set_b, set_c };
    const char *names[3] = { "inline-capable", "physical", "mixed" };
    const uint32_t ratio[2][2] = { { 1, 1 }, { 2, 3 } };
    for (unsigned s = 0; s < 3; s++)
        for (unsigned rt = 0; rt < 2; rt++)
            for (unsigned stall = 0; stall <= 3; stall += 3)
                for (unsigned blk = 0; blk < 2; blk++)
                    for (int bus = 1; bus >= 0; bus--) {
                        const cfg c = { .mul = ratio[rt][0], .div = ratio[rt][1], .bus = bus,
                                        .stall = stall, .max_block = blk ? 1 : 0,
                                        .verify = true };
                        /* without bus timing: the lifter calls uam_bus_at anyway */
                        careless = !bus;
                        run_case(names[s], sets[s], &c);
                        careless = false;
                    }
}

/* The instruction clock ignores an offset in aux: a lifter that writes aux itself (the
 * verifier, which would refuse it, off) runs as one that writes none, on both executors;
 * and a cycle hart without bus timing refuses such a block at translation with the
 * verifier on. */
static void test_ignored(void)
{
    T = set_a;
    const cfg c = { 0 };
    for (int k = 0; k < 2; k++) {
        jit_on = k;
        ending *e = &ends[0], *f = &ends[1];
        raw_aux = true;
        rig g = rig_new(&toy_plain, &c, prog, UAM_ARRAY_LEN(prog));
        CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT, "halts with aux written");
        end_of(&g, e);
        uam_exec_stats st;
        uam_hart_get_stats(g.h, &st);
        CHECK(!jit_on || (st.blocks_native > 0 && !st.blocks_interp), "native");
        tm_free(g.m);
        raw_aux = false;
        g = rig_new(&toy_plain, &c, prog, UAM_ARRAY_LEN(prog));
        CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT, "halts without");
        end_of(&g, f);
        tm_free(g.m);
        CHECK(same_end(e, f) && e->n > 100, "the instruction clock ignores aux (%u accesses, "
              "hash %llx and %llx)", e->n, ULL(e->hash), ULL(f->hash));
        /* the instruction clock's time: the count of the instructions begun (the first
         * access is the second instruction's) */
        CHECK(e->n && e->log[0].t == 2, "the first access at %llu", ULL(e->log[0].t));

        /* a cycle hart without bus timing, the verifier on: refused at translation */
        raw_aux = true;
        const cfg v = { .mul = 1, .div = 1, .verify = true };
        g = rig_new(&toy_plain, &v, prog, UAM_ARRAY_LEN(prog));
        fflush(stderr);
        const int saved = dup(2);
        FILE *null = fopen("/dev/null", "w");
        dup2(fileno(null), 2);
        const uam_stop_reason why = uam_machine_run(g.m, 0);
        fflush(stderr);
        dup2(saved, 2);
        close(saved);
        fclose(null);
        CHECK(why != UAM_STOP_HALT && g.p->n == 0, "an offset on a hart without bus timing: "
              "refused (%s, %u accesses)", uam_stop_reason_str(why), g.p->n);
        tm_free(g.m);
        raw_aux = false;
    }
    jit_on = false;
}

/* ---- the builder, the printer and the verifier ------------------------------------------ */

static bool verifies(const uam_block *blk, bool bus, char *err, size_t len)
{
    const uam_verify_ctx vc = { .regfile_size = 256, .bus = bus };
    return uam_verify(blk, &vc, err, len);
}

/* A block of one instruction of static cost `cost`: [COST pre], LD at aux, [COST post
 * under guard g: 0 none, 1 a temp, 2 a false constant, 3 a computed amount], EXIT. */
static uam_block *one(uam_builder *b, unsigned cost, uint32_t aux, unsigned pre, unsigned post,
                      int g, bool x)
{
    uam_builder_begin(b, 0x100);
    uam_imark(b, 0x100, 4);
    uam_cost(b, cost);
    if (pre)
        uam_cost_dyn(b, uam_imm(b, pre), UAM_REF_NONE);
    if (x)
        uam_emit(b, UAM_OP_ST, 32, UAM_ACC_LE | UAM_ACC_X, aux, UAM_REF_NONE, uam_imm(b, 0x10),
                 uam_imm(b, 1), UAM_REF_NONE, 1);
    else
        uam_emit(b, UAM_OP_LD, 32, UAM_ACC_LE, aux, UAM_REF_NONE, uam_imm(b, 0x10), UAM_REF_NONE,
                 UAM_REF_NONE, 32);
    if (post) {
        const uam_ref t = uam_binop(b, UAM_OP_NE, 32, uam_get(b, 32, 4), uam_imm(b, 0));
        const uam_ref guard = g == 1 ? t : g == 2 ? uam_imm(b, 0) : UAM_REF_NONE;
        uam_cost_dyn(b, g == 3 ? uam_get(b, 32, 8) : uam_imm(b, post), guard);
    }
    uam_exit(b, UAM_REF_NONE, uam_imm(b, 0x104), UAM_EXIT_JUMP);
    return uam_builder_finish(b);
}

static void test_ir(void)
{
    uam_builder b;
    uam_builder_init(&b, 32);
    /* without bus timing: uam_bus_at does nothing */
    b.costs = true;
    uam_builder_begin(&b, 0);
    uam_imark(&b, 0, 4);
    CHECK(!uam_lift_bus(&b), "no bus timing");
    uam_bus_at(&b, 2);
    uam_ld(&b, 32, UAM_ACC_LE, uam_imm(&b, 0x10), UAM_REF_NONE);
    CHECK(b.insn[b.n_insn - 1].aux == 0, "a block without bus timing: no offset");
    /* with: one access at a time, a store-conditional takes none, an IMARK drops one */
    b.bus = true;
    uam_builder_begin(&b, 0);
    uam_imark(&b, 0, 4);
    CHECK(uam_lift_bus(&b), "bus timing");
    uam_bus_at(&b, 2);
    uam_ld(&b, 32, UAM_ACC_LE, uam_imm(&b, 0x10), UAM_REF_NONE);
    CHECK(b.insn[b.n_insn - 1].aux == 3, "the offset 2: aux 3 (%u)", b.insn[b.n_insn - 1].aux);
    uam_ld(&b, 32, UAM_ACC_LE, uam_imm(&b, 0x10), UAM_REF_NONE);
    CHECK(b.insn[b.n_insn - 1].aux == 0, "the next access: none (%u)", b.insn[b.n_insn - 1].aux);
    uam_bus_at(&b, 0);
    uam_stx(&b, 32, UAM_ACC_LE, uam_imm(&b, 0x10), uam_imm(&b, 1), UAM_REF_NONE);
    CHECK(b.insn[b.n_insn - 1].aux == 0, "a store-conditional: none");
    uam_st(&b, 32, UAM_ACC_LE, uam_imm(&b, 0x10), uam_imm(&b, 1), UAM_REF_NONE);
    CHECK(b.insn[b.n_insn - 1].aux == 1, "the store after it takes it: offset 0 (%u)",
          b.insn[b.n_insn - 1].aux);
    uam_bus_at(&b, 1);
    uam_imark(&b, 4, 4);
    uam_st(&b, 32, UAM_ACC_LE, uam_imm(&b, 0x10), uam_imm(&b, 1), UAM_REF_NONE);
    CHECK(b.insn[b.n_insn - 1].aux == 0, "an IMARK drops an offset not taken");
    uam_bus_at(&b, 1);
    uam_builder_begin(&b, 0);
    uam_imark(&b, 0, 4);
    uam_ld(&b, 32, UAM_ACC_LE, uam_imm(&b, 0x10), UAM_REF_NONE);
    CHECK(b.insn[b.n_insn - 1].aux == 0, "a new block drops one too");
    CHECK(b.bus && b.costs, "uam_builder_begin keeps bus timing");

    /* the printer */
    uam_block *blk = one(&b, 4, 3, 0, 0, 0, false);
    char buf[2048] = "";
    FILE *f = fmemopen(buf, sizeof(buf), "w");
    uam_print_block(f, blk, NULL);
    fclose(f);
    CHECK(strstr(buf, "{at=2}"), "printed with its offset:\n%s", buf);
    uam_block_free(blk);
    blk = one(&b, 4, 0, 0, 0, 0, false);
    f = fmemopen(buf, sizeof(buf), "w");
    uam_print_block(f, blk, NULL);
    fclose(f);
    CHECK(!strstr(buf, "{at="), "printed as before without:\n%s", buf);
    uam_block_free(blk);

    /* the verifier */
    static const struct { unsigned cost, aux, pre, post; int g; bool x, bus, ok; const char *what; } v[] = {
        { 4, 0, 0, 0, 0, false, false, true,  "no offset, no bus timing" },
        { 4, 1, 0, 0, 0, false, false, false, "an offset in a block without bus timing" },
        { 4, 1, 0, 0, 0, false, true,  true,  "offset 0" },
        { 4, 4, 0, 0, 0, false, true,  true,  "offset 3 of 4 cycles" },
        { 4, 5, 0, 0, 0, false, true,  false, "offset 4 of 4: at the end" },
        { 4, 5, 3, 0, 0, false, true,  false, "a cost before the access gives no room" },
        { 4, 5, 0, 1, 0, false, true,  true,  "offset 4 with a cost of 1 after" },
        { 4, 6, 0, 1, 0, false, true,  false, "offset 5 with a cost of 1 after" },
        { 4, 6, 0, 2, 1, false, true,  true,  "offset 5 with a guarded cost of 2 after" },
        { 4, 6, 0, 2, 2, false, true,  false, "a cost under a false constant: no room" },
        { 4, 900, 0, 1, 3, false, true, true, "a computed cost after: any offset" },
        { 1, 1, 0, 0, 0, false, true,  true,  "offset 0 of a one-cycle instruction" },
        { 1, 2, 0, 0, 0, false, true,  false, "offset 1 of a one-cycle instruction" },
        { 4, 1, 0, 0, 0, true,  true,  false, "a store-conditional's offset" },
        { 4, 0, 0, 0, 0, true,  false, true,  "a store-conditional without" },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(v); i++) {
        b.bus = v[i].bus;
        blk = one(&b, v[i].cost, v[i].aux, v[i].pre, v[i].post, v[i].g, v[i].x);
        char err[256] = "";
        const bool ok = verifies(blk, v[i].bus, err, sizeof(err));
        CHECK(ok == v[i].ok, "%s: %s (%s)", v[i].what, ok ? "accepted" : "refused", err);
        uam_block_free(blk);
    }
    /* an offset in a later instruction: its own cost, not the first one's */
    b.bus = true;
    uam_builder_begin(&b, 0);
    uam_imark(&b, 0, 4);
    uam_cost(&b, 8);
    uam_imark(&b, 4, 4);
    uam_cost(&b, 2);
    uam_bus_at(&b, 3);
    uam_ld(&b, 32, UAM_ACC_LE, uam_imm(&b, 0x10), UAM_REF_NONE);
    uam_exit(&b, UAM_REF_NONE, uam_imm(&b, 8), UAM_EXIT_JUMP);
    blk = uam_builder_finish(&b);
    char err[256] = "";
    CHECK(!verifies(blk, true, err, sizeof(err)) && strstr(err, "offset 3"),
          "offset 3 of a two-cycle instruction after an eight-cycle one: refused (%s)", err);
    uam_block_free(blk);
    blk = one(&b, 4, 1, 0, 0, 0, false);
    CHECK(!verifies(blk, false, err, sizeof(err)) && strstr(err, "without bus timing"),
          "the refusal says why (%s)", err);
    CHECK(!uam_verify(blk, NULL, err, sizeof(err)), "no context: no bus timing");
    uam_block_free(blk);
    uam_builder_free(&b);
}

/* ---- the brick's refusals --------------------------------------------------------------- */

/* Seals, its error lines into `log` (empty if it sealed). */
static bool seal_log(uam_machine *m, char *log, size_t len)
{
    const char *dir = getenv("TMPDIR");
    char tpl[512];
    snprintf(tpl, sizeof(tpl), "%s/test_bus_offsets.XXXXXX", dir && *dir ? dir : "/tmp");
    const int fd = mkstemp(tpl);
    fflush(stderr);
    const int saved = dup(2);
    dup2(fd, 2);
    const bool ok = uam_world_seal(uam_machine_world(m)) == UAM_OK;
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    const ssize_t n = pread(fd, log, len - 1, 0);
    log[n > 0 ? n : 0] = 0;
    close(fd);
    unlink(tpl);
    return ok;
}

static void test_refusals(void)
{
    char log[4096];
    struct { const char *what, *says; } r[] = {
        { "an ISA without schedules", "gives its accesses no offsets" },
        { "the instruction clock", "counts on the instruction clock" },
        { "unit cost", "on unit cost" },
        { "a machine of two harts", "has 2 harts" },
    };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(r); k++) {
        uam_machine *m = tm_new(k == 0 ? &toy_plain : &toy);
        uam_hart *h = uam_machine_hart(m, 0);
        if (k == 3) {
            CHECK(uam_machine_add_hart(m, "core1", &toy), "a second hart");
            uam_hart_set_clock(uam_machine_hart(m, 1),
                               uam_cycle_clock(m, "c1", uam_machine_clock(m), 1, 2));
        }
        if (k != 1)
            uam_hart_set_clock(h, uam_cycle_clock(m, "c0", uam_machine_clock(m), 1, 1));
        if (k == 2)
            uam_hart_set_unit_cost(h, true);
        CHECK(uam_hart_set_bus_timing(h, true) == UAM_OK && uam_hart_bus_timing(h), "placed");
        const bool ok = seal_log(m, log, sizeof(log));
        CHECK(!ok, "%s: refused", r[k].what);
        CHECK(strstr(log, "hart0") && strstr(log, "bus-timed") && strstr(log, r[k].says),
              "%s: the refusal names the hart and says why:\n%s", r[k].what, log);
        CHECK(!strstr(log, "core1"), "%s: names only the bus-timed hart:\n%s", r[k].what, log);
        tm_free(m);
    }
    /* placed where it fits: sealed, and not after */
    uam_machine *m = tm_new(&toy);
    uam_hart *h = uam_machine_hart(m, 0);
    uam_hart_set_clock(h, uam_cycle_clock(m, "c0", uam_machine_clock(m), 1, 1));
    CHECK(!uam_hart_bus_timing(h), "off by default");
    CHECK(uam_hart_set_bus_timing(h, true) == UAM_OK, "placed");
    CHECK(seal_log(m, log, sizeof(log)) && !*log, "a bus-timed hart on its cycle clock seals "
          "quietly (%s)", log);
    fflush(stderr);
    const int saved = dup(2);
    FILE *null = fopen("/dev/null", "w");
    dup2(fileno(null), 2);
    CHECK(uam_hart_set_bus_timing(h, false) == UAM_ERR_SEALED, "set after sealing: refused");
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    fclose(null);
    CHECK(uam_hart_bus_timing(h), "still bus-timed");
    tm_free(m);
}

/* ---- snapshots ---------------------------------------------------------------------------- */

static void test_snapshots(void)
{
    T = set_c;
    const cfg c = { .mul = 2, .div = 3, .bus = true, .stall = 3 };
    for (int k = 0; k < 2; k++) {
        jit_on = k;
        rig whole = rig_new(&toy, &c, prog, UAM_ARRAY_LEN(prog));
        CHECK(uam_machine_run(whole.m, 0) == UAM_STOP_HALT, "halts");
        ending *w = &ends[0], *e = &ends[1];
        end_of(&whole, w);
        tm_free(whole.m);
        for (uint64_t cut = 1; cut < w->icount; cut += 37) {
            rig g = rig_new(&toy, &c, prog, UAM_ARRAY_LEN(prog));
            uam_machine_run(g.m, cut);
            uam_snapshot *s = NULL;
            CHECK(uam_snapshot_take(g.m, &s) == UAM_OK, "taken at %llu", ULL(cut));
            uam_machine_run(g.m, 0);
            end_of(&g, e);
            CHECK(e->cycles == w->cycles && e->hash == w->hash && e->x5 == w->x5,
                  "cut at %llu: the run in two (%llu, %llx) is the whole (%llu, %llx)", ULL(cut),
                  ULL(e->cycles), ULL(e->hash), ULL(w->cycles), ULL(w->hash));
            tm_free(g.m);
            /* restored on a fresh bus-timed machine, run on */
            rig r = rig_new(&toy, &c, prog, UAM_ARRAY_LEN(prog));
            CHECK(uam_snapshot_restore(r.m, s) == UAM_OK, "restored");
            CHECK(uam_machine_run(r.m, 0) == UAM_STOP_HALT, "halts");
            end_of(&r, e);
            CHECK(e->cycles == w->cycles && e->hash == w->hash && e->x5 == w->x5
                  && e->reads == w->reads && e->writes == w->writes,
                  "cut at %llu: restored and run (%llu, %llx) to the whole's end (%llu, %llx)",
                  ULL(cut), ULL(e->cycles), ULL(e->hash), ULL(w->cycles), ULL(w->hash));
            uam_snapshot_free(s);
            tm_free(r.m);
        }
    }
    jit_on = false;
}

/* ---- the cost of an access at an offset ------------------------------------------------- */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void bench(void)
{
    /* a loop of four device accesses an instruction pass, at offsets where bus-timed */
    static tmpl b[2] = {
        { 6, { { S_LD, 2, 0, 0, 0, 0 }, { S_ST, 3, 0, 0, 0, 0 }, { S_ST, 5, 0, 1, 0, 0 } } },
        { 4, { { S_LD, 3, 0, 2, 0, 0 } } },
    };
    static const uint32_t loop[] = {
        INSN(O_ADDI, 1, 0x4000), INSN(O_ADDI, 2, 0x40),
        INSN(0, 0, 0), INSN(1, 0, 0), INSN(O_DBNZ, 1, -2),
        INSN(O_ADDI, 1, 0x4000), INSN(O_DBNZ, 2, -4), INSN(O_HALT, 0, 0),
    };
    T = b;
    for (int k = 0; k < 2; k++) {
        double t[2] = { 1e9, 1e9 };
        uint64_t nacc = 0;
        for (int rep = 0; rep < 5; rep++)
            for (int bus = 0; bus < 2; bus++) {
                jit_on = k;
                const cfg c = { .mul = 1, .div = 1, .bus = bus };
                rig g = rig_new(&toy, &c, loop, UAM_ARRAY_LEN(loop));
                const double a = now_s();
                uam_machine_run(g.m, 0);
                const double d = now_s() - a;
                if (d < t[bus])
                    t[bus] = d;
                nacc = g.p->reads + g.p->writes;
                tm_free(g.m);
            }
        printf("bench %s: %llu device accesses, %.2f ns each without bus timing, %.2f ns at "
               "offsets (%+.2f ns, best of 5)\n", k ? "jit" : "interpreter", ULL(nacc),
               t[0] / nacc * 1e9, t[1] / nacc * 1e9, (t[1] - t[0]) / nacc * 1e9);
    }
    jit_on = false;
}

int main(int argc, char **argv)
{
    toy_init();
    templates();
    if (argc > 1 && !strcmp(argv[1], "--bench")) {
        bench();
        return 0;
    }
    test_ir();
    test_refusals();
    test_offsets();
    test_ignored();
    test_snapshots();
    printf("test_bus_offsets: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
