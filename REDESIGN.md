# REDESIGN: opt-in universality

Status: design, not started. This document replaces every earlier version of itself.

Ember has been used for emulating and fuzzing embedded firmware, and its defaults lean that
way. The goal is wider: a framework that is the first step of an emulator for anything, a
game console, a network router, a server motherboard, a board built around an obscure DSP,
exactly deterministic and with good speed. This document says what has to be built for that,
and why.

The method is **opt-in universality**. Ember stays what it is: one host thread, an exact
interleaving, an instruction-count clock, a small IR. Everything a more specialised machine
needs is an option its board chooses. A board that chooses nothing gets today's ember and
pays for nothing else.

Out-of-tree boards will have to be ported; that is accepted and not a constraint here.

---

## 1. Rules

These govern every section below. A proposal that breaks one is wrong, however useful.

1. **A board on defaults is today's ember.** Same behaviour, same state hashes, same speed.
   The existing boards' hashes and the bench figures are the regression test of the whole
   effort.
2. **One choice per axis.** Section 5 lists the axes (execution, time, memory path, bus
   identity, IR profile, translator, outside world). On each, the default is today's
   behaviour, and each option states what it buys and what it costs. The developer makes the
   trade knowingly.
3. **An unused option costs nothing.** Three mechanisms, all in use in ember already:
   - *decided when code is translated:* the JIT emits other code for a board that chose the
     option, so the hot path of a board that did not holds no trace of it (as with coverage
     and compare logging today);
   - *an implementation selected behind an interface:* the board picks a clock, a runner, a
     memory path once, when it is built;
   - *a library:* a component a board does not link is not there.
4. **Contracts are generalised once, for every board; implementations are selected.** A
   device model is written once and must work under every choice. So the interfaces devices
   and ISA modules see change one time (section 4), in a way that costs the default
   nothing. After that, options are implementations behind those interfaces.
5. **Determinism is never lost silently.** Every option is deterministic unless its name
   says otherwise. A non-deterministic mode is never a default, and the fuzz harness and
   snapshots refuse it.
6. **One reference.** A machine's run on one host thread is the definition of what it does.
   Threads and speculation are ways of getting the same result sooner and must give the same
   state hash.
7. **Correctness, then determinism, then speed.** Where they collide, in that order.
8. **Ember names no device.** Ember ships generic components and mechanisms. A real chipset,
   a real console's video chip, an operating system's replacement layers belong to the board,
   out of tree.
9. **New diagnostics are off by default** and cost nothing until switched on.

---

## 2. What the words mean

"Any machine, deterministic, fast" is three undefined terms. These are the definitions this
design commits to.

### 2.1 Determinism

A run is a function of: the board and its options, the images, the inputs, and (where a
board asks for schedule variation, 5.1) a seed. Promised to be identical:

| Across | Promise |
|---|---|
| repeated runs of one build on one host | always (today) |
| interpreter and both JITs | always (today, `test_jitdiff`) |
| how a run is cut: stops, snapshots, grants | always (today) |
| number of host threads | always (new; rule 6) |
| x86-64 and AArch64 hosts | always, native float and vectors included (5.5) |
| versions of ember | not promised; a snapshot names its version and its board's options |

Identical means the guest's state and everything the guest observes. Where blocks are cut,
statistics and host timing may differ.

### 2.2 Accuracy tiers

| Tier | Meaning | Who needs it |
|---|---|---|
| A. instruction | time is a count of instructions | firmware, routers, servers (default) |
| B. cycle | each instruction costs the cycles its CPU model says | DSP boards, timing-sensitive microcontroller code, most consoles |
| C. bus cycle | each bus access happens at its own cycle inside the instruction, and a device can stretch it | older consoles and home computers, where software counts on a video or sound chip's state at an exact cycle |
| D. logic level | gates, propagation, analogue behaviour | out of scope |

Ember commits to A, B and C (5.2). D is another kind of simulator.

### 2.3 Speed

Four workloads, measured separately; an option that helps one must not hurt another's
default:

- fuzzing: executions per second (`fuzz-throughput` suite);
- firmware: guest instructions per second on the bench (`docs/jit-perf.md`);
- real-time machines: the fraction of real time reached, 1.0 being the threshold;
- many-processor machines: total guest instructions per second over all processors.

A generic framework will stay slower than an emulator written for one machine, which uses
shortcuts only that machine allows. The aim is to be within a small factor, not to win.

---

## 3. Where ember stands

### 3.1 What already carries the goal

- **Determinism is built in.** Virtual time consults no host time (`uam/sched.h`). A
  snapshot holds even where the multiprocessor interleaving stands, so a run cut anywhere
  continues as one run.
