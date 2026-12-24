/*
 * test_bus_offsets.c - Access offsets: bus timing's contract on the IR (ir.h, "An access's
 * offset"; REDESIGN 23.3, stage T1); due timers, the sample point and the "bus/HART"
 * record (23.4, stage T2); declared stalls and steals (23.4, stage T5).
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
 *     restored run goes on to the same end; their bytes those T1 saved (a pinned digest);
 * and T2's, with a timer device (timers armed by a write, a status read, callbacks that
 * raise or lower the hart's line, arm, re-arm or cancel a timer, write RAM, stop the
 * machine, send a link message) and the toy's interrupts (a line per bit of x31, taken
 * between instructions, its sample point g_sample cycles before an instruction's end):
 *   - the timer read: a timer expiring inside an instruction seen by a later access of it,
 *     not an earlier one, for every delay; one armed by the instruction's own write;
 *   - several due timers fired before one access in the scheduler's order; RAM accesses
 *     firing nothing; a callback arming another due inside the instruction, cancelling
 *     another, stopping the run (the instruction completes, the run goes on from there);
 *   - the sample point: a line raised by a timer at the boundary, by a timer fired at an
 *     access (stamped with its due time), by a device write at every cycle of the
 *     instruction, for sample points 0 to 3: held one instruction exactly when later than
 *     the end less the sample point; a rise and fall inside one instruction not taken;
 *   - cuts: by the time limit at every tick and the instruction limit at every
 *     instruction, ratios 1 and 2/3: no fire past the limit, the run in two the run whole,
 *     snapshots there (some holding a change) restored on a fresh machine going on to the
 *     whole run's end and log;
 *   - a passive timer invisible; a message sent from a callback in a world at the fire's
 *     time; a recording whose entries enter at device accesses, its replay agreeing;
 *   - interpreter = JIT on every case, and a hart without bus timing as today;
 * and T5's (the toy's steal_halts g_halts; the timer device stealing from a timer's
 * deadline, from a write's time and later; the probe stalling; both declaring the most
 * an access of theirs adds, uam_device_max_stall):
 *   - a steal armed before the run from every cycle of it, each kind of cycle halting or
 *     not (any; read and none-access; read only), with stalls and without, bus-timed and
 *     not: every access and the end where a model of the rule puts them; by hand, a steal
 *     at a write cycle that does not halt (the next read moves) and one that does, one at
 *     the last write (the next instruction moves), two at one cycle following each other;
 *     the refusals (unsealed, past UAM_HART_STEALS) and the instruction clock taking none;
 *   - steals armed by a timer's callback (from its deadline, at the access after it) and by
 *     the instruction's own write, for each kind of cycle halting; a hart without bus
 *     timing taking them at the boundary;
 *   - a steal while the hart waits: what is left of it at the wake (none once over);
 *   - cuts with stalls and steals at every tick and every instruction (ratios 1 and 2/3,
 *     and no bus timing): never past the limit, no fire past it, run on the whole run,
 *     restored on a fresh machine (snapshots with a steal pending among them) its end;
 *   - a passive timer beside them invisible; a world of two on exact time whose messages
 *     arrive at their time (no turn passed its grant); a recording with steals, its replay
 *     agreeing;
 *   - interpreter = JIT on every case.
 * `test_bus_offsets --bench` reports what an access at an offset costs on a loop of device
 * accesses (interpreter and JIT), against the same loop on a hart without bus timing, with
 * and without a periodic timer, dense and one device access every third instruction.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/backend.h"
#include "uam/exec.h"
#include "uam/host.h"
#include "uam/isa/riscv.h"
#include "uam/link.h"
#include "uam/machine_core.h"
#include "uam/record.h"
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
#define TDEV_BASE 0x9000u   /* the timer device (T2): 16 word registers */
#define RAM_DATA  0x2000u   /* data in RAM */

/* ---- the toy instruction set ---------------------------------------------------------- */

/* A template's step. */
enum { S_END, S_LD, S_ST, S_COST, S_COSTG, S_COSTT };
enum { F_PHYS = 1, F_GUARD = 2, F_RAM = 4, F_TDEV = 8 };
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
enum { O_ADDI = 0x80, O_XORI, O_DBNZ, O_HALT, O_SPIN, O_WAIT };
#define INSN(op, r, imm) ((uint32_t)(op) | (uint32_t)(r) << 8 | (uint32_t)((imm) & 0xffff) << 16)

static const tmpl *T;        /* the templates the toy runs */
static bool raw_aux;         /* the lifter writes aux itself, whatever the block */
static bool careless;        /* the lifter calls uam_bus_at not only behind uam_lift_bus */

#define R(n) (4u * (n))      /* rv32 x[n]'s offset in the register file */

static uam_ref lift_access(uam_builder *b, const step *s, uam_ref val)
{
    const unsigned flags = UAM_ACC_LE | (s->flags & F_PHYS ? UAM_ACC_PHYS : 0);
    const uint32_t addr = (s->flags & F_RAM ? RAM_DATA : s->flags & F_TDEV ? TDEV_BASE : DEV_BASE)
                        + 4u * s->slot;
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
        case O_WAIT:   /* (T5) waits for an interrupt, 1 + imm cycles */
            uam_cost(b, 1 + (imm & 7));
            uam_wait(b, uam_imm(b, pc + 4));
            return UAM_OK;
        case O_SPIN: {   /* in place while RAM word r is 0 (T2: a spin the run loop skips) */
            uam_cost(b, 2);
            uam_ref v = uam_ld(b, 32, UAM_ACC_LE, uam_imm(b, RAM_DATA + 4 * r), UAM_REF_NONE);
            uam_exit(b, uam_binop(b, UAM_OP_EQ, 32, v, uam_imm(b, 0)), uam_imm(b, pc),
                     UAM_EXIT_JUMP);
            uam_exit(b, UAM_REF_NONE, uam_imm(b, pc + 4), UAM_EXIT_JUMP);
            return UAM_OK;
        }
        default:
            return UAM_ERR_INVALID;
        }
    }
    uam_exit(b, UAM_REF_NONE, uam_imm(b, pc), UAM_EXIT_JUMP);
    return UAM_OK;
}

/* Its interrupts (T2): line n's level in bit n of x31; an interrupt is taken between
 * instructions while a line is high, counted in x28 with the low half of the cycles it was
 * taken at in x29, the line's bit cleared (the line taken), and logged (takes[]). Its
 * sample point is g_sample cycles before an instruction's end. */
typedef struct take { uint64_t icount, cycles; } take;
static take takes[256];
static unsigned n_takes;
static uint32_t g_sample;
static uint32_t g_halts = UAM_STEAL_ANY;   /* the cycles a steal halts (T5): every one */

static uint32_t toy_sample(const uam_cpu *cpu)
{
    (void)cpu;
    return g_sample;
}

static uint32_t toy_halts(const uam_cpu *cpu)
{
    (void)cpu;
    return g_halts;
}

static void toy_irq_input(uam_cpu *cpu, unsigned line, int level)
{
    const uint32_t v = (uint32_t)uam_cpu_reg_read(cpu, R(31), 32);
    uam_cpu_reg_write(cpu, R(31), 32, level ? v | 1u << line : v & ~(1u << line));
}

static bool toy_take(uam_cpu *cpu)
{
    const uint32_t v = (uint32_t)uam_cpu_reg_read(cpu, R(31), 32);
    if (!v)
        return false;
    cpu->waiting = false;   /* (O_WAIT's wait ends) */
    uam_cpu_reg_write(cpu, R(31), 32, v & (v - 1));
    uam_cpu_reg_write(cpu, R(28), 32, uam_cpu_reg_read(cpu, R(28), 32) + 1);
    uam_cpu_reg_write(cpu, R(29), 32, (uint32_t)cpu->cycles);
    if (n_takes < UAM_ARRAY_LEN(takes))
        takes[n_takes++] = (take){ cpu->icount, cpu->cycles };
    return true;
}

static uam_isa toy, toy_plain;   /* with schedules (bus_timing), and without */

static void toy_init(void)
{
    toy = uam_isa_rv32;
    toy.name = "toy";
    toy.lift = toy_lift;
    toy.irq_take = toy_take;
    toy.irq_input = toy_irq_input;
    toy.irq_sample = toy_sample;
    toy.steal_halts = toy_halts;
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

/* ---- the timer device (T2) ---------------------------------------------------------- */

/* Timers 0 to 3: a write of register k (k < 4) arms timer k at the time of the write plus
 * delay[k] root ticks; register 4 reads the timers that fired (bit k), 5 how many fires;
 * a write of 6 raises the hart's line 0, of 7 lowers it, of 10 and 11 the same for line 1;
 * a write of 12 steals g_wsteal cycles from the hart from the write's time, of 13 the same
 * from g_wsteal_at ticks after it (T5), of 14 nothing.
 * Each timer's callback sets its bit, counts, and does what act[k] says: raise or lower line 0, arm timer k + 1 at its
 * own deadline plus delay[k + 1], arm itself again at its deadline plus delay[k], write the
 * fire count into RAM, ask the machine to stop, steal g_tsteal cycles from its deadline on. Every access and fire is logged with its
 * time (an access's uam_device_now; a fire's clock, and its deadline): the test's, not
 * state. delay and act are the test's too. */
#define NT 4
enum { A_RAISE = 1, A_NEXT = 2, A_STOP = 4, A_RAM = 8, A_REARM = 16, A_LOWER = 32,
       A_CANCEL = 64, A_MSG = 128, A_STEAL = 256 };
enum { K_READ, K_WRITE, K_FIRE, K_RX };
#define RAM_FIRES (RAM_DATA + 0x40)
typedef struct tev { uint64_t t, when; uint8_t kind, slot; uint32_t val; } tev;

typedef struct tdev tdev;
typedef struct tkey { tdev *d; unsigned k; } tkey;
struct tdev {
    uam_device dev;
    uam_hart  *hart;
    uam_timer  t[NT];
    tkey       key[NT];
    uint64_t   delay[NT];
    unsigned   act[NT];
    uint32_t   fired, nfire;
    unsigned   n;
    tev        log[LOG_MAX];
    uam_link_port *port;   /* A_MSG: sends the fire count (the world's case) */
    uam_chardev   *cd;     /* a stream (the recorder's case): register 8 its next byte, 9 how
                            * many wait (of eight); a byte that comes raises line 0 */
    uint8_t    fifo[8];
    unsigned   nf;
    bool       rx_pending;   /* the test's: an entry came at rx_t, no read since */
    uint64_t   rx_t;
    unsigned   rx, rx_inside;   /* entries; ones a read at their time follows */
};

static void tlog(tdev *d, uint64_t t, uint64_t when, uint8_t kind, unsigned slot, uint32_t v)
{
    if (d->n < LOG_MAX)
        d->log[d->n++] = (tev){ t, when, kind, (uint8_t)slot, v };
}

static uam_clock *tclock(tdev *d)
{
    return uam_machine_clock(uam_brick_machine(&d->dev.brick));
}

static uint64_t g_tsteal, g_wsteal, g_wsteal_at;   /* the steals (T5): A_STEAL's, 12's, 13's delay */
static unsigned n_steal_refused;

static void tdev_fire(void *ctx)
{
    const tkey *key = ctx;
    tdev *d = key->d;
    const unsigned k = key->k;
    const uint64_t when = d->t[k].when;
    uam_machine *m = uam_brick_machine(&d->dev.brick);
    d->fired |= 1u << k;
    d->nfire++;
    tlog(d, uam_clock_now(tclock(d)), when, K_FIRE, k, d->nfire);
    if (d->act[k] & A_RAISE)
        uam_cpu_irq_sink(d->hart, 0, 1);
    if (d->act[k] & A_LOWER)
        uam_cpu_irq_sink(d->hart, 0, 0);
    if ((d->act[k] & A_NEXT) && k + 1 < NT)
        uam_clock_arm(tclock(d), &d->t[k + 1], when + d->delay[k + 1]);
    if (d->act[k] & A_REARM)
        uam_clock_arm(tclock(d), &d->t[k], when + d->delay[k]);
    if ((d->act[k] & A_CANCEL) && k + 1 < NT)
        uam_clock_cancel(tclock(d), &d->t[k + 1]);
    if ((d->act[k] & A_MSG) && d->port)
        uam_link_send(d->port, k, 0, UAM_LINK_DATA, &d->nfire, sizeof(d->nfire));
    if (d->act[k] & A_RAM)
        uam_space_write(uam_machine_space(m), RAM_FIRES, 4, UAM_ACC_LE, d->nfire);
    if (d->act[k] & A_STOP)
        uam_machine_stop(m, 7);
    if ((d->act[k] & A_STEAL) && uam_hart_steal(d->hart, when, g_tsteal) != UAM_OK)
        n_steal_refused++;
}

static uam_status tdev_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    tdev *d = UAM_CONTAINER_OF(dev, tdev, dev);
    (void)size;
    *val = off == 16 ? d->fired : off == 20 ? d->nfire : off == 36 ? d->nf : 0;
    if (off == 32 && d->nf) {
        *val = d->fifo[0];
        memmove(d->fifo, d->fifo + 1, --d->nf);
        uam_chardev_accept_input(d->cd);
    }
    tlog(d, uam_device_now(dev), 0, K_READ, (unsigned)(off / 4), (uint32_t)*val);
    if (d->rx_pending) {
        d->rx_inside += uam_device_now(dev) == d->rx_t;
        d->rx_pending = false;
    }
    return UAM_OK;
}

