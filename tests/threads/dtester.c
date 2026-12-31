/*
 * dtester.c - The determinism tester of REDESIGN 22.10 (step 9: its reference half at T0,
 * its threaded half at T3, the tester as a suite at T4, strengthened at T4b).
 *
 * Rule 9: a run on several host threads gives the state of the run on one. The tester
 * runs worlds built so that the time of every crossing event (a link message, a cross
 * wire's change, a window's access) reaches their guests' state, to pause points
 * t1 < t2 < ... < tk bounded in world time (uam_world_run returned false), and keeps at
 * each a RECORD: the world snapshot's digest (uam_world_snapshot_digest), each machine's
 * own (uam_snapshot_digest of its part), and each machine's EVENT ORDER: how many crossing
 * events its devices took in so far and a hash of them in the order taken, each event
 * (its tick, where it came from, what it carried); for a machine of a test board, what its
 * link frontends took (a tap on its node). A run is compared with the reference point by
 * point; a mismatch names the world, the run, the pause point and the first machine whose
 * digest or event order differs. At the end every link port's late count and every
 * machine's cross wires' (uam_machine_cross_late) must be 0.
 *
 * The reference half runs on the turn runner only: the reference (the pause points reached
 * in one uam_world_run each), and the runs it must equal, 2.1's promise checked on the way:
 *   repeat     the reference run again
 *   fine       every pause point reached through bounds every 333 ns
 *   random     through 48 bounds drawn from the world's seed
 *   events     through bounds on event ticks and a picosecond either side of them
 *   restored   to the middle pause point, a world snapshot taken, on to the end, restored,
 *              and run again from there (the second half's records again)
 *   ahead      the same, but on past the snapshot for a stretch drawn from a seed (a
 *              picosecond to a nanosecond, to a microsecond, to the next pause point, or
 *              anywhere up to the end; eight draws), as a fuzz harness runs an input, then
 *              restored whole, and again with uam_world_snapshot_restore_changed (a partial
 *              restore: machines the stretch left as they stood are not restored); right
 *              after the restore the world's digest, each machine's and their event orders
 *              must be the middle pause point's, and from there every record the reference's
 * The threaded half: the same worlds on the threaded runner, compared with the same
 * reference the same way, at every pause point (the record, not the route, is what a
 * threaded run must give):
 *   threads    a worker a thread group (as many as the host's processors), whole route
 *   two        two workers, the random route
 *   restored   the restored run on the threaded runner
 *   ahead      ahead runs on the threaded runner: two stretches, restored whole and partly
 *   seeds      perturbed schedules (uam_threaded_runner_config.perturb_seed): the workers
 *              and the deal of groups drawn, yields and sleeps of up to 63 us between a
 *              look's steps, pauses between its reads of the acts and the parks, of a
 *              machine parking, after a turn's publish and of a sender that woke a parked machine,
 *              turns cut short at random; short mode on the whole and events
 *              routes, long mode on every route and restored runs among them; one run in
 *              four with some of the world's machines in thread groups (group_below)
 * Worlds of machines that stop (stops) also run under UAM_WORLD_END_FIRST (check's `first`
 * and `first-events` runs, and every threaded run): each run ends at a stop, in world time
 * order, and there the stopped machine and every machine behind its time must stand as the
 * turn runner's at that time (from a reference run bounded there: its clock's tick, its
 * device's events, their order and fold, its guest's word; a machine's own state, as its
 * snapshot also holds what is in flight to it, sent by machines ahead), the machines past
 * it must be those marked by uam_world_ahead, and the next run's bound reaches the next
 * stop or pause point, the records then equal as ever.
 * A run that differs prints the line that replays it (`dtester replay`) and, at the first
 * pause point that differs, every machine's tick and stop reason beside the reference's (a
 * machine left short of the bound or stopped shows there, which a digest does not say). A
 * run in which no machine moves for --watchdog seconds of host time (default 20; 0: none),
 * or that has not ended after WD_PERIODS times that, is a hang: the tester prints the run
 * and its replay line and fails. (A run that is only slow, on a host with many times its
 * processors' work, goes on; where the turns are not wrapped, below, the first period is
 * the limit.)
 * Every turn is checked too (the turn check, where the linker wraps symbols: DT_TURNS): the
 * reference run keeps each machine's events in order, with their ticks and the hash after
 * each. In every other run, as a turn of a machine ends (the run loop's call, wrapped):
 *   granted    the turn began where the machine's last one ended, did not pass what it was
 *              granted (its time limit), and passed no event the reference took by then that
 *              the machine had not: a grant too far shows at the turn that used it
 *   events     each event taken is the reference's of that number, tick, order and content
 *   short      a run that returned at its bound left no machine that could still take a turn
 *              before it
 *   the same   on the turn runner the repeated run's turns are the reference's one by one
 *              (machine, start, limit, end); on threads the limits follow the host's timing,
 *              and what they allow is what is checked
 * A run that differs prints the first such turn in the machine's time, its worker, and the
 * turns before it.
 * The planted race (`dtester planted`): the runner's test hook takes a machine's queues in
 * before its grants are read (22.3's order reversed), on two workers that step by a token
 * with each other's step between a take-in and its read, so the race bites whatever the
 * host's timing and a seed's run is the same every time (beacons, seed 1, on every host);
 * the tester must find a difference or a late event within its seeds, and the check fails
 * if it does not.
 *
 * The worlds (the guests' loops of tests/bench/wbench.c, the JIT where the ISA has one):
 *   beacons   sixteen RV32 machines on one broadcast bus of the world's hub, ports of 800
 *             to 1550 ns; each one's device sends its guest's word every 700 to 895 ticks
 *             and folds what arrives (with its tick) into a RAM word its guest adds in its
 *             loop
 *   wires     eight machines at unlike rates (1 GHz to 100 MHz, some not dividing a
 *             picosecond) whose devices change a line every few hundred ticks; each line
 *             goes by cross wires to the next two machines (1 us), folded likewise
 *   relays    a busy source sends every 4000 ticks to a machine asleep in wfi, whose device
 *             passes it on to a second asleep, then to a busy sink: machines that wait with
 *             nothing armed, woken by messages
 *   windows   b reads and writes through a remote window onto m, which does the same onto
 *             a (a chain), beside two machines exchanging messages with b
 *   pair      the test board pair-test (tests/boards: two RV32 machines a and b with their
 *             firmware, tests/firmware/pairtest.c: messages both ways, bells rung by cross
 *             wires, b's window onto a; a stops, b waits for ever), one thread group by
 *             its window, beside two machines of the tester: l0 on the board's bus (it
 *             sends nothing there, it bounds a and b as a member) passing what it hears to
 *             l1 on a bus of their own, l1 hearing both bells by cross wires and sending
 *             to l0
 *   mips-pair the same around rv32-mips-pair-test (an RV32 at 100 MHz and a big-endian
 *             MIPS32 at 80 MHz, tests/firmware-mips/pairtest.c)
 *   cycles    machines on cycle clocks: two 6502s on their cost tables (1 MHz, and
 *             1.789773 MHz with the device on the hart's clock), an RV32 of two harts each
 *             on a cycle clock in rounds, whose guest mixes both harts' stores into one
 *             word, an RV32 on a cycle clock at 2/3 of its root (the
 *             device on it), an RV32 on the instruction clock; a bus and cross wires among
 *             them
 *   cycle-costs  two 6502s on their cost tables taking events in (a bus, a cross wire) beside
 *             an RV32: an instruction of several cycles never carries a machine past its
 *             grant (REDESIGN 22.17)
 *   held      three 6502s on their cost tables joined by cross wires shorter than their
 *             instructions: every machine often held short of its grant at once, the one
 *             furthest behind made to move (uam_world_turns_forced), late events as many
 *             in every run
 *   takeback  a relay asleep in wfi hearing two senders on one bus, passing on to a folding
 *             machine: messages queued to it as it parks, due at its turn's end (T4b)
 *   takeback-harts  the same with the relay of two harts in rounds on unit-cost cycle clocks:
 *             its stall rounds counted where the idle reaches the timers, a timer due at
 *             the tick a run was cut at included (22.17)
 *   held-harts  held with its first machine of two 6502 harts in rounds on their cost
 *             tables: a machine of several harts held short of its grant, and made to move
 *   stops     six machines at unlike rates, three of them stopping (205, 210, 430 us),
 *             messages, cross wires and a relay asleep: the END_FIRST runs above
 *   parks     a burst of four messages every 75 us to five machines asleep, nothing
 *             between, a pause point in each silence: the last message of a burst reaches
 *             machines that are parking, with no later sender to wake them
 *   mates     a busy machine and a mate asleep in one thread group, the mate passing on to
 *             a machine of another group that reads the sender's act: the mate must be
 *             woken before the act is published
 *   steals    two machines on unit-cost cycle clocks whose device steals up to 40 cycles from
 *             their hart at each tick (no bus timing: taken whole at a boundary, the hart held
 *             before one that would end past its grant), an RV32 on the instruction clock
 *   steals-held  three such joined by cross wires shorter than their steals: every machine
 *             often held at once, one made to move (late events as many in every run)
 *   steal-harts  steals from each hart in turn of three RV32 harts in rounds (one at 2/3 of
 *             the root) and of two 6502 harts in rounds on their cost tables
 *   bus       a 6502 and a Z80 on bus timing: a memory device that logs every access at its
 *             cycle, stalls it, steals cycles (the guest's DMA, its own timer's) and
 *             interrupts, beside an RV32
 *   slots     two machines exchanging messages, each changing what is in its slot (uam/slot.h:
 *             two cards of boards/card.c, or nothing) on its own schedule: the card's line
 *             reaches its own device and what the slot's `present` says the other machine
 *             (a cross wire), and the guest works in the card's memory, or in the RAM under
 *             it while the slot is empty
 *   calls     three machines whose guests call and whose handlers (uam/calls.h) fold what
 *             arrived and the time into a state of their own, now and then change the
 *             device's line (a cross wire to the next machine) and charge up to 12 cycles: one
 *             hart of unit cost with steals beside, three harts in rounds, and one on the
 *             instruction clock
 *   maps      three SPUs whose memory flow controllers find their addresses through a table of
 *             pages (boards/iomap.c) that the device's ticks change while commands wait:
 *             transfers and atomic commands miss, stand and go on
 *   views     three machines whose guests rewrite their own page table without end, and whose
 *             devices copy through it (uam_hart_offer_dma_map, boards/copier.c) as their
 *             ticks say: which pages a copy finds is the table at the moment it is due
 *   wakes     one busy machine sending every 1.5 us to six asleep, nothing else busy: a
 *             machine woken must be counted in the run before it can count itself out
 * The test boards' worlds need their images (--image-a pairtest-a.elf, --image-b
 * pairtest-b.elf, --image-mips pairtest-mips.elf); without them those worlds are left out,
 * saying so.
 *
 *   dtester check            every world's reference, and every run above equal to it
 *                            (the unit suite's tester-reference test)
 *   dtester threaded [SEEDS] the threaded half, SEEDS perturbed seeds a world (default 8:
 *                            the unit suite's tester-threaded); --long: every route, the
 *                            long mode (the threads-long suite, 200 seeds a world)
 *   dtester planted [SEEDS]  the planted race found (exit 0) within SEEDS seeds a world
 *   dtester draws [SEEDS]    perturb_seed's draws: every kind drawn and taken, and a seed
 *                            drawing the same choices in two runs (tester-draws)
 *   dtester replay WORLD SEED  one threaded run of one world against the reference
 *                            (--route R, --restored, --ahead SEED [--partial], --threads K,
 *                            --group-below PS, --interp, --planted: as the run that printed the line; --repeat N;
 *                            --draws prints the choices)
 *   dtester ref [WORLD [ROUTE]]  print the records (ROUTE: whole, the reference; fine,
 *                                random or events: the same reached through those bounds)
 * Options of every mode: --world NAME (that world only), --image-a, --image-b,
 * --image-mips PATH, --draws (the draw counts of the threaded runs), --watchdog S,
 * --interp (every machine on the interpreter, the reference's run too; by default the JIT
 * where the ISA has one).
 */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "queued.h"   /* the -queued build: crossing queues (tests/unit/queued.h) */
#include "spu_asm.h"
#include "uam/calls.h"
#include "uam/clock.h"
#include "uam/dev/spu_mfc.h"
#include "uam/device.h"
#include "uam/dma_map.h"
#include "uam/hart.h"
#include "uam/isa/arm.h"
#include "uam/isa/m6502.h"
#include "uam/isa/riscv.h"
#include "uam/isa/spu.h"
#include "uam/isa/z80.h"
#include "uam/link.h"
#include "uam/machine.h"
#include "uam/machine_core.h"   /* the runner's test hook and its draws */
#include "uam/snapshot.h"
#include "uam/space.h"
#include "uam/state.h"
#include "uam/wire.h"
#include "uam/world.h"

#include "../boards/busram.h"
#include "../boards/card.h"
#include "../boards/copier.h"
#include "../boards/iomap.h"
#include "../boards/test_boards.h"

#define DT_MACHINES 16
#define DT_POINTS   8

static bool dt_interp;   /* --interp: every machine on the interpreter, the reference too */

static void die(const char *what)
{
    fprintf(stderr, "dtester: %s\n", what);
    exit(2);
}

static uint64_t fnv(uint64_t h, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++, v >>= 8)
        h = (h ^ (v & 0xFF)) * UINT64_C(0x100000001B3);
    return h;
}

static uint64_t xs(uint64_t *s)   /* xorshift64 */
{
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *s = x;
}

/* The test boards' images (--image-a, -b, -mips PATH) and this program's name, for replay
 * lines. */
static const char *img_a, *img_b, *img_mips, *argv0 = "dtester";

/* ---- guests ------------------------------------------------------------------------------ */

enum { X0 = 0, T0 = 5, T1 = 6, S1 = 9, A0 = 10, S2 = 18, S3 = 19 };