- **The interfaces are the right ones.** IR, ISA module, bus, scheduler, signals, devices
  and boards are apart (`docs/architecture.md`), and twelve unlike ISAs fit them, Harvard
  8-bit parts with banked registers and no exceptions included.
- **Exact time between machines exists.** A link hub's `exact` mode (`docs/link.md`) is
  conservative synchronisation in virtual time: a machine runs only up to the earliest
  moment a neighbour's message could arrive, a port's latency being the lookahead, and a
  waiting machine promises how long it stays quiet. Several machines run on one thread with
  one consistent snapshot (`uam_link_world_run`).
- **Single-processor scalar speed is good:** about 1300 to 2200 M guest instructions per
  second across guests (`docs/jit-perf.md`, "Parity across ISAs").
- **Opt-in at no cost is practised:** coverage, compare logging, guards, traces.

### 3.2 What limits it

Checked in the code unless a line says otherwise.

Structure:

- **One host thread.** Every processor of a machine is interleaved by processor 0's
  executor (`run_smp`, `src/exec/run.c`). Eight busy guest cores each get an eighth.
- **One clock, counting instructions.** With several processors the clock follows whichever
  runs (`clock_to`): now is the sum of all instruction counts plus idle ticks. Each of N
  processors runs at 1/N of the timer rate, a processor's time depends on what the others
  did, and no instruction costs more than another. The 6502, Z80, AVR and PIC cores list
  instruction timing as not modelled.
- **One bus, one ISA per machine.** Processors share the bus. A machine of unlike chips
  needs an address space per chip.
- **An access does not say who made it.** `uam/access.h` has byte order, alignment,
  unprivileged, physical, fetch, debug: no master, no security state. x86 SMM works around
  it with an offset on the address.
- **A signal is one integer level into one sink** (`uam/signal.h`), called synchronously. No
  open-drain or multi-driver wire, no value wider than a level, no latency.
- **No clock tree, reset tree or power domain.** `uam/dev/clock.h` converts ticks to a
  device frequency; reset is the machine's plus each device's `reset` op.
- **Topology is fixed when the board is built.** No hot-plug path was found.
- **The tools address one machine:** runner, monitor, gdb stub, rules, guards, traces.
  Fuzzing is refused on hubs.
- **The core was written for one thread.** What is process-global (the origin provider,
  logging) has not been audited.

Speed:

- **No vectors or native float in the IR.** The `V` and `F` opcode ranges are reserved, not
  defined. Float and SIMD go through `HELPER`: a C call with spills, opaque to the
  optimiser. Helper-heavy guests run at about half the speed of the others.
- **Block-at-a-time translation,** guest registers in memory between blocks.
- **Every address-space switch throws work away.** `uam_cpu_xlate_changed` flushes the data
  TLB and drops code translated through non-fixed mappings; nothing is tagged with an
  address-space id. Expected to be the largest cost for guests that run an operating system
  with processes; not measured.
- **A translation cache per processor.** 64 processors translate one kernel 64 times.
- **Reloaded code is retranslated** (overlays, programs copied into place again and again).
- **Idle skipping only when every processor waits.**
- **A software data-TLB probe per access,** and a count per instruction.

Generic work a board author repeats today:

- no declarative register tables (planned in `docs/architecture.md`);
- peripheral buses: PCI, ATA and links only;
- no video, audio or controller backend (the VGA renders into a buffer nothing shows);
- four separate FPU implementations (MIPS, PowerPC, Xtensa, x87);
- no raw NAND, no eMMC.

ISA coverage: x86-64 is the only 64-bit guest. Missing are AArch64, RV64, MIPS64, PPC64,
Cortex-M, the older ARMs, m68k, SuperH, SPARC, the DSP families, and a hypervisor mode or
two-stage translation in any ISA. That is breadth, not architecture, and each ISA is its own
piece of work; this design only has to make sure the core does not stand in their way
(5.5, 6.7).

---

## 4. Contract changes: once, for every board

These change what devices, ISA modules and boards see. Each is designed so that the default
implementation behind it is exactly today's behaviour (rule 1) and so that no later option
needs the interface changed again (rule 4). They come first because every axis stands on
them.

### 4.1 A clock is an object a device is attached to

*Why:* a device today reads the machine's one clock. Under per-hart time, several machines,
or bus-cycle timing, "now" depends on who asks. A device written against a global clock
would have to be written again.