static uam_status tdev_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    tdev *d = UAM_CONTAINER_OF(dev, tdev, dev);
    (void)size;
    (void)val;
    const uint64_t now = uam_device_now(dev);
    const unsigned k = (unsigned)(off / 4);
    tlog(d, now, 0, K_WRITE, k, 0);
    if (k < NT)
        uam_clock_arm(tclock(d), &d->t[k], now + d->delay[k]);
    else if (k == 6 || k == 7)
        uam_cpu_irq_sink(d->hart, 0, k == 6);
    else if (k == 10 || k == 11)
        uam_cpu_irq_sink(d->hart, 1, k == 10);
    else if ((k == 12 || k == 13) && uam_hart_steal(d->hart, k == 12 ? now : now + g_wsteal_at, g_wsteal) != UAM_OK)
        n_steal_refused++;
    return UAM_OK;
}

static size_t tdev_can(void *ctx) { return sizeof(((tdev *)ctx)->fifo) - ((tdev *)ctx)->nf; }

static void tdev_rx(void *ctx, const uint8_t *b, size_t len)
{
    tdev *d = ctx;
    for (size_t i = 0; i < len && d->nf < sizeof(d->fifo); i++)
        d->fifo[d->nf++] = b[i];
    tlog(d, uam_clock_now(tclock(d)), 0, K_RX, 0, (uint32_t)len);
    d->rx++;
    d->rx_pending = true;
    d->rx_t = uam_clock_now(tclock(d));
    uam_cpu_irq_sink(d->hart, 0, 1);
}

static void tdev_seal(uam_brick *b)
{
    tdev *d = UAM_CONTAINER_OF(b, tdev, dev.brick);
    if (d->cd)
        uam_chardev_set_frontend(d->cd, tdev_can, tdev_rx, d);
}

static void tdev_save(uam_brick *b, uam_state_writer *w)
{
    tdev *d = UAM_CONTAINER_OF(b, tdev, dev.brick);
    uam_state_put_u32(w, d->fired);
    uam_state_put_u32(w, d->nfire);
    uam_state_put_u32(w, d->nf);
    uam_state_put_bytes(w, d->fifo, sizeof(d->fifo));
    for (unsigned k = 0; k < NT; k++)
        uam_state_put_timer(w, &d->t[k]);
}

static void tdev_restore(uam_brick *b, uam_state_reader *r)
{
    tdev *d = UAM_CONTAINER_OF(b, tdev, dev.brick);
    d->fired = uam_state_get_u32(r);
    d->nfire = uam_state_get_u32(r);
    d->nf = uam_state_get_u32(r) % (sizeof(d->fifo) + 1);
    uam_state_get_bytes(r, d->fifo, sizeof(d->fifo));
    for (unsigned k = 0; k < NT; k++)
        uam_state_get_timer(r, &d->t[k]);
    d->n = 0;
}

static const uam_device_ops tdev_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-bus-timers", .seal = tdev_seal,
               .save = tdev_save, .restore = tdev_restore },
    .read = tdev_read, .write = tdev_write,
};

/* ---- machines ------------------------------------------------------------------------ */

typedef struct rig {
    uam_machine *m;
    uam_hart    *h;
    probedev    *p;
    tdev        *t;    /* with_tdev: the timer device (T2) */
} rig;

static bool with_tdev;   /* rig_new places the timer device (T2's cases) */
static void (*before_seal)(rig *g);   /* and calls this before sealing (NULL: nothing) */
static uint64_t g_delay[NT];
static unsigned g_act[NT];
static uint64_t g_declare_t;   /* T5: the timer device declares this most a steal it arms takes */
static bool g_declare_p;       /* and the probe its stall */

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
    if (with_tdev) {
        g.t = uam_device_new(g.m, "timers", sizeof(tdev), &tdev_ops);
        g.t->hart = g.h;
        for (unsigned k = 0; k < NT; k++) {
            g.t->key[k] = (tkey){ g.t, k };
            uam_timer_init(&g.t->t[k], tdev_fire, &g.t->key[k]);
            g.t->delay[k] = g_delay[k];
            g.t->act[k] = g_act[k];
        }
        CHECK(uam_space_map_device(sp, &g.t->dev, TDEV_BASE, 0x40, NULL) == UAM_OK, "timers");
        if (g_declare_t)
            CHECK(uam_device_max_stall(&g.t->dev, g_declare_t) == UAM_OK, "the timers' declaration");
    }
    if (g_declare_p && c->stall)
        CHECK(uam_device_max_stall(&g.p->dev, c->stall) == UAM_OK, "the probe's declaration");
    if (c->mul) {
        uam_clock *cc = uam_cycle_clock(g.m, "hart0.cycles", uam_machine_clock(g.m), c->mul, c->div);
        CHECK(cc && uam_hart_set_clock(g.h, cc) == UAM_OK, "the hart on a cycle clock");
    }
    CHECK(uam_hart_set_bus_timing(g.h, c->bus) == UAM_OK, "bus timing %d", c->bus);
    if (before_seal)
        before_seal(&g);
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

/* FNV-1a over a snapshot's file: what a machine holding nothing must save as T1 did. */
static uint64_t snap_digest(const uam_snapshot *s, uint64_t h)
{
    const char *d = getenv("TMPDIR");
    char path[512];
    snprintf(path, sizeof(path), "%s/test_bus_offsets-XXXXXX", d && *d ? d : "/tmp");
    const int fd = mkstemp(path);
    CHECK(fd >= 0, "a temporary file");
    close(fd);
    CHECK(uam_snapshot_save(s, path) == UAM_OK, "saved");
    FILE *f = fopen(path, "rb");
    for (int c; f && (c = fgetc(f)) != EOF;)
        h = (h ^ (uint8_t)c) * 0x100000001b3ull;
    if (f)
        fclose(f);
    unlink(path);
    return h;
}

/* The digest of every snapshot test_snapshots takes, both executors, on the tree before T2
 * (8a9f6e9): a hart with bus timing that holds no interrupt change adds no record. */
#define T1_SNAPSHOTS 0x8059906e46b46f6dull

static void test_snapshots(void)
{
    uint64_t digest = 0xcbf29ce484222325ull;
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
            digest = snap_digest(s, digest);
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
    CHECK(digest == T1_SNAPSHOTS, "the snapshots of a machine holding nothing are T1's "
          "(digest %016llx, want %016llx)", ULL(digest), ULL(T1_SNAPSHOTS));
}

/* ---- T2: due timers, the sample point, the "bus/HART" record ---------------------------- */

/* A run's end and what it logged: the timer device's accesses and fires, the interrupts
 * taken. */
typedef struct t2end {
    uam_stop_reason why;
    uint64_t cycles, icount;
    uint32_t x5, x28, x29, x31, fired, nfire, ram;
    unsigned n, nt;
    tev      log[LOG_MAX];
    take     tk[256];
} t2end;

static void t2_end(const rig *g, uam_stop_reason why, t2end *e)
{
    e->why = why;
    e->cycles = uam_hart_cycles(g->h);
    e->icount = uam_hart_icount(g->h);
    e->x5 = reg(g, 5);
    e->x28 = reg(g, 28);
    e->x29 = reg(g, 29);
    e->x31 = reg(g, 31);
    e->fired = g->t->fired;
    e->nfire = g->t->nfire;
    uint64_t v = 0;
    uam_space_read(uam_machine_space(g->m), RAM_FIRES, 4, UAM_ACC_LE, &v);
    e->ram = (uint32_t)v;
    e->n = g->t->n;
    memcpy(e->log, g->t->log, sizeof(tev) * e->n);
    e->nt = n_takes;
    memcpy(e->tk, takes, sizeof(take) * n_takes);
}

static bool t2_same(const t2end *a, const t2end *b)
{
    return a->why == b->why && a->cycles == b->cycles && a->icount == b->icount && a->x5 == b->x5
        && a->x28 == b->x28 && a->x29 == b->x29 && a->x31 == b->x31 && a->fired == b->fired
        && a->nfire == b->nfire && a->ram == b->ram && a->n == b->n && a->nt == b->nt
        && !memcmp(a->log, b->log, sizeof(tev) * a->n) && !memcmp(a->tk, b->tk, sizeof(take) * a->nt);
}

/* A rig of the timer device's cases: the toy with `T`, g_delay, g_act and g_sample. */
static rig t2_rig(const cfg *c, const uint32_t *code, size_t n)
{
    with_tdev = true;
    n_takes = 0;
    rig g = rig_new(&toy, c, code, n);
    with_tdev = false;
    return g;
}

static t2end t2e[2];   /* the interpreter's, the JIT's */

/* Runs code on c, both executors, to its end (or stop); the two alike; t2e[] theirs. */
static void t2_both(const char *what, const cfg *c, const uint32_t *code, size_t n)
{
    for (int k = 0; k < 2; k++) {
        jit_on = k;
        rig g = t2_rig(c, code, n);
        const uam_stop_reason why = uam_machine_run(g.m, 0);
        t2_end(&g, why, &t2e[k]);
        if (jit_on) {
            uam_exec_stats st;
            uam_hart_get_stats(g.h, &st);
            CHECK(st.blocks_native > 0 && !st.blocks_interp, "%s: native", what);
        }
        tm_free(g.m);
    }
    jit_on = false;
    CHECK(t2_same(&t2e[0], &t2e[1]), "%s: the interpreter's run is the JIT's (cycles %llu %llu, "
          "%u and %u events, %u and %u interrupts)", what, ULL(t2e[0].cycles), ULL(t2e[1].cycles),
          t2e[0].n, t2e[1].n, t2e[0].nt, t2e[1].nt);
}

/* The reads of a run's log: their times and values. */
static unsigned t2_reads(const t2end *e, uint64_t *t, uint32_t *v, unsigned max)
{
    unsigned n = 0;
    for (unsigned i = 0; i < e->n && n < max; i++)
        if (e->log[i].kind == K_READ) {
            t[n] = e->log[i].t;
            v[n++] = e->log[i].val;
        }
    return n;
}

static void t2_reset_cfg(void)
{
    memset(g_delay, 0, sizeof(g_delay));
    memset(g_act, 0, sizeof(g_act));
    g_sample = 0;
    g_halts = UAM_STEAL_ANY;
    g_tsteal = g_wsteal = g_wsteal_at = 0;
    g_declare_t = 0;
    g_declare_p = false;
}

static const cfg c_bus = { .mul = 1, .div = 1, .bus = true, .verify = true };
static const cfg c_plain = { .mul = 1, .div = 1, .bus = false, .verify = true };

/* The timer read (REDESIGN 23.1's probe, its shape): a timer armed by a write expires inside
 * the next instruction, which reads its status twice; a third read is in the instruction
 * after. A bus-timed hart's read at or after the expiry sees it, one before does not; a hart
 * without bus timing reads at the instruction's end and its timer fires at the boundary
 * after (today's). And a timer that the instruction's own write arms, its deadline the
 * run loop never held (only the exit request its arming made says so), seen by its later
 * read. */
static void test_timer_read(void)
{
    static tmpl tr[3] = {
        { 4, { { S_ST, 3, F_TDEV, 0, 0, 0 } } },
        { 6, { { S_LD, 1, F_TDEV, 4, 0, 0 }, { S_LD, 4, F_TDEV, 4, 0, 0 } } },
        { 4, { { S_LD, 3, F_TDEV, 4, 0, 0 } } },
    };
    static const uint32_t code[] = { INSN(0, 0, 0), INSN(1, 0, 0), INSN(2, 0, 0), INSN(O_HALT, 0, 0) };
    T = tr;
    for (uint64_t d = 1; d <= 11; d++)
        for (int bus = 1; bus >= 0; bus--) {
            t2_reset_cfg();
            g_delay[0] = d;
            char w[80];
            snprintf(w, sizeof(w), "timer read, delay %llu%s", ULL(d), bus ? "" : ", no bus timing");
            t2_both(w, bus ? &c_bus : &c_plain, code, UAM_ARRAY_LEN(code));
            uint64_t t[4] = { 0 };
            uint32_t v[4] = { 0 };
            const unsigned n = t2_reads(&t2e[0], t, v, 4);
            /* bus-timed: the write at 3, reads at 5, 8 and 13; without: the write at 4, the
             * reads at 10, 10 and 14, the timer seen only from the boundary after it */
            const uint64_t due = bus ? 3 + d : 4 + d;
            const uint64_t at[3] = { bus ? 5u : 10u, bus ? 8u : 10u, bus ? 13u : 14u };
            const uint32_t want[3] = { bus ? due <= 5 : due <= 4, bus ? due <= 8 : due <= 4,
                                       bus ? due <= 13 : due <= 10 };
            CHECK(n == 3 && t[0] == at[0] && t[1] == at[1] && t[2] == at[2]
                  && v[0] == want[0] && v[1] == want[1] && v[2] == want[2],
                  "%s: due %llu, read %u at %llu %llu %llu: %u %u %u, want %u %u %u", w, ULL(due),
                  n, ULL(t[0]), ULL(t[1]), ULL(t[2]), v[0], v[1], v[2], want[0], want[1], want[2]);
        }
    /* armed by the instruction's own write (at 1), read at 5 */
    static tmpl ta[1] = { { 8, { { S_ST, 1, F_TDEV, 0, 0, 0 }, { S_LD, 5, F_TDEV, 4, 0, 0 } } } };
    static const uint32_t code2[] = { INSN(0, 0, 0), INSN(O_HALT, 0, 0) };
    T = ta;
    for (uint64_t d = 2; d <= 5; d++) {
        t2_reset_cfg();
        g_delay[0] = d;
        char w[80];
        snprintf(w, sizeof(w), "armed inside the instruction, delay %llu", ULL(d));
        t2_both(w, &c_bus, code2, UAM_ARRAY_LEN(code2));
        uint64_t t[2] = { 0 };
        uint32_t v[2] = { 0 };
        const unsigned n = t2_reads(&t2e[0], t, v, 2);
        CHECK(n == 1 && t[0] == 5 && v[0] == (1 + d <= 5), "%s: read at %llu: %u", w, ULL(t[0]), v[0]);
    }
    t2_reset_cfg();
}