static uint32_t rv_i(unsigned op, unsigned f3, unsigned rd, unsigned rs1, int imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}
static uint32_t rv_s(unsigned rs2, unsigned rs1, int imm)
{
    uint32_t u = (uint32_t)imm;
    return (u >> 5 & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | 2u << 12 | (u & 0x1F) << 7 | 0x23;
}
static uint32_t rv_b(unsigned f3, unsigned rs1, unsigned rs2, int off)
{
    uint32_t u = (uint32_t)off;
    return (u >> 12 & 1) << 31 | (u >> 5 & 0x3F) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12
           | (u >> 1 & 0xF) << 8 | (u >> 11 & 1) << 7 | 0x63;
}
static uint32_t rv_lui(unsigned rd, uint32_t v) { return (v & 0xFFFFF000u) | rd << 7 | 0x37; }
static uint32_t rv_add(unsigned rd, unsigned rs1, unsigned rs2)
{
    return rs2 << 20 | rs1 << 15 | rd << 7 | 0x33;
}
static uint32_t rv_j(int off)
{
    uint32_t u = (uint32_t)off;
    return (u >> 20 & 1) << 31 | (u >> 1 & 0x3FF) << 21 | (u >> 11 & 1) << 20
           | (u >> 12 & 0xFF) << 12 | 0x6F;
}

#define CODE   0x1000u
#define WORD   0x8000u     /* the guest's word */
#define FOLD   0x8100u     /* what arrived, folded by the device */
#define WINDOW 0x20000000u
#define VIEWED 0x40000000u /* the views world's translated pages: four, */
#define V_L1   0x10000u    /* by the tables here, L2 after L1, */
#define V_FRAMES 0x18000u  /* to four frames from here */
#define V_COPIER 0x30000000u
#define PAGES  0x10000u    /* what the maps world's guests give as addresses in main storage */

#define BRAM   0x4000u     /* the bus-timed machines' memory device (boards/busram.c), ... */
#define BRAM_N 0x100u      /* ... its bytes: 0x10 on the guest's own, */
#define B_DMA  0x4020u     /* a write steals its value's cycles, */
#define B_LINE 0x4021u     /* the interrupt line, lowered by a write of 0 */

typedef enum { G_BUSY, G_FOLD, G_WAIT, G_WINDOW, G_CALLS, G_FOLD6502, G_MIX, G_BUS6502, G_BUSZ80, G_MAPS,
               G_VIEWS } guest;

static void put_bytes(uam_machine *m, uint64_t at, const uint8_t *c, size_t n)
{
    if (uam_space_load_bytes(uam_machine_space(m), at, c, n) != UAM_OK)
        die("cannot place the code");
}

/* A 6502 starts where its reset vector says, whatever the machine's reset pc: the vector is
 * written and the machine reset again (its RAM and devices stand at their reset state). */
static void start_6502(uam_machine *m)
{
    static const uint8_t v[] = { CODE & 0xFF, CODE >> 8 };
    put_bytes(m, UAM_M6502_VEC_RESET, v, sizeof(v));
    if (uam_machine_reset(m, CODE) != UAM_OK || uam_hart_pc(uam_machine_hart(m, 0)) != CODE)
        die("a 6502 does not start at its guest");
}

static void put_guest(uam_machine *m, guest g)
{
    uint32_t p[32];
    size_t n = 0;
    switch (g) {
    case G_BUSY:     /* addi t0,t0,1; addi t1,t1,3; xor t2,t0,t1; bne t0,x0,loop */
        p[n++] = rv_i(0x13, 0, T0, T0, 1);
        p[n++] = rv_i(0x13, 0, T1, T1, 3);
        p[n++] = 0x0062c3b3u;
        p[n++] = rv_b(1, T0, X0, -12);
        break;
    case G_FOLD:     /* lui s1,WORD; loop: lw t1,FOLD; add s2,s2,t1; addi t0,t0,1; sw s2,WORD; j */
        p[n++] = rv_lui(S1, WORD);
        p[n++] = rv_i(0x03, 2, T1, S1, FOLD - WORD);
        p[n++] = rv_add(S2, S2, T1);
        p[n++] = rv_i(0x13, 0, T0, T0, 1);
        p[n++] = rv_s(S2, S1, 0);
        p[n++] = rv_j(-16);
        break;
    case G_WAIT:     /* wfi; j .-4: no interrupt is enabled, it waits for ever */
        p[n++] = 0x10500073u;
        p[n++] = 0xFFDFF06Fu;
        break;
    case G_WINDOW:   /* lui s1,WINDOW; lui s3,WORD; loop: lw t1,0x100(s1); addi t1,t1,1;
                      * sw t1,0x100(s1); lw t0,FOLD; add s2,s2,t1; add s2,s2,t0; sw s2,WORD;
                      * j loop: a load and a store through the window every eight */
        p[n++] = rv_lui(S1, WINDOW);
        p[n++] = rv_lui(S3, WORD);
        p[n++] = rv_i(0x03, 2, T1, S1, 0x100);
        p[n++] = rv_i(0x13, 0, T1, T1, 1);
        p[n++] = rv_s(T1, S1, 0x100);
        p[n++] = rv_i(0x03, 2, T0, S3, FOLD - WORD);
        p[n++] = rv_add(S2, S2, T1);
        p[n++] = rv_add(S2, S2, T0);
        p[n++] = rv_s(S2, S3, 0);
        p[n++] = rv_j(-28);
        break;
    case G_CALLS:    /* lui s1,WORD; loop: lw a0,FOLD; ecall; add s2,s2,a0; addi t0,t0,1;
                      * sw s2,WORD; j loop */
        p[n++] = rv_lui(S1, WORD);
        p[n++] = rv_i(0x03, 2, A0, S1, FOLD - WORD);
        p[n++] = 0x00000073u;
        p[n++] = rv_add(S2, S2, A0);
        p[n++] = rv_i(0x13, 0, T0, T0, 1);
        p[n++] = rv_s(S2, S1, 0);
        p[n++] = rv_j(-20);
        break;
    case G_MIX:      /* lui s1,WORD; loop: lw t1,WORD; slli t2,t1,1; add t1,t1,t2; lw t2,FOLD;
                      * add t1,t1,t2; addi t0,t0,1; add t1,t1,t0; sw t1,WORD; j loop: the
                      * word shared by every hart, times three plus what arrived plus the
                      * hart's own count, so that it tells one interleaving of the harts'
                      * stores from another (G_FOLD's harts each store a sum of their own) */
        p[n++] = rv_lui(S1, WORD);
        p[n++] = rv_i(0x03, 2, T1, S1, 0);
        p[n++] = rv_i(0x13, 1, 7, T1, 1);
        p[n++] = rv_add(T1, T1, 7);
        p[n++] = rv_i(0x03, 2, 7, S1, FOLD - WORD);
        p[n++] = rv_add(T1, T1, 7);
        p[n++] = rv_i(0x13, 0, T0, T0, 1);
        p[n++] = rv_add(T1, T1, T0);
        p[n++] = rv_s(T1, S1, 0);
        p[n++] = rv_j(-32);
        break;
    case G_MAPS: {   /* il t,1; loop: a line of page 0 to WORD's (get); the line of page 1
                      * read with a reservation, its first word added to and put back if it
                      * is still held; the result to WORD + 16; br loop */
        enum { LSA = 16, EAL = 18, SIZE, TAG, CMD, ATOMIC = 27, LINE = 0x9000, R = 3, V = 8, N = 9 };
        const uint32_t c[] = {
            spu_ila(R, 1), spu_wrch(R, TAG), spu_ila(N, 0x1234), spu_ila(R, 128), spu_wrch(R, SIZE),
            /* loop: */
            spu_ila(R, WORD), spu_wrch(R, LSA), spu_ila(R, PAGES), spu_wrch(R, EAL), spu_ila(R, 0x40), spu_wrch(R, CMD),
            spu_ila(R, LINE), spu_wrch(R, LSA), spu_ila(R, PAGES + 0x1080), spu_wrch(R, EAL), spu_ila(R, 0xD0),
            spu_wrch(R, CMD), spu_rdch(V, ATOMIC), spu_lqa(V, LINE / 4), spu_a(V, V, N), spu_stqa(V, LINE / 4),
            spu_ila(R, 0xB4), spu_wrch(R, CMD), spu_rdch(V, ATOMIC), spu_a(N, N, V), spu_stqa(N, (WORD + 16) / 4),
            spu_br(-21),
        };
        for (; n < sizeof(c) / 4; n++)   /* instructions are big-endian */
            p[n] = (c[n] & 0xFF) << 24 | (c[n] & 0xFF00) << 8 | (c[n] >> 8 & 0xFF00) | c[n] >> 24;
        break;
    }
    case G_VIEWS: {  /* TTBR0 = V_L1, DACR = 1, the MMU on; r4 = WORD, r6 = the L2 table, r5 = 0;
                      * loop: ldr r0,FOLD; r5 += r0 + 0x11; str r5,WORD; one of the four pages, by
                      * bits 2 and 3 of r5, to the frame bits 12 and 13 say, or none; b loop. It
                      * uses none of the pages, so it owes no invalidation */
        static const uint32_t c[] = {
            0xE3000000u | (V_L1 & 0xFFFu), 0xE3400000u | V_L1 >> 16, 0xEE020F10u, 0xE3A01001u, 0xEE031F10u,
            0xEE112F10u, 0xE3822001u, 0xEE012F10u, 0xF57FF06Fu, 0xE3A04902u, 0xE2806901u, 0xE3A05000u,
            /* loop: */
            0xE5940100u, 0xE0855000u, 0xE2855011u, 0xE5845000u, 0xE2051A03u, 0xE3811906u, 0xE3811032u,
            0xE3150C07u, 0x03A01000u, 0xE205200Cu, 0xE7861002u, 0xEAFFFFF3u,
        };
        const uint32_t sect[2] = { 3u << 10 | 2u, (V_L1 + 0x4000) | 1u };   /* itself, and L2 */
        put_bytes(m, V_L1, (const uint8_t *)&sect[0], 4);
        put_bytes(m, V_L1 + (VIEWED >> 18), (const uint8_t *)&sect[1], 4);
        for (; n < sizeof(c) / 4; n++)
            p[n] = c[n];
        break;
    }
    case G_FOLD6502: {   /* loop: clc; lda FOLD; adc WORD; sta WORD; inc WORD+1; jmp loop */
        static const uint8_t c[] = { 0x18, 0xAD, FOLD & 0xFF, FOLD >> 8, 0x6D, WORD & 0xFF,
                                     WORD >> 8, 0x8D, WORD & 0xFF, WORD >> 8, 0xEE,
                                     (WORD + 1) & 0xFF, (WORD + 1) >> 8, 0x4C, CODE & 0xFF,
                                     CODE >> 8 };
        put_bytes(m, CODE, c, sizeof(c));
        start_6502(m);
        return;
    }
    case G_BUS6502:
    case G_BUSZ80:
        break;   /* below */
    }
    if (g == G_BUS6502) {
        /* ldx #$ff; txs; cli; loop: clc; lda FOLD; adc $4010; sta $4010; inc $4011;
         * sta WORD; and #7; sta $4020 (a DMA of 0 to 7 cycles); inc WORD+1; jmp loop */
        static const uint8_t c[] = { 0xA2, 0xFF, 0x9A, 0x58, 0x18, 0xAD, 0x00, 0x81, 0x6D, 0x10,
                                     0x40, 0x8D, 0x10, 0x40, 0xEE, 0x11, 0x40, 0x8D, 0x00, 0x80,
                                     0x29, 0x07, 0x8D, 0x20, 0x40, 0xEE, 0x01, 0x80, 0x4C, 0x04,
                                     0x10 };
        /* the interrupt, at $1100: pha; inc $4012; lda #0; sta $4021; pla; rti */
        static const uint8_t h[] = { 0x48, 0xEE, 0x12, 0x40, 0xA9, 0x00, 0x8D, 0x21, 0x40, 0x68,
                                     0x40 };
        static const uint8_t v[] = { 0x00, 0x11 };
        put_bytes(m, CODE, c, sizeof(c));
        put_bytes(m, 0x1100, h, sizeof(h));
        put_bytes(m, 0xFFFE, v, sizeof(v));
        start_6502(m);
        return;
    }
    if (g == G_BUSZ80) {
        /* ld sp,$7f00; im 1; ei; loop: ld a,(FOLD); ld hl,$4010; add a,(hl); ld (hl),a;
         * inc hl; inc (hl); ld (WORD),a; and 7; ld ($4020),a; ld hl,WORD+1; inc (hl);
         * jp loop */
        static const uint8_t c[] = { 0x31, 0x00, 0x7F, 0xED, 0x56, 0xFB, 0x3A, 0x00, 0x81, 0x21,
                                     0x10, 0x40, 0x86, 0x77, 0x23, 0x34, 0x32, 0x00, 0x80, 0xE6,
                                     0x07, 0x32, 0x20, 0x40, 0x21, 0x01, 0x80, 0x34, 0xC3, 0x06,
                                     0x10 };
        /* the interrupt, at $38: push af; push hl; ld hl,$4012; inc (hl); xor a; ld ($4021),a;
         * pop hl; pop af; ei; ret */
        static const uint8_t h[] = { 0xF5, 0xE5, 0x21, 0x12, 0x40, 0x34, 0xAF, 0x32, 0x21, 0x40,
                                     0xE1, 0xF1, 0xFB, 0xC9 };
        put_bytes(m, CODE, c, sizeof(c));
        put_bytes(m, 0x38, h, sizeof(h));
        return;
    }
    if (uam_space_load_bytes(uam_machine_space(m), CODE, p, n * 4) != UAM_OK)
        die("cannot place the code");
}

/* ---- the event times of a world without a formula: a probe run on the turn runner ------- */

static bool      probing;              /* the probe run (one thread) is on */
static uint64_t *probe_t;
static size_t    probe_n, probe_cap;

/* An event taken by machine m now: its world time, rounded up to a picosecond. */
static void probe_note(uam_machine *m)
{
    if (!probing || probe_n >= (1u << 20))
        return;
    uam_clock *root = uam_machine_clock(m);
    uint64_t num, den;
    uam_clock_rate(root, &num, &den);
    const unsigned __int128 ps = ((unsigned __int128)uam_clock_now(root) * den
                                  * UINT64_C(1000000000000) + num - 1) / num;
    if (probe_n == probe_cap && !(probe_t = realloc(probe_t, (probe_cap = probe_cap ? probe_cap * 2
                                                                         : 4096) * sizeof(*probe_t))))
        die("out of memory");
    probe_t[probe_n++] = (uint64_t)ps;
}

/* ---- the turn check ---------------------------------------------------------------------- */

/*
 * What the reference run did, and every other run held to it turn by turn (the head comment).
 * A machine's part is written by the thread that runs it, and read once the run is over (or
 * by the thread that has it next: the runner orders the two).
 */
typedef struct tc_ev { uint64_t tick, order; } tc_ev;           /* an event of the reference's */
typedef struct tc_turn { uint64_t start, limit, end; int8_t m; } tc_turn;
#define TC_KEPT 4   /* the last turns kept for a line */

typedef struct tc_mach {
    _Alignas(64) uam_machine *m;
    uam_run    *run;
    tc_ev      *ev;               /* the reference's events */
    size_t      n_ev, cap;
    uint64_t    events, order;    /* what this run's machine took (as its device counts) */
    uint64_t    last_end;         /* where its last turn ended (UINT64_MAX: not known) */
    uint64_t    turns, n_kept;
    _Atomic uint64_t moved;       /* turns that moved its time, over the program (tc_moved) */
    tc_turn     kept[TC_KEPT];    /* up to the first thing wrong */
    uint64_t    bad_tick;         /* the first thing wrong: its tick (UINT64_MAX: none) */
    char        bad[560];
} tc_mach;

enum { TC_OFF, TC_RECORD, TC_CHECK };
static struct {
    int       mode;
    bool      list;               /* the turns kept as a list (RECORD) or held to it (CHECK) */
    unsigned  n;
    tc_mach   m[DT_MACHINES];
    tc_turn  *turn;               /* the reference's turns, one thread's order */
    size_t    n_turn, cap, at;    /* at: how many of them the checked run took */
    uint64_t  checked;            /* turns checked, over the program (added at a run's end) */
} tc;

static tc_mach *tc_of(const uam_machine *m)
{
    for (unsigned i = 0; i < tc.n; i++)
        if (tc.m[i].m == m)
            return &tc.m[i];
    return NULL;
}

static void tc_bad(tc_mach *t, uint64_t tick, const char *fmt, ...)
{
    if (t->bad_tick != UINT64_MAX)
        return;   /* the first of the machine's */
    t->bad_tick = tick;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t->bad, sizeof(t->bad), fmt, ap);
    va_end(ap);
}

/* Machine m took its `n`-th event, `order` the hash after it. */
static void tc_event(uam_machine *m, uint64_t n, uint64_t order, uint64_t from, uint64_t value)
{
    tc_mach *t = tc.mode == TC_OFF ? NULL : tc_of(m);
    if (!t)
        return;
    const uint64_t now = uam_clock_now(uam_machine_clock(m));
    t->events = n;
    t->order = order;
    if (tc.mode == TC_RECORD) {
        if (n != t->n_ev + 1)
            die("the reference's events are not counted one by one");
        if (t->n_ev == t->cap
            && !(t->ev = realloc(t->ev, (t->cap = t->cap ? t->cap * 2 : 1024) * sizeof(*t->ev))))
            die("out of memory");
        t->ev[t->n_ev++] = (tc_ev){ now, order };
    } else if (n > t->n_ev) {
        tc_bad(t, now, "event %llu at tick %llu (from %llu, value %llx): the reference took %zu "
               "in all", (unsigned long long)n, (unsigned long long)now, (unsigned long long)from,
               (unsigned long long)value, t->n_ev);
    } else if (t->ev[n - 1].order != order) {
        tc_bad(t, now, "event %llu at tick %llu (from %llu, value %llx) is not the reference's "
               "event %llu, at tick %llu", (unsigned long long)n, (unsigned long long)now,
               (unsigned long long)from, (unsigned long long)value, (unsigned long long)n,
               (unsigned long long)t->ev[n - 1].tick);
    }
}

#ifdef DT_TURNS
/* A turn of t's machine from `start` to `end`, granted to `limit` (0: no limit). */
static void tc_turn_ended(tc_mach *t, uint64_t start, uint64_t limit, uint64_t end)
{
    const tc_turn u = { start, limit, end, (int8_t)(t - tc.m) };
    if (tc.list && tc.mode == TC_RECORD) {
        if (tc.n_turn == tc.cap
            && !(tc.turn = realloc(tc.turn, (tc.cap = tc.cap ? tc.cap * 2 : 4096)
                                            * sizeof(*tc.turn))))
            die("out of memory");
        tc.turn[tc.n_turn++] = u;
    }
    if (tc.mode == TC_CHECK) {
        const unsigned long long n = (unsigned long long)t->turns, s = start, l = limit, e = end;
        if (t->last_end != UINT64_MAX && start != t->last_end)
            tc_bad(t, end, "turn %llu (%llu to %llu, granted to %llu) does not begin where the "
                   "last one ended, at %llu", n, s, e, l, (unsigned long long)t->last_end);
        /* (a tick past it is the core's rule: a delay slot goes with its branch, a clock
         * slower than its root ends at its first cycle at or past the limit) */
        if (limit && end > limit + 1)
            tc_bad(t, end, "turn %llu (%llu to %llu) passed what it was granted, %llu", n, s, e,
                   l);
        if (t->events < t->n_ev && t->ev[t->events].tick < end)
            tc_bad(t, end, "turn %llu (%llu to %llu, granted to %llu) passed the reference's "
                   "event %llu, at tick %llu, not taken", n, s, e, l,
                   (unsigned long long)t->events + 1,
                   (unsigned long long)t->ev[t->events].tick);
        if (tc.list) {
            const tc_turn *r = tc.at < tc.n_turn ? &tc.turn[tc.at] : NULL;
            if (!r || r->m != u.m || r->start != start || r->limit != limit || r->end != end)
                tc_bad(t, end, "the run's turn %zu, m%d's %llu to %llu granted to %llu, is not "
                       "the reference's, m%d's %llu to %llu granted to %llu", tc.at, u.m, s, e, l,
                       r ? r->m : -1, r ? (unsigned long long)r->start : 0,
                       r ? (unsigned long long)r->end : 0, r ? (unsigned long long)r->limit : 0);
            tc.at++;
        }
    }
    if (t->bad_tick == UINT64_MAX)   /* (the turns that led to it stay) */
        t->kept[t->n_kept++ % TC_KEPT] = u;
    t->turns++;
    t->last_end = end;
}

/* The core's run of a machine's harts, wrapped (tests/meson.build): each call is a turn, or
 * a window's owner brought up to its reader's access. */
uam_stop_reason __real_uam_run_harts(uam_run *r, uint64_t max_insns);
uam_stop_reason __real_uam_run_harts_cycles(uam_run *r, uint64_t max_insns);
uam_stop_reason __wrap_uam_run_harts(uam_run *r, uint64_t max_insns);
uam_stop_reason __wrap_uam_run_harts_cycles(uam_run *r, uint64_t max_insns);

static uam_stop_reason tc_run(uam_stop_reason (*real)(uam_run *, uint64_t), uam_run *r,
                              uint64_t max_insns)
{
    tc_mach *t = NULL;
    for (unsigned i = 0; tc.mode != TC_OFF && i < tc.n && !t; i++)
        if (tc.m[i].run == r)
            t = &tc.m[i];
    if (!t)
        return real(r, max_insns);
    uam_clock *c = uam_machine_clock(t->m);
    const uint64_t start = uam_clock_now(c), limit = r->max_time;
    const uam_stop_reason res = real(r, max_insns);
    const uint64_t end = uam_clock_now(c);
    if (end != start)   /* (one writer at a time: the machine's worker) */
        atomic_store_explicit(&t->moved, atomic_load_explicit(&t->moved, memory_order_relaxed) + 1,
                              memory_order_relaxed);
    tc_turn_ended(t, start, limit, end);
    return res;
}

uam_stop_reason __wrap_uam_run_harts(uam_run *r, uint64_t max_insns)
{
    return tc_run(__real_uam_run_harts, r, max_insns);
}

uam_stop_reason __wrap_uam_run_harts_cycles(uam_run *r, uint64_t max_insns)
{
    return tc_run(__real_uam_run_harts_cycles, r, max_insns);
}
#endif

/* The turns so far that moved a machine's time, for the watchdog (0: turns not wrapped). */
static uint64_t tc_moved(void)
{
    uint64_t sum = 0;
    for (unsigned i = 0; i < sizeof(tc.m) / sizeof(tc.m[0]); i++)
        sum += atomic_load_explicit(&tc.m[i].moved, memory_order_relaxed);
    return sum;
}

/* A run of world w of n machines begins, sealed and ready. */
static void tc_begin(int mode, bool list, uam_world *w, unsigned n)
{
    tc.mode = mode;
    tc.list = list;
    tc.at = 0;
    if (mode == TC_RECORD)
        tc.n_turn = 0;
    for (unsigned i = 0; i < n; i++) {
        tc_mach *t = &tc.m[i];
        t->m = uam_world_machine(w, i);
        t->run = uam_machine_run_state(t->m);
        t->events = t->order = t->turns = t->n_kept = 0;
        t->last_end = t->bad_tick = UINT64_MAX;
        if (mode == TC_RECORD)
            t->n_ev = 0;
    }
    tc.n = n;
}

/* The world was restored: machine i stands where it stood, `events` of its events taken. */
static void tc_restored(unsigned i, uint64_t events, uint64_t order)
{
    if (tc.mode == TC_OFF)
        return;
    tc.m[i].events = events;
    tc.m[i].order = order;
    tc.m[i].last_end = UINT64_MAX;
}

/* A run of w to world time `bound` returned at it: no machine may still take a turn short of
 * it (the runners' own rule for a run's end, asked again: grants made from where every machine
 * stands, uam_world_turns_forced), and none asleep has an event due before it. */
static void tc_bounded(uam_world *w, uint64_t bound)
{
    if (tc.mode != TC_CHECK)
        return;
    const int f = uam_world_turns_forced(w, bound, true);
    for (unsigned i = 0; i < tc.n; i++) {
        const uam_turn *u = &w->runner->turns[i];
        const uint64_t due = uam_clock_next(uam_machine_clock(tc.m[i].m));
        const bool turn = f != -1 && !u->done && !u->parked && u->need <= bound
                          && (u->grant >= u->need || (int)i == f);
        const bool woken = !u->done && u->parked && due != UINT64_MAX
                           && due < uam_world_to_ticks(bound, u->hz, u->per_tick,
                                                       w->runner->unit_hz);
        if (turn || woken)
            tc_bad(&tc.m[i], u->now, "a run to %llu ps returned with the machine short of it, at "
                   "tick %llu (%llu ps) after its turn %llu, %s", (unsigned long long)bound,
                   (unsigned long long)u->now, (unsigned long long)u->time,
                   (unsigned long long)tc.m[i].turns, turn ? "able to run on"
                   : "asleep with an event due before it");
    }
}

/* The run ends: the first thing found wrong, in the world time of its machine, into why (n
 * bytes), and the turns before it; false: nothing. */
static bool tc_end(const uam_world *w, char *why, size_t n)
{
    int first = -1;
    uint64_t at = UINT64_MAX;
    for (unsigned i = 0; i < tc.n; i++) {
        const tc_mach *t = &tc.m[i];
        tc.checked += tc.mode == TC_CHECK ? t->turns : 0;
        const uam_turn *u = &w->runner->turns[i];
        const uint64_t v = t->bad_tick == UINT64_MAX ? UINT64_MAX
                           : uam_world_from_ticks(t->bad_tick, u->hz, u->per_tick,
                                                  w->runner->unit_hz);
        if (t->bad_tick != UINT64_MAX && (first < 0 || v < at)) {
            first = (int)i;
            at = v;
        }
    }
    tc.mode = TC_OFF;
    if (first < 0)
        return false;
    const tc_mach *t = &tc.m[first];
    int k = snprintf(why, n, "m%d (worker %d) at %llu ps: %s; its turns before:", first,
                     uam_world_threaded(w) ? uam_world_threaded_worker(w, (unsigned)first) : 0,
                     (unsigned long long)at, t->bad);
    for (uint64_t j = t->n_kept < TC_KEPT ? 0 : t->n_kept - TC_KEPT; j < t->n_kept; j++) {
        const tc_turn *u = &t->kept[j % TC_KEPT];
        if (k > 0 && (size_t)k < n)
            k += snprintf(why + k, n - (size_t)k, " %llu-%llu (to %llu)",
                          (unsigned long long)u->start, (unsigned long long)u->end,
                          (unsigned long long)u->limit);
    }
    return true;
}

/* ---- the devices: send, change, pass on, and record what arrives ------------------------ */

typedef struct dtdev {
    uam_device     dev;
    uam_machine   *m;
    uam_clock     *clock;           /* its timer's: the machine's, or a hart's cycle clock */
    uam_space     *space;
    uam_link_port *port, *fwd;      /* fwd: a relay's onward port */
    uam_signal     out;
    bool           wire;            /* its line changes too (a port's machine) */
    uam_timer      t;
    unsigned       id;
    uint64_t       period;          /* 0: sends nothing of its own */
    unsigned       burst;           /* sends in bursts of this many, `gap` ticks between */
    uint64_t       gap, nsent;
    uint64_t       stop_at;         /* stops its machine at its first tick at or past it */
    uint64_t       steal_max;       /* each tick steals 1 to this many cycles (0: none) from a
                                     * hart of its machine, the next one each time */
    uam_slot      *slot;            /* each third tick changes what is in it (NULL: none) */
    uint32_t       called;          /* its handler's state (the calls world) */
    uam_device    *mfc, *iomap;     /* what its ticks give commands, and change (maps) */
    uam_device    *copier;          /* what its ticks start (views) */
    uint32_t       fold;
    uint64_t       events, order;   /* the event order: a count and a hash */
} dtdev;