- `uam_clock`: a point in virtual time, a rate, and a parent (4.4). A hart has one. A device
  is attached to one (its machine's, or a node of the clock tree).
- A device asks for **the time of the current access**, not for now. Under the default that
  is the same number as today. Under tier C it is the cycle inside the instruction (5.2).
- Timers are armed on a clock. The scheduler orders events of all clocks of a machine on one
  timeline.
- **Default:** one clock per machine, following the running processor, counting
  instructions: today's `uam_sched`, behind the new names.

### 4.2 An address space per master, attributes on every access

*Why:* TrustZone, SMM, a bus view per core, an IOMMU, PCI requester ids and unlike chips in
one machine are one problem: what an access reaches depends on who makes it and in what
state.

- A machine holds one or more **address spaces**. Regions (RAM, ROM, MMIO) are mapped into
  one or several; shared backing is one store mapped twice.
- A master (a hart, a DMA-capable device) names its address space. A hart's can change with
  its state (secure, SMM), as an index the ISA module supplies.
- An access carries attributes: the master's id, privilege, security state, and bits the
  board defines. A device may read them; most never will.
- A region declares its **address unit** (8 bits by default; 16 or 24 for word-addressed
  DSP memory, 5.5).
- **Default:** one address space, no attributes read: today's bus. The inline memory path
  does not change; attributes travel only on the slow path to a device.

### 4.3 Wires

*Why:* a signal is one level into one sink, delivered at once. Shared interrupt lines, I2C,
tri-state buses and lines between machines need more.

- A wire has a kind: level (today), open-drain with several drivers (the wire resolves),
  a value of N bits (a bus of wires, an analogue sample).
- A wire between two machines has a **latency**, at least one tick, and is delivered as a
  timed message (5.1). Inside one machine a wire stays a direct call.
- **Default:** a level into one sink, called synchronously: today's `uam_signal`.

### 4.4 Clock, reset and power trees

*Why:* firmware of nearly every SoC reprograms PLLs, gates clocks and resets one block at a
time. Without trees every board models that by hand, and a hart's rate cannot follow its
PLL.

- A clock node has a parent, a multiplier and divider, and a gate. Changing a node rescales
  the pending timers below it, exactly.
- A reset node resets the devices below it; a power domain also drops their state.
- **Default:** one root clock, one reset: today's.

### 4.5 A hart carries its own ISA and its own address space

*Why:* an application core beside a microcontroller core, a CPU beside a DSP, unlike chips
that share RAM with plain loads and stores have to sit in one machine (5.1 says why).

- `uam_cpu` has its own `isa` and `bus` pointers already. To do: find and remove what
  assumes they are equal for every processor of a machine (translation settings, the gdb
  stub's register view, snapshots, traces). Not yet traced.
- **Default:** every hart of a machine alike.

### 4.6 A device can be brought up to a time

*Why:* a video chip, a sound chip or a DSP's serial port changes state every few cycles.
Stepping it per cycle is slow; a timer per change is slower. The standard answer is to run
the device lazily up to the timestamp of whatever touches it.

- Optional device op `sync(dev, time)`: advance internal state to `time`. The bus calls it
  before a read or write of a device that has one; the scheduler before the device's own
  events.
- Optional return from an access: **stall cycles**, added to the accessing hart's clock (a
  wait state, a DMA that steals cycles). Ignored below tier B.
- **Default:** a device without `sync` is called as today.

### 4.7 Everything is addressed as machine, processor

*Why:* a board may be several machines (5.1). Every tool must be able to say "machine 3,
processor 0".

- Runner options, monitor commands, the gdb stub (one inferior per machine, a thread per
  processor), rules, guards, traces, history and the `uam_origin` record take a machine
  name. A board of one machine needs none: today's syntax.

### 4.8 Thread rules for the core

*Why:* some options run machines on several host threads. The rule that makes this safe
without locks in hot paths:

- **A machine is touched by one thread at a time.** Machines exchange only timed messages
  and published clocks (5.1).
- Process-global state is removed or made per machine (audit: origin provider, logging,
  snapshot ids, the JIT's code memory management).
- **Default:** one thread; nothing changes.

---

## 5. The axes

On each axis a board picks one option. The first row of each table is the default and is
today's behaviour.

A board declares its choices in one place, checked when the machine is built. A sketch, not
an interface:

```c
static const uam_profile ps3_like = {
    .execution = UAM_EXEC_THREADS,      /* 5.1 */
    .time      = UAM_TIME_CYCLES,       /* 5.2 */
    .mem_path  = UAM_MEM_SOFT_TLB,      /* 5.3 */
    .world     = UAM_WORLD_LOGGED,      /* 5.7 */
};
```

Choices are recorded in snapshots, so a snapshot is refused by a machine built otherwise.
Combinations that make no sense are refused when the machine is built (5.8).

### 5.1 Execution: who runs when

| Option | What it is | Deterministic | Cost |
|---|---|---|---|
| **interleaved** (default) | one thread; processors in instruction slices; today | yes | N busy processors each get 1/N |
| **world** | the board is several machines, run in turn on one thread in exact time | yes | a grant per lookahead |
| **threads** | the same world, a host thread per machine | yes | as world, plus waiting on neighbours |
| **speculative** | one machine's processors run an epoch in parallel; conflicts are run again in order | yes | bookkeeping per page touched; wasted work on conflict |
| **free** | threads, no synchronisation | **no** | none; refused by fuzzing and snapshots |

Also, on any deterministic option: **a schedule seed.** The interleaving is one fixed order
by default. A firmware race never shows under one order, so a board or a fuzzer may ask for
slice lengths drawn from a seeded generator. The run stays a function of (inputs, seed).

#### A board is a world of machines

*Why not domains inside the executor:* ember runs several machines on one thread in exact
time today. Making that the board model leaves each machine's executor untouched, so a
board of one machine is today's by construction.

- Each loosely coupled chip is a machine: its own address spaces, its own clocks, its own
  executor. A console with a main processor and vector coprocessors that reach main memory
  only by DMA is one machine per coprocessor plus one for the main processor. A server board
  is the host processors' machine and a management controller's.
- Machines interact only through **timed edges**, each with a declared latency:
  - *ports:* messages (mailboxes, DMA requests and completions, network frames); this is
    `uam/link.h` as it is;
  - *wires* (4.3): interrupt and reset lines;
  - *shared regions:* memory one machine owns. Another machine's access is a timed request
    answered by the owner at the request's time. A bulk transfer (a DMA block) is one
    request, not one per byte.
- An edge's latency is the **lookahead**. A machine may run to the earliest time a
  neighbour's message could arrive: that neighbour's clock plus the edge's latency. The
  board's wiring says who can reach whom, so a machine waits on its neighbours, not on a
  global minimum.
- Ties resolve in (time, machine name, sequence number) order.
- A snapshot stops every machine at a common virtual time and holds every machine and the
  messages in flight (exists for link worlds).

**The boundary rule.** A boundary between machines is worth having only where a latency of
at least a few thousand instructions can be declared. Cost goes with 1/lookahead: the link
figures for two busy guests are 7.4x slower at 500 us of latency, 22x at 50 us, 205x at
5 us (with a socket round trip per grant; the shape stays without it). Chips that share
memory with plain loads and stores, or a line with no latency to speak of, belong in one
machine (4.5). The board developer picks the boundaries.

#### Threads: grants without a round trip

*Why:* a grant through a hub's queue costs microseconds; inside a process it must cost
nanoseconds or the option is worthless.

- The JIT checks an instruction budget in every block already. The grant *is* that budget.
- Each machine publishes its clock and its promise to stay quiet (until its next timer) in
  an atomic. A machine whose budget runs out reads its neighbours' and takes a new one, or
  waits (spin briefly, then sleep).
- The hot path gains nothing: one atomic read per lookahead.
- A machine with nothing to run sleeps; its thread costs nothing.

*What it buys:* machines that compute for long stretches between interactions run on as many
host cores as there are machines. *What it does not:* machines that interact constantly
turn back into sequential execution, and one machine is still one thread.

#### Speculative: parallel processors inside one machine (research)

*Why:* processors that share memory with plain loads and stores have no lookahead. An owner
at time *t* cannot know that nobody reads at *t*+1, so conservative synchronisation is
lockstep. Buffering each processor's stores and applying them at a barrier is not an
answer: two processors' store-conditionals on one word would both succeed. No cheap exact
method is known. This is the best candidate:

- Run an epoch of every processor in parallel, each against the epoch's starting state. Each
  records the pages it read and wrote; the tag that keeps code pages off the JIT's inline
  path makes only a page's first touch slow.
- If no processor touched a page another wrote, commit: the result is the sequential
  interleaving's.
- Otherwise roll the epoch back (the incremental snapshot machinery) and run it with the
  interleaver.
- A conflict follows from guest state, never from host timing, so the result is that of
  rule 6. The epoch length adapts from past conflicts, which are machine state too.
- A device access, an atomic operation on a shared page and anything else outside a
  processor's own state end its speculation for the epoch.
- Needs per-hart time (5.2): under the summed clock a processor's time depends on the
  others.

Expected: compute-bound threads and firmware bring-up run in parallel; a kernel under lock
contention mostly falls back and is slower than the default by the wasted work. Not
prototyped. False sharing at page size may hurt; the bus tracks code in 64-byte lines, which
suggests a finer grain. **A prototype before a plan.**

#### Free

Threads with no synchronisation, for interactive use where repeatability does not matter.
Named non-deterministic everywhere it appears.

### 5.2 Time: what a tick is

| Option | Tier | What it is | Cost |
|---|---|---|---|
| **instructions** (default) | A | one shared clock, one tick per instruction; today | none |
| **cycles** | B | a clock per hart; each instruction costs what its CPU model says | a table per CPU model; hashes differ from the default |
| **bus cycles** | C | cycles, plus each bus access at its own cycle and stall cycles from devices | more exits from translated code around device accesses |

#### Cycles

*Why:* DSP code is written against sample timing; timer-calibrated delay loops, bit-banged
protocols and most consoles need instructions to cost what they cost. And every option of
5.1 beyond `interleaved` needs a hart's time to be its own.

- **A clock per hart** (4.1), at a rate from the clock tree (4.4). A hart's time never
  depends on another hart. Idle and spin skipping are then per hart.
- **The lifter gives each instruction a cost** from a table of the CPU model; where the
  cost depends on the outcome (a taken branch, a page crossing), the lifter emits the
  addition on that path. The default cost is 1.
- **The JIT adds a block's cost once** and corrects at the points where the time can be
  observed (device accesses, exits). Possibly cheaper than today's increment per
  instruction; to be measured.
- A cycle count for a modern out-of-order processor is a fiction. For those, "cycles" with a
  cost of 1 and a declared rate is the honest setting: per-hart time without a pretence of
  accuracy.

#### Bus cycles

*Why:* on older machines software depends on the state of a video or sound chip at the exact
cycle of a read or write inside an instruction, and devices stretch instructions by wait
states or by stealing the bus. Instruction-boundary timing gets those machines visibly
wrong.

The design avoids a cycle-stepped executor:

- **The lifter marks each memory access with its cycle offset** inside the instruction. The
  time of an access (4.1) is the instruction's start plus that offset.
- **Devices catch up lazily** (4.6): a device with `sync` is advanced to the access's time
  before it answers. The device's state is then what it was at that cycle, without the
  device having been stepped while nobody looked.
- **Stall cycles** returned by an access (4.6) lengthen the instruction: wait states, a DMA
  that takes the bus.
- **Interrupts are sampled at the cycle the CPU model names** (for many old processors the
  cycle before the last), not at the instruction boundary: the lifter marks the sample
  point, and a line that changes after it is seen by the next instruction.
- RAM and ROM accesses stay on the inline path: their cycle does not matter unless a device
  watches the bus. A board whose device does watch every bus cycle (a mapper, a bus
  snooper) registers the pages it watches, and only those leave the inline path.

*What this does not cover:* a machine where another master changes plain RAM in the middle
of an instruction and the instruction must see it at that cycle. For that, a **stepped
interpreter**, which runs an instruction as its bus cycles with every device synchronised at
each, is the last resort: an option of the translator axis (5.6), slow, exact, and the
reference the offset scheme is tested against.

### 5.3 Memory path: how a load reaches RAM

| Option | What it is | Cost |
|---|---|---|
| **software TLB** (default) | inline probe of the data TLB; today | a probe per access |
| **tagged** | data TLB and translations tagged with an address-space id | wider tags; a compare more on the slow path |
| **host-mapped** | guest RAM reserved in the host's address space; a load is a host load | page-protection changes are expensive; fights guards and dirty tracking |

Independent additions (each opt-in, combinable with any of the above):

- **A translation cache shared by like harts.** Read-mostly, readers take no lock (the JIT
  has epochs already). *Why:* 64 processors, one kernel.
- **Translations kept by content hash.** *Why:* overlays and code copied into place again
  and again (coprocessor programs loaded by DMA, bootloaders that decompress) are reused,
  not retranslated.

#### Tagged

*Why:* a guest with processes switches address space constantly, and each switch today
flushes the data TLB and drops translations made through page tables. This gates every
operating-system guest: a router's Linux, a server's.

- The ISA module supplies an address-space id with its translation state. Data-TLB entries
  and translations carry it; a switch changes the current id and flushes nothing.
- Invalidation by the guest (a TLB flush instruction, a write to a page table that was
  walked) drops what it names, as today.
- The gain is expected to be large for such guests and has not been measured: measure first.

#### Host-mapped

*Why:* one host instruction per guest load. *Why opt-in:* guards, redzones, the
uninitialised-read check, watchpoints and dirty tracking then need page protection, whose
changes are expensive in a threaded process and per fuzz restore. For long-running,
compute-bound guests; not for fuzzing. The software TLB stays for what does not fit (a
64-bit guest space, regions smaller than a page, word-addressed memory).

### 5.4 Bus identity

| Option | What it is | Cost |
|---|---|---|
| **none** (default) | one address space, attributes unread; today | none |
| **attributed** | several address spaces, a hart's chosen by its state, devices may read attributes | a table lookup when a hart's state changes |

The contract is 4.2. This axis only says whether a board uses it. *Why opt-in:* the data TLB
of a hart with several address spaces is flushed or tagged (5.3) when it switches.

### 5.5 IR profiles

The base IR (47 opcodes, widths 1 to 64) stays. A profile is a range of extra opcodes an ISA
module declares it emits. A backend or pass that does not know a profile refuses the module
at start, so nothing is half-supported. An ISA module that emits base ops only never meets
them.

| Profile | Adds | For |
|---|---|---|
| **V** | 128-bit values; lane ops over 8/16/32/64-bit lanes: add, sub, mul, shifts, shuffles and permutes, compares to masks, select, saturating forms | SSE, NEON, AltiVec, vector-only coprocessor ISAs |
| **F** | native float with rounding, NaN propagation, denormal and flag behaviour stated per op | every FPU |
| **Q** | saturating and fractional arithmetic, rounding shifts, bit-reversed and modulo address updates | DSP families, DSP extensions of MIPS, ARM, AVR32 |

*Why V and F:* through `HELPER` one host SIMD instruction becomes dozens. This is the
largest single-thread gain for media, game and signal code, and it helps guests ember has
today (x86 SSE, the FPUs).

*Why Q:* DSP inner loops are these operations; as helpers they cost what float costs today.

Rules for the profiles:

- **Bit-exact on every host** (2.1). The JIT uses a host instruction only where it is
  exactly right for the op's stated behaviour; otherwise it calls the shared software
  implementation. Reciprocal and square-root estimates differ between host vendors and NaN
  payloads between host ISAs: those are always software.
- **One shared software float core** (6.5) is the reference for F and replaces the four
  private ones over time.
- **Keep the count small** (the IR's first design goal): a lane-width field and a handful of
  generic lane ops, not an opcode per host instruction.
- **Flags lazily:** sticky exception flags are computed only when the guest can read them.

Odd machines need two more things from the core, neither a profile:

- **Word-addressed memory** (4.2): an address counts 16- or 24-bit words.
- **Odd widths:** 24-, 40- and 56-bit values live in 64 bits with masks; the lifter's job.

Zero-overhead loops and delay slots are solved already (Xtensa, MIPS).

### 5.6 Translator

| Option | What it is | Cost |
|---|---|---|
| **block JIT** (default) | a block at a time, guest registers in memory between blocks; today | none |
| **interpreter** | today's; the reference for the JITs | slow |
| **region tier** | hot chains of blocks recompiled as one region, guest registers in host registers across it | compile time; a second code generator path to keep exact |
| **stepped interpreter** | an instruction as its bus cycles (5.2, tier C's last resort) | very slow; small machines only |

*Why a region tier:* register-heavy ISAs (128 vector registers) and tight kernels lose most
of their time to loading and storing the register file at block boundaries. It is chosen
per hart, runs only what the block JIT has shown to be hot, and must produce the block JIT's
results exactly (`test_jitdiff` extended). The IR stays straight-line blocks; a region is a
chain of them with the exits between kept as guards, so passes and analyses do not change.

It is the largest piece of work on this list and the last to start.

### 5.7 The outside world

| Option | What it is | Deterministic |
|---|---|---|
| **closed** (default) | no live input; consoles from files or scripts; today | yes |
| **logged** | live input is stamped with its virtual time and written to an input log; a run with the log replays exactly | the replay is |
| **real time** | virtual time paced against the host clock; today's `--realtime` | no, unless logged |

*Why:* a person at a keyboard or controller, and a live network, are the only true
nondeterminism. Recording them at the machine's edge is cheap and turns an interactive
session into a repeatable run, a crash in it into a reproducer.

**Host-side devices.** A device may do its work on any host thread at any time (rendering on
the host's GPU, disk and network I/O), as long as everything the guest can see comes back as
a timed event whose time comes from the model, not from when the host finished. Virtual time
waits for the host, never the reverse. Under `real time` that wait shows as a late frame;
the guest still sees the same thing. Anything read back from a host GPU depends on the
host's driver: a board that feeds readbacks to the guest states that its determinism is per
host, or renders those in software.

### 5.8 Refused combinations

| Combination | Why |
|---|---|
| fuzzing or snapshots with `free` | not deterministic |
| `threads` or `speculative` with time `instructions` | a hart's time must be its own |
| `bus cycles` with `host-mapped` on pages a device watches | those pages cannot be direct |
| fuzzing with `real time` and no log | host time leaks in |
| a profile the selected backend lacks | refused at start, not at the first op |

Fuzzing uses the one-thread form of whatever the board chose (rule 6 makes that the same
machine). Parallel fuzzing stays what it is: independent workers.

---

## 6. Libraries: generic work done once

No axis: a board links what it uses. Each exists so that a board author never writes it
again, and each follows rule 8 (mechanism and generic parts, no real product).

### 6.1 Register tables

A device declares its registers as data: offset, width, fields, access kind (read-only,
write-one-to-clear, write-once, reserved), reset value, and callbacks where behaviour is
needed. From the table come for nothing: access-size and byte-order handling, save and
restore, reset, the monitor's `describe`, MMIO traces with field names, and a side-effect
free `peek`. *Why first among the libraries:* it is where device authors spend their time
and where their bugs are.

### 6.2 Peripheral buses

A small framework each (a controller side, a device side, addressing, the transfer), plus
the commonest parts on it:

| Bus | Parts |
|---|---|
| I2C / SMBus | EEPROM, a temperature sensor, an RTC |
| SPI | NOR flash with its command set, an SD card in SPI mode |
| SD / MMC | card and eMMC |
| USB | a host controller interface, a hub, a storage device, a HID device |
| GPIO | a bank; buttons and LEDs as wires |
| CAN | on a link medium (exists as a medium) |
| MDIO | a generic PHY |
| PCI | exists; add hot-plug |

### 6.3 Wire parts

Open-drain resolution, a wired-OR interrupt line, pull-ups, a level shifter between two
wire kinds (4.3).

### 6.4 Storage media

Raw NAND with spare area, bad blocks and ECC hooks; eMMC with its partitions; on top of
`blockdev.h`.

### 6.5 Software float

One core for binary32/64, the 80-bit format (from `x86_f80.c`), and the oddities ISAs need
as parameters (default NaN, flush to zero, tininess detection, no-denormal single
precision). The reference for the F profile and the replacement for the per-ISA copies.

### 6.6 Presentation

Host backends behind interfaces, as chardev and netdev are today:

- **video:** a frame of pixels at a virtual time; the backend shows or records it;
- **audio:** samples at the device's rate; the backend resamples to the host's;
- **input:** controllers, keyboard, pointer, delivered through the input log (5.7).

Output only ever leaves the machine; nothing of it returns, so it cannot disturb
determinism.

### 6.7 Scaffolding for ISAs and SoCs

- A generic software TLB / page-walk helper (entries, sizes, address-space ids, permission
  checks) for an ISA module to instantiate.
- An interrupt-controller base (sources, enables, priorities, a pending set, routing to
  harts).
- A timer base on the clock tree (prescaler, compare, reload).

A judgement: the existing implementations were not compared for overlap. Do that before
designing these.

### 6.8 Hot-plug

Devices and wires added and removed while the machine runs (a cartridge, a USB device, a
PCI card, a processor), at a virtual time, recorded in the input log when a person causes
it. Snapshots hold the topology that was changed.

---

## 7. Scale

A server guest means hundreds of gigabytes of RAM and hundreds of processors. Sized for
firmware today:

- **Per-page metadata** (generation, code flag, code lines, dirty bit: about 13 bytes a
  page, allocated up front per region). Allocate lazily, per touched range.
- **Snapshots** copy dirty pages; a baseline of a huge RAM must stay sparse (RAM is mapped
  without reserve already).
- **Translation caches** per processor: the shared cache of 5.3.
- **Lists walked per round** (every processor, every timer): check for linear work per
  slice as processor counts grow.
- **Idle processors must cost nothing.** Parked application processors are most of a
  server's firmware life; per-hart idle and spin skipping (5.2) matter more there than
  threads.

---

## 8. Tools and tests

### 8.1 Tools

Addressing by machine and processor (4.7) reaches: `uam-run`'s options, the monitor, the gdb
stub, rules, guards, watches, traces, history, coverage (a map per machine or one for the
board, chosen by the fuzzer), and the fuzz harness:

- fuzzing a world restores every machine together by default;
- later, one machine under test with the others' messages replayed from the baseline run,
  where the others do not depend on the input.

### 8.2 The determinism tester

Runs one workload under each execution option the board allows, with host scheduling
randomised (yields, delays, affinities), and compares state hashes with the one-thread
reference at common virtual times. Proves that no host timing leaks into a guest. In
`meson test`.

### 8.3 Keeping the matrix small

Options multiply tests: ISAs x backends x axes x hosts. Rules:

- few choices per axis, and no option without a board in `tests/` that uses it;
- each option is tested against the default on the same workload (same guest-visible
  result where the option does not change timing; a recorded hash where it does);
- the defaults' hashes and bench figures are checked on every change (rule 1);
- cycle tables are tested against a source of truth per CPU model (the manual's counts, a
  test ROM where one exists), and the bus-cycle offsets against the stepped interpreter.

---

## 9. How machines map onto it

Not targets; checks that the axes are enough.

| Machine | Execution | Time | Memory | Other |
|---|---|---|---|---|
| Microcontroller firmware | interleaved | instructions | software TLB | today, unchanged |
| Router running an OS | interleaved | instructions | tagged | peripheral buses, MDIO, NAND |
| SoC with unlike cores sharing RAM | interleaved, unlike harts | cycles | attributed bus | clock and reset trees |
| DSP board | interleaved or world | cycles | word-addressed regions | Q profile, device `sync` |
| 8-bit / 16-bit console | interleaved | bus cycles | software TLB | video, audio, input, input log |
| Console with a main processor and DMA-coupled vector coprocessors | threads, a machine each | cycles (cost 1) | content-hashed translations | V and F, region tier, host-side GPU |
| Server board, firmware phase | interleaved | instructions | software TLB | attributed bus (SMM), per-hart idle skip |
| Server board, OS with every core busy | interleaved, or speculative if it proves out | cycles (cost 1) | tagged, shared cache | section 7 |
| Host processors plus a management controller | world or threads | each its own | each its own | wires and ports between them |

---

## 10. Limits, stated plainly

- **Shared memory, exactness and parallel speed cannot all be had.** A machine whose
  processors share memory with plain loads and stores is exact on one thread. `speculative`
  may recover some speed for some workloads; it is unproven. A busy many-processor guest is
  slow, and this design does not change that by declaration.
- **One machine is one thread** under every proven option. The machine that does most of
  the work bounds the board.
- **A generic translator has a ceiling.** Real time for a machine with many fast cores needs
  the region tier and still may not be reached.
- **The framework is the small part of a big machine.** A console's operating-system layers
  and GPU, a server's memory training, management engine and chipset are the board's, and
  undocumented hardware is research no framework removes.
- **Tier D is out of scope.**
- **Cross-version determinism is not promised.**
- **A host GPU's readbacks are per host.**
- **The test matrix is the standing cost** of every option added.

---

## 11. Order of work

Each step leaves the defaults byte-identical and is useful alone.

1. **Contracts** (section 4): clocks as objects and time of access; address spaces and
   attributes; wires; clock and reset trees; unlike harts; device `sync` and stall cycles;
   machine addressing in the tools; the thread audit. Default implementations only.
   Everything else stands on this.
2. **Time `cycles`** (5.2): a clock per hart, cost tables, the block-sum in both JITs,
   per-hart idle and spin skipping.
3. **Register tables** (6.1) and the **software float core** (6.5). Independent of the rest;
   can run beside steps 1 and 2.
4. **V and F profiles** (5.5), interpreter and both JITs. Independent of threading.
5. **Tagged memory path** (5.3), after measuring what address-space switches cost.
6. **Execution `world`** (5.1): shared regions and wires between machines, on one thread;
   the tools on several machines; fuzzing a world.
7. **Execution `threads`**: atomic grants, the determinism tester.
8. **Time `bus cycles`** (5.2) with the stepped interpreter as its reference; presentation
   (6.6) and the input log (5.7).
9. **Peripheral buses, storage, scaffolding, hot-plug** (6.2 to 6.8), as boards ask.
10. **Shared and content-hashed translations, host-mapped RAM** (5.3); scale (section 7).
11. **Q profile and word-addressed regions** with the first DSP ISA.
12. **A prototype of `speculative`**, then a decision.
13. **Region tier** (5.6).

New ISAs (3.2) are separate pieces of work that can start once step 1 is done.

---

## 12. Open questions

- Shared regions between machines: is an owner answering timed requests enough, or do some
  boards need versioned pages so the owner can run ahead of a reader?
- How small can the V profile stay and still cover SSE, NEON, AltiVec and a vector-only
  ISA?
- Which host instructions are bit-exact for which guest float modes (x87, a non-IEEE vector
  mode, single precision without denormals)?
- Does the block-sum of cycle costs beat the per-instruction count in the JITs?
- What does an address-space switch cost today on an OS guest, and how much does tagging
  recover?
- Bus-cycle timing: how many real machines need the stepped interpreter, and is the offset
  scheme's interrupt sample point enough for the rest?
- How does the fuzz harness treat a world: every machine restored, or one under test?
- What is process-global in the core today (4.8)?
- What assumes one ISA and one bus per machine (4.5)?
- `speculative`: page or line granularity, and how the epoch length adapts.