/* Several timers due before one access fire before it, in the scheduler's order (by
 * deadline, ties in the order armed), at its time; on a hart without bus timing at the
 * boundary after. */
static void test_order(void)
{
    static tmpl to[2] = {
        { 4, { { S_ST, 0, F_TDEV, 0, 0, 0 }, { S_ST, 1, F_TDEV, 1, 0, 0 }, { S_ST, 2, F_TDEV, 2, 0, 0 } } },
        { 8, { { S_LD, 5, F_TDEV, 4, 0, 0 } } },
    };
    static const uint32_t code[] = { INSN(0, 0, 0), INSN(1, 0, 0), INSN(O_HALT, 0, 0) };
    T = to;
    for (int bus = 1; bus >= 0; bus--) {
        t2_reset_cfg();
        g_delay[0] = 7;
        g_delay[1] = 5;
        g_delay[2] = 4;
        t2_both(bus ? "order" : "order, no bus timing", bus ? &c_bus : &c_plain, code,
                UAM_ARRAY_LEN(code));
        const t2end *e = &t2e[0];
        /* bus-timed: written at 0, 1, 2 (due 7, 6, 6), read at 9: fired 1, 2, 0 at 9, then
         * the read sees all three; without: written at 4 (due 11, 9, 8), read at 12 seeing
         * none, then 2, 1, 0 fire at the boundary 12 */
        static const tev want_bus[7] = {
            { 0, 0, K_WRITE, 0, 0 }, { 1, 0, K_WRITE, 1, 0 }, { 2, 0, K_WRITE, 2, 0 },
            { 9, 6, K_FIRE, 1, 1 }, { 9, 6, K_FIRE, 2, 2 }, { 9, 7, K_FIRE, 0, 3 },
            { 9, 0, K_READ, 4, 7 },
        };
        static const tev want_plain[7] = {
            { 4, 0, K_WRITE, 0, 0 }, { 4, 0, K_WRITE, 1, 0 }, { 4, 0, K_WRITE, 2, 0 },
            { 12, 0, K_READ, 4, 0 },
            { 12, 8, K_FIRE, 2, 1 }, { 12, 9, K_FIRE, 1, 2 }, { 12, 11, K_FIRE, 0, 3 },
        };
        const tev *want = bus ? want_bus : want_plain;
        bool ok = e->n == 7;
        for (unsigned i = 0; ok && i < 7; i++)
            ok = e->log[i].t == want[i].t && e->log[i].when == want[i].when
              && e->log[i].kind == want[i].kind && e->log[i].slot == want[i].slot
              && e->log[i].val == want[i].val;
        CHECK(ok, "order%s: %u events; the fires in the scheduler's order before the read",
              bus ? "" : " (no bus timing)", e->n);
        if (!ok)
            for (unsigned i = 0; i < e->n; i++)
                fprintf(stderr, "  %u: t=%llu when=%llu kind=%u slot=%u val=%u\n", i,
                        ULL(e->log[i].t), ULL(e->log[i].when), e->log[i].kind, e->log[i].slot,
                        e->log[i].val);
    }
    t2_reset_cfg();
}

/* RAM and ROM accesses fire nothing: a timer due before a RAM access inside an
 * instruction fires at the device access after it (or at the boundary when none follows). */
static void test_ram_fires_nothing(void)
{
    static tmpl tr[2] = {
        { 4, { { S_ST, 3, F_TDEV, 0, 0, 0 } } },
        { 8, { { S_LD, 3, F_RAM, 0, 0, 0 }, { S_ST, 5, F_RAM, 1, 0, 0 }, { S_LD, 7, F_TDEV, 4, 0, 0 } } },
    };
    static tmpl tn[2] = {
        { 4, { { S_ST, 3, F_TDEV, 0, 0, 0 } } },
        { 8, { { S_LD, 3, F_RAM, 0, 0, 0 }, { S_ST, 5, F_RAM, 1, 0, 0 } } },
    };
    static const uint32_t code[] = { INSN(0, 0, 0), INSN(1, 0, 0), INSN(O_HALT, 0, 0) };
    for (int dev = 1; dev >= 0; dev--) {
        T = dev ? tr : tn;
        t2_reset_cfg();
        g_delay[0] = 2;   /* due 5: before the RAM read at 7 and the RAM write at 9 */
        t2_both(dev ? "RAM fires nothing" : "RAM fires nothing, no device access after", &c_bus,
                code, UAM_ARRAY_LEN(code));
        uint64_t at = 0;
        for (unsigned i = 0; i < t2e[0].n; i++)
            if (t2e[0].log[i].kind == K_FIRE)
                at = t2e[0].log[i].t;
        CHECK(t2e[0].nfire == 1 && at == (dev ? 11u : 12u), "RAM fires nothing%s: fired at %llu",
              dev ? "" : " (no device access after)", ULL(at));
    }
    t2_reset_cfg();
}

/* A callback that arms another timer due inside the same instruction: a later access of the
 * instruction fires it; one due past it fires at the boundary. */
static void test_arms_another(void)
{
    static tmpl tn[2] = {
        { 4, { { S_ST, 3, F_TDEV, 0, 0, 0 } } },
        { 8, { { S_LD, 2, F_TDEV, 4, 0, 0 }, { S_LD, 5, F_TDEV, 4, 0, 0 } } },
    };
    static const uint32_t code[] = { INSN(0, 0, 0), INSN(1, 0, 0), INSN(O_HALT, 0, 0) };
    T = tn;
    for (uint64_t d1 = 2; d1 <= 5; d1++) {
        t2_reset_cfg();
        g_delay[0] = 2;            /* due 5: fired at the read at 6 */
        g_act[0] = A_NEXT;
        g_delay[1] = d1;           /* due 5 + d1 */
        char w[80];
        snprintf(w, sizeof(w), "a callback arms another, %llu on", ULL(d1));
        t2_both(w, &c_bus, code, UAM_ARRAY_LEN(code));
        uint64_t t[2] = { 0 };
        uint32_t v[2] = { 0 };
        const unsigned n = t2_reads(&t2e[0], t, v, 2);
        const bool inside = 5 + d1 <= 9;
        CHECK(n == 2 && v[0] == 1 && v[1] == (inside ? 3u : 1u), "%s: reads %u and %u", w, v[0], v[1]);
        unsigned fires = 0;
        uint64_t f1 = 0;
        for (unsigned i = 0; i < t2e[0].n; i++)
            if (t2e[0].log[i].kind == K_FIRE && ++fires == 2)
                f1 = t2e[0].log[i].t;
        CHECK(fires == 2 && f1 == (inside ? 9u : 12u), "%s: the second fired at %llu", w, ULL(f1));
    }
    t2_reset_cfg();
}

/* A stop asked from a callback fired inside an instruction: the instruction completes (its
 * later access made), the run returns at its end, before the next; it goes on from there. */
static void test_stop(void)
{
    static tmpl ts[3] = {
        { 4, { { S_ST, 3, F_TDEV, 0, 0, 0 } } },
        { 8, { { S_LD, 2, F_TDEV, 4, 0, 0 }, { S_LD, 5, F_TDEV, 5, 0, 0 } } },
        { 4, { { S_LD, 0, F_TDEV, 4, 0, 0 } } },
    };
    static const uint32_t code[] = { INSN(0, 0, 0), INSN(1, 0, 0), INSN(2, 0, 0), INSN(O_HALT, 0, 0) };
    T = ts;
    t2end ends2[2];
    for (int k = 0; k < 2; k++) {
        jit_on = k;
        t2_reset_cfg();
        g_delay[0] = 2;
        g_act[0] = A_STOP;
        rig g = t2_rig(&c_bus, code, UAM_ARRAY_LEN(code));
        const uam_stop_reason why = uam_machine_run(g.m, 0);
        uint64_t t[4] = { 0 };
        uint32_t v[4] = { 0 };
        t2_end(&g, why, &t2e[k]);
        const unsigned n = t2_reads(&t2e[k], t, v, 4);
        CHECK(why == UAM_STOP_REQUEST && t2e[k].icount == 2 && t2e[k].cycles == 12 && n == 2
              && t[0] == 6 && t[1] == 9, "a stop from a callback at 6: %s at icount %llu, cycles "
              "%llu, %u reads (the instruction's two)", uam_stop_reason_str(why),
              ULL(t2e[k].icount), ULL(t2e[k].cycles), n);
        uam_machine_cancel_stop(g.m);
        const uam_stop_reason why2 = uam_machine_run(g.m, 0);
        t2_end(&g, why2, &ends2[k]);
        CHECK(why2 == UAM_STOP_HALT && t2_reads(&ends2[k], t, v, 4) == 3 && t[2] == 12,
              "and on from there (%s, the third read at %llu)", uam_stop_reason_str(why2), ULL(t[2]));
        tm_free(g.m);
    }
    jit_on = false;
    CHECK(t2_same(&t2e[0], &t2e[1]) && t2_same(&ends2[0], &ends2[1]),
          "a stop from a callback: the interpreter's runs are the JIT's");
    t2_reset_cfg();
}

static bool t2_same_end(const t2end *a, const t2end *b)
{
    return a->cycles == b->cycles && a->icount == b->icount && a->x5 == b->x5 && a->x28 == b->x28
        && a->x29 == b->x29 && a->x31 == b->x31 && a->fired == b->fired && a->nfire == b->nfire
        && a->ram == b->ram;
}

static t2end cp, cr;

/* The sample point: the toy samples its line s cycles before an instruction's end; line 0
 * rises inside the second instruction (cycles 4 to 10), by a timer that fires at the
 * boundary (no device access after it), by a timer fired at a device read at 9 (its stamp
 * the time it was due, not 9), or by a device write at 4 + o. Not past 10 - s: taken at the
 * boundary at 10 (after two instructions); past it: held, taken after the third. s = 0 is
 * today's (never held), and a hart without bus timing holds nothing whatever its model
 * says. A line that rises and falls back inside the instruction is not taken. */