static void take(dtdev *d, uint64_t from, uint64_t seq, uint64_t value)
{
    const uint64_t now = uam_clock_now(d->clock);
    d->events++;
    d->order = fnv(fnv(fnv(fnv(d->order, now), from), seq), value);
    d->fold = (d->fold * 0x9E3779B1u) ^ (uint32_t)(value + now);
    uam_space_write(d->space, FOLD, 4, 0, d->fold);
    probe_note(d->m);
    tc_event(d->m, d->events, d->order, from, value);
}

/* The maps world's tick, from its number and what stands: a page of the table taken out, put
 * elsewhere or made read only; an error that stands (told of at the tick or inside a hart's
 * instruction: the fold takes it) mended and gone on from, or now and then its command
 * dropped; and FOLD's line put out through the table by a proxy command. */
static void dt_error(void *ctx, uint64_t arg)
{
    dtdev *d = ctx;
    const uam_spu_mfc_fault f = uam_spu_mfc_fault_of(d->mfc);
    d->fold = (d->fold * 0x9E3779B1u) ^ (uint32_t)(arg + f.addr + f.write + 8 * f.code + uam_clock_now(d->clock));
    uam_space_write(d->space, FOLD, 4, 0, d->fold);
}
static const uam_port_notify_ops dt_error_ops = { dt_error };

static void dt_remap(dtdev *d)
{
    const uint64_t k = uam_clock_now(d->clock) / d->period;
    const uam_spu_mfc_fault f = uam_spu_mfc_fault_of(d->mfc);
    if (f.error) {
        if (f.error != UAM_SPU_MFC_NO_TRANSLATION)
            die("an error of the controller that is no miss");
        test_iomap_set(d->iomap, f.addr, 0x1000 + (k % 5 << 12), f.write ? TEST_IOMAP_WRITE : TEST_IOMAP_READ);
        uam_spu_mfc_restart(d->mfc, k % 7 == 0);
    } else if (k % 3 == 0) {
        test_iomap_set(d->iomap, PAGES + (k / 3 % 2 << 12), 0x1000 + (k * 5 % 6 << 12),
                       k * 7 % 4 == 2 ? TEST_IOMAP_WRITE : (unsigned)(k * 7 % 4));
    }
    uam_spu_mfc_proxy(d->mfc, &(uam_spu_mfc_command){ .opcode = 0x20, .tag = (uint32_t)(k % 32), .size = 128,
                                                      .lsa = FOLD & ~127u, .ea = PAGES + (k % 2 << 12) });
}

/* The views world's tick: what the last copy came to into the fold, and another, from the
 * tick's number (ignored while the last one is not over). The registers are big-endian. */
static void dt_copy(dtdev *d)
{
    const uint64_t k = uam_clock_now(d->clock) / d->period;
    const uint32_t go[] = { VIEWED + (uint32_t)(k * 0x5B4 % 0x2800), VIEWED + (uint32_t)(k * 0x9D8 % 0x2800),
                            1 + (uint32_t)(k * 0x3C1 % 0x1700) };
    for (uint32_t r = 0x14; r <= 0x20; r += 4) {
        uint64_t v = 0;
        uam_space_read(d->space, V_COPIER + r, 4, UAM_ACC_BE, &v);
        d->fold = d->fold * 0x9E3779B1u ^ (uint32_t)v;
    }
    uam_space_write(d->space, FOLD, 4, 0, d->fold);
    uam_space_write(d->space, V_FRAMES + k % 4 * 0x1000 + k * 52 % 0x1000, 4, 0, d->fold);
    for (unsigned i = 0; i < 3; i++)
        uam_space_write(d->space, V_COPIER + 4 * i, 4, UAM_ACC_BE, go[i]);
    uam_space_write(d->space, V_COPIER + 0x10, 4, UAM_ACC_BE, 1);
}

static void dt_tick(void *ctx)
{
    dtdev *d = ctx;
    if (d->stop_at && uam_clock_now(d->clock) >= d->stop_at) {
        d->stop_at = 0;
        uam_machine_stop(d->m, 5);
        return;
    }
    if (d->port) {
        uint64_t v = 0;
        uam_space_read(d->space, WORD, 4, 0, &v);
        const uint8_t f[8] = { (uint8_t)d->id, (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
                               (uint8_t)(v >> 24), 0, 0, 0 };
        uam_link_send(d->port, 0, 0, UAM_LINK_DATA, f, sizeof(f));
    }
    if (!d->port || d->wire)
        uam_signal_set(&d->out, !d->out.level);
    if (d->steal_max) {
        /* (from the tick's number and time alone: the same however the run is cut) */
        const uint64_t k = uam_clock_now(d->clock) / d->period;
        uam_hart *h = uam_machine_hart(d->m, (unsigned)(k % uam_machine_nharts(d->m)));
        if (uam_hart_steal(h, uam_clock_now(uam_machine_clock(d->m)), 1 + k * 7 % d->steal_max)
            != UAM_OK)
            die("a steal refused");
    }
    if (d->slot) {   /* (from the tick's number too) one of its cards, or nothing */
        const uint64_t k = uam_clock_now(d->clock) / d->period;
        const unsigned want = (unsigned)(k / 3 * 5 % 7 % 3);
        if (k % 3 == 0)
            uam_slot_request(d->slot, want ? uam_slot_occupant_at(d->slot, want - 1) : NULL,
                             uam_clock_now(d->clock) + k * 11 % 97);
    }
    if (d->mfc)
        dt_remap(d);
    if (d->copier)
        dt_copy(d);
    uint64_t next = d->period;
    if (d->burst && ++d->nsent % d->burst == 0)   /* the last of a burst: silent for `gap` */
        next = d->gap;
    uam_clock_arm(d->clock, &d->t, uam_clock_now(d->clock) + next);
}

static bool dt_can(void *ctx) { (void)ctx; return true; }

static _Atomic uint64_t late_msgs;   /* messages delivered flagged late (any worker) */

static void dt_rx(void *ctx, const uam_link_msg *msg)
{
    dtdev *d = ctx;
    uint64_t v = 0;
    memcpy(&v, msg->data, msg->len < 8 ? msg->len : 8);
    if (msg->flags & UAM_LINK_F_LATE)
        atomic_fetch_add_explicit(&late_msgs, 1, memory_order_relaxed);
    take(d, msg->src, msg->seq, v);
    if (d->fwd)   /* a relay passes it on, with its own mark */
        uam_link_send(d->fwd, 0, 0, UAM_LINK_DATA, msg->data, msg->len);
}

/* A port that only takes in (its device's onward port hears the bus too). */
static void dt_rx_take(void *ctx, const uam_link_msg *msg)
{
    dtdev *d = ctx;
    uint64_t v = 0;
    memcpy(&v, msg->data, msg->len < 8 ? msg->len : 8);
    if (msg->flags & UAM_LINK_F_LATE)
        atomic_fetch_add_explicit(&late_msgs, 1, memory_order_relaxed);
    take(d, msg->src | 0x10000u, msg->seq, v);
}

static void dt_in(void *ctx, unsigned input, int level)
{
    dtdev *d = ctx;
    if (uam_world_sealed(uam_machine_world(d->m)))   /* sealing hands an input its level */
        take(d, input, 0, (uint64_t)level);
}

static void dt_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    dtdev *d = UAM_CONTAINER_OF(uam_device_of(brick), dtdev, dev);
    if (d->period)
        uam_clock_arm(d->clock, &d->t, uam_clock_now(d->clock) + d->period);
}

static void dt_destroy(uam_brick *brick)
{
    dtdev *d = UAM_CONTAINER_OF(uam_device_of(brick), dtdev, dev);
    uam_clock_cancel(d->clock, &d->t);
}

/* Its state: the timer, the fold, its line's level and its event order (count and hash),
 * so that a world snapshot holds the event order too and a restore puts it back. */
static void dt_save(uam_brick *brick, uam_state_writer *w)
{
    dtdev *d = UAM_CONTAINER_OF(uam_device_of(brick), dtdev, dev);
    uam_state_put_timer(w, &d->t);
    uam_state_put_u32(w, d->fold);
    uam_state_put_u32(w, (uint32_t)d->out.level);
    uam_state_put_u64(w, d->events);
    uam_state_put_u64(w, d->order);
    uam_state_put_u64(w, d->stop_at);
    uam_state_put_u64(w, d->nsent);
}

static void dt_restore(uam_brick *brick, uam_state_reader *r)
{
    dtdev *d = UAM_CONTAINER_OF(uam_device_of(brick), dtdev, dev);
    uam_state_get_timer(r, &d->t);
    d->fold = uam_state_get_u32(r);
    d->out.level = (int)uam_state_get_u32(r);
    d->events = uam_state_get_u64(r);
    d->order = uam_state_get_u64(r);
    d->stop_at = uam_state_get_u64(r);
    d->nsent = uam_state_get_u64(r);
}

static const uam_device_ops dt_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "dtester-dev", .save = dt_save,
               .restore = dt_restore, .reset = dt_reset, .destroy = dt_destroy },
};

/* ---- the worlds ---------------------------------------------------------------------------- */

/* A machine of a test board: what its link frontends took (its node's tap), kept by the
 * tester beside the snapshot (a restored run puts it back with the world's). */
typedef struct dt_tap {
    uam_machine *m;
    uint64_t     events, order;
} dt_tap;

typedef struct dt_world {
    uam_world *w;
    unsigned   n;
    dtdev     *dev[DT_MACHINES];          /* NULL: a machine without one */
    dt_tap     tap[DT_MACHINES];          /* m NULL: no tap */
    uam_device *bram[DT_MACHINES];        /* a bus-timed machine's memory device */
} dt_world;

enum { DT_IMG_A = 1, DT_IMG_B = 2, DT_IMG_MIPS = 4,
       DT_LATE_SAME = 8 };   /* late events allowed, as many in every run as the reference's
                              * but a restored one (held: machines made to move, REDESIGN
                              * 22.17) */

typedef struct dt_spec {
    const char *name;
    void      (*build)(dt_world *dw);      /* before sealing */
    void      (*ready)(dt_world *dw);      /* after sealing: the guests */
    uint64_t    end;                       /* world time of the last pause point, ps */
    uint64_t    seed;
    uint64_t  (*event_time)(uint64_t *seed);   /* a world time some event happens at (NULL:
                                                * one the probe run saw) */
    unsigned    images;                    /* the images it needs (DT_IMG_*) */
    uint64_t    group;                     /* a group_below that joins some of its machines
                                            * in thread groups (0: none) */
    void      (*points)(uint64_t *t);      /* its pause points (NULL: drawn) */
    uint64_t    group_always;              /* a group_below every threaded run of it takes */
    bool        stops;                     /* machines of it stop: its runs end under
                                            * UAM_WORLD_END_FIRST (but the reference's) */
} dt_spec;

static uam_machine *dt_machine_isa(dt_world *dw, const uam_isa *isa, unsigned harts, uint64_t hz)
{
    char name[8];
    snprintf(name, sizeof(name), "m%u", dw->n);
    uam_machine *m = uam_machine_new(dw->w, name);
    if (!m || uam_machine_add_harts(m, isa, harts) != UAM_OK
        || uam_space_map_ram(uam_machine_space(m), "ram", 0, 1u << 16) != UAM_OK
        || uam_clock_set_hz(uam_machine_clock(m), hz) != UAM_OK)
        die("cannot make a machine");
    uam_machine_set_reset_pc(m, CODE);
    dw->dev[dw->n++] = NULL;
    return m;
}

static uam_machine *dt_machine(dt_world *dw, uint64_t hz)
{
    return dt_machine_isa(dw, &uam_isa_rv32, 1, hz);
}

static dtdev *dt_device(dt_world *dw, uam_machine *m, uint64_t period)
{
    dtdev *d = uam_device_new(m, "dev", sizeof(*d), &dt_ops);
    if (!d)
        die("cannot make a device");
    d->m = m;
    d->clock = uam_machine_clock(m);
    d->space = uam_machine_space(m);
    d->period = period;
    d->id = dw->n - 1;
    d->order = UINT64_C(0xCBF29CE484222325);
    uam_timer_init(&d->t, dt_tick, d);
    dw->dev[dw->n - 1] = d;
    return d;
}

static uam_link_port *dt_port_fe(dtdev *d, const char *name, const char *bus, uint64_t lat_ps,
                                 void (*rx)(void *, const uam_link_msg *))
{
    uam_link_port *p = uam_machine_add_link_port(d->m, name, bus, lat_ps);
    if (!p)
        die("cannot add a link port");
    uam_link_port_set_frontend(p, dt_can, rx, NULL, d);
    return p;
}

static uam_link_port *dt_port(dtdev *d, const char *name, const char *bus, uint64_t lat_ps)
{
    return dt_port_fe(d, name, bus, lat_ps, dt_rx);
}

/* The device's line out and its two lines in. */
static void dt_lines(dtdev *d)
{
    uam_signal_init(&d->out);
    uam_line_out(&d->dev.brick, "out", &d->out);
    uam_line_in(&d->dev.brick, "in0", dt_in, d, 0);
    uam_line_in(&d->dev.brick, "in1", dt_in, d, 1);
}

static void dt_cross(dt_world *dw, const char *out, const char *in, uint64_t lat_ps)
{
    if (uam_wire_cross_named(dw->w, out, in, lat_ps) != UAM_OK)
        die("cannot draw a cross wire");
}

/* beacons */
#define B_N 16
static void beacons_build(dt_world *dw)
{
    for (unsigned i = 0; i < B_N; i++) {
        uam_machine *m = dt_machine(dw, 1000000000u);
        dtdev *d = dt_device(dw, m, 700 + 13 * i);
        d->port = dt_port(d, "net", "bus", (800 + 50 * i) * 1000);
    }
}
static void fold_all(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)
        put_guest(uam_world_machine(dw->w, i), G_FOLD);
}
static uint64_t beacons_event(uint64_t *s)   /* machine j's k-th message reaching the bus */
{
    const unsigned j = (unsigned)(xs(s) % B_N);
    const uint64_t k = 1 + xs(s) % 600;
    return (k * (700 + 13 * j) + 800 + 50 * j) * 1000;
}

/* wires: eight rates, the line of machine i to machines i+1 and i+2 */
#define W_N 8
static const uint64_t w_hz[W_N] = { 1000000000u, 500000000u, 300000000u, 250000000u,
                                    700000000u, 125000000u, 100000000u, 800000000u };
static void wires_build(dt_world *dw)
{
    for (unsigned i = 0; i < W_N; i++) {
        uam_machine *m = dt_machine(dw, w_hz[i]);
        dt_lines(dt_device(dw, m, 150 + 37 * i));
    }
    for (unsigned i = 0; i < W_N; i++)
        for (unsigned k = 1; k <= 2; k++) {
            char out[24], in[24];
            snprintf(out, sizeof(out), "m%u/dev:out", i);
            snprintf(in, sizeof(in), "m%u/dev:in%u", (i + k) % W_N, k - 1);
            dt_cross(dw, out, in, 1000000);
        }
}
static uint64_t wires_event(uint64_t *s)   /* a change of machine j at machine j+1's tick */
{
    const unsigned j = (unsigned)(xs(s) % W_N), r = (j + 1) % W_N;
    const uint64_t sent = (1 + xs(s) % 400) * (150 + 37 * j);          /* j's ticks */
    const uint64_t due = sent * 1000000000000u / w_hz[j] + 1000000;     /* world time */
    const uint64_t tick = (due * w_hz[r] + 999999999999u) / 1000000000000u;
    return tick * 1000000000000u / w_hz[r];
}

/* relays: s (busy, sends) -> r1 (asleep) -> r2 (asleep) -> c (busy, folds) */
static void relays_build(dt_world *dw)
{
    dtdev *s = dt_device(dw, dt_machine(dw, 1000000000u), 4000);
    dtdev *r1 = dt_device(dw, dt_machine(dw, 1000000000u), 0);
    dtdev *r2 = dt_device(dw, dt_machine(dw, 500000000u), 0);
    dtdev *c = dt_device(dw, dt_machine(dw, 1000000000u), 0);
    s->port = dt_port(s, "x", "x", 1200000);
    dt_port(r1, "x", "x", 1200000);
    r1->fwd = dt_port(r1, "y", "y", 700000);
    dt_port(r2, "y", "y", 700000);
    r2->fwd = dt_port(r2, "z", "z", 400000);
    dt_port(c, "z", "z", 400000);
}
static void relays_ready(dt_world *dw)
{
    put_guest(uam_world_machine(dw->w, 0), G_FOLD);
    put_guest(uam_world_machine(dw->w, 1), G_WAIT);
    put_guest(uam_world_machine(dw->w, 2), G_WAIT);
    put_guest(uam_world_machine(dw->w, 3), G_FOLD);
}
static uint64_t relays_event(uint64_t *s)
{
    const uint64_t k = 1 + xs(s) % 200;
    static const uint64_t hop[3] = { 1200000, 1900000, 2300000 };
    return k * 4000000 + hop[xs(s) % 3];
}

/* windows: b reads m through a window, m reads a; p and q exchange messages with b */
static void windows_build(dt_world *dw)
{
    uam_machine *a = dt_machine(dw, 1000000000u);
    uam_machine *m = dt_machine(dw, 1000000000u);
    uam_machine *b = dt_machine(dw, 1000000000u);
    dtdev *db = dt_device(dw, b, 1100);
    db->port = dt_port(db, "net", "bus", 1500000);
    for (unsigned k = 0; k < 2; k++) {
        dtdev *d = dt_device(dw, dt_machine(dw, 1000000000u), 800 + 300 * k);
        d->port = dt_port(d, "net", "bus", 1500000 + 500000 * k);
    }
    if (uam_space_map_remote(uam_machine_space(b), "window", WINDOW, 0x1000, uam_machine_space(m),
                             0x4000, NULL) != UAM_OK
        || uam_space_map_remote(uam_machine_space(m), "window", WINDOW, 0x1000,
                                uam_machine_space(a), 0x4000, NULL) != UAM_OK)
        die("cannot map the windows");
}
static void windows_ready(dt_world *dw)
{
    put_guest(uam_world_machine(dw->w, 0), G_BUSY);
    put_guest(uam_world_machine(dw->w, 1), G_WINDOW);
    put_guest(uam_world_machine(dw->w, 2), G_WINDOW);
    put_guest(uam_world_machine(dw->w, 3), G_FOLD);
    put_guest(uam_world_machine(dw->w, 4), G_FOLD);
}
static uint64_t windows_event(uint64_t *s)
{
    static const uint64_t per[3] = { 1100, 800, 1100 }, lat[3] = { 1500000, 1500000, 2000000 };
    const unsigned j = (unsigned)(xs(s) % 3);
    return (1 + xs(s) % 500) * per[j] * 1000 + lat[j];
}

/* pair, mips-pair: a test board of two machines and two of the tester's beside it. The
 * board's machines are numbered first (0, 1); their link frontends are tapped. */
static void board_listeners(dt_world *dw, const char *first, const char *second, uint64_t hz0,
                            uint64_t hz1)
{
    for (unsigned i = 0; i < 2; i++) {
        dw->dev[dw->n] = NULL;
        dw->tap[dw->n].m = uam_world_machine(dw->w, dw->n);
        dw->n++;
    }
    /* l0: a member of the board's bus "words" (sends nothing there), passing what it hears
     * on to l1 */
    const char *board = uam_machine_board_name(uam_world_machine(dw->w, 0));
    dtdev *l0 = dt_device(dw, dt_machine(dw, hz0), 0);
    dt_port(l0, "words", "words", 3000000);
    l0->fwd = dt_port_fe(l0, "side", "side", 4000000, dt_rx_take);
    /* l1: both bells by cross wires, beacons to l0 */
    dtdev *l1 = dt_device(dw, dt_machine(dw, hz1), 1700);
    l1->port = dt_port_fe(l1, "side", "side", 2500000, dt_rx_take);
    dt_lines(l1);
    char out[32];
    snprintf(out, sizeof(out), "%s/bell:ring", first);
    dt_cross(dw, out, "m3/dev:in0", 700000);
    snprintf(out, sizeof(out), "%s/bell:ring", second);
    dt_cross(dw, out, "m3/dev:in1", 900000);
    uam_machine_set_board_name(l0->m, board);   /* a world snapshot is of one board */
    uam_machine_set_board_name(l1->m, board);
}

