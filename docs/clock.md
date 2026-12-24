# Clocks: instruction time, cycle time and the clock tree

Every machine has a **clock**, and virtual time is what it counts. By default
that clock counts instructions: one tick per instruction, whatever the
instruction. That is enough for most firmware and costs nothing. When
firmware depends on how long instructions take (a delay loop calibrated in
cycles, a bit-banged protocol, a timer read against code timing), a board can
put a hart on a **cycle clock**, which each instruction advances by what it
costs on the part. And a board whose firmware programs a prescaler, a PLL or
a clock gate can place **clock nodes** that follow it.

All of it is opt-in. A board that places nothing gets the instruction clock,
and nothing of the rest is on its path: its emitted code, its snapshots and
its timing are what they would be without this feature.

Contents: [quick start](#quick-start) · [which clock](#which-clock) ·
[concepts](#concepts) · [placing clocks](#placing-clocks-in-a-board) ·
[devices](#devices-on-a-clock) · [rate changes](#rate-changes) ·
[cost tables](#cost-tables) · [several harts](#several-harts) ·
[what is exact](#what-is-and-is-not-cycle-exact) ·
[snapshots](#snapshots) · [diagnostics](#diagnostics) ·
[cost](#what-it-costs) · [limits](#limits) · [API](#api-map)

## Quick start

On the 8-bit reference boards, ask for the part's instruction timing and say
how fast its oscillator runs:

```sh
uam-run -b mcs51-ref -o clock=cycle -o osc=11059200 fw.bin   # 8051: machine cycles
uam-run -b z80-ref   -o clock=cycle -o osc=4000000  fw.bin   # Z80: T-states
uam-run -b avr-ref   -o clock=cycle --stats fw.elf           # AVR at 16 MHz, cycles printed
```

On any stock board, give each hart time of its own at one cycle per
instruction:

```sh
uam-run -b rv32-ref -o clock=unit fw.elf
uam-run -b rv32-ref -o clock=unit -o cpus=4 --quantum 1000 fw.elf
```

`--stats` then prints each hart's cycles and the ones it spent waiting:

```
stats: hart 0 cycles=1234567 idle cycles=890
```

## Which clock

| `-o clock=` | What the hart counts | Use it when | Where |
|---|---|---|---|
| `insn` (default) | nothing of its own: the machine's instruction clock, one tick per instruction | timing does not matter beyond "timers fire and code makes progress"; the fastest and the one every default row uses | every board |
| `unit` | its own time, one cycle per instruction | several harts should keep time apart (each at its own pace, idle harts catching up at once); an ISA without a cost table, where a cycle count would be a fiction anyway | every stock board (`uam_board_clock_option`) |
| `cycle` | its own time, each instruction its cost from the CPU model's table | the firmware's timing depends on instruction cycles: delay loops, timer calibration, protocols driven by code | `mcs51-ref`, `z80-ref`, `avr-ref`, `6502-ref`, `pic-ref` |

`-o osc=HZ` sets the root's rate (the oscillator) on those five boards, with
any clock; without it `insn` and `unit` keep the machine's default rate. The
defaults on `clock=cycle` are 11059200 Hz (`mcs51-ref`), 4000000 (`z80-ref`,
`pic-ref`), 16000000 (`avr-ref`) and 1000000 (`6502-ref`).

On one hart, `unit` gives the time the instruction clock gives: one cycle per
instruction is one tick per instruction, and ember's tests run every
single-hart row both ways and compare console, `-d` and state. One counter
can differ once a hart has waited: RISC-V `mcycle` counts instructions on the
instruction clock and the hart's time, waits included, on a clock of its own.

## Concepts

- **The instruction clock** is the root of a machine whose harts count on no
  cycle clock: virtual time is the instructions issued plus the ticks skipped
  while every hart waits, and it follows whichever hart runs.
- **The root** is the machine's clock (`uam_machine_clock`). Its rate is set
  once, before sealing (`uam_clock_set_hz`, 100 MHz unless the board says
  otherwise). It is the machine's **timeline**: every timer of every clock is
  ordered on it, in root ticks. No clock of the machine runs faster than the
  root, so the root is the board's fastest rate (its oscillator).
- **A clock node** (`uam_clock_node`) is derived from its parent (the root or
  another node) by a multiplier and a divider, behind a gate. It counts its
  own cycles: `uam_clock_now` on a node is its count, and a timer armed on it
  is armed for a count of it. Nodes may be placed on any machine.
- **A cycle clock** (`uam_cycle_clock`) is a node whose count is one hart's
  time. The hart advances it by the cost of each instruction it runs; the
  timeline follows the hart.
- **Instructions and time are apart.** `icount` counts instructions on every
  hart, on every clock: `-n`, the fuzz budgets, `--trace-after`, trace stamps,
  gdb and the monitor's `step`, `minstret` all stay in instructions. Time
  (deadlines, timers, devices, `mcycle`, the other ISA counters) is the hart's
  cycles.
- **Exact.** A clock X with ratio `num/den` to the root, since its last change
  at root tick `t0` and count `c0`, has counted `c0 + floor((T - t0) * num /
  den)` cycles at tick T and reaches count c at tick `t0 + ceil((c - c0) * den /
  num)`, computed in 128 bits. There is no remainder carried, so no drift
  however often a rate changes.

## Placing clocks in a board

The 8051 of `mcs51-ref` on `clock=cycle` (`boards/mcs51_ref.c`): the
oscillator is the root, the hart counts machine cycles of twelve oscillator
periods, and the timer block counts on the hart's clock.

```c
#include "uam/clock.h"
#include "uam/hart.h"
#include "uam/isa/mcs51.h"

uam_clock_set_hz(uam_machine_clock(m), 11059200);              /* the oscillator */
uam_clock *mc = uam_cycle_clock(m, "hart0.clock", uam_machine_clock(m),
                                1, uam_mcs51_osc_per_cycle(cfg));  /* 1/12 */
uam_hart_set_clock(uam_machine_hart(m, 0), mc);                 /* the hart counts it */
uam_device_set_clock(timer, mc);                                /* Timer 0/1 count it */
```

All of it before sealing. The rules sealing checks (each a refusal naming the
clock and the reason):

- every hart of a machine counts on a cycle clock, or none does;
- a cycle clock is counted on by exactly one hart (devices may also count on
  it);
- a clock's parent is of its machine, and parents form no cycle;
- no clock is faster than the root, and the terms of a ratio fit 64 bits;
- no closed gate stands above a hart's clock.

`uam_hart_set_unit_cost(h, true)` makes a hart on a cycle clock charge one
cycle per instruction whatever its model's table; `uam_board_clock_option`
(`uam/boards.h`) does that for every hart of a machine, `<hart>.clock` at the
root's rate, when the board's options say `clock=unit`. A board that offers
`-o clock=` itself (as the 8-bit reference boards do) calls it for `insn` and
`unit` and places its own cycle clock for `cycle`.

Where the hart's cycle is a fraction of the oscillator, put the divider on the
hart's clock, not on the root: the 8051's machine cycle is the oscillator / 12,
the PIC's instruction cycle the oscillator / 4. The root stays the oscillator,
so a device that counts oscillator periods can count on the root.

## Devices on a clock

A device counts on the clock the board joins it to (`uam_device_set_clock`;
its machine's root if none). Nothing in a device changes for a cycle clock:

- `uam_device_now(dev)` inside an access is the time of that access, in the
  device's clock's count: root ticks, a node's cycles, or the hart's cycles if
  it is on the hart's clock.
- `uam_clock_arm(clock, &t, when)` arms for a count of that clock;
  `uam_clock_next` on a node is the earliest count armed on it.
- A device that counts lazily (`now - last` at each access) stays right across
  a rate change, because a clock's count is continuous across one.

So the stock 8-bit timers (`uam/dev/mcs51_timer.h`, the Z80 CTC, the
general-purpose timer) count machine cycles, T-states or clocks when the board
joins them to the hart's clock, and instructions on the instruction clock.

A device with a fixed input rate that converts root ticks with a constant
(`uam_clock_cycles`, `uam_clock_ticks` of `uam/dev/clock.h`) is exact for a
clock whose rate never changes. If such a device must follow a clock that
changes, place it on a node of its own rate and leave that node's ratio alone.

**Stall cycles.** `uam_device_stall(dev, cycles)` inside an access op adds
cycles of the accessing hart's clock to that hart's time (a wait state); the
rest of the instruction and the next deadline see them. On the instruction
clock it does nothing. A stall from a debugger's access or from a device's DMA
does nothing.

## Rate changes

A clock-control device changes a node from its write op, at any time:

```c
uam_clock_node_set(node, mul, div);       /* a new ratio to its parent */
uam_clock_gate(node, false);              /* stop it; true starts it again */
uam_clock_node_set_parent(node, other);   /* another parent */
```

The change takes effect at the time of the access that asked. At that tick
the node and every clock below it start a new epoch (the cycle in progress
restarts there); every timer armed on them keeps the count it was armed for
and moves to the tick at which its clock now reaches it, ties kept in order.
A stopped clock's count stands and its timers wait, still armed and saved,
until it runs again. A hart whose clock is below the node leaves its block, so
its next deadline is computed in the new ratio. A setting equal to the current
one changes nothing.

A setting that would not seal (a clock faster than the root, a gate closed
above a hart's clock, a parent of another machine or below the node) is
refused with `UAM_ERR_INVALID` and changes nothing; it is logged at the debug
level, since the guest asked for it. The device decides what its register
reads back.

`uam_clock_set_hz` is for the root, before sealing; on a node or a cycle clock
it is refused (their rate is their ratio).

## Cost tables

A **cost table** says how many cycles of the hart's clock each instruction
takes, as the CPU model's manual states it: machine cycles, T-states, clocks.
It lives in the ISA module's lifter, as an opcode map per **timing column**
(one column per timing the module's models have), and is chosen by the CPU
model: `uam_mcs51_config.timing`, `uam_m6502_config.timing`, the AVR core
family and PC width, the PIC family; the Z80's models share one table.

A lifter charges costs through two builder calls (`uam/ir.h`):

```c
/* after the instruction's IMARK: its static cost (1 to 4095, more is split) */
uam_cost(b, cycles[column][opcode]);
/* a cost decided at run time: extra cycles under the condition that takes them */
if (uam_lift_cycles(b))
    uam_cost_dyn(b, uam_imm(b, 2), taken);   /* a taken branch's two more */
```

Both do nothing unless the block is for a hart on a cycle clock that charges
costs, so a lifter calls `uam_cost` unconditionally; it computes a dynamic
cost's operand only under `uam_lift_cycles`, so that every other hart's IR is
untouched. The static cost travels in the IMARK's flags; a dynamic one is the
IR op `UAM_OP_COST` (`docs/uam-isa.md`), which the interpreter and both JITs
add to the hart's time where it runs. Every instruction costs at least one
cycle. Where the table says nothing (an ISA without one, a model with no
column, unit cost), every instruction costs one cycle.

The five 8-bit families have tables, every model, each checked twice: a unit
test runs every opcode alone against a table transcribed apart from the
lifter's, and a firmware self-test on each reference board times a sequence
and a delay loop with the board's own timer against sums worked out by hand.

| ISA | Unit | Charged at run time |
|---|---|---|
| 8051, 8052 | machine cycle (12 oscillator periods) | nothing |
| CIP-51 | system clock | taken conditional branches |
| Z80 | T-state | JR cc, DJNZ, CALL cc, RET cc taken; a repeating block instruction each time it repeats |
| AVR (e, eplus, xm, xt, rc) | clock | taken branches, skips by the words skipped; per-core loads, stores, calls, returns |
| 6502 (nmos, 2a03, 65c02) | clock | taken branches (one more to another page), indexed reads that cross a page, 65C02 decimal ADC/SBC |
| PIC (baseline, mid, enhanced, pic18) | instruction cycle (4 oscillator periods) | skips taken, PIC18 branches taken, PCL writes, enhanced-core indirect reads of program memory |

The 32-bit ISAs and x86-64 have none: their cycle counts depend on pipelines
and caches. Use `clock=unit` there.

### The time limit on a cost table

A hart that charges costs stops at its run's time limit (`--max-time`,
`--max-ticks`, `uam_machine_set_max_time`, a world's grant to a machine for a
turn) **before an instruction that would end past it**, not before one that
starts past it. Its clock is therefore never past the limit at the end of a run:

- an instruction runs only if its end, taken at its **worst** (its static cost
  and every dynamic cost of it taken: a branch taken, a page crossed, a repeat,
  a skip), falls at or before the hart's last cycle at the limit (the last
  cycle whose tick is at or before it). Where a dynamic cost is not taken, the
  hart may stop up to that cost early; it never stops late;
- where the hart's next instruction does not fit, the run ends with
  `UAM_STOP_TIME_LIMIT` short of the limit, the hart before that instruction;
  a later run whose limit reaches its end runs it. So a board of one machine
  on a cost table stands at most one instruction before the limit, where
  before this rule (`REDESIGN.md` 22.17) it stood up to one instruction past it;
- an instruction longer than the whole of a run's room (a limit a few cycles
  ahead) makes the run end at once with nothing run, as often as it is asked;
  the hart moves as soon as a limit reaches the instruction's end. It never
  loops in place: each such run returns;
- several harts in rounds: the hart whose turn it is stops so, and the run
  pauses there, inside its turn; the harts after it in the round have not run
  on to the limit ([several harts](#several-harts));
- the other deadlines are unchanged: a timer, a round's end and `-n` still
  stop a hart before an instruction that starts at or past them;
- not foreseen: a device's stall (`uam_device_stall`) and a dynamic cost a
  lifter computes rather than names (no ISA's table does), which take effect
  as the instruction runs and can carry the hart past the limit; and an idle
  hart's catch-up at a clock slower than the root, which ends at its first
  cycle at or past the limit (a waiting hart runs no instruction).

A hart on unit cost, or on the instruction clock, stops as before: every
instruction costs one cycle, so one that starts before the limit ends by it
(at a clock slower than the root, at its first cycle at or past the limit).

In a world, a machine short of its grant runs again only on a grant that
reaches the end of the instruction it stands before. Where instructions are
longer than the latencies between machines, every machine may be held so at
once, each waiting for another to move; then the one furthest behind runs that
one instruction past its grant, the only place a machine passes a grant
(`docs/world.md`).

## Several harts

When every hart of a machine is on a cycle clock, the harts keep time apart
and take turns in **rounds of time**:

- a round covers `--quantum` root ticks (default 4096; `uam_machine_set_quantum`);
- each hart in turn runs from its own time to the round's end or the next
  timer, whichever comes first: a timer is a barrier no hart passes;
- once every hart has reached a timer, it fires;
- a hart that waits (WFI, WAIT) with nothing to wake it catches up to the end
  of its turn at once, its cycles counted idle;
- a round in which no hart ran and none woke skips to the next timer (a
  stall round for `--max-stall`); a run whose time limit falls inside that
  skip, or on the timer's tick, stops there with the round over, counting no
  stall round, and the next run goes on with the skip (as it does after a skip
  that found nothing armed or a stop asked), which counts it there, so a run
  cut anywhere counts the stall rounds of one whole run, a timer armed in
  between and due where it stopped (a world's message) included;
- the run's **time limit** (`--max-time`, `--max-ticks`,
  `uam_machine_set_max_time`, the monitor's `run-for`, a world's grant to the
  machine, a fuzz input's time budget) is no barrier: it **pauses the run
  inside the turn** of the hart that runs, where that hart would start an
  instruction at or past the limit (on a cost table: before one that would end
  past it; waiting: where its catch-up reaches the limit). The next run goes on
  in that turn, the same hart first, then the later harts, exactly as the run
  that was never paused. The limit is tested before the barrier: a limit that
  falls on one (a round's end, a timer's tick) pauses the turn there too, so
  the state at a pause is the same whether a timer due at the limit was armed
  before the run or after it (a world's message taken in after the run to its
  bound, a board's host code arming one at the time it stands at).

At such a pause the harts stand apart: those earlier in the round at their
barriers, the paused hart at the limit, those after it where their last turn
ended, up to a round behind. The machine's time (`uam_clock_now`, what a
world reads and publishes) is the timeline, the latest time any hart has shown
it: the limit, or a tick past it at a clock slower than the root (its first
cycle at or past the limit). `-d` and the monitor's `status` print each hart's
`cycles=`. A snapshot taken there holds where the round stands, and a run from
it goes on as the run that was not paused (`REDESIGN.md` 19.9).

A device on the root or a node reads the machine's timeline, which never goes
back: it is the latest time any hart has shown it, ahead of a hart's own time
by at most one quantum. A device on a hart's own clock reads that hart's time.
Put each hart's local timer (a CLINT slot, a core timer) on that hart's clock
where it should follow that hart.

`-n` counts every hart's instructions and stops the run mid-turn, as the time
limit does; neither ends a turn, so where a run is cut (by either, a snapshot or
a pc hook) does not change the interleaving. A
load-reserved reservation ends with each turn. Unlike harts at unlike rates
are allowed: `rv32-mips-test -o clock=unit -o mips-div=2` runs its MIPS hart at
half the root's rate.

## Passive timers

A **passive timer** (`uam_clock_arm_passive`, `clock.h`) is a timer for the
host's sake that the guest's run never sees: a presenter that renders a display
to a video sink at the board's frame rate (`video.h`). It
fires at every multiple of its period in root ticks, from the first at or past
the machine's settled tick, and the clock arms it a period on after each fire.
It is on a list of its own that nothing the guest's run reads looks at: it ends
no turn of harts in rounds, is no target of an idle's skip, counts no stall
round, keeps no machine of a world from parking, is no clock's next deadline,
and is in no snapshot. So a machine runs exactly as without it, on every clock,
cut anywhere, restored and on threads. Its callback must not change the
guest's state: it reads (memory, a device's display) and hands what it read to
the host. A debug build aborts where a callback armed or cancelled a guest's
timer; a callback that writes guest memory or drives a line is not caught.

A fire at tick `p` (its time stamp, `t->when`) shows tick `p` complete:

- **one hart, or harts on the instruction clock:** exactly. A block ends where
  tick `p` is complete and the timer fires there, before anything of `p + 1`
  (the guest's timers due then, a stop), or as the run returns;
- **every hart waiting:** at its tick, on the way through the idle's skip;
- **several harts on cycle clocks:** between turns, once every hart has passed
  `p`, before the guest's timers due there: the state at the first point
  between turns past `p`, **up to a round (`--quantum`) late**, earlier where a
  guest's timer makes such a point; never at a pause inside a turn. A board
  that wants frames nearer their tick lowers its quantum (at a speed cost) or
  presents from a guest event (a retrace read) instead.

After a snapshot is restored the clock re-arms each passive timer at its first
tick at or past the restored **settled tick** (`uam_machine_settled`: the
machine's time on one hart or the instruction clock, the floor of the last point
between turns on several harts on cycle clocks, which the `rounds` record
keeps), so its phase follows from virtual time and a run restored anywhere fires
the frames of the run that was not. A machine that parks in a world fires none
while parked (a message that wakes it fires those it slept through, at their
ticks, as its idle skips them); one that waits for ever with nothing armed
fires none after its stop.

What it costs: a board that places none pays one test of a pointer where the
run loop fires timers and computes a block's deadline (not in the rounds' turn
loop), and in the idle's skip. With one placed, a block ends at each of its
ticks; the rest is the callback's own work.

## What is and is not cycle-exact

Exact, on a cycle clock:

- each instruction's cost per the model's table, including the outcome-dependent
  costs above;
- where a block stops: before the first instruction that starts at or past a
  deadline (an instruction that starts before it runs whole, as a processor
  finishes an instruction before it takes an interrupt);
- where a run stops at its **time limit** on a cost table (below): never past it;
- timer firing times, on every clock and across every rate change;
- the same on the interpreter and both JITs, on x86-64 and AArch64 hosts, and
  however a run is cut (instruction limits, time limits, snapshots, pc hooks).

Not modelled:

- **bus timing**: the cycle of each access inside an instruction, interrupts
  sampled at a cycle before the instruction's end, wait states of a memory
  region, a DMA that steals a hart's cycles. A device's access happens at the
  instruction's start plus its static cost;
- **the clocks of taking an interrupt**, on every ISA (interrupt entry costs
  no cycles);
- per ISA: the CIP-51's clock-control register (its timers stay at a twelfth
  of the system clock) and its interrupt latency; the AVRxt's extra clocks for
  data reads from NVM-mapped space; the 6502's dummy reads (their time is
  charged, the access is not made); the 8051 serial port's baud timing;
- **spin skipping of Z80 loops**: every Z80 instruction advances R, so a `JR $`
  runs pass by pass, on any clock. Bound such a run with `-n` or `--max-ticks`.

## Snapshots

A machine that holds no node and no cycle clock saves exactly what it saved
before. A machine that holds them adds one `clock/NAME` record per clock (its
epoch, ratio, gate, parent and, for a cycle clock, its hart's cycles) and saves
each timer with its clock; with cycle clocks `timeline` and, on several harts,
`rounds` replace `sched` and `smp` (`rounds` holds the settled tick of passive
timers too: format 6). A snapshot of a cycle machine restores only
into a machine with the same clocks (the brick list says so), and resumes at
the same cycle and the same point of the round.

## Diagnostics

- `--stats`: `stats: hart N cycles=N idle cycles=N` for each hart on a clock of
  its own.
- `-d` on a machine of several harts: each `cpu N:` line gains ` cycles=N`;
  so does each hart's line of the monitor's `status`.
- `--max-ticks` and the monitor's `time` and `runfor` are in root ticks; `-n`,
  `--trace-after` and the monitor's `step` are in instructions.
- `--help` says what `--quantum` means on cycle clocks.

## What it costs

Measured on x86-64 against the instruction clock on the same build:

- **a board that places none of it:** nothing; its code, state and speed are
  the instruction clock's;
- **`clock=unit` on the JIT:** about 1 % on compute kernels, about 2 % on
  operating-system images;
- **`clock=cycle` on the 8-bit kernels:** 1 % to 4 % (Z80, AVR, 6502);
- **the interpreter's cycle form:** about 13 % over its instruction clock;
- **four harts on `clock=unit`:** 2 % to 4 % on the JIT;
- **fuzzing on `clock=cycle`:** the 8051, AVR and PIC targets run at 0.97 to
  1.0 of their instruction-clock throughput; the 6502 and Z80 targets, whose
  execs are mostly translation, at about 0.94 to 0.95.

A rate change walks the timer list once; it is a guest register write, not a
hot path.

## Limits

- No cycle tables for the 32-bit ISAs or x86-64 (`clock=unit` only).
- No bus timing, interrupt-entry cycles or stepped interpreter (above).
- A gate may not close above a hart's clock: a core's sleep is its wait
  instruction.
- No power domains; PLLs are only what a multiplier, a divider and a gate say.
- Machines of several harts mix no clocks: all on cycle clocks, or none.
- Per-hart time does not cross machines: what joins machines (a link port, a cross wire, a
  remote window) runs on their root clocks, in world time ([`world.md`](world.md)).
- No reference board changes a clock node at run time; a board's clock
  controller does.
- Not timed on AArch64 hardware or on macOS.

## API map

| Call | Header | When |
|---|---|---|
| `uam_machine_clock`, `uam_clock_set_hz`, `uam_clock_hz` | `machine.h`, `clock.h` | the root and its rate, before sealing |
| `uam_clock_node(m, name, parent, mul, div)` | `clock.h` | place a node, before sealing |
| `uam_clock_node_set`, `uam_clock_gate`, `uam_clock_node_set_parent` | `clock.h` | change a node, any time |
| `uam_cycle_clock(m, name, parent, mul, div)` | `clock.h` | place a hart's cycle clock, before sealing |
| `uam_clock_now`, `uam_clock_arm`, `uam_clock_cancel`, `uam_clock_next` | `clock.h` | a clock's count and its timers |
| `uam_clock_parent`, `uam_clock_rate` | `clock.h` | a clock's parent and exact rate |
| `uam_clock_arm_passive`, `uam_clock_cancel_passive`, `uam_machine_settled` | `clock.h` | a timer the guest's run never sees (a presenter's) |
| `uam_hart_set_clock`, `uam_hart_set_unit_cost` | `hart.h` | put a hart on a clock, before sealing |
| `uam_hart_clock`, `uam_hart_cycles`, `uam_hart_idle_cycles` | `hart.h` | a hart's clock and time |
| `uam_device_set_clock`, `uam_device_clock`, `uam_device_now`, `uam_device_stall` | `machine.h`, `device.h` | a device's clock, the time of an access, wait states |
| `uam_machine_set_quantum` | `machine.h` | a round's length on several harts |
| `uam_board_clock_option` | `boards.h` | `-o clock=insn\|unit` for a board |
| `uam_lift_cycles`, `uam_cost`, `uam_cost_dyn` | `ir.h` | an ISA's cost table |
| `uam_mcs51_osc_per_cycle`, `uam_m6502_timing` | `isa/mcs51.h`, `isa/m6502.h` | the 8051's divider, the 6502's columns |