static void test_sample_point(void)
{
    static tmpl tp[3];
    static uint32_t code[6];
    const tmpl t_arm = { 4, { { S_ST, 3, F_TDEV, 0, 0, 0 } } };
    const tmpl t_none = { 4, { { S_END, 0, 0, 0, 0, 0 } } };
    for (uint32_t s = 0; s <= 3; s++)
        for (int how = 0; how < 3; how++)
            for (unsigned x = 0; x < 6; x++)
                for (int bus = 1; bus >= 0; bus--) {
                    t2_reset_cfg();
                    g_sample = s;
                    uint64_t at;     /* the time of the rise (bus-timed) */
                    tp[0] = how == 2 ? t_none : t_arm;
                    if (how == 0) {          /* a timer, fired at the boundary 10 */
                        tp[1] = (tmpl){ 6, { { S_END, 0, 0, 0, 0, 0 } } };
                        g_delay[0] = 2 + x;  /* due 5 .. 10 */
                        at = 3 + g_delay[0];
                    } else if (how == 1) {   /* a timer, fired at the read at 9 */
                        if (x == 5)
                            continue;
                        tp[1] = (tmpl){ 6, { { S_LD, 5, F_TDEV, 4, 0, 0 } } };
                        g_delay[0] = 2 + x;  /* due 5 .. 9 */
                        at = 3 + g_delay[0];
                    } else {                 /* a write at 4 + x */
                        tp[1] = (tmpl){ 6, { { S_ST, (int8_t)x, F_TDEV, 6, 0, 0 } } };
                        at = 4 + x;
                    }
                    g_act[0] = A_RAISE;
                    T = tp;
                    code[0] = INSN(0, 0, 0);
                    code[1] = INSN(1, 0, 0);
                    code[2] = INSN(O_ADDI, 9, 1);
                    code[3] = INSN(O_ADDI, 9, 1);
                    code[4] = INSN(O_HALT, 0, 0);
                    char w[120];
                    snprintf(w, sizeof(w), "sample point %u, %s %llu%s", s,
                             how == 0 ? "a timer at the boundary, due" : how == 1
                             ? "a timer fired at the read at 9, due" : "a write at", ULL(at),
                             bus ? "" : ", no bus timing");
                    t2_both(w, bus ? &c_bus : &c_plain, code, 5);
                    /* without bus timing the arming write is at 4, a timer due one later */
                    const bool held = bus ? at > 10 - s : how != 2 && at + 1 > 10;
                    const t2end *e = &t2e[0];
                    CHECK(e->why == UAM_STOP_HALT && e->nt == 1 && e->tk[0].icount == (held ? 3u : 2u)
                          && e->tk[0].cycles == (held ? 11u : 10u),
                          "%s: taken after %llu instructions at %llu (%u taken), want %s", w,
                          ULL(e->nt ? e->tk[0].icount : 0), ULL(e->nt ? e->tk[0].cycles : 0),
                          e->nt, held ? "held" : "at the boundary");
                    if (!bus || how == 1)
                        continue;
                    /* cut after the instruction: a snapshot there (a "bus/HART" record
                     * exactly where a write's change will be held; a timer due at the
                     * boundary has not fired yet) restored on a fresh machine takes it
                     * where the whole run did */
                    for (int k = 0; k < 2; k++) {
                        jit_on = k;
                        rig g = t2_rig(&c_bus, code, 5);
                        uam_machine_run(g.m, 2);
                        const bool saves = uam_bus_saves(g.h->exec);
                        uam_snapshot *snap = NULL;
                        CHECK(uam_snapshot_take(g.m, &snap) == UAM_OK, "%s: a snapshot", w);
                        /* a reset drops what was held with the state it replaces */
                        CHECK(uam_machine_reset(g.m, 0) == UAM_OK && !g.h->exec->bt.stamped
                              && !g.h->exec->bt.held, "%s: reset, nothing held", w);
                        tm_free(g.m);
                        rig r = t2_rig(&c_bus, code, 5);
                        CHECK(uam_snapshot_restore(r.m, snap) == UAM_OK, "%s: restored", w);
                        n_takes = 0;
                        t2_end(&r, uam_machine_run(r.m, 0), &cr);
                        CHECK(saves == (held && how == 2) && cr.nt == 1 && cr.tk[0].icount == e->tk[0].icount
                              && cr.tk[0].cycles == e->tk[0].cycles && t2_same_end(&cr, e),
                              "%s: cut after two instructions (a record: %d), restored, taken "
                              "after %llu", w, saves, ULL(cr.nt ? cr.tk[0].icount : 0));
                        uam_snapshot_free(snap);
                        tm_free(r.m);
                    }
                    jit_on = false;
                }
    /* a hold before a spin the run loop would skip: the one instruction runs first (the
     * spin taken once, the interrupt after it), not the skip to the timer at 200 */
    tp[0] = (tmpl){ 4, { { S_ST, 3, F_TDEV, 0, 0, 0 } } };
    tp[1] = (tmpl){ 6, { { S_ST, 5, F_TDEV, 6, 0, 0 } } };
    T = tp;
    t2_reset_cfg();
    g_sample = 2;
    g_delay[0] = 200;
    g_act[0] = A_STOP;
    static const uint32_t spin_code[] = { INSN(0, 0, 0), INSN(1, 0, 0), INSN(O_SPIN, 4, 0),
                                          INSN(O_HALT, 0, 0) };
    t2_both("a hold before a spin", &c_bus, spin_code, UAM_ARRAY_LEN(spin_code));
    CHECK(t2e[0].nt >= 1 && t2e[0].tk[0].icount == 3 && t2e[0].tk[0].cycles == 12,
          "a hold before a spin: taken after %llu instructions at %llu",
          ULL(t2e[0].nt ? t2e[0].tk[0].icount : 0), ULL(t2e[0].nt ? t2e[0].tk[0].cycles : 0));
    /* and inside a spin the run loop is skipping: a timer due at the end of its 20th pass
     * (cycle 44) raises the line, held past one more pass (taken at 46), the stop at 300 */
    tp[0] = (tmpl){ 4, { { S_ST, 1, F_TDEV, 0, 0, 0 }, { S_ST, 2, F_TDEV, 1, 0, 0 } } };
    t2_reset_cfg();
    g_sample = 1;
    g_delay[0] = 43;
    g_act[0] = A_RAISE;
    g_delay[1] = 298;
    g_act[1] = A_STOP;
    static const uint32_t spin2[] = { INSN(0, 0, 0), INSN(O_SPIN, 4, 0), INSN(O_HALT, 0, 0) };
    t2_both("a hold inside a spin", &c_bus, spin2, UAM_ARRAY_LEN(spin2));
    CHECK(t2e[0].why == UAM_STOP_REQUEST && t2e[0].nt == 1 && t2e[0].tk[0].icount == 22
          && t2e[0].tk[0].cycles == 46, "a hold inside a spin: taken after %llu instructions at "
          "%llu (%u taken, %s)", ULL(t2e[0].nt ? t2e[0].tk[0].icount : 0),
          ULL(t2e[0].nt ? t2e[0].tk[0].cycles : 0), t2e[0].nt, uam_stop_reason_str(t2e[0].why));
    /* a fall late in the instruction holds nothing: line 1 raised at 5, line 0 (low)
     * lowered at 9, with a sample point of 2 */
    tp[0] = t_none;
    tp[1] = (tmpl){ 6, { { S_ST, 1, F_TDEV, 10, 0, 0 }, { S_ST, 5, F_TDEV, 7, 0, 0 } } };
    T = tp;
    t2_reset_cfg();
    g_sample = 2;
    t2_both("a late fall holds nothing", &c_bus, code, 5);
    CHECK(t2e[0].nt == 1 && t2e[0].tk[0].icount == 2, "a late fall holds nothing: taken after "
          "%llu instructions", ULL(t2e[0].nt ? t2e[0].tk[0].icount : 0));
    /* risen at 7 and fallen at 9 inside the instruction: not taken */
    tp[0] = t_none;
    tp[1] = (tmpl){ 6, { { S_ST, 3, F_TDEV, 6, 0, 0 }, { S_ST, 5, F_TDEV, 7, 0, 0 } } };
    T = tp;
    t2_reset_cfg();
    g_sample = 2;
    t2_both("a rise and a fall inside the instruction", &c_bus, code, 5);
    CHECK(t2e[0].nt == 0, "a rise and a fall inside the instruction: %u taken", t2e[0].nt);
    t2_reset_cfg();
}

/* A callback that cancels another timer due later inside the same instruction: it never
 * fires, at the access after nor at the boundary (bus-timed or not). */
static void test_cancel(void)
{
    static tmpl tc[2] = {
        { 4, { { S_ST, 3, F_TDEV, 0, 0, 0 }, { S_ST, 3, F_TDEV, 1, 0, 0 } } },
        { 6, { { S_LD, 2, F_TDEV, 4, 0, 0 }, { S_LD, 5, F_TDEV, 4, 0, 0 } } },
    };
    static const uint32_t code[] = { INSN(0, 0, 0), INSN(1, 0, 0), INSN(O_ADDI, 9, 1),
                                     INSN(O_HALT, 0, 0) };
    T = tc;
    for (int bus = 1; bus >= 0; bus--) {
        t2_reset_cfg();
        g_delay[0] = 2;        /* due 5 (bus-timed: fired at the read at 6) */
        g_act[0] = A_CANCEL;
        g_delay[1] = 4;        /* due 7 */
        t2_both(bus ? "a callback cancels another" : "a callback cancels another, no bus timing",
                bus ? &c_bus : &c_plain, code, UAM_ARRAY_LEN(code));
        uint64_t t[2] = { 0 };
        uint32_t v[2] = { 0 };
        const unsigned n = t2_reads(&t2e[0], t, v, 2);
        CHECK(t2e[0].nfire == 1 && t2e[0].fired == 1 && n == 2
              && v[0] == (bus ? 1u : 0u) && v[1] == v[0],
              "a callback cancels another%s: %u fired (%x), reads %u %u", bus ? "" : " (no bus "
              "timing)", t2e[0].nfire, t2e[0].fired, v[0], v[1]);
    }
    t2_reset_cfg();
}

/* ---- cuts: the time limit, runs in pieces, snapshots, a held change --------------------- */

/* A loop that keeps two periodic timers firing inside its instructions, one raising line 0
 * (lowered by a write), one writing RAM, with reads at offsets: what the cuts run. */
static tmpl tcut[3] = {
    { 4, { { S_ST, 1, F_TDEV, 0, 0, 0 }, { S_ST, 2, F_TDEV, 1, 0, 0 } } },
    { 6, { { S_LD, 1, F_TDEV, 4, 0, 0 }, { S_LD, 4, F_TDEV, 5, 0, 0 }, { S_ST, 5, F_TDEV, 7, 0, 0 } } },
    { 5, { { S_LD, 3, F_TDEV, 4, 0, 0 }, { S_ST, 4, F_RAM, 1, 0, 0 }, { S_COSTG, 0, 0, 0, 2, 6 } } },
};
static const uint32_t cut_code[] = {
    INSN(O_ADDI, 1, 30), INSN(0, 0, 0),
    INSN(1, 0, 0), INSN(2, 0, 0), INSN(O_ADDI, 6, 1), INSN(1, 0, 0), INSN(O_XORI, 6, 1),
    INSN(O_DBNZ, 1, -5),
    INSN(O_HALT, 0, 0),
};

static void cut_cfg(void)
{
    t2_reset_cfg();
    T = tcut;
    g_delay[0] = 7;
    g_act[0] = A_REARM | A_RAISE;
    g_delay[1] = 11;
    g_act[1] = A_REARM | A_RAM;
    g_sample = 2;
}

/* The tail of `whole`'s logs from (n, nt) on is what `part` logged. */
static bool t2_tail(const t2end *whole, unsigned n, unsigned nt, const t2end *part)
{
    return part->n == whole->n - n && part->nt == whole->nt - nt
        && !memcmp(part->log, whole->log + n, sizeof(tev) * part->n)
        && !memcmp(part->tk, whole->tk + nt, sizeof(take) * part->nt);
}


/* Cut by the time limit at every tick (by the instruction limit at every instruction): the
 * run stops at or before the limit, no timer due past it fired, what it logged is the whole
 * run's start; run on, the whole run; restored from a snapshot there on a fresh machine and
 * run on, the whole run's end and the rest of its log. */