static void pair_build(dt_world *dw)
{
    const uam_board_image images[2] = { { "a", img_a }, { "b", img_b } };
    const uam_board_config cfg = { .images = images, .n_images = 2 };
    if (test_board_pair.build(dw->w, &cfg) != UAM_OK || uam_world_nmachines(dw->w) != 2)
        die("cannot build pair-test");
    board_listeners(dw, "a", "b", 250000000u, 300000000u);
}

static void mips_pair_build(dt_world *dw)
{
    const uam_board_image images[2] = { { "rv", img_a }, { "mips", img_mips } };
    const uam_board_config cfg = { .images = images, .n_images = 2 };
    if (test_board_rv32_mips_pair.build(dw->w, &cfg) != UAM_OK || uam_world_nmachines(dw->w) != 2)
        die("cannot build rv32-mips-pair-test");
    board_listeners(dw, "rv", "mips", 200000000u, 450000000u);
}

static void listeners_ready(dt_world *dw)
{
    put_guest(uam_world_machine(dw->w, 2), G_FOLD);
    put_guest(uam_world_machine(dw->w, 3), G_FOLD);
}

/* cycles: machines on cycle clocks */
static uam_clock *dt_cycles(uam_machine *m, unsigned hart, uint32_t mul, uint32_t div, bool unit)
{
    char cn[24];
    snprintf(cn, sizeof(cn), "hart%u.cycles", hart);
    uam_hart *h = uam_machine_hart(m, hart);
    uam_clock *c = uam_cycle_clock(m, cn, uam_machine_clock(m), mul, div);
    if (!h || !c || uam_hart_set_clock(h, c) != UAM_OK || uam_hart_set_unit_cost(h, unit) != UAM_OK)
        die("cannot put a hart on a cycle clock");
    return c;
}

static void dt_on_clock(dtdev *d, uam_clock *c)
{
    if (uam_device_set_clock(&d->dev, c) != UAM_OK)
        die("cannot put a device on a clock");
    d->clock = c;
}

static uam_machine *dt_6502(dt_world *dw, uint64_t hz)
{
    uam_machine *m = dt_machine_isa(dw, &uam_isa_m6502, 1, hz);
    if (uam_m6502_configure(uam_machine_hart(m, 0), &uam_m6502_nmos) != UAM_OK)
        die("cannot configure a 6502");
    return m;
}

/* Exact: a hart on its costs (instructions of several cycles) only sends; machines that take
 * events in count one cycle an instruction (see cycle_costs_build). */
static void cycles_build(dt_world *dw)
{
    /* m0: a 6502 at 1 MHz on its costs, the device on the machine's clock: sends on c0 and
     * by its line */
    uam_machine *k0 = dt_6502(dw, 1000000u);
    dt_cycles(k0, 0, 1, 1, false);
    dtdev *d0 = dt_device(dw, k0, 45);
    d0->port = dt_port(d0, "c0", "c0", 30000000);
    dt_lines(d0);
    d0->wire = true;
    /* m1: a 6502 at 1.789773 MHz on its costs, the device on the hart's clock: sends on c1
     * and by its line */
    uam_machine *k1 = dt_6502(dw, 1789773u);
    uam_clock *c1 = dt_cycles(k1, 0, 1, 1, false);
    dtdev *d1 = dt_device(dw, k1, 60);
    dt_on_clock(d1, c1);
    d1->port = dt_port(d1, "c1", "c1", 25000000);
    dt_lines(d1);
    d1->wire = true;
    /* m2: an RV32 of two harts each on a cycle clock, in rounds of 50 ticks, at 50 MHz; its
     * guest (G_MIX) mixes both harts' stores into one word, so that a run that interleaves
     * them otherwise (a time limit that ended every hart's turn, before the limit paused
     * the running hart inside its turn: REDESIGN 19.9) differs */
    uam_machine *k2 = dt_machine_isa(dw, &uam_isa_rv32, 2, 50000000u);
    dt_cycles(k2, 0, 1, 1, true);
    dt_cycles(k2, 1, 1, 1, true);
    uam_machine_set_quantum(k2, 50);
    dtdev *d2 = dt_device(dw, k2, 700);
    d2->port = dt_port(d2, "cyc", "cyc", 20000000);
    dt_lines(d2);
    /* m3: an RV32 at 300 MHz whose hart counts 2 cycles of 3 root ticks, the device on it;
     * hears c1 */
    uam_machine *k3 = dt_machine(dw, 300000000u);
    uam_clock *c3 = dt_cycles(k3, 0, 2, 3, true);
    dtdev *d3 = dt_device(dw, k3, 900);
    dt_on_clock(d3, c3);
    dt_lines(d3);
    dt_port_fe(d3, "c1", "c1", 25000000, dt_rx_take);
    /* m4: an RV32 on the instruction clock at 1 GHz */
    dtdev *d4 = dt_device(dw, dt_machine(dw, 1000000000u), 1500);
    d4->port = dt_port(d4, "cyc", "cyc", 15000000);
    dt_lines(d4);
    d4->wire = true;
    /* m5: a 6502 at 2 MHz on a cycle clock of one cycle an instruction: on cyc, hears c0 */
    uam_machine *k5 = dt_6502(dw, 2000000u);
    dt_cycles(k5, 0, 1, 1, true);
    dtdev *d5 = dt_device(dw, k5, 80);
    d5->port = dt_port(d5, "cyc", "cyc", 10000000);
    dt_port_fe(d5, "c0", "c0", 30000000, dt_rx_take);
    dt_lines(d5);
    dt_cross(dw, "m3/dev:out", "m2/dev:in0", 2000000);
    dt_cross(dw, "m3/dev:out", "m5/dev:in0", 5000000);
    dt_cross(dw, "m1/dev:out", "m4/dev:in0", 3000000);
    dt_cross(dw, "m0/dev:out", "m4/dev:in1", 6000000);
    dt_cross(dw, "m4/dev:out", "m3/dev:in0", 4000000);
}
static void cycles_ready(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)   /* m0, m1, m5: the 6502s; m2's harts mix */
        put_guest(uam_world_machine(dw->w, i), i < 2 || i == 5 ? G_FOLD6502
                                               : i == 2 ? G_MIX : G_FOLD);
}

/*
 * cycle-costs: machines that take events in while their harts run on their costs. A known
 * defect until 22.17's fix: a hart on a cycle clock stopped at a time limit before an
 * instruction that STARTS at or past it, so an instruction of several cycles begun before a
 * turn's end carried the machine past its grant; an event due in that stretch, sent later by
 * a machine the grant waited on, was late, and where the turns were cut changed the result
 * (on the turn runner as on threads). A hart on a cost table now stops before an instruction
 * that would END past its time limit (run.c, limit_rule).
 */
static void cycle_costs_build(dt_world *dw)
{
    uam_machine *k0 = dt_6502(dw, 1000000u);
    dt_cycles(k0, 0, 1, 1, false);
    dtdev *d0 = dt_device(dw, k0, 45);
    d0->port = dt_port(d0, "cyc", "cyc", 30000000);
    dt_lines(d0);
    uam_machine *k1 = dt_6502(dw, 1789773u);
    uam_clock *c1 = dt_cycles(k1, 0, 1, 1, false);
    dtdev *d1 = dt_device(dw, k1, 60);
    dt_on_clock(d1, c1);
    d1->port = dt_port(d1, "cyc", "cyc", 25000000);
    dt_lines(d1);
    d1->wire = true;
    dtdev *d2 = dt_device(dw, dt_machine(dw, 1000000000u), 1500);
    d2->port = dt_port(d2, "cyc", "cyc", 15000000);
    dt_lines(d2);
    d2->wire = true;
    dt_cross(dw, "m2/dev:out", "m0/dev:in0", 5000000);
    dt_cross(dw, "m1/dev:out", "m2/dev:in0", 3000000);
}
static void cycle_costs_ready(dt_world *dw)
{
    put_guest(uam_world_machine(dw->w, 0), G_FOLD6502);
    put_guest(uam_world_machine(dw->w, 1), G_FOLD6502);
    put_guest(uam_world_machine(dw->w, 2), G_FOLD);
}

/*
 * held: machines on their cost tables joined by cross wires shorter than their instructions
 * (1 to 2 us; a 6502 at 1 MHz takes 2 to 7 us an instruction), and a bus: a machine stops
 * before an instruction that would end past its grant (REDESIGN 22.17), and every machine
 * is often held so at once, each waiting for another to move. The one furthest behind is
 * then made to move, past its grant by that instruction (uam_world_turns_forced), wherever
 * the runs are cut and on either runner: the records equal, no run hangs. Events due in such
 * a stretch arrive late, the same in every run (DT_LATE_SAME).
 */
static void held_build(dt_world *dw)
{
    uam_machine *k0 = dt_6502(dw, 1000000u);
    dt_cycles(k0, 0, 1, 1, false);
    dtdev *d0 = dt_device(dw, k0, 45);
    d0->port = dt_port(d0, "h", "h", 3000000);
    dt_lines(d0);
    d0->wire = true;
    uam_machine *k1 = dt_6502(dw, 1000000u);
    uam_clock *c1 = dt_cycles(k1, 0, 1, 1, false);
    dtdev *d1 = dt_device(dw, k1, 50);
    dt_on_clock(d1, c1);
    d1->port = dt_port(d1, "h", "h", 3000000);
    dt_lines(d1);
    d1->wire = true;
    uam_machine *k2 = dt_6502(dw, 1500000u);
    dt_cycles(k2, 0, 1, 1, false);
    dtdev *d2 = dt_device(dw, k2, 70);
    dt_lines(d2);
    d2->wire = true;
    dt_cross(dw, "m0/dev:out", "m1/dev:in0", 1000000);
    dt_cross(dw, "m1/dev:out", "m0/dev:in0", 1000000);
    dt_cross(dw, "m1/dev:out", "m2/dev:in0", 1500000);
    dt_cross(dw, "m2/dev:out", "m0/dev:in1", 2000000);
}
static void held_ready(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)
        put_guest(uam_world_machine(dw->w, i), G_FOLD6502);
}

/* stops: machines that stop (m1 at 205 us, m3 at 210 us, m5 at 430 us), beside machines
 * exchanging messages and line changes and a relay asleep in wfi (m2: m0's messages every
 * 4 us on bus x, passed on to m4 on bus y). Its threaded runs end under UAM_WORLD_END_FIRST
 * at each stop (dt_first_end). */
#define S_N 6
static const uint64_t s_hz[S_N] = { 1000000000u, 500000000u, 700000000u, 300000000u,
                                    800000000u, 250000000u };
static void stops_build(dt_world *dw)
{
    dtdev *d[S_N];
    for (unsigned i = 0; i < S_N; i++)
        d[i] = dt_device(dw, dt_machine(dw, s_hz[i]), i == 2 ? 0 : i ? 400 + 61 * i : 4000);
    d[0]->port = dt_port(d[0], "x", "x", 1200000);
    d[1]->port = dt_port(d[1], "net", "bus", 900000);
    dt_port(d[2], "x", "x", 1200000);
    d[2]->fwd = dt_port(d[2], "y", "y", 600000);
    d[3]->port = dt_port(d[3], "net", "bus", 1100000);
    dt_port(d[4], "y", "y", 600000);
    d[5]->port = dt_port(d[5], "net", "bus", 1200000);
    for (unsigned i = 0; i < S_N; i++)
        if (i != 2)
            dt_lines(d[i]);
    d[0]->wire = d[1]->wire = true;
    d[1]->stop_at = 102501;   /* 205 us */
    d[3]->stop_at = 63001;    /* 210 us */
    d[5]->stop_at = 107501;   /* 430 us */
    dt_cross(dw, "m0/dev:out", "m4/dev:in0", 1000000);
    dt_cross(dw, "m4/dev:out", "m3/dev:in0", 1500000);
    dt_cross(dw, "m1/dev:out", "m5/dev:in0", 2000000);
    dt_cross(dw, "m5/dev:out", "m0/dev:in0", 1700000);
}
static void stops_ready(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)
        put_guest(uam_world_machine(dw->w, i), i == 2 ? G_WAIT : G_FOLD);
}

/* takeback: a relay asleep in wfi (m2, 700 MHz) hearing two senders on one bus (m0 every 400
 * ticks at 1 GHz, ports of 800 ns, so that on threads its turns of half that end on its
 * timer's ticks and it sends at the very act it published; m1 every 461 at 500 MHz), passing
 * each on (600 ns) to m3, folding. Messages are often queued to the relay as it parks and
 * due at the tick its turn ended on. Found at T4b, both fixed: a park taken back that a
 * reader could take asleep (late events at m3), and the relay's stall count a round short
 * when a message due at its turn's end was taken in after the turn (the run loop counted
 * the round only where an idle reached a timer). */
static void takeback_build(dt_world *dw)
{
    static const uint64_t hz[4] = { 1000000000u, 500000000u, 700000000u, 800000000u };
    dtdev *d[4];
    for (unsigned i = 0; i < 4; i++)
        d[i] = dt_device(dw, dt_machine(dw, hz[i]), i == 0 ? 400 : i == 1 ? 461 : 0);
    d[0]->port = dt_port(d[0], "net", "bus", 800000);
    d[1]->port = dt_port(d[1], "net", "bus", 900000);
    dt_port(d[2], "net", "bus", 1000000);
    d[2]->fwd = dt_port(d[2], "y", "y", 600000);
    dt_port(d[3], "y", "y", 600000);
}
static void takeback_ready(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)
        put_guest(uam_world_machine(dw->w, i), i == 2 ? G_WAIT : G_FOLD);
}

/* takeback-harts: takeback with its relay (m2) a machine of two harts in rounds, each on a
 * cycle clock of unit cost, both asleep in wfi: messages due at the tick its run was cut at,
 * or armed while it parked (nothing armed). Such a machine counts its stall rounds where its
 * idle reaches a timer; an idle that stopped the run (at its time limit short of the timer,
 * with nothing armed) leaves the round over for the next run to go on with, and a timer
 * armed in between that is due where it stopped is counted where it fires (REDESIGN 22.17,
 * "Several harts on cycle clocks and the stall count"). Before that the stall count in its
 * snapshot depended on where runs were cut: the random and events routes differed from the
 * reference on the turn runner already. On threads a message due at a run's bound may be
 * taken in after that run, where the turn runner takes it in before: the time limit tested
 * before the barrier (REDESIGN 19.9) makes the pause there one state either way, the hart
 * whose wait reaches the limit paused inside its turn, the other behind (22.17, "A message
 * due at the tick a turn paused at": before it about one threaded run in 150 differed at a
 * pause point, m2's second hart behind). */
static void takeback_harts_build(dt_world *dw)
{
    static const uint64_t hz[4] = { 1000000000u, 500000000u, 700000000u, 800000000u };
    dtdev *d[4];
    for (unsigned i = 0; i < 4; i++) {
        uam_machine *m = i == 2 ? dt_machine_isa(dw, &uam_isa_rv32, 2, hz[i])
                                : dt_machine(dw, hz[i]);
        if (i == 2) {
            dt_cycles(m, 0, 1, 1, true);
            dt_cycles(m, 1, 1, 1, true);
            uam_machine_set_quantum(m, 300);
        }
        d[i] = dt_device(dw, m, i == 0 ? 400 : i == 1 ? 461 : 0);
    }
    d[0]->port = dt_port(d[0], "net", "bus", 800000);
    d[1]->port = dt_port(d[1], "net", "bus", 900000);
    dt_port(d[2], "net", "bus", 1000000);
    d[2]->fwd = dt_port(d[2], "y", "y", 600000);
    dt_port(d[3], "y", "y", 600000);
}

/* held-harts: held with its first machine (m0) of two 6502 harts in rounds of 40 ticks on
 * their cost tables: such a machine is held short of its grant by the hart whose turn it is,
 * which pauses the run there (REDESIGN 19.9), and, the first created, is the one made to move
 * (uam_world_turns_forced) at most of the fixpoints where every machine is held at once (6515
 * of the reference's 9769 forced turns; m2 the rest). */
static void held_harts_build(dt_world *dw)
{
    uam_machine *k0 = dt_machine_isa(dw, &uam_isa_m6502, 2, 1000000u);
    for (unsigned h = 0; h < 2; h++) {
        if (uam_m6502_configure(uam_machine_hart(k0, h), &uam_m6502_nmos) != UAM_OK)
            die("cannot configure a 6502");
        dt_cycles(k0, h, 1, 1, false);
    }
    uam_machine_set_quantum(k0, 40);
    dtdev *d0 = dt_device(dw, k0, 45);
    d0->port = dt_port(d0, "h", "h", 3000000);
    dt_lines(d0);
    d0->wire = true;
    uam_machine *k1 = dt_6502(dw, 1000000u);
    uam_clock *c1 = dt_cycles(k1, 0, 1, 1, false);
    dtdev *d1 = dt_device(dw, k1, 50);
    dt_on_clock(d1, c1);
    d1->port = dt_port(d1, "h", "h", 3000000);
    dt_lines(d1);
    d1->wire = true;
    uam_machine *k2 = dt_6502(dw, 1500000u);
    dt_cycles(k2, 0, 1, 1, false);
    dtdev *d2 = dt_device(dw, k2, 70);
    dt_lines(d2);
    d2->wire = true;
    dt_cross(dw, "m0/dev:out", "m1/dev:in0", 1000000);
    dt_cross(dw, "m1/dev:out", "m0/dev:in0", 1000000);
    dt_cross(dw, "m1/dev:out", "m2/dev:in0", 1500000);
    dt_cross(dw, "m2/dev:out", "m0/dev:in1", 2000000);
}

/* parks: s (busy) sends a burst of four messages 300 ns apart every 75 us on a broadcast bus
 * to five machines asleep in wfi, and nothing between: the last message of a burst reaches
 * machines that have just gone back to wait (parking, under the drawn pause of a parking
 * machine), and nothing else is sent to them until the next burst. A pause point in each
 * silence: a message such a machine was not woken for shows there. */
#define P_N 5
#define P_PERIOD 75000u   /* ticks (ns) */
static void parks_build(dt_world *dw)
{
    static const uint64_t hz[P_N] = { 1000000000u, 700000000u, 300000000u, 1000000000u,
                                      250000000u };
    dtdev *s = dt_device(dw, dt_machine(dw, 1000000000u), 300);
    s->burst = 4;
    s->gap = P_PERIOD - 900;
    s->port = dt_port(s, "net", "net", 1000000);
    for (unsigned k = 0; k < P_N; k++)
        dt_port(dt_device(dw, dt_machine(dw, hz[k]), 0), "net", "net", 1000000);
}
static void parks_ready(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)
        put_guest(uam_world_machine(dw->w, i), i ? G_WAIT : G_FOLD);
}
static void parks_points(uint64_t *t)   /* 40 us into each silence; the last at the end */
{
    for (unsigned i = 0; i < DT_POINTS - 1; i++)
        t[i] = (40000 + (uint64_t)P_PERIOD * i) * 1000;
    t[DT_POINTS - 1] = (uint64_t)P_PERIOD * DT_POINTS * 1000;
}
static uint64_t parks_event(uint64_t *s)   /* message j of burst i reaching the bus */
{
    const uint64_t i = xs(s) % DT_POINTS, j = xs(s) % 4;
    return (300 + P_PERIOD * i + 300 * j + 1000) * 1000;
}

/* mates: a (busy) and b (asleep in wfi) one thread group (their bus of 300 ns, below the
 * group_below every run takes); a sends to b every 2 us, the sender's way (no queue), and b
 * passes each on at once to r, a busy machine of another group (2 us), whose line reaches
 * a (2 us). r reads a's act and b's park: a mate asleep with an event armed when a turn of
 * a ends must be woken before a's act is published, or r takes b to wait for what reaches
 * it and runs past what b passes on. */
static void mates_build(dt_world *dw)
{
    dtdev *a = dt_device(dw, dt_machine(dw, 1000000000u), 2000);
    a->port = dt_port(a, "ab", "ab", 300000);
    dt_lines(a);
    dtdev *b = dt_device(dw, dt_machine(dw, 1000000000u), 0);
    dt_port(b, "ab", "ab", 300000);
    b->fwd = dt_port(b, "br", "br", 2000000);
    dtdev *r = dt_device(dw, dt_machine(dw, 1000000000u), 1500);
    dt_lines(r);
    dt_port_fe(r, "br", "br", 2000000, dt_rx_take);
    dt_cross(dw, "m2/dev:out", "m0/dev:in0", 2000000);
}
static void mates_ready(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)
        put_guest(uam_world_machine(dw->w, i), i == 1 ? G_WAIT : G_FOLD);
}

/* wakes: s, the only machine that is busy, sends every 1.5 us to six machines asleep in wfi on
 * one bus, each of which takes the message in and sleeps again: often every machine but s has
 * counted itself out of the run while s is still waking the others in its turn. A sender that
 * woke a machine before it had counted it in let that machine count itself out first, and the
 * run end there, s short of the bound (REDESIGN 22.17: the mismatch of 2026-12-21). */