static void test_cuts(void)
{
    const uint32_t ratio[2][2] = { { 1, 1 }, { 2, 3 } };
    for (unsigned rt = 0; rt < 2; rt++) {
        const cfg c = { .mul = ratio[rt][0], .div = ratio[rt][1], .bus = true, .verify = true };
        t2end whole[2];
        for (int k = 0; k < 2; k++) {
            jit_on = k;
            cut_cfg();
            rig g = t2_rig(&c, cut_code, UAM_ARRAY_LEN(cut_code));
            t2_end(&g, uam_machine_run(g.m, 0), &whole[k]);
            tm_free(g.m);
        }
        jit_on = false;
        CHECK(t2_same(&whole[0], &whole[1]) && whole[0].why == UAM_STOP_HALT && whole[0].nt > 10
              && whole[0].nfire > 40, "cuts %u/%u: the whole run, interpreter = JIT (%u interrupts, "
              "%u fires)", c.mul, c.div, whole[0].nt, whole[0].nfire);
        /* that some interrupt is held there: the same run sampling at the end takes them
         * elsewhere */
        {
            cut_cfg();
            g_sample = 0;
            rig g = t2_rig(&c, cut_code, UAM_ARRAY_LEN(cut_code));
            t2_end(&g, uam_machine_run(g.m, 0), &cp);
            tm_free(g.m);
            const bool differ = cp.nt != whole[0].nt
                             || memcmp(cp.tk, whole[0].tk, sizeof(take) * cp.nt);
            CHECK(differ, "cuts %u/%u: sampling 2 cycles before the end takes interrupts "
                  "elsewhere than at the end (%u and %u)", c.mul, c.div, whole[0].nt, cp.nt);
        }
        const uint64_t end_tick = m_tick(whole[0].cycles, c.mul, c.div);
        for (int k = 0; k < 2; k++) {
            jit_on = k;
            unsigned bad_limit = 0, bad_fire = 0, bad_log = 0, bad_on = 0, bad_restore = 0, n = 0;
            unsigned held_snaps = 0;
            for (uint64_t lim = 1; lim < end_tick; lim++, n++) {
                cut_cfg();
                rig g = t2_rig(&c, cut_code, UAM_ARRAY_LEN(cut_code));
                uam_machine_set_max_time(g.m, lim);
                t2_end(&g, uam_machine_run(g.m, 0), &cp);
                if (cp.why != UAM_STOP_TIME_LIMIT || m_tick(cp.cycles, c.mul, c.div) > lim)
                    bad_limit++;
                for (unsigned i = 0; i < cp.n; i++)
                    if (cp.log[i].kind == K_FIRE && cp.log[i].when > lim)
                        bad_fire++;
                if (!t2_tail(&cp, 0, 0, &cp) || cp.n > whole[k].n
                    || memcmp(cp.log, whole[k].log, sizeof(tev) * cp.n)
                    || memcmp(cp.tk, whole[k].tk, sizeof(take) * cp.nt))
                    bad_log++;
                const unsigned n0 = cp.n, nt0 = cp.nt;
                held_snaps += uam_bus_saves(g.h->exec);
                uam_snapshot *snap = NULL;
                CHECK(uam_snapshot_take(g.m, &snap) == UAM_OK, "a snapshot at %llu", ULL(lim));
                uam_machine_set_max_time(g.m, 0);
                t2_end(&g, uam_machine_run(g.m, 0), &cp);
                if (!t2_same(&cp, &whole[k]))
                    bad_on++;
                tm_free(g.m);
                cut_cfg();
                rig r = t2_rig(&c, cut_code, UAM_ARRAY_LEN(cut_code));
                CHECK(uam_snapshot_restore(r.m, snap) == UAM_OK, "restored at %llu", ULL(lim));
                n_takes = 0;
                t2_end(&r, uam_machine_run(r.m, 0), &cr);
                if (!t2_same_end(&cr, &whole[k]) || !t2_tail(&whole[k], n0, nt0, &cr))
                    bad_restore++;
                uam_snapshot_free(snap);
                tm_free(r.m);
            }
            CHECK(!bad_limit && !bad_fire && !bad_log && !bad_on && !bad_restore,
                  "cuts %u/%u by the time limit at %u ticks: %u past the limit, %u fires past "
                  "it, %u logs not the whole's start, %u runs on not the whole, %u restores "
                  "not its end", c.mul, c.div, n, bad_limit, bad_fire, bad_log, bad_on, bad_restore);
            unsigned bad = 0;
            for (uint64_t ic = 1; ic < whole[k].icount; ic++) {
                cut_cfg();
                rig g = t2_rig(&c, cut_code, UAM_ARRAY_LEN(cut_code));
                uam_machine_run(g.m, ic);
                const unsigned n0 = g.t->n, nt0 = n_takes;
                held_snaps += uam_bus_saves(g.h->exec);
                uam_snapshot *snap = NULL;
                uam_snapshot_take(g.m, &snap);
                t2_end(&g, uam_machine_run(g.m, 0), &cp);
                bad += !t2_same(&cp, &whole[k]);
                tm_free(g.m);
                cut_cfg();
                rig r = t2_rig(&c, cut_code, UAM_ARRAY_LEN(cut_code));
                uam_snapshot_restore(r.m, snap);
                n_takes = 0;
                t2_end(&r, uam_machine_run(r.m, 0), &cr);
                bad += !t2_same_end(&cr, &whole[k]) || !t2_tail(&whole[k], n0, nt0, &cr);
                uam_snapshot_free(snap);
                tm_free(r.m);
            }
            CHECK(!bad, "cuts %u/%u by the instruction limit at %llu instructions: %u differ",
                  c.mul, c.div, ULL(whole[k].icount - 1), bad);
            CHECK(held_snaps > 0, "cuts %u/%u: some snapshots taken while a change is held "
                  "or stamped (%u)", c.mul, c.div, held_snaps);
            if (!k)
                printf("  cuts %u/%u: %u snapshots carried a bus record\n", c.mul, c.div, held_snaps);
        }
        jit_on = false;
    }
    t2_reset_cfg();
}

/* A passive timer on a bus-timed hart is invisible: the guest's run with one firing every
 * few ticks is the run without it, on both executors, and it fires at each multiple of its
 * period (none skipped, none twice), never at a device access (its list is not the one the
 * accesses fire from). */
typedef struct passive { uam_timer t; rig *g; uint64_t n, bad, last; } passive;

static void passive_fire(void *ctx)
{
    passive *p = ctx;
    const tdev *d = p->g->t;
    (void)d;
    if (p->n && p->t.when != p->last + 3)
        p->bad++;
    p->last = p->t.when;
    p->n++;
}

static void test_passive(void)
{
    for (int k = 0; k < 2; k++) {
        jit_on = k;
        cut_cfg();
        rig g = t2_rig(&c_bus, cut_code, UAM_ARRAY_LEN(cut_code));
        t2_end(&g, uam_machine_run(g.m, 0), &cr);
        tm_free(g.m);
        cut_cfg();
        g = t2_rig(&c_bus, cut_code, UAM_ARRAY_LEN(cut_code));
        passive p = { .g = &g };
        uam_timer_init(&p.t, passive_fire, &p);
        CHECK(uam_clock_arm_passive(uam_machine_clock(g.m), &p.t, 3) == UAM_OK, "passive");
        t2_end(&g, uam_machine_run(g.m, 0), &cp);
        uam_clock_cancel_passive(uam_machine_clock(g.m), &p.t);
        tm_free(g.m);
        CHECK(t2_same(&cp, &cr) && p.n >= cr.cycles / 3 - 1 && !p.bad,
              "a passive timer every 3 ticks: the run is the run without (%llu and %llu "
              "cycles), %llu fires, %llu out of place", ULL(cp.cycles), ULL(cr.cycles),
              ULL(p.n), ULL(p.bad));
    }
    jit_on = false;
    t2_reset_cfg();
}

/* A message sent from a callback in a world: machine "main" (the toy) sends one over the
 * world's hub at each fire of its timer, the hub keeping exact time; machine "b" logs when
 * each arrives. A bus-timed hart's fire at a device access inside an instruction sends at
 * that access's time (the callback's time, uam_device_now); a hart without bus timing at the
 * boundary after. Each message arrives one latency later, interpreter = JIT. */
#define MSG_MAX 256
typedef struct rxdev {
    uam_device dev;
    uam_clock *clock;
    unsigned   n;
    uint64_t   time[MSG_MAX], tick[MSG_MAX];
    uint32_t   val[MSG_MAX];
} rxdev;
static rxdev *g_rx;

static bool rx_can(void *ctx) { (void)ctx; return true; }

static void rx_msg(void *ctx, const uam_link_msg *msg)
{
    rxdev *d = ctx;
    if (d->n < MSG_MAX && msg->len == 4) {
        d->time[d->n] = msg->time;
        d->tick[d->n] = uam_clock_now(d->clock);
        memcpy(&d->val[d->n], msg->data, 4);
        d->n++;
    }
}

static const uam_device_ops rx_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-bus-rx", .flags = UAM_BRICK_STATELESS },
};

static void world_before_seal(rig *g)
{
    uam_world *w = uam_machine_world(g->m);
    CHECK(uam_link_hub_set_config(uam_world_link_hub(w),
                                  &(uam_link_hub_config){ .sync = UAM_LINK_EXACT }) == UAM_OK,
          "the hub keeps exact time");
    CHECK(uam_clock_set_hz(uam_machine_clock(g->m), 1000000000u) == UAM_OK, "1 ns ticks");
    g->t->port = uam_machine_add_link_port(g->m, "net", "wire", 50000);   /* 50 ns */
    uam_machine *b = uam_machine_new(w, "b");
    CHECK(g->t->port && b && uam_machine_add_hart(b, "hart0", &uam_isa_rv32)
          && uam_space_map_ram(uam_machine_space(b), "ram", 0, 0x2000) == UAM_OK, "machine b");
    static const uint32_t spin = 0x6F;   /* j . */
    uam_space_write(uam_machine_space(b), 0x1000, 4, UAM_ACC_LE, spin);
    g_rx = uam_device_new(b, "rx", sizeof(rxdev), &rx_ops);
    g_rx->clock = uam_machine_clock(b);
    uam_link_port *port = uam_machine_add_link_port(b, "net", "wire", 50000);
    CHECK(g_rx && port, "b's port");
    uam_link_port_set_frontend(port, rx_can, rx_msg, NULL, g_rx);
    CHECK(uam_clock_set_hz(uam_machine_clock(b), 1000000000u) == UAM_OK, "b's ticks");
    uam_machine_set_reset_pc(b, 0x1000);
}

/* steals (T5): the cuts' run with stalls and steals (cut5_cfg), the machine never past its
 * grant (a message sent past it would arrive late) */
static void cut5_cfg(void);
static tmpl tcut5[4];
static const uint32_t cut5_code[10];

static void test_world(bool steals)
{
    static const cfg cs_bus = { .mul = 1, .div = 1, .bus = true, .stall = 2, .verify = true };
    static const cfg cs_plain = { .mul = 1, .div = 1, .bus = false, .stall = 2, .verify = true };
    for (int bus = 1; bus >= 0; bus--) {
        uint64_t times[2][MSG_MAX];
        unsigned nm[2] = { 0, 0 };
        for (int k = 0; k < 2; k++) {
            jit_on = k;
            if (steals)
                cut5_cfg();
            else
                cut_cfg();
            g_act[0] |= A_MSG;
            g_act[1] |= A_MSG;
            before_seal = world_before_seal;
            rig g = steals ? t2_rig(bus ? &cs_bus : &cs_plain, cut5_code, UAM_ARRAY_LEN(cut5_code))
                           : t2_rig(bus ? &c_bus : &c_plain, cut_code, UAM_ARRAY_LEN(cut_code));
            before_seal = NULL;
            uam_world *w = uam_machine_world(g.m);
            uam_world_run(w, uam_machine_world_span(g.m, 4000));
            t2_end(&g, uam_world_reason(w, 0), &t2e[k]);
            /* every fire's message, at the fire's time plus the latency */
            unsigned bad = 0, i = 0;
            for (unsigned e = 0; e < t2e[k].n && i < g_rx->n; e++) {
                const tev *ev = &t2e[k].log[e];
                if (ev->kind != K_FIRE)
                    continue;
                bad += g_rx->time[i] != ev->t * 1000 + 50000 || g_rx->val[i] != ev->val
                    || g_rx->tick[i] != ev->t + 50;
                i++;
            }
            CHECK(t2e[k].why == UAM_STOP_HALT && g_rx->n > 20 && i == g_rx->n && !bad,
                  "a world%s%s: %s, %u messages, %u not at their fire's time plus 50 ns",
                  bus ? "" : " (no bus timing)", steals ? " with steals" : "",
                  uam_stop_reason_str(t2e[k].why), g_rx->n, bad);
            nm[k] = g_rx->n;
            memcpy(times[k], g_rx->time, sizeof(uint64_t) * g_rx->n);
            tm_free(g.m);
        }
        jit_on = false;
        CHECK(t2_same(&t2e[0], &t2e[1]) && nm[0] == nm[1]
              && !memcmp(times[0], times[1], sizeof(uint64_t) * nm[0]),
              "a world%s%s: the interpreter's run is the JIT's", bus ? "" : " (no bus timing)",
              steals ? " with steals" : "");
    }
    t2_reset_cfg();
}

/* The recorder and the replayer: a live stream's bytes enter the timer device from the
 * recorder's timers, raising line 0, on a bus-timed hart whose loop reads the device at
 * offsets; the recorder's timers are due inside instructions too and fire at their device
 * accesses, as the replayer's do at the same points. The replay agrees (every digest
 * equal) and makes the same accesses, fires and interrupts. */
typedef struct live { uam_chardev cd; uint64_t rng; unsigned polls, given; } live;

static size_t live_write(uam_chardev *cd, const void *buf, size_t len)
{
    (void)cd; (void)buf;
    return len;
}

static int live_fd(uam_chardev *cd) { (void)cd; return -1; }

static void live_poll(uam_chardev *cd)
{
    live *l = UAM_CONTAINER_OF(cd, live, cd);
    l->polls++;
    /* live: what it gives depends on the host's clock */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    l->rng = (l->rng ^ (uint64_t)ts.tv_nsec) * 0x9E3779B97F4A7C15ull;
    if ((l->rng >> 60) % 3 && l->polls % 2)   /* every second poll at least */
        return;
    uint8_t buf[5];
    const size_t n = 1 + (l->rng >> 40) % 5;
    for (size_t i = 0; i < n; i++)
        buf[i] = (uint8_t)(l->rng >> (8 * i));
    l->given++;
    uam_stream_input(&cd->backend, uam_backend_now(&cd->backend), buf, n);
}

static const uam_chardev_ops live_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "chardev-test-bus-live",
                            .flags = UAM_BRICK_NONDETERMINISTIC } },
    .write = live_write, .fd = live_fd, .poll = live_poll,
};

static live *g_live;
static const char *g_log;
static bool g_replay;
static uam_recorder *g_rec;
static uam_replayer *g_rep;

static void rec_before_seal(rig *g)
{
    uam_world *w = uam_machine_world(g->m);
    CHECK(uam_clock_set_hz(uam_machine_clock(g->m), 1000000u) == UAM_OK, "the clock");
    g_live = uam_chardev_new(w, "tty", sizeof(live), &live_ops);
    CHECK(g_live, "the stream");
    g->t->cd = &g_live->cd;
    if (g_replay)
        CHECK((g_rep = uam_world_add_replayer(w, "rep", g_log)) != NULL, "the replayer");
    else
        CHECK((g_rec = uam_world_add_recorder(w, "rec", g_log)) != NULL, "the recorder");
}

static tmpl trec[3] = {
    { 5, { { S_LD, 1, F_TDEV, 9, 0, 0 }, { S_LD, 3, F_TDEV, 8, 0, 0 }, { S_ST, 4, F_RAM, 2, 0, 0 } } },
    { 3, { { S_LD, 2, F_TDEV, 4, 0, 0 } } },
    { 4, { { S_ST, 1, F_TDEV, 12, 0, 0 }, { S_LD, 2, 0, 0, 0, 0 }, { S_ST, 3, F_TDEV, 13, 0, 0 } } },
};
static const uint32_t rec_code[] = {
    INSN(O_ADDI, 9, 1), INSN(0, 0, 0), INSN(1, 0, 0), INSN(O_DBNZ, 1, -2), INSN(O_HALT, 0, 0),
};
/* with steals (T5): a write stealing from its time and one 6 ticks later, a stalled read */
static const uint32_t rec_steal_code[] = {
    INSN(O_ADDI, 9, 1), INSN(0, 0, 0), INSN(2, 0, 0), INSN(1, 0, 0), INSN(O_DBNZ, 1, -3), INSN(O_HALT, 0, 0),
};

static void rec_cfg(bool steals)
{
    t2_reset_cfg();
    T = trec;
    g_sample = 2;
    if (steals) {
        g_wsteal = 3;
        g_wsteal_at = 6;
        g_declare_t = 3;
        g_declare_p = true;
    }
}

#define REC_END 1000000

static void test_recorder(bool steals)
{
    static const cfg cs_bus = { .mul = 1, .div = 1, .bus = true, .stall = 1, .verify = true };
    const char *d = getenv("TMPDIR");
    char log[512];
    snprintf(log, sizeof(log), "%s/test_bus_offsets-rec-%d.log", d && *d ? d : "/tmp", (int)getpid());
    g_log = log;
    for (int k = 0; k < 2; k++) {
        jit_on = k;
        static t2end rec, rep;
        uint64_t entries = 0;
        for (int replay = 0; replay < 2; replay++) {
            rec_cfg(steals);
            g_replay = replay;
            g_rec = NULL;
            g_rep = NULL;
            before_seal = rec_before_seal;
            rig g = steals ? t2_rig(&cs_bus, rec_steal_code, UAM_ARRAY_LEN(rec_steal_code))
                           : t2_rig(&c_bus, rec_code, UAM_ARRAY_LEN(rec_code));
            before_seal = NULL;
            uam_world *w = uam_machine_world(g.m);
            uam_host *host = uam_host_create();
            CHECK(host && uam_host_add_chardev(host, &g_live->cd) == UAM_OK
                  && uam_host_attach(host, w) == UAM_OK, "the host loop");
            if (!replay) {
                CHECK(uam_recorder_watch_all(g_rec) == 1, "the stream watched");
                CHECK(uam_recorder_begin(g_rec, UAM_RECORD_POWER_ON) == UAM_OK, "begin");
                uam_machine_set_max_time(g.m, REC_END);
                t2_end(&g, uam_machine_run(g.m, 0), &rec);
                entries = uam_recorder_entries(g_rec);
                CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
                /* entries entered at a device access inside an instruction: the read
                 * right after an entry is at its time (every access is at an offset of 1
                 * or more, so one after a boundary's entry is later) */
                const unsigned inside = g.t->rx_inside, rx = g.t->rx;
                CHECK(inside > 0, "recorded: %u of %u entries entered at a device access", inside, rx);
                if (!k)
                    printf("  recorder%s: %u of %u entries entered at a device access\n",
                           steals ? " with steals" : "", inside, rx);
                CHECK(rec.why == UAM_STOP_TIME_LIMIT && entries > 10 && rec.nt > 10,
                      "recorded: %s, %llu entries, %u interrupts (%u polls)",
                      uam_stop_reason_str(rec.why), ULL(entries), rec.nt, g_live->polls);
            } else {
                char why[300] = "";
                CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK,
                      "begin: %s", why);
                t2_end(&g, uam_machine_run(g.m, 0), &rep);
                uam_replay_result res;
                uam_replayer_result(g_rep, &res);
                CHECK(res.agree && res.have_digests && res.entered == entries,
                      "the replay agrees (%s; %llu of %llu entries)", res.why, ULL(res.entered),
                      ULL(entries));
                CHECK(t2_same(&rec, &rep), "the replay makes the recording's accesses, fires "
                      "and interrupts (%u and %u events, %u and %u interrupts)", rec.n, rep.n,
                      rec.nt, rep.nt);
            }
            uam_host_destroy(host);
            tm_free(g.m);
        }
    }
    jit_on = false;
    unlink(log);
    t2_reset_cfg();
}

/* ---- stalls and steals (T5, REDESIGN 23.4) ------------------------------------------------ */

/* The model of a straight run of templates (no dynamic costs, accesses in the order of their
 * offsets, at offsets) ending in a HALT, with a steal of n cycles from cycle f armed before it:
 * a bus-timed hart takes it at the first cycle at or after f that halts (an access of a kind
 * g_halts names, or, where it names OTHER, a cycle before an access that is none), else at the
 * instruction's end; a hart without bus timing at the first boundary at or after f. Each
 * device access stalls `stall` cycles. The device accesses' cycles and kinds, and the end. */
typedef struct smod { uint64_t end; unsigned n; uint64_t t[64]; uint8_t w[64]; } smod;

static void steal_model(const uint8_t *ops, unsigned nops, bool bus, uint64_t f, uint64_t n,
                        uint64_t stall, smod *o)
{
    uint64_t t = 0;
    bool pending = n != 0;
    o->n = 0;
    for (unsigned i = 0; i < nops; i++) {
        if (pending && f <= t) {
            t += n;
            pending = false;
        }
        if (ops[i] == O_HALT) {
            t++;
            break;
        }
        const tmpl *tp = &T[ops[i]];
        uint64_t shift = 0;
        for (const step *s = tp->s; s->kind != S_END; s++) {
            const bool w = s->kind == S_ST;
            uint64_t a = t + (bus ? (uint64_t)s->off : tp->cost) + shift;
            if (bus && pending && f <= a) {
                if ((f < a && (g_halts & UAM_STEAL_OTHER)) || (g_halts & (w ? UAM_STEAL_WRITE : UAM_STEAL_READ))) {
                    shift += n;
                    a += n;
                    pending = false;
                } else {
                    f = a + 1;
                }
            }
            if (s->flags & F_RAM)
                continue;
            if (o->n < 64) {
                o->t[o->n] = a;
                o->w[o->n++] = w;
            }
            shift += stall;
        }
        t += tp->cost + shift;
    }
    o->end = t;
}

static tmpl t5a[3] = {
    { 8, { { S_LD, 1, 0, 0, 0, 0 }, { S_ST, 3, 0, 1, 0, 0 }, { S_LD, 5, 0, 2, 0, 0 }, { S_ST, 6, 0, 3, 0, 0 } } },
    { 5, { { S_ST, 0, 0, 4, 0, 0 }, { S_ST, 1, 0, 4, 0, 0 }, { S_LD, 4, 0, 5, 0, 0 } } },
    { 4, { { S_LD, 2, F_RAM, 1, 0, 0 }, { S_ST, 3, 0, 6, 0, 0 } } },
};
static const uint8_t t5a_ops[] = { 0, 1, 2, 0, O_HALT };
static const uint32_t t5a_code[] = { INSN(0, 0, 0), INSN(1, 0, 0), INSN(2, 0, 0), INSN(0, 0, 0), INSN(O_HALT, 0, 0) };

/* One run of `code` on c with a steal of n cycles from root tick f armed after sealing: its
 * probe log and end in *e. */
static void steal_run(const cfg *c, const uint32_t *code, size_t ncode, uint64_t f, uint64_t n, ending *e)
{
    rig g = rig_new(&toy, c, code, ncode);
    if (n)
        CHECK(uam_hart_steal(g.h, f, n) == UAM_OK && uam_hart_steal_pending(g.h) == n, "the steal armed");
    CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT, "halts");
    end_of(&g, e);
    CHECK(!uam_hart_steal_pending(g.h), "the steal taken");
    tm_free(g.m);
}

/* A steal armed before the run, from every cycle of it, on each kind of cycle a model may
 * halt on, with stalls and without, on a bus-timed hart and one without bus timing: every
 * access and the end where the model puts them; the interpreter's run the JIT's. */
static void test_steal_moves(void)
{
    static const uint32_t halts[3] = { UAM_STEAL_ANY, UAM_STEAL_READ | UAM_STEAL_OTHER, UAM_STEAL_READ };
    static const char *const hname[3] = { "any", "read+other", "read" };
    T = t5a;
    unsigned cases = 0, bad_model = 0, bad_ij = 0;
    for (int bus = 1; bus >= 0; bus--)
        for (unsigned h = 0; h < 3; h++)
            for (uint64_t stall = 0; stall <= 2; stall += 2) {
                g_halts = halts[h];
                smod none;
                steal_model(t5a_ops, sizeof t5a_ops, bus, 0, 0, stall, &none);
                for (uint64_t f = 0; f <= none.end; f++) {
                    const uint64_t n = 3 + f % 2;
                    const cfg c = { .mul = 1, .div = 1, .bus = bus, .stall = stall, .verify = true };
                    smod m;
                    steal_model(t5a_ops, sizeof t5a_ops, bus, f, n, stall, &m);
                    if (f == none.end)   /* (after the HALT began: never taken) */
                        continue;
                    for (int k = 0; k < 2; k++) {
                        jit_on = k;
                        steal_run(&c, t5a_code, UAM_ARRAY_LEN(t5a_code), f, n, &ends[k]);
                    }
                    jit_on = false;
                    cases++;
                    bool ok = ends[0].cycles == m.end && ends[0].n == m.n;
                    for (unsigned i = 0; ok && i < m.n; i++)
                        ok = ends[0].log[i].t == m.t[i] && ends[0].log[i].write == m.w[i];
                    if (!ok && !bad_model++)
                        CHECK(false, "a steal of %llu from %llu (%s, %s, stall %llu): end %llu, the "
                              "model's %llu; access 0 at %llu, the model's %llu", ULL(n), ULL(f),
                              bus ? "bus-timed" : "no bus timing", hname[h], ULL(stall), ULL(ends[0].cycles),
                              ULL(m.end), ULL(ends[0].log[0].t), ULL(m.t[0]));
                    if (!same_end(&ends[0], &ends[1]) && !bad_ij++)
                        CHECK(false, "a steal of %llu from %llu (%s, %s): the interpreter's run is not "
                              "the JIT's (%llu, %llu)", ULL(n), ULL(f), bus ? "bus-timed" : "no bus timing",
                              hname[h], ULL(ends[0].cycles), ULL(ends[1].cycles));
                }
            }
    CHECK(cases > 200 && !bad_model && !bad_ij, "steals from every cycle: %u runs, %u not the model's, "
          "%u where the JIT differs", cases, bad_model, bad_ij);
    /* cut by the time limit at every tick, nothing declared (the steal armed before the run
     * is foreseen by its cycles): never past the limit, run on the whole run */
    unsigned cuts = 0, bad_cut = 0;
    for (int bus = 1; bus >= 0; bus--)
        for (unsigned h = 0; h < 3; h += 2)
            for (uint64_t f = 0; f < 25; f += 3) {
                g_halts = halts[h];
                const cfg c = { .mul = 1, .div = 1, .bus = bus, .verify = true };
                for (int k = 0; k < 2; k++) {
                    jit_on = k;
                    steal_run(&c, t5a_code, UAM_ARRAY_LEN(t5a_code), f, 5, &ends[0]);
                    for (uint64_t lim = 1; lim < ends[0].cycles; lim++) {
                        rig g = rig_new(&toy, &c, t5a_code, UAM_ARRAY_LEN(t5a_code));
                        uam_hart_steal(g.h, f, 5);
                        uam_machine_set_max_time(g.m, lim);
                        const uam_stop_reason why = uam_machine_run(g.m, 0);
                        bad_cut += why != UAM_STOP_TIME_LIMIT || uam_hart_cycles(g.h) > lim;
                        uam_machine_set_max_time(g.m, 0);
                        uam_machine_run(g.m, 0);
                        end_of(&g, &ends[1]);
                        bad_cut += !same_end(&ends[0], &ends[1]);
                        tm_free(g.m);
                        cuts++;
                    }
                }
                jit_on = false;
            }
    CHECK(!bad_cut, "a steal armed before the run, nothing declared, cut at every tick: %u of %u past the "
          "limit or not the whole run", bad_cut, cuts);
    /* by hand: a steal due at a write cycle (template 0's at 3) */
    const cfg cb = { .mul = 1, .div = 1, .bus = true, .verify = true };
    g_halts = UAM_STEAL_READ | UAM_STEAL_OTHER;   /* the write does not halt: the read at 5 moves */
    steal_run(&cb, t5a_code, UAM_ARRAY_LEN(t5a_code), 3, 3, &ends[0]);
    CHECK(ends[0].log[1].t == 3 && ends[0].log[2].t == 8 && ends[0].log[3].t == 9,
          "a steal at a write cycle where writes do not halt: the write at 3 (%llu), the read at 8 "
          "(%llu)", ULL(ends[0].log[1].t), ULL(ends[0].log[2].t));
    g_halts = UAM_STEAL_ANY;   /* the write halts: it moves */
    steal_run(&cb, t5a_code, UAM_ARRAY_LEN(t5a_code), 3, 3, &ends[0]);
    CHECK(ends[0].log[1].t == 6 && ends[0].log[2].t == 8, "a steal at a write cycle where writes halt: "
          "the write at 6 (%llu)", ULL(ends[0].log[1].t));
    /* a write at 6 the last access, writes not halting: the next instruction moves */
    g_halts = UAM_STEAL_READ;
    steal_run(&cb, t5a_code, UAM_ARRAY_LEN(t5a_code), 6, 3, &ends[0]);
    CHECK(ends[0].log[3].t == 6 && ends[0].log[4].t == 11, "a steal at the last write: taken at the "
          "boundary (the write at %llu, the next instruction's first at %llu)", ULL(ends[0].log[3].t),
          ULL(ends[0].log[4].t));
    /* two steals at one cycle follow each other */
    {
        rig g = rig_new(&toy, &cb, t5a_code, UAM_ARRAY_LEN(t5a_code));
        CHECK(uam_hart_steal(g.h, 1, 2) == UAM_OK && uam_hart_steal(g.h, 1, 3) == UAM_OK
              && uam_hart_steal_pending(g.h) == 5, "two steals");
        uam_machine_run(g.m, 0);
        end_of(&g, &ends[0]);
        tm_free(g.m);
        CHECK(ends[0].log[0].t == 6 && ends[0].log[1].t == 8, "two steals at one cycle: the read at 6 (%llu)",
              ULL(ends[0].log[0].t));
    }
    /* the refusals: unsealed, past UAM_HART_STEALS; the instruction clock takes none */
    {
        uam_machine *m = tm_new(&toy);
        CHECK(uam_hart_steal(uam_machine_hart(m, 0), 0, 1) == UAM_ERR_SEALED, "a steal before sealing");
        tm_free(m);
        rig g = rig_new(&toy, &cb, t5a_code, UAM_ARRAY_LEN(t5a_code));
        unsigned ok = 0;
        for (unsigned i = 0; i < UAM_HART_STEALS + 1; i++)
            ok += uam_hart_steal(g.h, 100 + i, 1) == UAM_OK;
        CHECK(ok == UAM_HART_STEALS, "%u steals pending at most (%u taken)", UAM_HART_STEALS, ok);
        tm_free(g.m);
        const cfg ci = { 0 };
        g = rig_new(&toy_plain, &ci, t5a_code, UAM_ARRAY_LEN(t5a_code));
        CHECK(uam_hart_steal(g.h, 0, 5) == UAM_OK && !uam_hart_steal_pending(g.h), "the instruction clock "
              "takes no steal");
        tm_free(g.m);
    }
    t2_reset_cfg();
}