#define K_N 6
static void wakes_build(dt_world *dw)
{
    static const uint64_t hz[K_N] = { 1000000000u, 700000000u, 300000000u, 1000000000u,
                                      250000000u, 500000000u };
    dtdev *s = dt_device(dw, dt_machine(dw, 1000000000u), 1500);
    s->port = dt_port(s, "net", "net", 1000000);
    for (unsigned k = 0; k < K_N; k++)
        dt_port(dt_device(dw, dt_machine(dw, hz[k]), 0), "net", "net", 1000000);
}
static uint64_t wakes_event(uint64_t *s)
{
    return ((1 + xs(s) % 398) * 1500 + 1000) * 1000;
}

/*
 * steals: harts on cycle clocks of one cycle an instruction, without bus timing, whose device
 * steals 1 to 40 cycles from them at each tick (uam_hart_steal: a DMA that holds the bus). Such
 * a steal is taken whole at an instruction boundary, and one that would end past the time limit
 * holds the hart there (REDESIGN 23.4), so a machine of unit cost stands short of its grant as
 * one on a cost table does (22.17), which the threaded runner must see on every cycle clock.
 * The joins are longer than any steal: nothing is late.
 */
static dtdev *steals_machine(dt_world *dw, unsigned harts, uint64_t hz, uint64_t period,
                             uint64_t steal_max)
{
    uam_machine *m = dt_machine_isa(dw, &uam_isa_rv32, harts, hz);
    for (unsigned h = 0; h < harts; h++)
        dt_cycles(m, h, 1, 1, true);
    dtdev *d = dt_device(dw, m, period);
    d->steal_max = steal_max;
    dt_lines(d);
    d->wire = true;
    return d;
}
static void steals_build(dt_world *dw)
{
    dtdev *d0 = steals_machine(dw, 1, 10000000u, 97, 40);
    d0->port = dt_port(d0, "st", "st", 5000000);
    dtdev *d1 = steals_machine(dw, 1, 7000000u, 61, 25);
    d1->port = dt_port(d1, "st", "st", 6000000);
    dtdev *d2 = dt_device(dw, dt_machine(dw, 100000000u), 1300);
    dt_lines(d2);
    d2->port = dt_port(d2, "st", "st", 5000000);
    d2->wire = true;
    dt_cross(dw, "m0/dev:out", "m1/dev:in0", 5000000);
    dt_cross(dw, "m1/dev:out", "m0/dev:in0", 5000000);
    dt_cross(dw, "m2/dev:out", "m0/dev:in1", 7000000);
}

/* steals-held: the same with cross wires shorter than the steals (1 us, 10 ticks): every
 * machine often held before a steal at once, each waiting for another to move, and the one
 * furthest behind made to move past its grant by that steal (uam_world_turns_forced). On
 * threads that rests on the runner taking a hart of unit cost as one that can be held
 * (threaded_runner.c, `holds`): without it no worker finds the fixpoint, and the run hangs. */
static void steals_held_build(dt_world *dw)
{
    steals_machine(dw, 1, 10000000u, 97, 40);
    steals_machine(dw, 1, 10000000u, 89, 40);
    steals_machine(dw, 1, 8000000u, 71, 30);
    dt_cross(dw, "m0/dev:out", "m1/dev:in0", 1000000);
    dt_cross(dw, "m1/dev:out", "m0/dev:in0", 1000000);
    dt_cross(dw, "m1/dev:out", "m2/dev:in0", 1500000);
    dt_cross(dw, "m2/dev:out", "m0/dev:in1", 1000000);
}

/* steal-harts: machines of several harts in rounds with steals from each hart in turn: m0
 * three RV32 harts of unit cost (one at 2/3 of the root), their guest mixing every hart's
 * stores into one word (G_MIX: another interleaving is another word); m1 two 6502 harts on
 * their cost tables; an RV32 on the instruction clock. (It found what test_turn_cut's
 * `arrivals` now holds down: a message due between the hart that a timer waited for and the
 * one furthest on, handed over with an earlier one.) */
static void steal_harts_build(dt_world *dw)
{
    uam_machine *k0 = dt_machine_isa(dw, &uam_isa_rv32, 3, 10000000u);
    dt_cycles(k0, 0, 1, 1, true);
    dt_cycles(k0, 1, 2, 3, true);
    dt_cycles(k0, 2, 1, 1, true);
    uam_machine_set_quantum(k0, 50);
    dtdev *d0 = dt_device(dw, k0, 67);
    d0->steal_max = 30;
    d0->port = dt_port(d0, "sh", "sh", 9000000);
    dt_lines(d0);
    uam_machine *k1 = dt_machine_isa(dw, &uam_isa_m6502, 2, 2000000u);
    for (unsigned h = 0; h < 2; h++) {
        if (uam_m6502_configure(uam_machine_hart(k1, h), &uam_m6502_nmos) != UAM_OK)
            die("cannot configure a 6502");
        dt_cycles(k1, h, 1, 1, false);
    }
    uam_machine_set_quantum(k1, 40);
    dtdev *d1 = dt_device(dw, k1, 53);
    d1->steal_max = 12;
    d1->port = dt_port(d1, "sh", "sh", 25000000);
    dt_lines(d1);
    d1->wire = true;
    dtdev *d2 = dt_device(dw, dt_machine(dw, 100000000u), 2100);
    dt_lines(d2);
    d2->port = dt_port(d2, "sh", "sh", 15000000);
    d2->wire = true;
    dt_cross(dw, "m1/dev:out", "m0/dev:in0", 20000000);
    dt_cross(dw, "m2/dev:out", "m1/dev:in0", 18000000);
}
static void steal_harts_ready(dt_world *dw)
{
    put_guest(uam_world_machine(dw->w, 0), G_MIX);
    put_guest(uam_world_machine(dw->w, 1), G_FOLD6502);
    put_guest(uam_world_machine(dw->w, 2), G_FOLD);
}

/*
 * bus: bus-timed machines (REDESIGN 23), a 6502 and a Z80, whose loop reads and writes a
 * memory device that logs every access at its cycle, stalls each one, steals cycles for a DMA
 * the guest starts and for one of its own timer's, and interrupts the guest: the log, in the
 * machine's snapshot, holds the cycle of each access, so that where one lands inside its
 * instruction reaches the records. What arrives (messages, a cross wire, folded into RAM) is
 * what the loop adds. Beside them an RV32 on the instruction clock.
 */
static void bus_machine(dt_world *dw, const uam_isa *isa, uint64_t hz, uint64_t stall,
                        const char *irq)
{
    uam_machine *m = dt_machine_isa(dw, isa, 1, hz);
    uam_hart *h = uam_machine_hart(m, 0);
    if ((isa == &uam_isa_z80 ? uam_z80_configure(h, &uam_z80_nmos_ref)
                             : uam_m6502_configure(h, &uam_m6502_nmos)) != UAM_OK)
        die("cannot configure a hart");
    uam_clock *c = dt_cycles(m, 0, 1, 1, false);
    uam_device *b = test_busram_create(m, "bram", BRAM, BRAM_N);
    if (!b || uam_hart_set_bus_timing(h, true) != UAM_OK
        || uam_space_map_device(uam_machine_space(m), b, BRAM, BRAM_N,
                                &(uam_map_attrs){ .prio = 1 }) != UAM_OK
        || uam_device_set_clock(b, c) != UAM_OK || uam_wire_named(m, "bram:irq", irq) != UAM_OK
        || test_busram_set_stall(b, stall) != UAM_OK
        || test_busram_set_dma(b, h, B_DMA, 7) != UAM_OK
        /* one access may add its stall, the DMA it starts and a steal of the timer fired at it */
        || uam_device_max_stall(b, stall + 7 + 7) != UAM_OK)
        die("cannot make a bus-timed machine");
    test_busram_set_line_at(b, B_LINE);
    dw->bram[dw->n - 1] = b;
}
static void bus_build(dt_world *dw)
{
    bus_machine(dw, &uam_isa_m6502, 1000000u, 1, "hart0:irq0");
    dtdev *d0 = dt_device(dw, uam_world_machine(dw->w, 0), 83);
    d0->port = dt_port(d0, "bt", "bt", 40000000);
    dt_lines(d0);
    d0->wire = true;
    bus_machine(dw, &uam_isa_z80, 3000000u, 2, "hart0:int");
    dtdev *d1 = dt_device(dw, uam_world_machine(dw->w, 1), 311);
    d1->port = dt_port(d1, "bt", "bt", 45000000);
    dt_lines(d1);
    d1->wire = true;
    dtdev *d2 = dt_device(dw, dt_machine(dw, 100000000u), 7100);
    d2->port = dt_port(d2, "bt", "bt", 50000000);
    dt_lines(d2);
    d2->wire = true;
    dt_cross(dw, "m0/dev:out", "m1/dev:in0", 40000000);
    dt_cross(dw, "m1/dev:out", "m0/dev:in0", 35000000);
    dt_cross(dw, "m2/dev:out", "m0/dev:in1", 60000000);
}
static void bus_ready(dt_world *dw)
{
    put_guest(uam_world_machine(dw->w, 0), G_BUS6502);
    put_guest(uam_world_machine(dw->w, 1), G_BUSZ80);
    put_guest(uam_world_machine(dw->w, 2), G_FOLD);
    test_busram_set_period(dw->bram[0], 131, 131);
    test_busram_dma_every(dw->bram[0], 57, 57, 5);
    test_busram_set_period(dw->bram[1], 401, 401);
    test_busram_dma_every(dw->bram[1], 149, 149, 6);
}

/*
 * slots: each machine's device asks for a change of its slot every third tick, 0 to 96 ticks
 * ahead. A card runs by itself from the reset that puts it in (test_card_autorun): its line
 * reaches the device through the slot, its count the last word of its memory. The slot's
 * `present` crosses to the other machine. The guest's loop loads, adds to and stores a word at
 * WINDOW, which is the card's memory while one is in and a RAM of a lower priority while none
 * is: its word tells at which instruction the regions changed.
 */
static dtdev *slots_machine(dt_world *dw, uint64_t hz, uint64_t period, uint64_t card_period)
{
    uam_machine *m = dt_machine(dw, hz);
    uam_space *sp = uam_machine_space(m);
    dtdev *d = dt_device(dw, m, period);
    dt_lines(d);
    d->port = dt_port(d, "sl", "sl", 1000000 + period * 100);
    d->slot = test_card_slot(m, "slot0", sp, WINDOW - TEST_CARD_RAM_SIZE);
    if (!d->slot
        || uam_space_map_ram_ex(sp, "under", WINDOW, TEST_CARD_RAM_SIZE,
                                &(uam_map_attrs){ .prio = -1 }, NULL) != UAM_OK
        || uam_wire_named(m, "slot0:irq", "dev:in0") != UAM_OK)
        die("cannot place a slot");
    for (unsigned k = 0; k < 2; k++)
        test_card_autorun(uam_slot_occupant_at(d->slot, k), card_period + 17 * k);
    return d;
}
static void slots_build(dt_world *dw)
{
    slots_machine(dw, 1000000000u, 1100, 230);
    slots_machine(dw, 300000000u, 410, 97);
    dt_cross(dw, "m0/slot0:present", "m1/dev:in1", 1000000);
    dt_cross(dw, "m1/slot0:present", "m0/dev:in1", 1200000);
}
static void slots_ready(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)
        put_guest(uam_world_machine(dw->w, i), G_WINDOW);
}

/* calls: handlers that keep a state, change lines and charge (uam/calls.h). */
static uam_call_verdict dt_call(void *ctx, uam_hart *h, uam_call *c)
{
    dtdev *d = ctx;
    uint64_t v;
    uam_hart_reg_read(h, "a0", &v);
    d->called = (d->called * 0x9E3779B1u) ^ (uint32_t)(v + uam_clock_now(uam_machine_clock(d->m)));
    if (!(d->called & 63))
        uam_signal_set(&d->out, !d->out.level);
    uam_hart_reg_write(h, "a0", d->called);
    c->cycles = d->called >> 8 & 15;
    if (c->cycles > 12)
        c->cycles = 0;
    return UAM_CALL_ANSWERED;
}
static void dt_call_save(void *ctx, uam_state_writer *w) { uam_state_put_u32(w, ((dtdev *)ctx)->called); }
static void dt_call_restore(void *ctx, uam_state_reader *r) { ((dtdev *)ctx)->called = uam_state_get_u32(r); }
static void dt_calls(dtdev *d)
{
    uam_instrument *i = uam_calls_create(d->m, "calls0", NULL, &(uam_calls_config){
        .fn = dt_call, .ctx = d, .max_cycles = 12, .save = dt_call_save, .restore = dt_call_restore });
    if (!i || uam_instrument_save_as(i, "calls0") != UAM_OK)
        die("cannot place the calls");
}
static void calls_build(dt_world *dw)
{
    dtdev *d0 = steals_machine(dw, 1, 10000000u, 97, 20);
    d0->port = dt_port(d0, "ca", "ca", 9000000);
    dt_calls(d0);
    dtdev *d1 = steals_machine(dw, 3, 7000000u, 161, 9);
    uam_machine_set_quantum(d1->m, 50);
    d1->port = dt_port(d1, "ca", "ca", 9000000);
    dt_calls(d1);
    dtdev *d2 = dt_device(dw, dt_machine(dw, 100000000u), 1300);
    dt_lines(d2);
    d2->port = dt_port(d2, "ca", "ca", 9000000);
    dt_calls(d2);
    dt_cross(dw, "m0/dev:out", "m1/dev:in0", 9000000);
    dt_cross(dw, "m1/dev:out", "m2/dev:in0", 9000000);
    dt_cross(dw, "m2/dev:out", "m0/dev:in0", 9000000);
}
static void calls_ready(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)
        put_guest(uam_world_machine(dw->w, i), G_CALLS);
}

/*
 * maps: SPUs whose memory flow controllers find their addresses through a table of pages
 * (uam/dma_map.h, boards/iomap.c) that the device's ticks change while commands wait for their
 * time: transfers and atomic commands miss, stand and go on. What moves is what arrived (the
 * fold) and what the guests count, so a command done under another table shows.
 */
static void maps_machine(dt_world *dw, uint64_t hz, uint64_t period, uint32_t delay)
{
    uam_machine *m = dt_machine_isa(dw, &uam_isa_spu, 1, hz);
    dtdev *d = dt_device(dw, m, period);
    dt_lines(d);
    d->wire = true;
    d->port = dt_port(d, "mp", "mp", 2000000);
    uam_space *mem = uam_space_new(m, "memory");
    const uam_spu_mfc_config c = { .local = d->space, .main = mem, .local_size = 1u << 16, .delay = delay, .queue = 3 };
    d->iomap = test_iomap_create(m, "iomap");
    d->mfc = uam_spu_mfc_create(m, "mfc", &c);
    uam_port_offer_notify(&d->dev.brick, "error", &dt_error_ops, d);
    if (!mem || !d->iomap || !d->mfc || uam_space_map_ram(mem, "main", 0, 1u << 16) != UAM_OK
        || uam_port_join_named(m, "hart0:mfc", "mfc:mfc") != UAM_OK
        || uam_port_join_named(m, "mfc:events", "hart0:events") != UAM_OK
        || uam_port_join_named(m, "mfc:error", "dev:error") != UAM_OK
        || uam_port_join_named(m, "mfc:map", "iomap:dma-map") != UAM_OK)
        die("cannot place a memory flow controller");
}
static void maps_build(dt_world *dw)
{
    maps_machine(dw, 1000000000u, 1100, 300);
    maps_machine(dw, 300000000u, 410, 1);
    maps_machine(dw, 700000000u, 530, 0);
    for (unsigned i = 0; i < 3; i++) {
        char out[16], in[16];
        snprintf(out, sizeof(out), "m%u/dev:out", i);
        snprintf(in, sizeof(in), "m%u/dev:in0", (i + 1) % 3);
        dt_cross(dw, out, in, 1500000);
    }
}
static void maps_ready(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)
        put_guest(uam_world_machine(dw->w, i), G_MAPS);
}

/*
 * views: devices behind a hart's own translation (uam_hart_offer_dma_map), while the hart
 * rewrites the table its view reads: a copy done an instruction early or late, on one route
 * or another, finds other pages. The device and the hart are of one machine, so on one thread
 * at a time (a view of another machine's hart is refused when the world is sealed).
 */
static void views_machine(dt_world *dw, uint64_t hz, uint64_t period, uint32_t delay, unsigned harts)
{
    uam_machine *m = dt_machine_isa(dw, &uam_isa_arm, harts, hz);
    dtdev *d = dt_device(dw, m, period);
    dt_lines(d);
    d->wire = true;
    d->port = dt_port(d, "vw", "vw", 2000000);
    d->copier = test_copier_create(m, "copier", delay);
    if (!d->copier || uam_space_map_ram(d->space, "tables", V_L1, 0x10000) != UAM_OK
        || uam_space_map_device(d->space, d->copier, V_COPIER, TEST_COPIER_SIZE, NULL) != UAM_OK
        || uam_hart_offer_dma_map(uam_machine_hart(m, harts - 1), "dma-map", UAM_DMA_VIEW_USER) != UAM_OK
        || uam_port_join(uam_port_of(&d->copier->brick, "map"),
                         uam_port_of(uam_hart_brick(uam_machine_hart(m, harts - 1)), "dma-map")) != UAM_OK)
        die("cannot place a copier");
}
static void views_build(dt_world *dw)
{
    views_machine(dw, 1000000000u, 1100, 300, 1);
    views_machine(dw, 300000000u, 410, 1, 2);
    views_machine(dw, 700000000u, 530, 0, 1);
    for (unsigned i = 0; i < 3; i++) {
        char out[16], in[16];
        snprintf(out, sizeof(out), "m%u/dev:out", i);
        snprintf(in, sizeof(in), "m%u/dev:in0", (i + 1) % 3);
        dt_cross(dw, out, in, 1500000);
    }
}
static void views_ready(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)
        put_guest(uam_world_machine(dw->w, i), G_VIEWS);
}

static const dt_spec worlds[] = {
    { "beacons", beacons_build, fold_all, 600000000, 0x9E3779B97F4A7C15u, beacons_event, 0, 0,
      NULL, 0, false },
    { "wires", wires_build, fold_all, 600000000, 0xD1B54A32D192ED03u, wires_event, 0, 0, NULL,
      0, false },
    { "relays", relays_build, relays_ready, 900000000, 0xA0761D6478BD642Fu, relays_event, 0,
      1000000, NULL, 0, false },
    { "windows", windows_build, windows_ready, 500000000, 0xE7037ED1A0B428DBu, windows_event,
      0, 0, NULL, 0, false },
    { "pair", pair_build, listeners_ready, 600000000, 0x8EBC6AF09C88C6E3u, NULL,
      DT_IMG_A | DT_IMG_B, 800000, NULL, 0, false },
    { "mips-pair", mips_pair_build, listeners_ready, 600000000, 0x589965CC75374CC3u, NULL,
      DT_IMG_A | DT_IMG_MIPS, 800000, NULL, 0, false },
    { "cycles", cycles_build, cycles_ready, 3000000000u, 0x1D8E4E27C47D124Fu, NULL, 0,
      2500000, NULL, 0, false },
    { "cycle-costs", cycle_costs_build, cycle_costs_ready, 3000000000u, 0x2F3D9F8C1B6A0E57u,
      NULL, 0, 0, NULL, 0, false },
    { "held", held_build, held_ready, 6000000000u, 0x243F6A8885A308D3u, NULL, DT_LATE_SAME,
      0, NULL, 0, false },
    { "takeback", takeback_build, takeback_ready, 600000000, 0x6A09E667F3BCC908u, NULL, 0, 0,
      NULL, 0, false },
    { "takeback-harts", takeback_harts_build, takeback_ready, 600000000, 0xBB67AE8584CAA73Bu,
      NULL, 0, 0, NULL, 0, false },
    { "held-harts", held_harts_build, held_ready, 6000000000u, 0x3C6EF372FE94F82Cu, NULL,
      DT_LATE_SAME, 0, NULL, 0, false },
    { "stops", stops_build, stops_ready, 600000000, 0x3C6EF372FE94F82Bu, NULL, 0, 700000, NULL,
      0, true },
    { "parks", parks_build, parks_ready, 600000000, 0xA54FF53A5F1D36F1u, parks_event, 0, 0,
      parks_points, 0, false },
    { "mates", mates_build, mates_ready, 600000000, 0x510E527FADE682D1u, NULL, 0, 0, NULL,
      1000000, false },
    { "steals", steals_build, fold_all, 2000000000u, 0x1F83D9ABFB41BD6Bu, NULL, 0, 0, NULL, 0,
      false },
    { "steals-held", steals_held_build, fold_all, 1000000000u, 0x5BE0CD19137E2179u, NULL,
      DT_LATE_SAME, 0, NULL, 0, false },
    { "steal-harts", steal_harts_build, steal_harts_ready, 2000000000u, 0xCBBB9D5DC1059ED8u,
      NULL, 0, 0, NULL, 0, false },
    { "bus", bus_build, bus_ready, 6000000000u, 0x629A292A367CD507u, NULL, 0, 0, NULL, 0,
      false },
    { "slots", slots_build, slots_ready, 600000000, 0x452821E638D01377u, NULL, 0, 1100000, NULL,
      0, false },
    { "calls", calls_build, calls_ready, 1500000000u, 0x13198A2E03707344u, NULL, 0, 0, NULL, 0,
      false },
    { "maps", maps_build, maps_ready, 600000000, 0xA4093822299F31D0u, NULL, 0, 1300000, NULL, 0,
      false },
    { "views", views_build, views_ready, 600000000, 0x082EFA98EC4E6C89u, NULL, 0, 1300000, NULL, 0,
      false },
    { "wakes", wakes_build, parks_ready, 600000000, 0x9B05688C2B3E6C1Fu, wakes_event, 0, 0,
      NULL, 0, false },
};
#define N_WORLDS (sizeof(worlds) / sizeof(worlds[0]))