/* Steals a device arms: from a timer's callback (at its deadline, the callback running at the
 * device access after it), from the instruction's own write (from the write's time), for later
 * (the next instruction). */
static void test_steal_armed(void)
{
    static tmpl ts[2] = {
        { 8, { { S_ST, 1, F_TDEV, 0, 0, 0 }, { S_LD, 4, 0, 0, 0, 0 }, { S_LD, 6, F_TDEV, 5, 0, 0 },
               { S_ST, 7, 0, 1, 0, 0 } } },
        { 8, { { S_ST, 2, F_TDEV, 12, 0, 0 }, { S_LD, 5, 0, 0, 0, 0 }, { S_ST, 6, 0, 1, 0, 0 } } },
    };
    static const uint8_t ops0[] = { 0, O_HALT };
    static const uint32_t code0[] = { INSN(0, 0, 0), INSN(O_HALT, 0, 0) };
    static const uint32_t code1[] = { INSN(1, 0, 0), INSN(1, 0, 0), INSN(O_HALT, 0, 0) };
    T = ts;
    for (int bus = 1; bus >= 0; bus--)
        for (uint64_t d = 1; d <= 6; d++) {
            t2_reset_cfg();
            T = ts;
            g_delay[0] = d;
            g_act[0] = A_STEAL;
            g_tsteal = 2;
            char w[80];
            snprintf(w, sizeof(w), "a steal from a timer due at %llu%s", ULL(1 + d), bus ? "" : ", no bus timing");
            if (!bus) {
                /* fired at the boundary at its deadline (after the write at 8, one-cycle
                 * instructions), the steal taken there: the end two cycles later */
                static const uint32_t codep[] = {
                    INSN(0, 0, 0), INSN(O_ADDI, 6, 1), INSN(O_ADDI, 6, 1), INSN(O_ADDI, 6, 1), INSN(O_ADDI, 6, 1),
                    INSN(O_ADDI, 6, 1), INSN(O_ADDI, 6, 1), INSN(O_ADDI, 6, 1), INSN(O_ADDI, 6, 1), INSN(O_HALT, 0, 0),
                };
                t2_both(w, &c_plain, codep, UAM_ARRAY_LEN(codep));
                CHECK(t2e[0].cycles == 8 + 8 + 1 + 2 && t2e[0].nfire == 1 && t2e[0].log[t2e[0].n - 1].t == 8 + d,
                      "%s: fired at %llu, the end %llu (want 19)", w, ULL(t2e[0].log[t2e[0].n - 1].t),
                      ULL(t2e[0].cycles));
                continue;
            }
            t2_both(w, &c_bus, code0, UAM_ARRAY_LEN(code0));
            /* the model, the steal from the timer's deadline (the model's accesses include the
             * timer device's: only the probe's compared) */
            const uint64_t due = 1 + d;
            smod m;
            steal_model(ops0, sizeof ops0, true, due, 2, 0, &m);
            /* the probe's accesses: the model's 2nd and 4th */
            const uint64_t want_r = m.t[1], want_w = m.t[3];
            uint64_t got_r = 0, got_w = 0;
            {
                jit_on = false;
                rig g = t2_rig(&c_bus, code0, UAM_ARRAY_LEN(code0));
                uam_machine_run(g.m, 0);
                got_r = g.p->log[0].t;
                got_w = g.p->log[1].t;
                CHECK(g.t->nfire == 1, "%s: fired", w);
                tm_free(g.m);
            }
            CHECK(got_r == want_r && got_w == want_w && t2e[0].cycles == m.end && !n_steal_refused,
                  "%s: the probe's read at %llu (the model's %llu), write at %llu (%llu), end %llu (%llu)",
                  w, ULL(got_r), ULL(want_r), ULL(got_w), ULL(want_w), ULL(t2e[0].cycles), ULL(m.end));
        }
    /* from the instruction's own write at 2, 3 cycles; the next instruction's the same */
    static const struct { uint32_t halts; uint64_t r, w, end; } own[3] = {
        { UAM_STEAL_ANY, 8, 9, 11 },     /* taken at 2, after the write */
        { UAM_STEAL_READ, 8, 9, 11 },    /* at the read at 5 */
        { UAM_STEAL_WRITE, 5, 9, 11 },   /* at the write at 6 */
    };
    for (unsigned i = 0; i < 3; i++) {
        t2_reset_cfg();
        T = ts;
        g_halts = own[i].halts;
        g_wsteal = 3;
        char w[80];
        snprintf(w, sizeof(w), "a steal from the instruction's own write (halts %u)", own[i].halts);
        t2_both(w, &c_bus, code1, UAM_ARRAY_LEN(code1));
        rig g = t2_rig(&c_bus, code1, UAM_ARRAY_LEN(code1));
        uam_machine_run(g.m, 0);
        CHECK(g.p->n == 4 && g.p->log[0].t == own[i].r && g.p->log[1].t == own[i].w
              && g.p->log[2].t == own[i].end + own[i].r && g.p->log[3].t == own[i].end + own[i].w
              && uam_hart_cycles(g.h) == 2 * own[i].end + 1,
              "%s: the read at %llu, the write at %llu (want %llu %llu), end %llu", w, ULL(g.p->log[0].t),
              ULL(g.p->log[1].t), ULL(own[i].r), ULL(own[i].w), ULL(uam_hart_cycles(g.h)));
        tm_free(g.m);
    }
    t2_reset_cfg();
}

/* The cuts' run with stalls and steals: the probe stalls each access 2 cycles; the timer
 * device steals 2 cycles from timer 0's deadline (every 7 ticks, raising line 0), 3 from a
 * write of 12 (now) and of 13 (14 ticks later: pending at many boundaries); both declare the
 * most an access of theirs takes (uam_device_max_stall). */
static tmpl tcut5[4] = {
    { 4, { { S_ST, 1, F_TDEV, 0, 0, 0 }, { S_ST, 2, F_TDEV, 1, 0, 0 } } },
    { 6, { { S_LD, 1, F_TDEV, 4, 0, 0 }, { S_LD, 2, 0, 0, 0, 0 }, { S_LD, 4, F_TDEV, 5, 0, 0 },
           { S_ST, 5, F_TDEV, 7, 0, 0 } } },
    { 5, { { S_LD, 2, F_TDEV, 12, 0, 0 }, { S_ST, 3, F_TDEV, 12, 0, 0 }, { S_ST, 4, F_RAM, 1, 0, 0 },
           { S_COSTG, 0, 0, 0, 2, 6 } } },
    { 3, { { S_ST, 0, F_TDEV, 13, 0, 0 }, { S_ST, 2, 0, 1, 0, 0 } } },
};
static const uint32_t cut5_code[10] = {
    INSN(O_ADDI, 1, 24), INSN(0, 0, 0),
    INSN(1, 0, 0), INSN(2, 0, 0), INSN(O_ADDI, 6, 1), INSN(3, 0, 0), INSN(1, 0, 0), INSN(O_XORI, 6, 1),
    INSN(O_DBNZ, 1, -6),
    INSN(O_HALT, 0, 0),
};

static void cut5_cfg(void)
{
    cut_cfg();
    T = tcut5;
    g_act[0] |= A_STEAL;
    g_tsteal = 2;
    g_wsteal = 3;
    g_wsteal_at = 14;
    g_declare_t = 2 + 3;   /* a fire's and a write's at one access */
    g_declare_p = true;
}

/* As test_cuts, with stalls and steals, on a bus-timed hart (1/1, 2/3) and one without bus
 * timing: cut by the time limit at every tick, never past it; run on, the whole run; restored
 * on a fresh machine (snapshots taken while a steal is pending among them), its end. */
static void test_steal_cuts(void)
{
    static const cfg cs[3] = {
        { .mul = 1, .div = 1, .bus = true, .stall = 2, .verify = true },
        { .mul = 2, .div = 3, .bus = true, .stall = 2, .verify = true },
        { .mul = 1, .div = 1, .bus = false, .stall = 2, .verify = true },
    };
    for (unsigned ci = 0; ci < 3; ci++) {
        const cfg *c = &cs[ci];
        t2end whole[2];
        for (int k = 0; k < 2; k++) {
            jit_on = k;
            cut5_cfg();
            rig g = t2_rig(c, cut5_code, UAM_ARRAY_LEN(cut5_code));
            t2_end(&g, uam_machine_run(g.m, 0), &whole[k]);
            tm_free(g.m);
        }
        jit_on = false;
        char w[64];
        snprintf(w, sizeof(w), "steal cuts %u/%u%s", c->mul, c->div, c->bus ? "" : " (no bus timing)");
        /* the steals moved it: the run without them ends earlier */
        {
            cut5_cfg();
            g_tsteal = g_wsteal = 0;
            rig g = t2_rig(c, cut5_code, UAM_ARRAY_LEN(cut5_code));
            t2_end(&g, uam_machine_run(g.m, 0), &cp);
            tm_free(g.m);
            CHECK(whole[0].cycles > cp.cycles + 100, "%s: the steals take time (%llu, without %llu)", w,
                  ULL(whole[0].cycles), ULL(cp.cycles));
        }
        CHECK(t2_same(&whole[0], &whole[1]) && whole[0].why == UAM_STOP_HALT && whole[0].nt > 10
              && whole[0].nfire > 20 && !n_steal_refused, "%s: the whole run, interpreter = JIT (%u "
              "interrupts, %u fires, %llu cycles)", w, whole[0].nt, whole[0].nfire, ULL(whole[0].cycles));
        const uint64_t end_tick = m_tick(whole[0].cycles, c->mul, c->div);
        for (int k = 0; k < 2; k++) {
            jit_on = k;
            unsigned bad_limit = 0, bad_fire = 0, bad_log = 0, bad_on = 0, bad_restore = 0, n = 0;
            unsigned pending_snaps = 0, max_over = 0;
            for (uint64_t lim = 1; lim < end_tick; lim++, n++) {
                cut5_cfg();
                rig g = t2_rig(c, cut5_code, UAM_ARRAY_LEN(cut5_code));
                uam_machine_set_max_time(g.m, lim);
                t2_end(&g, uam_machine_run(g.m, 0), &cp);
                const uint64_t at = m_tick(cp.cycles, c->mul, c->div);
                if (cp.why != UAM_STOP_TIME_LIMIT || at > lim) {
                    bad_limit++;
                    if (at > lim && at - lim > max_over)
                        max_over = (unsigned)(at - lim);
                }
                for (unsigned i = 0; i < cp.n; i++)
                    if (cp.log[i].kind == K_FIRE && cp.log[i].when > lim)
                        bad_fire++;
                if (cp.n > whole[k].n || memcmp(cp.log, whole[k].log, sizeof(tev) * cp.n)
                    || memcmp(cp.tk, whole[k].tk, sizeof(take) * cp.nt))
                    bad_log++;
                const unsigned n0 = cp.n, nt0 = cp.nt;
                pending_snaps += uam_hart_steal_pending(g.h) != 0;
                uam_snapshot *snap = NULL;
                CHECK(uam_snapshot_take(g.m, &snap) == UAM_OK, "a snapshot at %llu", ULL(lim));
                uam_machine_set_max_time(g.m, 0);
                t2_end(&g, uam_machine_run(g.m, 0), &cp);
                if (!t2_same(&cp, &whole[k]))
                    bad_on++;
                tm_free(g.m);
                cut5_cfg();
                rig r = t2_rig(c, cut5_code, UAM_ARRAY_LEN(cut5_code));
                CHECK(uam_snapshot_restore(r.m, snap) == UAM_OK, "restored at %llu", ULL(lim));
                n_takes = 0;
                t2_end(&r, uam_machine_run(r.m, 0), &cr);
                if (!t2_same_end(&cr, &whole[k]) || !t2_tail(&whole[k], n0, nt0, &cr))
                    bad_restore++;
                uam_snapshot_free(snap);
                tm_free(r.m);
            }
            CHECK(!bad_limit && !bad_fire && !bad_log && !bad_on && !bad_restore,
                  "%s by the time limit at %u ticks: %u past the limit (by up to %u), %u fires past "
                  "it, %u logs not the whole's start, %u runs on not the whole, %u restores not its "
                  "end", w, n, bad_limit, max_over, bad_fire, bad_log, bad_on, bad_restore);
            CHECK(pending_snaps > 0, "%s: some snapshots taken while a steal is pending (%u)", w, pending_snaps);
            if (!k)
                printf("  %s: %u cuts, %u snapshots with a steal pending\n", w, n, pending_snaps);
            unsigned bad = 0;
            for (uint64_t ic = 1; ic < whole[k].icount; ic++) {
                cut5_cfg();
                rig g = t2_rig(c, cut5_code, UAM_ARRAY_LEN(cut5_code));
                uam_machine_run(g.m, ic);
                const unsigned n0 = g.t->n, nt0 = n_takes;
                uam_snapshot *snap = NULL;
                uam_snapshot_take(g.m, &snap);
                t2_end(&g, uam_machine_run(g.m, 0), &cp);
                bad += !t2_same(&cp, &whole[k]);
                tm_free(g.m);
                cut5_cfg();
                rig r = t2_rig(c, cut5_code, UAM_ARRAY_LEN(cut5_code));
                uam_snapshot_restore(r.m, snap);
                n_takes = 0;
                t2_end(&r, uam_machine_run(r.m, 0), &cr);
                bad += !t2_same_end(&cr, &whole[k]) || !t2_tail(&whole[k], n0, nt0, &cr);
                uam_snapshot_free(snap);
                tm_free(r.m);
            }
            CHECK(!bad, "%s by the instruction limit at %llu instructions: %u differ", w,
                  ULL(whole[k].icount - 1), bad);
        }
        jit_on = false;
    }
    t2_reset_cfg();
}

/* A passive timer beside stalls and steals is invisible, as test_passive. */
static void test_steal_passive(void)
{
    for (int k = 0; k < 2; k++) {
        jit_on = k;
        cut5_cfg();
        rig g = t2_rig(&c_bus, cut5_code, UAM_ARRAY_LEN(cut5_code));
        t2_end(&g, uam_machine_run(g.m, 0), &cr);
        tm_free(g.m);
        cut5_cfg();
        g = t2_rig(&c_bus, cut5_code, UAM_ARRAY_LEN(cut5_code));
        passive p = { .g = &g };
        uam_timer_init(&p.t, passive_fire, &p);
        CHECK(uam_clock_arm_passive(uam_machine_clock(g.m), &p.t, 3) == UAM_OK, "passive");
        t2_end(&g, uam_machine_run(g.m, 0), &cp);
        uam_clock_cancel_passive(uam_machine_clock(g.m), &p.t);
        tm_free(g.m);
        CHECK(t2_same(&cp, &cr) && p.n >= cr.cycles / 3 - 1 && !p.bad,
              "with steals, a passive timer every 3 ticks: the run is the run without (%llu and %llu "
              "cycles), %llu fires, %llu out of place", ULL(cp.cycles), ULL(cr.cycles), ULL(p.n), ULL(p.bad));
    }
    jit_on = false;
    t2_reset_cfg();
}

/* A steal armed for the time a hart waits (O_WAIT, woken by timer 0's interrupt at 21): what
 * is left of it when the hart wakes is taken then (all of it over: none); one due after the
 * wake as on a hart that runs. Cut at every tick: never past the limit, run on and restored
 * the whole run. */
static void test_steal_wait(void)
{
    static tmpl tw[2] = { { 4, { { S_ST, 1, F_TDEV, 0, 0, 0 } } }, { 4, { { S_LD, 2, 0, 0, 0, 0 } } } };
    static const uint32_t code[] = { INSN(0, 0, 0), INSN(O_WAIT, 0, 0), INSN(1, 0, 0), INSN(O_HALT, 0, 0) };
    static const struct { uint64_t f, read, end; } c[] = {
        { 8, 23, 26 },    /* over while it waits */
        { 15, 25, 28 },   /* 2 left at the wake */
        { 18, 28, 31 },   /* 5 left */
        { 21, 31, 34 },   /* from the wake */
        { 25, 23, 34 },   /* after the read: at the boundary after it */
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(c); i++) {
        for (int k = 0; k < 2; k++) {
            jit_on = k;
            t2_reset_cfg();
            T = tw;
            g_delay[0] = 20;
            g_act[0] = A_RAISE;
            rig g = t2_rig(&c_bus, code, UAM_ARRAY_LEN(code));
            CHECK(uam_hart_steal(g.h, c[i].f, 8) == UAM_OK, "the steal");
            const uam_stop_reason why = uam_machine_run(g.m, 0);
            CHECK(why == UAM_STOP_HALT && g.p->n == 1 && g.p->log[0].t == c[i].read && uam_hart_cycles(g.h) == c[i].end
                  && n_takes == 1 && !uam_hart_steal_pending(g.h),
                  "a steal of 8 from %llu, the hart waiting from 5 to 21 (%s): %s, the read at %llu (want %llu), "
                  "the end %llu (want %llu)", ULL(c[i].f), k ? "jit" : "interpreter", uam_stop_reason_str(why),
                  ULL(g.p->n ? g.p->log[0].t : 0), ULL(c[i].read), ULL(uam_hart_cycles(g.h)), ULL(c[i].end));
            const uint64_t end = uam_hart_cycles(g.h);
            tm_free(g.m);
            unsigned bad = 0;
            for (uint64_t lim = 1; lim < end; lim++) {
                t2_reset_cfg();
                T = tw;
                g_delay[0] = 20;
                g_act[0] = A_RAISE;
                rig a = t2_rig(&c_bus, code, UAM_ARRAY_LEN(code));
                uam_hart_steal(a.h, c[i].f, 8);
                uam_machine_set_max_time(a.m, lim);
                const uam_stop_reason w1 = uam_machine_run(a.m, 0);
                bad += w1 != UAM_STOP_TIME_LIMIT || uam_hart_cycles(a.h) > lim;
                uam_snapshot *snap = NULL;
                uam_snapshot_take(a.m, &snap);
                uam_machine_set_max_time(a.m, 0);
                uam_machine_run(a.m, 0);
                bad += uam_hart_cycles(a.h) != end || a.p->n != 1 || a.p->log[0].t != c[i].read;
                tm_free(a.m);
                t2_reset_cfg();
                T = tw;
                g_delay[0] = 20;
                g_act[0] = A_RAISE;
                rig r = t2_rig(&c_bus, code, UAM_ARRAY_LEN(code));
                bad += uam_snapshot_restore(r.m, snap) != UAM_OK;
                uam_machine_run(r.m, 0);
                bad += uam_hart_cycles(r.h) != end || (c[i].read > lim && (r.p->n != 1 || r.p->log[0].t != c[i].read));
                uam_snapshot_free(snap);
                tm_free(r.m);
            }
            CHECK(!bad, "a steal of 8 from %llu, the hart waiting (%s): cut at every tick, %u differ", ULL(c[i].f),
                  k ? "jit" : "interpreter", bad);
        }
    }
    /* a steal a timer arms for a cycle inside the wait instruction (after its last access,
     * fired at its end): taken before the hart waits, so the whole of it (30 cycles past the
     * wake's interrupt at 21) and not what is left at the wake */
    {
        static tmpl tw2[2] = { { 6, { { S_ST, 1, F_TDEV, 0, 0, 0 }, { S_ST, 2, F_TDEV, 1, 0, 0 } } },
                               { 4, { { S_LD, 2, 0, 0, 0, 0 } } } };
        static const uint32_t code2[] = { INSN(0, 0, 0), INSN(O_WAIT, 0, 2), INSN(1, 0, 0), INSN(O_HALT, 0, 0) };
        for (int k = 0; k < 2; k++) {
            jit_on = k;
            t2_reset_cfg();
            T = tw2;
            g_delay[0] = 20;
            g_act[0] = A_RAISE;
            g_delay[1] = 5;   /* due at 7, the wait instruction 6 to 9 */
            g_act[1] = A_STEAL;
            g_tsteal = 30;
            rig g = t2_rig(&c_bus, code2, UAM_ARRAY_LEN(code2));
            uam_machine_run(g.m, 0);
            CHECK(g.p->n == 1 && g.p->log[0].t == 9 + 30 + 2 && uam_hart_cycles(g.h) == 9 + 30 + 4 + 1,
                  "a steal due inside the wait instruction (%s): the read at %llu (want 41), the end %llu",
                  k ? "jit" : "interpreter", ULL(g.p->n ? g.p->log[0].t : 0), ULL(uam_hart_cycles(g.h)));
            tm_free(g.m);
        }
    }
    jit_on = false;
    t2_reset_cfg();
}

/* ---- the cost of an access at an offset ------------------------------------------------- */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* One row: `loop` on the toy, best of `reps` runs each without bus timing and at offsets;
 * `period` > 0: the timer device placed, its timer 0 firing every `period` cycles. */
static void bench_row(const char *what, const tmpl *t, const uint32_t *loop, size_t n,
                      uint64_t period, int reps)
{
    T = t;
    for (int k = 0; k < 2; k++) {
        double best[2] = { 1e9, 1e9 };
        uint64_t nacc = 0, fires = 0;
        for (int rep = 0; rep < reps; rep++)
            for (int bus = 0; bus < 2; bus++) {
                jit_on = k;
                const cfg c = { .mul = 1, .div = 1, .bus = bus };
                t2_reset_cfg();
                g_delay[0] = period;
                g_act[0] = A_REARM;
                with_tdev = period != 0;
                rig g = rig_new(&toy, &c, loop, n);
                with_tdev = false;
                if (period)
                    uam_clock_arm(uam_machine_clock(g.m), &g.t->t[0], period);
                const double a = now_s();
                uam_machine_run(g.m, 0);
                const double d = now_s() - a;
                if (d < best[bus])
                    best[bus] = d;
                nacc = g.p->reads + g.p->writes;
                fires = period ? g.t->nfire : 0;
                tm_free(g.m);
            }
        printf("bench %-11s %-11s: %llu device accesses, %llu timer fires, %.2f ns each "
               "without bus timing, %.2f ns at offsets (%+.2f ns, %+.1f %%, best of %d)\n",
               k ? "jit" : "interpreter", what, ULL(nacc), ULL(fires), best[0] / nacc * 1e9,
               best[1] / nacc * 1e9, (best[1] - best[0]) / nacc * 1e9,
               (best[1] / best[0] - 1) * 100, reps);
    }
    jit_on = false;
    t2_reset_cfg();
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
    /* device-heavy as REDESIGN 23.14 sizes it: one device read every third instruction */
    static tmpl h[1] = { { 4, { { S_LD, 2, 0, 0, 0, 0 } } } };
    static const uint32_t heavy[] = {
        INSN(O_ADDI, 1, 0x4000), INSN(O_ADDI, 2, 0x40),
        INSN(0, 0, 0), INSN(O_ADDI, 6, 1), INSN(O_DBNZ, 1, -2),
        INSN(O_ADDI, 1, 0x4000), INSN(O_DBNZ, 2, -4), INSN(O_HALT, 0, 0),
    };
    bench_row("dense", b, loop, UAM_ARRAY_LEN(loop), 0, 7);
    bench_row("dense+timer", b, loop, UAM_ARRAY_LEN(loop), 997, 7);
    bench_row("heavy", h, heavy, UAM_ARRAY_LEN(heavy), 0, 7);
    bench_row("heavy+timer", h, heavy, UAM_ARRAY_LEN(heavy), 997, 7);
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
    test_timer_read();
    test_order();
    test_ram_fires_nothing();
    test_arms_another();
    test_stop();
    test_sample_point();
    test_cancel();
    test_cuts();
    test_passive();
    test_world(false);
    test_recorder(false);
    test_steal_moves();
    test_steal_armed();
    test_steal_cuts();
    test_steal_passive();
    test_steal_wait();
    test_world(true);
    test_recorder(true);
    printf("test_bus_offsets: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