/* The options a world's images come by. */
static const char *images_text(unsigned images)
{
    return images == (DT_IMG_A | DT_IMG_B) ? "--image-a and --image-b"
           : images == (DT_IMG_A | DT_IMG_MIPS) ? "--image-a and --image-mips" : "images";
}

/* The world's images are there (or it needs none). */
static bool dt_has_images(const dt_spec *spec)
{
    return (!(spec->images & DT_IMG_A) || img_a) && (!(spec->images & DT_IMG_B) || img_b)
           && (!(spec->images & DT_IMG_MIPS) || img_mips);
}

/* ---- records ------------------------------------------------------------------------------- */

typedef struct dt_point {
    uint64_t time;                                   /* the pause point, world time in ps */
    uint64_t digest;                                 /* the world snapshot's */
    uint64_t mdigest[DT_MACHINES];                   /* each machine's part */
    uint64_t events[DT_MACHINES], order[DT_MACHINES];   /* each machine's event order */
    uint64_t tick[DT_MACHINES];                      /* where each stands (its clock) */
    uint8_t  reason[DT_MACHINES];                    /* why each stopped (uam_world_reason) */
} dt_point;

typedef struct dt_record {
    unsigned n, k;                                   /* machines, pause points */
    dt_point pt[DT_POINTS];
    uint64_t late;          /* link ports' and cross wires' late counts at the end */
    unsigned workers;       /* the threaded runner's (1: the turn runner) */
    /* what perturb_seed drew (the threaded runner with a seed) */
    uint64_t draws[UAM_THREADED_DRAW_KINDS];
    int      worker_of[DT_MACHINES];
    bool     dealt;         /* the deal is not the round robin in the order created */
    unsigned n_log[DT_MACHINES];
    uint64_t log[DT_MACHINES][UAM_THREADED_DRAW_LOG];
    /* runs ended by a stop under UAM_WORLD_END_FIRST, and how many broke 22.6's promise */
    unsigned first_ends, stop_bad;
    char     stop_why[400];
    /* an ahead run (dt_run_ahead): how far past the middle pause point it ran before the
     * restore, how many machines the restore restored, and whether the world then stood as
     * the snapshot (its digest the middle pause point's) */
    uint64_t ahead_ps;
    unsigned n_restored;
    bool     cut_bad;
    bool     turn_bad;      /* the turn check found a turn that is not right: */
    char     turn_why[900];
} dt_record;

/* The next run is the reference (its events, and turns, kept); else a run is checked against
 * the last one, its turns one by one too with `tc_same`. */
static bool tc_ref, tc_same;

static void dt_run_on(const dt_spec *spec, int rt, bool restored, dt_record *rec,
                      const uam_threaded_runner_config *thr, unsigned hooks, bool first);
static void wd_arm(const char *what, const char *replay);   /* the watchdog, below */
static void wd_disarm(void);

/* An ahead run (dt_run_ahead): the restored run's snapshot at the middle pause point, the
 * world run on past it for a stretch drawn from `ahead_seed` only (not to the end), then
 * restored whole or (partial) by uam_world_snapshot_restore_changed. --interp: every
 * machine on the interpreter, the reference too. */
static bool     ahead_on, ahead_partial;
static uint64_t ahead_seed;

/* The probe run of a world without an event formula: event times the turn runner saw. */
static struct { uint64_t *t; size_t n; bool done; } probes[N_WORLDS];

static uint64_t dt_event(const dt_spec *spec, uint64_t *s)
{
    if (spec->event_time)
        return spec->event_time(s);
    const size_t w = (size_t)(spec - worlds);
    if (!probes[w].done) {
        dt_record rec;
        probing = true;
        probe_n = 0;
        dt_run_on(spec, -1, false, &rec, NULL, 0, false);
        probing = false;
        probes[w].t = malloc((probe_n ? probe_n : 1) * sizeof(uint64_t));
        if (!probes[w].t)
            die("out of memory");
        memcpy(probes[w].t, probe_t, probe_n * sizeof(uint64_t));
        probes[w].n = probe_n;
        probes[w].done = true;
    }
    return probes[w].n ? probes[w].t[xs(s) % probes[w].n] : 1 + xs(s) % spec->end;
}

/* The pause points of spec: DT_POINTS times in (0, end], half drawn on event times, half
 * anywhere, sorted and distinct, the last `end`. */
static void dt_points(const dt_spec *spec, uint64_t *t)
{
    if (spec->points) {
        spec->points(t);
        return;
    }
    uint64_t s = spec->seed;
    unsigned k = 0;
    while (k < DT_POINTS - 1) {
        uint64_t v = k & 1 ? dt_event(spec, &s) : 1 + xs(&s) % spec->end;
        if (v == 0 || v >= spec->end)
            continue;
        bool had = false;
        for (unsigned i = 0; i < k; i++)
            had |= t[i] == v;
        if (!had)
            t[k++] = v;
    }
    t[k++] = spec->end;
    for (unsigned a = 1; a < k; a++)
        for (unsigned b = a; b > 0 && t[b - 1] > t[b]; b--) {
            uint64_t x = t[b];
            t[b] = t[b - 1];
            t[b - 1] = x;
        }
}

static void dt_note(dt_world *dw, dt_point *p, uint64_t time)
{
    uam_world_snapshot *ws = NULL;
    if (uam_world_snapshot_take(dw->w, &ws) != UAM_OK)
        die("no world snapshot");
    p->time = time;
    p->digest = uam_world_snapshot_digest(ws);
    for (unsigned i = 0; i < dw->n; i++) {
        p->mdigest[i] = uam_snapshot_digest(uam_world_snapshot_machine(ws, i));
        p->events[i] = dw->dev[i] ? dw->dev[i]->events : dw->tap[i].events;
        p->order[i] = dw->dev[i] ? dw->dev[i]->order : dw->tap[i].order;
        p->tick[i] = uam_clock_now(uam_machine_clock(uam_world_machine(dw->w, i)));
        p->reason[i] = (uint8_t)uam_world_reason(dw->w, i);
    }
    uam_world_snapshot_forget(dw->w, ws);
    uam_world_snapshot_free(ws);
}

/* A board machine's link frontend took a message (on that machine's thread). */
static void dt_tap_fn(void *ctx, const uam_link_port *p, const uam_link_msg *msg, bool out)
{
    if (out)
        return;
    dt_tap *t = ctx;
    uint64_t v = 0;
    memcpy(&v, msg->data, msg->len < 8 ? msg->len : 8);
    if (msg->flags & UAM_LINK_F_LATE)
        atomic_fetch_add_explicit(&late_msgs, 1, memory_order_relaxed);
    t->events++;
    t->order = fnv(fnv(fnv(fnv(fnv(t->order, uam_clock_now(uam_machine_clock(t->m))), msg->src),
                           msg->seq), v), uam_link_port_index(p));
    probe_note(t->m);
    tc_event(t->m, t->events, t->order, msg->src, v);
}

/* A run's route: the bounds of its uam_world_run calls (the pause points among them). */
typedef enum { R_WHOLE, R_FINE, R_RANDOM, R_EVENTS, R_ROUTES } route;
static const char *const route_names[R_ROUTES] = { "whole", "fine", "random", "events" };

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static size_t dt_route(const dt_spec *spec, const uint64_t *pts, route r, uint64_t **out)
{
    size_t cap = DT_POINTS + 4096, n = 0;
    uint64_t *b = malloc(cap * sizeof(*b)), s = spec->seed ^ 0x5DEECE66Du;
    if (!b)
        die("out of memory");
    for (unsigned i = 0; i < DT_POINTS; i++)
        b[n++] = pts[i];
    switch (r) {
    case R_WHOLE:
    case R_ROUTES:
        break;
    case R_FINE:
        for (uint64_t t = 333000; t < spec->end; t += 333000) {
            if (n == cap && !(b = realloc(b, (cap *= 2) * sizeof(*b))))
                die("out of memory");
            b[n++] = t;
        }
        break;
    case R_RANDOM:
        for (unsigned i = 0; i < 48; i++)
            b[n++] = 1 + xs(&s) % spec->end;
        break;
    case R_EVENTS:
        for (unsigned i = 0; i < 64; i++) {
            uint64_t t = dt_event(spec, &s);
            b[n++] = t;
            b[n++] = t - 1;
            b[n++] = t + 1;
        }
        break;
    }
    qsort(b, n, sizeof(*b), cmp_u64);
    size_t m = 0;
    for (size_t i = 0; i < n; i++)
        if (b[i] && b[i] <= spec->end && (!m || b[m - 1] != b[i]))
            b[m++] = b[i];
    *out = b;
    return m;
}

/* Spec's world made, sealed and ready: on the turn runner, or with `thr` the threaded runner
 * (`hooks`: its test hooks); `first`: its runs end under UAM_WORLD_END_FIRST. */
static void dt_make(const dt_spec *spec, dt_world *dw, const uam_threaded_runner_config *thr,
                    unsigned hooks, bool first)
{
    memset(dw, 0, sizeof(*dw));
    if (!(dw->w = uam_world_new()))
        die("cannot make a world");
    spec->build(dw);
    if (thr) {
        if (!uam_world_add_threaded_runner(dw->w, "runner", thr))
            die("cannot place the threaded runner");
        uam_world_threaded_test_hooks(dw->w, hooks);
    }
    if (uam_world_seal(dw->w) != UAM_OK)
        die(uam_world_fit_error(dw->w) ? uam_world_fit_error(dw->w) : "sealing failed");
    if (first)
        uam_world_set_end(dw->w, UAM_WORLD_END_FIRST);
    spec->ready(dw);
    for (unsigned i = 0; i < dw->n; i++) {
        uam_machine *m = uam_world_machine(dw->w, i);
        uam_machine_set_jit(m, !dt_interp);
        if (dw->tap[i].m) {
            uam_link_node *node = uam_machine_link_node(m);
            if (!node)
                die("a board's machine without a link node");
            dw->tap[i].order = UINT64_C(0xCBF29CE484222325);
            uam_link_node_set_tap(node, dt_tap_fn, &dw->tap[i]);
        }
    }
}

/* ---- runs ended by a stop (UAM_WORLD_END_FIRST, REDESIGN 22.6) ---------------------------- */

/*
 * At a pause point ended by the first stop, the stopped machine and every machine at or
 * behind its time must be the turn runner's, and every machine past it is marked ahead
 * (uam_world_ahead). Compared there: each machine's OWN state, not its snapshot's digest:
 * its clock, its device's fold and event order, its guest's word. A machine's snapshot
 * also holds what is in flight to it, and the machines ahead of the stop sent where host
 * timing let them (each such event due past the stop, so taken by no machine behind it),
 * so a machine behind's digest there is host-timed too. A machine that waits may idle on
 * up to the stop's time with such an event in flight: its clock may stand anywhere from
 * where it began to wait to the stop's first tick. A following run to a bound gives the
 * turn runner's digests at the next pause point (the reference's, compared as everywhere).
 */
typedef struct dt_own {
    uint64_t now, events, order, word;
    uint32_t fold;
} dt_own;

static void dt_own_of(const dt_world *dw, unsigned i, dt_own *o)
{
    uam_machine *m = uam_world_machine(dw->w, i);
    memset(o, 0, sizeof(*o));
    o->now = uam_clock_now(uam_machine_clock(m));
    o->events = dw->dev[i] ? dw->dev[i]->events : dw->tap[i].events;
    o->order = dw->dev[i] ? dw->dev[i]->order : dw->tap[i].order;
    o->fold = dw->dev[i] ? dw->dev[i]->fold : 0;
    uam_space_read(uam_machine_space(m), WORD, 4, 0, &o->word);
}

/* The first tick of machine m's clock at or past world time t (as the runner bounds it). */
static uint64_t dt_tick_of(uam_machine *m, uint64_t t)
{
    uint64_t num, den;
    uam_clock_rate(uam_machine_clock(m), &num, &den);
    const unsigned __int128 d = (unsigned __int128)den * UINT64_C(1000000000000);
    return (uint64_t)(((unsigned __int128)t * num + d - 1) / d);
}

#define DT_STOPS 8
/* A world's stops, from the turn runner: (machine, world time) in the order of time, then
 * machine; every machine at each stop's time (a run bounded there) and as it ends. */
typedef struct dt_stopref {
    bool     done;
    unsigned n;
    unsigned m[DT_STOPS];
    uint64_t t[DT_STOPS];
    dt_own   at[DT_STOPS][DT_MACHINES];
    dt_own   post[DT_MACHINES];       /* a machine that stopped: as it stopped */
} dt_stopref;
static dt_stopref stopref[N_WORLDS];

static const dt_stopref *dt_stops(const dt_spec *spec)
{
    dt_stopref *sr = &stopref[spec - worlds];
    if (sr->done)
        return sr;
    sr->done = true;
    dt_world dw;
    dt_make(spec, &dw, NULL, 0, false);
    if (uam_world_run(dw.w, spec->end))
        die("a world ended before its bound");
    for (unsigned i = 0; i < dw.n; i++) {
        dt_own_of(&dw, i, &sr->post[i]);
        if (uam_world_reason(dw.w, i) == UAM_STOP_NONE || sr->n == DT_STOPS)
            continue;
        const uint64_t t = uam_machine_world_time(uam_world_machine(dw.w, i));
        unsigned k = sr->n++;
        for (; k > 0 && sr->t[k - 1] > t; k--) {   /* (machines come in order: ties stay) */
            sr->t[k] = sr->t[k - 1];
            sr->m[k] = sr->m[k - 1];
        }
        sr->t[k] = t;
        sr->m[k] = i;
    }
    uam_world_free(dw.w);
    dt_make(spec, &dw, NULL, 0, false);
    for (unsigned k = 0; k < sr->n; k++) {
        if (uam_world_run(dw.w, sr->t[k]))
            die("a world ended before its bound");
        for (unsigned i = 0; i < dw.n; i++)
            dt_own_of(&dw, i, &sr->at[k][i]);
    }
    uam_world_free(dw.w);
    return sr;
}

static void stop_bad(dt_record *rec, const char *fmt, ...)
{
    if (rec->stop_bad++)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(rec->stop_why, sizeof(rec->stop_why), fmt, ap);
    va_end(ap);
}

/* A run to `bound` ended by a stop: the stop the turn runner's (the first in world time of
 * the machines not stopped before the run, `done`), the stopped machine and every machine
 * not past its time the turn runner's, and on threads every machine past it marked. */
static void dt_first_end(const dt_spec *spec, const dt_world *dw, dt_record *rec, uint64_t bound,
                         const bool *done, bool threads)
{
    const dt_stopref *sr = dt_stops(spec);
    rec->first_ends++;
    const int e = uam_world_ended_by(dw->w);
    int k = -1;
    for (unsigned j = 0; j < sr->n && k < 0; j++)
        if (!done[sr->m[j]] && sr->t[j] < bound)
            k = (int)j;
    if (k < 0 || e != (int)sr->m[k]) {
        stop_bad(rec, "a run to %llu ps ended by m%d's stop, not m%d's",
                 (unsigned long long)bound, e, k < 0 ? -1 : (int)sr->m[k]);
        return;
    }
    const uint64_t at = sr->t[k];
    dt_own o;
    dt_own_of(dw, (unsigned)e, &o);
    if (uam_machine_world_time(uam_world_machine(dw->w, (unsigned)e)) != at
        || memcmp(&o, &sr->post[e], sizeof(o)))
        stop_bad(rec, "the stop at %llu ps: the stopped machine m%d is not the turn runner's "
                 "(tick %llu, %llu events)", (unsigned long long)at, e,
                 (unsigned long long)o.now, (unsigned long long)o.events);
    for (unsigned i = 0; i < dw->n; i++) {
        if ((int)i == e)
            continue;
        dt_own_of(dw, i, &o);
        const bool past = o.now > dt_tick_of(uam_world_machine(dw->w, i), at);
        const bool ahead = uam_world_ahead(dw->w, i);
        if (threads && past != ahead) {
            stop_bad(rec, "the stop at %llu ps (m%d's): m%u %s (tick %llu)",
                     (unsigned long long)at, e, i, ahead ? "is marked ahead but stands at or "
                     "behind the stop" : "stands past the stop, not marked ahead",
                     (unsigned long long)o.now);
            continue;
        }
        if (past)
            continue;
        const dt_own *ref = done[i] ? &sr->post[i] : &sr->at[k][i];
        if (o.now < ref->now || o.events != ref->events || o.order != ref->order
            || o.fold != ref->fold || o.word != ref->word)
            stop_bad(rec, "the stop at %llu ps (m%d's): m%u, at or behind it, is not the turn "
                     "runner's: tick %llu not %llu, %llu events not %llu, word %08llx not "
                     "%08llx", (unsigned long long)at, e, i, (unsigned long long)o.now,
                     (unsigned long long)ref->now, (unsigned long long)o.events,
                     (unsigned long long)ref->events, (unsigned long long)o.word,
                     (unsigned long long)ref->word);
    }
}

/* A run to `bound` (under UAM_WORLD_END_FIRST: every run ended by a stop checked, and run
 * again to the bound). */
static void dt_run_to(const dt_spec *spec, const dt_world *dw, dt_record *rec, uint64_t bound,
                      bool first, bool threads)
{
    for (unsigned guard = 0;; guard++) {
        bool done[DT_MACHINES];
        for (unsigned i = 0; i < dw->n; i++)
            done[i] = uam_world_reason(dw->w, i) != UAM_STOP_NONE;
        if (!uam_world_run(dw->w, bound)) {
            tc_bounded(dw->w, bound);
            return;
        }
        if (!first || uam_world_ended_by(dw->w) < 0 || guard > DT_MACHINES) {
            if (!first)
                die("a world ended before its bound");
            stop_bad(rec, "a run to %llu ps ended (ended by %d)", (unsigned long long)bound,
                     uam_world_ended_by(dw->w));
            return;
        }
        dt_first_end(spec, dw, rec, bound, done, threads);
    }
}

/*
 * Run spec's world to its pause points, through the bounds of `route`, recording at each.
 * The runner is the turn runner, or with `thr` the threaded runner (`hooks`: its test
 * hooks). `restored`: at the middle pause point take a world snapshot, run on to the end,
 * restore it and run the second half again (rec then holds the second half's records from
 * the second run; the devices' event orders come back with the snapshot, which holds them,
 * and the taps' with the tester's copy). `first`: under UAM_WORLD_END_FIRST, each run ended
 * by a stop checked (dt_first_end) and run on to its bound. Route -1: the probe run, to the
 * end in one run.
 */
static void dt_run_on(const dt_spec *spec, int rt, bool restored, dt_record *rec,
                      const uam_threaded_runner_config *thr, unsigned hooks, bool first)
{
    uint64_t pts[DT_POINTS], *bounds = NULL;
    size_t nb = 0;
    if (rt >= 0) {
        dt_points(spec, pts);
        nb = dt_route(spec, pts, (route)rt, &bounds);
    }
    if (first)
        dt_stops(spec);
    dt_world dw;
    dt_make(spec, &dw, thr, hooks, first);
    memset(rec, 0, sizeof(*rec));
    rec->n = dw.n;
    rec->k = DT_POINTS;
    if (rt < 0) {   /* the probe run */
        if (uam_world_run(dw.w, spec->end))
            die("a world ended before its bound");
        uam_world_free(dw.w);
        return;
    }
    tc_begin(tc_ref ? TC_RECORD : TC_CHECK, tc_ref || tc_same, dw.w, dw.n);
    const unsigned mid = DT_POINTS / 2;
    uam_world_snapshot *ws = NULL;
    dt_tap taps[DT_MACHINES];
    const bool ahead = restored && ahead_on;
    uint64_t stop_at = UINT64_MAX;   /* an ahead run's end of its first pass */
    for (int pass = 0; pass < (restored ? 2 : 1); pass++) {
        unsigned p = pass ? mid + 1 : 0;
        for (size_t i = 0; i < nb; i++) {
            if (pass && bounds[i] <= pts[mid])
                continue;
            if (!pass && bounds[i] >= stop_at) {
                dt_run_to(spec, &dw, rec, stop_at, first, thr != NULL);
                break;
            }
            dt_run_to(spec, &dw, rec, bounds[i], first, thr != NULL);
            if (p < DT_POINTS && bounds[i] == pts[p]) {
                if (!(ahead && ws && !pass))   /* (past the snapshot an ahead run's first
                                                * pass takes none: its baseline stays the
                                                * snapshot's) */
                    dt_note(&dw, &rec->pt[p], pts[p]);
                if (restored && !pass && p == mid) {
                    if (uam_world_snapshot_take(dw.w, &ws) != UAM_OK)
                        die("no world snapshot");
                    memcpy(taps, dw.tap, sizeof(taps));
                    if (ahead) {
                        /* the stretch: a picosecond to a nanosecond, to a microsecond, to
                         * the next pause point, or anywhere up to the end */
                        uint64_t sd = ahead_seed * UINT64_C(0x9E3779B97F4A7C15) + 1;
                        const uint64_t room = spec->end - pts[mid];
                        const uint64_t span[4] = { 1000, 1000000, pts[mid + 1] - pts[mid], room };
                        const uint64_t lim = span[ahead_seed % 4] < room ? span[ahead_seed % 4]
                                                                          : room;
                        rec->ahead_ps = 1 + xs(&sd) % lim;
                        stop_at = pts[mid] + rec->ahead_ps;
                    }
                }
                p++;
            }
        }
        if (restored && !pass) {
            unsigned nr = dw.n;
            if ((ahead && ahead_partial
                 ? uam_world_snapshot_restore_changed(dw.w, ws, &nr)
                 : uam_world_snapshot_restore(dw.w, ws)) != UAM_OK)
                die("no restore");
            rec->n_restored = nr;
            memcpy(dw.tap, taps, sizeof(taps));
            for (unsigned m = 0; m < dw.n; m++)
                tc_restored(m, dw.dev[m] ? dw.dev[m]->events : dw.tap[m].events,
                            dw.dev[m] ? dw.dev[m]->order : dw.tap[m].order);
            if (ahead) {   /* the world as the snapshot: its digest the middle point's */
                dt_point at;
                dt_note(&dw, &at, pts[mid]);
                rec->cut_bad = at.digest != rec->pt[mid].digest;
                for (unsigned m = 0; m < dw.n; m++)
                    rec->cut_bad |= at.mdigest[m] != rec->pt[mid].mdigest[m]
                                    || at.events[m] != rec->pt[mid].events[m]
                                    || at.order[m] != rec->pt[mid].order[m];
            }
        }
    }
    rec->turn_bad = tc_end(dw.w, rec->turn_why, sizeof(rec->turn_why));
    for (unsigned i = 0; i < dw.n; i++) {   /* every link port's late count, every inbox's */
        uam_machine *m = uam_world_machine(dw.w, i);
        const uam_link_node *node = uam_machine_link_node(m);
        for (unsigned k = 0; node && k < uam_link_node_ports(node); k++)
            rec->late += uam_link_port_stats(uam_link_node_port(node, k))->late;
        rec->late += uam_machine_cross_late(m);
    }
    if (ws) {
        uam_world_snapshot_forget(dw.w, ws);
        uam_world_snapshot_free(ws);
    }
    rec->workers = thr ? uam_world_workers(dw.w) : 1;
    if (thr && thr->perturb_seed) {
        uam_world_threaded_draws(dw.w, rec->draws);
        for (unsigned i = 0; i < dw.n; i++) {
            rec->worker_of[i] = uam_world_threaded_worker(dw.w, i);
            const int g = uam_world_thread_group(dw.w, i);
            rec->dealt |= rec->workers && g >= 0
                          && rec->worker_of[i] != (int)((unsigned)g % rec->workers);
        }
        for (unsigned k = 0; k < rec->workers && k < DT_MACHINES; k++)
            rec->n_log[k] = uam_world_threaded_draw_log(dw.w, k, rec->log[k],
                                                        UAM_THREADED_DRAW_LOG);
    }
    uam_world_free(dw.w);
    free(bounds);
}

static void dt_run(const dt_spec *spec, route r, bool restored, dt_record *rec)
{
    dt_run_on(spec, (int)r, restored, rec, NULL, 0, false);
}

/* Spec's reference: the whole route on the turn runner, which the runs after it are checked
 * against (the records by dt_equal, the turns by the turn check). */
static void dt_reference(const dt_spec *spec, dt_record *ref)
{
    wd_arm("the reference run", NULL);
    tc_ref = true;
    dt_run(spec, R_WHOLE, false, ref);
    tc_ref = false;
    wd_disarm();
}

/* Equal records, or the first difference into why (and its pause point into *at, when given:
 * -1 none). */
static bool dt_equal_at(const dt_record *a, const dt_record *b, char *why, size_t n, int *at)
{
    if (at)
        *at = -1;
    for (unsigned p = 0; p < a->k; p++) {
        if (at)
            *at = (int)p;
        const dt_point *x = &a->pt[p], *y = &b->pt[p];
        if (x->time != y->time) {
            snprintf(why, n, "pause point %u: at %llu ps, not %llu", p,
                     (unsigned long long)y->time, (unsigned long long)x->time);
            return false;
        }
        for (unsigned i = 0; i < a->n; i++)
            if (x->mdigest[i] != y->mdigest[i] || x->events[i] != y->events[i]
                || x->order[i] != y->order[i]) {
                snprintf(why, n, "pause point %u (%llu ps): machine m%u first differs: digest "
                         "%016llx not %016llx, %llu events not %llu, order %016llx not %016llx",
                         p, (unsigned long long)x->time, i, (unsigned long long)y->mdigest[i],
                         (unsigned long long)x->mdigest[i], (unsigned long long)y->events[i],
                         (unsigned long long)x->events[i], (unsigned long long)y->order[i],
                         (unsigned long long)x->order[i]);
                return false;
            }
        if (x->digest != y->digest) {
            snprintf(why, n, "pause point %u (%llu ps): the world's digest %016llx not %016llx "
                     "(every machine's equal: the world's own state)", p,
                     (unsigned long long)x->time, (unsigned long long)y->digest,
                     (unsigned long long)x->digest);
            return false;
        }
    }
    if (at)
        *at = -1;
    return true;
}

static bool dt_equal(const dt_record *a, const dt_record *b, char *why, size_t n)
{
    return dt_equal_at(a, b, why, n, NULL);
}

/* Where every machine stood at pause point p of a run that differs, beside the reference:
 * its clock's tick and why it stopped (a machine short of the bound, past it, or stopped
 * where the reference's runs on shows here, which a digest alone does not say). */
static void dt_where(const dt_record *ref, const dt_record *g, int p)
{
    if (p < 0)
        return;
    printf("dtester:   at pause point %d, tick (the reference's) and stop reason:", p);
    for (unsigned i = 0; i < g->n; i++) {
        const dt_point *x = &ref->pt[p], *y = &g->pt[p];
        printf(" m%u %llu", i, (unsigned long long)y->tick[i]);
        if (y->tick[i] != x->tick[i])
            printf(" (%llu)", (unsigned long long)x->tick[i]);
        if (y->reason[i] || x->reason[i])
            printf(" r%u (r%u)", y->reason[i], x->reason[i]);
    }
    printf("\n");
}

/* The first turn of it that is not right. */
static void dt_turn_line(const dt_record *g)
{
#ifdef DT_TURNS
    printf("dtester:   the first turn that is not right: %s\n", g->turn_bad ? g->turn_why
           : "none (every turn within its grant, its events the reference's)");
#else
    (void)g;
#endif
}

static void dt_print(const dt_spec *spec, const dt_record *r)
{
    for (unsigned p = 0; p < r->k; p++) {
        uint64_t ev = 0, ord = UINT64_C(0xCBF29CE484222325);
        for (unsigned i = 0; i < r->n; i++) {
            ev += r->pt[p].events[i];
            ord = fnv(ord, r->pt[p].order[i]);
        }
        printf("ref: %s point %u time=%llu digest=%016llx events=%llu orders=%016llx\n",
               spec->name, p, (unsigned long long)r->pt[p].time,
               (unsigned long long)r->pt[p].digest, (unsigned long long)ev,
               (unsigned long long)ord);
    }
    printf("ref: %s machines=%u late=%llu\n", spec->name, r->n, (unsigned long long)r->late);
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

/* ---- the watchdog: a run that does not end fails the tester, with its replay line -------- */

#define WD_PERIODS 15u
static unsigned wd_secs = 20;   /* --watchdog S: host seconds without progress (0: no limit) */
static unsigned wd_left;        /* periods the run may still take */
static uint64_t wd_moved;       /* tc_moved when the period began */
static char     wd_text[1400];
static size_t   wd_len;

/* (Async-signal-safe calls only.) */
static void wd_fire(int sig)
{
    (void)sig;
    const uint64_t moved = tc_moved();
    if (moved != wd_moved && wd_left) {
        wd_moved = moved;
        wd_left--;
        alarm(wd_secs);
        return;
    }
    static const char still[] = "dtester: watchdog: no machine moved in the last period\n";
    static const char slow[] = "dtester: watchdog: machines still move, every period used\n";
    ssize_t r = write(STDOUT_FILENO, wd_text, wd_len);
    r = moved == wd_moved ? write(STDOUT_FILENO, still, sizeof(still) - 1)
                          : write(STDOUT_FILENO, slow, sizeof(slow) - 1);
    (void)r;
    _exit(1);
}

/* Arm it for a run: `what` and the line that replays it, printed if it fires. */
static void wd_arm(const char *what, const char *replay)
{
    if (!wd_secs)
        return;
    fflush(stdout);
    const int n = snprintf(wd_text, sizeof(wd_text), "dtester: watchdog: %s did not end "
                           "(periods of %u s of host time)\n%s%sdtester: FAIL\n", what, wd_secs,
                           replay ? replay : "", replay ? "\n" : "");
    wd_len = n < 0 ? 0 : (size_t)n < sizeof(wd_text) ? (size_t)n : sizeof(wd_text) - 1;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = wd_fire;
    sigaction(SIGALRM, &sa, NULL);
    wd_left = WD_PERIODS - 1;
    wd_moved = tc_moved();
    alarm(wd_secs);
}

static void wd_disarm(void)
{
    alarm(0);
}

/* ---- options ------------------------------------------------------------------------------ */

static const char *only_world;   /* --world NAME */
static uint64_t    group_below;  /* --group-below PS */
static bool        show_draws;   /* --draws */

/* The worlds a mode runs: not the one --world leaves out; one without its images is left out
 * with a line. */
static bool dt_wanted(const dt_spec *spec)
{
    if (only_world && strcmp(only_world, spec->name) != 0)
        return false;
    if (!dt_has_images(spec)) {
        printf("dtester: %s: left out (no %s)\n", spec->name, images_text(spec->images));
        return false;
    }
    return true;
}

static const dt_spec *dt_find(const char *name)
{
    for (unsigned w = 0; w < N_WORLDS; w++)
        if (!strcmp(worlds[w].name, name))
            return &worlds[w];
    return NULL;
}

/* The command that runs one threaded run again, into buf. */
static const char *fmt_replay(char *buf, size_t n, const dt_spec *spec, route r, bool restored,
                              const uam_threaded_runner_config *c, unsigned hooks)
{
    size_t k = 0;
#define DT_PUT(...)                                                                          \
    do {                                                                                     \
        const int w_ = snprintf(buf + k, n - k, __VA_ARGS__);                                \
        k = w_ < 0 ? k : k + (size_t)w_ < n ? k + (size_t)w_ : n - 1;                        \
    } while (0)
    DT_PUT("dtester: replay: %s replay %s %#llx --route %s%s", argv0, spec->name,
           (unsigned long long)c->perturb_seed, route_names[r], restored ? " --restored" : "");
    if (c->threads)
        DT_PUT(" --threads %u", c->threads);
    if (c->group_below)
        DT_PUT(" --group-below %llu", (unsigned long long)c->group_below);
    if (restored && ahead_on)
        DT_PUT(" --ahead %#llx%s", (unsigned long long)ahead_seed, ahead_partial ? " --partial" : "");
    if (dt_interp)
        DT_PUT(" --interp");
    if (hooks & UAM_THREADED_TAKE_IN_FIRST)
        DT_PUT(" --planted");
    if (spec->images & DT_IMG_A)
        DT_PUT(" --image-a %s", img_a);
    if (spec->images & DT_IMG_B)
        DT_PUT(" --image-b %s", img_b);
    if (spec->images & DT_IMG_MIPS)
        DT_PUT(" --image-mips %s", img_mips);
#undef DT_PUT
    return buf;
}

static void print_replay(const dt_spec *spec, route r, bool restored,
                         const uam_threaded_runner_config *c, unsigned hooks)
{
    char b[1024];
    printf("%s\n", fmt_replay(b, sizeof(b), spec, r, restored, c, hooks));
}

/* The group_below of a threaded run of spec: the world's own (every run), or the one that
 * groups some of its machines on one run in four. */
static uint64_t group_of(const dt_spec *spec, unsigned s)
{
    return spec->group_always ? spec->group_always : s % 4 == 3 ? spec->group : 0;
}

/* ---- the reference half ----------------------------------------------------------------- */

/* The command that runs a world's reference half again (the turn runner: the same each time). */
static const char *fmt_check(char *buf, size_t n, const dt_spec *spec)
{
    snprintf(buf, n, "dtester: again: %s check --world %s%s%s%s%s%s%s%s", argv0, spec->name,
             dt_interp ? " --interp" : "", spec->images & DT_IMG_A ? " --image-a " : "",
             spec->images & DT_IMG_A ? img_a : "", spec->images & DT_IMG_B ? " --image-b " : "",
             spec->images & DT_IMG_B ? img_b : "", spec->images & DT_IMG_MIPS ? " --image-mips "
             : "", spec->images & DT_IMG_MIPS ? img_mips : "");
    return buf;
}

static void print_check(const dt_spec *spec)
{
    char b[1024];
    printf("%s\n", fmt_check(b, sizeof(b), spec));
}

static void wd_check(const dt_spec *spec, const char *what)
{
    char b[1024], wd[120];
    snprintf(wd, sizeof(wd), "world %s, %s run", spec->name, what);
    wd_arm(wd, fmt_check(b, sizeof(b), spec));
}

/* How many turns the turn check held to the reference; false: none, though the build wraps
 * the core's run. */
static bool print_turns(void)
{
#ifdef DT_TURNS
    printf("dtester: %llu turns checked against the reference\n", (unsigned long long)tc.checked);
    return tc.checked != 0;
#else
    printf("dtester: turns not checked one by one (this linker does not wrap symbols)\n");
    return true;
#endif
}

/* Ahead runs a world in check: AHEAD_DRAWS stretches, each restored whole and partly. */
#define AHEAD_DRAWS 8

static int check(void)
{
    static const struct { route r; bool restored, first; const char *name; } runs[] = {
        { R_WHOLE, false, false, "repeat" }, { R_FINE, false, false, "fine" },
        { R_RANDOM, false, false, "random" }, { R_EVENTS, false, false, "events" },
        { R_WHOLE, true, false, "restored" },
        /* a world whose machines stop: under UAM_WORLD_END_FIRST, each stop checked */
        { R_WHOLE, false, true, "first" }, { R_EVENTS, false, true, "first-events" },
    };
    int bad = 0;
    for (unsigned w = 0; w < N_WORLDS; w++) {
        if (!dt_wanted(&worlds[w]))
            continue;
        const double t0 = now_s();
        dt_record ref, got;
        atomic_store(&late_msgs, 0);
        dt_reference(&worlds[w], &ref);
        uint64_t events = 0;
        for (unsigned i = 0; i < ref.n; i++)
            events += ref.pt[DT_POINTS - 1].events[i];
        const bool same = worlds[w].images & DT_LATE_SAME;
        bool ok = (same || ref.late == 0) && events > 0;
        if (!ok)
            printf("dtester: %s: the reference: %llu late, %llu events\n", worlds[w].name,
                   (unsigned long long)ref.late, (unsigned long long)events);
        unsigned nruns = 0;
        for (unsigned k = 0; k < sizeof(runs) / sizeof(runs[0]); k++) {
            char why[400];
            if (runs[k].first && !worlds[w].stops)
                continue;
            nruns++;
            tc_same = k == 0;   /* the repeated run: the reference's turns one by one */
            wd_check(&worlds[w], runs[k].name);
            dt_run_on(&worlds[w], (int)runs[k].r, runs[k].restored, &got, NULL, 0,
                      runs[k].first);
            wd_disarm();
            tc_same = false;
            if (!dt_equal(&ref, &got, why, sizeof(why))) {
                printf("dtester: %s, %s run: %s\n", worlds[w].name, runs[k].name, why);
                ok = false;
            }
            if (got.turn_bad) {
                printf("dtester: %s, %s run: the first turn that is not right: %s\n",
                       worlds[w].name, runs[k].name, got.turn_why);
                ok = false;
            }
            if (got.stop_bad || (runs[k].first && !got.first_ends)) {
                printf("dtester: %s, %s run: %s\n", worlds[w].name, runs[k].name,
                       got.stop_bad ? got.stop_why : "no run ended by a stop");
                ok = false;
            }
            /* (late counts are no snapshot's: a restored run counts its second half twice) */
            if (same ? got.late != ref.late && !runs[k].restored : got.late != 0) {
                printf("dtester: %s, %s run: %llu late events%s\n", worlds[w].name,
                       runs[k].name, (unsigned long long)got.late,
                       same ? ", not the reference's" : "");
                ok = false;
            }
        }
        /* ahead runs: past the snapshot by a drawn stretch, restored whole and partly */
        unsigned n_ahead = 0, part_min = ref.n, part_max = 0;
        uint64_t st_min = UINT64_MAX, st_max = 0;
        for (unsigned k = 0; k < 2 * AHEAD_DRAWS; k++) {
            char why[400];
            ahead_on = true;
            ahead_partial = k >= AHEAD_DRAWS;
            ahead_seed = worlds[w].seed + 7u * (k % AHEAD_DRAWS) + (k % AHEAD_DRAWS) / 4;
            const char *kind = ahead_partial ? "ahead-partial" : "ahead";
            wd_check(&worlds[w], kind);
            dt_run_on(&worlds[w], R_WHOLE, true, &got, NULL, 0, false);
            wd_disarm();
            ahead_on = false;
            n_ahead++;
            if (got.turn_bad) {
                printf("dtester: %s, %s run (seed %#llx, %llu ps past): the first turn that is "
                       "not right: %s\n", worlds[w].name, kind, (unsigned long long)ahead_seed,
                       (unsigned long long)got.ahead_ps, got.turn_why);
                ok = false;
            }
            if (got.cut_bad) {
                printf("dtester: %s, %s run (seed %#llx, %llu ps past): the restore does not "
                       "give the snapshot's world\n", worlds[w].name, kind,
                       (unsigned long long)ahead_seed, (unsigned long long)got.ahead_ps);
                ok = false;
            }
            if (!dt_equal(&ref, &got, why, sizeof(why))) {
                printf("dtester: %s, %s run (seed %#llx, %llu ps past): %s\n", worlds[w].name,
                       kind, (unsigned long long)ahead_seed, (unsigned long long)got.ahead_ps,
                       why);
                ok = false;
            }
            if (!same && got.late != 0) {
                printf("dtester: %s, %s run: %llu late events\n", worlds[w].name, kind,
                       (unsigned long long)got.late);
                ok = false;
            }
            st_min = got.ahead_ps < st_min ? got.ahead_ps : st_min;
            st_max = got.ahead_ps > st_max ? got.ahead_ps : st_max;
            if (ahead_partial) {
                part_min = got.n_restored < part_min ? got.n_restored : part_min;
                part_max = got.n_restored > part_max ? got.n_restored : part_max;
            }
        }
        nruns += n_ahead;
        printf("dtester: %s: ahead: %u runs (%s), %llu to %llu ps past the snapshot, "
               "partial restores restoring %u to %u of %u machines\n", worlds[w].name, n_ahead,
               dt_interp ? "interpreter" : "JIT where the ISA has one",
               (unsigned long long)st_min, (unsigned long long)st_max, part_min, part_max,
               ref.n);
        ok = ok && (same || atomic_load(&late_msgs) == 0);
        printf("dtester: %s: %u machines, %u pause points, %llu events, digest %016llx at "
               "the last, %u runs compared with the reference: %s (%.2f s)\n", worlds[w].name,
               ref.n, ref.k, (unsigned long long)events,
               (unsigned long long)ref.pt[DT_POINTS - 1].digest, nruns, ok ? "ok" : "DIFFERS",
               now_s() - t0);
        if (!ok)
            print_check(&worlds[w]);
        bad |= !ok;
    }
    bad |= !print_turns();
    printf("dtester: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}

/* ---- the threaded half ------------------------------------------------------------------- */

/* What the seeded runs drew, over a mode. */
static uint64_t tot_draws[UAM_THREADED_DRAW_KINDS];
static unsigned workers_drawn[DT_MACHINES + 1], seeded_runs, dealt_runs;

static void draws_add(const dt_record *rec)
{
    for (unsigned d = 0; d < UAM_THREADED_DRAW_KINDS; d++)
        tot_draws[d] += rec->draws[d];
    workers_drawn[rec->workers <= DT_MACHINES ? rec->workers : 0]++;
    seeded_runs++;
    dealt_runs += rec->dealt;
}

static void draws_print(void)
{
    static const char *const kinds[UAM_THREADED_DRAW_KINDS] = {
        "looks drawn", "yields", "sleeps", "turns cut", "yields between read and take-in",
        "pauses between the slot reads", "pauses of a machine parking",
        "pauses after a turn's publish", "pauses of a sender's wake" };
    printf("dtester: draws over %u seeded runs:\n", seeded_runs);
    for (unsigned d = 0; d < UAM_THREADED_DRAW_KINDS; d++)
        printf("dtester:   %-32s %llu\n", kinds[d], (unsigned long long)tot_draws[d]);
    printf("dtester:   %-32s", "workers drawn (count: runs)");
    for (unsigned k = 1; k <= DT_MACHINES; k++)
        if (workers_drawn[k])
            printf(" %u:%u", k, workers_drawn[k]);
    printf("\ndtester:   %-32s %u\n", "groups dealt out of order", dealt_runs);
}

/* One threaded run compared with the reference: true when equal with nothing late. `got`:
 * the run's record (NULL: kept here). */
static bool dt_compare(const dt_spec *spec, const dt_record *ref, route r, bool restored,
                       const uam_threaded_runner_config *cfg, unsigned hooks, const char *what,
                       bool quiet, dt_record *got)
{
    dt_record own;
    dt_record *g = got ? got : &own;
    char why[400], line[1024], wd[200];
    atomic_store(&late_msgs, 0);
    snprintf(wd, sizeof(wd), "world %s, %s", spec->name, what);
    wd_arm(wd, fmt_replay(line, sizeof(line), spec, r, restored, cfg, hooks));
    dt_run_on(spec, (int)r, restored, g, cfg, hooks, spec->stops);
    wd_disarm();
    const uint64_t own_late = g->late;
    uint64_t late = g->late += atomic_load(&late_msgs);   /* (and flagged ones) */
    if (spec->images & DT_LATE_SAME)   /* as many as the reference's, none else (a restored
                                        * run: its second half counted twice) */
        late = own_late != ref->late && !restored;
    int at;
    bool eq = dt_equal_at(ref, g, why, sizeof(why), &at);
    if (eq && g->cut_bad) {
        snprintf(why, sizeof(why), "an ahead run's restore (%llu ps past) does not give the "
                 "snapshot's world", (unsigned long long)g->ahead_ps);
        eq = false;
    }
    if (eq && (g->stop_bad || (spec->stops && !g->first_ends))) {   /* (22.6's promise) */
        snprintf(why, sizeof(why), "%s", g->stop_bad ? g->stop_why : "no run ended by a stop");
        eq = false;
    }
    if (eq && g->turn_bad) {   /* (a record that differs has its turn printed below) */
        snprintf(why, sizeof(why), "every record equal, but a turn is not right");
        eq = false;
    }
    if (cfg->perturb_seed)
        draws_add(g);
    if (!quiet && !eq) {
        printf("dtester: %s, %s (%u workers): %s\n", spec->name, what, g->workers, why);
        dt_where(ref, g, at);
        dt_turn_line(g);
        if (g->stop_bad && at >= 0)   /* (shown only where the records were equal) */
            printf("dtester:   and: %s\n", g->stop_why);
    }
    if (!quiet && late)
        printf("dtester: %s, %s (%u workers): %llu late events\n", spec->name, what,
               g->workers, (unsigned long long)late);
    if (!quiet && (!eq || late))
        print_replay(spec, r, restored, cfg, hooks);
    return eq && !late;
}

/* The seed of run s of a world (as a replay line gives it). */
static uint64_t seed_of(const dt_spec *spec, unsigned s)
{
    return spec->seed + 7919u * (s + 1);
}

static int threaded(unsigned seeds, bool long_mode, unsigned hooks)
{
    int bad = 0;
    for (unsigned w = 0; w < N_WORLDS; w++) {
        const dt_spec *spec = &worlds[w];
        if (!dt_wanted(spec))
            continue;
        const double t0 = now_s();
        dt_record ref;
        dt_reference(spec, &ref);
        unsigned runs = 0;
        bool ok = true;
        const uam_threaded_runner_config all = { .group_below = spec->group_always },
                                         two = { .threads = 2, .group_below = spec->group_always };
        if (!hooks) {
            ok &= dt_compare(spec, &ref, R_WHOLE, false, &all, 0, "threads run", false, NULL);
            ok &= dt_compare(spec, &ref, R_RANDOM, false, &two, 0, "two-worker run", false, NULL);
            ok &= dt_compare(spec, &ref, R_WHOLE, true, &all, 0, "restored run", false, NULL);
            /* ahead runs on the threaded runner: two stretches, restored whole and partly */
            for (unsigned k = 0; k < 4; k++) {
                ahead_on = true;
                ahead_partial = k & 1;
                ahead_seed = spec->seed + 3u + (k >> 1);
                ok &= dt_compare(spec, &ref, R_WHOLE, true, &all, 0, ahead_partial
                                 ? "ahead-partial run" : "ahead run", false, NULL);
                ahead_on = false;
            }
            runs += 7;
        }
        for (unsigned s = 0; s < seeds; s++) {
            /* short: the whole and events routes; long: every route, one run in eight
             * restored */
            static const route long_routes[4] = { R_WHOLE, R_EVENTS, R_RANDOM, R_FINE };
            const route r = long_mode ? long_routes[s % 4] : s & 1 ? R_EVENTS : R_WHOLE;
            const bool restored = long_mode && s % 8 == 6;
            /* one run in four with some machines grouped (group_below) */
            const uam_threaded_runner_config c = { .perturb_seed = seed_of(spec, s),
                                                   .threads = hooks ? 2 : 0,
                                                   .group_below = group_of(spec, s) };
            char what[80];
            snprintf(what, sizeof(what), "seed %u run (%s%s%s)", s, route_names[r],
                     restored ? ", restored" : "", c.group_below ? ", grouped" : "");
            ok &= dt_compare(spec, &ref, r, restored, &c, hooks, what, false, NULL);
            runs++;
        }
        printf("dtester: %s threaded: %u runs compared with the reference: %s (%.2f s)\n",
               spec->name, runs, ok ? "ok" : "DIFFERS", now_s() - t0);
        fflush(stdout);
        bad |= !ok;
    }
    if (show_draws)
        draws_print();
    bad |= !print_turns();
    printf("dtester: threaded %s\n", bad ? "FAIL" : "PASS");
    return bad;
}

/* The planted race: some seed of some world must show it. */
static int planted(unsigned seeds)
{
    for (unsigned w = 0; w < N_WORLDS; w++) {
        const dt_spec *spec = &worlds[w];
        if (!dt_wanted(spec))
            continue;
        dt_record ref, got;
        dt_reference(spec, &ref);
        for (unsigned s = 0; s < seeds; s++) {
            const uam_threaded_runner_config c = { .threads = 2,
                                                   .perturb_seed = spec->seed + 104729u * (s + 1),
                                                   .group_below = spec->group_always };
            if (!dt_compare(spec, &ref, R_WHOLE, false, &c, UAM_THREADED_TAKE_IN_FIRST, "planted",
                            true, &got)) {
                printf("dtester: the planted race (queues taken in before the grants are read) "
                       "found: world %s, seed %u\n", spec->name, s);
                print_replay(spec, R_WHOLE, false, &c, UAM_THREADED_TAKE_IN_FIRST);
                dt_turn_line(&got);
#ifdef DT_TURNS
                if (!got.turn_bad) {   /* the turn that passed what it had not taken in */
                    printf("dtester: the turn check did not see it\ndtester: planted FAIL\n");
                    return 1;
                }
#endif
                printf("dtester: planted PASS\n");
                return 0;
            }
        }
    }
    printf("dtester: the planted race was not found in %u seeds a world\ndtester: planted "
           "FAIL\n", seeds);
    return 1;
}

/* One draw as text: y yield, sN a sleep of N us, r a yield between the read and the take-in,
 * c a cut (taken when the look runs a turn that can be cut), pN a pause of N us between the
 * reads of the acts and the parks (when the look reads them), kN a pause of N us of a
 * machine parking (when one parks in the look), aN a pause of N us after a turn's publish
 * (when the look runs one), wN a pause of N us of a sender that woke a parked machine (when
 * its turn wakes one), - none. */
static void draw_text(uint64_t x, char *buf, size_t n)
{
    size_t k = 0;
    if (UAM_THREADED_YIELDS(x))
        k += (size_t)snprintf(buf + k, n - k, "y");
    if (UAM_THREADED_SLEEPS(x))
        k += (size_t)snprintf(buf + k, n - k, "s%u", UAM_THREADED_SLEEP_US(x));
    if (UAM_THREADED_READ_YIELDS(x))
        k += (size_t)snprintf(buf + k, n - k, "r");
    if (UAM_THREADED_CUTS(x))
        k += (size_t)snprintf(buf + k, n - k, "c");
    if (UAM_THREADED_SLOT_PAUSES(x))
        k += (size_t)snprintf(buf + k, n - k, "p%u", UAM_THREADED_SLOT_PAUSE_US(x));
    if (UAM_THREADED_PARK_PAUSES(x))
        k += (size_t)snprintf(buf + k, n - k, "k%u", UAM_THREADED_PARK_PAUSE_US(x));
    if (UAM_THREADED_PUBLISH_PAUSES(x))
        k += (size_t)snprintf(buf + k, n - k, "a%u", UAM_THREADED_PUBLISH_PAUSE_US(x));
    if (UAM_THREADED_WAKE_PAUSES(x))
        k += (size_t)snprintf(buf + k, n - k, "w%u", UAM_THREADED_WAKE_PAUSE_US(x));
    if (!k)
        snprintf(buf, n, "-");
}

static void choices_print(const dt_spec *spec, const dt_record *g)
{
    printf("dtester: %s: workers %u; machines to workers:", spec->name, g->workers);
    for (unsigned i = 0; i < g->n; i++)
        printf(" m%u:%d", i, g->worker_of[i]);
    printf("%s\n", g->dealt ? " (groups dealt out of order)" : "");
    printf("dtester: %s: looks %llu, yields %llu, sleeps %llu, cuts %llu, read yields %llu, "
           "slot pauses %llu, park pauses %llu, publish pauses %llu, wake pauses %llu\n", spec->name,
           (unsigned long long)g->draws[UAM_THREADED_DRAW_LOOKS],
           (unsigned long long)g->draws[UAM_THREADED_DRAW_YIELDS],
           (unsigned long long)g->draws[UAM_THREADED_DRAW_SLEEPS],
           (unsigned long long)g->draws[UAM_THREADED_DRAW_CUTS],
           (unsigned long long)g->draws[UAM_THREADED_DRAW_READ_YIELDS],
           (unsigned long long)g->draws[UAM_THREADED_DRAW_SLOT_PAUSES],
           (unsigned long long)g->draws[UAM_THREADED_DRAW_PARK_PAUSES],
           (unsigned long long)g->draws[UAM_THREADED_DRAW_PUBLISH_PAUSES],
           (unsigned long long)g->draws[UAM_THREADED_DRAW_WAKE_PAUSES]);
    for (unsigned k = 0; k < g->workers && k < DT_MACHINES; k++) {
        printf("dtester: %s: worker %u's first draws:", spec->name, k);
        for (unsigned j = 0; j < g->n_log[k]; j++) {
            char b[48];
            draw_text(g->log[k][j], b, sizeof(b));
            printf(" %s", b);
        }
        printf("\n");
    }
}

/* Two records' drawn choices: the workers, the deal and each worker's first draws. */
static bool same_choices(const dt_record *a, const dt_record *b)
{
    if (a->workers != b->workers)
        return false;
    for (unsigned i = 0; i < a->n; i++)
        if (a->worker_of[i] != b->worker_of[i])
            return false;
    for (unsigned k = 0; k < a->workers && k < DT_MACHINES; k++) {
        const unsigned n = a->n_log[k] < b->n_log[k] ? a->n_log[k] : b->n_log[k];
        if (memcmp(a->log[k], b->log[k], n * sizeof(uint64_t)))
            return false;
    }
    return true;
}

/* perturb_seed's draws: each kind drawn and taken over the seeds, a seed's choices the same
 * in two runs, and the runs equal to the reference. */
static int draws(unsigned seeds)
{
    int bad = 0;
    for (unsigned w = 0; w < N_WORLDS; w++) {
        const dt_spec *spec = &worlds[w];
        if (!dt_wanted(spec))
            continue;
        dt_record ref, a, b;
        dt_reference(spec, &ref);
        for (unsigned s = 0; s < seeds; s++) {
            const uam_threaded_runner_config c = { .perturb_seed = seed_of(spec, s),
                                                   .group_below = spec->group_always };
            char what[48];
            snprintf(what, sizeof(what), "seed %u run", s);
            bool ok = dt_compare(spec, &ref, R_WHOLE, false, &c, 0, what, false, &a);
            ok &= dt_compare(spec, &ref, R_WHOLE, false, &c, 0, what, false, &b);
            if (!same_choices(&a, &b)) {
                printf("dtester: %s, seed %u: two runs drew other choices\n", spec->name, s);
                choices_print(spec, &a);
                choices_print(spec, &b);
                ok = false;
            }
            bad |= !ok;
        }
    }
    draws_print();
    unsigned kinds = 0;
    for (unsigned k = 2; k <= DT_MACHINES; k++)
        kinds += workers_drawn[k] != 0;
    for (unsigned d = 0; d < UAM_THREADED_DRAW_KINDS; d++)
        if (!tot_draws[d]) {
            printf("dtester: a kind of draw was never taken (%u)\n", d);
            bad = 1;
        }
    if (!workers_drawn[1] || !kinds || !dealt_runs) {
        printf("dtester: the workers or the deal were not drawn widely enough\n");
        bad = 1;
    }
    bad |= !print_turns();
    printf("dtester: draws %s\n", bad ? "FAIL" : "PASS");
    return bad;
}

/* One threaded run of one world, as a line printed by a failing run gives it. */
static int replay(const char *world, uint64_t seed, route r, bool restored, unsigned threads,
                  unsigned hooks, unsigned repeat)
{
    const dt_spec *spec = dt_find(world);
    if (!spec) {
        fprintf(stderr, "dtester: no world %s\n", world);
        return 2;
    }
    if (!dt_has_images(spec)) {
        fprintf(stderr, "dtester: world %s needs %s\n", world, images_text(spec->images));
        return 2;
    }
    dt_record ref, got;
    dt_reference(spec, &ref);
    const uam_threaded_runner_config c = { .perturb_seed = seed, .threads = threads,
                                           .group_below = group_below };
    unsigned bad = 0;
    for (unsigned k = 0; k < repeat; k++) {
        char what[48];
        snprintf(what, sizeof(what), "replay %u", k);
        const bool ok = dt_compare(spec, &ref, r, restored, &c, hooks, what, true, &got);
        bad += !ok;
        printf("dtester: %s, seed %#llx, %s route%s%s, %u workers: %s\n", spec->name,
               (unsigned long long)seed, route_names[r], restored ? ", restored" : "",
               group_below ? ", grouped" : "", got.workers,
               ok ? "equal to the reference" : "DIFFERS");
        if (!ok) {
            char why[400];
            int at;
            if (!dt_equal_at(&ref, &got, why, sizeof(why), &at)) {
                printf("dtester:   %s\n", why);
                dt_where(&ref, &got, at);
            }
            if (got.cut_bad)
                printf("dtester:   the ahead run's restore (%llu ps past) does not give the "
                       "snapshot's world\n", (unsigned long long)got.ahead_ps);
            dt_turn_line(&got);
            if (got.late)
                printf("dtester:   %llu late events\n", (unsigned long long)got.late);
            if (got.stop_bad)
                printf("dtester:   %s\n", got.stop_why);
        }
        if (show_draws && seed)
            choices_print(spec, &got);
    }
    printf("dtester: replay: %u of %u runs differ\n", bad, repeat);
    return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
    argv0 = argv[0];
    const char *pos[4] = { 0 };
    unsigned npos = 0, threads = 0, repeat = 1, hooks = 0;
    bool long_mode = false, restored = false;
    route r = R_WHOLE;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--world") && i + 1 < argc)
            only_world = argv[++i];
        else if (!strcmp(a, "--image-a") && i + 1 < argc)
            img_a = argv[++i];
        else if (!strcmp(a, "--image-b") && i + 1 < argc)
            img_b = argv[++i];
        else if (!strcmp(a, "--image-mips") && i + 1 < argc)
            img_mips = argv[++i];
        else if (!strcmp(a, "--draws"))
            show_draws = true;
        else if (!strcmp(a, "--long"))
            long_mode = true;
        else if (!strcmp(a, "--planted"))
            hooks |= UAM_THREADED_TAKE_IN_FIRST;
        else if (!strcmp(a, "--restored"))
            restored = true;
        else if (!strcmp(a, "--ahead") && i + 1 < argc) {   /* (an ahead run is a restored one) */
            ahead_on = restored = true;
            ahead_seed = strtoull(argv[++i], NULL, 0);
        } else if (!strcmp(a, "--partial"))
            ahead_partial = true;
        else if (!strcmp(a, "--interp"))
            dt_interp = true;
        else if (!strcmp(a, "--threads") && i + 1 < argc)
            threads = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--group-below") && i + 1 < argc)
            group_below = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(a, "--watchdog") && i + 1 < argc)
            wd_secs = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--repeat") && i + 1 < argc)
            repeat = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--route") && i + 1 < argc) {
            const char *v = argv[++i];
            for (r = R_WHOLE; r < R_ROUTES && strcmp(v, route_names[r]); r++)
                ;
            if (r == R_ROUTES)
                die("a route is whole, fine, random or events");
        } else if (a[0] == '-' && a[1] == '-')
            die("unknown option (see tests/threads/dtester.c)");
        else if (npos < 4)
            pos[npos++] = a;
    }
    const char *mode = npos ? pos[0] : "";
    const unsigned n1 = npos > 1 ? (unsigned)strtoul(pos[1], NULL, 0) : 0;
    if (!strcmp(mode, "check"))
        return check();
    if (!strcmp(mode, "threaded"))
        return threaded(npos > 1 ? n1 : 8, long_mode, hooks);
    if (!strcmp(mode, "planted"))
        return planted(npos > 1 ? n1 : 16);
    if (!strcmp(mode, "draws"))
        return draws(npos > 1 ? n1 : 4);
    if (!strcmp(mode, "replay") && npos == 3)
        return replay(pos[1], strtoull(pos[2], NULL, 0), r, restored, threads, hooks,
                      repeat ? repeat : 1);
    if (!strcmp(mode, "ref")) {
        if (npos > 2) {
            for (r = R_WHOLE; r < R_ROUTES && strcmp(pos[2], route_names[r]); r++)
                ;
            if (r == R_ROUTES) {
                fprintf(stderr, "dtester: a route is whole, fine, random or events\n");
                return 2;
            }
        }
        if (npos > 1)
            only_world = pos[1];
        for (unsigned w = 0; w < N_WORLDS; w++) {
            if (!dt_wanted(&worlds[w]))
                continue;
            dt_record ref;
            dt_run(&worlds[w], r, false, &ref);
            dt_print(&worlds[w], &ref);
        }
        return 0;
    }
    fprintf(stderr, "usage: dtester check | threaded [SEEDS] [--long] [--planted] | planted "
            "[SEEDS] | draws [SEEDS] | replay WORLD SEED [--route R] [--restored] [--ahead SEED "
            "[--partial]] [--threads K] [--group-below PS] [--interp] [--planted] [--repeat N] | ref [WORLD [ROUTE]]; options --world NAME, --image-a, "
            "--image-b, --image-mips PATH, --draws (see tests/threads/dtester.c)\n");
    return 2;
}
