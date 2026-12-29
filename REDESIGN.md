# REDESIGN: a framework of bricks

Status: steps 1 to 9 of section 12 are done (2026-12-06, 2026-12-08, 2026-12-10,
2026-12-13, 2026-12-15, 2026-12-17, 2026-12-19, 2026-12-20 and 2026-12-21): the cache fixes
of the default hart; the model of section 4, which is what the tree is built on; the
contracts of every kind, section 16; the register tables and the software float core,
section 17; kept caches, several translations per pc and the refill path, section 18; the
cycle clock, section 19; the F profile, section 20 (the V profile deferred); boards of
several machines, section 21; and the threaded runner, section 22. Sections 4.5 to 4.10
describe the model as it landed, sections 16 to 22 the contracts, libraries, caches,
clocks, the F profile, worlds of several machines and the threaded runner as they landed
(16.12, 17.23, 18.7, 19.17, 20.13, 21.12 and 22.13 say how).
This document replaces every earlier version of itself.

Ember has been used for emulating and fuzzing embedded firmware, and its defaults lean that
way. The goal is wider: a framework that is the first step of an emulator for anything, a
game console, a network router, a server motherboard, a board built around an obscure DSP,
exactly deterministic and with good speed. This document says what has to be built for that,
and why.

The method is **modular and opt-in**. A board is assembled from bricks: harts, address
spaces, clocks, wires, devices, ports, instruments, a runner, backends. There is a short,
closed list of
brick kinds, and every capability ember offers is one brick of one of those kinds. A board
developer answers one question, "what does my machine have?", and places those bricks. There
is no table of settings to study: a board that never places a cycle clock never reads about
cycles, and its build holds no code for them.

Ember as it is today is the set of default bricks. A board that places nothing special gets
today's ember, byte for byte and at today's speed.

Nothing written against today's interfaces is a constraint here. The interfaces change as
far as the design needs; no compatibility layer is kept, and no board, machine or
architecture is the one the design is shaped for. The boards in the tree are converted with
each change; they are tests of the framework, not its purpose.

---

## 1. Rules

These govern every section below. A proposal that breaks one is wrong, however useful.

1. **A board of default bricks is today's ember.** Same behaviour, same state hashes, same
   speed. The existing boards' hashes and the bench figures are the regression test of the
   whole effort.
2. **A choice is a brick you place.** There is no profile, no mode switch, no option struct.
   What a board builds is what it gets, and each brick states what it buys and what it
   costs, so the developer makes the trade knowingly.
3. **The list of kinds is closed** (section 4). A new capability is a new brick of an
   existing kind, or a library built from bricks. A capability that needs a new kind means
   the design is wrong and is to be revisited, not patched. The list was tested once, before
   any code, against everything in the tree and against how other frameworks divide their
   parts (section 15); that test turned nine kinds into eleven.
4. **Bricks of one kind share one contract.** A device is written once and works with every
   clock, every address space, every runner. So the contracts change one time (the
   "contract" part of each section of 5), in a way that costs the default nothing. After
   that, a new brick is a new implementation behind an existing contract.
5. **A brick you did not place costs nothing.** Three mechanisms, all in use in ember
   already:
   - *decided when code is translated:* the JIT emits other code for a machine that holds
     the brick, so the hot path of one that does not holds no trace of it (as with coverage
     and compare logging today);
   - *an implementation behind a contract:* chosen once, when the machine is sealed;
   - *linking:* a brick a board does not reference is not in its binary.
6. **Empty places are filled with today's brick.** A machine with no clock placed gets the
   instruction clock; with no address space placed, one address space; with no runner, the
   one-thread runner.
7. **Not every pair of bricks fits, and the machine says so.** Each brick declares what it
   needs and what it cannot stand beside. The check runs once, when the machine is sealed
   before its first instruction, and a refusal names both bricks and the reason (section 7).
   Nothing is half-supported at run time.
8. **Determinism is never lost silently.** Every brick is deterministic unless its name says
   otherwise. A non-deterministic brick is never a default, and the fuzz harness and
   snapshots refuse a machine that holds one.
9. **One reference.** A machine's run on one host thread is the definition of what it does.
   Threads and speculation are ways of getting the same result sooner and must give the same
   state hash.
10. **Correctness, then determinism, then speed.** Where they collide, in that order.
11. **Ember names no device.** Ember ships generic bricks and mechanisms. A real chipset, a
    real console's video chip, an operating system's replacement layers belong to the board,
    out of tree.
12. **New diagnostics are off by default** and cost nothing until switched on.

---

## 2. What the words mean

"Any machine, deterministic, fast" is three undefined terms. These are the definitions this
design commits to.

### 2.1 Determinism

A run is a function of: the board (its bricks), the images, the inputs, and (where a board
asks for schedule variation, 5.8) a seed. Promised to be identical:

| Across | Promise |
|---|---|
| repeated runs of one build on one host | always (today) |
| interpreter and both JITs | always (today, `test_jitdiff`) |
| how a run is cut: stops, snapshots, grants | always (today) |
| number of host threads | always (new; rule 9). Since step 9 the threaded runner keeps it at every pause point bounded in world time; at a run ended by a machine's stop, for the machines at or behind the stop in their own state (22.6) |
| x86-64 and AArch64 hosts | always, native float and vectors included (5.2). Since step 4 (section 17) every guest float result (Xtensa, PowerPC, MIPS, SSE, the x87 with its transcendentals) comes from the software float core in integer arithmetic, with nothing computed on the host's FPU; each ISA's pin file and the core's vectors give the same digests on both hosts (17.20) |
| versions of ember | not promised; a snapshot names its version and its machine's bricks |

Identical means the guest's state and everything the guest observes. Where blocks are cut,
statistics and host timing may differ.

### 2.2 Accuracy tiers

| Tier | Meaning | Who needs it |
|---|---|---|
| A. instruction | time is a count of instructions | firmware, routers, servers (default) |
| B. cycle | each instruction costs the cycles its CPU model says | DSP boards, timing-sensitive microcontroller code, most consoles |
| C. bus cycle | each bus access happens at its own cycle inside the instruction, and a device can stretch it | older consoles and home computers, where software counts on a video or sound chip's state at an exact cycle |
| D. logic level | gates, propagation, analogue behaviour | out of scope |

Ember commits to A, B and C. A tier is not a setting; it is what a machine has when it holds
the bricks of 5.4. D is another kind of simulator.

### 2.3 Speed

Four workloads, measured separately; a brick that helps one must not hurt another's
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
- **The parts are apart already.** IR, ISA module, bus, scheduler, signals, devices and
  boards are separate interfaces (`docs/architecture.md`), and twelve unlike ISAs fit them,
  Harvard 8-bit parts with banked registers and no exceptions included. The brick kinds of
  section 4 are these interfaces, named and widened; none is invented.
- **Exact time between machines exists.** A link hub's `exact` mode (`docs/link.md`) is
  conservative synchronisation in virtual time: a machine runs only up to the earliest
  moment a neighbour's message could arrive, a port's latency being the lookahead, and a
  waiting machine promises how long it stays quiet. Several machines run on one thread with
  one consistent snapshot (`uam_world_run`).
- **Single-processor scalar speed is good:** about 1300 to 2200 M guest instructions per
  second across guests (`docs/jit-perf.md`, "Parity across ISAs").
- **Opt-in at no cost is practised:** coverage, compare logging, guards, traces.

### 3.2 What limits it

Checked in the code unless a line says otherwise.

Structure:

- **One host thread.** Every hart of a machine is interleaved by the machine's run state
  (`run_smp`, `src/exec/run.c`), under the world's turn runner. Eight busy guest cores each
  get an eighth.
- **One clock, counting instructions.** With several harts the clock follows whichever
  runs (`run_on`): now is the sum of all instruction counts plus idle ticks. Each of N
  harts runs at 1/N of the timer rate, a hart's time depends on what the others did, and
  no instruction costs more than another. A clock has a rate (16.2), but a machine has
  one clock. The 8051, 6502, Z80, AVR and PIC cores list instruction timing as not
  modelled. Since step 6 (section 19) this is the default brick only: a board may put
  each hart on a cycle clock of its own, charging the model's cost table (the five 8-bit
  families) or one cycle per instruction (any ISA), and harts on cycle clocks keep time
  apart in rounds of time.
- **A hart's address space is fixed at sealing.** A machine may hold further address
  spaces and harts of unlike ISAs (16.3, 16.7), but no space is chosen by a hart's state:
  x86 port I/O and the SMM view, the AVR and PIC data spaces and the 8051's SFRs are still
  ranges of one space at fixed offsets, and x86 SMM still works by an offset on the
  address.
- **An access says who made it only to a device that asks** (`uam_device_access`: the
  master, user and secure state, four bits a board defines). The inline memory path
  carries none of it.
- **Wires are levels.** A line end is named and joined by a wire (`uam/wire.h`); a wire
  is one level into one sink, a wired-OR or a fan-out, delivered synchronously. No
  open-drain wire, no value wider than a level, no latency.
- **No clock tree or power domain.** `uam/dev/clock.h` converts a clock's ticks to a
  device frequency; reset is the machine's, a reset domain's (16.9) and each brick's
  `reset` op. Since step 6 a board may place clock nodes (a multiplier, a divider, a gate,
  changed at run time with exact rescale, 19.11); power domains are still missing.
- **Topology is fixed when the board is built.** No hot-plug path exists.
- **The tools address one machine:** runner, monitor, gdb stub, rules, guards, traces.
  They name its harts and spaces (16.9). Fuzzing is refused on hubs.
- **The core was written for one thread,** but next to nothing in it is process-global any
  more: two machines run on two host threads today (`tests/unit/test_threads.c`; 5.8 lists
  what is left). One machine is still one thread. *(Since step 9 the machines of one world
  run on several host threads under the threaded runner, section 22.)*

Speed:

- **No vectors or native float in the IR.** The `V` and `F` opcode ranges are reserved, not
  defined. Float and SIMD go through `HELPER`: a C call with spills, opaque to the
  optimiser. Helper-heavy guests run at about half the speed of the others. Since step 7
  (section 20) the float half is the F profile on x86 SSE, MIPS CP1, PowerPC and Xtensa:
  F ops that call the software float core directly, host instructions for some on the
  x86-64 JIT. SIMD integer forms, the x87 and the estimates still go through `HELPER`.
- **Block-at-a-time translation,** guest registers in memory between blocks.
- **A guest operating system throws cached work away** (audited, and measured since on
  `tools/xbench.sh --os`; `docs/jit-perf.md`, "Changes of translation"). Three of the
  losses first listed here were fixed in step 1 (5.2) and three more in step 5 (section
  18): a change of privilege or code key unlinks nothing, a block whose mapping went away
  stays for when it returns, and a pc keeps up to eight blocks. What stands:
  - every address-space switch on a default hart calls `uam_cpu_xlate_changed`: the data
    TLB (4 sets of 2 x 1024 entries, a set per privilege class) is cleared, every chain
    link is unpatched, the ISA's walk cache is dropped, and each translated block re-runs
    `isa->translate` at its next lookup. A hart a board opts into the kept brick (5.2;
    x86-64, classic PowerPC and MIPS) drops only what its ISA cannot prove unchanged.
    Nothing is tagged with an address-space id; x86 has no PCID, ARM models no ASID;
  - some invalidations that name an address still drop everything (Book E, AVR32, Xtensa,
    MIPS pages larger than 4 KiB), and so do mode changes outside PowerPC (MIPS
    `Status.ERL`, ARM `SCTLR.M`, x86 CR0/CR4/`EFER.NXE`, SMM entry and exit).
- **A translation cache per processor.** 64 processors translate one kernel 64 times.
- **Reloaded code is retranslated** (overlays, programs copied into place again and again).
- **Time is skipped only when every processor waits.** A waiting processor gives up its
  slice, but the clock still runs at the others' pace. On cycle clocks (step 6) a waiting
  hart catches up to the end of its turn at once (19.8).
- **A software data-TLB probe per access,** and a count per instruction.

Generic work a board author repeats today:

- no declarative register tables (planned in `docs/architecture.md`); since step 4: `uam/regs.h`
  (section 17);
- peripheral buses: PCI, ATA and links only;
- no video, audio or controller backend (the VGA renders into a buffer nothing shows); since
  step 10a: video, audio and input stream classes with their sinks, and a scripted input file
  (section 23; the VGA's presenter, on a passive timer, since the turn cuts, 23.19);
- four separate FPU implementations (MIPS, PowerPC, Xtensa, x87); since step 4: one
  software core, `uam/fp.h` (section 17);
- no raw NAND, no eMMC.

ISA coverage: x86-64 is the only 64-bit guest. Missing are AArch64, RV64, MIPS64, PPC64,
Cortex-M, the older ARMs, m68k, SuperH, SPARC, the DSP families, and a hypervisor mode or
two-stage translation in any ISA. That is breadth, not architecture, and each ISA is its own
piece of work; this design only has to make sure the core does not stand in their way
(5.2, 6.6).

---

## 4. The model

### 4.1 The kinds

Eleven kinds. Each was something ember had before the model, named and widened once; the
last column says what stands for it in the tree.

| Kind | What it is | In the tree | Section |
|---|---|---|---|
| **world** | the table the machines stand on: holds the machines, what runs between them, and the messages in flight | `uam_world` (`uam/world.h`), the in-process `uam_link_hub` it owns | 5.10 |
| **machine** | the baseplate: holds the bricks below, names them, resets, saves and restores them | `uam_machine`; its reset and stop bricks and reset domains are bricks of this kind | 5.1 |
| **hart** | a processor: an ISA, a translator, a view of memory | `uam_hart` (`uam_cpu`, its ISA module, its translator `uam_exec`) | 5.2 |
| **address space** | what a master reaches at an address; regions of RAM, ROM and MMIO | `uam_space` (over the core's `uam_bus`) | 5.3 |
| **clock** | a point in virtual time and a rate; what a tick is | `uam_clock` (over the core's `uam_sched`) | 5.4 |
| **wire** | a line between parts: a level, a shared line, a value | named line ends and `uam_wire` (`uam/wire.h`) over `uam_signal`; the wired-OR and fan-out bricks | 5.5 |
| **device** | a model with registers and behaviour | `uam_device` | 5.6 |
| **port** | a typed connection that carries a transaction: a direct call inside a machine, a timed message between machines | `uam/port.h` inside a machine; `uam/link.h` between machines | 5.7 |
| **instrument** | something placed on a hart or an address space that observes or alters execution | `uam/instrument.h`: coverage, compare logging, call tracking and the return guard, guard sets, the guarded heap, rule sets, MMIO rules, the uninitialised-read check, history, traces, a board's altering hooks | 5.11 |
| **runner** | who executes when, on which host threads | the world's turn runner (`uam_machine_run`, `uam_world_run`), which holds the host loop (`uam_host`); since step 9 also the threaded runner (section 22) | 5.8 |
| **backend** | the host side of a device: a console, a network, a disk image, a screen | chardev, netdev, blockdev (`uam/backend.h`) | 5.9 |

Above the bricks sit **libraries** (section 6): register tables, peripheral buses, storage
media, software float. A library is made of bricks or helps to write one; it adds no kind.

Not kinds, and why: an **ISA module** and a **CPU model** are the type and a parameter of a
hart; a **peripheral bus** (PCI, I2C) is a library of devices joined by ports; an **interrupt
controller** is a device with wires and a port; a **board** is the code that places bricks,
with its options and images as parameters; the **monitor, gdb stub, traces, snapshots and
the fuzz harness** are tools that act on a world from outside (8.1).

### 4.2 How a board is assembled

A board creates a machine, places bricks on it and connects them; its caller seals it. A
sketch of where the design ends up, bricks of later steps included; the interface of the
model itself is 4.5 to 4.10, and that of each kind's contract section 16:

```c
/* A board that places nothing special: today's ember. */
uam_machine *m = uam_machine_new("main");
uam_machine_add_harts(m, &isa, 1);          /* default clock, default address space */
uam_machine_add_device(m, &console_ops, base);

/* A board that needs more places more. */
uam_world   *w  = uam_world_new();                      /* 5.10 */
uam_machine *m  = uam_machine_new_in(w, "main");
uam_space   *as = uam_space_new(m, "bus");              /* 5.3 */
uam_clock   *ck = uam_cycle_clock(m, "cpu0.clock",     /* 5.4: placing it is the choice */
                                  uam_machine_clock(m), 1, 1);
uam_hart    *h  = uam_machine_add_hart(m, &isa, as, ck);
uam_wire    *iq = uam_wire_open_drain(m, "irq");        /* 5.5 */

uam_machine *aux = uam_machine_new_in(w, "aux");        /* a second machine */
uam_port_connect(m, aux, latency);                      /* 5.7 */
uam_instrument_place(h, &coverage);                     /* 5.11 */

uam_world_run(w, uam_runner_threads());                 /* 5.8: both machines */
```

What follows from building this way:

- **The developer reads only about what the machine has.** Each brick's header is its whole
  documentation: what it models, what it costs, what it needs.
- **A variant is another brick of the same kind.** Swapping the instruction clock for a
  cycle clock is one line and touches no device, because both stand behind one contract
  (rule 4).
- **Granularity comes free.** A property belongs to the brick it describes, so one machine
  can hold a hart on the block translator beside a hart on the stepped interpreter, or a
  host-mapped address space beside a plain one. A machine-wide setting could not say that.

### 4.3 Sealing

A world is sealed once, before its first instruction, by whoever asked the board to build
it (4.7 has the call and its phases). Sealing:

1. fills every empty place with the default brick (rule 6);
2. runs the fit check (rule 7, section 7);
3. fixes what translated code and thread placement depend on (the table below). The JIT
   emits code for exactly the bricks present (rule 5);
4. records the list of bricks, which a snapshot carries. A snapshot is refused by a world
   built otherwise.

Construction is in two passes, so that the order in which a board creates bricks stops
mattering: first every brick is created and given its parameters, and what joins two
bricks is only recorded; then, at sealing, the joins are carried out and each brick may
call its neighbours (4.7). (Before the model, boards carried
ordering rules by hand: configure a CPU model after the machine exists and before the first
run; bind a link node before the first snapshot; place hooks before or after harts.)

**What is fixed when.** From an audit of what emitted code and executor state hold:

| When | What | Why |
|---|---|---|
| when ember is built | page size; size and layout of the data TLB, the number of its sets included | immediates in every emitted memory access |
| at sealing | a hart's ISA, its CPU model and features | lifters read them at translate time and nothing flushes (the model setters, ARM's included, refuse a call after sealing, `uam_cpu_model_check`); register-file offsets and helper ids are immediates |
| at sealing | byte order of a hart, where its ISA module declares it fixed (5.2) | a swap is emitted or not |
| at sealing | which clock brick a hart counts on, and its tick scheme | the count per instruction is emitted code |
| at sealing | the most harts a machine can hold | a hart added later is a parked one enabled (5.1) |
| at sealing | which machine a brick belongs to; every latency between machines | thread placement and lookahead stand on them |
| at sealing | which connections are pluggable (5.1) | everything else may be held by direct pointer |
| any time, already | enabling, disabling and moving a region; privilege and mode; guest mappings; guest code bytes; deadlines; a clock node's rate; instruments placed and removed; chaining; translator on or off | each has a generation counter, a cache key or a flush today |
| any time, through hot-plug | devices, wires and ports in declared slots; regions added and removed; parked harts enabled | 5.1 |

### 4.4 What every brick owes

- **Save, restore and reset** of its own state, so snapshots and fuzz restores hold by
  construction.
- **A name** inside its machine, so every tool can address it (5.1).
- **Its fit rules:** what it needs, what it refuses (section 7).
- **The thread rule:** it is touched only by the thread running its machine (5.8).
- **Its cost, written down:** what a machine pays for holding it, in its header.
- **A test:** a board in `tests/` that holds it (8.3).

### 4.5 The model as an interface

Sections 4.1 to 4.4 say what the model is. This section and the four after it say what was
written for step 2 of section 12. They were decided on 2026-12-07, landed on 2026-12-08,
and are kept in step with the tree; they replace the sketch of 4.2 wherever the two
differ.

**What step 2 covered.** The model, with today's bricks behind it: a guest sees nothing
change (rule 1). The bricks that have the common base and a name are the ones a machine
held before: **harts, address spaces, clocks, devices**. A machine has a name that is
unique in its world and is the first part of a brick's path, but it is not itself in a
brick list and is not found as a brick. Wires, ports, instruments, backends and the
runner kept their earlier form through step 2 and got the base with their contracts in
step 3 (section 16), which also extended the tables and code below where it touched
them.

**Three audiences, three sets of headers.**

| Who | Sees | Headers |
|---|---|---|
| a board (code that places bricks) | handles and functions; no struct layout | `uam/world.h`, `uam/machine.h`, `uam/space.h`, `uam/clock.h`, `uam/hart.h`, `uam/wire.h`, `uam/port.h`, `uam/instrument.h` and each instrument's header, `uam/backend.h` and the three backend headers, `uam/name.h` (tools), each device's own header |
| a brick's author (a device, an ISA module) | the common base, and the contract of its kind | `uam/brick.h`, `uam/device.h`, `uam/wire.h`, `uam/port.h`, `uam/instrument.h`, `uam/backend.h`, `uam/isa.h`, `uam/ir.h` |
| the core, and its tests | every layout | `src/include/uam/*.h`, not installed |

A board that writes its own device is an author in that file and a board in the file that
places it. `m->bus`, `m->cpu`, `m->sched` and `m->exec` stop compiling outside the core.
The ABI handshake (`uam_abi_layout`) keeps the version and the sizes an author embeds or
reads (`uam_brick`, `uam_device`, `uam_cpu`, a timer, the chardev and netdev, a board and
its config); the sizes of core structs leave it.

**The common base** (`uam/brick.h`):

```c
typedef enum uam_kind {
    UAM_KIND_MACHINE, UAM_KIND_HART, UAM_KIND_SPACE, UAM_KIND_CLOCK, UAM_KIND_WIRE,
    UAM_KIND_DEVICE, UAM_KIND_PORT, UAM_KIND_INSTRUMENT, UAM_KIND_RUNNER, UAM_KIND_BACKEND,
} uam_kind;     /* the world is not in the list: there is one, and it holds the rest */

typedef struct uam_brick uam_brick;
typedef struct uam_fit   uam_fit;

typedef struct uam_brick_type {
    uam_kind    kind;
    const char *type;        /* "16550a-uart", "rv32imac", "instruction-clock" */
    unsigned    flags;       /* UAM_BRICK_STATELESS, _NONDETERMINISTIC, _ALTERING (16.8) */
    void (*fit)(uam_brick *b, uam_fit *f);                  /* optional, 4.8 */
    void (*seal)(uam_brick *b);                             /* optional, 4.7 */
    void (*reset)(uam_brick *b, uam_reset_kind kind);       /* optional */
    void (*save)(uam_brick *b, uam_state_writer *w);        /* with restore, or STATELESS */
    void (*restore)(uam_brick *b, uam_state_reader *r);
    void (*describe)(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx);
    void (*destroy)(uam_brick *b);
} uam_brick_type;

struct uam_brick {              /* first member of every brick; authors read, never write */
    const uam_brick_type *type;
    const char           *name;
    uam_machine          *machine;
    uam_brick            *next;     /* the machine's list, in the order placed */
    struct uam_line_set  *lines;    /* its line ends (16.4) */
    struct uam_port_set  *ports;    /* its port ends (16.5) */
};
```

`uam_device` becomes `{ uam_brick brick; uam_machine *home; }` (`home`: the machine whose
spaces map a register view placed in no machine, 16.3) and `uam_device_ops` begins with a
`uam_brick_type`, followed by what is a device's alone (`endian`, `impl_min`, `impl_max`,
`read`, `write`, `write_masked`, `peek`, and `sync` since 16.6). `reset`, `save`,
`restore`, `describe`, `destroy` and the stateless flag move into the base: this is 4.4's
list, stated once.

**Names.** One namespace per machine, for every kind. A name is given when a brick is
placed and is unique in its machine; a second brick of the same name is refused at
placement (a new status, `UAM_ERR_EXISTS`), naming both. (Before the model two devices
could share a name and a snapshot told them apart by a `#n` suffix; that went, and the
boards that relied on it name their devices apart.) A machine's instruments share its
namespace (16.8). A machine's name is unique in its world. The path of a brick is
`machine/brick`; where a world has one machine, tools accept `brick` alone. The world's
own bricks, its runner and its backends, are of no machine and have the path `/name`
(16.7, 16.10). Names are `[a-z0-9_.-]+`, so `/` and `:` stay free for tools.

```c
uam_brick   *uam_world_find(uam_world *w, const char *path);       /* "main/uart0" */
uam_brick   *uam_machine_find(uam_machine *m, const char *name);
uam_brick   *uam_machine_next(uam_machine *m, uam_brick *after);   /* NULL: the first */
uam_kind     uam_brick_kind(const uam_brick *b);
const char  *uam_brick_type_name(const uam_brick *b);
const char  *uam_brick_name(const uam_brick *b);
uam_machine *uam_brick_machine(const uam_brick *b);
uam_device  *uam_brick_device(uam_brick *b);    /* NULL if b is not one; likewise _hart, */
                                                /* _space, _clock, _instrument, _backend */
```

`uam_machine_find_device` and the per-kind name lists go. Regions keep their names inside
their address space (a region is part of a space, not a brick), as do a machine's named
inputs and state parts.

### 4.6 A board fills a world

```c
typedef struct uam_board {
    const char *name, *description;
    uam_status (*build)(uam_world *w, const uam_board_config *cfg);
} uam_board;

uam_world   *uam_world_new(void);
void         uam_world_free(uam_world *w);      /* machines, their bricks, in reverse order */
uam_machine *uam_machine_new(uam_world *w, const char *name);
uam_machine *uam_world_machine(uam_world *w, unsigned i);          /* NULL beyond the last */
```

A board of one machine creates one; by convention it is named `main`. The caller makes the
world, hands it to `build`, and frees it whatever `build` returned. `uam_board_config`
stays what it is, the board's parameters (options, images, console, network and link
attachments); its backends are bricks of the world, opened in it by the caller (16.10).

**Placing.** Every placing call names the brick and returns its handle, or NULL with the
reason logged.

```c
/* Harts: every one is equal; there is no processor 0 built into the machine. */
uam_hart  *uam_machine_add_hart(uam_machine *m, const char *name, const uam_isa *isa);
uam_status uam_machine_add_harts(uam_machine *m, const uam_isa *isa, unsigned count);
                                                    /* named "hart0" .. */
unsigned   uam_machine_nharts(const uam_machine *m);
uam_hart  *uam_machine_hart(uam_machine *m, unsigned i);

/* The machine's address space and clock: asking for one places the default if the board
 * placed none (rule 6). Named "bus" and "clock". */
uam_space *uam_machine_space(uam_machine *m);
uam_clock *uam_machine_clock(uam_machine *m);

/* A device is created in its machine: creating is placing. */
uam_device *uam_uart16550_create(uam_machine *m, const char *name, uam_chardev *console);
void       *uam_device_new(uam_machine *m, const char *name, size_t size,
                           const uam_device_ops *ops);     /* what a create function calls */
```

- A device's create function takes the machine and the name first, then its own
  parameters. It no longer takes the scheduler: a device's clock is attached at sealing
  (4.7), the machine's unless the board says otherwise.
- `uam_device_new` allocates the device, names it and places it; the machine owns it from
  then on and frees it, in the reverse of the order placed. A device's `destroy` op
  cancels its timers and frees what the device allocated itself, never the device.
- The space and the clock are placed right after the first hart unless the board asked
  for them earlier, so the usual order of a machine's list is `hart0`, `bus`, `clock`,
  then the further harts and the devices as placed.
- `uam_machine_add_device` goes (creating is placing), and with it the device-list
  generation: the list cannot change after sealing.
- The harts of a machine may have unlike ISAs (16.7; until step 3 the fit check refused
  that).
- The architectural id a guest reads (mhartid and the like) is a field of its own,
  `uam_hart_set_arch_id`, which is the hart's index unless the board sets another (16.7).
  So is its reset pc, `uam_hart_set_reset_pc`, the machine's unless set.

**What a board may ask of a handle** is functions, among them: a hart's registers by name
(`uam_hart_reg_read`, `uam_hart_reg_write`, over `uam_isa_reg_by_name`), its pc, its
ISA-specific setters (which take the `uam_hart *`); a space's mapping calls
(`uam_space_map_ram`, `_map_rom`, `_map_device`, `_map_romd`, `_map_alias`,
`_set_unmapped`); a clock's rate and time. The machine keeps `uam_machine_set_reset_pc`,
its reset hooks (a subscriber list, `uam_machine_add_reset_hook`, since 16.8), named
inputs, state parts, what cannot be restored, and `uam_machine_set_board_data`.

**Images.** A board that places an image while it builds calls `uam_machine_add_image`:
the machine places it at every system reset, the first being sealing's. The harts are
reset, the image is placed through the reset state's translation, and the harts are reset
again, so that what a reset reads from memory (a vector) is the image's. A caller that
loads an image after sealing (`uam_load_image`) and resets at its entry is unchanged.

**A program without a board** (a unit test) is the same few lines:

```c
uam_world   *w = uam_world_new();
uam_machine *m = uam_machine_new(w, "main");
uam_hart    *h = uam_machine_add_hart(m, "hart0", &uam_isa_rv32);
uam_space_map_ram(uam_machine_space(m), "ram", 0x80000000, 1 << 20);
if (uam_world_seal(w) != UAM_OK) ...
uam_machine_run(m, 1000);
uam_world_free(w);
```

Tests of the core include the core's headers and may reach inside (`uam_hart_cpu(h)`).

**Running.** Two calls, the two entries of the world's turn runner (a brick since step 3,
16.7):

```c
uam_stop_reason uam_machine_run(uam_machine *m, uint64_t max_insns);
bool            uam_world_run(uam_world *w, uint64_t until_time);
```

`uam_machine_run` runs every hart of one machine, interleaved; a world of one machine is
run with it, and the tools that step a machine (the gdb stub, the monitor) use it.
`uam_world_run` runs the machines of a world in turn.

**Several machines** are the link world moved under the world (decided 2026-12-08). The
in-process hub is part of the core (`src/core/link_hub.c`) and the world owns it
(`uam_world_link_hub`, made when first asked for) with one node per machine. A board
declares a machine's link ports through the machine; a node counts at the rate of its
machine's clock (`uam_clock_set_hz`, 16.2):

```c
uam_link_port *uam_machine_add_link_port(uam_machine *m, const char *name, const char *bus,
                                         uint64_t latency);
void           uam_world_unlink(uam_world *w);     /* around restoring every machine */
uam_status     uam_world_relink(uam_world *w);
```

The port functions keep the signatures of `uam/link.h` (the in-machine ports of 16.5 left
them alone; cross-machine ports are step 8's). Binding a
node to its machine and attaching it to the hub is carried out by sealing. `uam_world_run`
needs every machine of the world to have a link port. A node of the caller's own still
reaches a hub in another process (`uam/host.h`, the runner's `--link`). (Since step 8 every
machine takes part, the world's runner keeps the time and the hub only routes; a line
crosses between machines as a cross wire, memory through a remote window: 21.2 to 21.4.)

### 4.7 Connections are recorded, sealing carries them out

A brick is created, allocated and given its parameters when the board places it, as
today. What **joins two bricks** is recorded and done at sealing:

| Joining call | Recorded | Done at sealing |
|---|---|---|
| `uam_space_map_device(as, dev, base, size, attrs)` | device, space, range; `attrs` names the region (default: the device's name) and may map it disabled | the region is added |
| `uam_space_map_romd(as, dev, base, size, data, len, attrs)` | the same for a ROM a device can switch to its registers | the region is added |
| `uam_space_set_unmapped(as, dev)` | device, space | the fallback is set |
| `uam_device_set_clock(dev, clock)` | device, clock | the device's clock is set (default: its machine's) |
| `uam_wire(out, in)`, `uam_wire_named(m, "brick:line", "brick:line")` | two named line ends (16.4) | `uam_signal_connect` to the input's sink, which replays the level |
| `uam_port_join(need, offer)`, `uam_port_join_named(m, need, offer)` | two typed port ends (16.5) | the needing end's reference gets the offer's functions |
| `uam_reset_domain_add(domain, member)`, a domain's parent | a brick under a reset domain (16.9) | the member is under the domain |
| `uam_machine_add_link_port(m, name, bus, latency)` | machine, bus, latency | the node is bound and attached to the world's hub |

A wire belongs to the machine of its output end, a port join to that of its needing end.
Inside a device, and between a device and its own parts, `uam_signal_connect` stays: a
join is what a board makes between two bricks.

What is **not** a connection and happens at once: mapping RAM, ROM and aliases (regions
are parts of their space, and a board may hold their handles); a brick's own parameters,
a hart's CPU model among them; publishing an input or a state part; subscribing to reset.
None of these calls a neighbour. (The function pointers a board handed an ISA module or a
device, an interrupt acknowledge or a platform view, were of this kind until step 3 made
them ports, 16.5.)

Before sealing, no brick is reset, no timer is armed, no line level is delivered and no
guest memory is written. A create function that does any of these today moves it to its
`reset` or `seal` op.

**Sealing** is one call, made by whoever asked for the board (the runner, the fuzz
harness, a test) after `build` has returned and after it has placed what it wants in the
world itself:

```c
uam_status uam_world_seal(uam_world *w);
bool       uam_world_sealed(const uam_world *w);
```

It does, for the whole world and in this order:

1. **Fill.** Each machine without an address space or a clock gets the default (rule 6).
   A machine without a hart is refused. A world without a runner gets the turn runner
   (16.7).
2. **Fit.** Every brick's `fit` op, then the world's own rules (4.8), over what was
   recorded. A refusal ends sealing with nothing connected: the world can only be freed.
3. **Connect.** The recorded joins, kind by kind in the order of the table above (maps,
   the fallback, clocks, lines, ports, reset domains, then link nodes), and inside a kind
   in the order they were
   recorded. So a line is connected only when every device is mapped and has its clock,
   whatever order the board wrote them in. A join that cannot be carried out (two device
   regions that overlap) ends sealing like a refusal.
4. **Seal ops.** Each brick's `seal`, in the order placed: work that needs neighbours (a
   device reads its clock with `uam_device_clock` and takes its backend's frontend here).
5. **Fix.** What 4.3's table lists as fixed at sealing; placing a hart, a space, a clock
   or a device now returns a new status, `UAM_ERR_SEALED`, and so does a joining call.
6. **List.** The brick list is made (4.9).
7. **Reset.** Each machine is reset at its reset address: the reset a board's `build`
   ends with today.

Order inside a phase is the order of placement, not of names: for a given board source
that is one fixed order, and it is today's, which rule 1 needs (devices reset and save in
list order now). What two passes remove is the rules *between* kinds: hooks before or
after harts, a model before the first reset, a node before the first snapshot.

After sealing, at any time: enabling, disabling and moving regions (each returns a status
and refuses a place that overlaps another enabled region of the same priority, as mapping
does; a PCI BAR is a device region mapped disabled at sealing and enabled and moved by the
guest); mapping RAM, ROM and aliases; placing and removing instruments, run-time MMIO
rules among them (5.11); publishing a state part; a hart's mode, privilege and mappings;
resets. A hart cannot be added after sealing; parked harts (5.1) bring that capability
back in the form the design means it to have.

Before sealing a machine neither resets nor runs: `uam_machine_reset` returns an error
and `uam_machine_run` stops with `UAM_STOP_ERROR`, each with a line saying why.

A caller that loads an image and resets at its entry does so after sealing: the sequence
of resets a machine sees is the one it saw before the model.

### 4.8 Fit

```c
/* In a brick's fit op, or a tool's check. */
uam_brick *uam_fit_next(uam_fit *f, uam_brick *after, uam_kind kind);   /* in b's machine */
uam_brick *uam_fit_world_next(uam_fit *f, uam_brick *after, uam_kind kind);
bool       uam_fit_joined(uam_fit *f, const uam_brick *a, const uam_brick *b);
void       uam_fit_refuse(uam_fit *f, const uam_brick *who, const uam_brick *other,
                          const char *fmt, ...);        /* other may be NULL */
```

A refusal is one log line, `fit: main/uart0 (16550a-uart) and main/clock
(instruction-clock): <reason>`, and every refusal of a sealing is reported before it
fails. `uam_world_fit_error` returns the first refusal of the last sealing or requirement
that failed, for a tool that reports in its own words.

A tool states what it needs of a world the same way, before it starts:

```c
uam_status uam_world_require(uam_world *w, unsigned needs, const char *who);
/* UAM_NEED_DETERMINISTIC, UAM_NEED_RESTORABLE, UAM_NEED_SNAPSHOT, UAM_NEED_ONE_THREAD */
```

The rules the tree had before the model, each a fit rule or a requirement now and each
with a test that the refusal fires and names its bricks (`tests/unit/test_seal.c`):

| Rule | Where |
|---|---|
| a snapshot needs every stateful brick to have `save` and `restore` | `UAM_NEED_SNAPSHOT` |
| fuzzing needs every store to be restorable | `UAM_NEED_RESTORABLE`, over `uam_machine_note_unrestorable` |
| fuzzing needs one machine (until step 8; the harness runs on a world since, 21.8; the need, left with no user, was removed in clean-up stage 6) | `UAM_NEED_ONE_MACHINE` (gone) |
| the harts of a machine have one ISA | the world's own rule until step 3, which removed it (16.7) |
| a device's clock is of its own machine | the world's own rule |
| a CPU model is set before sealing | the setters return `UAM_ERR_SEALED` after it, ARM's included |

Step 3 added rules of the same form: a hart's space of its own machine
(16.3); wires and ports joined once, of one machine, of one type (16.4, 16.5); a brick
under one reset domain, of the domain's machine, domains nesting without a cycle (16.9);
a live stream taken by a device under `UAM_NEED_DETERMINISTIC`, and a persistent store
under `UAM_NEED_RESTORABLE` (16.10).

### 4.9 The brick list in a snapshot

A snapshot is of one machine; a snapshot of a world at one virtual time comes with
step 8 (built: format 5, one format for every snapshot, a world's machines and its turns,
21.7). Its header gains the list, and the file's version becomes 2. Version 1 files are
refused (2.1 promises nothing across versions). Step 3 moved the version twice more
(16.12): 3, whose regions name their address space, and 4, whose list is followed by the
altering instruments; the format this section shows is version 2's, and
`src/machine/snapshot.c` has the current layout.

```
"UAMSNAP\0", u32 version (2), u32 flags
str board, str machine
u32 brick count, then per brick, in the order placed:  u8 kind, str type, str name
u64 pc, u64 icount, u64 now
...                                   (the rest as version 1)
```

- Restore compares the whole list with the sealed machine's and refuses at the first
  difference, naming it: `snapshot: brick 7 is 16550a-uart "uart0", the machine has
  uam,test-finisher "uart0"` (bricks count from 0); a different count names the first brick
  one side lacks. The separate ISA string is gone: a hart's type is its ISA.
- The board's name is compared. The machine's name is written and reported
  (`uam_snapshot_get_info`, with `uam_snapshot_brick_at` to walk the list) and not
  compared: a snapshot goes into a machine built the same way under another name.
- A machine of an unsealed world is neither captured nor restored into.
- Every length and count read from a file is bounded by the bytes the file still holds
  before anything is allocated. `uam_snapshot_error` returns the last refusal in the
  calling thread, for a tool that shows it elsewhere than the log.
- Parameters are not compared. A brick whose parameter changes the layout of its state
  writes that parameter first in its own record and checks it in `restore`.
- **The state stream does not change in step 2:** the same records under the same names
  (`cpu`, `isa`, `sched`, `exec`, `dev/<name>`, `state/<name>`, the multiprocessor ones),
  in the same order. Whatever a test hashes today hashes the same. Renaming the records
  after the bricks waits for a step that changes state anyway.
- An altering instrument joins the list since instruments got the base (5.11, 16.8):
  the altering instruments placed when a snapshot is taken follow the sealed bricks
  (format 4). Through step 2 the one that existed, a run-time MMIO rule on an address
  space (`uam/mmio_rule.h`), was only a named state part (`mmio:NAME`), which it still
  is beside its place in the list.

### 4.10 How step 2 landed

On main, in five stages (2026-12-07 and 2026-12-08). After each, the whole tree was
converted (every board, test, tool,
example and skill template), and three commands passed; the same three are the bar for
every stage of step 3 (16.12):

- `meson test -C build`, the timing suites included;
- **the identity gate,** `tools/identity.sh base REF`, REF being the commit the stage
  started from: it builds REF's runners and compares, for every row of the snapshot
  checks' table on the interpreter and on the JIT (70 runs over the reference boards but
  `avr32-ref` and `xtensaeb-ref`, Xtensa only as lx106; 16.12),
  the console output, the hart state at exit and the digest of the whole guest state
  (`uam-run --state-digest`: component state and memory). It must say `identical`. The
  suites alone would not notice a change that both backends make alike;
- the bench within noise: `tools/xbench.sh --per-kernel --times` and `--os`, against REF's
  figures taken the same day on the same machine.

A stage that changes what the gate compares on purpose (stage 5 does not: the digest
leaves out the file format and the board's name) says so in its commit, with the rows that
moved and why.

1. **The base and the names.** `uam_brick` in devices, harts, spaces and clocks; the
   namespace and the lookups; unique names enforced; tools take `machine/brick` paths.
   Structs still public. Small, and everything after stands on it.
2. **Functions in place of fields.** The handle types and the three sets of headers;
   boards, tools and tests reach a machine's bus, clock and harts through functions, and
   the layouts move to the core's headers. What is behind the handles does not change
   yet, so every commit passes the gate trivially. The largest stage by lines changed
   (about 2600 uses of the four embedded fields, 2000 of them in the unit tests, and
   about 285 machines declared as structs) and the most mechanical: it is cut by
   directory. It comes before the world so that the next stage edits the core alone.
3. **The world and the board entry.** `uam_world`, `build(world, config)`, harts all
   equal (`cpu` and `exec` leave `struct uam_machine`), devices created in their machine,
   `uam_world_run`, the link world under the world.
4. **Recorded connections and sealing.** The joining calls, `uam_world_seal` and its
   phases, `fit` and `uam_world_require` with today's rules, the placement refusals.
5. **The brick list in snapshots.** Format version 2.

Stages 1 and 5 are one piece of work each. Stage 2 divides among several hands once its
headers are fixed; stages 3 and 4 divide into the core (one hand) and the conversion of
boards, devices and tests (several).

---

## 5. The bricks

Each section gives: the **contract** (what changes once, for every board, and why), the
**bricks** of that kind, and the **default**, which is always today's behaviour. What is
written for each contract, name by name, is section 16.

### 5.1 Machine

The baseplate. One machine is one set of harts that share memory with plain loads and
stores, with the devices around them. A board is one machine or several (5.7).

**Contract**

*Why:* a board may be several machines, and a machine may hold unlike harts and several
address spaces. Every tool must be able to say "machine 3, processor 0", and reset has to
reach part of a machine.

- **Names.** Runner options, monitor commands, the gdb stub (one inferior per machine and
  ISA, a thread per processor), rules, guards, traces, history and the `uam_origin` record
  take a machine name and, where it matters, a hart or an address space. A board of one
  machine needs none: today's syntax.
- **Reset and power domains.** A reset node resets the devices below it; a power domain
  also drops their state. Firmware of nearly every SoC resets one block at a time; without
  a tree every board models that by hand.
- **The list of bricks** is part of the machine's identity (4.3).

**Bricks**

| Brick | What it is | Cost |
|---|---|---|
| **machine** (default) | one root reset; today | none |
| **reset / power domain** | a node devices are placed under | a walk of the node on reset |
| **slot** | a declared place where a brick may be plugged and unplugged while the machine runs (a cartridge, a USB device, a PCI card), at a virtual time | the topology becomes part of the snapshot |
| **parked hart** | a hart placed before sealing and not yet running; "adding a processor" enables it | the hart's memory |

*How hot-plug works.* A connection is one of three classes, declared when the board is
built: **fixed** (the default; either end may hold the other by pointer), **pluggable** (a
slot), or **switched** among alternatives all present from the start (a banked region, a
region that firmware enables and moves; this exists today). Only the last two change after
sealing.

- A plug or unplug happens between blocks, never from inside a device access. (Discarding
  translations while a block runs no longer frees what the interpreter is reading: blocks
  are retired and reaped between blocks. The rule stays, for the device's own state.)
- **Unplugging is the hard half.** A device's timers are cancelled (its `destroy` op owes
  that today), its wires are driven to their idle level and disconnected
  (`uam_signal_disconnect` exists), its regions are removed. What has no generic answer
  today is one device holding a raw pointer to another. So a device in a slot reaches other
  bricks only through wires and ports (5.5, 5.7), which the machine knows and can cut.
- **The address space must learn one thing:** removing a region (no such call exists; a
  region can only be disabled). Adding one has the invalidation enabling one has, and ends
  the running block, since 2026-12-06.
- A hart is never created while running. No translated code of another hart depends on the
  count, but the executor, the tools and several devices size themselves by it once.
- A hot-plug event a person causes is recorded in the input log (5.9).

**Default:** one machine, one reset, a fixed topology.

### 5.2 Hart

A processor: an ISA module, a translator, an address space it executes in, a clock it
counts on.

**Contract: a hart carries its own ISA and its own address space**

*Why:* an application core beside a microcontroller core, a CPU beside a DSP, unlike chips
that share RAM with plain loads and stores have to sit in one machine (5.7 says why they
cannot be two).

This contract landed in step 3 (16.7); the points below say what it took.

- **Execution was per processor already** (audited): lifting, the translation cache, the
  JIT, the interpreter, reservations, the loader and the bus's byte-order handling use
  each hart's own ISA and space.
- **What leaned on processor 0** (about forty places counted at `e53571e`, seventy in the
  inventory of step 3) takes the hart it is about since step 3:
  - `uam_machine_add_hart` takes the ISA, and a hart may name its space
    (`uam_hart_set_space`);
  - a hart has its own reset address (`uam_hart_set_reset_pc`, the machine's unless set);
  - **the hart's index in the machine and the id the guest reads** (mhartid, MPIDR,
    CPUNum, PIR) are two fields (`uam_hart_set_arch_id`, the index unless set), since two
    ISAs number their cores apart;
  - pc hooks, breakpoints, coverage, fuzz boundaries, rules and `--log-pc` take a hart
    (`hart=`, 16.9) and resolve register names against its ISA; without one they apply to
    every hart;
  - guards, the guarded heap, the uninitialised-read check, traces and MMIO rules are
    placed on an address space (16.8);
  - the bus's code-write hook is a list, one subscriber per executor;
  - a snapshot names each hart's ISA as its type in the brick list.
  Where a tool names no hart and one hart's ISA, pc or byte order is wanted, the first
  placed stands in (`uam_machine_default_hart`, whose header lists each such place).
- **The three structural ones went:** a machine has address spaces, and snapshots and
  every tool walk them (16.3); a gdb stub serves the harts of one ISA and the runner opens
  one per ISA (16.7); no hart is the controller, and `switch_in` is called for whichever
  hart is about to run.
- **`uam_exec` is cut in two:** the translator, its cache, hooks and passes are the
  hart's (`uam_exec`); slices, stop and reset requests and the host bridge are the
  machine's run state (`uam_run`), and the host loop is the world's runner's (5.8).
- **A hart has ports and register spaces of its own.** A board used to install function
  pointers into the ISA module for what a wire cannot carry: the interrupt acknowledge that
  returns a vector (x86, Z80, AVR32, AVR, 8051), a vectored interrupt request of several
  fields (MIPS), and register spaces that are not memory (x86 MSRs, PowerPC SPRs and DCRs,
  Xtensa's external registers). The first two are ports of the hart (5.7, 16.5); the last
  are address spaces private to the hart (5.3, 16.3), while x86 port I/O and the 8051's
  SFRs stay apertures. Both are named and connected like any other end or space.
- **The CPU model is a parameter of the hart, fixed at sealing** (4.3): the model setters
  change what lifters emit and flush nothing, and every one of them, ARM's included,
  refuses a call after sealing (4.8).
- **Byte order is what the ISA module declares it to be** (decided 2026-12-07): *fixed*
  or *switchable*. Fixed, it is a parameter of the hart, set before sealing like the CPU
  model, and one ISA module serves both orders: the pairs of ISA objects (MIPS, Xtensa,
  and ARM's pair for the default order) merged into one each in step 3 (16.7).
  Switchable at run time, the module keeps the bit in its own privilege key, as ARM does
  for CPSR.E; the core asks nothing more of it. No ISA carries a key bit it never
  changes. An ISA that gains a switch later (PowerPC's MSR[LE], defined and not acted on
  today) moves from the first to the second without touching the others.
- **A block's key is (pc, privilege key, code key).** The code key is a second word an ISA
  module may fill with state its lifter bakes into a block that is neither pc nor privilege
  (x86: the CS base outside 64-bit code). What tagging (below) adds joins this key.

**Before any new brick: stop discarding what is still valid (done)**

Three of the losses first listed in 3.2 only threw caches away. Fixing them changed no
guest-visible result, so they are in the default hart and need no choice from anyone:

1. **A data-TLB set per privilege class,** so a system call or an interrupt clears nothing.
   A block is translated for one privilege key, so its emitted probe addresses its class's
   set as a constant. The ISA module says which bits of the key matter to data access
   (`isa->xlate_class`). Four sets, fixed when ember is built; a hart's state grew from
   33 KB to 131 KB for them. On an AArch64 host a probe of a far set costs one more
   instruction.
2. **Invalidating one page drops one page:** `uam_cpu_xlate_changed_page`, beside
   `uam_cpu_xlate_changed`. Translated code is disturbed only if the translation cache
   holds code fetched through that page (a counting filter over the pages of mapped
   blocks). Used by x86 `INVLPG`, a MIPS TLB write of 4 KiB pages, PowerPC `tlbie` and
   ARM's operations by address. A mapping larger than a page must report its size
   (`uam_xlate.page_shift`).
3. **Mode changes that leave the mappings alone do not invalidate.** PowerPC's MSR[PR],
   [IR] and [DR] (Book E: IS and DS) are in the privilege key, and the write of them calls
   nothing else.

Measured on a guest that behaves like an operating system (`tools/xbench.sh --os`:
paging, system calls, timer interrupts, single-page invalidations, address-space
switches), JIT, before and after the three: MIPS 3.30 s to 2.36 s (1.40x), x86-64 0.613 s
to 0.094 s (6.5x), PowerPC 0.492 s to 0.073 s (6.7x). The bare-metal bench and the fuzz
throughput stayed within noise. Step 5 (section 18) fixed what that left on the default
hart (links that did not survive a privilege change, blocks dropped and lifted again, one
block per pc) and built the kept brick below; what still stands is in 3.2.

**Bricks: the translator**

How a hart turns guest code into work. Chosen per hart.

| Brick | What it is | Cost |
|---|---|---|
| **block translator** (default) | a block at a time, guest registers in memory between blocks; today's JIT | none |
| **interpreter** | today's; the reference for the JITs | slow |
| **region tier** | added to a block-translated hart: hot chains of blocks recompiled as one region, guest registers in host registers across it | compile time; a second code generator path to keep exact |
| **stepped interpreter** | runs an instruction as its bus cycles, every device synchronised at each (5.4, tier C's last resort) | very slow; small machines only. *As built in step 10 (23.6, 23.19 T4 and T6): a test executor over the IR and an independent bus-cycle table, core-private, refused by every tool; about 200 ns an instruction on the 6502, 310 to 370 on the Z80* |

*Why a region tier:* register-heavy ISAs (128 vector registers) and tight kernels lose most
of their time to loading and storing the register file at block boundaries. It runs only
what the block translator has shown to be hot, and must produce the block translator's
results exactly (`test_jitdiff` extended). The IR stays straight-line blocks; a region is a
chain of them with the exits between kept as guards, so passes and analyses do not change.
It is the largest piece of work in this document and the last to start.

**Bricks: the hart's memory caches**

How a hart remembers translations of addresses and of code. Chosen per hart, or per group
of like harts.

| Brick | What it is | Cost |
|---|---|---|
| **flushed** (default) | data TLB and translated blocks keyed by virtual address; an address-space switch clears them; today, with the three fixes above | a refill after each switch |
| **kept** (step 5, section 18) | an address-space switch drops only what the ISA cannot prove unchanged (x86-64: global pages whose path from the root is the same; classic PowerPC: all but the segment written; MIPS: unmapped and global answers); blocks whose code was fetched through such answers, and the direct links between them, stay; `uam_hart_set_caches`, x86-64, classic PowerPC and MIPS | 41 KiB per hart; a guest that relies on a switch instead of its architecture's invalidation may see an old mapping, as on the processor |
| **tagged** (deferred, 18.1) | data TLB and translations tagged with an address-space id | one more operation in the inline probe; wider keys |
| **shared translations** | one translation cache for a group of like harts | read-mostly sharing; readers take no lock (the JIT has epochs already) |
| **translations by content** | translated code kept by a hash of the guest code | a hash per translated block |

*Why tagged:* a guest with processes switches address space constantly, and each switch
clears the data TLB, unlinks every chained block and makes every block prove its mapping
again. This gates every operating-system guest: a router's, a server's. Step 5 sized it
(18.1): a tag pays only far above the switch rates ember's workloads reach, and costs about
1 % on every default board, while much of what a realistic guest can gain (its kernel's
mappings) needs only a proof that an entry is the same in the next space. So step 5 built
**kept** and several translations per pc, and tagged waits for 18.1's condition. The design
below is tagged's, as specified; 18.9 says where step 5 departs from it.

- The ISA module supplies an address-space id with its translation state (x86 PCID or the
  page-table root, ARM's ASID, MIPS and AVR32 EntryHi, Book E's PID). A switch changes the
  current id and flushes nothing.
- What carries the id: the data TLB's tags and the JIT's emitted compares; the translation
  cache's key (pc and id; global and fixed mappings exempt), so two processes' code at one
  address coexist; the JIT's link epoch and jump table; the ISA's own walk caches.
- `xlate_gen` splits in two: "the mappings of this id changed" and "the current id
  changed". (A third signal exists already: `xlate_pages`, "one page's mapping changed",
  which a snapshot restore reads.)
- The bus TLB and the per-page code generations are physical and need no tag.
- Invalidation by the guest drops what it names.

*Why shared translations:* 64 processors, one kernel.

*Why translations by content:* overlays and code copied into place again and again
(coprocessor programs loaded by DMA, bootloaders that decompress) are reused, not
retranslated.

**IR profiles: the ISA module's business, not the board's**

The base IR (47 opcodes, widths 1 to 64) stays. A profile is a range of extra opcodes an ISA
module declares it emits. A board never chooses one; it places a hart, and the hart's ISA
brings its profiles. A backend or pass that does not know a profile is a fit failure at
sealing (section 7), so nothing is half-supported. An ISA module that emits base ops only
never meets them.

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
  implementation. Reciprocal and square-root estimates differ between host vendors: always
  software. NaN payloads differ between host ISAs: a native op is followed by a check of
  its result, and a NaN is redone in software.
- **One shared software float core** (6.4) is the reference for F and replaces the four
  private ones over time.
- **Keep the count small** (the IR's first design goal): a lane-width field and a handful of
  generic lane ops, not an opcode per host instruction.
- **Flags lazily:** sticky exception flags are computed only when the guest can read them.

Odd widths (24-, 40- and 56-bit values) live in 64 bits with masks; the lifter's job.
Zero-overhead loops and delay slots are solved already (Xtensa, MIPS).

Built in step 7 (section 20): F only, twelve opcodes appended with a profile bit rather
than a reserved range, the environment an operand, flags accumulated per hart and folded
into the guest's status register where it is read; V deferred with a reopening rule
(20.1) and a model (20.6); departures from this section in 20.15.

**Default:** every hart of a machine alike, block-translated, caches flushed on a switch.

### 5.3 Address space

What a master reaches at an address.

**Contract: an address space per master, attributes on every access**

*Why:* TrustZone, SMM, a bus view per core, an IOMMU, PCI requester ids and unlike chips in
one machine are one problem: what an access reaches depends on who makes it and in what
state.

- A machine holds one or more **address spaces**. Regions (RAM, ROM, MMIO) are mapped into
  one or several; shared backing is one store mapped twice.
- A master (a hart, a DMA-capable device) names its address space. A hart's can change with
  its state (secure, SMM), as an index the ISA module supplies.
- An access carries attributes: the master's id, privilege, security state, and bits the
  board defines. A device may read them; most never will. Attributes travel only on the
  slow path to a device; the inline memory path does not change.
- A region declares its **address unit**: 8 bits by default; 16 or 24 for word-addressed
  DSP memory, where an address counts words.

**Bricks**

| Brick | What it is | Cost |
|---|---|---|
| **address space** (default) | regions reached through the software data TLB; today's bus | a probe per access |
| **further address spaces** | one per master or per state of a hart | a table lookup when a hart's state changes; that hart's data TLB is flushed or tagged (5.2) at the change |
| **host-mapped space** | guest RAM reserved in the host's address space; a load is a host load | page-protection changes are expensive; fights guards and dirty tracking |
| **word-addressed region** | a region whose address unit is not 8 bits | none for the others |
| **watched pages** | pages a device observes on every access (a mapper, a bus snooper) | those pages leave the inline path |

*Why host-mapped, and why it is a brick to place:* one host instruction per guest load. But
guards, redzones, the uninitialised-read check, watchpoints and dirty tracking then need
page protection, whose changes are expensive in a threaded process and per fuzz restore. For
long-running, compute-bound guests; not for fuzzing. The software TLB stays for what does
not fit it (a 64-bit guest space, regions smaller than a page, word-addressed memory).

A region shared between two machines is a brick of 5.7.

**Default:** one address space, attributes unread.

### 5.4 Clock

What time it is, and what a tick is.

**Contract: a clock is an object, and a device asks for the time of the access**

*Why:* with a clock per hart, several machines, or bus-cycle timing, "now" depends on who
asks. A device written against a global clock would have to be written again. Step 3 wrote
this contract for the instruction clock (16.2): a clock has a rate, a device asks
`uam_device_now` inside an access, timers are armed on a clock. The parent and the tree
are step 6's.

- `uam_clock`: a point in virtual time, a rate, and a parent. A hart counts on one. A
  device is attached to one (its machine's, or a node of the clock tree).
- A device asks for **the time of the current access**, not for now. Under the default that
  is the same number as today. With bus timing it is the cycle inside the instruction.
- Timers are armed on a clock. The scheduler orders events of all clocks of a machine on one
  timeline.
- **A clock tree.** A node has a parent, a multiplier and divider, and a gate. Changing a
  node rescales the pending timers below it, exactly. Firmware reprograms PLLs and gates
  clocks; without a tree a hart's rate cannot follow its PLL.

**Bricks**

| Brick | Tier | What it is | Cost |
|---|---|---|---|
| **instruction clock** (default) | A | one clock for the machine, following whichever hart runs, one tick per instruction; today | none |
| **cycle clock** | B | a clock per hart; each instruction costs what the hart's CPU model says (1 where it says nothing) | a table per CPU model; hashes differ from the default |
| **bus timing** | C | on a cycle clock: each bus access at its own cycle, stall cycles from devices, interrupts sampled at the CPU's sample point | more exits from translated code around device accesses. *As built in step 10: no exits (an offset in the bridge's flush, a due-timer test before a device access); 1.025 to 1.031 of the cycle clock on the 6502 bench, 1.001 on the Z80's (23.19)* |
| **clock tree node** | any | a derived clock: multiplier, divider, gate | a rescale when firmware changes it |

*Why a cycle clock:* DSP code is written against sample timing; timer-calibrated delay
loops, bit-banged protocols and most consoles need instructions to cost what they cost. And
the speculative runner (5.8) needs a hart's time to be its own.

- **A hart's time never depends on another hart.** Idle and spin skipping are then per
  hart.
- **The lifter gives each instruction a cost** from a table of the CPU model; where the
  cost depends on the outcome (a taken branch, a page crossing), the lifter emits the
  addition on that path.
- **The JIT adds costs where the time can be observed.** Today it increments a register per
  instruction and, at every instruction but a block's first and a continuation, branches
  to a stop stub when the deadline passes (one add and one branch, which rely on the
  increment being one), and writes the count back before every bridge to C (device
  access, fault) and at the block's end. With costs:
  the increment becomes an add of the instruction's cost, and the deadline check stays per
  instruction, because a block must stop at the instruction the deadline falls in. Expected
  about neutral, not a gain; to be measured.
- A cycle count for a modern out-of-order processor is a fiction. For those, a cycle clock
  with a cost of 1 and a declared rate is the honest brick: per-hart time without a
  pretence of accuracy.

*Why bus timing:* on older machines software depends on the state of a video or sound chip
at the exact cycle of a read or write inside an instruction, and devices stretch
instructions by wait states or by stealing the bus. Instruction-boundary timing gets those
machines visibly wrong. The design avoids a cycle-stepped executor:

- **The lifter marks each memory access with its cycle offset** inside the instruction. The
  time of an access is the instruction's start plus that offset.
- **Devices catch up lazily** (5.6): a device with `sync` is advanced to the access's time
  before it answers. Its state is then what it was at that cycle, without the device having
  been stepped while nobody looked.
- **Stall cycles** returned by an access (5.6) lengthen the instruction: wait states, a DMA
  that takes the bus.
- **Interrupts are sampled at the cycle the CPU model names** (for many old processors the
  cycle before the last), not at the instruction boundary: the lifter marks the sample
  point, and a line that changes after it is seen by the next instruction.
- RAM and ROM accesses stay on the inline path: their cycle does not matter unless a device
  watches the bus, and then the board places watched pages (5.3).

*What bus timing does not cover:* a machine where another master changes plain RAM in the
middle of an instruction and the instruction must see it at that cycle. For that, the
stepped interpreter (5.2) is the last resort: slow, exact, and the reference the offset
scheme is tested against.

**Default:** one instruction clock per machine, one root: today's `uam_sched` behind the new
names.

Built in step 6 (section 19): cycle clocks with cost tables for the five 8-bit families
and a unit-cost cycle clock for any ISA, costs in the interpreter and both JITs, per-hart
idle and spin skipping, several harts in rounds of time, and the clock tree with exact
rescale; departures from this section in 19.19. Built in step 10b (section 23): bus timing
on the 6502 (every model) and the Z80, a hart alone in its machine on its model's costs:
offsets in LD/ST `aux`, due timers fired before a device access, the model's sample point
(declared by the ISA, not marked by the lifter), declared stalls in the time limit's rule,
steals, and the stepped interpreter as the test executor offsets are checked against;
departures from this section in 23.15 and 23.19, what is open in 23.18. `docs/clock.md`
"Bus timing" is the guide.

### 5.5 Wire

A line between parts.

**Contract**

*Why:* a signal is one level into one sink, delivered at once. Shared interrupt lines, I2C,
tri-state buses and lines between machines need more.

- A wire has a kind, several drivers and several sinks where its kind allows, and resolves
  its own value.
- Inside one machine a wire is a direct call. Between two machines a wire has a latency of
  at least one tick and is delivered as a timed message (5.7).
- A wire can be disconnected: the sink is driven to the idle level first. (`uam_signal`
  does this today: connecting elsewhere lowers the old sink, and `uam_signal_disconnect`
  exists.)
- The machine knows every wire by name, so boards stop writing glue sinks by hand (a
  wired-OR computed from two levels, a line fanned out to every processor).

**Bricks**

| Brick | What it is |
|---|---|
| **level** (default) | one level into one sink, called synchronously; a `uam_signal` joined by `uam_wire` |
| **open-drain** | several drivers; low wins; pull-up |
| **wired-OR line** | several sources into one interrupt input |
| **value** | N bits: a bus of wires, an analogue sample |
| **fan-out** | one driver into several sinks, with a routing function where needed |
| **level shifter** | joins two wires of unlike kinds |

Step 3 built the contract and three of these: level, wired-OR and fan-out (16.4).

**Default:** level.

### 5.6 Device

A model with registers and behaviour. Written once against the contracts of 5.3 to 5.5 and
5.7, it works on every machine.

A device is reached through an address space, through a port, or both. A PCI function, a
drive on a storage controller and a sensor on an I2C bus are devices reached through a port
of their bus's controller; today they are separate structures outside the device
interface, which defines a device as a register file on the bus.

**Contract: a device can be brought up to a time**

*Why:* a video chip, a sound chip or a DSP's serial port changes state every few cycles.
Stepping it per cycle is slow; a timer per change is slower. The standard answer is to run
the device lazily up to the timestamp of whatever touches it.

- Optional op `sync(dev, time)`: advance internal state to `time`. The address space calls
  it before a read or write of a device that has one; the scheduler before the device's own
  events.
- Optional return from an access: **stall cycles**, added to the accessing hart's clock (a
  wait state, a DMA that steals cycles). Ignored on an instruction clock. Built as
  `uam_device_stall`; real on a cycle clock since step 6 (19.10); at the access's cycle on a
  bus-timed hart, with the most a device adds declared (`uam_device_max_stall`), and a
  DMA's cycles a steal of their own (`uam_hart_steal`) since step 10 (23.19 T5).
- A device takes the time of the access from its clock (5.4), reads access attributes if it
  cares (5.3), and sits under a reset domain (5.1).
- A device that masters the bus (DMA) names its address space and carries a master id.
- A device reaches another device through a wire or a port, not through a pointer it was
  handed, wherever either may be unplugged (5.1).
- **Host-side work.** A device may do its work on any host thread at any time (rendering on
  the host's GPU, disk and network I/O), as long as everything the guest can see comes back
  as a timed event whose time comes from the model, not from when the host finished.
  Virtual time waits for the host, never the reverse.

**Bricks:** every device model ember ships, and every one a board writes. The libraries of
section 6 are the generic ones.

**Default:** a device without `sync` is called as today.

### 5.7 Port

A typed connection between two bricks that carries a transaction: a request, and where the
type has one, a reply. A wire carries a level and has no reply; a port carries everything
else. Like a wire, it has two forms.

**Contract**

*Why:* inside a machine, parts call each other with more than a level: a hart asks its
interrupt controller for a vector, an interrupt controller sends another a message, a
function sits on a PCI bus, a drive on its controller, a floppy controller asks a DMA
controller for a transfer. Before step 3 each was a function pointer and a context a
board wired by hand. Such a connection has no name, cannot be traced, listed or unplugged,
and assumes both ends are on one thread. Step 3 made each a port (16.5); tracing a port
end and the bus with children are not built yet.

- A port has a **type** (its transactions), two ends, and a name on each brick.
- **A port type is a named struct of functions, and the set of types is open** (decided
  2026-12-07). A header declares the type: its name and the functions one end offers the
  other. Ember ships the common ones: an acknowledge that returns a small reply (x86 and
  Z80 `inta`, AVR32's autovector), a notification with no reply (the acknowledges of AVR
  and the 8051, an end-of-interrupt, a mode change, RETI), a bus with children (PCI
  functions, drives on a controller). An ISA module or a library declares its own where
  none fits (CPUID, a flash write gate). The list of *kinds* is closed (rule 3); port
  types are not kinds.
- A brick names its port ends (`inta` on a hart, `eoi` on an interrupt controller); the
  board joins two ends, which is a recorded connection (4.7). Sealing refuses two ends of
  unlike types, an end joined twice where its type allows one peer, and a required end
  left open, each as a fit refusal that names both bricks.
- **Inside a machine** a port is a direct call with a reply: one indirect call, the cost of
  the function pointer it replaces. Nothing is marshalled. The stage that brought ports
  was to show this on the bench (interrupt-heavy rows) before the hand-wired pointers went.
- A port end is addressable like a brick's line: the monitor lists a brick's ends and
  what each is joined to, and a trace can be placed on one.
- **Between machines** a port is a timed message with a declared latency, and a reply is a
  second message: today's `uam/link.h`, which already says a link serves frames, bytes,
  bus transactions and line levels.
- A port in a slot (5.1) can be unplugged.

**Why a board is a world of machines, not domains inside one executor:** ember runs several
machines on one thread in exact time today. Making that the board model leaves each
machine's executor untouched, so a board of one machine is today's by construction.

- Each loosely coupled chip is a machine: its own address spaces, its own clocks, its own
  harts. A console with a main processor and vector coprocessors that reach main memory
  only by DMA is one machine per coprocessor plus one for the main processor. A server board
  is the host processors' machine and a management controller's.
- An edge's latency is the **lookahead**. A machine may run to the earliest time a
  neighbour's message could arrive: that neighbour's clock plus the edge's latency. The
  board's wiring says who can reach whom, so a machine waits on its neighbours, not on a
  global minimum.
- Ties resolve in (time, machine name, sequence number) order.
- A snapshot stops every machine at a common virtual time and holds every machine and the
  messages in flight (exists for link worlds).

**Bricks**

| Brick | What it is | In the tree |
|---|---|---|
| **in-machine port** | a transaction between two bricks of one machine: interrupt acknowledge, a bus and its children, messages between interrupt controllers | `uam/port.h` (16.5), the bus with children excepted |
| **cross-machine port** | messages: mailboxes, DMA requests and completions, network frames; media `broadcast`, `p2p`, `arbitrated`, custom | `uam/link.h`, as it is |
| **cross-machine wire** | an interrupt or reset line with a latency (5.5) | new |
| **shared region** | memory one machine owns; another machine's access is a timed request answered by the owner at the request's time. A bulk transfer (a DMA block) is one request, not one per byte | new |

**The boundary rule.** A boundary between machines is worth having only where a latency of
at least a few thousand instructions can be declared. Cost goes with 1/lookahead: the link
figures for two busy guests are 7.4x slower at 500 us of latency, 22x at 50 us, 205x at
5 us (with a socket round trip per grant; the shape stays without it). Chips that share
memory with plain loads and stores, or a line with no latency to speak of, belong in one
machine as unlike harts (5.2). The board developer picks the boundaries.

**Default:** a board of one machine has no cross-machine port.

### 5.8 Runner

Who executes when, and on which host threads. A runner never changes what a machine
computes (rule 9); it changes how soon.

**Contract: thread rules for the core**

*Why:* some runners use several host threads. The rule that makes this safe without locks
in hot paths:

- **A machine is touched by one thread at a time.** Machines exchange only timed messages
  and published clocks.
- **Clean already** (audited): bus, scheduler, signals, the links core, state streams,
  interpreter, translation cache, devices, boards, analysis passes, the fuzz library. Each
  JIT owns its code arena, and its write protection switch is per thread. The snapshot id
  counter is atomic.
- **Moved into the machine or the thread** (2026-12-06; `tests/unit/test_threads.c` runs
  two machines on two host threads): the origin provider is per host thread; a machine's
  harts are a ring through `cpu->next_hart`, which PowerPC's `tlbie` walks; guarded heaps
  and the monitor's offered commands hang off their machine; a network backend owns its
  receive buffer; the Xtensa decoder's index is a table made at build time; the JIT's
  cached `getenv` answer is atomic; the rule parser uses `strtok_r`.
- **Shared by intent, synchronised in step 3** (16.11): the log threshold and stamp are
  atomic and a log line is written with one call; the board registry is written before
  any world is sealed; the raw terminal has one owner. `docs/threads.md` states the rules
  in one place. Still written in several calls: the per-block trace and the register
  dumps.
- **`uam_run_main` stays one per process** (its signal handler, `getopt`, static tables):
  a world is run by one runner.
- **The in-process hub delivers into a peer's node from the sender's thread** with no
  lock. The threaded runner replaces that path. *(As built in step 9: between thread
  groups only, through a queue per sender and receiver; 22.4.)*

And what a runner owns, since `uam_exec` is cut in two (5.2):

- **The host event loop.** Polling of host descriptors, idle skipping and pacing are the
  host loop's (`uam_host`), which is attached to the world and held by its runner
  (`uam_host_attach`, 16.7).
- **Its own position is machine state.** Where the turn runner stands in a round is in
  snapshots (the `smp` record) and stays there.
- A hub in another process is a runner that grants time to machines it does not execute.

**Bricks**

| Brick | What it is | Deterministic | Cost |
|---|---|---|---|
| **turn runner** (default) | one thread. A machine's harts run in instruction slices; several machines run in turn, in exact time | yes | N busy harts each get 1/N; with several machines, a grant per lookahead |
| **threaded runner** | a host thread per machine, same exact time | yes | as the turn runner, plus waiting on neighbours |
| **speculative hart runner** | placed on one machine: its harts run an epoch in parallel; conflicts are run again in order; the result is the turn runner's | yes | bookkeeping per page touched; wasted work on conflict |
| **free runner** | threads, no synchronisation | **no** | none; refused by fuzzing and snapshots |
| **schedule seed** | on any deterministic runner: slice lengths drawn from a seeded generator | yes, given the seed | none |
| **pacer** | virtual time held back to the host clock; today's `--realtime` | yes without live input: it only sleeps (23.9) | waiting |

*Why a schedule seed:* the interleaving is one fixed order by default, and a firmware race
never shows under one order. The run stays a function of (inputs, seed).

#### The turn runner

`run_smp` for one machine (`uam_machine_run`) and the world's turns for several
(`uam_world_run`), under one name: the brick of type `turn-runner` (16.7). A board of
one machine sees no change.

#### The threaded runner: grants without a round trip

*Why:* a grant through a hub's queue costs microseconds; inside a process it must cost
nanoseconds or the brick is worthless.

- The JIT checks an instruction budget in every block already. The grant *is* that budget.
- Each machine publishes its clock and its promise to stay quiet (until its next timer) in
  an atomic. A machine whose budget runs out reads its neighbours' and takes a new one, or
  waits (spin briefly, then sleep).
- The hot path gains nothing: one atomic read per lookahead.
- A machine with nothing to run sleeps; its thread costs nothing.

*What it buys:* machines that compute for long stretches between interactions run on as many
host cores as there are machines. *What it does not:* machines that interact constantly
turn back into sequential execution, and one machine is still one thread.

*(Built in step 9 with other details: a worker per thread group rather than a thread per
machine, an act published rather than a clock and a promise, turns of half the lookahead;
section 22, and 22.15 for each departure from this paragraph.)*

#### The speculative hart runner (research)

*Why:* harts that share memory with plain loads and stores have no lookahead. An owner at
time *t* cannot know that nobody reads at *t*+1, so conservative synchronisation is
lockstep.

*What is known* (a survey of the literature; section 15):

- No published emulator is parallel, shared-memory and deterministic without a log.
  Parallel emulators in production gave determinism up.
- Schemes that buffer each thread's stores and commit them in a fixed order scale best but
  change the interleaving: the result is no longer the one-thread run's (rule 9).
- Page ownership (a page has one writer or many readers; a transfer is an ordered event)
  keeps sequential consistency, but a kernel build ran slower than on one processor,
  because nearly all sharing came from the kernel [ReVirt].
- The pieces of an optimistic scheme are published and work: private copy-on-write pages
  per virtual CPU with page read and write sets, squash on conflict [Samsara, which logs
  its commit order]; commit in a fixed order with the sequential result, the first in order
  always committing [Grace, Block-STM]. A 5% conflict rate still gave 6x; 100% equals
  serial [Grace].

*The design:* optimistic epochs with ordered commit.

- **The semantics do not move.** The result is defined by the turn runner: slices of
  `--quantum` instructions per hart, in hart order, round after round (on harts with
  cycle clocks, since step 6, rounds of `--quantum` root ticks with timers as barriers,
  19.9). Nothing below may change which interleaving that is.
- **An epoch is R rounds.** R is a matter of speed only and never visible to the guest, so
  it may adapt freely: longer after an epoch that committed whole, halved after a conflict
  [Samsara]. A round of the default quantum is a few microseconds of host work, far too
  short to hand to threads, so R must reach tens of rounds before this pays.
- Every hart runs its R slices in parallel against the epoch's starting memory, on private
  copies of the pages it writes, and records the pages it reads and writes. Tracking uses
  what the bus has: with dirty tracking on, a first store to a page takes the slow path
  already; first loads are made to do the same for the epoch. The published systems paid a
  page fault or a scan of hardware bits for this. A write counts as a read of its page,
  unless private pages are merged by the bytes that changed.
- **Commit whole when nothing overlaps:** if no hart read or wrote a page another wrote,
  every interleaving gives the same result, the turn runner's included.
- **Otherwise fall back in order.** The epoch is cut to one round. Hart 0's slice commits.
  Hart *i*'s commits if it read no page an earlier hart of the round wrote; otherwise its
  slice is run again on the committed state. Hart 0 always commits, so every epoch makes
  progress, and only the harts in conflict run again.
- A conflict follows from guest state, never from host timing.
- **Atomics need nothing special.** A hart sees its own pages, so a locked
  read-modify-write is a read and a write of a page, and a reservation is checked like any
  read. (A reservation still ends with its slice, as today.)
- **The read set must be complete:** page-table walks, the pages translated code was read
  from, interrupt lines. One omission silently breaks exactness. This is where a prototype
  fails first, and what its tests must hunt.
- **An epoch ends at the next scheduled event** (a timer), as a block does at its deadline.
- A device access ends a hart's speculation: its slice continues after the earlier harts
  have committed.
- **Granularity:** tracking too coarsely cost up to 4x in one system [CoreDet]. The bus
  tracks code in 64-byte lines; the same grain is the candidate for read and write sets on
  pages that conflict often.
- Needs a cycle clock (5.4): under the instruction clock a hart's time depends on what the
  others ran.

Expected, from the published figures: compute-bound guests with little sharing scale well;
kernel-heavy guests conflict in most epochs (per-processor data, stacks and allocators on
shared pages) and run at the turn runner's speed less the wasted work. Even without
determinism, a parallel emulator reports about 25% for an operating system's boot against
7x on 8 cores for compute-bound work. So: a brick for compute-bound many-processor guests,
not a cure for a busy server. Not prototyped. **A prototype before a plan.**

#### The free runner

Threads with no synchronisation, for interactive use where repeatability does not matter.
Named non-deterministic everywhere it appears.

**Default:** the turn runner, no seed, no pacer.

### 5.9 Backend

The host side of a device: where a console's bytes, a network's frames, a disk's blocks, a
screen's pixels go to and come from.

**Contract**

*Why:* a person at a keyboard or controller, and a live network, are the only true
nondeterminism. If everything from outside enters through a backend and is stamped with a
virtual time there, recording it is cheap and replaying it is exact.

Two contracts, because a backend is one of two things:

- **A stream** (console, network, video, audio, input). Input enters a machine only through
  it, as a timed event. Output only ever leaves; nothing of it returns, so it cannot
  disturb determinism.
- **A store** (a disk image, a flash backing file). The guest reads back what it wrote, so
  a store is guest-visible state. A store brick says which it is: *volatile* (writes kept
  in memory, inside snapshots and fuzz restores) or *persistent* (writes reach the host
  file; refused by fuzzing). Both halves hold today for block devices and flash: a
  volatile overlay is saved with a snapshot, and what writes through says so to its machine
  (`uam_machine_note_write_through`), which the fuzz harness, a recorder and a replayer
  refuse.
- Input a tool injects (a fuzz input route, a named board input, a frame injected into a
  port) is a stream backend whose source is the tool, so it obeys the same rule.
- Anything read back from a host GPU depends on the host's driver: a board that feeds
  readbacks to the guest states that its determinism is per host, or renders those in
  software.

Step 3 wrote both contracts for the backends the tree has (16.10).

**Bricks**

| Brick | What it is | Deterministic |
|---|---|---|
| **file and script streams** (default) | consoles from files or scripts, no live input; today's chardev and netdev | yes |
| **volatile store** (default for stores) | a disk or flash image whose writes stay in memory | yes |
| **persistent store** | writes reach the host file | no across runs |
| **live backends** | a terminal, a socket, a host network | no, unless recorded |
| **recorder** | placed between live backends and the machine: every input is written to an input log with its virtual time; a run with the log replays exactly | the replay is |
| **video** | a frame of pixels at a virtual time; a sink keeps its digest, writes it to a file or a pipe (23.9) | output only |
| **audio** | samples at the device's rate; a sink keeps their digest, writes a WAV file or a pipe; resampling is a host player's, outside the library (23.9) | output only |
| **input** | controllers, keyboard, pointer: typed events from a scripted input file, or a program's live source | the script is; a live source through the recorder |

The recorder turns an interactive session into a repeatable run, and a crash in it into a
reproducer.

**Default:** file and script streams, volatile stores; no live input.

### 5.10 World

The table the machines stand on. One world per process run.

**Contract**

*Why:* several machines need something that is none of them: the media their ports share,
the messages in flight, the common virtual time a snapshot stops at, and the thing a runner
runs. It is `uam_world` (4.6), which owns the in-process hub, its runner (16.7) and the
backends (16.10); this document's earlier drafts called it "board", which is also the
name of the code that builds it.

- A world holds machines, the ports and wires between them, and their media.
- Sealing (4.3), snapshots, the runner and every tool act on a world.
- A machine belongs to one world for its whole life.

**Bricks**

| Brick | What it is |
|---|---|
| **world** (default) | made for a board that asks for none; holds its one machine |
| **medium** | what a cross-machine port's frames pass through: `broadcast`, `p2p`, `arbitrated`, custom; today's hub media |

**Default:** one world, one machine, nothing between.

### 5.11 Instrument

Something placed on a hart or an address space that observes or alters execution: coverage,
compare logging, the return guard, guards and watches, redzones, the guarded heap, rules,
the uninitialised-read check, pc hooks.

**Contract**

*Why a kind and not a tool:* an instrument lives inside the machine. It changes emitted
code (coverage, compare logging and the return guard are IR ops; a pc hook ends a block) or
takes pages off the inline memory path (guards, the uninitialised-read check). Several hold
state that snapshots save. Two change what the guest computes: a rule stores into registers
and memory, the guarded heap replaces the firmware's allocator. All of that is what a brick
is (4.4), and the fit table of section 7 already has to speak of them.

- An instrument is placed on a named hart or address space, and removed, at any time; the
  translations it touches are discarded, as today.
- **It says which it is: observing or altering.** One kind, with a declared flag (decided
  2026-12-07). A machine with only observing instruments computes what it computes without
  them; they are placed and removed at any time and are no part of a snapshot's brick
  list (their own state, a coverage map or a count, is saved as today). An altering one
  is part of the machine's identity: it is in the brick list (4.9), and a snapshot made
  with it is refused by a machine without it.
- The flag belongs to the instrument as placed. A type that always alters (the guarded
  heap) or never does (coverage, compare logging, the return guard, guards and watches)
  says so once; a type that depends on its contents or its state answers per instance: a
  rule set alters if any of its rules stores into the guest, the uninitialised-read check
  while it is armed (16.8). Stopping a run is not altering.
- **Several can share a place.** Done for the bus's device and DMA observers, the hart's
  observer, the exception hook and the interrupt hook, and since step 3 for the guard
  observer, the chardev and netdev taps, the host loop's tick and the machine's reset
  hook: each is a list of subscribers, added and removed by id (`uam_subs`), called in the
  order added, with a written rule for combining verdicts. Still one owner: a link node's
  tap (`uam_link_node_set_tap`).
- A new instrument is off until placed (rule 12).

**Bricks:** the ones named above, each an instrument since step 3 (16.8).

**Default:** none placed.

---

## 6. Libraries: generic work done once

A library is made of bricks or helps to write one. A board links what it uses. Each exists
so that a board author never writes it again, and each follows rule 11 (mechanism and
generic parts, no real product).

### 6.1 Register tables

A device declares its registers as data: offset, width, fields, access kind (read-only,
write-one-to-clear, write-once, reserved), reset value, and callbacks where behaviour is
needed. From the table come for nothing: access-size and byte-order handling, save and
restore, reset, the monitor's `describe`, MMIO traces with field names, and a side-effect
free `peek`. *Why first among the libraries:* it is where device authors spend their time
and where their bugs are. It also pays most of what a device owes under 4.4.

Built in step 4 as `uam/regs.h` (17.2 to 17.16; departures from this paragraph in 17.25).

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
| CAN | a controller on the `arbitrated` port medium, which exists |
| MDIO | a generic PHY |
| PCI | exists; add hot-plug |

### 6.3 Storage media

Raw NAND with spare area, bad blocks and ECC hooks; eMMC with its partitions; on top of
`blockdev.h`.

### 6.4 Software float

One core for binary32/64, the 80-bit format (from `x86_f80.c`), and the oddities ISAs need
as parameters (default NaN, flush to zero, tininess detection, no-denormal single
precision). The reference for the F profile and the replacement for the per-ISA copies.
The PowerPC helpers' vector file (`tests/unit/ppc_fpu_golden.txt`) is a ready test for
that ISA's parameters.

Built in step 4 as `uam/fp.h` (17.17 to 17.22; departures from this paragraph in 17.25);
`x86_f80.c` is gone. Since step 7 each F op is defined as a call of it (20.7): the F
profile has no semantics of its own.

### 6.5 Device bases

- An interrupt-controller base (sources, enables, priorities, a pending set, routing to
  harts).
- A timer base on the clock tree (prescaler, compare, reload).

### 6.6 Scaffolding for ISA modules

A generic software TLB and page-walk helper (entries, sizes, address-space ids, permission
checks) for an ISA module to instantiate.

A judgement on 6.5 and 6.6: the existing implementations were not compared for overlap. Do
that before designing these.

---

## 7. Fit

Not every pair of bricks fits. Each brick carries its rules; sealing checks them all and
refuses with the two bricks and the reason. The rules known now:

| Brick | Needs | Refuses |
|---|---|---|
| cycle clock (19.3) | every hart of its machine on a cycle clock, one hart per cycle clock | a clock faster than the root; a closed gate above a hart's clock; a parent of another machine or a cycle of parents |
| speculative hart runner | a cycle clock on its machine | |
| bus timing | a cycle clock; an ISA module that marks access offsets | a host-mapped space on pages a device watches. *As built (23.19 T1): needs a cycle clock with the model's costs (not unit cost), an ISA with `bus_timing`, a machine of one hart* |
| stepped interpreter | a cycle clock | the region tier on the same hart. *As built (23.19 T4): needs a bus-timed hart and a table of its ISA; refused by every tool (`uam_world_require`) and with the JIT* |
| region tier | a block-translated hart | |
| host-mapped space | regions of whole pages with an 8-bit address unit | guards, redzones and the uninitialised-read check on that space; fuzzing |
| kept caches | an ISA module that keeps (`isa->keeps_scopes`): x86-64, classic PowerPC, MIPS | |
| tagged caches | an ISA module that supplies an address-space id | |
| shared translations | harts of one ISA and one model | |
| a hart whose ISA emits a profile | passes that know the profile (both JITs and the interpreter know F, 20.2) | |
| free runner | | fuzzing; snapshots |
| pacer | | nothing: it only sleeps, and a run without live input paced in real time is the run paced virtually (23.9, 23.16 decision 11) |
| live backend | | fuzzing (a recorder does not lift it: logs as fuzz seeds are 23.17's); the threaded runner, unless a replayer replays it (23.8) |
| recorder | at most one recorder or replayer in its world | the threaded runner (23.16 decision 9); in `uam-run`, fuzzing |
| replayer | at most one recorder or replayer in its world; a world that matches its log (23.8) | in `uam-run`, fuzzing (a fuzz input leaves the log's run) |
| cross-machine wire, port, shared region | a latency of at least one tick | |
| a brick plugged after sealing | a slot of its kind, declared before sealing | being reached by pointer |
| parked hart | to be placed before sealing | |
| persistent store | | fuzzing; a recorder, a replayer (25.9) |
| an altering instrument | to be present when a snapshot made with it is restored | |
| an instrument that watches pages | | a host-mapped space on those pages |

The fuzz harness and the snapshot code are checked the same way: they state what they need
of a machine (determinism, a turn or threaded runner), and a machine that does not fit is
refused before it runs.

Fuzzing uses the turn runner on whatever the board built (rule 9 makes that the same
machine). Parallel fuzzing stays what it is: independent workers.

---

## 8. Tools and tests

### 8.1 Tools

Addressing by machine, hart and address space (5.1) reaches: `uam-run`'s options, the
monitor, the gdb stub, rules, guards, watches, traces, history, coverage (a map per machine
or one for the board, chosen by the fuzzer), and the fuzz harness:

- fuzzing a board of several machines restores every machine together by default;
- later, one machine under test with the others' messages replayed from the baseline run,
  where the others do not depend on the input.

(Built in step 8, 21.8: one machine under test with the others live beside it, the machines
a run reached restored before each input, the machine under test's coverage map only;
replay waits for its reopening rule.)

The monitor lists a world's bricks and each one's fit rules, so "what is this board made
of" has one answer.

Tools and instruments are apart: a tool (monitor, gdb stub, traces, history, snapshots, the
fuzz harness and its campaign) acts on a world from outside and is no part of it; an
instrument (5.11) is placed inside. A tool gets its effect by placing instruments.

### 8.2 The determinism tester

Runs one workload under each runner the board fits, with host scheduling randomised (yields,
delays, affinities), and compares state hashes with the turn runner's at common virtual
times. Proves that no host timing leaks into a guest. In `meson test`.

### 8.3 Keeping the matrix small

Bricks multiply tests: ISAs x backends x bricks x hosts. Rules:

- few bricks per kind, and no brick without a board in `tests/` that holds it;
- each brick is tested against the default on the same workload (same guest-visible result
  where the brick does not change timing; a recorded hash where it does);
- the defaults' hashes and bench figures are checked on every change (rule 1);
- every fit rule has a test that the refusal fires and names both bricks;
- cycle tables are tested against a source of truth per CPU model (the manual's counts, a
  test ROM where one exists), and bus-timing offsets against the stepped interpreter (as
  built: `test_bus_6502`, `test_bus_z80`, 23.19 T4 and T6).

---

## 9. Scale

A server guest means hundreds of gigabytes of RAM and hundreds of processors. Sized for
firmware today:

- **Per-page metadata** (generation, code flag, code lines, dirty bit: about 13 bytes a
  page, allocated up front per region). Allocate lazily, per touched range.
- **Snapshots** copy dirty pages; a baseline of a huge RAM must stay sparse (RAM is mapped
  without reserve already).
- **Translation caches** per processor: shared translations (5.2).
- **Lists walked per round** (every processor, every timer): check for linear work per
  slice as processor counts grow.
- **Idle processors must cost nothing.** Parked application processors are most of a
  server's firmware life; per-hart idle and spin skipping on a cycle clock (5.4) matter
  more there than threads.

---

## 10. How machines are built from it

Not targets; checks that the kinds are enough. Each row lists only what the board places
beyond the defaults.

| Machine | Bricks placed |
|---|---|
| Microcontroller firmware | none: today, unchanged |
| Router running an OS | kept caches (tagged if 18.1's condition is met); peripheral buses, MDIO, NAND |
| SoC with unlike cores sharing RAM | unlike harts; an address space per core; clock tree and reset domains; cycle clock |
| DSP board | cycle clock; word-addressed regions; an ISA with the Q profile; devices with `sync` |
| 8-bit / 16-bit console | cycle clock with bus timing; devices with `sync`; video, audio, input; recorder |
| Console with a main processor and DMA-coupled vector coprocessors | a machine per processor; ports and shared regions; threaded runner; cycle clocks (cost 1); translations by content; ISAs with V and F; region tier; a device doing host-side rendering |
| Server board, firmware phase | further address spaces (SMM) |
| Server board, OS with every core busy | kept or tagged caches; shared translations; cycle clock (cost 1); the speculative hart runner if it proves out |
| Host processors plus a management controller | two machines; ports and cross-machine wires; threaded runner |

---

## 11. Limits, stated plainly

- **Shared memory, exactness and parallel speed cannot all be had.** A machine whose
  harts share memory with plain loads and stores is exact on one thread. The speculative
  hart runner may recover some speed for some workloads; it is unproven. A busy
  many-processor guest is slow, and this design does not change that by declaration.
- **One machine is one thread** under every proven runner. The machine that does most of
  the work bounds the board.
- **A generic translator has a ceiling.** Real time for a machine with many fast cores needs
  the region tier and still may not be reached.
- **Bricks do not all fit.** The model promises that a misfit is refused with a reason, not
  that every combination works.
- **The framework is the small part of a big machine.** A console's operating-system layers
  and GPU, a server's memory training, management engine and chipset are the board's, and
  undocumented hardware is research no framework removes.
- **Tier D is out of scope.**
- **Cross-version determinism is not promised.**
- **A host GPU's readbacks are per host.**
- **The test matrix is the standing cost** of every brick added.

---

## 12. Order of work

Each step leaves a board of default bricks byte-identical and is useful alone.

1. **The default hart's cache fixes** (5.2): a data TLB per privilege level, single-page
   invalidation, mode changes that keep the mappings; measured one by one on an
   operating-system guest. **Done** (2026-12-06), with the latent faults this document
   listed: region adds, the code-write hook, `run_smp`'s `switch_in`, signal reconnects,
   stores in snapshots, instruments sharing a place, the process-global state of 5.8.
2. **The model** (section 4): a world holds machines, machines hold named bricks; two-pass
   construction; sealing with default fill, the fit check and the brick list in snapshots.
   With today's bricks only, so nothing a guest sees changes. **Done** (2026-12-08), as
   4.5 to 4.10 describe it.
3. **Contracts, one kind at a time,** default bricks only: clocks as objects and time of
   access (5.4); address spaces and attributes (5.3); wires (5.5); device `sync` and stall
   cycles (5.6); in-machine ports in place of hand-wired function pointers (5.7); `uam_exec`
   cut into translator and runner, and unlike harts (5.2); instruments as placed bricks
   with shared places (5.11); the two backend contracts (5.9); names in the tools and reset
   domains (5.1); the thread rules (5.8). Everything after stands on this. **Done**
   (2026-12-10), as section 16 describes it.
4. **Register tables** (6.1) and the **software float core** (6.4). Independent of the
   rest; can run beside steps 1 to 3. **Done** (2026-12-13), as section 17 describes it.
5. **Kept caches, several translations per pc, the refill path** (5.2), shrunk after a
   sizing study: entries kept across an address-space switch where the ISA proves them
   unchanged (x86-64, classic PowerPC and MIPS, opt-in), several translations per pc, and
   the refill path (MIPS first). Full tagging is deferred until a board runs a busy
   multi-process operating system (18.1). **Done** (2026-12-15), as section 18 describes
   it.
6. **Cycle clock** (5.4): a clock per hart, cost tables, costs in both JITs, per-hart idle
   and spin skipping; the clock tree. Needed by steps 10 and 13; steps 8 and 9 do not wait
   for it. **Done** (2026-12-17), as section 19 describes it: cost tables for the five
   8-bit families, a unit-cost cycle clock for any ISA, several harts in rounds of time,
   clock nodes changed at run time; what is open is in 19.22.
7. **V and F profiles** (5.2), interpreter and both JITs. Independent of threading.
   **Done** (2026-12-19) for F, as section 20 describes it: x86 SSE, MIPS CP1, PowerPC and
   Xtensa on F ops, host instructions on the x86-64 JIT only; V deferred (20.1, 20.6);
   what is open is in 20.17.
8. **Boards of several machines** (5.7): shared regions and cross-machine wires under the
   turn runner; the tools on several machines; fuzzing such a board. **Done**
   (2026-12-20), as section 21 describes it: time between the machines of one process
   kept by the world's runner, cross wires, remote windows onto RAM and ROM, world
   snapshots (format 5), `uam-run`, host input, the monitor and gdb on a world, the fuzz
   harness on one machine of a world; what is open is in 21.17.
9. **Threaded runner** (5.8): atomic grants, the determinism tester. **Done**
   (2026-12-21), as section 22 describes it: workers over thread groups of machines, grants
   from published acts, crossing events through queues, windows' readers and owners on one
   thread, the determinism tester (short mode in `meson test`, long mode in its own suite),
   `uam-run --threads`; harts of one machine stay on one thread (step 13); what is open is
   in 22.17.
10. **Bus timing** (5.4) with the stepped interpreter as its reference; video, audio, input
    and the recorder (5.9). Specified in section 23. 10a (the backends) **done**
    (2026-12-22): the recorder and the replayer (`--record`, `--replay`), the video, audio
    and input stream classes with their sinks and the scripted input file (`--audio`,
    `--input`), `docs/record.md`; the VGA presenter and `--video` landed after the turn cuts
    (2026-12-23, passive timers, ABI 80); what is open is in 23.18. 10b (bus timing)
    **done** (2026-12-24, ABI 84, stages T1 to T7): offsets in the IR and both executors,
    due timers before a device access, the sample point, declared stalls and steals, the
    6502's and the Z80's schedules, the stepped interpreter with a bus-cycle table per ISA
    and the differential tests, `docs/clock.md` "Bus timing"; what is open is in 23.18.
11. **Slots and hot-plug** (5.1) with region add and remove, safe across snapshots and
    replays; then the **peripheral buses and storage** (6.2 to 6.6): I2C, SPI, a
    block-storage base, each with a generic test device; other device bases as boards ask.
    The next step, specified in section 25 (2026-12-28: slots, I2C, SPI, a media base,
    recording at the link node; stages S0 to S8); before it came a clean-up stage (12.1).
    This step also designs the log
    entries for link ports on a hub outside the process (record log format 4), which
    `--record` and `--replay` refuse until then (23.18): a message of a device's own port,
    which is in no log today, and on a hub that keeps time (exact or loose) the two things
    a stream's entries do not hold: the idle round each delivery adds while the guest
    sleeps, and a message under way at a cut, which stands in the link node's queue in the
    machine's saved state.
12. **Shared translations, translations by content, host-mapped spaces** (5.2, 5.3); scale
    (section 9). **Q profile and word-addressed regions** with the first DSP ISA. Deferred
    until a real need (the owner, 2026-12-26), as are steps 13 and 14.
13. **A prototype of the speculative hart runner,** then a decision. Deferred.
14. **Region tier** (5.2). Deferred.
15. **High-level emulation (HLE)** beside low-level emulation (LLE) (section 24): the
    service brick, the user-mode hart, thread contexts made at run time, and the rules that keep a service
    repeatable. Asked for by the owner on 2026-12-26; a study stage first. Independent of
    steps 12 to 14, though its user-mode hart shares step 12's host-mapped spaces.

New ISAs (3.2) are separate pieces of work that can start now that step 3 is done.

### 12.1 The clean-up stage between steps 10 and 11

Before step 11 the open lists were gone through and what could be settled was, in nine
stages (2026-12-26 and 2026-12-27, after `6651b80`). ABI 88 to 94; the snapshot format
(6) and the record log format (3) are unchanged.

| Stage | What it closed | ABI |
|---|---|---|
| 1. Host memory | region names are copied, not kept by pointer (`50c691b`); the mutator with an empty parent (`c633f2c`) | 88 |
| 2. The instruction limit | `-n` holds on several harts (`b68c979`); gdb's detach after a spent budget stops (`43bca5f`) | 88 |
| 3. Restore, x86 | a restore tells the board IA32_APIC_BASE and the SMM state again (`uam_isa.restored`, `35cb0f5`); an `ahead-` row for every row of the cut suite (`9172216`) | 89 |
| 4. Restore, the rest | Book E's timer stamps (`b29ba5a`); region places saved, put back first (`981a7dc`) and in the digest (`e08116a`); a world's machines matched by name (`927bc35`), its hub's held messages saved (`91261c9`), changes from outside a run marked (`uam_machine_note_changed`, `daa084c`); remote windows held to RAM and ROM after sealing, a reader's reset in a catch-up refused (`577fe74`) | 91 |
| 5. What a guest sees | ARM RFE in System mode (`bcd1ae6`) and the inner-shareable TLB operations (`b15e2a1`); RISC-V's unimplemented counters (`96493cb`) and the address of a split access's fault (`7ffbf6e`); x86's STI shadow (`28ebd1d`), FBLD and FBSTP (`deb3275`), LDMXCSR's #GP (`c39a306`), the APIC base at reset (`f2ae8e9`) and the xAPIC window in x2APIC mode (`7709850`); a MIPS DSP wrap (`829fbc3`) | 92 |
| 6. The model's edges | outside register writes recompute the keys (`uam_isa.regs_written`, `638657b`); devices destroyed while their ends are whole (`a790b51`); a world freed before its host loop (`8ca32c4`); `-d` on a world shows cycles (`2751b79`); `UAM_NEED_ONE_MACHINE` gone (`fd00f58`) | 94 |
| 7. Builds and tests | release and clang builds clean, sanitizer builds, random draws in a fixed order, new rows named by the identity gate, a skills test run that cannot stop silently (`4d7a2bf` to `65e5092`) | 94 |
| 8. Repeatability | a threaded run that ended early (`4cf1281`), arrivals at their tick however a run is cut (`26af005`, `59e8027`), traffic within a world left out of a log (`967c3c8`), SYNCI (`6441b70`); tester worlds for steals and bus timing, images for kept harts | 94 |
| 9. The recorder and the lists | `--record` and `--replay` refuse a link port they cannot replay (`e710765`); stale comments; this section and the open lists | 94 |

**What a restore missed** (stages 3 and 4), found by `test_cut --ahead` (a snapshot
restored into a machine that has run past it, as a fuzz harness restores):

- **x86's APIC page** (`35cb0f5`, ABI 89). On `x86-selftest` a restore after the run passed the
  IA32_APIC_BASE write left the local APIC's register page where x2APIC mode had put it
  (off): the page's place and decode are bus state, in no snapshot, and only a WRMSR told
  the board (`boards/x86_64_ref.c`, `apic_base_write`). The guest failed (status 62) on
  both backends, and in a fuzz run every input after the first was a false crash. A new
  optional ISA op, `restored` (isa.h), runs after every record is read: x86 tells the
  "msr" space IA32_APIC_BASE and the "smm" port its SMM state again where the restore
  changed them. Every row of the cut suite now has an `ahead-` row (and `aheadu-` on a
  unit clock).
- **Book E's timer stamps** (`b29ba5a`, the owner's decision of 2026-12-26). On
  `ppc-selftest-booke` with the JIT the restored run ended with another state digest: the
  time base the Book E timers were last looked at (`bk.fit_tb`, `bk.wdt_tb`, saved) was
  moved by `timers_sync`, which `ppc_booke_irq_take` and `ppc_booke_irq_wakeup` called at
  every poll of the run loop, as often as the route came back between blocks; the links
  made in the stretch run ahead chained the restored run to its end without coming back.
  Nothing the guest reads differed (TSR, DEC, the console, `-d`). The two polls no longer
  sync, as the classic model's poll does not: every timer that can interrupt (or reset)
  has a clock event armed at its rise (`timers_arm`), whose firing syncs, and enabling one
  (TCR, MSR[EE] or [CE]) syncs; a sync over several rises sets what one per rise would
  (FIS, the watchdog's ENW, WIS and its reset edge, DEC's reload). Every interrupt and
  exception is taken at the instruction it was before (`-t exc`, `-d` and the console
  equal on both backends and clocks; `test_ppc`'s watchdog, FIT and DEC checks). The
  `ahead-` and `aheadu-` Book E rows run (`test_cut --ahead --seed 0..15` all pass).
- **The regions' places** (`981a7dc`, ABI 90). The generic hole behind the x86 one: a
  region's place and enable bit (`uam_space_region_move`, `_enable`) were bus state no
  snapshot held, so a restore left wherever the later run put them every region whose
  device does not place it again from its restored registers. Callers in the tree: PCI's
  BARs (`decode_bar`, placed again by `bus_restore` through `update_all`), x86_64-ref's
  APIC page (`apic_base_write`, told again by `x86_restored`), and the tests'. Other
  run-time bus changes were held already: a ROMD region's mode (its region record), an
  instrument's MMIO region (the brick list's altering instruments); aliases and remote
  windows change only through the same two calls. Now each bus notes, after sealing, the
  regions whose place or enable bit changes (`uam_bus_seal_places` at the end of
  `uam_world_seal`, after the first reset), and a snapshot holds the place of each one
  away from its sealed place in a record `places`, written last and only then, so a
  machine whose regions are where sealing left them saves the bytes it saved; format 6
  kept, as `ae63761` kept it for `backend/NAME`. The record was left out of the state
  digest at first; the owner put it in on 2026-12-27 (clean-up stage 4b, `e08116a`): two
  states that differ only in where a region sits or whether it is enabled digest
  otherwise. The digest holds the record decoded, in its own order (the spaces in the
  order placed, each one's regions in decode order), not the order the regions were moved
  in; a machine whose regions are where sealing left them digests as before. Accepted
  cost: `x86-selftest`'s digest line changed once (its APIC page is off at the end, in
  x2APIC mode). A restore puts every region back first (the snapshot's place, or the
  sealed one), before memory and every record: a restore op that places regions again
  finds them so, one that does not is right. A machine whose regions never changed pays a
  load and compare per space a restore (each bus's count of changed regions); the regions
  a snapshot's places name are resolved once per snapshot and kept with the device table.
  The bookkeeping sits in padding (the bus's count, the region's flags and the index of
  its sealed base, whose array the machine holds last), so no member of the bus or the
  machine moves and a region keeps its 152 bytes: a first cut that grew it by 16 bytes
  cost the rv32 fuzz target 1 % (`fz` median 0.990 against `1a3c6ce`, 0.989 against
  `9172216`), the padded one reads 0.999. A backed region's base in the region records may
  be its moved one. `x86_restored` is kept: it is what places the APIC page for a snapshot
  taken before the record (TODO.md), and SMM's port has no region. Tests: `test_snapshot`
  `test_places`; rv32-test `-o window=1` with `windowtest.c` (a device that does not place
  its two windows again): the run, `rv32-window-snapshot`, `cut-`, `ahead-`, `cutu-`,
  `aheadu-rv32-window`, `restore-repeat-window` (suite `places`).

**The identity gate since.** `tools/identity.sh code 3cb9d5c` is identical (176 files);
`base 3cb9d5c` differs in 28 "state digest" lines of 14 files and nothing else, the
interpreter's and the JIT's of seven rows, each accepted once: the five `*-unit` rows of
several harts since step 10a (the rounds record holds `fire_floor`, `7768a8f`),
`ppc-selftest-booke` (Book E's stamps, above), and `x86-selftest`, whose APIC page is off at
the end, in x2APIC mode, and whose place is in the digest now.

**Found by the stage and left** (each read in the code; none was fixed):

- FXSAVE's MXCSR_MASK is 0xFFBF although DAZ is implemented (17.27).
- The fault address of an access the bus splits names the part that faulted on RISC-V only
  (`uam_bus_fault_part`); the other ISAs report the access's own address.
- Xtensa has no `regs_written`: a tool's or a board's raw write of LEND or LCOUNT through
  the register table leaves the loop end in effect (LENDA) as it was (gdb's view of the
  same registers recomputes it).
- x86's debugger view writes RFLAGS.VM through to the privilege key; no test does it.
- A world restored while a machine rests past its last limit (22.17), and a board's own
  host code that arms a timer between runs (21.17).
- PowerPC's `fsel` and `mffs` with an FPSCR written unsummarised from outside, and MXCSR's
  bit of the code key, which nothing visible depends on (20.17).

---

## 13. Later

Left out on purpose until the bricks exist:

- **Kits.** Named starting points (a microcontroller, an SoC running an operating system,
  several machines on a backplane, a cycle-timed machine), each a documented set of bricks
  in a template board. Guidance for someone who does not yet know what their machine needs;
  never an interface, and never a second way to choose.
- **Layered libraries.** Splitting `libuam` into a core, a machine layer and a world layer
  that link separately. Unused bricks cost nothing at link time already, so this is
  packaging.

---

## 14. Open questions

- (Answered 2026-12-07, and written where they belong: in-machine ports are typed, the
  set of types open, 5.7; instruments are one kind with a declared flag, 5.11; byte order
  is fixed or switchable as the ISA module declares, 5.2.)
- (Answered 2026-12-08: the port types ember ships are in 16.5, from a full inventory;
  gdb serves unlike harts with a stub per ISA, 16.7; step 3 ships the wired-OR and
  fan-out wires, 16.4.)
- (Answered 2026-12-19 for step 8's scope, 21.15's decision 2: shared regions between
  machines are remote windows answered by the owner brought up to the access's time, which
  on the turn runner never has to run ahead of a reader, 21.4. Versioned pages, or timed
  requests and replies, are left to step 9, whose threaded runner can measure them.
  Answered 2026-12-20 by step 9, 22.5: a window's reader and owner share a thread group;
  neither is built.)
- (Answered 2026-12-17 by the study of section 20: the V profile's model is in 20.6, and
  is built when its reopening rule of 20.1 holds; which host instructions are exact for
  which guest float rule sets is in 20.4, held on x86-64 by `test_fp_host` and not yet
  measured on AArch64. The x87 is never native; a non-IEEE mode is not modelled.)
- (Answered 2026-12-13 by the sizing study of 18.1: a perfect tag would save 9 to 12 % of
  the run at the tree's switch rate, 42 to 49 % at 12 to 18 switches per M guest
  instructions and 82 to 88 % at 95 to 247, where user data does not collide, and costs
  about 1 % on every default board's inline probe; much of what a realistic layout can
  reach needs a proof that an entry is unchanged, not a tag. Step 5 built that (the kept
  brick: x86-64 h4 0.68 and PowerPC h4 0.77 of a flushed hart's time, 18.6), and tagging
  waits for 18.1's condition.)
- Does the number of data-TLB sets stay a build-time constant, or become what a hart
  allocates for the classes its ISA has? (Step 5 left it: four sets; a kept hart adds
  41 KiB beside them, a scope byte and list links per entry, 18.2.3.)
- (Answered in general terms 2026-12-22 by the study of section 23, 23.6: one processor
  with devices that `sync`, timers fired before device accesses, the model's sample point,
  stalls and steals is covered by offsets, and the stepped interpreter is the test executor
  they are checked against; only two processors sharing plain RAM with a write seen inside
  the other's instruction need a per-cycle executor, which no public processor document
  says software relies on, and which waits for such a board, 23.17.)
- (Answered 2026-12-19 for step 8's scope, 21.15's decision 3: the fuzz harness restores
  every machine of a board of several and runs one machine under test, 21.8; one machine
  with the others' messages replayed is reopened by 21.8's rule.)
- Speculative hart runner: is the read set complete (page-table walks, code pages,
  interrupt state), and how is that tested? Page or line granularity? What does a
  kernel-heavy guest lose?

---

## 15. Sources

### The list of kinds, and sealing (sections 4, 5.1)

Two audits of the tree (every public header and four reference boards against the kinds;
what emitted code and executor state hold) and a survey of how other simulation frameworks
divide their parts and when they fix their configuration. The survey was read for which
ideas recur, not for anything to adopt; where a point came from a secondary source it is
not relied on above.

- SystemC and TLM-2.0: modules, typed ports and sockets, an elaboration phase after which
  the hierarchy is fixed, and a call that invalidates a cached direct-memory pointer.
- Simics (documentation at intel.github.io/simics): objects with typed interfaces;
  connectors declared hot-pluggable or not; machines grouped into cells that meet only over
  links whose latency cannot change once set; instrumentation as its own kind of object,
  attached and removed while running.
- gem5 (gem5.org documentation): typed port pairs, clock and power domains, probe points
  and listeners, a single instantiation step, an event queue per thread.
- MAME (docs.mamedev.org): a device tree fixed when configuration completes; slots read at
  configuration time, so that changing a card needs a hard reset; address-space changes
  announced to whoever cached an accessor; taps for observing accesses.
- Renode (renode.readthedocs.io): peripherals registered on any parent bus; hubs and
  switches outside any machine; time granted in quanta from one source.
- SST (sst-simulator.org): links whose minimum latency is the lookahead of a parallel run.

What recurred in two or more and was missing here: a typed connection between components
(now the port's in-machine form), declared pluggability (the slot), and an observer that is
not a device (the instrument).

### The speculative hart runner (5.8)

Figures quoted above are the papers' own, on their workloads; none was reproduced here.

- [Grace] Berger, Yang, Liu, Novark. *Grace: Safe Multithreaded Programming for C/C++.*
  OOPSLA 2009. Page read/write sets, commit in program order, rollback on conflict.
- [Samsara] Ren et al. *Samsara: Efficient Deterministic Replay in Multiprocessor
  Environments with Hardware Virtualization Extensions.* USENIX ATC 2016. Chunks on
  copy-on-write pages, page sets, squash and re-execute, adaptive chunk size; overhead 2.3x
  to 6.1x against native.
- [Block-STM] Gelashvili et al. *Block-STM: Scaling Blockchain Execution by Turning Ordering
  Curse to a Performance Blessing.* 2022. Optimistic execution whose outcome equals a preset
  sequential order.
- [ReVirt] Dunlap, Lucchetti, Fetterman, Chen. *Execution Replay of Multiprocessor Virtual
  Machines.* VEE 2008. Page ownership; kernel-heavy work slower than one processor.
- [CoreDet] Bergan et al. *CoreDet: A Compiler and Runtime System for Deterministic
  Multithreaded Execution.* ASPLOS 2010. Ownership tables and store buffers; 1.1x to 11x;
  the cost of coarse granularity.
- Devietti et al. *DMP: Deterministic Shared Memory Multiprocessing.* ASPLOS 2009.
- Liu, Curtsinger, Berger. *Dthreads: Efficient Deterministic Multithreading.* SOSP 2011.
  Private pages committed at synchronisation points; not the sequential interleaving.
- Lee et al. *Respec.* ASPLOS 2010; Veeraraghavan et al. *DoublePlay.* ASPLOS 2011.
  Speculative epochs with rollback; repeated rollbacks and how they were ended.

---

## 16. Step 3: the contracts as interfaces

Section 5 says what each contract is and why. This section says what is written for
step 3 of section 12, as 4.5 to 4.10 did for step 2. It was written on 2026-12-08 from
five inventories of the tree at `5f11775` (every way a device takes the time; everything
that assumes one address space; every hand-wired callback and glue sink; `uam_exec` field
by field and every place that leans on the first hart; every instrument, backend and tool
option), and it replaces section 5 wherever the two differ. Each such place is named.

Step 3 landed between 2026-12-08 and 2026-12-10 (16.12). The subsections are kept as the
record of what was specified, made true to the tree: where the tree departs from the
text (a name, a signature, a rule, something not built or built beyond it), the text says
what the tree has. "Before step 3" describes the tree at `5f11775`.

### 16.1 What step 3 covers

Every kind gets its contract and, where it lacked one, the common base. The bricks behind
the contracts are the ones the tree has: a guest sees nothing change (rule 1), and the
state stream of a machine of default bricks stays byte for byte what it is, so the
identity gate of 4.10 holds through every stage. Where a stage moves what the gate
compares on purpose, 16.12 says which rows and why.

What step 3 adds beyond contracts is only what the contracts need to be exercised and
what replaced code boards wrote by hand:

- a second address space in a machine, and harts of unlike ISAs (the contract of 5.2 and
  5.3 is exactly that these can be placed);
- the wired-OR and fan-out wires, which replaced the eleven glue sinks in the tree
  (decided 2026-12-08);
- reset domains.

Built beyond that, because the contracts needed it to be used and observed: a tool's view
of the wires (line observers, an input a tool holds high, 16.4); the machine's reset and
stop requests as bricks with ends (16.5); a resolver for the names tools take
(`uam/name.h`, 16.9); a stream's input observers (16.10).

What step 3 does **not** build, each left to the step of section 12 that owns it: a
cycle clock, bus timing and the clock tree (steps 6 and 10); an address space chosen by a
hart's state, host-mapped spaces and word-addressed regions (below, 16.3, and step 12);
open-drain, value and level-shifter wires (with the first board that needs one);
cross-machine wires, shared regions, the tools on several machines and fuzzing them
(step 8); a bus with children as a port type, slots and unplugging (step 11); the
threaded runner (step 9); the recorder, video, audio and input (step 10); tagged caches
(step 5, which built kept caches instead and deferred tagging, 18.1).

Three rules hold in every stage, beside those of section 1:

- **Nothing on a hot path moves.** The JIT's emitted code, the interpreter's per-op loop,
  the inline memory path and the run loop's per-block work gain no instruction and no
  indirection. Every new mechanism of this section sits on a slow path: a device access,
  an interrupt delivery, a helper for a system instruction, sealing.
- **No signature of a device's `read` and `write` changes.** What an access carries
  beyond address, size and value (who made it, in what state, at what time, and what it
  cost) is asked for by the device that cares, through the functions of 16.2, 16.3 and
  16.6. The many devices that never care are not touched.
- **Record names in the state stream stay** (`cpu`, `isa`, `sched`, `exec`, `smp`,
  `dev/<name>`, `state/<name>` and the multiprocessor ones), and their bytes with them. A
  struct that is cut in two writes the record it wrote whole. Renaming waits for a step
  that changes state. (Step 3 added records only where a machine holds what is new:
  `backend/NAME` for a stream with input queued, `state/reset-domain/NAME` for a reset
  domain.)

### 16.2 Clocks

*Contract (5.4): a clock is an object with a rate; a device asks its own clock, and asks
for the time of the access.*

Before step 3: `uam_clock` was a handle on the machine's one scheduler; a device took it
in its seal op (`uam_device_clock`); nine devices used it. Boards passed a tick rate to
five device create functions by hand and another to their links, ISA modules reached the
scheduler through `cpu->sched` (73 uses), and nothing but the machine's clock could be
made. The last stayed so until step 6 (clock nodes and cycle clocks, 19.3).

```c
/* A clock's rate: ticks per emulated second. A parameter, set before sealing; the
 * machine's clock has 100 M unless the board says otherwise. */
uam_status uam_clock_set_hz(uam_clock *c, uint64_t hz);
uint64_t   uam_clock_hz(const uam_clock *c);

/* Conversions between a clock's ticks and a device's own rate (uam/dev/clock.h, static
 * inline): the clock in place of the tick rate a board used to pass. */
uint64_t   uam_clock_cycles(const uam_clock *c, uint64_t ticks, uint64_t dev_hz);
uint64_t   uam_clock_ticks(const uam_clock *c, uint64_t cycles, uint64_t dev_hz);  /* ceiling */

/* The time a device acts at: inside one of its access ops, the time of that access;
 * anywhere else, its clock's now. */
uint64_t   uam_device_now(const uam_device *dev);

/* The clock a hart counts on. */
uam_clock *uam_hart_clock(const uam_hart *h);
```

- **The rate belongs to the clock.** The `tick_hz` parameter leaves every device create
  function, and `uam_machine_set_link_tick_hz` went: a device and a link node read the
  rate of the clock they count on. A board states its rate once, on its clock. A board
  that stated two different rates (one to its devices, another to its links) could not
  be converted without changing what a guest sees; no board in the tree did. The PC
  reference board, the PC template and its fixture set 1 GHz on their clock, the rate
  they passed. The runner's own `--link` nodes and its `--realtime` pacing still take
  their rate from their options (100 M by default), not from the board's clock.
- **Inside an access a device calls `uam_device_now`,** never `uam_clock_now` on a clock
  it holds. Under the instruction clock the two are the same number, so nothing moves;
  under bus timing (step 10) the first is the cycle inside the instruction. In a timer
  callback and in a seal or reset op a device reads its clock as before.
- **An ISA module reaches time through its hart's clock** (`cpu->clock`, with
  `uam_clock_now`, `uam_clock_arm`, `uam_clock_cancel`), not through the scheduler. The
  dividers an architecture fixes (a counter at half the rate, a time-base divider) stay
  parameters of the ISA module. Two counters read the instruction count instead of the
  clock: RISC-V `mcycle` and `minstret` and MIPS Random; the x86 TSC reads it when the
  hart has no clock.
- **Timers are armed on a clock,** in that clock's ticks. One machine has one timeline:
  when a machine holds several clocks (step 6), the scheduler orders all their timers on
  it. Step 3 writes the functions so that nothing a device calls names the scheduler;
  what stands behind a second kind of clock is step 6's. Three users that are not
  devices still name it: the rules engine, the link node and the host loop; and the state
  writer and reader take a scheduler.
- The public clock functions are the contract. The core's run loop keeps reading the
  default clock's fields directly (the deadline per block, the count written back before
  a bridge): that is the hot path, and a cycle clock changes emitted code, not these
  calls.
- With several harts the instruction clock follows whichever hart runs, as before; a
  hart's own clock is the cycle clock's business.

What stays as it is: the `sched` record, timers saved by their owners with their rank,
`UAM_SCHED_TIME_MAX`, the fit rule that a device counts on a clock of its own machine.

### 16.3 Address spaces and the access record

*Contract (5.3): an address space per master; an access says who made it and in what
state.*

Before step 3: a machine embedded one bus and one space brick; a hart's `cpu->bus` was
set to it when the hart was placed and the executor, the translation cache and the JIT
read that one pointer; the bus read four of the access flags and a device was told
nothing about who was asking; a DMA call named no master.

**Further spaces.**

```c
uam_space *uam_space_new(uam_machine *m, const char *name);       /* before sealing */
unsigned   uam_machine_nspaces(const uam_machine *m);
uam_space *uam_machine_space_at(uam_machine *m, unsigned i);

uam_status uam_hart_set_space(uam_hart *h, uam_space *s);         /* before sealing */
uam_space *uam_hart_space(const uam_hart *h);

uam_hart  *uam_space_hart(const uam_space *s);      /* the first hart executing in s */
uam_hart  *uam_space_reg_hart(const uam_space *s);  /* the hart whose register space s is */
```

- `uam_machine_space` is the machine's first space, placed by default and named `bus`.
  A further space is the same brick placed again under another name. Shared
  backing is one RAM mapped into two spaces: `uam_space_map_shared(s, name, base, size,
  from_space, from_name, attrs)`, which maps the store of a RAM or ROM region of a space
  of the same machine (`s` itself allowed); a snapshot saves the store once.
- A hart executes in the space it names, the machine's first unless the board says
  otherwise. It is fixed at sealing (4.3): `cpu->bus` is filled from it once and nothing
  the hot path reads changes.
- A fit rule: a hart's space, and a space a device masters, are of the brick's own
  machine.
- Everything that walks "the machine's bus" walks the machine's spaces in the order
  placed: snapshots (the regions of every space; with one space the file's regions are
  the ones it had), dirty tracking, the uninitialised-read check, sealing's maps. A
  region is named inside its space, and a snapshot's region record names its space, so
  the file's version moves (16.12).
- The library calls that attach to an address space take the space, where they took the
  machine and meant its bus: guards and watches (a guard set is placed on a space, 16.8;
  NULL is the first space), the guarded heap, the uninitialised-read check, rule sets'
  access rules, traces' device and DMA observers, `uam_debug_read` and `_write` (which
  take a hart and read through that hart's space; `uam_debug_read_space` and
  `_write_space` take a space and a physical address). How a tool's option names a space
  is 16.9.

**The access record.** While a device's `read`, `write`, `write_masked` or `peek` op
runs, the device may ask about the access:

```c
typedef struct uam_access {
    uam_brick *master;      /* the hart or the device that made it; NULL: a tool */
    unsigned   attrs;       /* UAM_ACC_* as the bus saw them, with the state bits below */
} uam_access;

const uam_access *uam_device_access(const uam_device *dev);     /* NULL outside an access */

/* State bits (uam/access.h), set on the slow path only. */
#define UAM_ACC_USER    (1u << 10)   /* the master's least privileged mode */
#define UAM_ACC_SECURE  (1u << 11)   /* the master's secure state */
#define UAM_ACC_BOARD   (0xFu << 12) /* four bits the board defines, for its own masters */
```

- The space keeps the device it is serving and the flags of that access; the cost is
  two stores on the path to a device and nothing on the inline path, which never reaches
  a device. The record itself is worked out only when the device asks, so an access no
  device asks about costs nothing more. It is valid until the op returns or the device
  makes an access of its own through that space. `peek` sees a tool's access, and the
  `sync` op before an access sees that access.
- An ISA module says what state its hart is in with one optional op,
  `unsigned (*access_state)(const uam_cpu *cpu)`, returning `UAM_ACC_USER` and
  `UAM_ACC_SECURE` as they apply. It is called on the slow path. Step 3 gave it to the
  ARM, AVR32, MIPS (and so PIC32), PowerPC and RISC-V modules for their user modes, and
  to x86 for ring 3 and for system-management mode as the secure state. The others model
  no user mode (the Xtensa cores have one ring) and have none.
- A device that masters the bus says so: `uam_space_dma_read(s, dev, addr, buf, len)`
  and `_write` take the mastering device, which becomes the record's master and is what
  a DMA observer and a trace name. The PCI library passes the function's device.
  `UAM_ACC_BOARD` bits are set by a master that has them
  (`uam_device_set_access_bits(dev, bits)`, a parameter).
- `uam_origin` and `uam_machine_current_cpu` stay for diagnostics; a device's behaviour
  never depends on them.

**Register spaces of a hart.** The register spaces that are not memory and that a board
served through function pointers before step 3 (x86 MSRs; PowerPC SPRs the architecture
leaves to the implementation, and DCRs; Xtensa's external registers) are address spaces
private to the hart:

```c
uam_space *uam_hart_reg_space(uam_hart *h, const char *which);   /* "msr", "spr", "dcr", "eri" */
```

- The space is placed when first asked for, before sealing (one not asked for by then is
  refused after it), named `<hart>.<which>`, and holds device regions only. A register's
  address is its number times its width in bytes (an MSR at 8 times its index, a PowerPC
  SPR or DCR at 4 times its number; an external register at its own address), and a
  board maps a device or a device's register view there with `uam_space_map_device` or
  `uam_space_set_unmapped`. A register view placed in no machine knows the machine whose
  spaces map it (`uam_device.home`), so that it too can ask for its access record.
- The ISA module reads and writes it through the slow path where it called the function
  pointer; an unmapped register is the module's own policy, as a `false` from the
  callback was.
- The setters `rdmsr`/`wrmsr` of `uam_x86_platform`, `uam_ppc_set_spr_ops`,
  `uam_ppc_set_dcr_ops` and `uam_xtensa_set_eri` went. A space with no backed region adds
  nothing to a snapshot.

**What stays an aperture, and why.** x86 port I/O, the system-management view of memory,
the data space of the AVR and PIC cores and the 8051's SFRs are ranges of the hart's one
space, at fixed offsets. Making each a space of its own moves regions, which is a
change of state (a snapshot names each region and its place). They stay as they are in
step 3 and move with a step that changes state. For the same reason **a hart's space
chosen by its state** (5.3: secure, SMM) is not built in step 3: its one user in the
tree is the x86 view, which cannot move yet. The contract leaves room for it (a hart
names its space through one function), and it lands with that conversion.

### 16.4 Wires

*Contract (5.5): the machine knows every line by name; a wire joins named ends.*

Before step 3: an output was an unnamed `uam_signal` field reached through one accessor
per device; an input was a sink function, a context and a number; a board joined them
with `uam_connect`; eleven sinks in boards existed only to OR or fan out levels; the
monitor and `--trace irq` could name only a hart's input number.

**Named ends.** A brick publishes its line ends when it is created; the names are part
of its header.

```c
/* In a brick's create function (a device, or a hart's ISA module). */
void uam_line_out(uam_brick *b, const char *name, uam_signal *line);
void uam_line_in(uam_brick *b, const char *name, uam_signal_sink sink, void *ctx,
                 unsigned input);
void uam_line_outs(uam_brick *b, const char *stem, uam_signal *lines, unsigned n);
void uam_line_ins(uam_brick *b, const char *stem, uam_signal_sink sink, void *ctx,
                  unsigned first, unsigned n);          /* "irq0" .. "irq<n-1>" */

/* For a board. */
uam_line  *uam_line_of(uam_brick *b, const char *name);        /* NULL, logged */
uam_status uam_wire(uam_line *out, uam_line *in);              /* a recorded join */
uam_status uam_wire_named(uam_machine *m, const char *out, const char *in);
                                                               /* "uart0:irq", "plic:in10" */
```

- A line's path is `brick:line` inside a machine, `machine/brick:line` in a world.
- `uam_wire` records the join; sealing carries it out with `uam_signal_connect`, in the
  place lines have in 4.7's order. One output into one input is the **level** wire: a
  direct call, no object, the cost it has now.
- `uam_connect`, `uam_connect_hart` and the per-device line accessors
  (`uam_uart16550_irq_line` and the like) went. A hart's interrupt inputs and the lines an
  ISA module drives (a timer line; ARM's generic timer outputs, which a callback carried,
  are the hart's ends `cntp` and `cntv`) are ends of the hart, published by its ISA
  module's init.
- Sealing refuses, as fit refusals naming both ends: an output joined twice; an input
  joined twice (but a wired-OR's `in` and the machine's reset inputs, which take many);
  an end of another machine; a wire drawn from an input or into an output.
- Wherever a hand-wired callback carried only a level, it became a line (the HPET's
  routes, ARM's timer outputs). What carries more is a port (16.5).
- The machine's reset requests are line ends too: the inputs `system` and `cpu` of the
  machine's `reset` brick (`uam_machine_resets`, 16.5).

**The two wires that replace glue.**

```c
uam_brick *uam_wire_or(uam_machine *m, const char *name);       /* ends "in" (many), "out" */
uam_brick *uam_wire_fanout(uam_machine *m, const char *name);   /* ends "in", "out" (many) */
```

- A wired-OR's output is high while any output joined to its `in` is high; a fan-out
  drives every input joined to its `out` with its input's level, in the order joined.
  Both are bricks of kind wire with a name (types `wired-or` and `fan-out`), and both
  hold no state of their own: each computes from the levels its drivers hold, so a
  machine that uses one saves what it saved when a board's sink did the same work; after
  a restore the machine sets their outputs from the restored drivers without calling a
  sink.
- The glue sinks in the reference boards, the test boards and the skills' fixtures were
  converted to them. Routing that is arithmetic (a PCI interrupt pin onto four inputs by
  slot) stays with the library that owns the rule.
- Open-drain, value and level-shifter wires, a wire with a latency between machines, and
  disconnecting a wire while a machine runs are not built in step 3.

The monitor lists a brick's line ends, each with its level and what it is joined to
(`lines`), and `--trace irq` names a line by its path. Built beyond the specification, for
tools: `uam_machine_add_line_observer` sees every change a wire carries, and
`uam_line_drive` holds an input high over its wires (the monitor's `irq PATH 0|1`). A
machine with neither runs its wires untouched.

### 16.5 Ports

*Contract (5.7): a typed, named connection that carries a call and its reply.*

Before step 3: about thirty function pointers with a context, installed by boards into
ISA modules and devices (the inventory is in the plans of step 3). None had a name; none
could be listed.

```c
/* A port type: a named struct of functions. Declared in a header, by ember or by an ISA
 * module or a library for itself. */
typedef struct uam_port_type {
    const char *name;        /* "irq-ack" */
    unsigned    flags;       /* UAM_PORT_MANY: the offering end takes several peers */
} uam_port_type;

/* The end a brick calls through. ops is NULL while nothing is joined. */
typedef struct uam_port_ref { const void *ops; void *ctx; } uam_port_ref;

/* In a brick's create function. */
void uam_port_offer(uam_brick *b, const char *name, const uam_port_type *type,
                    const void *ops, void *ctx);
void uam_port_need(uam_brick *b, const char *name, const uam_port_type *type,
                   uam_port_ref *ref, unsigned flags);      /* UAM_PORT_REQUIRED */

/* For a board. */
uam_port  *uam_port_of(uam_brick *b, const char *name);
uam_status uam_port_join(uam_port *need, uam_port *offer);     /* a recorded join */
uam_status uam_port_join_named(uam_machine *m, const char *need, const char *offer);
```

- A brick that needs a service declares the end and keeps a `uam_port_ref`; a brick that
  gives it offers its functions. The board joins the two; sealing checks the types and
  fills the reference, after lines in 4.7's order. The caller then makes one indirect
  call, `ref.ops->fn(ref.ctx, ...)`: what the function pointer cost. Each type ember ships
  comes with a typed reference and typed forms of offer, need and the call
  (`uam_port_need_irq_ack`, `uam_port_call_ack`, ...), which the compiler holds to the
  type. A brick's ports have a namespace apart from its lines.
- Sealing refuses, naming both bricks: two ends of unlike types; a needing end joined
  twice; an offering end joined twice unless its type says `UAM_PORT_MANY`; a required
  end left open; ends of two machines; a join that does not run from a needing end to an
  offering one. An optional end left open reads as NULL, and the brick does what it did
  when the callback was not set.
- **The types ember ships** (`uam/port.h`), from the shapes the inventory found:

  | Type | Function | Replaces |
  |---|---|---|
  | `irq-ack` | `uint32_t ack(ctx, unsigned arg)` | x86 and Z80 interrupt acknowledge, AVR32's autovector, the local APIC's external-interrupt acknowledge |
  | `notify` | `void notify(ctx, uint64_t arg)` | the vector-taken notices of AVR and the 8051, Z80's RETI, end-of-interrupt, a startup vector, a reset or power-off request, the test finisher's exit status, a mode change |
  | `value` | `uint64_t read(ctx)` | a device reading a hart's counter |

- **Types their owners declare,** in the owner's header: a vectored interrupt request of
  several fields (MIPS, `mips-eic`); an interrupt message between interrupt controllers
  (the APIC bus, `apic-msg`); PCI's message-signalled interrupt and its pin router
  (`pci-msi`, `pci-intx`); CPUID (`x86-cpuid`); the software TLB operations of a Book E
  core (`ppc-tlb`); flash self-programming (`avr-spm`, `pic-tblwt`); a flash write gate
  (`cfi-gate`); an 8-bit DMA transfer between a device and a DMA controller, which a
  device reached through a pointer to the controller (`i8237-dma`).
- The setters these replace went (`uam_x86_set_platform` whole, with its `inta`, `cpuid`
  and `smm_changed`, now the hart's `inta`, `cpuid` and `smm` ends; `uam_z80_set_inta`
  and `_set_reti`; `uam_avr32_set_autovector`; the acknowledge setters of AVR and the
  8051; the local APIC's five; the I/O APIC's target; PCI's two; the reset hooks of PIC
  and PowerPC; and the rest of the inventory), and with them the board adapters that only
  forwarded a call.
- **The machine offers its own requests as bricks with ends:** a brick `reset`
  (`uam_machine_resets`, kind machine) with the line inputs and notify offers `system` and
  `cpu`, and a brick `stop` (`uam_machine_stops`) with the notify offer `status`, whose
  argument is the exit status. They replace `uam_machine_stop_cb` and
  `uam_machine_reset_sink`; both are placed when first asked for and hold no state.
- The monitor lists a brick's port ends, each with its type and what it is joined to
  (`ports`).
- **Not in step 3,** and a departure from 5.7: a trace placed on a port end. It needs a
  type to describe its arguments, which no type does yet. **A bus with children** (PCI
  functions, drives on a controller) is not made a port type here either: its worth is
  unplugging, and it lands with slots (step 11). The stage that brought ports was to show
  the interrupt-heavy rows of the bench unmoved before the old setters went.

### 16.6 Device: sync and stall

*Contract (5.6): a device can be brought up to a time, and an access can cost cycles.*

```c
/* In uam_device_ops, after peek. Optional. */
void (*sync)(uam_device *dev, uint64_t time);

/* Inside an access op: this access costs the master `cycles` more of its clock. */
void uam_device_stall(uam_device *dev, uint64_t cycles);
```

- The address space calls `sync` with the time of the access before `read`, `write` and
  `write_masked` of a device that has one (not before `peek`, which changes nothing).
  One test of a pointer on the path to a device; nothing for a device without it.
- **A departure from 5.6:** the scheduler does not call `sync` before a device's own
  timers. A timer does not know its device, and a device's timer callback is the
  device's own code: it brings itself up to date first, by calling what its `sync` op
  calls.
- `uam_device_stall` adds to the clock of the hart that made the access where that clock
  counts cycles. The instruction clock ignores it: the call is the contract, and its
  effect arrived with the cycle clock (step 6, 19.10).
- The one device in the tree that caught up by hand (the 8051's timers) was converted to
  `sync`, with nothing a guest sees changing; it is the one device with a `sync` op.

The rest of 5.6 is met by other sections: the time of the access (16.2), who asks
(16.3), reaching another device through a line or a port (16.4, 16.5), sitting under a
reset domain (16.9).

### 16.7 Harts, and what runs them

*Contract (5.2, 5.8): a hart carries its own ISA, space and translator; what decides who
runs when is not a hart's.*

Before step 3: each hart had a `uam_cpu` and a `uam_exec` in one allocation; the first
hart's `uam_exec` was the controller (stop and reset requests, limits, the slice state,
the host bridge, the clock's count); the others copied its translator settings; about
seventy places outside boards leaned on the first hart, twenty-two of them structurally;
a fit rule refused harts of two ISAs.

**The cut.** `uam_exec` became two structs of the core (`src/include/uam/exec.h`):

- **the translator** (`uam_exec`), one per hart: the translation cache, the block being
  built, the JIT, its settings (`verify`, `optimize`, `use_jit`, `chain`, the block limit), the
  data-TLB coherence counters, the snapshot baseline of translations, pc hooks, passes
  and the coverage, compare and frame attachments, the exception and interrupt
  subscribers, history, the trace settings, the deferred calls and the fault stop of
  that hart, and the translation counters of the statistics;
- **the run state** (`uam_run`, embedded in the machine; `uam_run_harts` runs it), one
  per machine: the harts in order, the quantum and where the round stands, which hart
  runs, stop and reset requests and the reset handler, the time and stall limits, the
  count of instructions retired, the host bridge, and the idle and reset counters of the
  statistics.

No hart is the controller. A stop request ends the block of whichever hart runs. The
records `exec`, `exec/<n>` and `smp` are written with the bytes they have (the stall
count, the machine's, is still written in the first hart's `exec` record). The clock
counts the running hart's instructions and stands still between runs.

- **Translator settings are a hart's.** `uam_hart_set_jit`, `_set_verify`,
  `_set_optimize`, `_set_chain`, `_set_max_block` (the machine-wide calls set every
  hart); nothing is copied from the first hart at the start of a run, and the runner
  sets every hart it means.
- `isa->switch_in` is called for the hart that is about to run whenever the running hart
  changes, the first hart like any other; the run loop no longer returns to the first
  hart's view between slices.

**Unlike harts.** The fit rule that a machine's harts have one ISA went. What that
took, from the inventory:

```c
void     uam_hart_set_reset_pc(uam_hart *h, uint64_t pc);    /* default: the machine's */
void     uam_hart_set_arch_id(uam_hart *h, uint64_t id);     /* default: its index */
uint64_t uam_hart_arch_id(const uam_hart *h);
```

- A hart's index in its machine and the id its guest reads are two fields; the id is the
  index unless the board says otherwise, so every board in the tree reads what it read.
- Everything that resolved a register name, a byte order, an address width, the state
  bits of a pc or a translation against the first hart's ISA takes the hart it is about
  (16.9 gives the tools their way of naming one). Snapshot capability is checked per
  hart. The snapshot header's pc and count stay the first hart's. Where a tool names no
  hart and one is wanted, `uam_machine_default_hart` (the first placed) stands in.
- Machine-wide placing of hooks and instruments still reaches every hart; each has a
  per-hart form (16.8). A hart can no longer be placed once an instrument is on a hart
  or on the whole machine.
- **gdb: a stub per ISA** (decided 2026-12-08). A stub serves the harts of one ISA as
  threads (`uam_gdb_create(m, hart)` takes a hart of the ISA it serves), and
  `uam_gdb_serve_all` serves a machine's stubs together. For a machine of two ISAs the
  runner starts two, on consecutive ports in the order the ISAs first appear, and says
  which is which.
- A test board, `rv32-mips-test` (an RV32 and a big-endian MIPS32 hart sharing RAM, each
  with its reset address), is run on the interpreter and the JIT, through a snapshot,
  under the monitor and under two stubs.

**Byte order** (decided 2026-12-07, 5.2). An ISA module declares its order: fixed
little, fixed big, **chosen** (a parameter of the hart, `uam_hart_set_big_endian`,
before sealing) or **switchable** (it keeps the bit in its privilege key and takes the
parameter as its reset state). The pairs merged: one `uam_isa_mips32` and one
`uam_isa_xtensa`, each chosen, and one `uam_isa_arm`, switchable (its fetch order fixed
little-endian, as BE8 has it); PowerPC and AVR32 are fixed big, the others fixed little.
A hart's type in a snapshot's brick list is the merged ISA's name; the board's name
still tells a little-endian board from a big-endian one.

**The runner.** The world owns one runner, a brick of kind runner and type
`turn-runner`, placed with `uam_world_add_turn_runner` or made at sealing, named
`runner`, if none was placed (rule 6); it is no part of any machine's list
(`uam_world_runner`, `uam_world_next`). It owns what is the world's: the host event loop
(`uam_host_attach(h, w)` attaches it to the sealed world, one per world, not to the first
hart's executor) and the turns between machines. `uam_machine_run` and `uam_world_run`
are its two entries and keep their meaning. The threaded and speculative runners are
other bricks behind it (steps 9 and 13). (Specified for stage 9, it landed with the cut,
in stage 5.)

### 16.8 Instruments

*Contract (5.11): an instrument is a brick placed on a hart or a space, observing or
altering, and several can share a place.*

Before step 3: fourteen instruments, each with its own placing call on the machine; most
went to every hart or the one bus; five saved state as named state parts; four altered
the guest; none had the base, and the kind was unused.

```c
typedef struct uam_instrument { uam_brick brick; uam_brick *target; } uam_instrument;
typedef struct uam_instrument_ops {
    uam_brick_type brick;       /* .kind = UAM_KIND_INSTRUMENT; UAM_BRICK_ALTERING if always */
    bool (*altering)(const uam_instrument *i);      /* optional: per instance */
} uam_instrument_ops;

/* What an instrument's own create function calls. target: a hart, a space, or NULL for
 * the whole machine (every hart, the first space). At any time, sealed or not. */
void *uam_instrument_new(uam_machine *m, const char *name, size_t size,
                         const uam_instrument_ops *ops, uam_brick *target);
void  uam_instrument_remove(uam_instrument *i);
uam_brick *uam_instrument_target(const uam_instrument *i);
bool       uam_instrument_altering(const uam_instrument *i);
uam_status uam_instrument_save_as(uam_instrument *i, const char *record);  /* its state part */

unsigned        uam_machine_ninstruments(const uam_machine *m);
uam_instrument *uam_machine_instrument_at(const uam_machine *m, unsigned i);
uam_instrument *uam_machine_find_instrument(const uam_machine *m, const char *name);
uam_instrument *uam_machine_find_instrument_type(const uam_machine *m, const char *type);
```

- The machine keeps its instruments apart from the sealed bricks, in the order placed;
  an instrument's name is unique among the machine's bricks and instruments together.
- **Every instrument ember ships is one,** created by its own function, which takes the
  machine, a name and the target and returns the instrument:

  | Instrument | Create | Type | Target | State part | Alters |
  |---|---|---|---|---|---|
  | coverage (sites, blocks, n-grams) | `uam_coverage_create`, `_create_blocks` | `coverage` | hart or machine | none | no |
  | compare logging | `uam_cmp_create` | `cmp` | hart or machine | none | no |
  | call tracking and the return guard | `uam_frames_create` | `frames` | hart or machine | `frames` | no |
  | a guard set (guards, watches, redzones) | `uam_guard_set_create` | `guards` | space | none | no |
  | the guarded heap | `uam_heap_create` | `heap` | space | `heap/NAME` | yes |
  | a rule set | `uam_rules_create` | `rules` | machine (a rule names its hart) | `rules-NAME` | if a rule stores |
  | a run-time MMIO rule | `uam_mmio_rule_create` | `mmio-rule` | space | `mmio:NAME` | yes |
  | the uninitialised-read check | `uam_uninit_create` | `uninit` | space, or every space of memory | `uninit` | while armed |
  | history | `uam_history_create` | `history` | hart or machine | none | no |
  | an executor trace | `uam_trace_create` | `trace` | hart or machine | none | no |
  | a board's altering hook | `uam_hook_create` | `hook` | hart or machine | none | yes |

  The heap is placed on the space its arena is in, where the specification said the
  machine. The runner's own traces (MMIO, DMA, irq, console) are one instrument of its
  own on the machine.

- **The brick is the holder, not each entry.** A guard set is placed once; adding and
  removing a guard in it is not placing, and costs what it costs now (the fuzz harness
  moves redzones for every input).
- **Hooks are places, not instruments.** The lists a hart and a space keep (pc hooks,
  exception and interrupt hooks, observers, IR passes, watches) are what instruments and
  tools are made of, and keep their calls, each with a per-hart or per-space form beside
  the machine-wide one. A board whose own hook alters the guest (a function it replaces)
  places it as an altering instrument, so that the machine's identity says so: ember
  gives it one for this, `uam_hook_create` and `uam_hook_add` (type `hook`), and a hook
  that only watches stays a plain pc hook. Ember does the same for every altering
  instrument it ships.
- **An instrument's state keeps its record,** under the name it has, written by the
  brick's `save` op (`uam_instrument_save_as` names it, a state part of the machine).
- **The brick list of a snapshot** (4.9) is the sealed list followed by the altering
  instruments placed when it was taken, in the order placed. Restore compares both
  parts; a machine without an altering instrument the snapshot was taken with refuses
  it, naming the instrument, and so does one with an altering instrument the snapshot
  lacks, or with them in another order. Observing instruments are never in the list. The
  file's version moved to 4. Arming or disarming the uninitialised-read check makes the
  next restore compare the altering instruments again.
- **A guard set counts as observing,** STOP and FAULT guards included: a guard never
  changes guest data but by refusing an access (`uam/guard.h`).
- **Shared places.** The places that had one owner became subscriber lists
  (`uam_subs`): the guard observer, a chardev's tap, a netdev's tap, the host's tick,
  and the machine's reset hook (`uam_machine_add_reset_hook` returning an id, and
  `_remove_reset_hook`; `uam_machine_set_reset_hook` went, and the fuzz harness stopped
  chaining by hand). A link node's tap (`uam_link_node_set_tap`) still has one owner.
- The monitor's brick listing (`bricks`) shows instruments with their targets and
  whether each alters. The fuzz throughput suite was to stay where it was.

### 16.9 Names in the tools, and reset domains

*Contract (5.1, 8.1): every tool can say which machine, which hart, which space; reset
reaches part of a machine.*

**Names.** One grammar for every tool:

```
[MACHINE/]BRICK[:END]        a brick, or a line or port end of it
hart=NAME    space=NAME      on an option or a command that acts on one
```

- With one machine the machine part is optional, and with one hart or one space so is
  the selector: every command line that worked before works unchanged, except the two
  spellings below. A brick of the world is `/NAME`.
- One resolver serves every tool and the wiring calls (`uam/name.h`:
  `uam_name_resolve`, `uam_name_hart`, `uam_name_space`, and `uam_name_take` and
  `uam_name_select` for the selectors); a name not found is an error that lists what
  there is.
- What takes `hart=`: breakpoints, `--log-pc` (which also takes a symbol), `--snapshot-at`,
  the fuzz boundaries, crash pcs and `--cov-range`, pc rules, register names in rules,
  `--dump-mem`, `--backtrace`, `--guard-returns`, history, the executor traces. Without
  it they apply to every hart. The state dump at exit (`-d`) prints every hart and still
  heads each with `cpu N:`, behind its machine's name in a world. (Clean-up stage 6: a
  world's machine of several harts on clocks of their own lacked the ` cycles=N` its
  heading has on a board of one; both now come from one function.)
- What takes `space=`: guards and watches, access rules, `--mmio-rule`, `--dump-mem`,
  the MMIO and DMA traces, the map, the fuzz harness's `mem:` input route. A virtual
  address is translated through the hart named by `hart=`, the first of that space's
  harts otherwise; a space no hart executes in takes physical addresses, and the tool's
  hart's byte order.
- **Two spellings changed:** a rule's `cpu=N` became `hart=NAME` (`cpu=` is refused),
  and the monitor's `cpu [N]` became `hart [NAME]`. No second spelling is kept.
- `uam_origin` names the machine and the hart; a log stamp, a guard's and a rule's lines
  and the gdb stub's thread names print the hart's name where they printed `cpuN`.
- `uam-run` still runs a world of one machine (step 8 lifts that) and accepts the
  machine prefix. (Lifted: 21.6.)

**Reset domains.**

```c
uam_brick *uam_reset_domain(uam_machine *m, const char *name, uam_brick *parent);
                                            /* parent NULL: under the machine */
uam_status uam_reset_domain_add(uam_brick *domain, uam_brick *member);   /* a recorded join */
void       uam_reset_domain_pulse(uam_brick *domain);
```

- A domain is a brick of kind machine and type `reset-domain`, with one line end,
  `reset`: a rising edge, or `uam_reset_domain_pulse`, requests a reset of what is under
  it. A brick is under one domain at most, the machine alone otherwise; a device, a hart
  or another domain can be a member (a domain through `parent` or
  `uam_reset_domain_add`). Sealing refuses a brick under two domains, one of another
  machine, and domains nesting in a cycle.
- Resetting a domain calls the `reset` op of every device below it, its nested domains'
  included, in the order placed, with a new kind, `UAM_RESET_DOMAIN`; a hart below it is
  reset at its own reset address. Nothing else is touched. A system reset is unchanged:
  every brick in the order placed, whatever domain it is in. Requests made together are
  performed together: a system reset alone; a CPU reset, then the domains; a domain inside
  another requested one is not reset twice.
- A reset requested from inside a device access is carried out between blocks, as a
  system reset is. The reset hooks are told the kind and the domain
  (`uam_machine_perform_reset` takes it too). A domain's pending request is its state,
  the record `state/reset-domain/NAME`.
- The monitor's `reset` takes a domain, and `bricks` shows each domain's place and
  members. A test board, `rv32-domain-test`, holds nested domains and shows that the
  members reset and the others do not, on both backends and through a snapshot.
- Power domains (a reset that also drops state) are not built in step 3: they come with
  the first board that needs one.

### 16.10 Backends

*Contract (5.9): input enters a machine only through a backend, stamped with a virtual
time; a store says whether its writes can be undone.*

Before step 3: chardevs, netdevs and blockdevs were plain objects the runner or a board
opened and freed; none had a name a tool could list, none was flagged, input was
delivered at whatever virtual time a poll happened to run, and what was queued in a
backend was in no snapshot.

- **A backend is a brick of the world** (kind backend, `uam/backend.h`): `uam_chardev`,
  `uam_netdev` and `uam_blockdev` begin with a `uam_backend`, which begins with a
  `uam_brick`; each is typed per constructor (`chardev-stdio`, `netdev-udp`,
  `blockdev-file`, ...), opened in a world under a name (`uam_chardev_open(w, name,
  spec)` and the like), listed by `uam_world_next`, freed by the world after its
  machines, the last opened first (`uam_backend_close` closes one early), and found by
  the path `/name`. A backend is in no snapshot's brick list. `uam_board_config` keeps
  handing a board the ones meant for it.
- **Stream** (console, network): output only leaves. Input passes one function,
  `uam_stream_input(backend, time, data, len)`, which stamps it with the virtual time it
  is delivered at, on the clock of the machine whose device took the stream
  (`uam_backend_now`); every source (a file, a script, a host descriptor, a link message
  when its port delivers it, a tool) goes through it. Stamping moves nothing: the input
  is queued and handed over as before, and the time is what the stream's observers
  (`uam_stream_add_observer`) are told. That function is where a recorder sits
  (step 10). A stream whose input comes from the host while it runs is **live**: its
  type says so with `UAM_BRICK_NONDETERMINISTIC`, or its `live` op answers per instance
  (not while it is held or was opened for output only), so `UAM_NEED_DETERMINISTIC`
  refuses exactly the runs where a device took a live stream.
- **What a stream holds undelivered is state.** A chardev's receive ring and a netdev's
  queue are saved with the machine of the device that took the stream, as the record
  `backend/NAME`, and only when not empty: a machine with nothing queued saves the
  stream it saved before. The record also holds the place of a script or buffer that has
  begun and not ended. A held stream (input waiting for the run to start) saves nothing;
  a link adapter's queue is saved with its port instead.
- **Store** (a disk image, a flash backing file): a brick that says which it is
  (`uam_store_mode`). *Read-only* and *volatile* (writes in memory, saved by the
  controller with its own state, as before) are deterministic. *Persistent* writes reach
  the host file; the store notes that itself when a device takes it
  (`uam_backend_take`), so `UAM_NEED_RESTORABLE` refuses it without the board calling
  `uam_machine_note_unrestorable` (which stays for what is a board's own).
- A device takes a stream in its seal op by setting its frontend, which records the
  device as its taker; a storage controller takes a store when the store is attached.

### 16.11 Thread rules

*Contract (5.8): a machine is touched by one thread at a time; what is shared is
synchronised.*

Most of this was done before step 3 (5.8 lists it). What step 3 did:

- **The log.** The threshold and the stamp switch are atomic, behind getters and setters
  (`uam_log_set_threshold`, `uam_log_set_stamp`). A line is built in one buffer and
  written with one call, so lines from two threads never interleave. The stamp's
  provider is per thread already. The exception, interrupt and reset traces and a rule's
  log and dump hold their stream's lock across the calls that write them; the per-block
  trace and the register dumps are still written in several calls.
- **The board registry** is written before any world is sealed and read by any thread
  after: a registration while a sealed world is alive is refused (`UAM_ERR_SEALED`).
  Two registrations made at once from two threads are not guarded against.
- **The stdio backend's raw terminal** has one owner per process, claimed atomically; a
  second asking for one is refused.
- **The runner program's own statics** stay one per process; `uam_run_main` says so.
- `docs/threads.md` states the rule in one place: what a thread may touch, what the
  process holds and when it may be written, which calls are safe from another thread or
  a signal handler, what a brick's author must not do, and how to run the threads tests
  under the thread sanitizer.
- `tests/unit/test_threads.c` gained two machines logging at once, two worlds sealed and
  freed at once, the registry's refusal and the raw terminal's second owner.

The in-process hub still delivers into a peer's node from the sender's thread; that path
is replaced by the threaded runner (step 9), not here.

### 16.12 How step 3 landed

On main, in nine stages (2026-12-08 to 2026-12-10, `5f11775..031de54`, after the
specification), each under the three commands of 4.10 with the commit it started from as
the reference, each converting the whole tree (boards, devices, ISA modules, tests,
tools, examples, the skills' templates and `docs/`) and each closed by one ABI version.
The gate was to see no change in any stage, but for stage 7, which was allowed to move
only the rows that stop with console input queued, by the record they gain.

| Stage | Section | ABI, closing commit, date | Snapshot file |
|---|---|---|---|
| 1. Clocks, time of the access, `sync` and stall | 16.2, 16.6 | 43, `c5f0986`, 2026-12-08 | |
| 2. Address spaces and the access record | 16.3 | 44, `11a8e14`, 2026-12-09 | format 3: the regions of every space, each naming its space; a shared store saved once |
| 3. Wires | 16.4 | 45, `f5f7341`, 2026-12-09 | |
| 4. Ports | 16.5 | 46, `c6bbf3e`, 2026-12-09 | |
| 5. Harts and what runs them; byte order; the world's runner | 16.7 | 47, `1c03dc3`, 2026-12-09 | |
| 6. Instruments | 16.8 | 48, `eb8919c`, 2026-12-09 | format 4: the altering instruments after the sealed bricks |
| 7. Backends | 16.10 | 49, `058bb02`, 2026-12-10 | a record `backend/NAME` where a stream holds input |
| 8. Names in the tools; reset domains | 16.9 | 50, `60dfc00`, 2026-12-10 | a record `state/reset-domain/NAME` per domain |
| 9. Thread rules | 16.11 | 51, `031de54`, 2026-12-10 | |

What each brought, in short:

1. A clock's rate (`uam_clock_set_hz`), stated once on the clock; `tick_hz` left five
   device create functions and the link node; `uam_device_now`; ISA modules reach time
   through `cpu->clock`; the `sync` op (the 8051's timers) and `uam_device_stall`.
2. Further address spaces and the space a hart executes in; shared stores; the access
   record and `access_state`; DMA naming its master; the register spaces `msr`, `spr`,
   `dcr` and `eri` in place of four callback setters; every tool and library call that
   meant the bus takes a space.
3. Named line ends on every device and hart, wires recorded and carried out at sealing,
   the wired-OR and fan-out bricks in place of the glue sinks, the machine's reset
   requests as line ends, line observers and held inputs for tools.
4. Typed port ends and joins; `irq-ack`, `notify` and `value`, and ten types their owners
   declare; every hand-wired callback between bricks a port, its setter gone; the
   machine's `reset` and `stop` offers.
5. `uam_exec` cut into the hart's translator and the machine's run state; no hart is the
   controller; translator settings per hart; harts of unlike ISAs, each with a reset pc
   and an architectural id; a gdb stub per ISA; the byte order an ISA declares, the
   MIPS, Xtensa and ARM pairs merged; `rv32-mips-test`; the world's turn runner, which
   holds the host loop (moved here from stage 9, where the specification put it).
6. The instrument base; coverage, compare logging, call tracking, history, traces, guard
   sets, the guarded heap, rule sets, MMIO rules and the uninitialised-read check made
   instruments; `uam_hook_create` for a board's altering hooks; the remaining
   single-owner places made subscriber lists.
7. Backends as bricks of the world; `uam_stream_input` and its stamp; live streams and
   store modes as fit requirements; queued input in snapshots.
8. `uam/name.h` and `hart=`/`space=` across the runner, the monitor, rules, the fuzz
   harness and gdb's thread names; reset domains with `rv32-domain-test`.
9. The log's atomics and whole lines; the registry's refusal; the raw terminal's one
   owner; `docs/threads.md`.

What was left on purpose, each to the step that owns it or as below:

- **Resets still done by hand:** the PCI bus resets its functions from its own `reset`
  op, and the x86 INIT of one hart is handled inside the ISA module; neither is a reset
  domain.
- **The in-process link hub** still delivers from the sender's thread (step 9).
- **Output written in several calls:** the per-block trace and the register dumps
  (16.11).
- **Not built:** a hart's space chosen by its state, and the apertures as spaces (16.3);
  open-drain, value and level-shifter wires (16.4); a trace on a port end and the bus with
  children (16.5); power domains (16.9); the recorder (16.10).

The order followed what stands on what: ports need named ends, which wires bring; the
hart's register spaces and its own space come before harts differ; instruments are
placed on harts and spaces, so both are settled first; the tools name what every earlier
stage made nameable.

The gate does not run the AVR32 and big-endian Xtensa boards (no image of theirs is in
its table). Stages that touched their ISA modules or boards were to check them by hand
with the images the unit tests build.

---

## 17. Step 4: register tables and the software float core

Sections 6.1 and 6.4 say what the two libraries are and why. This section says what was
written for step 4 of section 12, as section 16 did for step 3. It was written on
2026-12-11 from the tree at `e354881` (ABI 51) and two inventories of it (every stock
device's registers, records and access rules; every float implementation in the ISA
modules and where its results depend on the host), and it replaces 6.1 and 6.4 wherever
the two differ. Each such place is named in 17.25.

Step 4 landed between 2026-12-11 and 2026-12-13 (17.23). The subsections are kept as the
record of what was specified, made true to the tree at `c403987`: where the tree departs
from the plan (a name, a signature, a rule, a measurement that changed the plan), the text
says what the tree has and why. "Before step 4" describes the tree at `e354881`. The
user's decisions, which the text cites as decision 1 to 6, and those taken during the
work, are in 17.26; what is left is in 17.27.

### 17.1 What step 4 covers

**Status.** Done, 2026-12-13, ABI 54 (51 before; 52 for the register library, 53 for the
float core, 54 for its elementary functions); ABI 55 on 2026-12-13 for a follow-up, a PCI
function's own register names (17.11, `1730001`). All 18 stages landed on main
(`7ec1552..c403987`). The register library exists and every stock family that fits it has
a table; after the checkpoint of 2026-12-12 a stock device's table gives names, reset
values, peek and the register listing, while the device's own read and write ops keep
serving every register a guest touches at run time (17.13). The ten hand-written families
with registers give names-only tables. Every float result of every ISA module computes on
the software float core, in integer arithmetic; nothing in the library includes `<math.h>`
or `<fenv.h>` or links libm. The identity gate moved once, as planned (17.22, x87).

**In step 4:**

- `uam/regs.h`: register tables, a library a device author links if he wants it. A
  device that uses it is an ordinary device to the core.
- An optional op by which any device, table or not, tells tools its register names
  (17.10).
- Tables for the 23 stock families that fit one (17.16), and the skills' device examples,
  template and `device-anatomy.md` on the library.
- Names-only tables for the ten hand-written families that have registers (decision 5,
  stage R7): their decode and records do not change.
- `uam/fp.h`: one software float core for binary32, binary64 and the 80-bit extended
  format, in pure integer C.
- The five float copies (MIPS, PowerPC, Xtensa, SSE, x87 on `x86_f80.c`) moved onto it,
  the host-float code and `<fenv.h>` gone from the tree, the known deviations corrected
  and listed, with the further ones the pins found (17.22).
- x87 transcendentals in software, last.
- Two small additions to the state stream's calls (`uam_state_take`,
  `uam_state_put_raw`, 17.8), which change no byte of any stream.

**Not in step 4:** the F and V profiles, float in the IR or the JIT and lazy flags (step
7; the core's interface is what the F profile's fallback will call); half precision,
binary128, paired single, decimal, the x87's BCD (FBLD/FBSTP stayed `#UD`; built in
clean-up stage 5) and the IEEE
754-2019 minimum/maximum (with the first ISA that needs one); the FPUs of ISAs ember lacks;
`--mmio-rule` on the table library (17.11); register names as tool inputs (17.10);
device bases and bus libraries (step 11); the decode or record of the 15 hand-written
families; delivery of unmasked x87 (#MF) and SSE (#XM) exceptions (decision 6: the flags
are right, delivery is the ISA module's later work, for which the core's `wrap` already
gives the wrapped results); fixing the device quirks the conversion found (17.12).

**Three rules held in every stage, beside those of section 1:**

- **Nothing on a hot path moves.** A device access is three out-of-line calls in the core
  (`jit_br_load`, `uam_bus_read`, `dev_read_with`) and one indirect call into the device;
  a table device is reached through exactly that, and the core gained no test and no
  call. Where the library's decode cost more than the code it replaced, the device's own
  op stayed in front (17.13). The float helpers kept their descriptors and their place
  behind `HELPER`; nothing emitted changed.
- **No signature of a device's `read`, `write`, `write_masked`, `peek` or `sync`
  changed.** `uam_device_ops` gained one optional member at its end (17.10).
- **The state stream of default bricks stayed byte for byte** in every stage; the
  snapshot format did not move. Guest-visible float changes landed only where 17.22 lists
  them, each in a commit of its own.

Opt-in: a board, device or ISA module that uses neither library links neither (`libuam`
is static; the float core is `libuam-fp.a` inside it, and the table engine is reached only
through the functions a table device names).


### 17.2 Register tables: what a table is

A table is constant data: a list of registers, each with an offset, a width, where its
value is stored, how a write changes it, what a read does, a reset value, optional
callbacks and field names. A device that wants one embeds `uam_reg_device` as its first
member and creates itself with `uam_reg_device_new`, handing over the table. At creation
the library checks the table and builds an index (17.7).

A table describes; it does not own the values. Storage is fields of the device's own
struct, named by `offsetof`, so the device's own code (its timer callback, its port
handlers, its callbacks) reads and writes `u->ier` as before. This is what let every
conversion keep every hidden field where it is and every record byte where it is.

A table is used in one of two ways:

- **Full:** the device's ops are the library's (`uam_regs_read`, `uam_regs_write`,
  `uam_regs_write_masked`, `uam_regs_peek`, `uam_regs_reset`, and `uam_regs_save` /
  `uam_regs_restore` or its own), and the library serves every access. This is the normal
  way to write a new or board-specific device where a few nanoseconds per access do not
  matter: the example board's `ext-id` and the skills' examples are written so, and the
  gptimer is the one stock device that is.
- **Narrow:** the device keeps its own read and write ops for every register a guest
  touches at run time, and the table gives names, reset values, peek, `describe` and the
  register listing; an offset the device does not serve itself may fall through to
  `uam_regs_read`/`uam_regs_write`. Every other stock device is converted this way
  (17.13 says why).

### 17.3 The register header: `include/uam/regs.h`

An author header (audience of 4.5: a brick's author). Dependencies: `device.h`,
`machine.h`, `state.h`. Its opening comment carries a complete small example (a UART with
a direction pair and a DLAB overlay). A field (`uam_field`) is a name, a low bit and a
bit count in the register's value; a storage kind (`enum uam_reg_store`) is none (a
constant or callbacks alone), an integer of `swidth` bytes, or a line (`uam_signal`); a
condition (`uam_reg_cond`) is `(integer of width bytes at at) & mask == val`. The rest:

```c
/* Entry flags. */
#define UAM_REG_RD        (1u << 0)  /* the entry serves reads; with neither RD nor WR, */
#define UAM_REG_WR        (1u << 1)  /* both. One offset, two registers by direction. */
#define UAM_REG_PURE      (1u << 2)  /* its read callback changes nothing: peek calls it */
#define UAM_REG_KEEP      (1u << 3)  /* reset leaves it */
#define UAM_REG_ALIAS_SET (1u << 4)  /* a write ORs the written bits into register `alias` */
#define UAM_REG_ALIAS_CLR (1u << 5)  /* ... clears them */
#define UAM_REG_ALIAS_INV (1u << 6)  /* ... inverts them */
#define UAM_REG_COND      (1u << 7)  /* the entry applies only when `cond` holds (overlay) */
#define UAM_REG_BANK      (1u << 8)  /* the instance comes from the integer `bank`, not the
                                      * address (a selected queue, channel or bank) */
#define UAM_REG_WINDOW    (1u << 9)  /* the data register of an index/data window */
#define UAM_REG_NOSAVE    (1u << 10) /* left out of the default save layout */

struct uam_reg {
    const char *name;           /* "LSR"; an array prints "PRIO[5]", "RTE.hi" prints
                                 * "RTE[3].hi" (the index goes before the first '.') */
    uint32_t    off;            /* the first instance's offset in the region (in slots
                                 * when the device sets a slot shift, 17.6); in a
                                 * window's table, the index value that selects it */
    uint8_t     width;          /* bytes the guest sees: 1, 2, 4, 8 */
    uint8_t     store;          /* enum uam_reg_store */
    uint8_t     swidth;         /* bytes of the stored integer; 0: width */
    uint8_t     slsb;           /* bit of the stored integer the register starts at (a
                                 * 64-bit value seen as two 32-bit registers) */
    uint16_t    flags;
    uint16_t    count;          /* instances; 0 or 1: one (65535 is reserved) */
    uint32_t    stride;         /* between instances in the region (bytes, or slots
                                 * with a slot shift; index values in a window's
                                 * table); 0 for a bank */
    uint32_t    sstride;        /* bytes between instances' storage; 0: swidth (a line:
                                 * sizeof(uam_signal)) */
    size_t      at;             /* offsetof the storage, from the instance's base (17.9) */
    uint64_t    reset;          /* value at reset; what a register with no storage reads */
    uint64_t    wmask;          /* bits a write stores */
    uint64_t    w1c, w1s;       /* bits a written 1 clears, sets */
    uint64_t    rc;             /* bits a read clears (a peek does not) */
    uint64_t    sc;             /* bits cleared after the write callback (self-clearing) */
    uam_reg_cond cond;          /* UAM_REG_COND */
    uam_reg_cond bank;          /* UAM_REG_BANK: at/width name the selector, mask bounds it */
    const uam_reg_table *window;/* UAM_REG_WINDOW: the table the index selects in */
    uam_reg_cond index;         /* UAM_REG_WINDOW: the index (mask applied; val unused) */
    uint16_t    alias;          /* UAM_REG_ALIAS_*: index of the register acted on, in
                                 * the same table */
    uam_reg_read_fn  read;      /* optional: the value of a read */
    uam_reg_read_fn  peek;      /* optional: a side-effect-free read, where `read` has one */
    uam_reg_write_fn write;     /* optional: the action of a write */
    const uam_field *fields;    /* optional, for tools */
    uint8_t     nfields;
};
```

The callbacks (`uam_reg_read_fn`, `uam_reg_write_fn`) take the entry and the instance; a
write callback runs after the storage was written and gets the old value, the value
written and the lanes written. A status other than `UAM_OK` ends the access.

Helpers for entries set only the members they name, so that they combine with any
`.flags` (`-Woverride-init` refuses a member set twice): `UAM_REG_AT` (an integer
member), `UAM_REG_ARRAY_AT` (an element of an array member), `UAM_REG_LINE_AT`, and
`UAM_REG_COND_AT`, `UAM_REG_BANK_AT`, `UAM_REG_INDEX_AT` for a condition, a bank selector
and a window index (the entry sets `UAM_REG_COND` itself).

```c
struct uam_reg_table {
    const char      *name;            /* for messages and tools: "16550" */
    const uam_reg   *regs;
    uint16_t         nregs;
    uint16_t         flags;
    uint8_t          unlisted;        /* enum uam_regs_unlisted; default RAZ_WI */
    uam_reg_read_fn  other_read;      /* UAM_REGS_OTHER: called with r == NULL, i = offset */
    uam_reg_write_fn other_write;
    void (*after)(uam_reg_device *rd, bool write);  /* optional: after every read and
                                                     * write op that succeeded (not peek) */
    const uam_save_item *save;        /* NULL: the default layout (17.8) */
    uint16_t         nsave;
    void (*restored)(uam_reg_device *rd);           /* optional: after a generated restore
                                                     * that succeeded */
    void (*reset)(uam_reg_device *rd, uam_reset_kind kind); /* optional: after the
                                                     * table's reset values are applied */
};

struct uam_reg_device {
    uam_device           dev;          /* first: a table device is a device */
    const uam_reg_table *table;
    void                *base;         /* storage offsets count from here (17.9) */
    uint8_t              slot_shift;   /* registers 2^slot_shift bytes apart (17.6) */
    const void          *index;        /* the library's, built at creation */
};
```

Table flags: `UAM_REGS_WHOLE` (any access size is served by the register its offset falls
in, whole, 17.6) and `UAM_REGS_DESCRIBE` (names only, 17.10). The calls:
`uam_reg_device_new` (a macro over `uam_reg_device_new_abi`, passing the caller's layout as
`uam_device_new` does; the table is checked, 17.7, and a refusal places nothing),
`uam_reg_device_init` and `uam_reg_device_fini` for a view placed in no machine (17.9),
`uam_reg_device_set_base` and `_set_slots` (before sealing; a slot shift is at most 6);
the ops `uam_regs_read`, `_write`, `_write_masked`, `_peek`, `_reset`, `_save`,
`_restore`, `_describe` and `uam_regs_view` (the `regs` op); and for a device's own code
`uam_regs_access` (an access the table serves, for a device that keeps its own op) and,
inside a callback, `uam_regs_access_size`.

A full table device names the library's functions in its ops, as the header's example
does and the gptimer (`devices/gptimer.c`) does with its own save and restore. The
16550's own read op serves `LSR` and `RBR` (the receive path) and hands every other
offset to `uam_regs_read`; its writes are the table's. `impl_min`, `impl_max` and
`endian` stay in the ops and mean what they meant (the bus's units and the device's byte
order); the library adds nothing to them.

### 17.4 What an access does

For a read at `off` of `size` bytes (the library's `read` op, or `uam_regs_access`):

1. Find the entry (17.7). With a slot shift, the offset is first divided into a slot and a
   lane; an access that misses the register's lane reads 0 and writes nothing (the
   16550's rule before step 4).
2. Among the entries at that offset (a chain, in table order), take the first whose
   direction fits (`RD`/`WR`) and whose condition holds (`COND`). None: the table's
   `unlisted` rule (`RAZ_WI` by default; `FAULT`; `OTHER`, the table's `other_read` and
   `other_write` with the offset as the instance).
3. The instance: from the address for an array (`(off - r->off) / stride`, bounded by
   `count`), from the selector for a bank (out of bounds: as unlisted).
4. A window: the inner register is looked up in `window` by the index's current value
   (in a window's table, `off` is the index value that selects an entry and `stride`
   counts index values), and served by the same steps.
5. The value: `read` callback if there is one; else the storage (an integer shifted by
   `slsb` and cut to the width; a line's level); else `reset`. Then `rc` bits are cleared
   in the storage.
6. `after`, if the table has one, once per op that succeeded.

For a write:

1. to 4. as for a read.
2. An alias acts on register `alias`'s storage (in the same table) with its masks: SET
   ORs, CLR clears, INV inverts the written bits that are in that register's `wmask`.
3. Storage: `new = (old & ~(wmask & m)) | (val & wmask & m)`, then `new &= ~(val & w1c &
   m)`, `new |= val & w1s & m`, `m` being the access's lane mask. This is PCI's rule with
   the set mask added. A line is driven to `val != 0`.
4. `write` callback (with the old value, the value written and the lane mask, all in the
   register's value as the device sees it), then `sc` bits are cleared.
5. `after`.

Inside a callback, `uam_regs_access_size` gives the size of the access being served.

A peek is a read that calls no `read` callback unless the entry is `PURE` or gives
`peek`, clears no `rc` bits and calls no `after`; a register whose read has side effects
and no `peek` returns `UAM_ERR_FAULT` to the debugger, alone, and the refusal text names
the register. An `OTHER` offset refuses a peek (its callbacks may act).

**Access kinds** are combinations, not a list of names: read-only is `wmask` 0;
write-only is `WR` with no storage and a `write` callback; a constant is no storage,
reading `reset`; reserved bits are bits outside every mask, which read what reset put
there; W1C, W1S and RC are masks; self-clearing command bits are `sc`; set/clear/invert
aliases are flags. Write-once, write-zero-to-clear and a lock that changes another
register's mask are callbacks: no stock device that converted has one.

### 17.5 Reset

`uam_regs_reset` writes each register's `reset` into its storage, for every instance,
except `KEEP` registers and registers with no storage, in the device's table and every
window's table; a line is driven to `reset != 0`; then the table's `reset` hook runs with
the kind (no stock device tells a domain reset from a system reset). What is not "every
register to a value" is the hook's (the RTC's time and RAM are `KEEP` and its hook clears
the interrupt enables; the i8237's resets the second controller and the page bytes
through their views' tables). A device whose reset must act before the values change
keeps its own `reset` op and calls `uam_regs_reset` from it (the HPET).

### 17.6 Sizes, lanes and byte order

The bus's rules stand (`impl_min`, `impl_max`, a region's `endian` override, byte-lane
splitting, read-merge-write for a narrow write to a device without `write_masked`). The
table adds:

- **Lanes, the default.** An access of `size` inside a register of `width` serves the
  bytes `[off, off+size)` of it, numbered in the device's byte order. A write writes only
  those lanes (the mask of 17.4). An access that covers several registers serves each.
  Field bit positions are in the register's value as the device sees it, so a field
  means the same under either byte order and the region's override still applies.
- **Whole** (`UAM_REGS_WHOLE`): an access of any size at `off` is served by the register
  `off` falls in, whole. The 16550, the PLIC, the I/O APIC and the AVR32 interrupt
  controller describe themselves so; what each device's own op does with a narrow access
  is unchanged (17.12).
- **`write_masked`**, when the ops name the library's, merges a narrow write into the
  stored value without a read callback (always on the engine, 17.13).
- **Slots** (`uam_reg_device_set_slots`, a shift of at most 6): registers `2^shift` bytes
  apart, each in the least significant byte lane of its slot in the device's order: the
  16550's `reg_shift`, the i8237's second controller on even ports, and what the skills'
  `reg_stride` adapter does. Offsets in the table are then slot numbers. Tools name a
  slot's register only at the lane that reaches it (`42faa07`).

### 17.7 Checks and the index

At creation the library refuses, with one log line naming the device, the table and the
entry, and places nothing: a malformed entry (a width or storage width not in {1, 2, 4,
8}, bits beyond the storage, storage past the device, a count of 65535, a stride below
the width, fields outside the register); an entry no access can reach (an earlier entry
of the same span serves the same direction under the same or no condition) or spans that
overlap without being the same; a malformed alias, condition, bank or window (more than
one alias flag, a target without storage, a bank of fewer than two instances or with a
stride, a window in a window's table or with inner registers of another width); `OTHER`
without both callbacks; a `UAM_REGS_DESCRIBE` table in a device whose read op is the
library's; a malformed save item. A names-only table given by a hand-written device's
`regs` op is not checked at creation (nothing indexes it); `tests/unit/test_reg_names.c`
checks every stock one.

The index is built once per instance. `uam_reg_device_new` allocates it in the device's
own block, so it goes with the device; `uam_reg_device_init` allocates it apart and
`uam_reg_device_fini` (the owner's destroy op) frees it. A table that depends on the
configuration (the PLIC's, ipi's, AHCI's, CLINT's, the AVR32 and PIC32 controllers',
acpi_pm's, the GIC distributor's names) is built per instance and freed by the device's
destroy op.

- A table whose entries are aligned to its smallest register width, at most 255 entries,
  spanning at most 1024 units of that width, gets a direct map: one byte per unit, the
  chain's head (0: none). One load finds the entry.
- Any other (the PLIC's 0x210000 bytes) gets its chains' heads sorted by offset and a
  binary search over them; an array is one entry, so the PLIC has about ten.

Entries sharing a span (overlays, direction pairs) are chained in table order; the
16550's offset 0 is a chain of three (`RBR` read, `THR` write, `DLL` when `LCR.DLAB`).

### 17.8 Save and restore

**Default layout:** every register with storage, in table order, each instance at its
storage width (`swidth` 1, 2, 4, 8: `put_u8` .. `put_u64`), a line as `put_signal`;
registers without storage, `NOSAVE` ones and window registers' inner tables left out.
The example board's `ext-id` uses it.

**An explicit layout** (`table.save`): a list of items in record order.

```c
/* A save layout item (17.8). */
enum uam_save_kind {
    UAM_SAVE_REG,       /* register `reg`: every instance, at its storage width */
    UAM_SAVE_U8, UAM_SAVE_U16, UAM_SAVE_U32, UAM_SAVE_U64, UAM_SAVE_BOOL,
    UAM_SAVE_BYTES,     /* put_bytes of `len` bytes at `at` (with its length prefix) */
    UAM_SAVE_SIGNAL, UAM_SAVE_TIMER,
    UAM_SAVE_EXPECT,    /* a u32 written from the integer of `len` bytes (0: 4) at `at`,
                         * checked on restore (uam_state_expect_u32): a configuration count */
    UAM_SAVE_GROUP,     /* `items` repeated `count` times, `stride` bytes apart */
    UAM_SAVE_CALL,      /* the device's own functions, for a variable part (a FIFO) */
};

/* An item's count taken from the device: the uint32_t at `count_at`. */
#define UAM_SAVE_COUNT_AT 0xFFFFu

typedef struct uam_save_item {
    uint8_t   kind;
    uint16_t  reg;                    /* UAM_SAVE_REG */
    size_t    at;                     /* from the base (in a group: from the repeat's) */
    uint32_t  len;                    /* UAM_SAVE_BYTES; UAM_SAVE_EXPECT: the width */
    uint16_t  count; uint32_t stride; /* repeats (0 or 1: once; stride 0: the field's own
                                       * width; a group's must be set); UAM_SAVE_COUNT_AT:
                                       * count_at gives them. Every kind repeats but REG
                                       * (in a group: the repeat's instance), CALL, EXPECT */
    size_t    count_at;               /*   from a u32 in the device (ipi n, plic sources) */
    const struct uam_save_item *items; uint16_t nitems;    /* UAM_SAVE_GROUP */
    void (*save)(uam_reg_device *rd, uam_state_writer *w); /* UAM_SAVE_CALL */
    void (*restore)(uam_reg_device *rd, uam_state_reader *r);
} uam_save_item;

#define UAM_SAVE_AT(k, type, member) .kind = (k), .at = offsetof(type, member)
```

This is decision 1's "own order and widths, hidden fields". The skills' `soc_reset` and
`soc_intc` examples use one. An `EXPECT` formats its failure message only when the check
fails (`ec4e56a`; it had cost 17 ns on every restore).

**Kept:** a device's brick type names its own `save` and `restore`; the table supplies the
rest. **Every converted stock device kept its hand-written pair.** A generated layout was
tried for most of them and gave the same bytes every time, and every time it was slower
(17.13); for the i8237 and the PIC32 interrupt controller it cannot be written (their
records interleave fields of two strides in one repeat, and a group has one stride).

`uam_regs_restore` reads the items in order and then calls the table's `restored` hook
(re-drive outputs, re-arm a timer, bounds checks a CALL item does not do). A failed
check fails the stream with `uam_state_fail`, as before. At creation the item list is
compiled into a plan (built for every table that is not names-only, 17.27): each run of
fixed-width items, at most 256 bytes, is written with one `uam_state_put_raw` and read
with one `uam_state_take`, the two calls step 4 added to `uam/state.h` (neither changes
a byte of any stream: `put_raw` writes what the field-by-field calls would).

### 17.9 Views and owners

A table belongs to one device, the one a region maps. Its storage is counted from `base`,
which is the device itself unless set. A stateless view (`pc,8237-dma2`, `pc,dma-page`,
`pc,rtc-cmos-bank1`) is a `uam_reg_device` readied with `uam_reg_device_init`, sets `base`
to the state it views (the i8237's second controller, the page bytes, the RTC's upper
RAM), has a table of its own with its own names, and saves nothing (`UAM_BRICK_STATELESS`,
no reset, save or restore in its brick type); the owner resets and saves. Tools find such
a view through the region that maps it (17.10).

No table offers banking by master: the views that choose their state by who accesses
(the xAPIC window, the GIC's banked ids 0-31) stayed hand-written.

### 17.10 Names for tools: the `regs` op

The core learns registers through one optional op at the end of `uam_device_ops`
(`include/uam/device.h`); the view is defined in `uam/regs.h`:

```c
    /* Optional: the device's registers, for tools (uam/regs.h): fills v and returns true.
     * A table device names uam_regs_view; a hand-written one may return a names-only
     * table (UAM_REGS_DESCRIBE). The core never calls it on an access. */
    bool (*regs)(const uam_device *dev, uam_reg_view *v);

/* What tools see of a table. */
struct uam_reg_view {
    const uam_reg_table *table;
    const void          *base;        /* for conditions and window indexes */
    unsigned             slot_shift;
};
```

A table device names `uam_regs_view`. A hand-written device names a function of its own
that returns a `UAM_REGS_DESCRIBE` table: names, offsets, widths, fields and, where state
the access does not move tells registers apart, conditions; no storage and no callbacks;
its decode is untouched. The values in its listing come from the device's own `peek` op
(a device without one lists names only).

The tools reach it through three core functions in `src/core/regs_names.c`, which uses
nothing of the table engine: `uam_device_reg_name` (the register an access at an offset
reached, resolved with the conditions and window indexes as they stand now, as `LSR`,
`PRIO[5]`, `IOWIN:RTE[3].hi`), `uam_device_reg_each` (every instance of every entry, a
window's inner registers after it) and `uam_device_reg_lines` (the listing:
`+0xOFF NAME = 0xVALUE  FIELD=0xV ...`, the value read without side effects, or
` (read has side effects)`, ` (write-only)`, ` (not shown)`, and ` (inactive)` after an
overlay whose condition does not hold).

- `--trace mmio` appends ` reg=NAME` after the value and the status, before `space=`;
  parsers that match the line up to the value were not affected. The `mmio-summary`
  lines end with ` reg=NAME`, or ` reg=READ/WRITE` when the two differ. A name is
  resolved after the access: for an overlay whose selector the access changed, or a
  window that auto-increments, it is the register now at that offset.
- The monitor's `dev NAME` lists, after the device's own description, every register
  (`uam_device_reg_lines`); a table device's default description is that listing, shown
  once. `bricks` marks such a device ` regs`.
- gdb, `--dump-mem` and `uam_debug_read` reach table devices through their `peek`: every
  stock table device is readable register by register (the VGA's I/O ports gained a
  peek). A refused read names the register. Tools changed; a guest sees nothing new.

No tool takes a register name as input in step 4 (17.1).

### 17.11 What stays outside

- **PCI configuration space** stays its own byte table (`cfg`, `wmask`, `w1c`, `init`):
  its masks are the table's rule already, its record is a 4096-byte image per function,
  its write side effects are the bus's. A function is not a device but is reached
  through the CAM or the ECAM, so the names come from their `regs` ops, built inside
  `devices/pci.c` when a tool asks, from what the configuration spaces hold then
  (`a562fe2`): each function's standard header (type 0 or 1), every capability's ID and
  NEXT, the registers of the PM, MSI, MSI-X, PCI Express, SSVID, SATA and vendor
  capabilities, each extended capability's header. The CAM names `CONFIG_ADDRESS` and
  what the dword `CONFIG_DATA` reaches now (`CONFIG_DATA:00:1f.0:COMMAND`); the ECAM
  every register of every reachable function (`BB:DD.F:NAME`). The bus keeps two
  generations of the tables (a name a tool holds stays valid until its next call but
  one), rebuilds the ECAM's only when the functions or capability lists change, and frees
  them in the CAM's destroy op. No header changed in R7. A function model's own registers
  came after step 4 (`1730001`, ABI 55): `uam_pci_func_ops` gained an optional `names` at its
  end, a names-only table at configuration offsets, merged into the generated tables
  before the header and capability names, so the function's name wins the bytes it
  covers and a generated register sharing one of them is left out; `uam_pci_register`
  checks it (names-only, no storage, flags or callbacks, widths 1, 2 or 4, no register
  across a dword or overlapping another, below 0x100 without a PCI Express capability)
  and refuses with `UAM_ERR_INVALID`; nothing on an access reads it. The skills'
  `q35_mch` names its own registers.
- **`--mmio-rule`** stays an altering instrument answering unmodelled registers. Its
  record (`state/mmio:NAME`, in hash order) must not move, and its registers have no
  names to give.
- **The ISA modules' system registers** are not devices: each is served inside its ISA
  module.

### 17.12 Quirks kept

A conversion keeps what the guest sees, quirks included. The ones the inventory found
are kept by the device's own op, which serves those accesses (17.13); the table describes
the register as the device means it. Each is a candidate for a later, separate change
(17.27).

| Device | Quirk | Kept by |
|---|---|---|
| plic, avr32_intc | size ignored: a narrow read returns the low bytes whatever the lane; a byte write replaces the register | the device's own ops; the table is `UAM_REGS_WHOLE` (avr32_intc's table peek equals its read everywhere; the PLIC's table alone decoded context registers only at offsets 0 and 4) |
| 16550 (no slot shift) | size ignored | `UAM_REGS_WHOLE`; the table serves the writes |
| pic32_intc | a narrow write to a plain alias shifts into its lane without merging; a byte read at +1..+3 of a non-OFF register reads 0 | the device's own ops and peek |
| virtio_net | a narrow write at an aligned offset stores a truncated value, an unaligned one is ignored | the device's own ops (`impl` 0/4) |
| hpet, clint | lane merging done by the device for any size; the CLINT reads `msip` whole at any byte | the device's own ops; the CLINT's peek is its own read (the table's lanes differ in 98 places) |
| nvme | an 8-byte read of a 32-bit register returns it zero-extended | the device's own read (the table's peek gives the pair) |
| GIC CPU interface | a narrow write to IAR's word read-merge-writes and claims | not converted (hand-written) |

No quirk became a library flag.

### 17.13 The hot paths, and how they are measured

**What the library's fast path serves.** The ops resolve inline only: an entry alone at
its offset, of one instance, with no bank, window or alias, no read-to-clear bits (for a
read) or self-clearing bits and no line (for a write), whose value is integer storage or
one callback, accessed at its full width at its offset, in a table with a direct map and
no slot shift. Two further paths (`4f47e38`) take a chain of at most four entries at its
full width, and any access of a slot-shifted device that hits a slot's lane. Everything
else goes to the engine: arrays, windows, banks, aliases, read-to-clear and self-clearing
registers, a constant with no storage, a narrow or lane access to a wider register,
`write_masked`, `uam_regs_access`, and every access of a table without a direct map.

**What it costs, measured.** Against a device's own code:

- the best case, a single plain register, costs 2 to 4 ns more than a one-line compare
  (the I/O APIC's `IOREGSEL` 0.9 ns as hand code, 3.2 to 5.0 ns through the table);
- arrays, windows and large spans cost 12 to 20 ns more (the PLIC's reads 8 to 20 ns and
  writes 84 to 108 ns through the bus; the I/O APIC's window 1.3 to 17 ns, its
  select-then-access pair 16 to 35 ns);
- on a fuzzed device the 16550 through the table alone cost 8 % of fuzz throughput
  (163.9k against 178.9k executions per second), most of it in the receive path's `LSR`
  and `RBR`;
- a generated restore was slower than the hand-written one on every device it was tried
  on, by 4 % to 170 % (gptimer 45.9 against 39.3 ns; AHCI 242 against 90; CLINT 46
  against 38, and `rv32-ref`'s whole restore per execution 275 against 266 ns); 17.16
  gives each device's figures.

**The standing rule since the checkpoint (2026-12-12, decision 7): narrow conversions.**
A stock device's table gives names (` reg=NAME`), reset values, peek and the debugger's
reads, and the register listing. The device's own read and write ops stay in front for
every register a guest touches at run time; only cold registers and unlisted offsets
fall through to `uam_regs_read`/`uam_regs_write`, and only where that is not slower. The
escape this section had planned for one hot device became the norm. Hand-written save,
restore and describe stay unless a generated layout is byte-identical and not slower;
none was. The library got no speed pass. The gptimer, converted before the checkpoint,
stays a full table device (it is on no hot path); the 16550's own read serves `LSR` and
`RBR`. A full table remains the normal way to write a new or board-specific device.

Also measured: a device helper called both from the op and from a table callback can
lose its inlining into the op (0.2 to 0.7 ns per access for the same source; the RTC's
`reg_read` and the VGA's `port_read`/`port_write` are `always_inline` for it); and the
tables' checks cost start-up time (about 1 % of a `-n 1` run of `x86_64-ref` and
`rv32-ref`, 30 us of an 8051 run with eleven table devices). The local APIC's EOI path
did not change: the APIC stayed hand-written.

**Measured by:**

- `tests/bench/regbench.c`, added in R0 against the unconverted tree so that the same
  source builds at every reference commit: per device type, ns per read and write of each
  register class (op and through the bus), per `save` and `restore` of the record, the
  16550's `LSR` + `RBR` pair, the PLIC's claim and complete, `rv32-ref`'s whole restore
  per execution, and a miniature UART as a table against its hand-written twin. Each
  stage added rows for its devices and compared with its reference commit: five
  interleaved rounds, best of each, pinned to one core.
- Placement told from cost: with unchanged code, op rows move by 0.1 to 0.4 ns and save
  rows of small devices by up to 25 % from layout alone. A difference counts only after
  it survives rebuilding both sides with `-falign-functions=64` (and loops and jumps) or
  a disassembly showing other instructions; every op row that moved in R3 to R7 was
  placement.
- The fuzz throughput suite as an A/B (its own 1.5x tolerance cannot see this): `havoc`
  executions per second of `rv32-ref`'s fuzz target, reference and new build
  interleaved, 15 to 20 rounds each, medians within 2 %, in every register stage
  (R3 to R7 ended between 0.993 and 1.010).
- An operating-system guest, an interrupt-heavy link test and the 8051 self-test where a
  stage's devices sit on them, A/B, within noise.

**Device pins** (stage R0, `309c6e6`): `tests/unit/test_device_pins.c` places each stock
device type with registers (the ten hand-written families included, and the example
board's `ext-id`) on a small sealed machine, drives it through a fixed script (every
listed offset, every size 1/2/4/8, aligned and not, each byte order a device offers;
the unlisted offsets; resets; time advanced between accesses; input pushed into stream
backends; lines and ports observed), and hashes what came back: values, statuses, line
levels, port calls, and the bytes of every save record taken along the way; it restores
each record into a twin that must save the same bytes, and runs every case twice for
determinism. The hashes are in `tests/unit/device_pins.txt`, rewritten only by hand
(`--write`). After R0 no stage changed the file. The pins hold the devices no identity row
reaches (ahci, nvme, ide, fdc, vga, lpt and virtio-net are placed only by `x86_64-test`
and `rv32-test` with options no row passes; acpi_pm only by the skills' fixture;
avr32_intc only on the AVR32 board, which no row runs). Peek is left out of the pins: it
was meant to change. Where a device kept its own peek or took the table's, a throwaway
harness compared the debugger's read with the guest's at every offset, size and byte
order in several states (R6a, R6b).

### 17.14 Settling the register inventory's questions

| # | Question | Answer, and how it was settled |
|---|---|---|
| 1 | Save layout | Declared by the table: default, explicit items, or kept (decision 1). Every converted stock device kept its own pair: a generated layout gave the same bytes and was slower each time (17.8, 17.13). The pins prove every record unchanged. |
| 2 | Hidden state | Stays in the device struct; save items can name hidden fields by `offsetof` in record order (17.8). Nothing moved in memory but the PLIC's arrays, now inline in its struct at the largest shape (about 6.7 KB), record unchanged. |
| 3 | Owners of shared state | One table per mapped device; a view's `base` points into the owner; the owner alone resets and saves (17.9). |
| 4 | Widths and lanes | The bus's units stay; the table has lanes by default, `WHOLE` for size-ignoring devices and slots; `write_masked` is the library's only in full table devices that name it; unlisted offsets follow `unlisted`. Where a device's own decode differs from the table's (the CLINT, the PIC32 controller, nvme at 8 bytes), the device's op serves the access (17.12). |
| 5 | Cost | Inside the device's op: no core change. The table's decode loses to hand code on hot registers (17.13), so stock devices keep their own ops in front (the checkpoint's rule). |
| 6 | Restore cost | Measured per device; never as fast as the hand-written restore, so every stock device kept its own (17.13). |
| 7 | Callbacks | Per register: read, peek, write-after-store with old, new and mask; a status refuses the access; a read with side effects needs `peek` or loses peek for that register alone. No per-field callbacks; `uam_regs_access_size` for the size. |
| 8 | Access kinds | Masks (`wmask`, `w1c`, `w1s`, `rc`, `sc`), storage none, integer or line, aliases; write-once, W0C and locks are callbacks (17.4). |
| 9 | Reset | Per-register value, `KEEP`, a table hook with the kind; a device that must act first keeps its op and calls the library's (17.5). |
| 10 | Arrays, banks, windows | Data: `count`/`stride`, a bank selector, an index/data window into a sub-table; used by the PLIC, ahci (port arrays `P[n].X`), virtio-net (queue banks), the I/O APIC, the RTC and the VGA (windows). |
| 11 | Mode-dependent layout | Conditions on device state, chained at one offset (the 16550's DLAB, the VGA's mono/colour ports); a layout fixed by a create parameter (pic32's two, acpi_pm's from the board, the PLIC's and ahci's counts) is a table the create function chooses or builds per instance. |
| 12 | Field names in tools | `--trace mmio` and its summary name the register; `dev`, `describe` and `bricks` show registers and fields; gdb and dumps read through peek; no name as input (17.10). Active-low fields take the `_N` suffix (`ERROR_N`, `INIT_N`). |
| 13 | describe and peek defaults | `uam_regs_describe` and `uam_regs_peek` for table devices; a device may keep its own `describe` (the 16550 does) and its own peek (the CLINT, the PIC32 controller, the i8237's second controller, the VGA), and `dev` shows its description and the listing. |
| 14 | Byte order | Fields are bit positions in the register value as the device sees it; lanes follow the device's order; the region's override applies as before (17.6). |
| 15 | Access record | No banking by master in the table: its two users stayed hand-written and name their registers alike for every accessor. |
| 16 | Which devices, which gate | All 23 families that fit (decision 2), in the narrow form after the checkpoint (17.16); every stage held to the gate, the device pins, regbench and the fuzz A/B. |
| 17 | PCI config space | Stays its own byte table and record; the CAM and ECAM build names from it when a tool asks (17.11). |
| 18 | `--mmio-rule` | Stays apart; its record did not move (17.11). |
| 19 | `sync` | The core's one call per access, as before; the table never calls it. |
| 20 | Views in no machine | `uam_reg_device_init` and `_fini`; named under the view's own name; found through the region that maps them (17.9). |

### 17.15 What did not move

The core's access path (`src/core/bus.c`), the `read`/`write`/`write_masked`/`peek`/`sync`
signatures, every device record's bytes, every device's create function's signature and
its line and port names, the order devices reset and save in, every converted device's
type name (it is in the brick list of every snapshot), and every behaviour the device
pins hash. The one change to the pins came before any conversion: the pins found
undefined behaviour in the IDE's 8-byte data read and the FDC's empty result (`c8f3e10`),
and the IDE's read outside a data-in phase now gives `0xFFFFFFFF` at every size (four
pin groups).


### 17.16 The conversion, family by family

**Accesses**: who serves a guest's accesses. **Own**: the device's own read and write
ops, for every reachable offset unless said; **table**: the library's. **Peek**: the
table's (`uam_regs_peek`) or the device's own, and why. **Save**: every stock device kept
its hand-written save and restore; the column says what a generated layout gave when it
was tried. Commits are on main.

| # | Family (types) | The table holds | Accesses | Peek | Save | Stage, commit |
|---|---|---|---|---|---|---|
| 1 | ipi (`uam,ipi`) | `DOORBELL[n]` as lines, built per instance | own (past the last doorbell: table, RAZ/WI) | table | kept; generated slower | R3 `a745ab0` |
| 2 | gptimer (`uam,gptimer`) | CTRL (EN edge callback), STATUS (W1C), LOAD (restart), COUNT (pure read callback) | table, `write_masked` the library's | table | kept; generated restore 45.9 vs 39.3 ns | R2a `4e029ca` |
| 3 | uart16550 (`16550a-uart`) | 12 registers on 8 offsets: direction pairs, the DLAB overlay, IIR's acknowledging read with a peek, FCR's clear, IER's edge; slots; `WHOLE`; both byte orders | own read for `LSR` and `RBR`; table for every other read and every write | table (all but `RBR`) | kept (FIFO); own `describe` | R2a `4e2aca5` |
| 4 | plic (`riscv,plic0`) | PRIORITY, PENDING, ENABLEn arrays, THRESHOLD and CLAIM per context (claim: read callback with a peek), built per instance; `WHOLE` | own; table only past the populated registers (RAZ/WI) | table | kept | R2b `9b295ee` |
| 5 | ioapic (`x86,ioapic`) | IOREGSEL (8 bits, `WHOLE`), IOWIN a window into ID, VER, ARB and `RTE[24].lo`/`.hi` (two views of a 64-bit store by `slsb`), EOI | own (IOREGSEL, IOWIN, EOI) | table | kept; generated restore slower | R2b `0ebcdcf` |
| 6 | port92 (`pc,port92`) | `PORT92` (RESET, A20) | own: offset and size ignored (reached at offsets 1-3 through the CAM's pass-through) | table | kept | R3 `ad0f58f` |
| 7 | postcode (`pc,postcode`) | `POST`, `KEEP` | own | table | kept | R3 `948130d` |
| 8 | smi-port (`pc,smi-port`) | `APM_CNT` | own | table | kept; generated slower | R3 `acde847` |
| 9 | debug-console (`debug-console`) | `DATA`, a pure constant read | own | table | stateless | R3 `a5c74d5` |
| 10 | lpt (`pc,parallel`) | DATA (0xFF under DIR), STATUS (constant), CONTROL (6 bits) | own (unlisted reads 0xFF, which RAZ cannot give) | table | kept; generated slower | R3 `4757ad9` |
| 11 | i8237 (`pc,8237-dma`, `-dma2`, `pc,dma-page`) | one table per controller over its state (ADDR/COUNT through the flip-flop with peeks, STATUS read-to-clear, the command ports, MASK); the second controller and the page bytes as stateless views (slots, `base`); write-only ports `OTHER` (0xFF) | own (all three) | table; the second controller's own (odd ports read 0xFF) | kept; generated not expressible | R4 `e287ecf` |
| 12 | mc146818 (`pc,rtc-cmos`, `-bank1`) | INDEX (NMI bit), DATA a window into the RAM table (time registers as pure callbacks, A with UIP, C read-to-clear with a peek, the RAM ranges `KEEP`); bank 1 as a view | own | table | kept | R4 `d991a44` |
| 13 | hpet (`ia-pc,hpet`) | CAP, GEN_CONF, GEN_INT_STS (W1C), MAIN_CNT (pure callback), `TIMn_CONF`/`TIMn_COMP[3]`, 64-bit with lanes | own; own reset op first, then the table's | table | kept; generated restore 99 vs 83 ns | R4 `eb43bf3` |
| 14 | acpi_pm (`acpi,pm-registers`) | built per instance from the board's layout: PM1 status/enable/control, PM_TMR (pure), GPE0 blocks; other offsets `OTHER` to the board's hooks; a layout with no block gets no table | own | table (refused at `OTHER` offsets) | kept; generated restore 48 vs 40 ns | R4 `5300231` |
| 15 | pci config (`uam_pci_func`) | names only, generated by the CAM and ECAM at a tool's request (17.11) | own (unchanged) | the bus's | kept | R7 `a562fe2` |
| 16 | ahci (`ahci`) | 7 global registers and 15 per port as arrays over `nports` (`P[1].CLB`), built per controller | own, with its own `write_masked` | table | kept; generated restore 242 vs 90 ns | R5 `022e75e` |
| 17 | nvme (`nvme`) | CAP, VS, INTMS/INTMC (W1S/W1C of one store), CC, CSTS, NSSR, AQA, ASQ, ACQ, the doorbell arrays, and the MSI-X table words and PBA as pure entries (17 entries); unlisted RAZ/WI | own | table (equal to a read at every 4-byte offset) | kept | R5 `3149fdd` |
| 18 | virtio_net (`virtio-net-mmio`) | 27 entries: queue registers banked by QueueSel, features by their selects, the queue addresses as `slsb` halves, InterruptACK an `ALIAS_CLR` of InterruptStatus, `MAC[6]`, NetStatus | own; Status 0 runs `uam_regs_reset` | table (equal to a read at sizes 1, 2, 4) | kept; generated restore 121 vs 102 ns | R5 `c1dba53` |
| 19 | clint (`riscv,aclint`) | `MSIP[n]`, `MTIMECMP[n]` (64-bit, lanes), MTIME (pure callback), built per instance | own | own read (17.12) | kept; generated restore 46 vs 38 ns | R6a `6eb3254` |
| 20 | avr32_intc (`avr32,intc`) | `IPR[n]`, `IRR[n]` (`KEEP`), ICR3..ICR0 (pure callbacks, the manual's order); `WHOLE`; big-endian; built per instance | own | table (equal everywhere) | kept; generated restore 150 vs 133 ns | R6a `de8f4a9` |
| 21 | pic32_intc (`pic32,intc`) | one of two templates per instance (24 or 29 entries): each register with its CLR/SET/INV aliases, INTSTAT and IPC as pure callbacks (their CLR/SET/INV names write-only), OFF on the variable layout | own | own read (17.12) | kept; generated not expressible | R6a `671049f` |
| 22 | mcs51 sfr-byte (`uam,mcs51-sfr-byte`) | `SFR`: `value & pins` (pure), write callback notifies the port, `KEEP` (the reset value is per instance, set by the hook) | own | table | kept; generated restore 22.7 vs 19.5 ns | R6b `4136c75` |
| 23 | mcs51 serial (`uam,mcs51-serial`) | SCON (fields), SBUF by direction | own | table | kept (FIFO) | R6b `77aa423` |
| 24 | vga (`vga`; `vga-memory` stays) | the I/O ports with the mono/colour overlay on MISC_OUTPUT, windows into the CRTC, sequencer, graphics and attribute tables, the DAC with auto-incrementing callbacks; other ports `OTHER` (0xFF) | own | own, new (`io_peek`; the table's refuses the 0xFF ports) | kept (scalars, files, VRAM) | R6b `e7ffa63` |

The hand-written families keep their decode, ops, reset and records; R7 gave the ten
with registers a names-only table through the `regs` op (decision 5). What they cannot
name is where the register an access reaches depends on state the access itself moves:
the name would be the next register's (17.27).

| # | Family (types) | Names | Not named | Commit |
|---|---|---|---|---|
| 25 | pci CAM/bus, ECAM, MSI-X | generated at ask (17.11); MSI-X through the capability; a function model's own registers from its `names` (`1730001`, ABI 55) | - | `a562fe2`, `1730001` |
| 26 | lapic (`xapic`, `xapic-window`, `x2apic-msrs`, `tsc-deadline-msr`; `apic-bus` has none) | the architecture's names, the ISR/TMR/IRR arrays, the x2APIC MSRs, `IA32_TSC_DEADLINE` | which APIC the window reaches (the names are the same) | `a74d14a` |
| 27 | ide (`ide-command`, `ide-control`, `ide-busmaster`) | the task file (the previous bytes by HOB), DEVICE_CONTROL/ALT_STATUS, the bus-master registers | command and PIO phases | `99b9f72` |
| 28 | fdc (2 types) | SRA, SRB, DOR, TDR, MSR/DSR, FIFO; DIR/CCR | the FIFO's command and result phases | `915e33d` |
| 29 | i8259 (3 types) | IRR or ISR by the OCW3 read select, IMR, the combined ICW/OCW write ports; ELCR1/2 | which ICW or OCW a write is | `a2d0b92` |
| 30 | i8254 (2 types) | `COUNTER0..2`, CONTROL_WORD (fields); NMI_SC at port 61h | the byte phase, latches, read-back | `80c20ea` |
| 31 | i8042 (2 types) | DATA; STATUS (read) / COMMAND (write) | the command phases | `9dcd4cd` |
| 32 | gic (2 types) | GICD_*, GICC_*; the distributor's built per instance on first ask | banking by CPU (the names are the same) | `233f874` |
| 33 | mcs51_timer | TCON, TMOD, TL0, TL1, TH0, TH1 with fields; its peek gives values | none | `73dccd5` |
| 34 | z80_ctc | `CH[0..3]` | control word, time constant or vector | `0b98d5c` |

Without registers, no table: cfi_flash, master-abort, test_finisher, unimp, unknown_mmio.

Outside `devices/`: the example board's `ext-id` is a full table device with the default
save (`951738f`); the skills' examples `soc_uart`, `soc_timer`, `soc_intc`, `soc_reset`
(explicit item layouts in the last two), `i801_smbus` and `pch_spi` are on the library,
with `device-anatomy.md`, the template and `check-layering.sh` (`325af41`). `nor_flash`,
`superio`, `ich9_lpc`, `reg_stride` and `master_abort_log` stay hand-written, as do the
test boards' devices and the unit tests' stubs (they test the bus contract).


### 17.17 The software float core: `include/uam/fp.h`

An author header for ISA modules (audience of 4.5). Implementation in `src/fp/`, built as
`libuam-fp.a` inside `libuam`: `fp_int.h` (the 128-bit helpers, the unpacked form, the
binary32/binary64 short paths and their rounder; not installed), `fp_core.c` (the format
table, reading a value, the NaN rules, the one rounder, add, subtract, multiply, divide,
square root, the fused multiply-adds, make), `fp_conv.c` (conversions, make-integral,
scale, exponent and significand, remainder, compare, min/max, class, quiet), `fp_arch.c`
(the five architectures' rule sets), `fp_elem.c` with `fp_elem_tab.h` (the 80-bit
elementary functions and their constants, F7). Pure integer C11, compiled with
`-mgeneral-regs-only` where the compiler takes it: no `float`, `double`, `long double`,
`<math.h>` or `<fenv.h>` in `src/fp/` or in any ISA module's FPU file (17.20).

```c
/* A value of one format. binary32: the bits in the low 32 bits of m. binary64: the bits
 * in m. x80: the 64-bit significand with its explicit integer bit (bit 63) in m, the sign
 * (bit 15) and the 15-bit biased exponent in se. Every bit a format does not use is 0 in
 * a result; in an operand it is ignored. */
typedef struct uam_fpv { uint64_t m; uint16_t se; } uam_fpv;

typedef enum uam_fp_fmt { UAM_FP_B32, UAM_FP_B64, UAM_FP_X80 } uam_fp_fmt;

/* An architecture's fixed rules. A const per architecture; the five below are the
 * architectures ember has, defined in the core (src/fp/fp_arch.c) so that the core's own
 * tests check each set. */
typedef struct uam_fp_arch {
    const char *name;
    uint8_t  nan;       /* enum uam_fp_nan_rule */
    uint8_t  snan;      /* enum uam_fp_snan_rule */
    uint8_t  tiny;      /* enum uam_fp_tiny_rule */
    uint8_t  imz_qnan;  /* 1: a fused multiply-add whose product is inf * 0 raises
                         * INVALID|INV_IMZ even when the addend is a NaN (quiet or
                         * signalling); the result is still the NaN the rule picks */
    uam_fpv  dnan[3];   /* the default NaN of each format, by uam_fp_fmt */
} uam_fp_arch;

extern const uam_fp_arch uam_fp_mips;    /* MIPS32 release 2 CP1, legacy NaNs */
extern const uam_fp_arch uam_fp_ppc;     /* PowerPC (classic and Book E FPU) */
extern const uam_fp_arch uam_fp_xtensa;  /* Xtensa floating-point coprocessor */
extern const uam_fp_arch uam_fp_sse;     /* x86 SSE/SSE2 */
extern const uam_fp_arch uam_fp_x87;     /* x86 x87 */

typedef struct uam_fp_ctx {
    const uam_fp_arch *arch;
    uint8_t  rm;        /* enum uam_fp_rm */
    uint8_t  prec;      /* x80 results of add, sub, mul, div and sqrt only: 24, 53 or 64
                         * significand bits, the exponent range staying the format's (x87
                         * precision control, which names these five operations); 0: the
                         * format's */
    uint8_t  ftz;       /* enum uam_fp_ftz_rule */
    uint8_t  daz;       /* a subnormal operand (an x80 pseudo-denormal too) is read as a zero
                         * of its sign; DENORMAL is still raised */
    uint8_t  wrap;      /* UAM_FP_WRAP_*: on an overflow (underflow) so enabled, deliver the
                         * result scaled by 2^-k (2^k) and rounded to the full range: k = 192,
                         * 1536, 24576 for binary32, binary64, x80 (IEEE 754-1985 7.3/7.4) */
    uint32_t flags;     /* out: ORed by every operation */
} uam_fp_ctx;
```

`rm` is `enum uam_fp_rm` (RNE, RTZ, RUP, RDN, RMM). The fixed rules: `nan` DEFAULT, FIRST
(the first NaN operand in the operation's order, quieted) or X87 (quiet over signalling,
then the larger significand, then the positive one); `snan` IEEE, LEGACY (MIPS) or NONE;
`tiny` BEFORE or AFTER rounding. `ftz` is OFF, TINY (SSE's FTZ with underflow masked) or
SUBNORMAL (MIPS FS); `wrap` holds `UAM_FP_WRAP_OVERFLOW` and `_UNDERFLOW`. The flag word
(`flags`, only ever ORed) has INVALID, DIVZERO, OVERFLOW, UNDERFLOW, INEXACT, then TINY
(tiny by the arch's rule, exact or not), ROUNDED_UP (PowerPC FR, x87 C1) and DENORMAL,
and the causes of INVALID set with it: SNAN, ISI, IMZ, ZDZ, IDI, SQRT, CVI, CMP, and
since step 4's work UNSUP (an x80 encoding the format does not define), REM and DOMAIN.
Since step 7, `uam_fp_arch` has one more fixed rule, `den`: ANY (DENORMAL for every
operation with a subnormal operand) or YIELD (SSE: only where no NaN operand, invalid
operation or division by zero takes precedence, and never under DAZ or for a conversion
to an integer; 20.5).

```c
/* `f` is the operands' format, `rf` the result's: a result is rounded once, to rf's
 * precision and exponent range (PowerPC's single-precision results of binary64 operands).
 * rf is no wider than f. A NaN result in a narrower rf keeps the top of the payload. */
uam_fpv uam_fp_add(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b);
uam_fpv uam_fp_sub(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b);
uam_fpv uam_fp_mul(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b);
uam_fpv uam_fp_div(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b);
uam_fpv uam_fp_sqrt(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a);
```

The fused multiply-add (`uam_fp_fma`, binary32 and binary64) takes `UAM_FP_NEG_PRODUCT`,
`_NEG_ADDEND`, `_NEG_RESULT` and `_ORDER_ADB` (NaN order a, d, b: PowerPC's frA, frB,
frC); `uam_fp_fma_scaled` multiplies the sum by `2^scale` before its one rounding
(Xtensa DIVN.S).

The rest of the header, in short (its comments give each rule in full):

- `uam_fp_rem` (exact remainder, nearest or truncated quotient, `*quot` the low three
  quotient bits; with `max_step` nonzero, one partial step when the exponents differ by
  more: the x87's FPREM/FPREM1 with 63), `uam_fp_round_int` (in `c->rm`, a zero keeping
  its sign, INEXACT only when asked), `uam_fp_scaleb`, `uam_fp_logb` (exact; zero gives
  -inf with DIVZERO), `uam_fp_significand` (with `logb`, FXTRACT).
- Conversions: `uam_fp_convert` (rounded, `prec` not applied), `uam_fp_widen` (exact, no
  context: a signalling NaN stays signalling, for PowerPC `lfs` and the x87's memory
  operands), `uam_fp_to_int` (1 to 64 bits, signed or not, in a given mode after scaling
  by `2^scale`; out of range, NaN or infinity saturates by sign with INVALID|INV_CVI and
  the module substitutes its architecture's value), `uam_fp_from_int`, `uam_fp_make`
  (`(-1)^neg * sig * 2^exp` rounded: constants and Xtensa's step seeds).
- `uam_fp_compare` (LT, EQ, GT, UN; signalling or quiet), `uam_fp_minmax` (the x86
  rule), `uam_fp_class` (pseudo-denormals are subnormal), `uam_fp_quiet`, and the inline
  `uam_fp_abs`, `uam_fp_neg`, `uam_fp_copysign` (no flags).
- The x80 elementary functions (F7, ABI 54): `uam_fp_x80_exp2m1`, `_ylog2x`,
  `_ylog2xp1`, `_atan2`, `_tan`, `_sincos`. Deterministic on every host; not correctly
  rounded and not the bits of any processor: the error is below one unit in the last
  place of the 64-bit significand over the x87's domains (and beyond them where the
  mathematical value exists). A result is rounded once, in `c->rm` at 64 bits (`prec`
  does not apply: the x87's precision control names only add, subtract, multiply, divide
  and square root), with the flags of that rounding and DENORMAL; a logarithm of a
  negative value or a trigonometric function of an infinity raises INVALID|INV_DOMAIN.
  `tan` and `sincos` set `*range` and return the operand unchanged when `|x| >= 2^63`.

**Inside.** One unpacked form for every format: a sign, an exponent and a 128-bit
significand in two `uint64_t` whose bit 0 is sticky. 128 bits hold a binary64 product and
its alignment with an addend, so the fused multiply-add is exact before its one rounding;
x80 has none (no ISA needs it; an x80 `fma` gives the default NaN with INV_UNSUP). One
rounder takes the target's precision and exponent range (binary32, binary64, x80 at 24, 53
or 64 bits; a subnormal x80 result at 24 or 53 bits keeps that precision's last place,
`8841209`), the mode, the tininess rule, `ftz` and `wrap`, and reports the flags. The
x87's and Xtensa's rounders were merged into it, neither kept.

**Short paths** (`91fd482`, after F2's first measurement put Xtensa at 2.1x to 2.8x its
old time): every binary32 and binary64 operation first tries its common case on the
packed bits in 64-bit words, rounded by `uam_fpi_round_short` to the general rounder's
bits and flags; special operands, `wrap` and `ftz` go the general way. fpbench, binary32,
ns per call: add 20.7 to 5.7, multiply 13.9 to 4.5, fused multiply-add 28.4 to 8.7,
square root 113 to 5.3, compare 8.3 to 2.1. x80 has short paths for make-integral,
scale, exponent and significand (`c64baf2`).

**The elementary functions** (`fp_elem.c`, `ac1f838`) use fixed-point Horner series in
128 bits after table-driven argument reduction (log2 by `1/c` at `c = j/256`; `2^x - 1`
by `x = n + i/64 + f`; atan by `c = j/64`; sine, cosine and tangent by `x * 2/pi` with
`2/pi` to 256 bits, exact, and a table of `sin` and `cos` of `j pi/128`), about 2^-118
relative before the one rounding. No 80-bit value below 2^63 lies closer than 2^-68.86 to
a multiple of `pi/2` in units of `pi/2` (`tests/fp/pi_distance.py`, from the continued
fraction of `2/pi`), so at least 124 bits of the reduced argument are right; a real x87
reduces with a 66-bit pi and gives other values for large arguments. The tables are
written by `tests/fp/gen_fp_elem_tab.py` and checked by the `fp-elem-tab` test.

**Portability.** The 64x64 multiply and 128-by-64 divide use the compiler's 128-bit
integer, and the leading-zero count its builtin, where they exist; with `UAM_FP_PORTABLE`,
or without them, all three are plain 64-bit C, and the test is built both ways (17.20).

### 17.18 What stays in each module

The core computes values and flags. The module keeps: decoding; its control and status
register and how flags accumulate there (MIPS Cause/Flags/Enables, PowerPC's FPSCR with
FX, FEX, VX, the nine VX bits from the `INV_*` causes, FR from `ROUNDED_UP`, FI from
`INEXACT`, FPRF from the class; x87 FSW and C0-C3; MXCSR; Xtensa FSR), each mapped from
the flag word by a table; traps and whether the destination is written; the
architecture's integer result on an invalid conversion; the exception precedence it
defines (SSE's DE after IE and ZE per element; an x87 stack fault suppressing the rest);
the estimate instructions' formulas; bit operations (abs, neg, copysign, fsel, moves);
x87 operand classes, read off the fields for speed (`4adea29`); and anything the
architecture leaves undocumented (Xtensa's division and square-root step instructions,
whose seeds and exponent steps stay module code, their arithmetic going through the
core).

### 17.19 Each copy, and what went

Lines before step 4 and at `c403987`.

| Copy | Parameters | What went | What stays |
|---|---|---|---|
| Xtensa, `xtensa_fpu.c` (668 to 463) | `uam_fp_xtensa`: `nan` DEFAULT, `snan` NONE, tininess before, `imz_qnan` 0, default NaN 0x7FC00000; MADDN at RNE with its flags dropped; DIVN.S as `uam_fp_fma_scaled`; FLOAT.S/TRUNC.S through `scale` | the module's rounder, adder, multiplier, fused multiply-add, conversions and `clz64`; the compares' own key order (the core's compare is cheap enough) | decode, FSR/FCR, the compares' predicates as masks over the core's outcome, the step instructions' seeds and exponent steps, UTRUNC.S's substitution |
| PowerPC, `ppc_fpu.c` (543 to 417) | `uam_fp_ppc`: `nan` FIRST (frA, frB, frC; `ORDER_ADB` for the multiply-adds), IEEE, before, `imz_qnan` 1, default NaN 0x7FF8000000000000; single results with `rf` B32; `wrap` from OE/UE (17.22) | `compute`, `host_rm`, every `fesetround`/`fetestexcept`, the round-to-odd single path, `fma`/`nearbyint` from libm | FPSCR logic, suppression under VE/ZE, the program exception, fsel, fctiw's 0xFFF80000 high word, fres (a correctly rounded single reciprocal) and frsqrte (square root then divide, two roundings) on the core |
| MIPS, `mips_fpu.c` (587 to 473) | `uam_fp_mips`: `nan` DEFAULT, `snan` LEGACY, before, default NaNs 0x7FBFFFFF / 0x7FF7FFFFFFFFFFFF; `ftz` SUBNORMAL from FCSR.FS | `d_arith`'s two evaluations, `widen`, the round-to-odd singles, every fenv call | decode, FCSR commit and traps, unfused MADD/MSUB/NMADD/NMSUB as two core operations, RECIP (`div`) and RSQRT (`sqrt` then `div`), the conversions' 0x7FFF.. result |
| SSE, `x86_sse_fp.c` (324 to 399) | `uam_fp_sse`: `nan` FIRST (first source, then second), IEEE, after, default NaNs 0xFFC00000 / 0xFFF8000000000000; `daz` from MXCSR.DAZ, `ftz` TINY from MXCSR.FTZ with UM set; the estimates always with `daz` and `ftz` | `arith_f`, `arith_d`, `fp_begin`/`fp_end`, the union `fv`, every host operation and cast | decode, MXCSR, DE's precedence, MIN/MAX (`uam_fp_minmax`), compare predicates, RCP/RSQRT formulas, the integer indefinite |
| x87, `x86_x87.c` (611, on `x86_f80.c` 574, to 775) | `uam_fp_x87`: `nan` X87, IEEE, after, default NaN the indefinite FFFF:C000000000000000 (and the B32/B64 ones for stores); `rm` from FCW.RC, `prec` from FCW.PC | `x86_f80.c` whole (the registers are `uam_fpv`; the 80-bit memory load and store, used by FXSAVE/FXRSTOR, the hart record and gdb, moved into `x86_x87.c`); the transcendentals' `long double` bridge (in `x86_x87_host.c` between F6 and F7, then deleted) | the stack, FSW/FCW/FTW, C0-C3, stack faults, FXAM, the instruction forms, FNSAVE/FRSTOR layouts |

Since F7 nothing in `src/`, `isa/`, `devices/`, `boards/` or `include/` includes
`<math.h>` or `<fenv.h>`, and `m_dep` left the top-level `meson.build`: the library, the
host loop and `uam-run` link no libm (the host loop's real-time pacing uses `double`
arithmetic, no libm function). Three unit tests compare against the host's own
arithmetic and link it: `test_f80`, `test_ppc_fpu`, `test_xtensa_fpu`.

### 17.20 Tests

- **The core's own vectors.** `tests/fp/gen_fp_vectors.py` computes results with exact
  rational arithmetic (square roots by integer square root at enough bits) when the tree
  is built: every operation of 17.17 in the three formats, five rounding modes, each
  architecture's set, `ftz`, `daz`, `wrap`, x80 at precisions 24, 53 and 64, operands from
  edge lists and a seeded generator (near-ties, near-overflow, near-underflow, subnormals,
  NaNs of both kinds, cancellation), a group aimed at the short paths' every alignment and
  carry, and 67 940 elementary-function vectors whose references narrow an interval until
  both its ends round alike: 592 344 vectors in all. `tests/unit/test_fp.c` checks result
  bits and the whole flag word (for the elementary functions: the correctly rounded
  result or its other neighbour, with that neighbour's flags) and prints a digest,
  `0x23bfe03ec4b7035c` at `c403987` (the elementary vectors' own: `0xb31712006b0e8dfd`).
  It runs as `fp` and as `fp-portable` (the core compiled with `UAM_FP_PORTABLE`), which
  must print the same digest. A digest moves only in a commit that adds vectors or changes
  a rule, vectors first: `0xbf62e6332cf25149` (F1), `0xdc463fe1c3b7c731` (the short paths'
  vectors), `0xecaf683dc06ec4d4` (the reduced-precision subnormals, F6),
  `0x23bfe03ec4b7035c` (F7), `0xd5f433f0c6945b5c` (the denormal rule of step 7,
  `3bed926`, 20.5). `fpbench` (`tests/bench/fpbench.c`) times each operation.
- **Each copy's own pins.** Before its conversion, each ISA got a per-instruction golden
  file recorded from the unchanged code, every instruction form in every rounding mode
  and control-register environment over the same operands, hashed per group, checking
  that nothing but the destination and the status register changes (`--write`, `--dump`,
  `--time`; rewritten only by hand):

  | ISA | Pins | Size |
  |---|---|---|
  | Xtensa | `xtensa_fpu_pin` (`7b6396a`); `xtensa_fpu` (33 450 vector checks, before step 4) | 140 groups, 2 695 496 cases, the toolchain's four division and square-root sequences included |
  | PowerPC | `ppc_fpu_pin` (`387f0c6`, environments clear, sticky, `vzx`, `oeue`); `ppc_fpu` (`ppc_fpu_golden.txt`, before step 4) | 578 groups, 3 604 968 cases; 7 002 080 |
  | MIPS | `mips_fpu` (the PIC32 generator's 2480 vectors through the helper, FR 1 and 0) and `mips_fpu_pin` (`68ab044`) | 1552 groups, 9 473 920 cases |
  | SSE | `x86_sse_fp` (`64f01ee`, through `x86_h_sse`: clear, sticky, daz, ftz, dazftz, unmasked) | 1512 groups, 8 113 128 cases |
  | x87 | `x87` (`e8e2bbf`, through `x86_h_x87`: per RC and PC; clear, sticky, unmasked, empty and full stack); `f80` (the 80-bit operations, digest 0x7ACC62C1699CACBF, and a bit-for-bit comparison with the host's x87 on an x86-64 host) | 5875 groups, 13 183 675 cases |

- **A conversion commit left its pins unchanged** (old deviations reproduced by explicit,
  commented steps); **each correction commit moved only its own cases**, re-recorded in
  that commit with the moved groups and case counts in its message (17.22).
- **No host float:** `tests/fp/no-host-float.sh` (suite `unit`) checks the sources
  (`src/fp/` and the five FPU files: no float type, no float header, no float builtin, the
  128-bit integer only behind its switch), the names `libuam-fp.a` needs (no software
  float call, no libm), and the library's disassembly (no x87 or SSE/AVX arithmetic or
  conversion on x86-64, no floating-point instruction on AArch64; register moves not
  counted, an AArch64 `fmov` with a general register included, `c403987`), after a
  positive control it must catch; since F7 also `x86_x87.c`'s object in `libuam-x86.a`.
- **A second host.** Every float stage ran its pins and the core's vectors on AArch64
  Linux (a cross build with `cross/aarch64-linux-gnu.ini`, run under user-mode
  emulation): the same golden files and digests. The old code's own pins already differed
  there for SSE (612 groups: the NaN chosen from two NaNs, the default NaN's sign,
  tininess, and the x86-64 host's inexact leak); after F5 both hosts agree.
- **Speed.** No bench runs float. Each conversion stage timed its helper over its pin
  (`--time`, interleaved, one core) before and after, bar 2x. Xtensa first missed it
  (2.1x to 2.8x) and the core gained its short paths; at the end: Xtensa 0.99x to 1.49x,
  PowerPC 0.13x to 0.89x, MIPS 0.07x to 1.43x, SSE 0.29x to 1.11x, x87 arithmetic at most
  1.77x (geometric mean about 1.2x; FSQRT 0.58x), the transcendentals all faster (F2XM1
  72 to 34 ns, FSINCOS 145 to 58 ns).

### 17.21 Settling the float inventory's questions

| # | Question | Answer, and how it was settled |
|---|---|---|
| 1 | Reference where the old result was host-dependent | The architecture's manual: SSE's NaN choice, default NaN and after-rounding tininess as the x86 manual defines them; the x87 transcendentals by decision 4. Results were checked against the host processor's x87 and SSE where it computes them (x86-64), not for the transcendentals. |
| 2 | Identical or corrected | Corrected (decision 3), each correction in a commit apart from the conversion; the ones the pins found beyond the plan were kept by the user (17.22). |
| 3 | Estimates | Values kept (correctly rounded, or two roundings: inside each architecture's error bound). SSE's estimates raise no flag and, as the manual states, read a subnormal operand as zero and flush a tiny reciprocal; they still follow MXCSR.RC (17.27). PowerPC's fres/frsqrte keep the module's formulas on the core. |
| 4 | Transcendentals | In integer software on the core, the last stage, below one ulp, deterministic, not bit-exact to a processor (decision 4), met in full: no part slipped. |
| 5 | Internal form | One unpacked form with a 128-bit significand and sticky bit; binary64 fma fits; no x80 fma; short paths in 64-bit words for binary32 and binary64. |
| 6 | Parameter model | Fixed per architecture (`uam_fp_arch`, five sets in the core): NaN rule, signalling convention, tininess, the inf*0+NaN case, default NaNs. Per operation (`uam_fp_ctx`): mode, precision, `ftz` (two rules), `daz`, `wrap` (two bits). Left to the module: status registers, traps, conversion results on invalid, precedence, estimates (17.18). |
| 7 | Flag interface | One flag word with the invalid causes (`INV_UNSUP`, `INV_REM` and `INV_DOMAIN` added to the plan's), `TINY`, `ROUNDED_UP` and `DENORMAL`; the module maps it by a table. Lazy flags are the F profile's (step 7). |
| 8 | Rounding modes | The four directed modes and ties-away; round-to-odd is not offered (its one use, PowerPC's and MIPS's singles through double, went). |
| 9 | Single precision | Native binary32 in the core; results of wider operands rounded once to `rf`. |
| 10 | Host float | None, enforced by `no-host-float`. |
| 11 | Trap-enabled results | The core reports; the module decides whether the destination is written. The core computes the exponent-wrapped result when asked (`wrap`); PowerPC uses it. The x87 and SSE flags were made right; delivering their unmasked exceptions is not in step 4 (decision 6). |
| 12 | Interface and speed | One function per operation with a context pointer; the F profile's fallback will call the same. Bar of 17.20, met after the short paths. |
| 13 | Tests | One exact-rational generator for the core; a per-instruction pin per ISA before its conversion; both hosts (17.20). |
| 14 | Gate coverage | Pins for MIPS, SSE, x87, PowerPC and Xtensa per instruction; Xtensa float stays outside the gate (no LX6/LX7 image); no identity row was added. |
| 15 | Host portability | No `__int128` or `__builtin_clzll` requirement; both paths tested. A 32-bit host is not a supported host for ember; the core does not stand in its way. |
| 16 | Formats beyond the old ones | None; min/max variants with the ISA that needs them. |
| 17 | Order | Xtensa, PowerPC, MIPS, SSE, x87 arithmetic, x87 transcendentals, as planned. |

### 17.22 Guest-visible changes

Every change a guest can see, by ISA. **Named**: listed by this section before the work.
**Found**: found during the work by a pin or by a check against the host processor or
the manual, landed in a commit of its own, reported, and kept by the user (2026-12-12 and
2026-12-13). Each commit's message gives the pin groups and cases it moves.

**Xtensa.** None: all 140 pin groups, the vectors and the self-tests unchanged
(`c0a571a`). ULT.S and ULE.S keep raising V on a NaN operand: the ISA reference manual
was not at hand to settle whether they are quiet (17.27). No gate row runs the Xtensa
FPU.

**PowerPC.**

- Found, `9a9f3e5`: an exact zero sum of opposite signs in a single-precision result
  rounding toward minus infinity is -0 (IEEE 754 6.3); it was +0 (the old code computed
  the single result toward zero in binary64 first). fadds, fsubs and the four
  single-precision multiply-adds: 7 840 pin cases, 3 318 `ppc_fpu` cases.
- Named, `af1e57b`: with FPSCR[OE] or [UE] set, an overflowing or underflowing result is
  delivered with its exponent adjusted by 1536 (double) or 192 (single), as the
  architecture defines, instead of as if masked. 19 instructions, not the 18 listed:
  fsqrts moves too (its binary64 operand may lie outside the single range). 64 124 pin
  cases, 225 662 `ppc_fpu` cases.
- Gate rows: none (the self-test sets FPSCR to 0). Non-IEEE mode stays unmodelled.

**MIPS.** The plan expected none.

- Found, `d8c043b`: the same zero sign in binary32 sums rounding toward minus infinity
  (-0, was +0): 5 378 cases.
- Found, `9a598ab`: a binary32 result that rounds up to 2^-126 is tiny (tininess before
  rounding, as MIPS defines it) and raises U when inexact; the old code's
  tininess-after-rounding came from a conversion the compiler had folded. 1 058 cases, 137
  of them now trapping with U enabled.
- FCSR.FS still flushes results only, not subnormal operands (17.27). Gate rows: the
  `pic32-selftest-mz` rows identical.

**SSE.** On an x86-64 host the conversion moved nothing (`f1c3100`); on an AArch64 host
three results became the architecture's (they had been the host's): the NaN chosen from
two NaN operands, the sign of the default NaN, and UE for results that round to the
smallest normal.

- Named, `ca789b5`: RCPPS, RCPSS, RSQRTPS and RSQRTSS raise no flag (the architecture
  lists none); they raised what a division does.
- Named, `69c319c`: DE (MXCSR bit 1) set for a subnormal operand when DAZ is clear, per
  element, after a NaN operand, another invalid operation or a division by zero in the
  same element, in the instructions whose exception list has it.
- Named, `1d5453d`: DAZ applied (every subnormal binary32 or binary64 source read as a
  zero of its sign, without DE), in the arithmetic, MIN/MAX, compares and conversions.
- Named, `f4d2141`: FTZ applied with UM set (a tiny result becomes a zero of its sign with
  UE and PE); with UM clear FTZ has no effect.
- Named, `45f784d`: no flag leaks from the helper's own code: CVTTSD2SI and CVTTPD2DQ out
  of range set IE alone (the x86-64 host had added PE).
- Found, `1070151`: CMPPS/SS/PD/SD take whether a quiet NaN signals from imm8 bits 2:0,
  as they take the predicate; bits 7:3 had made LT, LE, NLT, NLE quiet.
- Found, `f520abb`: RCP and RSQRT read a subnormal operand as zero and flush a tiny
  reciprocal to zero whatever DAZ and FTZ, as the manual states for them.
- Gate rows: none. An unmasked exception still raises no #XM (decision 6).

**x87 arithmetic.**

- Named, `c6c1cc3`: FADD, FSUB, FSUBR, FMUL, FDIV, FDIVR (every form) and FSQRT round in
  FCW.RC and to FCW.PC's 24, 53 or 64 bits (the reserved value as 64); FSCALE's
  subnormal results and FST/FSTP m32fp/m64fp round in FCW.RC; an exact zero sum of
  opposite signs is -0 rounding down. All had rounded to nearest at 64 bits.
- Named, `dee9204`: IE for invalid operations (inf-inf, 0*inf, 0/0, inf/inf, the square
  root of a negative, FPREM of an infinity or by zero, FSCALE's undefined cases),
  signalling NaN and unsupported operands, and ordered compares with any NaN.
- Named, `c20fc53`: DE for a denormal or pseudo-denormal operand of the arithmetic, the
  compares and an m32fp/m64fp operand, after IE, a NaN or a zero divide; not for 80-bit
  loads and stores, the integer stores, FCHS, FABS, FXAM.
- Named, `646b6a0`: OE, UE and PE for the arithmetic, FSCALE, FRNDINT and the m32fp/m64fp
  stores, and C1 when PE comes with a result rounded up (the integer stores too). An
  unmasked UE is reported as masked.
- Named, `7d426b2`: FPREM and FPREM1 do a partial step (C2 set) when the exponents differ
  by more than 63, reducing by 63 places.
- Named, `e5eda80`: FLD and the arithmetic with an m32fp/m64fp signalling NaN raise IE,
  and the x87's NaN rule then sees the operand as signalling.
- Found, `d9ca18a`: FRNDINT of a value that rounds to 2^63 gives 2^63 of its own sign
  (it gave the other sign); FISTP m64 stores the indefinite with IE for +2^63 and -2^63
  with PE for -2^63 (the reverse before).
- Found, `2e9de07`: ZE only for a finite nonzero number divided by zero (an infinity
  divided by zero raised it), and ZE for FXTRACT of a zero (which raised nothing).
- Found, `095e52a`: FCOM2 (DC D0+i) does not pop, FCOMP5 (DE D0+i) pops once (they
  popped once and twice). Found, `7c0a182`: FLDL2T, FLDL2E, FLDPI, FLDLG2, FLDLN2 round
  in FCW.RC (always to nearest before).
- Found, `d76089d`: a stack fault reports IE, SF and C1 alone, suppressing DE and ZE.
  Found, `8841209` (core): at precision 24 or 53 a subnormal result keeps that
  precision's last place (it could carry more bits).
- Gate rows: the identity gate moved once in step 4, here, as this section expected:
  `x86-selftest`'s final state digest (the x87 status word in its final hart state),
  with the console unchanged and the interpreter equal to the JIT. `x86-legacy`, `x86-smp` and
  `x86-smm-amd` did not move. A later stage's gate base must be `17eee69` or newer. An
  unmasked exception still raises no #MF (decision 6).

**x87 transcendentals.**

- Named, `a71a73a`: F2XM1, FYL2X, FYL2XP1, FPATAN, FPTAN, FSIN, FCOS and FSINCOS give the
  core's results instead of the host library's, rounded in FCW.RC, with PE, UE and C1
  as the core reports them. Every result that moved by more than one ulp was checked
  against the exact reference and the new one is right: the old ones ignored FCW.RC,
  lost accuracy for small arguments of F2XM1 and FYL2XP1, rounded FYL2X twice, gave the
  host's NaNs, and computed operands at or above 2^63.
- Named, `11d37a0`: FPTAN, FSIN, FCOS and FSINCOS set C2 and leave the operand in ST(0)
  (no push) when `|x| >= 2^63`; C2 was always cleared.
- Found, `3edf526`: they also report IE (signalling NaN, unsupported operand, a
  logarithm out of its domain, `0 * log2(0 or inf)`, `inf * log2(1)`, a trigonometric
  function of an infinity), ZE (FYL2X of zero, FYL2XP1 of -1, with a finite nonzero y),
  DE and OE.
- Gate rows: none.

**FBLD and FBSTP** stayed `#UD` here; clean-up stage 5 built them (packed BCD, exact
load, store rounded in FCW.RC with PE and C1, IE and the indefinite beyond 18 digits).


### 17.23 Stages

**Two tracks, landed one stage at a time on main, alternating.** The tracks touch
disjoint files and depend on nothing of each other; they ran one at a time because each
stage's gate is taken against the commit it starts from (`tools/identity.sh base REF`),
and so that each library was proven (R2a, R2b; F2, F3) before its track went wide.

Order, as planned and as landed: R0, R1, F1, R2a, F2, R2b, **checkpoint**, F3, R3, F4,
R4, F5, R5, F6, R6a, R6b, R7, F7 (2026-12-11 to 2026-12-13).

**Every stage passed:** `meson compile -C build`; `meson test -C build` (291 tests at
`e354881`; 303 Ok and 1 expected fail at `c403987`); `tools/identity.sh base REF`
identical but for the rows the stage listed (only F6 listed any); the device pins (from
R0 on) unchanged; the `headers` test. **Register stages also passed**
`skills/tests/run-tests.sh` (its fixtures place stock devices; 157 passed),
`regbench` and the fuzz A/B against REF (17.13). **Float stages also ran** their pins
and the core's vectors on an AArch64 build (17.20). Every
pin landed in its own first commit, recorded from the unchanged code; every correction in
a commit of its own.

| Stage | Commits | ABI | Outcome, and where it departed from the plan |
|---|---|---|---|
| **R0. Pins and bench** | `309c6e6` pins, `1c21252` regbench, `c8f3e10` | | Device pins and regbench on the unconverted tree. The pins found undefined behaviour in the IDE's 8-byte data read and the FDC's empty result, fixed before any conversion (four IDE pin groups, 17.15). |
| **R1. The library** | `0debcee` library and `test_regs`, `9aa969c` names in the trace, monitor and debugger, `2bbb8b3` docs, `fa31df5` ABI; `4f47e38` fast path for chains and slots, `04590a3` bench rows | 52 | `uam/regs.h`, `regs.c`, `regs_names.c`, the `regs` op, the two state calls. The header grew beyond 17.3's plan (17.3 lists what it has); the chain and slot fast path followed when the first measurement left direction pairs and slot-shifted devices on the engine. No device converted. |
| **F1. The core** | `f035dae` core, vectors, `no-host-float`, `30ca9fa` fpbench, `3559e4e` docs, `dfef9c9` ABI | 53 | `uam/fp.h`, `src/fp/`, `libuam-fp.a`; 370 894 vectors exact on x86-64, portable and AArch64. Beyond the plan: two flush rules, the fused multiply-add's NaN order flag, `wrap` as two bits, `fma_scaled`, `make`, `widen`, `INV_UNSUP`, `INV_REM`. Found PowerPC's zero-sign fault (settled in F3). |
| **R2a. Proving set, part 1** | `4e029ca` gptimer, `4e2aca5` 16550, `3bd6058` docs | | The gptimer as a full table device. The 16550 through the table alone cost 8 % of fuzz throughput, so its own read serves `LSR` and `RBR` (17.13); four trace expectations gained ` reg=NAME`. Generated save slower: both kept their own. |
| **F2. Xtensa** | `7b6396a` pin, `91fd482` core short paths, `c0a571a` conversion | | Stopped first on the 2x bar (the core's general path made Xtensa 2.1x to 2.8x slower); the user chose a speed pass on the core over relaxing the bar. With the short paths (vectors first: 521 864, digest `0xdc463fe1c3b7c731`) the conversion took 0.99x to 1.49x. Pin unchanged. ULT/ULE left open (no manual). |
| **R2b. Proving set, part 2** | `0a96b64` bench rows, `9b295ee` plic, `0ebcdcf` ioapic; `ec4e56a` | | Both through the table alone were slower on every hot register and the PLIC's not exact; both keep their own ops for every guest register. `ec4e56a` made an `EXPECT` cheap. |
| **Checkpoint** (2026-12-12) | | | The user decided "narrow conversions" (17.13, 17.26). No contract of 17.3 changed. |
| **F3. PowerPC** | `387f0c6` pin, `34e7f52` conversion, `9a9f3e5` zero sign, `af1e57b` OE/UE, `513e422` docs | | No core change; every group faster than the old code. OE/UE moved 19 instructions, not 18. |
| **R3. Small devices** | `7747c57` bench row, `a745ab0` ipi, `ad0f58f` port92, `948130d` postcode, `a5c74d5` debug-console, `acde847` smi-port, `4757ad9` lpt | | The first batch under the narrow rule; four devices ignore offset and size, which a table cannot say, so their ops serve everything. |
| **F4. MIPS** | `68ab044` pins, `0e549da` conversion, `d8c043b` zero sign, `9a598ab` tininess, `66a3d48` docs | | Two corrections where the plan expected none (17.22); FS against the manual left open. |
| **R4. x86 platform** | `7bbd345` bench rows, `e287ecf` i8237, `d991a44` mc146818, `eb43bf3` hpet, `5300231` acpi_pm | | PCI configuration names did not fit a device's static view and moved to R7. `--dump-mem`'s no-peek check moved from the HPET (now readable) to the local APIC. |
| **F5. SSE** | `64f01ee` pin, `f1c3100` conversion, `ca789b5`, `69c319c`, `1d5453d`, `f4d2141`, `45f784d`, `1070151`, `f520abb` corrections, `43239ef` docs | | AArch64 now matches x86-64; two corrections beyond the list (17.22). |
| **R5. Storage and network** | `b27ed2f` bench rows, `022e75e` ahci, `3149fdd` nvme, `c1dba53` virtio_net | | nvme lists its MSI-X table and PBA as entries instead of forwarding them by `OTHER` (with `OTHER`, peek refused 4049 of 4096 offsets). |
| **F6. x87 arithmetic** | `e8e2bbf` pin, `c64baf2` x80 short paths, `15a7c45` conversion (`x86_f80.c` gone), `8841209` core, `c6c1cc3`, `dee9204`, `c20fc53`, `646b6a0`, `7d426b2`, `e5eda80`, `d9ca18a`, `2e9de07`, `095e52a`, `7c0a182`, `d76089d` corrections, `4adea29` speed, `17eee69` docs | | The transcendentals moved to a fenced `x86_x87_host.c` until F7. Five corrections beyond the list and one in the core (17.22). The gate moved as expected (`x86-selftest`). Digest `0xecaf683dc06ec4d4`. |
| **R6a. Embedded interrupt controllers** | `141b186` bench rows, `6eb3254` clint, `de8f4a9` avr32_intc, `671049f` pic32_intc | | AVR32 checked by `test_avr32`, the pins and a peek harness: no AVR32 guest image exists (no toolchain). |
| **R6b. 8051 and VGA** | `d51cae8` bench rows, `4136c75` sfr-byte, `77aa423` serial, `e7ffa63` vga | | The VGA's I/O ports gained a peek. An 8051 run starts 30 us later (eleven tables checked at creation). |
| **R7. Names, skills, examples** | `a2d0b92`, `80c20ea`, `9dcd4cd`, `a74d14a`, `233f874`, `99b9f72`, `915e33d`, `73dccd5`, `0b98d5c`, `a562fe2` names; `42faa07` slot-lane names; `951738f` ext-id; `325af41` skills; `7db1706` bench rows; `ca74835` docs | | Names-only tables for the ten families and PCI names without a header change (17.11); `test_reg_names`. Not done in R7: `q35_mch`'s own names (a header change), made after step 4 in `1730001` (ABI 55, 17.27). |
| **F7. x87 transcendentals** | `ac1f838` elementary functions, `a71a73a` x87 on them (`x86_x87_host.c` and libm gone), `11d37a0` C2, `3edf526` IE/ZE/DE/OE, `3654e2d` docs, `c403987` | 54 | Below one ulp on all 67 940 vectors; 21 million random operands all correctly rounded; every transcendental faster than the host path. Digest `0x23bfe03ec4b7035c`. `c403987` fixed `no-host-float` for the AArch64 build. |

The ABI moved three times (R1, F1, F7), not twice: the elementary functions were new
calls. A follow-up on 2026-12-13 moved it to 55 (`1730001`: `uam_pci_func_ops.names`, 17.11). No stage moved the snapshot format; no struct an author embeds changed size, and
no create function changed. The docs (`docs/architecture.md`, the monitor, diagnostics
and ISA guides, the README) were brought up to date in the stage whose work they
describe; this section was brought up to date after the last stage.


### 17.24 Risks, and when a stage stopped

**Risks, and what became of them.** The gate does not see most of what converts: the
device pins did, and found two faults first (17.15); peek, left out of them, was compared
by a harness. The library grows a flag per quirk: it did not; after R1 it gained a fast
path, a cheaper `EXPECT` and the slot-lane naming rule, and every quirk stayed in its
device (17.12). The table or a generated restore is slower on a fuzzed device: both
materialised, and the escape planned for one device became the rule (17.13). FPU pins
written by the stage that converts their code: each landed first, from unchanged code,
and five were written, not three. An unreadable manual: Xtensa ULT/ULE and MIPS FS stay
open (17.27). Soft float slower than host float: in F2 (2.1x to 2.8x), answered by the
short paths; PowerPC, SSE and the transcendentals ended faster. The transcendentals'
accuracy: F7 landed in full. No AArch64 host: user-mode emulation served, and found one
fault of the checker itself (`c403987`).

**Where a stage stopped and came back to the user:** F2 on the speed bar (the core speed
pass); after R2b at the planned checkpoint (narrow conversions); F3, F4, F5, F6 and F7
each on changes beyond 17.22's list (each landed alone, all kept); R4 on PCI names, which
needed a contract change or R7's approach (R7's, no header change); R7 on `q35_mch`'s
names (a header change, not made). The stop rules were those of the plan: an unlisted move of the gate or a pin, a
contract change beyond what the proving set showed, a hot path outside its bar, a
renamed record, type, line or port, an FPU helper over 2x, a manual contradicting a
rule, or other bits on AArch64.

**What remains** is in 17.27; among it, behaviour no gate row sees (the Xtensa FPU, the
AVR32 board, the big-endian Xtensa board) and device behaviour pinned as it was, not
checked against manuals.


### 17.25 Departures from 6.1 and 6.4

- 6.1 names **write-once** as an access kind: here it is a callback (17.4); no stock
  device needs it.
- 6.1 promises **MMIO traces with field names**: traces print register names; fields are
  shown by `dev` and `describe` (17.10), where the value is at hand without a second
  access.
- 6.1's "save and restore come for nothing" holds for a full table device with the
  default layout (the example board's `ext-id`); every stock device kept its own save and
  restore (decision 1, 17.8).
- 6.1's tables that decode a device's accesses hold for a full table device; a stock
  device's table names, resets, peeks and lists, and its own ops decode (the checkpoint,
  17.13).
- 6.4 takes "the 80-bit format (from `x86_f80.c`)": the core generalised that file's
  scheme rather than keeping it, and the file is gone.
- 6.4's "no-denormal single precision" is the `ftz`/`daz` pair of the context.
- 6.4 calls the core "the reference for the F profile": its interface is fixed here, the
  profile is step 7's.
- 2.1's row on hosts was rewritten after step 4; 3.2's "four separate FPU implementations"
  and "no declarative register tables" describe the tree before step 4 and now say so, and
  6.1 and 6.4 each end with a pointer here.

### 17.26 Decisions

Decisions 1 to 6 were made by the user on 2026-12-11, before the work; the text built on
them. 7 to 9 were made during it.

1. The snapshot records of converted stock devices stay byte for byte. A table declares
   its save layout: by default the declared registers in order; a device may state its
   own order and widths, add hidden fields, or keep its hand-written save and restore
   while the table supplies decode, reset, peek and names. *Held; every stock device kept
   its own pair.*
2. Every stock family that fits a table converts in step 4 (the inventory's 1 full and 22
   table-plus-callbacks; PCI configuration space keeps its own table and gains names,
   17.11): the library first, then a proving set, then the rest in batches by family,
   each batch a stage. The 15 hand-written families stay hand-written. The skills' device
   template becomes table-based. *Held, in the narrow form decision 7 gives.*
3. The float core is correct as it lands: pure integer, no host float, no `__int128`
   requirement, the same bits on every host. Where the old result was right the new one
   matches it; where it was a deviation or host-dependent the new one is the
   architecture's, and each such change is listed with the gate rows it moves. *Held
   (17.22).*
4. x87 transcendentals are the last float stage: software on the new core, deterministic
   on every host, not promised bit-exact to any processor; the header says so. It can
   slip without holding the rest. *Met in full, not slipped: integer only, deterministic,
   argument reduction by the mathematical value of pi (2/pi to 256 bits), precision
   control not applied, error below one ulp; libm is gone from the library, and only
   three tests use it.*
5. The ten hand-written families that have registers a tool could name (the local APIC,
   the GIC, the PCI CAM with ECAM, the bus and MSI-X, the i8259, the i8254, the i8042,
   ide, fdc, the 8051 timer, the Z80 CTC) each get a names-only table
   (`UAM_REGS_DESCRIBE`, given through the `regs` op, 17.10) in stage R7, with no change
   to decode or record. The five with no registers (cfi_flash, master-abort,
   test_finisher, unimp, unknown_mmio) get none. *Landed in R7; the PCI names are built by
   the CAM and ECAM when a tool asks, without a header change; what cannot be named is in
   17.16 and 17.27.*
6. Delivery of unmasked x87 (#MF) and SSE (#XM) exceptions is not in step 4. Step 4 makes
   the flags right; delivering the exception is exception delivery in the ISA module, not
   arithmetic, and is later work (17.1). *Held.*
7. **Narrow conversions** (2026-12-12, at the checkpoint after R2b). The table loses to
   hand code on hot paths (17.13), so a stock device's table gives names, reset values,
   peek and debugger reads and the register listing, and the device's own read and write
   ops stay in front for every register a guest touches at run time; hand-written save,
   restore and describe stay unless a generated layout is byte-identical and not slower;
   no library speed pass. A full table device remains the normal way to write a new or
   board-specific device. Active-low field names take the `_N` suffix.
8. **The core's speed** (2026-12-12, when F2 stopped on the 2x bar): a speed pass on the
   core (the short paths of 17.17) rather than a relaxed bar.
9. **Every correction found beyond 17.22's list is kept** (PowerPC and MIPS zero signs,
   MIPS tininess, SSE CMPcc imm8 and the estimates' special cases: 2026-12-12; the x87's
   FRNDINT/FISTP at 2^63, ZE rules, FCOM2/FCOMP5, constants in RC, the stack fault's
   suppression, the core's reduced-precision subnormals, and the transcendentals'
   IE/ZE/DE/OE: 2026-12-13).

### 17.27 Open after step 4

What the stages recorded as left, and what a later reading found. None of it changes what
a guest sees today unless it is fixed; each fix is a gated change of its own.
Gone through again on 2026-12-27, at the end of the clean-up stage (12.1): what it closed is
taken out, and an entry marked *(not re-checked)* rests on the stage that wrote it (a time
measured then, a run not repeated, a document not at hand); the others were held to the
code by reading it.

**The register library**

- The fast path (17.13) serves no array, window, bank, alias, read-to-clear or
  self-clearing register, no constant without storage, no narrow or lane access to a
  wider register, no `write_masked` access and nothing through `uam_regs_access`, and no
  table without a direct map. Decision 7 left these on the engine; a speed pass is what
  a full table device on a hot path would need first.
- A generated save or restore lost to hand code on every device measured (17.13); not
  profiled *(not re-checked)*. The plan moves each field of a run through a byte loop
  (`put_le`/`get_le`) into or out of one `uam_state_put_raw`/`uam_state_take` block. A
  group cannot hold fields of two strides in one repeat, so the i8237's and the PIC32
  controller's records cannot be written as items.
- A save plan is compiled for every table that is not names-only, also when the device's
  brick names its own save and restore: memory and creation time spent for nothing on
  every stock device.
- The table checks and index cost start-up time (about 1 % of a `-n 1` run of
  `x86_64-ref` and `rv32-ref`, 30 us of an 8051 run); not profiled *(not re-checked)*.

**Devices**

- acpi_pm: when a board's layout makes blocks overlap, the later block is left out of the
  table (no names, no peek there); a layout with no block at all gets no table (no
  names, no peek, no listing).
- Names that cannot be given because the register an access reaches depends on state the
  access itself moves (17.16's "not named" column): naming by the written value, or
  before the access, would be a new rule of the `regs` op.
- The quirks of 17.12 are kept as they were.
- ahci: a hand-written port reset (`port_reset`, used by `uam_ahci_attach`) stands beside
  the table's reset hook, so a port's reset values are stated twice.
- The device pins hold every device's behaviour as it was before step 4; none was
  checked against its manual in step 4.

**Float, per ISA**

- Xtensa: whether ULT.S and ULE.S are quiet (the code raises V on a NaN operand, as the
  ordered compares do) is unsettled without the ISA reference manual *(not re-checked)*. No
  identity row runs the Xtensa FPU: the LX6 and LX7 self-test images need toolchains the
  build machine lacks, and the big-endian board has no row (the one Xtensa row is the
  LX106's).
- PowerPC: fres and frsqrte keep the module's formulas (a correctly rounded reciprocal;
  the reciprocal of the rounded square root, two roundings), inside the architecture's
  bound but not a processor's estimate tables; the non-IEEE mode (NI) is not modelled.
- MIPS: FCSR.FS flushes subnormal results only; whether it also flushes subnormal
  operands is unsettled without the MIPS32 manual *(not re-checked)*.
- SSE: RCPPS/RCPSS/RSQRTPS/RSQRTSS round their estimates in MXCSR.RC, which the manual
  says does not affect them (the results are inside the error bound); UE for an exact
  tiny result with UM clear follows the masked rule; DAZ is applied to the conversions
  to integers, not checked against a processor. #XM is not delivered (decision 6). FXSAVE
  writes an MXCSR_MASK of 0xFFBF, which says DAZ is not there, although it is implemented
  (`isa/x86/x86_helpers.c`, `h_fxsave`; found in the clean-up stage).
- x87: C1 is left as it was when PE is not raised; `fpu_ip` is never set and `fpu_dp` is
  set by every memory form; a partial FPREM/FPREM1 reduces by
  63 places, not checked against a processor's partial remainders; an unmasked UE is reported
  as masked and #MF is not delivered (decision 6). The transcendentals apply no precision
  control, reduce with the mathematical pi rather than a real x87's 66-bit pi, and were
  checked against exact references, not against a processor.

**Tests and tooling**

- `rv32-mips-gdb` failed once during R7 and passed when run again; not investigated *(not
  re-checked)*.
- The AVR32 interrupt controller was checked by `test_avr32`, the pins and a peek
  harness only: there is no AVR32 guest image (no toolchain), and no identity row runs
  the AVR32 board.

---

## 18. Step 5: caches kept across a switch, several translations per pc, the refill path

Section 5.2 says what the hart's memory caches are and why. This section says what was
written for step 5 of section 12, as sections 16 and 17 did for steps 3 and 4. It was
written on 2026-12-13 from the tree at `3f173bb` (ABI 55), an inventory of every cache a
change of address space or of mode throws away, and a sizing study on operating-system
workloads built for it (18.1; stage 0 brought the workloads into the tree, 18.5). The user
shrank the step after the study (2026-12-13) and accepted the rest on 2026-12-14; the
decisions are in 18.11, and the text cites them as decision 0 to 5. It replaces 5.2's
*tagged* brick and section 12's step 5 wherever they differ; 18.9 names each place.

Step 5 landed on 2026-12-14 and 2026-12-15 (18.7). The subsections are kept as the record
of what was specified, made true to the tree at `f210378` (ABI 58): where the tree departs
from the plan (a stage not built, a rule, a form, a measurement that changed the plan), the
text says what the tree has and why, and 18.9 lists every such departure. "Before step 5"
(18.2.1, 18.3.1, 18.4.1) describes the tree at `3f173bb`, and its file and line
references are to that commit; every other file and line reference is to the tree at
`62dfb2c` (the code of `f210378`, with comments brought up to date). What is left is in
18.12.

The step built three things: entries **kept** across an address-space switch where the
ISA proves them unchanged (x86-64, classic PowerPC and MIPS, a brick a board places);
**several translations per pc**, so processes running different code at one virtual
address stop evicting each other; and a cheaper **refill path**, MIPS first, without
changing what the guest sees. Full tagging (a guest ASID, PCID or PID, or an ember-side
space id, as a cache tag) is deferred until a board runs a busy multi-process operating
system (18.1).

### 18.1 What step 5 covers, and why it shrank

**Status.** Done, 2026-12-15, ABI 58 (55 before; 56 for the counters, 57 for
`uam_cpu_xlate_appeared_page`, 58 for the kept brick). Stages 0, 1, 2 and 4 to 9 landed on
main (`532ed87..f210378`, 18.7), with a stage 6b the plan did not have; stage 3 was not
built, because the counter it waited on was 0 on every workload. The snapshot format
stayed 4, no emitted instruction changed, and no default board's console, state digest or
instruction count moved. A pc keeps up to eight translations; a change of privilege or of
code key unlinks nothing; a MIPS TLB write changes only the pages it changed. A board may
place the kept brick on x86-64, classic PowerPC and MIPS harts (`uam_hart_set_caches`,
`--caches kept`): a switch then drops only what the ISA cannot prove unchanged, in the data
TLB, the ISA's walk cache and translated code, and keeps the direct links between blocks it
proves unchanged.

**The study.** Variants of the tree's operating-system workload (`tests/bench/os.c` on
x86-64, PowerPC and MIPS) with more processes, more frequent switches, private code and a
kernel that reloads the root at every entry; JIT, x86-64 host, medians of 15 interleaved
rounds, every round checked against the host build's output. "Share" is the fraction of
the guest's run time saved:

| Workload (switches per M guest instructions, x86 / PPC / MIPS) | x86-64 | PowerPC | MIPS |
|---|---|---|---|
| orig, the tree's workload (1.6 / 2.5 / 1.6) | perfect tag 12 %, kernel set kept 5 %, code kept 0 % | 9 %, 3 %, 0 % | no valid bound |
| m4: 4 processes (12 / 18 / 12) | 49 %, 21 %, 1 % | 42 %, 15 %, 1 % | no valid bound |
| h4: 4 processes, a yield every round (95 / 140 / 94) | 87 %, 35 %, 1 % | 82 %, 28 %, 3 % | no valid bound |
| kpti: the root reloaded at every kernel entry (247) | 88 %, 35 %, 1 % | | |
| h4p / h8p: private code at one address, against shared | 2.8x / 8.2x slower | 1.8x / 3.5x slower | 1.3x / 2.4x slower |
| a tag ORed into every inline probe, default boards | +1.0 % bench geomean (+3.7 % on MIPS), fuzz havoc -0.4 % | | |
| the fuzz throughput workload | 0 switches, 0 full changes | | |

How to read it:

- **Perfect tag** (no flush at the switch) is a bound only on variants with user data at
  disjoint virtual addresses, where no kept entry can be stale.
- **Kernel set kept** kept, at a switch, the current privilege class's data-TLB set and
  the translated code. It was correct on these workloads only because their kernel never
  touches user memory, and on x86 their kernel maps itself without global pages. It is
  therefore the upper bound of a rule ember cannot use (18.2.2), not what the global-page
  rule of item 1 delivers; that was measured in stage 7 on the workload with a global
  kernel (18.6). A guest that keeps its kernel non-global (the kpti variant, any kernel
  with page-table isolation) gains nothing from item 1 on x86-64.
- **Code kept** kept only translated code and links: 0 to 4 % everywhere.
- **MIPS gives no bound:** a run that skips the switch flush executes other instructions
  (h4 with disjoint data: 212 913 474 against 212 726 221), so it is not a run of the same
  guest (18.4.1).

Stage 0 measured the same switch rates on the variants in the tree, and private code
against shared within 10 % of the study (x86 2.85x / 8.17x, PowerPC 1.75x / 3.43x, MIPS
1.30x / 2.37x).

**What follows from it.** A full tag pays only far above the switch rates ember runs today
(1.6 to 2.5 per M on the tree's workload, 12 to 18 on a busy system), costs about 1 % on
every default board unless its emission is per board, and needs an id allocator, wrap
rules and a second generation counter. Much of the gain that a realistic layout can reach
(the kernel's mappings) needs no tag, only a proof that an entry is the same in the next
space. The two other losses the study found have nothing to do with switches: one
translation per pc (h4p, h8p), and on MIPS the refill handler's page invalidations and
privilege changes.

**In step 5, as landed:**

- the **kept** brick of the hart's memory caches (18.2): on x86-64, classic PowerPC and
  (stage 8, 18.4.5) MIPS an opted-in hart drops, at a switch, only the data-TLB and
  walk-cache entries its ISA cannot prove unchanged, and (stage 9) keeps translated code
  and the direct links between blocks found through unchanged scopes; a hart setter, an
  ISA capability, a fit check;
- **several translations per pc** in the translation cache of every hart (18.3), eight at
  most, a change to the default hart;
- **link epochs per privilege key** and **refill invalidations that name only what
  changed** (18.4), changes to the default hart, motivated by MIPS and generic. **Failed
  fetches recorded by page** (18.4.4) were not built: the counter that was to show them
  worth it (`pages-unbounded`) was 0 on every variant;
- the study's workloads in `tests/bench`, short self-checking variants in the firmware
  tests and the identity gate, its counters as `--stats` fields, and a check that emitted
  code did not change (18.5);
- the AVR32 `tlbr` fix (18.10).

**Not in step 5:** a cache tag of any kind (guest ASID, PCID, PID or an ember space id);
x86 PCID, `INVPCID` and CR3 bit 63 (PCIDE stays settable, `x86_msr.c:134`, every CR3 load
still drops every non-global entry, which the architecture always permits, and on a kept
hart CR4.PCIDE cleared is a full change, 18.2.3); Book E (its `tlbwe`, `tlbivax` and PID
writes stay full changes, `ppc_booke.c:382-386`, `:979-985`; decision 5); ARM's ASID and
nG, AVR32's ASID, Xtensa; shared translations and translations by content (step 12).

**Deferred, and what reopens it.** Tagging is reopened when a board, in or out of the tree,
runs a multi-process operating system that the `--stats` counters of 18.5 show above 50
switches per M guest instructions with the kept brick placed; or a kernel that maps itself
non-global (page-table isolation, where the kept brick keeps nothing on x86-64: the kpti
variant shows it, kept and flushed alike, 18.6); or a guest whose processes share no
kernel mapping at all. The figures above are the starting point.

**Three rules held in every stage, beside those of section 1:**

- **No emitted instruction changes.** Neither JIT emits a byte more or less for any board,
  opted in or not: the data probe, the code probe and the chain are as at `3f173bb`, which
  the emitted-code check (18.5) showed at every stage (at stage 4 its `.size` files moved
  because fewer blocks were translated; every `.code` file stayed). Every new field of a
  struct native code addresses (`uam_cpu`, `uam_jit_ctx`) is appended after every field
  it addresses, so no displacement moves; what is new lives in C on slow paths: the
  data-TLB fill, the switch, the block lookup after a miss, the epoch change, and one test
  of a mode byte at the top of the three ISAs' translate (18.2.5).
- **No guest-visible change on a default board, and no instruction count moves.** Items 2
  and 3 change the default hart; each is a change of what ember caches, never of what it
  translates, and each stage showed it on the identity gate, on the instruction counts of
  every OS variant (interpreter and both JITs) and on the host checksum.
- **The state stream does not move.** No cache content, scope, epoch value or candidate
  list is saved; the snapshot format stays 4; restore drops what it dropped before
  (`snapshot.c:1365-1380`).

### 18.2 Item 1: the kept brick

#### 18.2.1 Before step 5

- A switch is a full change on both ISAs: an x86 CR3 load (`x86_system.c:892-896`) or a
  task switch with a new CR3 (`x86_task.c:288-292`) calls `x86_tlb_flush` and
  `uam_cpu_xlate_changed`; a PowerPC `mtsr` (`ppc_system.c:575-579`) or `mtsrin`
  (`:645-652`) calls `ppc_tlb_flush` and `uam_cpu_xlate_changed`, even when the value
  written equals the old one.
- `uam_cpu_xlate_changed` (`cpu.h:410-416`) moves `xlate_gen`, clears `xlate_tables`,
  empties every data-TLB set (`uam_cpu_dtlb_flush`, `cpu.h:378-384`) and requests an exit.
  The link epoch moves with `xlate_gen` (`jit.c:1340-1353`), and every mapped block is
  revalidated at its next lookup through `block_still_mapped` (`run.c:64-81`,
  `tcache.c:176-182`).
- The x86 walk cache (256 entries, `isa/x86/x86.h:366-373`) is stamped with `xlate_gen`
  (`x86_mmu.c:159`, `:183`), so a move empties it; `x86_tlb_flush` also clears it
  (`x86_mmu.c:23-28`). The x86 walk does not read PTE.G (`x86_mmu.c:54-136`).
- The PowerPC software TLB (256 sets each side, `ppc.h:173-185`) is keyed by page and
  problem state only (`ppc_mmu.c:130`); `ppc_tlb_flush` empties it (`ppc_mmu.c:30-34`).
- On h4 a switch discards about 650 data-TLB entries, 91 to 100 % of all fills land within
  10 000 instructions of a switch, and each fill costs an ISA walk.

#### 18.2.2 What makes an entry the same in the next space

An entry may survive a switch only if ember can show, from state it holds and memory it
reads, that a translation made now would give the same answer, and the architecture says
the switch does not oblige the processor to forget it. Three candidates were examined:

- **The kernel's privilege class** (the study's "kernel set kept"): rejected. A kernel
  reads user memory in kernel mode (a copy from user space, a signal frame), so the
  kernel's set holds the old process's user pages; keeping it gives the new process the
  old one's pages. It was correct on the study's workloads because of what their kernel
  touches, not by proof.
- **PowerPC segments and BATs:** an effective address translates through its BAT if one
  matches (`ppc_mmu.c:160-172`), else through `sr[ea >> 28]` and the hashed table
  (`ppc_mmu.c:174-199`). An answer therefore depends on one segment register, the BATs,
  SDR1, the table and MSR (in the privilege key). A write of segment register n that
  changes its value can change only answers in segment n; one that writes the same value
  changes nothing. The architecture's TLB is tagged by VSID and `mtsr` invalidates nothing
  in it, so a guest cannot rely on an `mtsr` to refresh an edited PTE (it must `tlbie`, as
  `ppc_mmu.c:18-24` states).
- **x86 global pages, with the path proved:** the architecture lets a CR3 load keep an
  entry whose leaf has G with CR4.PGE set, and only those; a non-global PTE edited and
  followed by a CR3 load must be seen new, so nothing non-global can be kept, whatever
  ember proves about the tables. G alone is the guest's promise that the page is mapped
  alike in every space. Ember does not take the promise: it keeps a global entry only if
  the new root reaches the same table above it (18.2.3), so a guest that maps a "global"
  page differently in two spaces gets the new space's mapping, as a flushed hart does.

Stage 8 added a third ISA by the same test (18.4.5): a MIPS answer that reads no TLB entry
or reads a global entry does not depend on the ASID, so an ASID change need not drop it
unless an entry of the new ASID now shadows it.

#### 18.2.3 Design

**Scopes.** An ISA that can keep gives every translation a *scope*: a number 1..64 naming
the part of its translation state the answer depends on, or 0 for "any change drops it".
A switch names the scopes it changed; entries of other scopes stay. The core knows nothing
of segments, global pages or ASIDs.

- **PowerPC classic:** scope n + 1 for an answer through segment register n (1..16);
  scope 17 for a BAT answer and for an answer with translation off (neither reads a
  segment register; `PPC_SCOPE_SEG`, `PPC_SCOPE_REGS`, `ppc.h:188-189`). A write of
  segment register n with a new value changes scope n + 1; with the same value it changes
  nothing (`sr_write`, `ppc_system.c:562-582`). BAT and SDR1 writes, `tlbia`, reset and
  restore stay full changes; `tlbie` stays a page change, broadcast
  (`ppc_system.c:681-696`); MSR[IR/DR/PR] stay in the privilege key.
- **x86-64:** scope 0 for every answer but a global one (leaf G with CR4.PGE set, paging
  on). A global answer belongs to its *region*: the 1 GiB of `va >> 30` under 4-level and
  PAE paging, the 4 MiB of `va >> 22` under 32-bit paging (`keep_region_of`,
  `x86_mmu.c:257-263`). The ISA keeps a table of up to 64 regions per hart
  (`x86_state.keep_region`, `x86.h:470`, not saved), assigned as global answers arrive;
  the scope is the region's slot + 1, or 0 when the table is full (`keep_scope`,
  `x86_mmu.c:265-277`). At a CR3 load (`x86_cr3_load`, `x86_mmu.c:386-417`, for `mov` to
  CR3 and for a task switch that loads CR3, `x86_task.c:288-289`) the ISA reads, for each
  region in the table, the path above it under the old and the new root
  (`keep_path_same`, `x86_mmu.c:358-384`): 4-level, the PML4E's P, RW, US and XD bits and
  the whole PDPTE; PAE, the PDPTE; 32-bit, the PDE. A region whose path differs, or is
  not present, is a changed scope; so is scope 0. Equal paths reach the same physical
  table with the same inherited permissions, so every translation below is the same at
  the switch. A load that changes every region held (none is held under a kernel that
  maps nothing global) is a full change. CR4.PGE, PAE, PSE, SMEP, SMAP, LA57,
  CR0.PG/PE/WP, EFER.NXE, SMM entry and RSM, the SMRAM setters, A20M, INIT, SIPI, reset
  and restore stay full changes (`x86_system.c:811-814`, `:903-913`;
  `x86_smm.c:396-398`, `:436-438`), and so, on a kept hart, is CR4.PCIDE cleared, which
  the architecture says invalidates global entries too (`x86_system.c:906-909`). A
  walk-cache flush (`x86_tlb_flush`, `x86_mmu.c:37-44`) empties the region table; the
  full changes that do not flush the walk cache leave it (18.12). `INVLPG` stays a page
  change (`x86_system.c:946-949`), which drops a global page like any other.
- **MIPS** (stage 8, 18.4.5): scope 1 for an answer that reads no TLB entry, scope 2 for a
  global entry's, 0 for an entry of the current ASID (`MIPS_SCOPE_UNMAPPED`,
  `MIPS_SCOPE_G`, `mips.h:192-193`).

**The core call,** beside `uam_cpu_xlate_changed` and `_page` (`include/uam/cpu.h:461-467`):

```c
/* The ISA's translations of the scopes in `scopes` changed (bit n - 1: scope n), and
 * those of scope 0 (isa.h, uam_xlate.scope); the rest still hold. On a hart whose caches
 * are kept (hart.h): xlate_gen moves and an exit is requested as by
 * uam_cpu_xlate_changed, the data-TLB entries of those scopes go and the others stay,
 * and xlate_tables stays as it was. On any other hart: uam_cpu_xlate_changed. The ISA
 * drops its own walk cache by the same rule. */
void uam_cpu_xlate_changed_scopes(uam_cpu *cpu, uint64_t scopes);
```

Appended to `uam_xlate` (`include/uam/isa.h:115-120`), and to the end of `uam_cpu`
(`include/uam/cpu.h:334-343`, after the counters of 18.5):

```c
    /* The part of the ISA's translation state this answer depends on, for a hart whose
     * caches are kept: 1..64 in the ISA's own numbering, or 0 for an answer every change
     * drops (uam_cpu_xlate_changed_scopes). Read on such a hart only: an ISA that keeps
     * nothing leaves it 0, and one that keeps may leave it as it found it on any other hart
     * (classic PowerPC, x86 and MIPS set it only on a kept hart). */
    uint8_t  scope;
```

```c
    uint8_t              *dtlb_scope;    /* kept harts: the core's keep state, NULL on others */
    uint64_t              dtlb_scopes;   /* the scopes some entry holds (bit n - 1: scope n) */
```

`dtlb_fill` (`jit.c:81-120`) notes the scope beside the entry when `dtlb_scope` is set
(`uam_cpu_keep_note`, `jit.c:110-111`). `dtlb_scope` points at the first member of the
core's keep state (`cpu.c:93-134`), 41 KiB per kept hart: a scope byte per data-TLB entry
and a list per (set, scope) threaded through the entries (a next and a previous position
per entry, a head per list), so a scoped change (`uam_cpu_xlate_changed_scopes`,
`cpu.c:316-362`) walks the entries of the changed scopes and of scope 0 in each set that
is not clean, and nothing else. A list cannot overflow. A set left empty is marked clean;
`dtlb_scopes` is rebuilt from the lists that are not empty, with every bit set while an
entry of scope 0 is held (scope 0 has no bit of its own); a change of scopes no entry
holds keeps every entry and visits none. A full flush zeroes `dtlb_scopes`
(`cpu.h:419-426`), and the first kept fill after it empties every list; a set handed to
another class empties its lists (`jit.c:173-174`); a bus change flushes the whole data TLB
(`run.c:1155-1161`). **Loose:** from a fill of scope 0 into a data TLB that holds nothing
until the first fill of another scope, no list is kept and `dtlb_scopes` stays 0, so a
hart that keeps nothing (a kernel mapped non-global, the kpti variant) pays nothing per
fill; a scoped change then drops every entry, and that first fill puts the entries held on
their sets' scope-0 lists. A scoped change leaves `xlate_tables` as it was (no entry
records where its answer came from; left set, a restore drops more).

The ISA's walk cache follows the same rule. x86: an entry gains its scope (a byte in the
padding of `x86_tlb_ent`, `x86.h:373`); after the scoped change moves `xlate_gen`, the ISA
restamps with the new generation every entry of the old one whose scope stays (256
entries, `x86_mmu.c:408-416`). PowerPC: a changed segment drops the software TLB's entries
of that segment that did not come from registers (`ppc_tlb_flush_segment`,
`ppc_mmu.c:43-53`). MIPS has no walk cache: its TLB is registers.

**Translated code** (stage 9). The scoped change still moves `xlate_gen`. The keep state
holds a clock that moves at every scoped change, the clock of the last change of each scope,
and a floor set when a scoped change finds `xlate_gen` moved by any other change since the
last one (`cpu.c:125-133`). A translation-cache entry whose pages a lookup on a kept hart
found where its code was fetched from, every page through a scope other than 0, records
those scopes and the clock (`uam_tc_entry.ksc`, `kstamp`, `tcache.c:26-30`). While every
change of translation since has been a scoped change of other scopes
(`uam_cpu_keep_holds`, `cpu.c:182-191`), the lookup returns it with no translation
(`find_slow`, `tcache.c:272-279`). This is the plan's `xlate_kept_gen` as a clock per scope
in the keep state: no field of `uam_cpu` was added for it, and the ABI did not move. Links:
at a base-epoch move caused by `xlate_gen` alone, on a kept hart, a direct link stays if the
blocks at both its ends are such entries (`uam_tcache_kept`, `tcache.c:202-206`;
`jit.c:1497-1515`); the jump table and the computed-exit slots die with the epoch as on
any hart. This is a departure from the plan, which had every link die with `xlate_gen`
(18.9). A lookup returns, for a pc, key and pages, one entry, so a kept link goes where the
lookup would; a code write, a drop or a flush moves the cache's generation, and then every
link dies.

**Who opts in, and how.** A hart parameter set before sealing, like its byte order
(`hart.h:225-233`), named after 5.2's table of the hart's memory caches
(`include/uam/hart.h:234-245`):

```c
/* How the hart's memory caches meet a change of address space (REDESIGN 5.2, 18.2):
 *   UAM_CACHES_FLUSHED  a switch empties the data TLB and the ISA's walk cache (default)
 *   UAM_CACHES_KEPT     a switch drops only what its ISA cannot prove unchanged
 * A kept hart is the processor's TLB as its architecture describes it: a guest that
 * edits a mapping and relies on a switch, not the architecture's invalidation, to see
 * the edit may see the old mapping, as on the processor; a flushed hart shows the new.
 * Before sealing; UAM_ERR_SEALED after it. Sealing refuses KEPT on a hart whose ISA cannot
 * keep (isa.h, keeps_scopes), naming the hart and its ISA. Not in a snapshot: parameters
 * are not compared (4.9) and caches are not state. */
typedef enum uam_hart_caches { UAM_CACHES_FLUSHED, UAM_CACHES_KEPT } uam_hart_caches;
uam_status      uam_hart_set_caches(uam_hart *h, uam_hart_caches c);
uam_hart_caches uam_hart_caches_of(const uam_hart *h);
```

```c
    /* Optional: whether a hart of this ISA, as its model was sealed, gives scopes and
     * calls uam_cpu_xlate_changed_scopes at its switches (UAM_CACHES_KEPT, hart.h). NULL:
     * never. */
    bool       (*keeps_scopes)(const uam_cpu *cpu);
```

x86 answers yes; PowerPC answers yes for the classic models and no for Book E; MIPS yes
for every model, the fixed-mapping ones included. Sealing asks it at the fit step
(`seal.c:389-394`) and allocates each kept hart's keep state before its reset
(`seal.c:798-801`). The runner has `--caches kept|flushed` (every hart; refused with the
fit line on an ISA that cannot keep; `runner.c:667-672`). Each of the three ISAs keeps a
mode byte (`xmode`) in its state, set at reset from `cpu->dtlb_scope`, and its translate
tests it once (`x86_mmu.c:598-604`, `ppc_mmu.c:234-247`, `mips_system.c:420-426`): a
flushed hart takes the translate it took before scopes, which sets no scope (PowerPC's is
byte-identical to that of `2b05f70`, x86's `xlate` to that of `f2a5a24`), and a kept hart
takes a copy that sets one. At every switch site a flushed hart takes the path it took
before step 5: `uam_cpu_xlate_changed_scopes` is not called.

#### 18.2.4 Correctness, by guest action

The invariant: on a kept hart, every data-TLB and walk-cache entry, and every block found
with no new translation, gives what a translation made now would give, or what the
processor's own TLB is allowed by the architecture to still give after the guest's last
invalidation. That second clause is the class of staleness that existed before step 5,
between INVLPG or `tlbie` points, on every hart; step 5 adds no other (decision 1). Since
stage 9 it covers translated code as well as data on a kept hart (18.9).

| Guest action | Flushed hart | Kept hart |
|---|---|---|
| x86 CR3 load, PGE clear | full | full (no region is held) |
| x86 CR3 load, PGE set | full | scope 0 (every non-global entry) and every region whose path differs; full if that is every region held |
| x86 CR3 load of the same value | full | as any CR3 load: non-global entries go, as the architecture requires |
| x86 task switch with a new CR3 (`x86_task.c:288-289`) | full | as a CR3 load |
| x86 CR4.PGE set or cleared, any other CR4 paging bit | full | full; the region table is emptied |
| x86 CR4.PCIDE cleared | nothing | full |
| x86 INVLPG of a global page | page | page: dropped in every set and scope, and from the walk cache |
| x86 a global PTE edited, no INVLPG, then CR3 loaded | the new PTE is seen | the old may be seen, by data and by code, as on the processor (decision 1) |
| x86 a non-global PTE edited, then CR3 loaded | the new PTE is seen | the new PTE is seen (scope 0 dropped) |
| x86 a page mapped "global" differently in two spaces | the new space's | the new space's when the paths differ; when they are the same the tables are the same |
| x86 SMM entry, RSM, SMRAM and SMRR setters, A20M | full | full |
| x86 CR0.PG/PE/WP, EFER.NXE, LMA | full | full |
| PowerPC `mtsr`/`mtsrin`, new value | full | segment n: its data-TLB and software-TLB entries; BAT entries in it kept |
| PowerPC `mtsr`/`mtsrin`, same value | full | nothing |
| PowerPC BAT, SDR1, `tlbia`, reset | full | full |
| PowerPC `tlbie` | page, every hart | page, every hart |
| PowerPC a PTE edited, no `tlbie`, then `mtsr` of another segment | the new PTE is seen | the old may be seen, by data and by code, as the architecture allows (decision 1) |
| MIPS EntryHi ASID changed (`mtc0`, a debugger's write, `tlbr`) | full | scope 0, and a page change for each page of an entry of the new ASID that comes before a global entry over that page in `tlb_match`'s order, valid or not; full if that entry is of larger pages |
| MIPS TLB write | page changes (18.4.3) | the same |
| MIPS `Status.ERL`, reset | full | full |
| snapshot restore, fuzz restore | full unless nothing moved (`snapshot.c:1373-1380`) | the same: x86 paging and the hashed table set `xlate_tables`, so a restore is full and empties the region table |

Instruction counts cannot move on a guest that keeps its architecture's rules: on x86 and
PowerPC a miss is a walk, not an exception, so whether an entry was kept or refilled
changes only host work; on MIPS the TLB is registers and the rule above is exact (a kept
MIPS hart answers as a flushed one for every guest, 18.4.5). Every stage's runs showed it:
the 19 OS variants kept and flushed, on the interpreter and the JIT, give the same counts.

**Interpreter and JITs.** The interpreter has no data TLB; it translates every access
through the walk cache (`execops.h:42-98`), which keeps by the same rule, and it shares
the translation cache with the JIT, so a kept block and a kept entry give the same answer
on both, for every guest that invalidates as its architecture requires (what
`test_jitdiff` and the gate promise). A guest that uses an entry it edited without
invalidating can see different answers on the two backends (the walk cache holds 256
entries, the data TLB 4 x 1024, their victims differ), as before step 5. **SMP:** every
cache stays per hart; a switch acts on its own hart; PowerPC `tlbie` broadcasts as before;
x86 shootdowns stay guest IPIs and INVLPG.

#### 18.2.5 What each backend emits, and memory

Nothing changed in either JIT or in the interpreter's loop. The default hart's fill gained
one untaken test of `cpu->dtlb_scope` on its slow path (`jit.c:110`). The plan had
translate compute a byte on every hart; stage 6 measured the four scope stores of PowerPC's
translate at 1 to 1.4 % of a flushed h4 run (register allocation included), so stage 6b
moved the scope to a copy of translate taken on kept harts alone, behind one test of a mode
byte in the ISA's state, where PowerPC tested its model before; stages 7 and 8 built x86
and MIPS the same way (18.2.3). A kept PowerPC hart derives its scope in that copy, which
costs it 1.2 to 1.8 % against the stores inline (h8, m4).

Memory on a kept hart: 41 KiB of keep state. On every x86 hart, kept or not, `x86_state`
holds the 64-entry region table (512 bytes and a count); every hart's `uam_cpu` grew by
the two fields above and 64 bytes of counters (18.5).

**The switch's own cost.** The plan's scan read up to 8 KiB of scope bytes per switch and,
in every set that was not clean, the tags: stage 6 measured it at about 27 % of a kept h8
run (40 000 scans of 2.5 us), far above the 2 % at which the plan called for a fill list
per scope; stage 6b, timing the call itself, found 98.9 ms of a 0.388 s h8 run (25 %) and
59 ms of h4 (11 %). It compared three forms on h8: per-chunk scope masks 6.8 ms; flat lists of 64 or 250 ids per (set, scope)
3.6 ms on h8 but overflowing at every change on m4, h4 and orig, where one scope filled
384 entries per change (the fallback scan 18 ms); lists threaded through the entries
3.7 ms on h8 (about 1.0 % of the run) and 8.6 ms on h4 (1.7 %), with no overflow and the
same `dtlb-kept` counts as the scan on all six PowerPC variants. The threaded lists
landed (`7bd2abe`), so 18.2.5's overflow rule ("an overflow empties the set") does not
exist. A kept fill measured 34 cycles with the lists and 33 to 35 with the scan, about 25
of them the clock read that measured it.

### 18.3 Item 2: several translations per pc

#### 18.3.1 Before step 5

The translation cache keeps one entry per guest pc (`tcache.c:15-26`). A lookup that finds
the pc under another privilege or code key, or a block whose remap fails, frees it and
bumps `tc->gen` (`tcache.c:212-224`); an insert at an existing pc replaces it and bumps
`tc->gen` (`tcache.c:264-280`). `tc->gen` is in the link epoch (`jit.c:1340`), so each
such drop also unlinks every chained block. Two processes with their own code at one
address therefore retranslate at every switch: 480 to 1 720 translations per M on h4p and
h8p against 0.3 to 1 with shared code, 574 to 1 999 remap failures per M, and 1.3x to 8.2x
the time.

#### 18.3.2 Design

An entry is told apart by what `still_valid` and `block_still_mapped` checked before step
5: (pc, priv, code key) and the physical code pages (`blk->page[0..n_pages)`), with the bus
page generations as before. The cache's rules are stated in `src/include/uam/exec.h:78-95`.

- **Bound:** at most K entries per pc, K a constant of `tcache.c` (`TC_PER_PC`,
  `tcache.c:14`). Stage 4 measured K = 4, 8 and 16 on h4p and h8p of each ISA and kept the
  smallest within 5 % of the best: K = 8 (4 misses h8p entirely, 8 is within 0.6 % of 16
  everywhere). `TC_MAX_BLOCKS` and its full flush stay (`tcache.c:11`, `:379-382`).
- **Lookup** (`uam_tcache_find`, `tcache.c:329-342`): the `recent` slot first, as before,
  now only for an entry that needs no revalidation (current key, code unchanged, and fixed
  or of the current `xlate_gen`). Anything else takes the slow path (`find_slow`,
  `tcache.c:228-327`), one walk of the pc's bucket in chain order: an entry whose code
  changed is dropped (for every key: its code is gone); a mapped entry of an old
  `xlate_gen` that is not remappable is dropped (it can never be valid again, as before);
  one of another key is skipped; one of the current key that is fixed or of the current
  `xlate_gen` is returned at once; on a kept hart, one found through kept scopes no change
  has touched is returned with no translation (18.2.3); otherwise the pc's first page is
  translated once (a FETCH, through the executor's `page_of`, `run.c:61-76`, which
  replaced `block_still_mapped`) and the first entry of the current key whose page 0
  matches is checked (its second page translated, once, only if it has one), stamped with
  the current `xlate_gen` and returned. An entry that does not match is left in place: it
  is the block of another space or another key, not a stale one.
- **Recency:** the entry returned moves to the front of its bucket's chain, so the chain's
  order is the order of use (growing the buckets keeps it). No stamp was needed.
- **Dropped:** an entry whose code changed, at the lookup that finds it; the least recently
  returned entry of a pc that already holds K, when a new one is inserted (the last of the
  pc's entries in the chain, `tcache.c:385-397`). Each drop frees its block and bumps
  `tc->gen`, as before; a mismatch does not.
- **Insert:** never replaces an entry of another key or other pages.
- **Code-page filter and `n_unbounded`:** each entry counts as before (`tcache.c:73-97`).
- **Links and the epoch:** a direct link or jump-table entry is made within one epoch to
  the block the lookup returned in it. A switch moves `xlate_gen`, hence the epoch, before
  another space's block can be returned at the same pc, so no link crosses spaces. The
  candidates not chosen hold no links (their links died with the epoch that moved); on a
  kept hart the links between kept blocks that stay are those of the one entry the lookup
  returns (18.2.3).
- **Spin state** (`uam_tc_entry.spin`, `run.c:1256-1280`) stays per entry.
- **Counters** (18.5): `remaps-failed` counts the lookups whose revalidation kept no entry
  (and the blocks not remappable, dropped), `replaced` the entries evicted at an insert,
  and `dropped-key` stays 0: nothing is dropped for a key any more.

#### 18.3.3 Correctness

The block returned is the one the cache before step 5 would have produced: same pc, priv and
code key, same physical code under an unchanged bus generation, so the same IR (a lift is a
function of those). The guest sees the same execution. What could differ is the side
effects of the translations the lookup itself makes. A FETCH translate has one
guest-visible effect in the tree: the PowerPC hashed table's referenced bit, written on a
software-TLB miss (`ppc_mmu.c:203-206`); x86 writes no accessed bits (`x86_mmu.c:7-9`), and
MIPS, Book E, AVR32 and Xtensa answer from registers. The lookup translates the pc's page,
which the remap or lift before step 5 translated too, and a second page only for an entry
whose first page matched; such an entry was lifted from the same physical bytes under the
same key and crosses at the same instruction, so the lift that would have replaced it
fetched that page as well. The set of pages whose referenced bits are set is the same; the
gate's PowerPC rows and the OS variants' digests showed it at stage 4.

Interpreter and JITs share the cache, so both changed alike. Snapshot and fuzz restore keep
translations as before (restore never touches the candidate lists; entries revalidate). No
counted instruction moved.

#### 18.3.4 Emitted code and memory

No emitted change; the lookup is C between blocks, and a pc with one entry takes the path it
took before (the `recent` hit). An entry did not grow for item 2 (recency is the chain's
order); stage 9 added two scope bytes and an 8-byte stamp to it (18.2.3). Memory grows only
at pcs with several live variants: at most K - 1 extra blocks and their JIT code each. The
JIT arena refills less, not more: peak resident memory fell from 72-77 MB to 12-14 MB on
h4p, h8p and MIPS orig, where the cache before step 5 refilled the arena 1 to 7 times; the
most blocks held grew (x86 h8p 131 to 325, PowerPC h8p 108 to 201, MIPS h8p 157 to 280).

### 18.4 Item 3: the refill path, and links across privilege changes

#### 18.4.1 Before step 5, and why MIPS has no bound

- **Refill:** a TLB write (`tlb_write` and `tlb_entry_changed`, `mips_system.c:406-436`)
  invalidates the old entry's two pages (a half whose EntryLo is unchanged under the same
  tag is kept, `:432-434`) and, when the new entry maps other pages, the new entry's two
  pages too, under any ASID: up to four `uam_cpu_xlate_changed_page` calls per write. On
  orig: 40 491 page changes per M against about 9 500 refills per M (half the 19 074
  privilege epochs per M), so about four per refill in practice.
- **Code epochs from those:** a page change moves `xlate_gen` when `uam_tcache_code_at`
  answers yes (`cpu.c:69-79`). It answers yes for every address while one mapped block is
  not remappable (`tcache.c:93-94`), and a block is not remappable when its lift met a
  failed fetch (`run.c:827-831`). The MIPS lifter runs on into the next page and stops at a
  failed fetch (`mips_lift.c:790-796`, `:806-808`) or traps on a delay slot it cannot fetch
  (`mips_lift.c:350-363`), so one such block makes every refill's page changes move
  `xlate_gen`. On orig 275 370 page changes moved it; the count that found them counts
  every page while such a block exists, so it may overcount the pages that really hold
  code, and how many moved through `n_unbounded` was not known (stage 0 counted it apart:
  none, on every variant).
- **Privilege epochs:** the refill handler runs with EXL set, a kernel-mode privilege key
  (`mips_system.c:153-178`); the link epoch included `cpu->priv` (`jit.c:1340-1341`), so
  each refill moved it twice and unpatched every direct link each time: about 18 000
  epochs per M and 10.8 M unlinks per orig run. x86 (whose key includes the interrupt
  shadow, `x86_system.c:112-145`) and PowerPC paid the same at 250 to 1 900 epochs per M.
- **ASID switch:** a change of EntryHi.ASID is a full change (`mips_system.c:821-826`),
  1.6 to 206 per M.

MIPS translations come from the software-refilled TLB (`tlb_translate`,
`mips_system.c:294-329`): a miss is an architectural exception (`MIPS_XF_REFILL`) that runs
the guest's refill handler. A run that skips `uam_cpu_xlate_changed` at the ASID change
used data-TLB entries and blocks validated under one ASID under the next without asking
`tlb_match`; the refills the new process should have taken were not taken, and the
instruction count moved. On x86 and PowerPC a miss is a walk and nothing architectural
follows it, so the counts did not move. For item 3 this is the rule: **a cached MIPS
translation may exist only while `tlb_translate` would give it now**; any change that keeps
more must be shown not to remove or add a single TLB exception, which the instruction count
of every MIPS variant gates exactly.

#### 18.4.2 Link epochs per privilege key (generic, the default hart)

The epoch moved for (tc.gen, xlate_gen, priv, code key) alike. It is split
(`jit.c:1470-1529`; the state, `jit_impl.h:188-203`):

- The **base epoch** moves when `tc->gen` or `xlate_gen` moves; then every direct link is
  unpatched (on a kept hart, but those between kept blocks after a move of `xlate_gen`
  alone, 18.2.3) and the per-key values below are forgotten.
- `jc->epoch` is the **value of the current (priv, code key)** within the base epoch:
  `uam_jit` (not `uam_jit_ctx`, whose layout native code addresses) holds up to eight
  (priv, code key, value) triples (`JIT_KEYS`); a key seen first in the base epoch draws a
  new value from a counter that never repeats; the ninth key evicts the oldest triple
  (`key_epoch`, `jit.c:1443-1455`). A change of key sets `jc->epoch` and unlinks nothing.
- A pending link (`jit.c:1530-1559`) is made only if `cpu->priv` and `cpu->code_key` equal
  those of the block that missed (`pend_priv`, `pend_code`, recorded with `pend_slot`).

Why it holds: a block is found under its own key only (`find_slow`, `tcache.c:264-267`);
native code chains only while the key is unchanged (a bridge that changes priv stops the
chain, `jit.c:47-55`; a code-key change requests an exit, `cpu.h:231-236`); so a direct link
from a block of key k goes to a block found under k in the same base epoch, and stays right
until the base epoch moves. The jump table and the computed-exit slots carry the value of
the key they were made under; code running under another key compares against another
value and misses. Values are never reused, so no entry of a forgotten key can match. The
pend guard closes the one path where a key changes between a miss and its link (an
interrupt taken by the run loop, `run.c:1187-1189`, or a hook): without it, a link made
after the change would survive into the old key, which the epoch move at the return
prevented before.

Nothing emitted changed: native code compares `jc->epoch` as before
(`jit_x86.c:877-897`, and the same on AArch64). The interpreter has no links. Memory: 8
triples, 192 bytes. `test_jitdiff` pins it, and four mutants (no pend guard, no value
switch, a value reused on eviction, no base unlink) each fail it.

#### 18.4.3 Refill invalidations that name only what changed (MIPS, the default hart)

`tlb_write` (`mips_system.c:440-502`) decides, for each page of the old and the new entry:

- **the old entry's page:** `uam_cpu_xlate_changed_page` only if that entry could have
  answered under the current ASID (G set, or its ASID the current one) and that page's
  EntryLo had V set; otherwise no cached translation can have come from it (an ASID change
  drops every answer of an entry of the old ASID, and an invalid half answers with an
  exception, which is not cached);
- **the new entry's page:** if it is reachable under the current ASID and some entry
  matched that page before the write (`tlb_match` before the write, over every entry, the
  old one included), a page change; if none did, the page had no translation, so no
  data-TLB entry and no valid block can hold it, and only blocks that depend on a fetch
  failing must go: a new call, `uam_cpu_xlate_appeared_page` (`cpu.h:480-487`,
  `cpu.c:364-372`), touches no data-TLB entry, bumps `xlate_pages` (a restore must see that
  the translation state moved) and moves `xlate_gen` while the translation cache holds any
  block that is not remappable (18.4.4 was not built, so such a block is not placed by
  page);
- a new entry not reachable under the current ASID: nothing (on this MIPS a written entry
  takes EntryHi's ASID, the current one, so it is always reachable; the test keeps the
  rule's shape);
- a page the old-entry rule already changed is not changed again.

Large pages (mask set, old or new) stay full changes. `tlbwi` and `tlbwr` follow the same
rule; the keep of a half written as it was under the same tag stays. The invariant of
18.4.1 holds by construction: a translation can change only where the old or the new entry
matches under the current ASID, and each such page is handled.

#### 18.4.4 Failed fetches recorded by page (generic, the default hart): not built

The design, as specified: a block whose lift met a failed fetch records the failing address
(`uam_block` gains `uint64_t fail_va`, `UINT64_MAX` when none) instead of counting as not
remappable. `block_still_mapped` checks, beside its pages, that `fail_va` still fails to
translate (any failing status); the code-page filter counts `fail_va`'s page like a code
page, so a change of that page moves `xlate_gen` and nothing else does. `n_unbounded` stays
for a fetch that fails for any reason other than translation (a bus fault), which the
filter cannot place. A block that stopped short and one that trapped on the fetch are both
kept exactly while the fetch would still fail, which is what each depends on.

Stage 3 was to be built only if stage 0's counter showed page changes that moved `xlate_gen`
through `n_unbounded` alone. `pages-unbounded` was 0 on every OS variant, at stage 0 and
again after stage 2, so the stage was not built: `uam_block` did not grow (`ir.h:254-272`),
and the ABI numbers of 18.7 moved down by one from stage 5 on.

#### 18.4.5 The ASID switch keeps the unmapped segments (MIPS, a kept hart)

With the scopes of 18.2, MIPS declares (`mips.h:188-193`, `mips_system.c:306-332`,
`:353-411`): scope 1 (`MIPS_SCOPE_UNMAPPED`) for an answer that reads no TLB entry (kseg0,
kseg1, kuseg with ERL set, the fixed mapping), scope 2 (`MIPS_SCOPE_G`) for one from a
global entry, 0 for one from an entry of the current ASID. An EntryHi ASID change (an
EntryHi write, a debugger's write, a `tlbr` that brings another ASID; `asid_changed`,
`mips_system.c:504-549`) then changes scope 0, plus a page change for each page of an entry
of the new ASID that comes before a global entry over that page in `tlb_match`'s order: the
global answer may be cached under the old ASID and is shadowed now. The shadowing half
gets its page change whether it is valid or not (an invalid one answers with an exception
now). A shadowing entry of larger pages makes a full change; a 4 KiB shadowing entry inside
a large global entry makes page changes, and the data TLB drops the set's largest unit, so
the global entry's other pages in it go too. TLB writes stay the page changes of 18.4.3,
whose premise (nothing cached came from an entry of another ASID) still holds on a kept hart,
since the switch drops scope 0; ERL changes, reset and restore stay full.

This is exact on every guest (the TLB is registers, nothing is left to the guest's
discipline), and the plan had it on every MIPS hart, with no brick. Measured on a
prototype, kept against flushed: h4 0.904, h8 0.933, h4p 0.908, h8p 0.924, but orig 1.018 and
m4 1.009 slower, the lists' cost with one or two processes. So it is opt-in like the other
two ISAs: the kept brick, `keeps_scopes` yes on every model (`mips_system.c:1410-1415`), the
fixed-mapping models included. `asid_changed` is cold and out of line: placed among the hot
code it cost a flushed hart's single-process run 4 to 5 % by layout alone. On MIPS stage 9
keeps nothing: kernel code in kseg0 is fixed, so never revalidated, and user code is of
scope 0.

No emitted change in any of 18.4.2 to 18.4.5, and `uam_block` did not change.

### 18.5 What must not move, and how it is measured

**Every stage passed:** `meson compile -C build`; `meson test -C build` (303 Ok and 1
expected fail at `3f173bb`; 333 Ok and 1 expected fail at `f210378`); `tools/identity.sh
base REF` identical, with the rows of decision 2 from stage 0 on (a kept row identical but
where REF could not seal it, below); the `headers` test; the fuzz throughput A/B (havoc,
REF and new interleaved, 12 to 21 rounds, medians within 2 %: 0.991 to 1.013 over the
stages); `tools/xbench.sh --per-kernel --times` against REF within noise on every guest;
and the emitted-code check below, identical.

**The emitted-code check** (stage 0, kept for the steps after: step 6 gates on it too,
19.15). A runner diagnostic, `--jit-code FILE` (off by default, as every diagnostic),
writes each compiled block's bytes keyed by hart, guest pc and privilege key; every host
address the emitter places as an immediate (the entry of a bridge or helper,
`call_bridge_`, `jit_x86.c:360-369`, and its AArch64 twin) is written as its name, so the
files of two builds compare; the emitter records a placement only while the file is open.
`tools/identity.sh code REF` runs every row of the table and every OS variant (at 64
rounds a process: orig MIPS emits 309 MB of code at 10 000), on the JIT, at REF and in the
tree; the files (each distinct block once, with a count) must be identical and `--stats`'s
`code bytes` equal. REF must hold `--jit-code` (`83f2be1` or later), as REF must hold
`--state-digest` for the gate; for an older REF, `code-record` with a REF built with that
commit applied does it. At `f210378` it covers 63 runs and 126 files.

**The OS variants are the measuring instrument.** For each, at REF and at the stage,
pinned (`taskset`), interleaved, 11 to 21 rounds: guest run time (`stats: time`), the
instruction count (must be equal, and equal between interpreter and JIT), the host
checksum, and the `--stats` counters. Stage 0 found that a single build moves 1 to 2 % with
code placement alone on the measuring host (padding the runner moved the library and the
MIPS variants with it), so a figure that rests on 1 or 2 % is the geometric mean over four
placements of each build (dead pads of 0, 0x1C0, 0x640 and 0xA80 bytes in `runner.c`);
18.6 says which figures are.

**Workloads into the tree (stage 0).** `tests/bench/os.c` takes the study's parameters
(`NPROC`, `YIELD_EVERY`, `UPAGES`, `KPAGES`, `PRIVATE_CODE`, and on x86 `KPTI`), and the
x86 kernel maps itself global with CR4.PGE set (before step 5, `os-x86.S:35-47` at
`3f173bb` wrote PDEs `0x83` and set only PAE), as a kernel without page-table isolation
does; the kpti variant keeps it non-global. `tools/xbench.sh --os` runs the variants
`os-{x86,ppc,mips}` (orig), `-m4`, `-h4`, `-h8`, `-h4p`, `-h8p` and `os-x86-kpti`, each
checked against its own host build. The disjoint-data variants that bounded a perfect tag
were not brought in; their figures are 18.1's. The orig x86 image changed by the global
bit and CR4.PGE; its instruction count and output did not.

**Firmware tests (stage 0).** The toolchains are on the build machine
(`x86_64-linux-gnu-gcc`, `powerpc-linux-gnu-gcc`, `mips-linux-gnu-gcc`;
`tests/firmware-x86` gained the bench's gcc lookup): `os.c` is built at 200 rounds as
`os-h4` and `os-h4p` per ISA, self-checking against the host build's output at build time
(`tests/meson.build`, `os_fw`). The six joined the identity table (decision 2), which gives
interpreter = JIT and REF = stage on each. With the kept brick, three rows with `--caches
kept`: `ppc-os-h4-kept` (stage 6), `x86-os-h4-kept` (stage 7) and `mips-os-h4-kept`
(stage 8). A REF before the stage that adds a kept row cannot seal it, so the gate reports
that row's files as different while every other file is identical; the identity tool
cannot mark a row as new (18.12). At `f210378` the gate runs 88 runs and compares 176
files. The heavy variants stay in `xbench --os`.

**New unit tests.**

- `tests/unit/test_keep.c` (stage 5 the core's part, stage 6 PowerPC, 6b the lists, 7 x86,
  8 MIPS, 9 translated code): adversarial sequences, each run on the interpreter and the
  JIT, flushed and kept: every row of the table in 18.2.4 for a guest that keeps the rules
  (results and state digests equal across the four runs), and the rule-breaking rows
  (results as decision 1 says); a "global" page mapped differently under two roots with
  different and with equal paths; 4-level paging run as code, PAE and 32-bit paging at the
  translate level; 65 regions (table full); PowerPC BAT over a segment, the same value
  rewritten, `mtsrin`, `tlbie` on four harts; the lists' overflow-free walk, a set handed
  over and a full flush between a fill and a change, every scope; loose mode; MIPS
  shadowing in `tlb_match`'s order, large and invalid entries; translated code across every
  change on each ISA. Mutants of each stage (10 for the lists, 15 for MIPS) each fail it;
  those of stage 9 that pass change only speed or are equivalent.
- `test_jitdiff` (stage 1): blocks at one pc under two keys (priv and code key), a pending
  link with the key changed between the miss and the next block (direct, computed slot,
  jump table), keys alternating, ten keys cycling (eviction).
- `test_xlate` (stages 2 and 4): a block that stopped at an unmapped page, the page then
  mapped by another entry; refills over the old entry's pages under the current ASID,
  another ASID, G; a new entry over a page another entry maps; snapshot restore after a
  page appeared; several spaces with their own code at one pc, two alternating and twenty
  round robin (beyond K), a block crossing from a shared page into a private one, a code
  write to one space's frame. Stage 2's first pins rewrote the program before each TLB
  write, which flushed the JIT's data TLB and hid stale entries; found by mutants, they
  were fixed before the behaviour changed (`1bd3a8d`).
- `test_avr32` (stage 0): the `tlbr` case of 18.10.

**Counters (stage 0, `532ed87`).** `uam_exec_stats` (`hart.h:125-195`) grew by 24 fields,
`uam_cpu` and the internal `uam_tcache` by 8 each (64 bytes, so the executor's later fields
keep their places in their cache lines); each one increment on a path that is already
slow, counted always and printed only by `--stats` (decision 3), on three lines:
`xlate` (switches, full changes, page changes, those that moved `xlate_gen`, those that
moved it only through `n_unbounded`, ISA walks, data-TLB entries page changes dropped,
entries a scoped change kept), `tcache` (remaps held and failed, drops by key and by code
write, evictions, flushes, full flushes, most blocks) and `links` (epochs by cause,
direct links unpatched and made, slot links, data-TLB set hand-offs, arena flushes);
`docs/jit-perf.md` says how to read them. A run without `--stats` prints nothing new. The
study's windowed counters ("fills within 10 000 instructions of a switch") were not
landed: they cost a compare on every fill. Counting cost the MIPS variants about 1 % at
first; `3dd64af` (a drop counted once per call, the unlink count kept in a local, the
code file's relocation recorded only while the file is open) brought them back within the
placement average (1.000 to 1.005).

**On an AArch64 host:** every stage's unit tests and the firmware rows ran on a cross build
under user-mode emulation, equal to the x86-64 host's (instruction counts and digests), as
in step 4 (17.20); no timing.

### 18.6 Expected results, the bars, and what was measured

From the study (ranges; x86 / PowerPC / MIPS), as specified:

| Item | orig | m4 | h4 | h4p, h8p | kpti |
|---|---|---|---|---|---|
| 1, kept, data side | at most +3-5 % / +2-3 % / - | at most +15-21 % / +10-15 % / - | at most +25-35 % / +20-28 % / - | as h4 | about 0 (kernel not global) |
| 1, code side (stage 9) | 0 / 0 | 0-1 % | 1-4 % | | 0-1 % |
| 2 | 0 | 0 | 0 | 2-2.8x, 5-8x / 1.6-1.8x, 2.5-3.5x / 1.2-1.3x, 1.8-2.4x faster | 0 |
| 3, links per key | 0-2 % / 1-4 % / an estimate of 1.2-2x | same | same | | 1-3 % |
| 3, refills and failed fetches | - / - / 0-10 % beyond the line above | | | | |

Item 1's ranges were those of "kernel set kept" less its code share: an upper bound of
another rule (18.1). MIPS's range for links per key was an estimate from the counts (10.8 M
unlinks and as many relinks through the run loop per orig run), not a bound.

**Measured** (JIT, x86-64 host, `taskset`, medians of 11 to 21 interleaved rounds; the
ratio of run times, below 1 faster; "4p" marks the geometric mean over four placements,
18.5, every other figure is one placement):

| Item, stage, ratio | orig | m4 | h4 | h8 | h4p | h8p | kpti |
|---|---|---|---|---|---|---|---|
| 1, x86, stage 7, kept/flushed | 0.953 | 0.806 | 0.681 | 0.790 | 0.697 | 0.792 | 1.005 (4p 0.996) |
| 1, PowerPC, 6b, kept/flushed | 0.980 | 4p 0.876 | 0.818 | 4p 0.863 | 0.822 | 4p 0.851 | |
| 1, MIPS, stage 8, kept/flushed | 4p 1.020 | 4p 1.017 | 4p 0.906 | 4p 0.918 | 4p 0.906 | 4p 0.918 | |
| 1, code side, stage 9, before/after (kept), PowerPC | | 4p 1.069 | 4p 1.078 | 4p 1.225 | 4p 1.068 | 4p 1.220 | |
| the same, x86 | | | 4p 1.021 | 4p 1.066 | | | |
| 1, all of it after stage 9, kept/flushed, x86 | 0.94 | 0.79 | 0.68 | 0.73 | | | 1.02 |
| the same, PowerPC | 0.96 | 0.83 | 0.77 | 0.72 | | 0.72 | |
| the same, MIPS | 1.02 | | 0.90 | | | 0.93 | |
| 2, stage 4, new/before, x86 | 1.000 | 1.000 | 0.997 | 1.008 (4p 1.006) | 0.361 (4p 0.351) | 0.128 | 0.989 |
| the same, PowerPC | 1.000 | 1.018 (4p 1.000) | 0.998 | 1.006 (4p 1.009) | 0.564 (4p 0.567) | 0.291 | |
| the same, MIPS | 0.361 | 0.431 | 0.708 | 0.757 | 0.506 | 0.290 | |
| 3, links per key, stage 1, new/before, x86 | 4p 0.925 | 0.959 | 1.004 | 0.997 | 0.998 | 0.994 | 1.005 |
| the same, PowerPC | 4p 0.754 | 0.872 | 0.985 | 0.972 | 0.997 | 0.996 | |
| the same, MIPS | 4p 0.899 | 4p 0.863 | 0.761 | 0.845 | 0.819 | 0.941 | |
| 3, refill invalidations, stage 2, new/before, MIPS | 4p 0.997 | 4p 1.001 | 4p 1.013 | 4p 0.987 | 4p 1.005 | 1.004 | |

How to read it:

- The figures of item 1 after stage 9 are one placement each, measured once the step was
  complete; the per-stage rows are each stage's own Outcome. The fuller x86 and PowerPC
  gains of the last rows over the stage rows are stage 9's (kept code and links).
- Item 2 on MIPS is large on every variant, not on private code only: before step 5 a
  refill that evicted the TLB entry of a user code page made that page's blocks fail their
  revalidation, and each was freed and lifted again (336 016 times on orig); now the block
  stays for when the entry returns. Orig now translates 166 blocks and drops none.
- The stage 9 rows are before/after on kept harts (above 1 faster after). On MIPS stage 9
  keeps nothing (18.4.5): 0.993 to 1.006.
- On x86 the kept harts keep the global kernel's data, walks and code; kpti keeps nothing
  (no region is held, so every CR3 load is a full change, and loose mode spares its fills
  the lists' upkeep), kept and flushed alike.
- MIPS pays where switches are rare (orig 1.020, m4 1.017 kept/flushed) and gains where
  they are frequent (h4 0.906, h8 0.918).

**The bars, and how each fared.** An item, or a sub-item, that missed its bar was not to be
landed; its stage recorded the measurement and stopped.

- **Item 1, per ISA:** on its m4 variant at least +8 % (x86) or +5 % (PowerPC), orig not
  slower by more than 1 %, and every default board unchanged. Met: x86 m4 0.806, PowerPC m4
  0.900 at stage 6 (+10.5 %) and 0.876 after 6b; orig 0.953 and 0.980 (0.05 s runs, at
  1 ms steps); default boards within noise at every stage. **The code side (stage 9)** was
  to land only at +3 % or more on h4. The remap skip of the plan alone gave PowerPC h4
  +1.9 to 2.4 % and x86 h4 +0.9 to 1.0 %, below the bar; with the direct links between
  kept blocks kept as well (a departure, 18.9) it gave PowerPC h4 1.078 and x86 h4 1.021
  (before/after), h8 1.225 and 1.066, and landed so.
- **Item 2:** h4p at least 1.5x faster on x86 and on PowerPC: 2.85x and 1.76x, met. No
  bench kernel or fuzz A/B moved; shared-code h8 is 0.6 to 0.9 % slower (placement-
  averaged: x86 1.006, PowerPC 1.009), most likely the bucket walk a switch now takes
  before revalidating (PowerPC h8 revalidates 1.43 M times a run).
- **Item 3:** links per key: MIPS orig at least +10 %, x86 and PowerPC orig not slower:
  met (MIPS orig +11.3 % placement-averaged). Refill invalidations: at least +3 % on some
  MIPS variant, or half the `xlate_gen` moves of page changes gone by the counter, and
  nothing slower: the counter half was met on every MIPS variant (50 to 85 % of those moves
  gone), no time gain was measured, and h4 is 1.3 % slower placement-averaged
  (likely `tlb_match` over the 16 entries for both new pages before every write). The
  stage stopped there; the user chose to keep it. Failed fetches: not built (18.4.4). The
  ASID keep (18.4.5): +3 % on MIPS h4 or h8: met (h4 0.906, h8 0.918).

### 18.7 Stages

**Landed one at a time on main,** each with `tools/identity.sh base REF` against the commit
it started from, one behaviour change per commit, pins and measuring first. The plan's
order was 0, 1, 2, 3, 4, 5, 6, **checkpoint**, 7, 8, 9, 10; as landed: 0, 1, 2, 4, 5, 6,
6b, 7, 8, 9, 10 (2026-12-14 to 2026-12-15). Stage 3 was not built (18.4.4); 6b came out of
stage 6's measurement of the scan, and the checkpoint was taken there (the fill lists,
18.2.5; stage 9 kept). Stage 0 built the instruments step 6 uses (section 12's order, 19.1):
the emitted-code check and the `--stats` counters, so step 6's C0 (19.17) starts on a tree
that has them.

ABI numbers: 56 at stage 0, 57 at stage 2, 58 at stage 5, and none after. The plan's 58
for stage 3 and 60 for stage 9 did not happen: stage 3 was not built, and stage 9 added no
field (18.2.3).

| Stage | Commits | ABI | Outcome, and where it departed from the plan |
|---|---|---|---|
| **0. Instruments** | `532ed87` counters, `83f2be1` `--jit-code` and `identity.sh code`, `8f137a9` bench variants, `8912e78` firmware rows, `67adf78` AVR32 fix, `e42add4` docs, `3dd64af` counting cost | 56 | As planned (18.5). The firmware rows were built at 200 rounds; the code check runs the OS variants at 64 rounds. The study's windowed counters were not landed. Counting cost MIPS about 1 % until `3dd64af`. `pages-unbounded` was 0 on every variant, so stage 3 was not built. |
| **1. Links per key** | `9ee96ae` pins, `671ba98` | | As planned (18.4.2). MIPS orig 0.899 placement-averaged; unlinks per MIPS orig run 11 881 646 to 3 216 360. |
| **2. Refill invalidations** | `3962a56` pins, `0cdf490` `uam_cpu_xlate_appeared_page`, `1bd3a8d` pins fixed, `f1da4a9` | 57 | Met the counter half of its bar, not the time half (18.6); stopped, and the user kept it. `uam_cpu_xlate_appeared_page` ignores its address: with 18.4.4 not built, it moves `xlate_gen` only while a block is not remappable. |
| **3. Failed fetches by page** | | | Not built (18.4.4). |
| **4. Several entries per pc** | `48cb7e8` pins, `91f48a8` | | K = 8 (18.3.2). Recency is the chain's order, not a stamp; `remap` became `page_of`. The emitted-code check's `.size` files moved by fewer blocks translated; every `.code` file stayed. MIPS gained on every variant (18.6). |
| **5. Scopes in the core** | `a6b17d6`, `2b05f70` `--caches` | 58 | As planned, with these departures: a fill of scope 0 sets every bit of `dtlb_scopes`; `xlate_tables` is left as it was at a scoped change; `dtlb-kept` counts the entries kept in the sets a change visits; a set handed to another class empties its scope bytes; `keeps_scopes` is asked at fit, before the seal ops run (18.12); `uam_cpu` grew by 16 bytes. 324 tests. |
| **6. PowerPC classic keeps** | `42e59a2` pins, `0863b27` scopes, `d38c642` keep, `0d860bb` kept row | | m4 kept/flushed 0.900 (bar met); h8 1.166, h8p 1.138 slower: the scan cost about 27 % of a kept h8 run. The four scope stores cost a flushed hart 1 to 1.4 %. |
| **6b. Fill lists** (checkpoint) | `04f8369` pins, `7bd2abe` lists, `6210e89` and `f2a5a24` the flushed translate restored | | Not in the plan. Three forms measured; lists threaded through the entries landed (18.2.5). A flushed hart's PowerPC translate is the one before scopes again, byte for byte; a kept hart takes a copy chosen by a mode byte (`xmode`). |
| **7. x86-64 keeps** | `a269dc7`, `dd69fb1` pins, `7c4f45a` loose mode, `952175c` keep, `cb4a6b2` kept row, `1b1e13e` docs, `4b0aa5d` pins, `9144961` loose mode without `dtlb_scopes` | | As planned, by the same mode-byte pattern, with three rules beyond the plan: a CR3 load that changes every region held is a full change; CR4.PCIDE cleared is a full change on a kept hart; and loose mode in the core (18.2.3), without which kpti lost 2.4 % kept against flushed. `9144961` also gained PowerPC kept h4 1.5 %. 330 tests. |
| **8. MIPS ASID keep** | `1c8e869` pins, `7326a22` scopes, `ea9f8a1` keep, `829130a` kept row, `bcf60c9` docs, `200be6c` cold | | Opt-in, on the kept brick, not on every hart as planned (18.4.5): always on, it cost orig and m4 about 2 %. A shadowing entry of larger pages makes a full change; an invalid shadowing half also gets its page change; the fixed-mapping models keep too. |
| **9. Kept code** | `97d3a8d` pins, `050564b` remap skip, `6529697` links, `f210378` docs | | The remap skip alone gained 1 to 2 % (below the 3 % bar); with direct links between kept blocks kept across a scoped change, a departure from 18.2.3's plan (18.9), PowerPC h4 1.078 and x86 h4 1.021 before/after. No `xlate_kept_gen`; no ABI change. |
| **10. Docs** | this section; `62dfb2c` comments | | `docs/jit-perf.md`, `docs/architecture.md`, `docs/uam-isa.md`, REDESIGN 3.2, 5.2, 12, 14, and this section as landed. |

**A stage stopped and came back to the user when** the gate, an instruction count or a
host checksum moved where this section did not list it; a stage claiming no emitted change
showed one; a default board's bench, OS variant or fuzz A/B was outside its bar; a keep
rule turned out to need a property of the guest beyond its architecture's rules; a header
changed beyond what the stage listed; the AArch64 run of a unit test or firmware row
differed from the x86-64 one. Stage 2 stopped on its bar (kept by the user); stage 6 on the
scan's cost (6b followed); stage 8 on the always-on cost (made opt-in); stage 9 on its bar
(landed with the links). No instruction count, host checksum or emitted instruction moved
at any stage.

### 18.8 Risks, and what became of them

- **The gate had no operating system in it.** Decision 2's rows answered it from stage 0
  on, with three kept rows from stages 6, 7 and 8.
- **A keep rule wrong in a corner:** `test_keep` runs every case on four configurations,
  and the mutants of stages 6b and 8 each fail it; the kept rows run in the gate.
- **The x86 path check reads guest memory at every CR3 load:** not measured apart; x86
  kept is faster than flushed on every variant but kpti, where no region is held and no
  path is read.
- **The scan at high switch rates:** it was the risk that came true (27 % of a kept
  PowerPC h8 run); 6b replaced it. **A fuller JIT arena** (item 2): the arena refills
  less, not more (18.3.4).
- **Links per key and a missed path:** the pend guard was the one path found; the four
  mutants of 18.4.2 each fail `test_jitdiff`.
- **MIPS, an exception hidden:** no MIPS instruction count moved at any stage, kept or
  flushed.
- **The study's figures were upper bounds of other rules:** x86 h4 gained 32 % kept,
  against the 35 % of "kernel set kept"; PowerPC h4 23 % against 28 %.
- **No AArch64 host:** correctness under user-mode emulation only (18.5); no timing.

### 18.9 Departures from 3.2, 5.2, section 12 and section 14, and from this section's plan

From the earlier sections (each now says what step 5 did):

- 5.2's **tagged** brick is not built. Its place in the table is taken by **kept**: "a
  switch keeps what the ISA proves the same in every space"; tagged stays deferred, with
  18.1's condition.
- 5.2: "The ISA module supplies an address-space id ... A switch changes the current id and
  flushes nothing": no id; a switch drops what changed.
- 5.2: the translation cache's key "(pc and id; global and fixed mappings exempt)": several
  entries per pc told apart by their physical pages, no id (18.3).
- 5.2: "`xlate_gen` splits in two": it does not; a kept hart's keep state holds a clock per
  scope instead (18.2.3).
- 5.2: "The JIT's link epoch and jump table" carry the id: they carry a value per
  privilege and code key (18.4.2), which answers 3.2's "every change of privilege unlinks
  the chained blocks".
- 3.2's "translated blocks are keyed by virtual pc, one block per pc" stopped being true at
  stage 4; "some invalidations that name an address still drop everything" stays true for
  Book E, AVR32, Xtensa and MIPS large pages.
- Section 12's step 5 was "tagged caches" and waited for a heavier workload: it is this
  section, and stage 0 brought the workload. Section 14's question on what tagging gains
  on a busy guest is answered by 18.1.

From this section's plan:

- **Stage 3 not built** (18.4.4); the ABI stopped at 58.
- **Stage 2 landed below its time bar,** by the user's choice (18.6).
- **The scan replaced by lists threaded through the entries** (stage 6b, 18.2.5): no
  overflow rule; 41 KiB per kept hart.
- **The scope set only on kept harts** (stage 6b): the plan had every translate compute it;
  each ISA's translate tests a mode byte once and a flushed hart takes the translate it
  took before scopes.
- **Loose mode** (stage 7): a kept hart that holds only scope 0 keeps no list.
- **x86 full changes beyond the plan** (stage 7): a CR3 load that changes every region
  held, and CR4.PCIDE cleared on a kept hart.
- **The MIPS ASID keep is opt-in** (stage 8), on the kept brick, with a full change for a
  large shadowing entry and a page change for an invalid shadowing half; the
  fixed-mapping models keep.
- **No `xlate_kept_gen`** (stage 9): a clock per scope in the keep state, no field of
  `uam_cpu`.
- **Links between kept blocks survive a scoped change** (stage 9): the plan had every link
  die when `xlate_gen` moves. A direct link stays when the blocks at both its ends were
  found through scopes no change since has touched; the jump table and the computed-exit
  slots die as before. The consequence: a kept PowerPC hart may run old code after a
  page-table edit that skips `tlbie` and is followed by a write of another segment
  register, which decision 1 already allowed for data; a flushed hart is unchanged.
- **`dtlb-kept` counts** the entries left in the sets a change visits, not every entry
  kept (stage 5).
- **`blocks dropped-key` is always 0** and `replaced` counts evictions (stage 4): nothing
  is dropped for a key any more.

### 18.10 The AVR32 `tlbr` defect

`h_tlb`'s `tlbr` (`avr32_system.c:786-793`) loaded TLBEHI from the entry, its ASID field
included, and called nothing. Ember's translation reads the current ASID from TLBEHI
(`tlb_match`, `avr32_system.c:448-449`), and a TLBEHI write that changes it is a full
change (`:661-664`). After a `tlbr` that brought another ASID, the interpreter translated
under the new ASID while the JIT's data TLB and the translated blocks still held the old
one's answers: the two backends disagreed, and the JIT disagreed with ember's own model.

Fixed in stage 0 (`67adf78`, decision 4), in a commit of its own with its test, as MIPS
`tlbr` has it: a full change when the entry's ASID differs from TLBEHI's. The test, in
`tests/unit/test_avr32.c` with its `tlb_write` helper (`:777-781`), writes two DTLB entries
for one virtual page under ASIDs 1 and 2 with other frames, loads the page twice under
ASID 1 (the second from the JIT's data TLB), sets MMUCR.DRP to the ASID-2 entry, runs
`tlbr` and loads the page: both backends now give ASID 2's frame. No gate row runs AVR32
and no AVR32 toolchain is on the build machine, so the unit test is the check.

### 18.11 Decisions

Decision 0 was made by the user on 2026-12-13, after the sizing study; 1 to 5 on
2026-12-14. Every recommendation of the specification was accepted; the text builds on
them. Decisions 6 to 10 were taken while the stages landed (2026-12-14 and 2026-12-15).

0. **The step is shrunk to three items** (2026-12-13): entries kept across an
   address-space switch on x86-64 and classic PowerPC, opt-in; several translations per
   pc; the refill path, MIPS first. Full tagging by guest ASID, PCID or PID or an
   ember-side space id is deferred until a board runs a busy multi-process operating
   system (18.1 has the reopen condition and the study's figures). *Not taken: a full tag
   on every cache now, at about 1 % on every default board.*
1. **A kept hart may show a guest that breaks its architecture's invalidation rules the
   old mapping, as the processor would**; the brick's header says so (18.2.3, 18.2.4).
   *Not taken: kept harts exactly equal to flushed ones for every guest, under which x86
   keeps nothing and item 1 falls below its bar.*
2. **Six short OS rows enter the identity gate** (`os-h4` and `os-h4p` on x86-64, PowerPC
   and MIPS, 200 rounds), plus the opted-in rows of the keep stages (three landed); the
   heavy variants stay in the bench (18.5). *Not taken: no rows (digests compared by
   hand), or the heavy variants as rows (the gate's time doubles).*
3. **Cache counters are counted always, on already-slow paths, and printed only by
   `--stats`** (18.5). *Not taken: a switch of their own, or no counters in the tree.*
4. **The AVR32 `tlbr` defect is fixed in stage 0,** in its own commit with a test (18.10).
   *Not taken: listed in TODO.md and left.*
5. **Book E is not in step 5.** Its `tlbwe` and `tlbivax` are full changes, so a Book E
   operating system loses to those as MIPS does to its refills, not to PID writes; no
   Book E multi-process workload exists. The next Book E work is a page-precise `tlbwe`
   (18.4.3's rule), then TID 0 entries kept at a PID write as a scope. *Not taken: TID 0
   as a scope in stage 6, unmeasured.*
6. **Stage 2 is kept** although it met only the counter half of its bar (18.6). *Not
   taken: reverting it.*
7. **Stage 3 is not built:** `pages-unbounded` was 0 on every variant (18.4.4).
8. **K = 8** entries per pc, by 18.3.2's rule (18.6).
9. **The checkpoint after stage 6:** the scan is replaced by lists threaded through the
   data-TLB entries, and a flushed hart's translate goes back to the one before scopes,
   a mode byte choosing the kept copy (stage 6b, 18.2.5); stage 9 stays in the plan.
10. **The MIPS ASID keep is opt-in** (stage 8, 18.4.5), on the kept brick. *Not taken: on
    every MIPS hart, at about 2 % on single- and two-process runs.* **Stage 9 lands with
    links between kept blocks** (18.9), which carried it over its bar. *Not taken: the
    remap skip alone, 1 to 2 %, below the bar.*

### 18.12 Open after step 5

What the stages recorded as left, and what a later reading found. None of it changes what
a guest sees on a default board; each fix is a gated change of its own.
Gone through again on 2026-12-27, at the end of the clean-up stage (12.1): what it closed is
taken out, and an entry marked *(not re-checked)* rests on the stage that wrote it (a time
measured then, a run not repeated, a document not at hand); the others were held to the
code by reading it.

**The data TLB and the keep**

- `dtlb_fill` (`jit.c`) translates each access a second time: the bridge's access
  (`jit_br_load` and the store's twin) has just translated it through
  `uam_execops_load`, and the fill translates the same address again to learn its page,
  shift and scope. A fill that took them from the access would save a walk-cache lookup
  (or an ISA walk) per fill on every hart.
- The x86 full changes that do not call `x86_tlb_flush` leave the region table as it was:
  the startup IPI, A20M, the SMM_FEATURE_CONTROL MSR, the SMRR MSRs,
  `uam_x86_set_smm_map`, `uam_x86_preset_amd_smm` and `uam_x86_set_smm_confine`
  (`x86_system.c`, `x86_msr.c`). Reset and
  INIT empty it with the rest of the state. Harmless: a full change keeps no entry, so no
  answer is wrong, but the stale regions keep their slots and are path-checked at every
  CR3 load until a walk-cache flush.
- The run loop's full data-TLB flush when a page becomes a code page (`run.c`)
  empties a kept hart's data TLB with the rest: a JIT write entry of that page is all that
  must go.
- `keeps_scopes` is asked at the fit step of sealing (`seal.c`), before the seal
  ops run and the model is fixed: an ISA whose answer depends on what a seal op settles
  would answer for the model as it was before it.
- A scoped change leaves `xlate_tables` set (no entry records where its answer came from),
  so a restore after one drops more than it must.
- `dtlb-kept` counts the entries left in the sets a change visits; the entries of sets it
  skips are kept and not counted.

**What no image tests**

- 32-bit paging on a kept x86 hart is tested at the translate level in `test_keep`, and by
  no image (`os-x86.S` runs 4-level paging, suite `kept`'s `pae.asm` PAE paging).
- The AArch64 host was checked under user-mode emulation only (18.5): no timing of any
  stage on that host.

**Tools**

- The skills tests need about 2.5 GB in an empty `TMPDIR` (at 2.2 GB four failed); the
  machine's `/tmp` has no more than that free *(not re-checked)*.

**Left by choice**

- Shared-code h8 is 0.6 to 0.9 % slower since stage 4 (18.6), most likely the bucket walk
  before a revalidation *(not re-checked)*.
- Stage 2's refill rule costs MIPS h4 1.3 % placement-averaged, likely `tlb_match` over
  the 16 entries for both new pages before every write (18.6) *(not re-checked)*.
- A kept PowerPC hart may run old code after a page-table edit that skips `tlbie` and is
  followed by a write of another segment register (stage 9's links, 18.9), as decision 1
  allows for data; an x86 kept hart may likewise after an edit of a global PTE with no
  INVLPG.
- A kept MIPS hart pays about 2 % where switches are rare (orig 1.020, m4 1.017; *not
  re-checked*), so the brick pays only on a busy multi-process guest; a kernel that maps
  itself non-global on x86 (kpti) keeps nothing.
- Tagging, x86 PCID and `INVPCID`, Book E, ARM, AVR32 and Xtensa keeps: not in step 5
  (18.1), each with its condition.

---

## 19. Step 6: the cycle clock

Section 5.4 says what a clock is and why a cycle clock; 5.6 says what stall cycles are;
5.8 what the runners promise. This section says what was written for step 6 of section
12, as section 18 did for step 5. It was written on 2026-12-13 from the tree at `3f173bb`
(ABI 55) and an inventory of time, counting and cost in it (every clock, timer, deadline,
limit, wait site, consumer of the instruction count, and the hot paths of the interpreter
and both JITs); the user accepted every recommendation on 2026-12-14, and those
decisions, which the text cites as decision 1 to 8, are in 19.21 with the ones taken
during the work. It replaces 5.4, 5.6 and 5.8 wherever they differ; 19.19 names each
place.

Step 6 landed between 2026-12-15 and 2026-12-17 (19.17). The subsections are kept as the
record of what was specified, made true to the tree at `b8febd8` (ABI 63): where the tree
departs from the plan (a name, a signature, a formula, a measurement that changed the
plan), the text says what the tree has and why. "Before step 6" describes the tree at
`7176d64` (ABI 58), where step 5 left it. File references are to `b8febd8`; what is left
is in 19.22.

### 19.1 What step 6 covers

**Status.** Done, 2026-12-17, ABI 63 (58 before; 59 for `cpu->cycles` and the timer's
clock, 60 for clock nodes, 61 for instruction costs in the IR, 62 for the 8051's timing
column, 63 for the 6502's). Every stage landed on main (`dc0a4f8..b8febd8`, 19.17), with
three stages beyond the plan that met the fuzz bar on a cycle clock (C5b, C6b, C7b) and two
fixes of code placement (`815530b`, `a37448d`). A board that places no cycle clock and no
clock node runs ember as before step 6: the identity gate, the emitted code of every gate
row and the device pins were identical at every stage, and a default machine's snapshots
did not move a byte.

**In step 6, as landed:**

- **Instructions and time apart.** `cpu->icount` stays a count of instructions on every
  hart. A hart on a cycle clock counts its own time beside it, `cpu->cycles`, and only
  time is what its deadlines, timers and devices see (19.2).
- **A cycle clock per hart:** a clock brick a hart advances by the cost of what it runs,
  derived from the machine's root clock by a ratio (19.3, 19.4).
- **Costs:** a static cost in every instruction marker's flags and one new IR op,
  `UAM_OP_COST`, for a cost known only at run time (a taken branch, a skip, a page
  crossing), emitted by lifters only for a hart that charges costs (19.5; decision 5).
- **The interpreter and both JITs** charge costs and stop a block where the instruction
  clock would, in time instead of instructions (19.6, 19.7).
- **Idle and spin skipping per hart** (19.8), and per-hart time on a machine of several
  harts in rounds of time under the turn runner (19.9; decisions 1 and 2).
- **`uam_device_stall` takes effect** on a cycle clock (19.10; decision 6).
- **The clock tree:** nodes with a parent, a multiplier, a divider and a gate, on any
  machine, changed at run time (ratio, gate and parent) with every pending timer below
  rescaled exactly (19.11; decision 7).
- **Cost tables** for the five 8-bit families, every model: the 8051 and 8052, the
  CIP-51, the Z80, the AVR cores, the 6502 models and the 8-bit PIC families; their
  reference boards stay on the instruction clock and take `-o clock=cycle` (19.12;
  decisions 3 and 4).
- **A unit-cost cycle clock:** per-hart time at one cycle per instruction for any ISA,
  `-o clock=unit` on every stock board (19.12).

**Not in step 6**, each with the step that owns it:

- Bus timing: a cycle offset per access inside an instruction, interrupts sampled at a
  marked cycle, wait states of a region, a DMA that steals another hart's cycles, the
  stepped interpreter (step 10). Step 6 left the hooks step 10 needs (19.10). (Built in
  step 10b, section 23, but for wait states of a region, deferred in 23.17; the sample
  point is the ISA's declaration, not a marked cycle.)
- The threaded runner and the atomic publication of a machine's clock and promise
  (step 9); 19.8 says what a cycle machine has to publish.
- The speculative hart runner (step 13); 19.9 states the properties it relies on.
- Cycle tables for out-of-order or deeply pipelined cores (x86-64 and the 32-bit ISAs):
  they get the unit-cost cycle clock only (decision 3).
- Baud timing of serial ports, power domains, PLLs beyond multiplier, divider and gate, a
  gate above a hart's own clock, widened spin detection (the TODO at the end of
  `src/exec/spin.c`), the clocks an interrupt's entry takes (19.12), per-hart time across
  machines (the link subsystem joins machines' clocks, unchanged).

**Order against step 5** (decision 8). Step 5 landed first (section 18, 2026-12-15). Its
stage 0 built the instruments the two share: the emitted-code check (`--jit-code`,
`tools/identity.sh code`, `83f2be1`, `3dd64af`) and the `--stats` counters of translation
changes (`532ed87`); C0 started on a tree that had them and built neither again.

**The three rules, and how they held:**

- **Nothing on a hot path moved for a hart without a cycle clock.** The emitted-code check
  was identical on every gate row in every stage; `interp.c` and `run.c` compile their
  default forms from the same preprocessed text as before (each cycle form is a
  translation unit of its own, 19.6), checked by disassembly; the speed of default boards
  is in 19.15. The one regression the bench showed (MIPS OS images, about 2 % after C4)
  was code placement, not work, and was fixed by grouping the hot path (`a37448d`, 19.15).
- **No signature of a device's `read`, `write`, `write_masked`, `peek` or `sync`
  changed.** The stock devices on the 8-bit boards count cycles with no code change: a
  board joins them to the hart's clock (19.12).
- **The state stream of default bricks stayed byte for byte,** and the snapshot format's
  version stayed 4. New records appear only on a machine that holds a cycle clock or a
  clock node (19.13).

### 19.2 The model: cycles, instructions and time

**What a cycle is.** The unit in which the CPU model's own documentation states its
instruction timings: a machine cycle of twelve oscillator periods for the classic 8051, a
system clock for the CIP-51, a T-state for the Z80, a clock for the AVR and 6502 cores, an
instruction cycle (four oscillator periods) for the 8-bit PIC cores. A hart's cycle clock
runs at the rate of that cycle; the board derives it from its oscillator (the root) with a
divider (19.3). A cost table is in these units: a transcription of the manual.

**Three counts.**

| Count | Where | Unit | Who advances it |
|---|---|---|---|
| instructions | `cpu->icount`, every hart | instructions (IMARKs executed) | every hart, on either clock |
| a hart's time | `cpu->cycles`, a hart on a cycle clock | cycles of its clock | that hart alone: costs, stalls, idle catch-up |
| the machine's timeline | the machine's clock (the root) | root ticks | on an instruction clock, the instruction counts plus idle ticks (`src/include/uam/sched.h`, the header comment); on a cycle machine, the tick the running hart stands at, never going back (19.9) |

On the **instruction clock** nothing changed: time is the instruction count plus idle
ticks, one clock follows the running hart (`run_on`, `src/exec/run.c`), and
`cpu->cycles` is not read.

On a **cycle clock** `icount` keeps counting instructions and stays the unit of everything
that counted instructions before: `-n`, the fuzz budgets and "instructions per exec", the
`@ICOUNT` and `--trace-after` origins, trace and history stamps, gdb and monitor steps,
`minstret`, MIPS Random, and the "no instruction in between" checks
(`hook_fired_icount`, `last_fetch_fault_icount`, `stall_icount`, x86 SMM `io_icount`).
Time is `cpu->cycles`: what the hart's deadline check compares, what its clock's
`uam_clock_now` returns, what devices on its clock count. 19.14 lists every consumer.

**Costs are at least one cycle.** A static cost is 1 to 4095; a dynamic cost adds 0 or
more. So time strictly increases with every instruction, and an instruction limit can be
turned into a time bound (19.6): L cycles of budget let at most L instructions start.

**Units when rates differ.** Every clock counts its own cycles; the timeline counts root
ticks. A clock X other than the root has an exact ratio to the root, `r = num/den` (the
product of the multipliers over the product of the dividers on its path, reduced), with
`r <= 1`: the root is the fastest clock of its machine (a fit rule and a run-time
refusal, 19.11), so every cycle edge of every clock falls on a distinct root tick. Since
the last change of its ratio (its epoch: root tick `t0`, count `c0`):

```
count_X(T) = c0 + floor((T - t0) * num / den)     cycles of X completed by root tick T
tick_X(c)  = t0 + ceil((c - c0) * den / num)      the first root tick at which X reaches c
first_X(T) = count_X(T - 1) + 1                   the first count whose tick is at or past T
```

`count` and `tick` are exact inverses (`count_X(T) >= c` exactly when `T >= tick_X(c)`),
computed in 128 bits with no remainder carried, so there is no drift however often a rate
changes (`uam_clock_count_at`, `uam_clock_tick_of`, `src/core/sched.c`). `first` is what
a hart's deadline uses (`uam_cycle_first`): the plan's `c0 + ceil((T - t0) * num / den)`
is not the inverse of `tick` below ratio 1 (at 2/3 and T = 2 it gives count 2, whose tick
is 3). At ratio 1 all three are the identity and take no multiply or division; at a whole
divider (`num` = 1, an 8051's twelfth) `tick` is a multiply and `first` one 64-bit
division (`545f7ab`). A hart on cycle clock H stands at timeline tick
`tick_H(cpu->cycles)`; a hart's count is its own and is never recomputed from the
timeline.

**Exactness.** Integer arithmetic only, every conversion in one direction rounded one
way (a deadline up, a count down), every quantity a function of guest state. Nothing in
19.6 to 19.11 depends on how a run is cut, on the backend, on the host or on host time:
the cut suites, the JIT-against-interpreter tests and the AArch64 runs of 19.16 say so
for every row they hold.

### 19.3 The clock header: `include/uam/clock.h`

What a board sees. `uam_clock_now`, `_arm`, `_cancel`, `_next`, `_set_hz` and `_hz` kept
their signatures and, on an instruction clock, their behaviour.

```c
/* ---- Clock nodes: a derived clock, on any machine (5.4's "clock tree node") ---- */
uam_clock *uam_clock_node(uam_machine *m, const char *name, uam_clock *parent,
                          uint32_t mul, uint32_t div);   /* before sealing; mul, div >= 1 */
/* Any time, sealed or not: a node's ratio to its parent, its gate, its parent. After
 * sealing a change takes effect at the timeline's now (brought up to the time of the
 * access that asked, 19.7) and rescales every timer armed on the node and below it
 * (19.11); UAM_ERR_INVALID, changing nothing, where the result would not seal. */
uam_status uam_clock_node_set(uam_clock *c, uint32_t mul, uint32_t div);
uam_status uam_clock_gate(uam_clock *c, bool running);
uam_status uam_clock_node_set_parent(uam_clock *c, uam_clock *parent);

/* ---- Cycle clocks: a clock its hart advances (5.4's "cycle clock") ---- */
uam_clock *uam_cycle_clock(uam_machine *m, const char *name, uam_clock *parent,
                           uint32_t mul, uint32_t div);   /* before sealing */

/* ---- Every clock ---- */
uam_clock *uam_clock_parent(const uam_clock *c);          /* NULL: the root */
/* The exact rate in Hz, num/den reduced (uam_clock_hz: the rate rounded down). */
void       uam_clock_rate(const uam_clock *c, uint64_t *num, uint64_t *den);
```

`uam_clock_node_set_parent` is beyond the plan: the stage's brief asked for reparenting,
and it is tried and refused as the other two settings are.

- **A clock's count.** `uam_clock_now(c)` is the count of `c` at the timeline's now:
  ticks for the root, cycles for a node (`count_X`), the hart's `cpu->cycles` for a cycle
  clock. A node's count is continuous across a change of its ratio and stands while a
  gate on its path is closed; a device that counts the cycles of its clock needs nothing
  when the rate changes (19.11).
- **Timers are armed in their clock's count:** `uam_clock_arm(c, t, when)` with `when` a
  count of `c`; `uam_clock_next(c)` on a node is the earliest count armed on it. The
  machine's one scheduler orders every clock's timers on the timeline.
- **`uam_clock_set_hz` is for the root.** On a node or a cycle clock it returns
  `UAM_ERR_INVALID`: their rate is their ratio. `uam_clock_hz` of a node is its rate
  rounded down.
- **The conversions of `uam/dev/clock.h`** (`uam_clock_cycles`, `uam_clock_ticks`) are
  exact for a clock whose rate never changes. A device on a clock that changes rate counts
  that clock's cycles instead, as the gptimer, the CTC and the 8051's timers do. The
  constructor is named `uam_cycle_clock` because `uam_clock_cycles` is that conversion.
- **A board writes, for an 8051 at 11.0592 MHz** (`boards/mcs51_ref.c`, `clock=cycle`):

  ```c
  uam_clock_set_hz(uam_machine_clock(m), 11059200);
  uam_clock *mc = uam_cycle_clock(m, "hart0.clock", uam_machine_clock(m), 1,
                                  uam_mcs51_osc_per_cycle(cfg));     /* 12: a machine cycle */
  uam_hart_set_clock(uam_machine_hart(m, 0), mc);
  uam_device_set_clock(timer, mc);         /* Timer 0 and 1 count machine cycles */
  ```

**The timer,** an author type whose size is in the ABI handshake, gained two members, last
(ABI 59):

```c
struct uam_timer {              /* the clock's to link and unlink: owners read nothing here */
    uint64_t     when;   /* absolute tick of the machine's timeline (the root clock) */
    uam_timer_fn fn;
    void        *ctx;
    bool         armed;
    uam_timer   *next;   /* sorted by when, ties in the order armed; owned by the clock */
    uam_clock   *clock;  /* the clock it was last armed on; NULL: the root */
    uint64_t     due;    /* its deadline in that clock's count; unused on the root */
};
```

Arming on the root stores `when` and sets `clock` to NULL, so a timer moved from a node to
the root is no longer rescaled with the node; arming on any other clock stores `clock`,
`due` and `when = tick_X(due)`, or `UAM_SCHED_PARKED` while the clock is stopped.

**Behind the header** (the core's `src/include/uam/sched.h`). `struct uam_clock` stays
`{brick, sched, hz}`: the root and the first member of every derived clock. A node is a
`uam_node_clock` (the clock, then parent, `mul`, `div`, its own gate, the derived ratio
`num/den`, whether it runs, its index among the machine's clocks, its epoch `t0`, `c0`,
its name); a cycle clock is a `uam_cycle_node`, a node whose count is its hart's
`cpu->cycles`, with the shadow of 19.7 and the several-hart fields of 19.9. The node
table is the machine's last member (`uam_machine.clock_nodes`), so neither `uam_sched` nor
any offset of `uam_machine` moved (`815530b`). The scheduler gained what the plan said it
would not need: `src/core/sched.c` has the epochs, the exact rescale of 19.11, parked
timers, the whole-divider multiply, and `uam_sched_run_due_to` for several harts (19.9).
`uam_sched_now` and the timer list's order are as before, and an instruction-clock
machine runs the old paths: the root's `arm` and `next` are the scheduler's own.

**Fit rules** (each a refusal naming the clock and the reason, `tests/unit/test_seal.c`,
`tests/unit/test_clock_tree.c`):

- every hart of a machine counts on a cycle clock, or none does (the instruction clock
  follows whichever hart runs and cannot stand beside a hart counting its own time);
  since C8 several harts each on its own cycle clock are allowed;
- a cycle clock is counted on by exactly one hart (devices may also count on it);
- a hart's clock is of its machine;
- a node's or cycle clock's parent is of its machine, and parents form no cycle;
- no clock is faster than the root, and the terms of a ratio (and of its rate in Hz)
  fit 64 bits;
- a hart's clock has no gate above it that is closed.

What is fixed at sealing (4.3's row "which clock brick a hart counts on, and its tick
scheme"): whether a hart counts cycles, and whether it charges its model's costs or one
cycle per instruction. What may change at any time (4.3's "a clock node's rate"): a
node's ratio, gate and parent.

**Calls beyond 19.3's plan, all public:** `uam_clock_node_set_parent` (above),
`uam_hart_idle_cycles` (19.4, for `--stats`), `uam_board_clock_option` (`uam/boards.h`:
`-o clock=insn|unit` on every stock board, 19.12), `uam_mcs51_osc_per_cycle`
(`uam/isa/mcs51.h`: the divider a board puts between an 8051's oscillator and its cycle
clock) and the 6502's `uam_m6502_timing` (19.5).

### 19.4 Harts on a cycle clock: `uam/hart.h`, `uam/cpu.h`

```c
/* hart.h. Before sealing (UAM_ERR_SEALED after it). The clock the hart counts on: the
 * root, a node or a cycle clock; on a cycle clock the hart keeps time of its own. */
uam_status uam_hart_set_clock(uam_hart *h, uam_clock *c);
/* On a cycle clock: charge one cycle per instruction whatever the CPU model's costs (the
 * honest brick for an out-of-order core, 5.4). An ISA without a table charges one cycle
 * per instruction anyway. */
uam_status uam_hart_set_unit_cost(uam_hart *h, bool unit);
/* The hart's time: its cycle clock's count; 0 on any other clock. Of them, those skipped
 * while it waited (an idle skip, a catch-up with the timeline). */
uint64_t   uam_hart_cycles(const uam_hart *h);
uint64_t   uam_hart_idle_cycles(const uam_hart *h);
```

```c
/* cpu.h, in uam_cpu as before. */
uint64_t icount;          /* instructions issued (IMARKs executed), on every clock */
/* The deadline and native stop, in the unit the hart's clock counts: instructions
 * (icount) on the instruction clock, cycles on a cycle clock. */
uint64_t icount_deadline;
bool     exit_request;
uint64_t icount_stop;
...
/* cpu.h, last in uam_cpu (ABI 59). */
uint64_t cycles;          /* on a cycle clock: this hart's time, in its clock's cycles */
```

The two fields keep their names (16.1's rule against renaming without a change of
state); their comment states the unit. `cycles` is the last member, not beside `icount`,
where it would move offsets native code uses and change default rows' emitted bytes (C0's
prototype and C1 placed it last; on AArch64 its offset is past a scaled load's reach and
costs one more instruction, 19.7). `uam_cpu_request_exit` is unchanged.

At sealing a hart on a cycle clock that charges costs sets its builder's flag
(`uam_builder.costs`, in the struct's tail padding), which `uam_lift_cycles` returns
(19.5); the machine records the clock in `uam_machine.cycle` (its last member), and the
run loop, the interpreter and the JIT choose their form from the hart's clock (19.6,
19.7). The machine's clock brick becomes the type `timeline` (it keeps its name `clock`
and its place in the list); each cycle clock and node is a brick of kind clock with type
`cycle-clock` or `clock-node`. The cycle clock's epoch is taken at sealing at the
timeline's now with `c0 = cycles`.

### 19.5 Costs in the IR: `uam/ir.h` and the lifter's calls

**A static cost on the instruction marker.** Bits 4 to 15 of an IMARK's flags
(`UAM_IMARK_COST_SHIFT`, `UAM_IMARK_COST_MAX` 4095, `UAM_IMARK_COST_MASK`) hold the
instruction's static cost in cycles of the hart's clock; 0, every instruction-clock
block's value, means 1 (`uam_imark_cost`). The printer shows it as `,cost=N`. 4095 is
AArch64's add immediate, so a static cost is one host instruction on both hosts; a cost
above it is the maximum on the IMARK and a COST of the rest.

**A dynamic cost: one new op** (decision 5), last in the opcode table (51 ops):

```c
/* UAM_OP_COST a: the hart's time advances by the value of a (a temp or an immediate of
 * the op's width, 1..64 bits, zero-extended), there. Guardable; an effect: never removed,
 * never moved across an IMARK or an EXIT. */
```

A taken branch is the guarded form (guard = the branch condition, `a` = the extra
cycles); a page crossing, a skip of one or two words, or a PCL write through an FSR
computes `a` (or its guard) with ordinary ops first. One op covered every data-dependent
cost of the tables in 19.12.

**The lifter's calls** (`include/uam/ir.h`, the builder):

```c
bool uam_lift_cycles(const uam_builder *b);   /* does this block charge costs? */
void uam_cost(uam_builder *b, uint32_t cycles);   /* the static cost of the last IMARK */
void uam_cost_dyn(uam_builder *b, uam_ref a, uam_ref guard);   /* UAM_OP_COST a under guard */
```

The guard is `uam_cost_dyn`'s argument (`UAM_REF_NONE`: always), as on every other
emitter; the plan's "`uam_guard`" does not exist. Both calls do nothing on a block that
does not charge costs (an instruction-clock hart, or one on unit cost), so a lifter calls
them unconditionally and **an instruction-clock hart's IR is as before, byte for byte**.
A lifter that computes a dynamic cost's operand does so only under `uam_lift_cycles`: the
first form of the PIC's PCL-write cost emitted its operand's ops on every clock, and the
emitted-code check caught it on the default PIC rows before it landed (C7). The verifier
admits the cost bits and the op; the optimizer keeps COST in place as an effect;
`blk->n_guest` keeps counting IMARKs; the spin candidate test accepts COST, and
`uam_spin_pass_cost` (`src/exec/spin.h`) sums a fixed pass's cost (19.8).

**Where the table lives.** In the ISA module's lifter, per CPU model (5.4): an opcode map
per timing column. The plan said each 8-bit model config gains a member naming its
column; two did:

| ISA | What names the column |
|---|---|
| 8051 | `uam_mcs51_config.timing` (ABI 62, in the struct's tail padding: size and offsets unchanged): `UAM_MCS51_TIMING_NONE`, `_CLASSIC`, and `_CIP51`, a value added in C6 without an ABI change (no layout moved) |
| 6502 | `uam_m6502_config.timing` (ABI 63, in the tail padding): `UAM_M6502_TIMING_DATASHEET` or `_W65C02S`; the latter refused on an NMOS model |
| Z80 | nothing: both models share one table |
| AVR | the core family and the PC width the config already has |
| PIC | the family and XINST the config already has |

A board's own model chooses a column as the reference ones do. A board does not edit a
table in step 6: memory wait states, the board-side reason to, are bus timing (step 10;
as built, a device's stall at its access, a region's data wait states deferred, 23.17).
Where the table says nothing (an ISA without one, a model with no column, or unit cost),
every instruction costs one cycle.

### 19.6 What a block does on a cycle hart: interpreter and run loop

**The interpreter's cycle form** (`src/exec/interp_cycles.c`, which compiles `interp.c`
with `UAM_INTERP_CYCLES` 1), per IMARK:

```c
if (!first && !cont && (BREAK || cpu->exit_request || cpu->cycles >= cpu->icount_deadline))
    return INTERRUPTED;                       /* before this instruction, as before */
...
cpu->icount++;
cpu->cycles += uam_imark_cost(in);
```

and `UAM_OP_COST` adds its operand to `cpu->cycles`. After each move the timeline's
shadow is set where one is kept (19.7). The stop point is the instruction clock's rule
read in time: a block stops before the first instruction (not the block's first, not a
continuation) whose start is at or past the deadline; an instruction that starts before
the deadline runs whole even if it ends past it. The time limit on a cost table is the
exception since 22.17's fix: there a hart stops before an instruction that would end past
the limit, its dynamic costs taken at their worst (`run.c`'s `limit_rule`;
`docs/clock.md`, "The time limit on a cost table"). A faulting instruction is charged its
static cost (its IMARK ran); an interrupted one is not.

**The run loop's cycle form** (`src/exec/run_cycles.c`, which compiles `run.c` with
`UAM_RUN_CYCLES` 1; the loop's body is `src/exec/run_loop.inc`, included by both forms
with `cyc` a compile-time constant). `uam_machine_run` dispatches on `uam_machine.cycle`,
once per run. The plan's always-inline `run_loop_form(..., const bool cyc)` changed the
default's code (its stack frame, its register allocation and what the compiler inlined
around it), so each cycle form is a translation unit of its own and the default forms'
objects disassemble as before (C1). The cycle form differs at four places:

1. **The deadline,** in the hart's cycles:

   ```
   deadline = min( first(next timer),        the hart's first cycle at or past it
                   first(time limit),
                   first(barrier),           several harts only (19.9)
                   the instruction bound )   (2 and 3 below)
   ```

   computed per block, inline without a division at ratio 1 and with one 64-bit division
   at a whole divider (`a8a4180`, `545f7ab`); no deadline cache was built (C0 measured
   none needed, 19.7).
2. **The instruction limit as a time bound.** Every instruction costs at least one
   cycle, so a deadline `room` cycles away lets at most `room` instructions start. The
   bound is anchored where it is set (`2c2d6c4`): `limit + (cycles - icount)` as they
   stood then, which stays safe while `cycles - icount` does not fall, and is set again
   only when reached or after a restore. Setting it at every pass of the loop (C3, C4)
   made where a block stopped depend on the host poll's phase, so a repeated fuzz input
   stopped at new mid-block pcs and was translated again (C5b). At a cost of one it stops
   exactly where the instruction clock does (`061ee72`). `-n`, the slice of a run, the
   fuzz budgets, the gdb and monitor steps and `--snapshot-at` stay exact in
   instructions, with no instruction compare in native code.
3. **The bound by whole blocks** (`b67400c`; departure, C6b). Where the instruction bound
   is what stops a hart whose blocks charge costs (it falls before the timers' deadline),
   the run loop bounds it by whole blocks instead (`bound_by_blocks`, `src/exec/run.c`):
   a block that fits runs with the timers' deadline only and chains into as many more as
   fit at the size of the largest block the hart translated (`uam_exec.max_guest`, last
   in the struct); the block the limit falls inside runs alone, to a deadline at the
   start of the instruction it stops at, from its static costs. Read as a time bound
   alone, the Z80's costs of 4 to 23 reached the bound part-way through a block about
   sixty times per timed-out fuzz exec, each at a new pc. Since C7b the chain's hop budget
   is refilled in native code by the same rule (`07689fb`: `uam_jit_chain_refill` and
   `jit_br_refill`, 19.7), so a chain of blocks shorter than `max_guest` does not come
   back to the run loop at every hop budget. Every run stops at its bound with the cycles
   it had and timers fire where they fired; the translations are the instruction clock's.
4. **Idle, catch-up and spin** (19.8).

Everything else in the loop (firing due timers, interrupts between blocks, hooks, reset,
the data-TLB checks) is unchanged and runs on the timeline.

### 19.7 The hot path in native code

**What the JIT emitted before step 6, and still emits for a default hart:** per checked
IMARK, x86-64 `inc r13 ; jg stub`, AArch64 `adds x23,x23,#1 ; b.gt stub`; `r13`/`x23` is
`icount - icount_stop`, negative until the block must stop. With an add of c > 1 the same
pair would test "old > stop - c" and stop up to c - 1 cycles early. C0 prototyped three
forms that keep the stop point exact (L, A and P, below) and measured them; the rule took
L.

**Form L (lag), as landed** (`db69cf8` x86-64, `a55d45e` AArch64). The stop register holds
`cycles - stop` at the *start* of the current instruction; the current instruction's
static cost is *pending* (`cp`, a translate-time constant) until the next IMARK adds it;
`ck` counts the IMARKs not yet added to the instruction count. Both live in the emitter
(`uam_jit.cyc`, `.cp`, `.ck`, at the end of the struct):

| Place | x86-64 | AArch64 |
|---|---|---|
| where the cycles live | `r13` = `cycles - stop` | `x23` = `cycles - stop` |
| where the instruction count lives | memory: `add qword [r14+icount],k` where it must be settled | `x14` (`CNT`), caller-saved: stored before and reloaded after every C call |
| first IMARK of a block | nothing; `cp` := its cost | nothing |
| checked IMARK, `cp` = 1 | `inc r13 ; jge stub` | `adds x23,x23,#1 ; b.ge stub` |
| checked IMARK, `cp` > 1 | `add r13,cp ; jge stub` | `adds x23,x23,#cp ; b.ge stub` |
| checked IMARK, `cp` = 0 (after a bridge) | `test r13,r13 ; jns stub` | `cmp x23,#0 ; b.ge stub` |
| unchecked (CONT) | `add r13,cp` (`lea` with flags live) | `add x23,x23,#cp` |
| `UAM_OP_COST` | `add r13,reg`; two instructions from a spilled temp | `add x23,x23,xN` |
| stop stub | no undo (the register is the stop point); the count settled | the same |
| bridge before (`cyc_flush`) | `cycles = ic_base + r13 + cp`, the count settled | the same, `cycles` through `x16` (past a scaled offset's reach) |
| bridge after (`cyc_reload`, the reloading rebase) | `r13 = cycles - icount_stop` | the same |
| chained EXIT | the count settled; `add r13,cp ; jge out` (`cp` 0: `test ; jns`) | the count settled; `adds ; b.ge` |
| any other way out | `cyc_settle`: `cp` and `ck` added, then the shared epilogue | the same |

Why the stop point is exact: at a checked IMARK i the register is `start(i) - stop`
(previous static costs added, dynamic costs added where they ran, a bridge's reload
included), and the stub is taken exactly when `start(i) >= stop`, the interpreter's
test. **Departures from the plan's table, as landed:**

- `inc` where the pending cost is one (C0's figures: `add r13,1` missed the per-kernel
  bar, `inc` met it).
- **Repend at joins after a bridge.** A bridge sits on a slow path (an inline access's
  miss, a guarded call); its path settles `cp` and `ck` before the call, the path that
  skipped it does not, so after the call the bridge's path takes them back (`cyc_after`,
  `sub r13,cp` and the count's subtraction) and the two join with the same pending
  state.
- **The timeline is brought up by its readers, not at bridges.** At a ratio other than
  1 the scheduler counts a shadow of the hart's time (`uam_cycle_node.tl`, sched.h). C4
  moved the shadow at every bridge through wrappers (`jit_brc_*`) that called a 128-bit
  division; that cost the 8051 fuzz target a quarter of its throughput (C5). Since C5b
  (`a5c3880`) native code and its bridges leave the shadow behind; the run loop brings it
  up when native code returns, and every reader a bridge can reach brings it up first:
  `uam_clock_now`, `uam_device_now` and a clock change, through `uam_machine_time_sync`
  (`src/include/uam/machine_core.h`). The wrappers are gone; both emitters call the
  `jit_br_*` bridges of the instruction clock.
- **A guarded constant COST right before an EXIT under the same guard is folded into
  that EXIT's pending cost** (`edd5640`, `jit_cost_folds`): the taken branch's cost is
  added on its exit's way out only. The 6502's, AVR's, PIC's and CIP-51's branch costs
  fold; the Z80's do not (its writes come between the COST and the exit).
- **The spent path calls `jit_br_refill`.** A cycle translation's chained exit whose hop
  budget is spent calls the refill bridge (19.6, 3), which gives the next budget from the
  settled count or refuses where `chain_check` would stop, and jumps back to the hop if
  it gave one. Cycle form only; the instruction clock's spent path is as before.
- The plan's sub-choice for the instruction count: on AArch64 `x14`, as C0 recommended by
  instruction count; on x86-64 the memory add, which C0 measured as free there.

**What C0 measured, and the rule** (2026-12-15, at `7176d64`). The prototype (in a
throwaway worktree, not landed) built L, A and P in both emitters on a unit-cost cycle
hart and measured them on x86-64 (Ryzen 9 7950X, `taskset -c 4`, 11 interleaved rounds,
medians; the xbench kernels at 2000 rounds; the 19 OS variants; "pa" averages four
placements of the runner's code). AArch64 was decided by instruction counts and checked
for correctness under user-mode emulation: no AArch64 hardware was available.

| Against the instruction clock | Kernels, 12 ISAs (96) | OS variants (19) | Fuzz havoc rv32 / 8051 |
|---|---|---|---|
| prototype with no form / `7176d64` (default hart) | 1.0007, worst 1.023 (pa) | 1.0084, worst 1.025 (pa) | 0.997 / 1.012 |
| **L, `inc` at `cp` = 1** | **1.0156, worst 1.091 list/x86 (pa)** | 1.0102, worst 1.020 (pa) | 0.998 / 0.985 |
| L with `add r13,1` | 1.024, worst 1.120 matmul/lx106 | 1.013, worst 1.039 | |
| A: check, then add | 1.069, worst 1.180 matmul/pic32mx | 1.028, worst 1.098 | 0.995 / 0.973 |
| P: one check per block, slow path on the interpreter | 0.922, worst 1.083 (pa) | 0.997 (pa) | 0.994 / 1.008 |

The rule (L if within 5 % geometric mean and no kernel over 10 %; P only if L misses) took
L. P is faster than the instruction clock itself (it drops the per-instruction check) but
lifts a block at a mid-block pc after every deadline and needs the most emitter work.
Emitted bytes, L over the instruction clock in the prototype: x86-64 1.067, AArch64 1.172
with the count in memory; as landed with `x14` (C4), +6.7 % and +8.5 %. A deadline cache against recomputing the
deadline per block: within noise either way (the run loop is reached once per unchained
exit, not per block), so none was built.

**Proof by construction that nothing changes without a cycle clock, as checked.** The
emitter branches on `j->cyc` at translate time, once per IMARK, bridge and exit; the
instruction-clock branch is the code as it was, textually. An instruction-clock hart's IR
is as before (19.5), so the same emitter sees the same input and emits the same bytes.
`uam_jit_run` is as before (the cycle entry, `uam_jit_run_cycles`, shares inline parts
with it and its object was checked by disassembly). Checked at every stage: the
emitted-code check of 18.5 identical on every default row; the identity gate; the bench.

**The reloading rebase.** On a cycle hart the code after a bridge reloads `cpu->cycles`,
so whatever a bridge adds to the hart's time takes effect before the next stop test: a
stall (19.10), an exit request. The instruction clock's rebase is unchanged.

### 19.8 Idle and spin

**One hart, idle.** As before on the timeline: the timeline skips to the next timer, and
the hart catches up to `first(now)`, the first of its cycles at or past the timeline;
those cycles are its idle cycles (`uam_hart_idle_cycles`, `--stats`). Catch-up happens
whenever the timeline is ahead of the hart: an idle skip, a skip of the host bridge or of
a link node, the start of a run, a restore from a hook (`uam_cycle_catch_up`, inline when
nothing moved). The stall count, the livelock and deadlock stops and the host bridge's
shortening of a skip are unchanged and read root ticks. A WAIT instruction costs what its
table says; the Z80's HALT costs 4 T-states, then the hart idles.

**Several harts, idle: each hart catches up.** On a cycle machine a hart that waits with
no wake has its time set to its barrier (19.9: the round's end or the next timer,
whichever first), counted idle, and gives up its turn. When a whole round retired nothing
and no hart woke, the machine skips to the next timer as the instruction clock does.
Deterministic: the catch-up target is a function of the timer list and the round.

**Spin skipping** (`src/exec/spin.c`, step 6b of the run loop). On a cycle hart the pass
is evaluated first (`uam_spin_fixed` runs one pass on a copy of the register file), and
its cost, static and dynamic, summed (`uam_spin_pass_cost`). With the state fixed every
pass costs the same, so the passes that start before the deadline are added at once:
their cost to `cpu->cycles`, their instructions to `cpu->icount`. The deadline already
holds the instruction bound, so the skip never passes an instruction limit. Nothing else
changed: the candidate test, the give-up count, `UAM_SPIN_SKIP=0`. Measured: the 8051's
`SJMP $` for 10^8 instructions takes 0.004 s with skipping against 1.72 s without.

**Z80 jump-to-self loops are never skipped, on any clock.** Every Z80 instruction adds
its opcode fetches to R, so a `JR $` or `DJNZ $` pass writes a register and
`uam_spin_candidate` refuses it (`JR $` for 10^8 instructions: 2.31 s with skipping on,
2.30 s off). Skipping them needs a wider spin detection (a register advanced by a constant
per pass), which 19.1 leaves outside step 6 and which would touch the default path; the
user accepted it as it is (19.21). The loop's time is pinned without skipping
(`selftest-cycles` on the Z80).

**What the threaded runner (step 9) will read.** *(Step 9 publishes neither number: a
machine's act is its world time, 22.3 and 22.15.)* A machine, not a hart, is the unit of
threading (5.8). A cycle machine's two numbers step 9 has to publish are its **floor**,
the least of its harts' ticks (what the `timeline` record saves, 19.13), and its
**promise**, the next timer's `when` (the scheduler's head). Both are functions of guest
state at the end of a round. Step 6 added no field for either: the floor is computed where
it is needed (`floor_of`, `src/exec/run.c`), the promise is read from the timer list.

### 19.9 Several harts on cycle clocks

Stage C8 (decision 1), `43abf3a`. The cycle form of the turn runner is `run_smp` under
`UAM_RUN_CYCLES` in `src/exec/run.c`; the instruction clock's turn runner and run loop
are untouched (their objects as before).

**Rounds of time.** A round covers `--quantum` **root ticks** (default 4096): when a round
begins (no hart running) its end is `(now / q + 1) q`, held in the run state's
`slice_left`. Each hart in hart order runs from its own time to its **barrier**,
`min(round end, next timer)`, in its own cycles (`first(barrier)`). **A timer is a
barrier:** no hart passes it; after every hart has had its turn, what is due where all of
them stand fires (`uam_sched_run_due_to` at the floor, the least of the harts' ticks), and
the round goes on if the floor is short of its end. **A limit is a pause, never a
barrier:** the instruction limit stops a run mid-turn (a MIPS delay slot may pass it by
one, the rest of the limit saturating at 0), and so, since the turn cuts (23.19, "Turn
cuts"), does the time limit: the running hart pauses where it would start an
instruction at or past the limit (its first cycle at the limit, `first(limit)`, folded
into the turn's deadline), where its cost table's hold rule applies (19.6,
`limit_rule`), or where a waiting hart's catch-up to its barrier would pass the limit (it
catches up to `first(limit)` and the run pauses, the hart still waiting). **The limit is
tested before the barrier:** a limit on a round's end or a timer's tick pauses the turn
there as any limit does, and a round in which no hart ran stops its idle at the limit,
counting no stall round there, whether or not a timer is due at it (the next run goes on
with the idle, which reaches the timer and counts it). So the state at a pause at T is
the same whether a timer due at T was armed before the run or after it (23.19, "The limit
before the barrier"; before it the barrier was tested first, a limit on one ended the
turn, and a message due at a world's bound left two states). The run stops
with `UAM_STOP_TIME_LIMIT`, the running hart, the rest of the round and whether any hart
ran in it as they stand, and the next run goes on in that turn. So cuts, by either limit,
do not move the interleaving: a run cut anywhere and run on, in one run or in many, ends
in the uncut run's state. (Before the turn cuts the time limit was part of the barrier and
ended every hart's turn there, so a cut moved the interleaving after it.)

**As landed, beyond the plan:**

- **The barrier is read again mid-turn,** as timers are armed and cancelled, not only at
  round boundaries: a timer a device arms in a hart's turn is a barrier at once. Every arm
  happens at a deterministic point of the hart's own instruction stream, so this does not
  depend on the backend or the cut (pinned, 19.16).
- **The part of the round before a timer is not saved:** it is `min(round end, next
  timer)`, both restored.
- **A timer may fire one tick late against its own `when` at an unlike ratio:** it fires
  with the timeline at the latest time a hart has shown it, which at 2/3 can be a tick
  past the floor (the hart's first cycle past tick 1000 is at tick 1001).
- **A hart after the first in a round reads the timeline as the first left it** (the
  monotone timeline below); one that runs past it moves it on.
- **A reservation (LR/SC, LL/SC) is dropped at each turn's end** (when the hart reaches its
  barrier or waits), as the instruction clock drops it at a slice end.

**What a shared device sees** (decision 2). Inside a round hart 0 has run to its barrier
before hart 1 starts, so hart 1 may touch a device at an earlier time than hart 0 did.
The timeline is kept **monotone**: every hart of such a machine is followed through its
shadow (at ratio 1 too), never below `lo`, the timeline as its turn began; a device on the
root or on a node reads that. A device on a hart's own clock reads that hart's count. So
a device never sees time go back, the error is bounded by the quantum, and the order of
accesses inside a round is the turn order. The machine's `cycle` slot names the running
hart's clock (`uam_cycle_node.cur`), so the readers of 19.7 bring up that hart's shadow.
A stall lengthens the time of the hart that mastered the access; a rate change takes a
cycle clock's epoch at its hart's own time.

**Per-hart devices.** A board joins each hart's local timer device to that hart's clock
where it wants that hart's time; the ISA modules' counters read `cpu->clock`, the hart's
own clock (19.14). RISC-V `mcycle` reads the hart's clock where it has one of its own
(`940cce8`).

**What stays.** The stall count is rounds in which no hart retired an instruction; `-n`
counts every hart's instructions; where the rounds stand is in snapshots (19.13).

**What the speculative runner (step 13) relies on,** and step 6 gives: a hart's cycles
depend only on what it ran, the stalls of its own accesses and catch-ups to barriers that
are functions of guest state; its clock state is a few plain words (`cycles`, `icount`,
its clock's epoch and shadow); and a turn ends at the next timer, as an epoch would.

**Unlike harts at unlike rates:** `rv32-mips-test` takes `-o clock=unit` and, with it,
`-o mips-div=N`, the MIPS hart's clock at 1/N of the root (`57020bd`); its rows run at one
rate and at two (19.16).

### 19.10 Stall, and the time of an access

**The time of an access stayed what it was:** the accessing hart's time after its
instruction was counted, now the instruction's start plus its static cost and the dynamic
costs already run. On unit cost that is the instruction clock's number, which keeps the
equivalence of 19.16. Step 10 replaces "plus its static cost" by "plus the access's
offset": in form L that is the flush's immediate `cp` becoming the offset (as built on a
bus-timed hart only, `jit_cyc_disp`, 23.19 T1).

**`uam_device_stall(dev, cycles)` takes effect on a cycle machine** (decision 6;
`src/machine/seal.c`): it adds `cycles` of the accessing hart's clock to that hart's
`cpu->cycles` (the master is in the access record; a stall from a tool's access or a
device's DMA does nothing). The interpreter reads `cpu->cycles` directly; both JITs reload
it after the bridge (19.7). The rest of the instruction and the next stop test see the
stalled time. On the instruction clock it stays ignored (`tests/unit/test_clock.c` pins
it); `test_cycles` pins it on a cycle clock. What stays for step 10 is what needs offsets:
a stall at the cycle of the access, and a DMA stealing cycles from a hart that made no
access (both built in step 10b: 23.19 T1, T2 and T5).

### 19.11 The clock tree at run time: rate changes and exact rescale

Nodes change ratio, gate and parent after sealing (decision 7). **A change at root tick
T** (`uam_sched_change`, called by `uam_clock_node_set`, `uam_clock_gate` and
`uam_clock_node_set_parent` through one try, `node_try` in `src/machine/clock_node.c`):

1. A setting equal to the current one is a no-op: no epoch is taken, the cycle in
   progress goes on.
2. The setting is checked first for every clock below the node and every hart's clock
   below it; a setting that would make a clock faster than the root, leave a term beyond
   64 bits, close a gate above a hart's clock, or name a parent of another machine or
   below the node is refused with `UAM_ERR_INVALID`, logged at the debug level (it is the
   guest's doing), and changes nothing; the device that asked decides what its register
   reads back.
3. T is the timeline's now after it is brought up to the asking access's time
   (`uam_machine_time_sync`). The node and every clock below it take a new epoch at T:
   `c0 = count(T)` under the old ratio (the cycle in progress restarts at T), `t0 = T`. A
   cycle clock below takes its epoch at its hart's own time, `(tick(cycles), cycles)`
   (equal to T with one hart).
4. Every armed timer on the node or below keeps its `due` and gets `when = tick(due)`
   under the new epoch; the affected timers are taken out in list order and put back in
   order of (new `when`, old position), so ties keep their order.
5. A stopped clock's count stands; its timers park at `UAM_SCHED_PARKED` (`UINT64_MAX`,
   sched.h), still in the list and still saved, and are converted again when the gate
   opens. The plan named `UAM_SCHED_TIME_MAX`, which the timeline reaches: a parked
   timer would have fired at the horizon (`test_limits` caught it).
6. Each hart whose clock is below the node is asked to leave its block, so the run loop
   computes its deadline in the new ratio.

Cost: a walk of the timer list per change; a change is a guest register write, not a hot
path.

**Lazy device counters across a change** (the CTC, the 8051's timers, the gptimer): each
counts the cycles of its clock, and a clock's count is continuous across a change, so
`now - last` stays right with no code in the device. **Devices with a fixed input rate**
(PIT, ACPI PM, HPET) convert root ticks with a constant: a board that wants them to follow
a clock places them on a node of their rate whose ratio never changes. The LAPIC's
`bus_hz` parameter stays the LAPIC's.

**Who changes a node:** a board's clock-controller device, in its write op; an ISA module
through `cpu->clock`'s parent where an architecture has a clock register. No reference
board does either in step 6: the CIP-51's clock-control register is not modelled, and
`mcs51-ref` places its timer prescaler as a fixed node (19.12). The tree is exercised by
`test_clock_tree` (19.16).

### 19.12 Cost tables for the ISAs, and the devices on those boards

**Which ISAs** (decision 3): the five 8-bit families, every model, whose documents give a
cycle count per instruction; the proving set (the 8051 and CIP-51, the Z80) first.

| ISA, models | Unit | Dynamic costs | Source | Device that counts cycles on `clock=cycle` |
|---|---|---|---|---|
| 8051, 8052 | machine cycle (12 oscillator periods): 1, 2 or 4 | none | the MCS-51 family user's manual, instruction set table | Timer 0/1 (`devices/mcs51_timer.c`) on the hart's clock: one count per machine cycle |
| CIP-51 | system clock | taken conditional branches, +1 under the branch's condition | the CIP-51 instruction set summary of the data sheets of parts with that core | Timer 0/1 on a node `timer.clock` at a twelfth of the system clock (the prescaler at reset) |
| Z80 (nmos, cmos) | T-state | JR cc and DJNZ +5, CALL cc +7, RET cc +6 taken; a repeating block instruction +5 each time it repeats | the Z80 CPU user manual's T-state counts | the CTC (`devices/z80_ctc.c`) on the hart's clock: its prescaler of 16 or 256 counts T-states |
| AVR (e, eplus, xm, xt, rc) | clock | a taken branch +1, a skip +1 per word skipped; per-core columns for loads, stores, calls, returns, PUSH/POP | the AVR instruction set manual's per-core cycle columns | the gptimer on the hart's clock |
| 6502 (nmos, 2a03, 65c02) | clock | a taken branch or BBR/BBS +1, +1 more to another page; an indexed read crossing a page +1; 65C02 decimal ADC/SBC +1 | the 6500 family programming manual's cycle tables; the W65C02S data sheet | both gptimers |
| PIC (baseline, mid, enhanced, pic18) | instruction cycle (4 oscillator periods) | a skip that skips +1 (on PIC18 the skipped second word runs as a one-cycle NOP: the table's 3 over two instructions); a PIC18 branch taken +1; a PCL write +1 on a one-cycle instruction (static where the address is constant, computed through an FSR or BSR); an enhanced-core indirect access to program memory +1 | the instruction set summaries of each family's data sheets | the gptimer on the hart's clock (the baseline model has none) |

**Approximations recorded per ISA** (each a reading of the manual or a rule where it says
nothing; the C5, C6 and C7 rows of 19.17 have their commits):

- **Every ISA: interrupt entry costs 0 cycles.** The manuals give the clocks of taking an
  interrupt (the 8051's hardware call takes two machine cycles); no table charges them,
  and no self-test's interrupt count depends on them. An encoding a model lacks (a debug
  stop) costs 1.
- **8051:** 0xA5 (undefined, a debug stop) costs 1.
- **CIP-51:** the clock-control register that sets the timers' prescaler is not modelled;
  the timers stay at a twelfth.
- **Z80:** DD/FD forms are the main table's figure plus 4, the (IX+d) operand forms 19,
  their INC/DEC 23; CB 8, (HL) 15, BIT (HL) 12; DDCB 23, BIT 20; a prefix that does
  nothing 4; an undefined ED 8; JP cc 10 both ways; HALT 4.
- **AVR:** AVRxm loads one clock less below 0x1000 (I/O); AVRrc's "a/b" read as below
  0x40 / not; DES 1 after a DES word in program memory; SPM 1; AVRxt's extra clocks for
  data reads from NVM-mapped space are not modelled.
- **6502:** the NMOS undocumented opcodes and the 65C02's unused ones by stated rules;
  JAM, WAI and STP 2; the W65C02S read-modify-write abs,X 6 (+1 crossing). The dummy reads
  of page-crossing indexed modes stay out: their *time* is charged, the extra *access* is
  bus timing.
- **PIC:** the mid-range OPTION and TRIS, which its table lacks, and the enhanced core's
  0x0040 NOP form cost 1; a skip that writes PCL charges no skip.

Every module's comment that instruction timing is not modelled became "modelled on a
cycle clock, per the model's column; on the instruction clock, one tick"
(`isa/pic8/pic_system.c`'s at the end of the clean-up stage, 12.1).
The 8051's and the CTC's device headers say what a count is on either clock. The 8051
serial port's baud timing stays unmodelled.

**How each is tested** (three ways, each catching what the others cannot):

1. **A cycle pin per ISA** (`tests/unit/test_cycles_<isa>.c`): every opcode or first
   word, every model, run alone on a cycle-clocked one-hart machine on both backends, its
   time compared with a table transcribed apart from the lifter, by another agent from
   the same documents (`tests/unit/cycles_*_manual.inc`, their reading rules in each
   file's header), each dynamic case on both paths. The 8051's two transcriptions agreed
   on all 255 defined opcodes; one W65C02S entry was corrected by hand from the
   per-opcode matrix. Checks: Z80 615371, CIP-51 46216, AVR 2952425, 6502 115688, PIC
   2117584 (6332916 at every word). Each pin also checks what its board's clock options
   build.
2. **A firmware self-test that measures with the board's own timer** (`selftest-cycles`
   per family, in `tests/firmware-<isa>/`): a fixed sequence timed by the timer, compared
   with a sum worked out by hand per line in the source, and a delay loop calibrated in
   cycles that must end in a documented number of timer interrupts (the 8051: 134 machine
   cycles, a loop of 2067 with 10 interrupts; the Z80: 1136 T-states timed at two phases,
   7618 with 10 interrupts; the CIP-51: 169 clocks run 12 times; AVR, 6502 and PIC per
   model). Built with the tree's toolchains; each is a set of identity rows on both
   backends and through snapshots.
3. **Interpreter = JIT in time** and **cut anywhere** (19.16), on those rows.

**The reference boards** (decision 4) stay on the instruction clock by default. Each
8-bit board takes `-o clock=insn|cycle|unit` (`insn` the default) and `-o osc=HZ`:

| Board | `osc` default on `cycle` | The hart's clock on `cycle` | Devices joined to it |
|---|---|---|---|
| `mcs51-ref` | 11059200 (the classic serial-rate crystal) | `hart0.clock` at the model's divider (`uam_mcs51_osc_per_cycle`: 12, or 1 on the CIP-51) | Timer 0/1; on `cip51` a node `timer.clock` at 1/12 of the root |
| `z80-ref` | 4000000 | `hart0.clock` at the root's rate | the CTC |
| `avr-ref` | 16000000 | `hart0.clock` at the root's rate | the timer |
| `6502-ref` | 1000000 | `hart0.clock` at the root's rate | both timers |
| `pic-ref` | 4000000 | `hart0.clock` at a quarter of the root (the instruction cycle) | the timer |

`osc` sets the root's rate on every clock; without it `insn` and `unit` keep the
machine's default rate, so the default rows do not move. A model with no column refuses
`clock=cycle`. `unit` places a cycle clock at the root's own rate, charging one cycle per
instruction, and leaves every device where it is: the brick of the equivalence check
(19.16). Every stock board takes `-o clock=insn|unit` through `uam_board_clock_option`
(`uam/boards.h`; `x86_64-test` through `x86_64-ref`'s build), the boards of several harts
since C8: each hart gets `<hart>.clock`.

### 19.13 Snapshots

- **Default bricks: no byte moves.** No new record, field or flag; the format stays
  version 4 (`src/machine/snapshot.c`); the `sched` and `smp` records as they were.
  Checked by writing default snapshots with the old and the new runner and comparing them
  byte for byte, and by restoring each in the other.
- **A machine with a cycle clock or a node** (and only such a machine):
  - its brick list holds `timeline`, `cycle-clock` and `clock-node` bricks, so a snapshot
    of a cycle machine is refused by an instruction-clock machine and the other way round
    (the brick types differ);
  - one record per clock other than the root, `clock/NAME`: the epoch (`t0`, `c0`), the
    ratio as set (`mul`, `div`), the gate, the parent's index (0 the root), and for a cycle
    clock the hart's `cycles`; restore re-derives and validates every clock before any
    timer is armed;
  - `timeline` in place of `sched`: the timeline's now and its floor (the least of the
    harts' ticks; with one hart, now);
  - `rounds` in place of `smp` on several harts: the hart whose turn it is, the round's
    end (0: not begun), whether a hart retired an instruction in it (the running hart's
    work so far included, when a pc hook takes it mid-turn); the part of the round before
    a timer is not kept (19.9);
  - every saved timer gains a `u16` index of its clock among the machine's clocks and its
    `u64` due (`uam_state_put_timer`, `src/core/state.c`), so restore arms it on that clock
    with its due; the reader re-arms in rank order as before.
- **The header's** `u64 pc, u64 icount, u64 now` keeps its layout: `now` is the timeline's.
- **Cut anywhere.** A snapshot between blocks, at an instruction limit inside a block, or
  from a pc hook restores to the same continuation, on one hart and on several (19.16).

### 19.14 Consumers: what each reads after step 6

| Consumer | Instruction clock | Cycle machine: what a user sees change |
|---|---|---|
| `-n/--max-insns` | instructions | instructions, exact (19.6) |
| `--quantum` | instructions per slice | root ticks per round (19.9); its help says so |
| `--max-ticks` | ticks | root ticks |
| `--max-stall` | rounds retiring nothing | the same |
| fuzz `iter_insns`, `boot_insns`, a run's instructions | instructions | instructions; a fuzz timeout is still an instruction or time limit |
| throughput "instructions per exec" (`tests/fuzz/throughput.py`) | derived | derived, the same meaning |
| `--trace-after`, `@ICOUNT`, `--snapshot-at`, `--log-pc`, count breakpoints | instructions | instructions |
| trace and history stamps (`icount=`) | instructions | instructions; no new field |
| `-d`: the `cpu N:` line of each hart (machines of several harts) | `icount=N` | ` cycles=N` added for a hart on a clock of its own (`5af360d`); a one-hart `-d` has no such line |
| `--stats` | as before | `stats: hart N cycles=N idle cycles=N` for a hart on a clock of its own (`e046e9f`) |
| monitor `icount`, `time`, `runfor`, `step`, `hart` | as before | `time` is the timeline; `runfor` root ticks; `step` instructions; `hart` shows no cycles (19.22) |
| gdb limits and steps | instructions | instructions |
| rules `delay=N` | ticks | root ticks, through `uam_clock_arm` on the machine's clock (`737898d`) |
| console scripted input, stream stamps | patterns; ticks | patterns; root ticks |
| real-time pacing (`src/host/hostloop.c`) | ticks at `--realtime` TPS | root ticks at that rate, through clock calls (`d7aa6dd`); its rate still from the option (TODO) |
| link node (`src/core/link.c`) | the machine's clock | the root, through clock calls (`b2aafe1`; `uam_clock_skip_to`, `uam_clock_next_other`) |
| devices | ticks | the count of the clock the board joins them to |
| MIPS Count, PPC TB/DEC, ARM CNTPCT, Xtensa CCOUNT (`cpu->clock`) | the machine clock | the hart's clock: its cycles (MIPS's half rate, PPC's `tb_div` as before) |
| RISC-V `mcycle`, `minstret` (`isa/riscv/rv_system.c`) | both instructions | `mcycle` the hart's clock where it has one of its own (`940cce8`), `minstret` instructions |
| MIPS Random, x86 SMM `io_icount`, `hook_fired_icount`, `last_fetch_fault_icount`, `stall_icount` | instructions | instructions: "no instruction in between" holds as before |
| spin skip | instructions | instructions and the pass's cost (19.8) |
| snapshot header | first hart's pc, icount, now | the same, `now` the timeline |

The plan put ` cycles=N` on the exit line and a `hart` field in the monitor; what landed
is above.

### 19.15 What did not move, and the bars as measured

**Did not move, in any stage:** every default board's console, `-d` output and state
digest (the identity gate, `tools/identity.sh base REF`: 176 files at C0, 260 at C8 and
C7b with the rows step 6 added); the emitted code of every default gate row (the
emitted-code check of 18.5: 126 files at C0, 168 at C8); the device pins; the snapshot
format version and every record name and byte of a default machine; the five default SMP
rows' interleaving; the meaning of every instruction count on every machine. Where a
stage added rows (the cycle and unit rows), the reference refuses them and the gate
reports them as different files; each stage named them.

**Default speed, per stage** (against the commit it started from; OS images over four
placements from C2 on, kernels, fuzz rv32 havoc): within noise in every stage but two
regressions of code placement. C2 cost the MIPS OS images 1.5 % (0.5 % after `815530b`)
and C4 another 1.6 %, with every hot function byte for byte the same and every `--stats`
counter equal: the hot
functions of the executor, the bus and the MIPS module lay in four objects far apart in
the order archive extraction gave them, and every object added between them moved them
against each other. `815530b` took the node table off the machine's hot layout (C2's data
part); `a37448d` placed the hot path in one group of sections, ordered, with `UAM_HOT(key)`
(`src/include/uam/hot.h`: 37 marks on the run loop, the JIT's entry, bridges and linking,
the translation cache, the bus's slow paths, the scheduler's next deadline and MIPS's TLB,
translation and exception code; about 24 KiB). After it the MIPS OS images ran at 0.992
of `e10ea17` and moving the whole group changed their time by about 1 % at most. The
group needs an ELF link with the default GNU link script, which sorts `.text.sorted.*`;
other linkers were not tried, and on Mach-O the macro does nothing (untested). After
`a37448d` every stage's default figures were 0.987 to 1.009 on the OS images and
0.998 to 1.005 on fuzz rv32 havoc.

**How it was measured.** `tools/xbench.sh --per-kernel --times` and `--os`, `taskset -c
4`, interleaved rounds, medians; the fuzz throughput A/B (`tests/fuzz/throughput.py`, 12
interleaved rounds). A finding of the placement work (`a37448d`): byte-identical copies
of one runner file time differently, ±1.5 % per file on the MIPS OS image (of nine copies,
one 8 % slower), stable over runs, decided by the physical pages the file got; no number of
rounds removes it. From then on each side pooled at least four fresh copies of its runner.

**Bars for a cycle-clocked hart** (19.7's rule: unit cost within 5 % geometric mean of the
instruction clock, no kernel over 10 %; a fuzz target on a cycle clock within 5 % of its
instruction-clock throughput), as measured:

| Measure | Figure | Bar |
|---|---|---|
| JIT, `clock=unit` over `insn`, kernels | 1.012 (C4), 1.008 (C5b); worst 1.09 to 1.11 on 2 ms kernels, 0.98 to 1.01 on recheck | met |
| JIT, `clock=unit` over `insn`, OS images | 1.020 (C4), 1.019 (C5b); worst 1.029 to 1.034 | met |
| interpreter, `clock=unit` over `insn` | 1.133 (five kernels and an OS image, worst x86 1.184) | the bar is the JIT's; not met on the interpreter |
| one busy hart and three waiting, `clock=unit` over `insn`, JIT (`bench-*.elf -o cpus=4`; measured again on 2026-12-28, note below) | rv32 1.027, PowerPC 1.032, x86-64 1.043 (the interpreter 1.159, 1.105 and 1.030; with one hart 1.074, 1.058 and 1.003) | no bar names several harts |
| 8-bit kernels on `clock=cycle` over the default | Z80 1.029 (worst 1.066), AVR 1.013 (1.039), 6502 1.037 (1.080), 65c02 1.022 (1.056); PIC has no kernel variant | met |
| fuzz, `clock=cycle` over `insn`: 8051 | havoc 0.97 to 1.00, i2s 0.97 to 0.99, trim 0.97 to 0.98 (C5 before C5b: 0.72, 0.74, 0.55) | met |
| fuzz: AVR | havoc 0.981, i2s 0.992, trim 0.989 | met |
| fuzz: PIC | 1.008, 0.988, 0.989 | met |
| fuzz: 6502 | havoc 0.945, i2s 0.939, trim 0.985 at the shipped layout; averaged over eight paddings at the chained exits, havoc 0.963, i2s 0.957 (C7 before C7b: 0.906, 0.938, 0.961) | havoc at the bar within noise; i2s below it |
| fuzz: Z80 | havoc 0.94 to 0.95, i2s 0.96 to 0.98, trim 0.91 to 0.96 over the sets of C6b and C7b (C6 before C6b: 0.52, 0.82, 0.93) | accepted by the user as they are (19.21) |

*Note on the row of one busy hart and three waiting (step 11's S0, 25.19).* It read "four
harts": rv32 1.022, PowerPC 1.033, x86-64 1.041, the interpreter 1.30. The rv32 and PowerPC
images held no hart back, so four harts ran one program on one stack and one set of data
and computed wrong totals. On x86-64 the other processors wait to be started and the image
never starts them: that figure was right for what it ran, one busy processor (its image
prints the host's checksums at `cpus=4`, and S0 left it as it was). The images of the other
boards now park every processor but one, and the row is of those: JIT medians of 40 runs a
side, over eight fresh copies of one runner, pinned and interleaved; the interpreter's of
four. The old interpreter figures, 1.30 and 1.22, did not come back: the row did not say
which image they were of, the tree has changed since, and it was not looked into. No figure
for four busy harts stands: it needs an image with a stack and data per hart, which the
tree does not have.

The Z80 and 6502 targets are dear on a cycle clock because translation is most of an exec
there and the cycle form's translation is about 3 % dearer (its code 7 % larger), and
because their taken branches' COSTs cost about 3 % (folded into the exit on the 6502 since
C7b, 19.7). The Z80 target's library code shares a 64-byte line with a variable it writes
every exec, so the blocks of its page are translated again every exec on both clocks
(19.22). The 6502 target alone moves 0.92 to 1.00 on the instruction clock with a few
bytes of padding at each chained exit.

### 19.16 Tests

- **Pins first** (C0, from the unchanged tree): `test_jitdiff` compares, beside `icount`,
  the clock's now after every run and the time of every device access on random
  programs; `test_cut` (suite `cut`, one test `cut-NAME` per single-hart gate row, 39
  rows) runs each row whole and cut at seeded points (instruction limits inside blocks,
  snapshots taken and restored, pc hooks, backend switches) and compares stop reason,
  status, pc, count, now, console, `-d` and state digest.
- **The clock tree** (`tests/unit/test_clock_tree.c`, C2): count and tick against a
  256-bit reference, at whole dividers too; random trees under random changes, gates and
  reparenting against a tick-by-tick model, firing times and tie order; snapshot round
  trips with pending timers on several clocks; the refusals. `test_seal` the fit rules.
- **The cycle core** (`tests/unit/test_cycles.c`, from C3): costs 1 to 4095 and dynamic
  costs; deadlines inside a multi-cycle instruction; the instruction bound's convergence
  and anchoring, by whole blocks and refilled (C5b, C6b, C7b); idle catch-up between two
  cycle edges; spin skips with dynamic costs; stalls; the readers that bring the timeline
  up; rounds of several harts (barriers at quanta 7 to 4096 and rates 1/2 and 2/3, a
  timer past a round's end, a catch-up of one cycle, both waiting, a stall, a rate change,
  monotone reads, cuts, restores and hook snapshots); every case on both backends.
- **The JIT against the interpreter in time** (`test_jitdiff`'s time part, C4): random,
  pattern, long and ring blocks with random costs, guarded and computed COSTs, random
  ratios, stalls and deadlines, chained runs, constants past 2^31 and 2^32.
- **Unit-cost equivalence** (`tests/unit/test_unit_cost.c`, suite `cycles`, from C3 on
  the interpreter and C4 on the JIT): every single-hart gate row with `-o clock=unit`
  gives the same console and the same `-d` and every state record but those of time as
  the row on the instruction clock; `cutu-NAME` runs the cut suite on unit cost. A row
  that chooses its clock gets no twin.
- **Per-ISA cycle pins and firmware rows** (C5 to C7, 19.12).
- **Several harts** (C8): the five SMP self-tests on `-o clock=unit` and `rv32-mips-test`
  at one rate and at two, in the identity table and snapshot splits; `test_cut` for
  several harts, whose seven rows' endings are pinned by digest (`test_cut --pin`), on
  both backends and on AArch64; twenty runs of each SMP row give one digest.
- `test_core.c`'s "WAIT took one tick" and `test_clock.c`'s "a stall changes nothing"
  stay as pins of the instruction clock; `test_cycles` holds their cycle-clock twins.
- **Mutants** per stage in a scratch worktree, single-line, each caught or argued
  equivalent in the stage's row of 19.17.

**Guest-visible changes: none on any default board, in any stage.** On a board that opts
in: timers count cycles, so delay loops and timer-calibrated code take the documented
time; the 8051's timers count machine cycles and the CTC T-states; ISA counters count
cycles; idle harts catch up at once; several harts interleave by time, a round being
`--quantum` root ticks. The cycle rows are new rows, recorded when they landed.

### 19.17 Stages

**Landed one at a time on main,** each gated against the commit it started from, each
closing with its paragraph in this section (folded into the table below at C9). Order as
landed: C0, C1, C2, C3, C4, C5, C5b, C6, C6b, (checkpoint), C7, C8, C7b, C9. C5b, C6b and
C7b were not in the plan: each met a fuzz bar a stage before it missed. **Every stage
passed:** `meson compile -C build`; `meson test -C build` (333 Ok and 1 expected fail at
C0's start; 579 Ok and 1 expected fail at C7b); `tools/identity.sh base REF` and `code
REF` identical but for the rows the stage added; the pins against REF's binaries; the
device pins; `skills/tests/run-tests.sh` (157 passed); the default bench and fuzz A/B;
the stage's own suites on an AArch64 cross build under user-mode emulation; single-line
mutants in a scratch worktree.

| Stage | Commits | ABI | What it changed, and where it departed from the plan |
|---|---|---|---|
| **C0. Pins and measurement** | `dc0a4f8` jitdiff in time, `b1c3974` `test_cut`, `3896c45` | | The pins (19.16), identical on two runs and under AArch64; forms L, A and P prototyped and measured, L chosen (19.7). No ABI, layout or emitted-code change. |
| **C1. Core plumbing** | `cb3755f` sched.h comment, `737898d` rules, `d7aa6dd` host loop, `b2aafe1` link node, `e528fcc` `cpu->cycles` and the timer's `clock`, `due`; `b7865d8` interpreter's two forms, `25fcf02` run loop's two forms; `e10ea17` | 59 | Rules, link node and host loop on clock calls (two core-side ones beside clock.h's: `uam_clock_skip_to`, `uam_clock_next_other`). The always-inline two-form loop moved the default's code; each cycle form became a unit of its own (19.6). Objects of `interp.c` and `run.c` disassemble as before. |
| **C2. The clock tree** | `17c0e1d` node arithmetic, `d129628` nodes, fit rules, run-time refusals, `842d79f` records and timer clock indices; `7bdb306`; `815530b` nodes off the machine's hot layout | 60 | Beyond 19.3: `uam_clock_node_set_parent`; a setting equal to the current one a no-op; parked timers at `UINT64_MAX`; a root arm clears `clock`; `clock/NAME` carries the parent index. `815530b` moved the node table out of `uam_sched` to the end of `uam_machine` (no offset moved). |
| **C3. The cycle clock on the interpreter** | `2398689` IR costs, `d3394c0` `run_cycles.c`, `6c1d65a` cycle clocks, `13db874` `-o clock=insn\|unit` and the `cycles` suite, `e046e9f` `--stats`, `a8a4180` inline deadline; `9936d62` | 61 | `uam_hart_idle_cycles` and `uam_board_clock_option` beyond the plan; `first` as `count(T-1)+1` (19.2); the guard as `uam_cost_dyn`'s argument; no deadline cache; the JIT declined cycle harts until C4. Unit cost on the interpreter 1.13 over the instruction clock (19.15). |
| **C4. Both JITs** | `ff880e5` entry and bridges, `db69cf8` x86-64, `ae358a5` jitdiff in time and `cutu-` rows, `a55d45e` AArch64, `6a845e1` frameless bridges, `d2e2228` constants past 2^31; `c56af8d` | | Form L (19.7) with repend at joins, `x14` for the count on AArch64, `jit_brc_*` wrappers for a shadowed timeline (gone in C5b). The bar met (19.15). Default MIPS OS images 2 % slower: placement (19.15). |
| **C5. The 8051** | `ef31f46` timing column, `7fb1eb6` table and pin, `f1a231c` board options, `be5eb6a` `selftest-cycles`, `77fbf38`, `dd4c0d6`; `0ec5313` | 62 | The CIP-51 got no column yet. Fuzz bar missed: 0.72 of the instruction clock's havoc. |
| **Placement** | `a37448d` `UAM_HOT` | | The hot path grouped (19.15). |
| **C5b. The 8051 fuzz bar** | `545f7ab` whole divider, `a5c3880` timeline brought up by its readers, `2c2d6c4` bound anchored, `061ee72`; `f64a39e` | | Havoc 0.97, i2s 0.99, trim 0.98. No time a guest sees moved; the cycle rows' code differs only in the bridges' names. |
| **C6. The Z80 and the CIP-51** | `04d33ea` Z80 table, `a9d37c2` board options, `12e99e8`, `dfd3d4e` `selftest-cycles`; `045dae9` CIP-51 column, `600597f` board, `f35e343` `selftest-cycles-cip51`; `8d3727f` | | No Z80 config member; `UAM_MCS51_TIMING_CIP51` a new value without an ABI change. Z80 jump-to-self loops not skipped (19.8). Z80 fuzz havoc 0.52. |
| **C6b. The Z80 fuzz bar** | `b67400c` bound by whole blocks, `d800cf0`; `8807978` | | Havoc 0.953 (0.941 in an earlier set), trim 0.931: havoc at the bar, trim below it. |
| **Checkpoint** | | | No contract of 19.3 to 19.5 changed beyond what the stages' rows record; the Z80's fuzz figures and its unskipped loops were accepted by the user (19.21). |
| **C7. AVR, 6502, PIC** | AVR `f63168a`, `19a8598`, `091f7e9`, `b69dfa2`; 6502 `53008d5`, `d7b207e`, `7505645`; PIC `24c481f`, `68a1e26`, `607dc3c`; `9c7e441` | 63 | Only the 6502 config gained a member; the approximations of 19.12. Fuzz AVR and PIC met; 6502 havoc 0.906 missed. |
| **C8. Several harts** | `43abf3a` rounds, `5af360d` `-d` and `--quantum`'s help, `940cce8` `mcycle`, `57020bd` `rv32-mips-test`, `e0d4788` SMP rows and cut, `87b1ce5` `--pin`, `304f91f` edges; `39bde64` | | 19.9's departures. Seven SMP cycle rows give one digest on both backends, both hosts, cut by limits, snapshots and hooks, and over twenty runs each. |
| **C7b. The 6502 fuzz bar** | `07689fb` chain budget refilled in native code, `edd5640` COST folded into its exit, `37c048d`, `7746f74` jitdiff harness, `dfbbd29`; `b8febd8` | | Run-loop entries per havoc batch 996608 to 282085. 6502 havoc 0.945 (0.963 averaged over layouts). `7746f74` fixed a harness flaw the longer spent path exposed on AArch64 (19.22). |
| **C9. Docs and the record** | this section, the documents (19.20) | | |

The ABI moved five times (C1, C2, C3, C5, C7), as planned; no stage moved the snapshot
format's version.

### 19.18 Risks, and what became of them

- **A path out of native code that forgets the pending cost or the count:** the jitdiff
  in time and the unit-cost equivalence were the net, and the mutants of every JIT stage
  (C4: 58 on two hosts) were all caught.
- **The cycle path costs more than 5.4 expected:** on the JIT it did not on kernels and
  OS images (19.15); on fuzz targets with heavy translation and short blocks it did, and
  three stages beyond the plan were spent on it (C5b, C6b, C7b).
- **The two forms of the run loop and interpreter move the default's code:** they did, and
  were made units of their own (C1); placement moved the default MIPS OS images twice,
  answered by grouping the hot path (19.15).
- **A misread manual:** two transcriptions and a firmware measurement per ISA agreed after
  the corrections each stage records.
- **Several harts is new semantics:** its rows were recorded once and pinned; no
  interleaving depends on the backend, the host, the cut or repetition.
- **Timer struct growth:** the pins and fuzz A/B in C1 did not move.
- **No AArch64 hardware:** correctness under user-mode emulation at every stage; speed
  argued from instruction counts only (19.22).

**A stage stopped and came back to the user** when a bar was missed: C5 (8051 fuzz), C6
(Z80 fuzz, Z80 spin skips), C7 (6502 fuzz). Each time a follow-up stage met the bar or
the user accepted the figure (19.21).

### 19.19 Departures from 5.4, 5.6 and 5.8 as written

- **5.4, "the increment becomes an add of the instruction's cost, and the deadline check
  stays per instruction":** the check stays at the places it was (not a block's first
  instruction, not a continuation); the add is of the *previous* instruction's cost (form
  L). The instruction count left the hot register on a cycle hart.
- **5.4, "where the cost depends on the outcome, the lifter emits the addition on that
  path":** one op, `UAM_OP_COST`, guarded or computed, not an addition per path; the JIT
  folds a guarded constant one into the exit it guards.
- **5.4, "a hart's time never depends on another hart":** holds for its count; what it
  reads from a shared device is the machine's monotone timeline, which may be ahead of its
  own by up to a quantum (19.9).
- **5.4, "the scheduler orders events of all clocks on one timeline":** yes, in root ticks;
  and no clock may be faster than the root, so the root is the board's fastest rate.
- **5.4, "clock tree node: a derived clock, multiplier, divider, gate":** as written, and
  a parent that may change; a gate may not stand above a hart's clock in step 6.
- **5.4, cycle clock "a table per CPU model":** a column per model in the lifter, named by
  a config member, a value of one, or the model's own fields (19.5); unit cost is a
  parameter of the hart, not a separate brick type.
- **5.4, "idle and spin skipping are then per hart":** idle is; spin skipping is per hart
  where it applies, and never on Z80 loops (19.8).
- **5.6, stall cycles "ignored on an instruction clock":** as written, and on a cycle
  clock they take effect in step 6, not with bus timing.
- **5.8, the turn runner's "slices of `--quantum` instructions per hart" and the threaded
  runner's "the JIT checks an instruction budget":** on a cycle machine the slice and the
  budget are time; instruction limits are kept exact through the time bound of 19.6, by
  whole blocks where costs exceed one.
- **5.2 and 4.3:** unchanged; the hart's clock and its cost scheme are among what is fixed
  at sealing.

### 19.20 Older sections and documents corrected

When this section was written (2026-12-13): 3.2 listed the 8051 with the cores that did
not model instruction timing; 4.2's sketch named the cycle clock's constructor
`uam_cycle_clock`; 4.10 said which boards the 70 runs left out; 5.4 said where the
deadline check was and that its one add and one branch rely on an increment of one; 16.2
named the counters that read the instruction count rather than the clock and the three
users that were not devices and still named the scheduler (C1 moved them onto clock
calls). 5.6's "the scheduler [calls `sync`] before the device's own events" is not
corrected: 16.6 records the departure and the code follows 16.6.

At C9 (2026-12-17): the status at the top, 3.2's bullets on one clock and on no clock
tree, a closing pointer under 5.4, 5.6 and 5.8, section 7's fit table, section 12's step
6, and section 14; `TODO.md`; `docs/architecture.md` (time, the multiprocessor and
8-bit lines, the headers' rows), a new guide `docs/clock.md`, `docs/uam-isa.md` (the
COST op and an IMARK's cost bits), the README (`-o clock=`, `-o osc=`, `--quantum`), and
the skills (the board template's commented cycle-clock block, the device guide's stall
and counter lines, the deterministic-run paragraph, the recon table's timing column).

### 19.21 Decisions

Made by the user on 2026-12-14; every recommendation of the specification was accepted,
and the text builds on them.

1. **Per-hart time on machines of several harts is in step 6,** after the checkpoint, as
   C8 (19.9). *Not taken: one-hart machines only in step 6, with sealing refusing a cycle
   clock on several harts until step 13; or slices of `--quantum` instructions on a cycle
   machine, under which harts' times drift apart without bound.*
2. **A shared device sees the machine's monotone timeline; a device on a hart's own clock
   sees that hart's count** (19.9). *Not taken: the accessing hart's own time, under which
   time can go back between two accesses and every lazy device needs a guard.*
3. **All five 8-bit families get cost tables** (8051/8052 and CIP-51, Z80, AVR, 6502,
   PIC, every model), the proving set first (19.12). *Not taken: the proving set only, or
   also in-order 32-bit cores, better done with bus timing.*
4. **The 8-bit reference boards stay on the instruction clock by default;** `-o
   clock=cycle` and `-o osc=` opt in, and the cycle runs are new identity rows (19.12).
   *Not taken: a cycle clock by default, which moves 13 default rows once.*
5. **Dynamic costs are in, by one new IR op,** `UAM_OP_COST` (19.5). *Not taken: static
   costs only, wrong on every taken branch of every 8-bit core but the classic 8051.*
6. **`uam_device_stall` becomes real on a cycle clock in step 6** (19.10). *Not taken: a
   no-op until step 10, which would change the cycle form's after-bridge code again.*
7. **Clock nodes change ratio and gate after sealing, with exact rescale** (19.11). *Not
   taken: nodes fixed at sealing, which leaves 5.4's exact rescale unmet and firmware that
   reprograms a prescaler unfollowed.*
8. **Order: step 5 (shrunk) and step 6 both go ahead, step 5's stages first where they
   share instruments.** The emitted-code check and the `--stats` additions were built
   once, in step 5's stage 0 (18.7; `532ed87`, `83f2be1`), and C0 used them (19.1).
   *Not taken: step 6 alone next, step 5 waiting; or steps 7 or 8 before step 6.*

**Taken during the work:**

- **`cpu->cycles` last in `uam_cpu`,** and the default forms of the run loop and the
  interpreter chosen at compile time with no run-time switch (the orchestrator's ruling
  for C1, from C0's figures).
- **Form L with `inc` where the pending cost is one** (C0, by 19.7's rule).
- **The fuzz bars were met by follow-up stages rather than relaxed:** C5b, C6b, C7b,
  each a change of the mechanism with no time a guest sees moving.
- **Accepted as they are, by the user:** the Z80 fuzz target's figures on a cycle clock
  (19.15), and Z80 jump-to-self loops not skipped (19.8), which need wider spin detection
  outside step 6.

### 19.22 Open after step 6

What the stages recorded as left, and what a later reading found. None of it changes what
a guest sees on a default board; each fix is a gated change of its own.
Gone through again on 2026-12-27, at the end of the clean-up stage (12.1): what it closed is
taken out, and an entry marked *(not re-checked)* rests on the stage that wrote it (a time
measured then, a run not repeated, a document not at hand); the others were held to the
code by reading it.
The two restore defects `test_cut --ahead` found, and the regions' places, are in 12.1.

**Speed on a cycle clock** (every figure *not re-checked*)

- The 6502 fuzz target on `clock=cycle`: i2s at 0.939 of the instruction clock (0.957
  averaged over layouts), and havoc at the bar only within noise (0.945; 0.963 averaged).
  What is left is the bound's tail (blocks shorter than `max_guest` run one at a time near
  the limit, about 0.7 %), the cycle form's dearer translation and the layout itself.
- The Z80 fuzz target's code shares a 64-byte line with a variable it writes every exec,
  so the blocks of its page are translated again every exec, on both clocks; translation
  is then most of an exec and every cost of the cycle form's translation shows. A firmware
  placement off that line would change what the target measures; the engine does nothing
  about a code line written by data next to it.
- Layout sensitivity at chained exits: a few bytes of padding at each chained exit move
  the 6502 target 0.92 to 1.00 on the instruction clock alone. A JIT matter, not a cycle
  clock's.
- The interpreter's cycle form costs 1.13 to 1.22 over its instruction clock; no bar was
  set for it.
- `uam_sched_next` could be inlined into the run loop's deadline.
- The PowerPC and x86 ISA hot functions (their translation, sysreg and interrupt code)
  are not in the `UAM_HOT` group: their OS runs are about 70 % in native code and moved
  less than 0.5 %. The group itself is laid out only by an ELF link with the default GNU
  link script; other linkers and Mach-O hosts are untested.
- No figure on AArch64 hardware for any stage: correctness only, under user-mode
  emulation.

**Defects found, not fixed**

- *(Fixed in step 9's T1, `0128286`, 22.13.)* A stop requested from a timer callback,
  followed by a spin skip in the same pass of the run loop, jumped the hart to the time
  horizon before the stop was seen; the default clock did it too (the pass's spin skip did
  not look at the stop request).
- A guest spinning on a jump-to-self that cannot be skipped (a Z80 `JR $`) with no timer
  armed runs until an instruction or time limit; there is no stall to detect.
- *(Fixed in step 11's S0, 25.19: the start code parks the other harts.)* `bench-mips.elf`
  and `bench-arm.elf` at `-o cpus=4` went wrong, on the default clock too:
  with the images of the short check MIPS reports an unexpected exception and runs on to
  the instruction limit, and ARM stops with a wrong total (one hart gives the right one).
  The runner of `3cb9d5c` does the same on ARM. The bench's start code holds no hart back,
  so every hart runs the image on one memory; not looked into further.

**Not modelled, by choice in step 6**

- The clocks of interrupt entry, on every ISA (19.12).
- The CIP-51's clock-control register (its timers stay at a twelfth) and its interrupt
  latency; AVRxt's extra clocks for data in NVM-mapped space; the 8051 serial port's baud
  timing.
- No reference board changes a clock node at run time; the tree is exercised by tests.
- The monitor's `hart` command shows no cycles (19.14); its `status` does, for a machine of
  several harts on clocks of their own.
- Z80 jump-to-self loops are not spin-skipped (accepted, 19.21).

**Tests and tools**

- No kernel variant of the bench runs the PIC, so no PIC cycle-clock kernel figure exists.
- macOS is untested, as before step 6.

---

## 20. Step 7: the V and F profiles

Section 5.2 says what an IR profile is and why V and F; 6.4 and section 17 say what the
software float core is. This section says what was written for step 7 of section 12, as
sections 18 and 19 do for steps 5 and 6. It was written on 2026-12-17 from the tree at
`8ab9c72` (ABI 63) and a sizing study made for it (20.1; the notes, every figure and how
to reproduce it are in `plans/step7/sizing.md`, untracked); every recommendation of its
ten decisions was accepted that day, and those decisions, with the ones taken during the
work, are in 20.16. It replaces 5.2's profile rules, 6.4's last sentence and section 14's
two questions on profiles wherever they differ; 20.15 names each place.

Step 7 landed between 2026-12-18 and 2026-12-19 (20.13). The subsections are kept as the
record of what was specified, made true to the tree at `a0e4203` (ABI 66): where the tree
departs from the plan (a name, a signature, a rule, a measurement that changed the plan),
the text says what the tree has and why. "Before step 7" describes the tree at `8ab9c72`.
File references are to `a0e4203`; what is left is in 20.17.

### 20.1 What step 7 covers, and why it shrank

**Status.** Done, 2026-12-19, ABI 66 (63 before; 64 for the profile in `uam_isa`,
`uam_cpu` and `uam_pass`, 65 for `uam_fp_arch`'s denormal rule, 66 for the result word
and the report bits of 20.5). Every stage but F8 landed on main (`cd71f8d..a0e4203`,
20.13), with two stages beyond the plan (F5b, the reports PowerPC's status needed; F7b,
the native path in the directed rounding modes) and three commits before F3 that the plan
did not have (`839eada` fold points, `536e966` a PowerPC helper fault, `376d10a` its lifted
pin).
F8, host instructions on the AArch64 JIT, did not land: there is no AArch64 hardware to
prove them on, so that JIT runs every F op on the reference path. Nothing a guest sees
moved: the identity gate was identical at every stage, and emitted code moved only in
blocks that hold a float instruction, on the four ISAs that declare the profile.

**Before step 7: what the lifters did.** Every float or vector instruction that computed
was one `HELPER` op: a C call that decoded the instruction word or a descriptor again at
run time, read and wrote the register file through `uam_cpu_reg_read`/`_write`, built a
`uam_fp_ctx` from the control register, called the core and mapped the flags into the
status register. Only moves, bitwise logic and sign operations were IR. The study below
was made on that tree.

| ISA | Decoded | Inline IR | One helper per instruction | Not decoded |
|---|---|---|---|---|
| x86-64 | SSE, SSE2 (map 0F), MMX forms, x87 | 128-bit moves as 64-bit pairs, MOVSS/MOVSD, half moves, MOVD/MOVQ, the bitwise ops (`x86_sse.c`) | `x86_sse` (every other SSE/SSE2 form: 18 float opcodes in `x86_sse_fp.c`, 69 integer cases in `x86_sse_ops.c`), `x86_x87` (every x87 form) | 0F38, 0F3A (#UD), AVX |
| PowerPC | FPU | double loads and stores, fmr, fneg, fabs, fnabs | `ppc_fp`, and the pure `ppc_sp2dp`/`ppc_dp2sp` of lfs/stfs | AltiVec, SPE |
| MIPS32 (PIC32MZ) | CP1, DSP ASE | loads, stores, moves; LWX/LHX/LBUX | `mips_fpu`, `mips_cfc1`, `mips_ctc1`, `mips_dsp` | MSA |
| Xtensa LX6/LX7 | FPU (binary32) | loads, stores, moves | `xt_fpu` | |
| AVR32 | DSP, SIMD (packed 8/16-bit in 32-bit registers) | | `avr32_dsp`, `avr32_simd` | FPU |
| ARMv7-A, RISC-V, 8-bit ISAs | none: VFP and NEON are UNDEFINED (`isa/arm/arm_lift.c:946`), RV32IMAC has no F or D | | | |

**The study.** Twelve guest kernels (dot product, 16x16 matrix multiply, square root and
divide, conversions, a 128-bit copy, packed integer and packed float loops, MIPS DSP),
each with an integer kernel of the same shape, built for x86-64 (SSE2 scalar float, and
`-mfpmath=387`), PowerPC and PIC32MZ; JIT on x86-64; four copies of a scratch runner,
interleaved, medians, `taskset -c 4`. The scratch runner could make the float and vector
helpers return at once (the call stays) or drop their HELPER ops, so a kernel's time
splits into helper bodies, the call and the rest; the guest instruction count was the same
in every mode. On the interpreter the same split gives 34 to 42 % in helpers (x86 ddot and
vint, PowerPC and PIC32MZ ddot): there the dispatch of every op dominates, and step 7 can
win at most 1.5x to 1.7x.

| | x86 SSE | x87 | PowerPC | PIC32MZ |
|---|---|---|---|---|
| float kernels: share of run time in float/vector helpers | 96.5 to 98.9 % | 98.5 to 99.3 % | 94.5 to 98.4 % | 94.4 to 98.2 % |
| guest M instructions per second, float kernels / integer kernel of the same shape | 47 to 87 / 2591 to 2921 | 32 to 62 / 2596 to 2862 | 62 to 158 / 4245 to 4267 | 84 to 282 / 2962 to 4402 |
| helper body, ns per call | 26 to 37 scalar, 61 packed binary32 | 30 to 42 | 9 to 29 (lfs's pure helper lowers the low end) | 12 to 19; DSP 6 to 8 |
| the call (bridge, spills), ns | 6.0 to 6.2 | 6.2 to 6.3 | 5.4 to 6.6 | 5.9 to 6.2 |

One operation by each route, ns, in isolation (operands from and result to memory standing
for the register file):

| Route | add b64 | div b64 | sqrt b64 | b64 to i32 | compare | addps | paddb |
|---|---|---|---|---|---|---|---|
| today's helper, body and call | 41.7 | 41.1 | 43.4 | 37.0 | 34.8 | 67 to 72 | about 32 |
| the core called directly (`fpbench`: 4 to 10 for every binary32/64 operation) | 5.1 | 5.3 | 8.2 | 4.2 | 2.3 | 21.8 | 0.6 in C |
| the host instruction, with the result check of 20.4 | 0.56 | 0.84 | 3.8 | 0.37 | 1.1 | 2.9 | 0.6 |
| the same with the host's flags read and cleared per operation | 4.5 | | | | | | |

**Which host results are exact** (x86-64; SSE scalar instructions and FMA3 against the
core under each rule set, add to fma, conversions and compares, binary32 and binary64,
four rounding modes, SSE also with FTZ and DAZ, operands half special): with the SSE rule
set, 8 800 000 cases and not one difference in result bits or in IE, ZE, OE, UE, PE (and
DE under the SSE module's precedence). With the MIPS, PowerPC and Xtensa rule sets, no
difference in any result that is not a NaN; differences in NaN results (choice, payload,
default NaN), in UE for results that round up to the smallest normal (tininess before
rounding: 17 564 of 250 000 aimed cases rounding to nearest), and in IE of unordered
compares (MIPS legacy and Xtensa signalling rules). Every result whose exponent field is
neither 0, 1 nor all ones agreed with the core in bits and in every flag but DE, under
all four rule sets (1 994 960 such cases each for SSE, MIPS and PowerPC, 919 085 for
Xtensa). AArch64 hosts were not measured: there is no hardware, and user-mode emulation
computes their float in its own software.

**Who does this work.** Over every identity-gate row the runner could count (63 of 65;
`x86-selftest` and `x86-smm-amd` use the test board's runner): float and vector helpers
are called 14 times in `x86-legacy`, 96 in each PowerPC self-test and about 7 750 in each
`pic32-selftest-mz` row (2 529 FPU, 5 220 DSP, 2 % of its instructions), and never in any
other row, in the nine operating-system rows, the bench or the fuzz targets. The tree's
own workloads do not move whatever step 7 does; what moves is float and SIMD code on
boards out of the tree (signal processing on PIC32MZ and Xtensa LX6/LX7 parts, x86 firmware
built with SSE, the media and game code of section 12's later machines), which runs 12x
to 81x slower per guest instruction than integer code before step 7.

**What follows from it.**

- The cost is in the wrapping, not in the arithmetic: the core is 4 to 10 ns, the helper
  around it 20 to 60. An F profile whose operations call the core directly removes most of
  the cost on every host and needs no proof of exactness: the result is the core's by
  construction. Projected from the per-call figures, x86 scalar float kernels run in about
  a fifth of their time, PowerPC and PIC32MZ in a third to a half.
- Host instructions buy another factor of 5 to 10 where they are exact, and the study
  found a rule that makes them exact on x86-64 for all four rule sets: redo in the core
  every result that is zero, subnormal, in the smallest normal binade, infinite or NaN.
  Flags must then be lazy: reading the host's flags per operation costs 18 times the
  operation.
- V has one consumer in the tree, x86 SSE2 (packed integer at 32 ns per instruction
  against about 0.6 natively). MIPS DSP and AVR32 SIMD work on 32-bit registers and belong
  to Q (section 12, step 12). NEON, AltiVec and a vector-only ISA have no lifter. A V
  profile now would be designed for one ISA and checked by one; 20.6 gives its model so
  that the question of section 14 has an answer, and the profile waits.

**In step 7, as landed:**

- **The F profile** in the IR: twelve ops on base values with their `aux` bits and an
  environment operand (20.2, 20.3), declared by x86-64, MIPS32, PowerPC (both models) and
  Xtensa; the verifier rejects an F op anywhere else, and sealing refuses a pass that does
  not know the profile on a hart that has it.
- **The core's direct entry points** (`src/fp/fp_call.c`), one plain integer signature for
  every op, and the interpreter and both JITs implementing every F op by calling them
  (20.7, 20.8): the reference path, exact on every host by construction.
- **Lazy flags:** three words per hart beside the register file (the accumulated flags,
  the last operation's flags, the last result's class and compare outcome), set inside
  the op's call and folded into the ISA's status register only where something reads it
  (20.5). Reports carry what a status register holds of the last operation; a denormal
  rule per rule set in the core gives SSE's DE (20.5).
- **Conversion of four FPUs** (20.10): SSE scalar and packed float, packed binary32 as one
  F op per lane; MIPS CP1; PowerPC; Xtensa. Code lifted while an exception is enabled keeps
  the helper, by a bit of the ISA's code key (decision 5).
- **Host instructions on the x86-64 JIT** under run-time checks (20.4, 20.8), for the ops
  that do not report, in round to nearest and the three directed modes. Not on AArch64
  (F8 did not land).
- Pins through lifted code, float kernels in `tests/bench` with their identity rows,
  `--stats`' helper calls, `tools/xbench.sh --float`, `test_fprofile`, `test_fp_host`
  (20.12).

**Not in step 7:**

- **The V profile** (20.6). Reopened when a lifter for NEON, AltiVec or a vector-only ISA
  is written, or when `--stats` (20.9) shows a board's run spending more than 10 % of its
  instructions' time in `x86_sse` integer forms.
- **The x87.** Its values are 80 bits wide, wider than any base value; no AArch64 host has
  the format; it stays one helper (decision 6).
- **MIPS DSP, AVR32 DSP and SIMD:** Q profile (step 12).
- **Trap-enabled environments:** an instruction lifted while its exception is enabled
  (MXCSR's masks clear, MIPS FCSR enables, PowerPC FPSCR VE/OE/UE/ZE/XE; Xtensa never
  traps) keeps the helper (decision 5). Delivery of #XM and #MF stays out (17.26,
  decision 6).
- **Estimates and step instructions:** SSE RCP/RSQRT, PowerPC fres/frsqrte, Xtensa's
  division and square-root seeds and steps stay module code (5.2: estimates are always
  software).
- **x86 MIN/MAX and the SSE compare predicates** need no op of their own: an FCMP and
  SELECTs (20.3).
- **Host instructions for an op that reports,** and so for every F op MIPS and PowerPC
  emit: the pass of 20.5 that would clear a report a later one overwrites was not built.
- **Host instructions on AArch64** (F8): no hardware (20.4).

**The three rules, and how they held:**

- **No guest-visible bit moved.** Every F op's result and flags are the core's under the
  ISA's rule set, the same core the helpers call. The identity gate's state digests and
  consoles were identical on every row in every stage (276 files), and each ISA's pin
  gave its golden file through lifted code on both backends at every stage. Two golden
  files were rewritten once, before F3, because the PowerPC helper itself was wrong
  against the architecture and the lifter's inline moves were not (`536e966`, 20.13). The
  core's own vectors and `test_fp`'s digest moved once, for the denormal rule (`3bed926`,
  20.5): the core's flag word for SSE changed there, not what a guest sees, since the SSE
  helper already applied that precedence itself.
- **Nothing on a hart whose ISA emits no F op moved.** RISC-V, ARM, AVR, AVR32, PIC, 8051,
  6502 and Z80 rows kept their emitted code byte for byte (the emitted-code check, 18.5),
  and so did the blocks without a float instruction on x86, PowerPC, MIPS and Xtensa rows:
  each stage's differing rows (`x86-selftest`, `x86-fbench`, `x87-fbench`, the PowerPC and
  PIC32MZ float rows) differed only in such blocks.
- **The state stream did not move.** The three words live beside the register file, not
  in it, and are folded before every save, digest and dump (20.5); the snapshot format
  stayed as it is and no record changed.

### 20.2 The model: what a profile is as landed code

**A profile is a set of opcodes and a bit.** `include/uam/ir.h` keeps one X-macro; the F
opcodes are appended after `COST` with the property bit `UAM_P_PROF_F`, so existing values
keep their numbers; the profile's bit is `UAM_PROFILE_F`. docs/uam-isa.md section 11 names
profiles by their bit instead of reserving opcode ranges (decision 9).

**An ISA module declares what it emits**, at the end of `uam_isa`:

```c
    /* IR profiles this module's lifter may emit (UAM_PROFILE_F, ir.h); 0: base ops only.
     * ... */
    uint32_t                 profiles;
    /* With UAM_PROFILE_F: the architecture's fixed rules (uam/fp.h; cpu->fp.arch, set at
     * sealing), and the fold of the hart's accumulated flags and reports (cpu->fp.acc,
     * .last, .res) into the module's status register in the register file ... */
    const struct uam_fp_arch *fp_arch;
    void                     (*fp_fold)(uam_cpu *cpu);
```

x86-64 declares `uam_fp_sse` and `x86_fp_fold`, MIPS32 `uam_fp_mips` and `mips_fp_fold`,
PowerPC `uam_fp_ppc` and `ppc_fp_fold`, Xtensa `uam_fp_xtensa` and `xt_fp_fold`.

**A pass declares what it knows** (`uam_pass.profiles`, `include/uam/pass.h`). Sealing
refuses a hart whose ISA declares a profile that a pass placed on it does not know, "fit:
main/hart0 (isa) and pass cmplog: profile F not known", and placing such a pass on a
sealed world's hart is refused with the same line. Coverage, compare logging and the call
tracker declare F (`1a4a6aa`): coverage inserts only after IMARKs and before exits, the
call tracker only before exits, compare logging leaves `FCMP` alone (20.17). A board's own
pass on a hart of those four ISAs must declare F too (the unit tests' passes in `test_cov`
were given it in `4d5df52`). The interpreter knows every profile, and from F2 on both JIT
emitters know every F op; neither declines a block for one. The verifier rejects an F op
in a block whose ISA did not declare F.

**Values.** F ops take and give base values: a binary32 in 32 bits, a binary64 in 64. No
new width, no new register class, no change to `GET`, `PUT`, `LD`, `ST`, the register
allocator or the spill code. The format is the op's width (32 or 64); a binary32 result of
binary64 operands (PowerPC's single-precision forms) is `aux` RF32, delivered as the
binary64 of the same value with WIDEN (20.5).

**The hart's float context** (`uam_cpu.fp`, last in `uam_cpu`, after every field native
code addresses, as 18.1's rule requires):

```c
typedef struct uam_cpu_fp {
    const struct uam_fp_arch *arch;
    uint32_t                  acc;
    uint32_t                  last;
    uint32_t                  res;
} uam_cpu_fp;
```

`arch` is `isa->fp_arch`, set at sealing; `acc` the `UAM_FP_*` flags every F op ORed in
since the last fold; `last` the last reporting op's flags with `UAM_FP_LAST_SET`; `res` the
last result's class and the last compare's outcome (20.5).

`res` was not in the plan; F5b added it (ABI 66) for PowerPC's FPRF and FPCC (20.5).

**The environment is an operand.** Every F op that rounds takes the environment as a
value, `UAM_F_ENV(rm, ftz, daz, wrap)`: the rounding mode in bits 0 to 2, the flush rule in
bits 3 and 4, denormals-are-zero in bit 5, the wrapped results in bits 6 and 7, bits 8 to
31 ignored; env 0 is round to nearest with nothing else. Where each module gets it:

- **x86:** from MXCSR (RC's mode reordered, FTZ while UM is set, DAZ), returned by
  `x86_sse_check`, the helper the first float instruction of a block calls anyway for the
  SSE helper's own checks (#UD under CR0.EM or without CR4.OSFXSR, #NM under CR0.TS). The
  plan had the lifter compute it with base ops; eleven ops per block cost more on the
  interpreter than the call they rode on (`8dcdc3c`: sdot 0.99 to 0.85 of the pre-F3
  runner, ddot 1.02 to 0.87, vflt 1.17 to 1.09). An instruction that emits another helper
  or a `SYSWR` makes the next float instruction call it again.
- **MIPS:** FCSR's RM and FS, in IR; the optimiser keeps one computation per block.
- **PowerPC:** FPSCR[RN] (an `AND` of the register with 3), once per block and again after
  any FPSCR instruction the helper runs; OE and UE are clear wherever F ops run, so no
  wrap field is needed.
- **Xtensa:** FCR[1:0], one `GET` and `AND` per block.

A guest that changes its rounding mode (LDMXCSR, CTC1, mtfsf, WUR FCR) does what it did
before, a register write; nothing is retranslated and no code key holds the mode
(decision 4).

**Trap-enabled code** (decision 5) is a bit of the ISA's code key: `X86_KEY_SSE_TRAP` (bit
63 of x86's key, beside the CS base) while MXCSR unmasks an exception, `MIPS_KEY_FPTRAP`
while FCSR sets an Enable, `PPC_KEY_FPTRAP` while the FPSCR sets VE, OE, UE, ZE or XE.
Each module recomputes it wherever the enables can change (LDMXCSR and FXRSTOR; CTC1; the
FPSCR instructions; reset, restore, and the debugger's write of FCSR or the FPSCR, which
register access by name and rules also go through), and a change requests an exit, as one
of `priv` does. A block lifted under the bit holds the helper calls of before step 7.
Xtensa's enables never trap, so it has no bit.

### 20.3 The F opcodes

Twelve ops, `FENV` among them. `w` is 32 or 64 (the operand format; `FFROMI`'s is its
result format); `env` a 32-bit value as above; the `aux` bits are `UAM_F_*` in `ir.h`
(docs/uam-isa.md 7.8 has the whole contract).

| Op | Operands | Result | Core |
|---|---|---|---|
| `FADD`, `FSUB`, `FMUL`, `FDIV` | a, b, env | w, or 32 with RF32 (w 64: rounded once to binary32; 64 again with WIDEN) | `uam_fp_add` .. `_div` |
| `FSQRT` | a, _, env | as above | `uam_fp_sqrt` |
| `FMA` | a, b, c (env from the `FENV` directly before it) | as above, a*b + c, one rounding | `uam_fp_fma`, the negations and the NaN order in `aux` |
| `FCVT` | a, _, env | the other format (w 64 with WIDEN: the binary32 result as a binary64); with EXACT (w 32, no env) `uam_fp_widen` | `uam_fp_convert` |
| `FTOI` | a, b, env | 32 or 64 bits (I64), SIGNED, toward zero with TRUNC else in env's mode, after a scale by 2^SCALE | `uam_fp_to_int`; an invalid conversion gives the core's saturation, or with INVCONST operand b (x86's integer indefinite, MIPS's 2^31-1) |
| `FFROMI` | a (32 or 64 bits, SIGNED), _, env | w, times 2^SCALE | `uam_fp_from_int` |
| `FCMP` | a, b [, env] (SIGNALLING) | 8 bits: LT 0, EQ 1, GT 2, UN 3 | `uam_fp_compare`; env may be empty, and only its DAZ bit is read |
| `FCLASS` | a | 8 bits, `UAM_FP_C_*` | `uam_fp_class` |
| `FENV` | a | none | the environment of the `FMA` right after it; an effect, never moved |

Beyond 20.3 as written: `FCMP` takes an optional environment, because SSE's DAZ applies
to compares; `FTOI` and `FFROMI` take a scale (`UAM_F_SCALE`, a signed byte of `aux`) for
Xtensa's TRUNC.S and FLOAT.S families; `FCVT` has WIDEN, and every op but `FCLASS` and
`FENV` the reports of 20.5. No lifter emits `FCLASS` or an exact `FCVT`: PowerPC's FPRF
comes from a report (20.5) and lfs stayed on its pure helper (20.10). Only PowerPC and
Xtensa emit `FMA`: SSE2 has no fused form and MIPS's multiply-adds round twice.

The IR's operand count is three, so FMA's environment comes through `FENV` directly before
it, an op the verifier pairs with the FMA that follows. MIN and MAX (x86's rule: the
second operand on a NaN or two zeros) are a signalling `FCMP` and `SELECT`s; the SSE
predicates of CMPcc are `FCMP` and `EQ`, `NE`, `ULE` or `ULT` on the outcome;
COMISS/UCOMISS map the outcome to ZF, PF and CF. Packed SSE forms are one F op per lane.
The plan took the lanes from 64-bit `GET`s by `TRUNC` and `LSHR` and put them back by
`ZEXT`, `SHL` and `OR`; a register lane is now its own 32-bit `GET` and `PUT` (`5e90aca`:
vflt on the interpreter 1.42 to 1.17 of the pre-F3 runner), every source lane read before
any is written. A memory source stays two 64-bit loads split into lanes (four 32-bit
loads were slower on the interpreter).

Every F op is `UAM_P_EFFECT` (it writes the hart's words): never removed, merged or moved
past an `IMARK`, an `EXIT` or another F op. Constant folding of F ops is not done.

### 20.4 Exactness: the rule per guest and host

**The reference path** (every host, every rule set): the core, called through its direct
entry points. Exact by definition.

**A host instruction,** as built on the x86-64 JIT (F7 `7034446`, F7b `9ee20c9` and
`a0e4203`; the full argument is the comment before `fop_native` in `jit_x86.c`), replaces
the call where all of these hold, rules 1 and 3 when the block is compiled and the others
at run time:

1. the op is `FADD`, `FSUB`, `FMUL`, `FDIV` or `FSQRT` at its own width (no RF32), `FMA`
   with a host fused multiply-add (FMA3, found by CPUID and XCR0; not at RF32), `FCVT`
   binary64 to binary32 (WIDEN too), or `FFROMI` (not from an unsigned 64-bit integer,
   which SSE2 cannot convert);
2. env's rounding field (bits 0 to 2) is round to nearest, toward zero, up or down. Its
   flush, denormals-are-zero and wrap fields and the ignored bits may hold anything: a kept
   result is neither tiny nor overflowed, so no flush, wrap or denormal rule of any rule
   set acts on it (rule 6 keeps subnormal operands out). The host thread's MXCSR must hold
   its default control when the block is compiled;
3. the op does not report (none of REPORT, REPORT_OR, RCLASS, RCMP);
4. the result's exponent field is neither 0, 1 nor all ones. In a directed mode the bound
   is on the host's round-to-nearest result s: its field from 3 (or p + 3 where the error
   term needs it) to max - 2, so that the result, s or a neighbour, is neither tiny nor
   overflowed (a directed overflow gives the largest finite value, which "not all ones"
   cannot tell from a true one);
5. the hart's accumulator already holds INEXACT and ROUNDED_UP (in a directed mode:
   INEXACT, and ROUNDED_UP where the result is inexact and rounded up in magnitude);
6. no float operand is subnormal (nor the smallest normal of zero fraction, which the cheap
   test takes along): every rule set raises DENORMAL for one where the result is finite and
   nonzero.

Any op that fails a run-time test is redone by the core from the same operands, and only
the core's result and flags stand. Under these, IEEE 754 fixes the result bits and
whether the result is inexact, and the core raises nothing but INEXACT and ROUNDED_UP,
which rule 5 says are there already: a kept op raises nothing, so native code never reads
or writes MXCSR. This replaces the plan's rule 2 (env 0 only) and its lazy host flags
(20.5): ROUNDED_UP, which PowerPC's FR and the x87's C1 need, comes from no host flag, and
a guest's loop finds INEXACT and ROUNDED_UP in the accumulator after its first cold op and
until the guest next reads its status register.

**The directed modes** (F7b) are computed, not set: the host's round-to-nearest result s
and the sign of x - s (x the exact result) from an exact error term (2Sum for `FADD` and
`FSUB`; a fused residual for `FMUL`, `FDIV` and `FSQRT` at binary64 and, with FMA3,
`FDIV` and `FSQRT` at binary32; the op in binary64 for `FMUL` at binary32 and, without
FMA3, `FDIV` and `FSQRT` at binary32; a binary64 product and 2Sum for `FMA` at binary32;
the widened difference for `FCVT`; the integer difference for `FFROMI`), then s moved one
place by a branch-free step. `FMA` at binary64, and `FMUL`, `FDIV` and `FSQRT` at binary64
without FMA3, stay on the reference path in a directed mode; so does every op in rounding
mode 4 (to nearest, ties away). The plan's widening for the SSE rule set, MXCSR set from
env around each op, was measured and rejected: an `ldmxcsr` cost about 6 ns in
straight-line code, more than the reference call (decision of 2026-12-19, 20.16).

| Guest rule set | x86-64 host | AArch64 host |
|---|---|---|
| SSE | native under rules 1 to 6 | reference path (F8 not landed) |
| MIPS (legacy NaNs, tininess before, FS flush) | reference path: every F op reports Cause | reference path |
| PowerPC (FR, FI, FPRF, FPCC per op) | reference path: every F op reports | reference path |
| Xtensa | native under rules 1 to 6 (no op reports) | reference path |
| x87 | not an F op (decision 6) | |

`test_fp_host` (20.12) holds the rules: it predicts for every op whether it is kept or
sent to the core and checks the JIT's count of cold paths against it, and the result bits
and flag words against the core. `UAM_JIT_FNATIVE=0` turns the native path off;
`UAM_JIT_BASELINE` leaves `FMA` on the call.

On an AArch64 host the architecture's description gives four rounding modes, FZ, a
default NaN, a NaN choice that prefers a signalling operand and tininess before rounding
unless FPCR.AH is set; each of these lands in a result rule 4 sends to the core. This is a
reading, not a measurement, and F8 lands nothing until `test_fp_host` passes on AArch64
hardware (decision 7).

Reciprocal and square-root estimates, NaN payloads and the x87 are never native (5.2).

### 20.5 Flags: lazy accumulation, reports and the fold

**On the reference path** the entry point ORs the op's flags into `cpu->fp.acc` and does
the op's reports, in the same call. Nothing else happens per op.

**On the native path** nothing happens to the flags: a kept op raises nothing the
accumulator does not hold (20.4, rule 5). The plan's host flags, cleared before a block's
first native op and read, mapped and ORed into `acc` at every way out, were not built;
the host's MXCSR is never read or written by native code (`test_fp_host` checks its
control after blocks that end at an exit, a faulting helper and a faulting load).

**Reports.** MIPS FCSR.Cause, PowerPC FR, FI, FPRF and FPCC hold the last operation's
outcome, not sticky flags. The plan gave one report (REPORT: the op's flags to
`cpu->fp.last`) and `FCLASS` for FPRF. F5 stopped there (20.13): FPRF and FPCC are not
flags, and a class op per arithmetic op would have been a second call. The rule as built
(F5b, `895d0d7`, ABI 66) is four `aux` bits, each done inside the op's call of the core:

| Bit | On | What the op also does |
|---|---|---|
| `REPORT` | every op that raises flags | replaces `cpu->fp.last` with its flags and `UAM_FP_LAST_SET` |
| `REPORT_OR` | the same, not with `REPORT` | ORs its flags into `last`: an instruction of several rounding steps (MIPS RSQRT and the COP1X multiply-adds, whose Cause is what both steps raised) |
| `RCLASS` | `FADD` .. `FMA`, `FCVT`, `FFROMI` | sets `cpu->fp.res`'s class to its result's and clears the compare outcome there |
| `RCMP` | `FCMP` | replaces `res`'s compare outcome and keeps the class |

So a fold tells three kinds of report apart: a result report (REPORT and RCLASS: PowerPC's
arithmetic replaces FR, FI and FPRF), a flags report (REPORT: fctiw replaces FR and FI and
leaves FPRF; every MIPS op replaces Cause) and a compare report (RCMP: fcmpu replaces FPCC
alone). Applying the class first and then the outcome gives the status field of any
sequence. `UAM_F_WIDEN`, with RF32 on `FADD` .. `FMA` at w 64 and on a narrowing `FCVT`,
delivers the binary32 result as the binary64 of the same value in the same call. An op
with any of the four new bits calls an entry point of its own (20.7), so the code of every
op without them stayed as it was. With it, the core gained a path for a binary32 result of
binary64 operands that are binary32 values (`87fe4f5`), which PowerPC's single-precision
code feeds it: results unchanged, those kernels about a third faster on the JIT.

The plan's pass that clears a report a later one overwrites was not built: no measurement
asked for it, and without it every MIPS and PowerPC F op stays on the reference path.

**The denormal rule** (`3bed926`, `526a199`, ABI 65). SSE's DE has per-element precedence:
a NaN operand, an invalid operation or a division by zero takes it away, DAZ never raises
it, a conversion to an integer never does. An accumulated flag word cannot carry that, so
F3 first computed DE in IR, about ten ops per element and a guarded `PUT` per instruction
(`56f6f0e`). The rule then went into the core (decision of 2026-12-18): `uam_fp_arch.den`,
`UAM_FP_DEN_ANY` (DENORMAL for every operation with a subnormal operand, under DAZ too:
MIPS, PowerPC, Xtensa, x87, as before) or `UAM_FP_DEN_YIELD` (only where nothing of
higher precedence is there: SSE). The accumulated DENORMAL is then DE, the lifter's DE IR
went (`7a0b10a`), and an operation with no subnormal operand pays one test of the flag
word (the decision is kept pending in the word's private bits 28 to 31 until the
operation's slow path resolves it). The core's vectors follow the rule: 8 424 of 592 344
rows changed, each by DENORMAL alone, and `test_fp`'s digest moved from
`0x23bfe03ec4b7035c` to `0xd5f433f0c6945b5c` (20.12).

**The fold.** `isa->fp_fold(cpu)` merges `acc`, `last` and `res` into the module's status
register in the register file and clears them, with the module's own rules: MXCSR's six
flags (DE among them, from DENORMAL); MIPS Flags, and Cause from the last report; PowerPC
the exception bits and FX from the accumulated flags (UX for a tiny inexact result or with
UE, VXVC from a signalling compare), FR and FI from the last report, FPRF from the last
result's class and then FPCC from a compare after it, VX and FEX summarised again; Xtensa
FSR's V Z O U I ORed in. `uam_cpu_fp_fold` does nothing while all three words are 0. It is
called:

- by the core before every read or write of a hart's state from outside native code: a
  snapshot save (and so `--state-digest`), `-d`, the monitor's dump, the debugger's and the
  monitor's register reads and writes (`uam_debug_reg_read`/`_write`), a switch to the
  hart; and, beyond the plan's list (`839eada`, decision of 2026-12-18), register access by
  name (`uam_hart_reg_read`/`_write`), a rule's register read and write, and `--log-pc`'s
  registers. A restore clears the three words after the module's state is in place, and
  every hart reset (`uam_hart_cpu_reset`) clears them unfolded: they belong to the state it
  replaces;
- by the module wherever the guest reads the status register: STMXCSR (a new helper,
  `x86_stmxcsr`, that folds and returns MXCSR) and FXSAVE, CFC1, the PowerPC FPU helper on
  entry (mffs, mcrfs, every `Rc=1` form's CR1 copy and every form it still runs; a test of
  the three words, with no call when nothing is pending, `7a21832`), RUR FSR (`xt_fsr`);
- by the module before the guest writes its status register's flag bits, so a cleared flag
  stays cleared: LDMXCSR (`x86_ldmxcsr`) and FXRSTOR, CTC1, mtfsf, mtfsfi, mtfsb0 and
  mtfsb1 through the helper, WUR FSR; and in the SSE, MIPS and PowerPC helpers before they
  read or replace the register. Xtensa's FPU helper needs none: it only ORs into FSR,
  which commutes with the fold.

Since the fold runs before every observation, the state stream, digests and dumps are
those of before step 7, byte for byte: the guest's status register holds then what the
eager helpers would have put there.

### 20.6 The V profile: how small it can stay (section 14's question)

Not built in step 7. This is the model the evidence supports, so that whoever reopens it
starts here.

**Evidence.** The 69 integer cases of `x86_sse_ops.c` (SSE2 and MMX), read one by one,
map onto these generic operations with a lane width field (8, 16, 32, 64), except two:

| Generic op | SSE2 forms it covers |
|---|---|
| `VADD`, `VSUB` (wrap; signed or unsigned saturating) | PADDB/W/D/Q, PSUBB/W/D/Q, PADDS*, PADDUS*, PSUBS*, PSUBUS* |
| `VMUL` (low half; high half signed or unsigned; widening of even lanes) | PMULLW, PMULHW, PMULHUW, PMULUDQ |
| `VMIN`, `VMAX` (signed or unsigned) | PMINUB, PMAXUB, PMINSW, PMAXSW |
| `VAVG` (unsigned, rounding) | PAVGB, PAVGW |
| `VCMP` (EQ, signed GT; lanes to all-ones or zero masks) | PCMPEQB/W/D, PCMPGTB/W/D |
| `VSHL`, `VLSHR`, `VASHR` (by an immediate or by a scalar) | PSLLW/D/Q, PSRLW/D/Q, PSRAW/D, the 71-73 groups |
| `VPERM` (a constant byte index per result byte from two sources, or zero) | PUNPCK*, PSHUFD, PSHUFLW, PSHUFHW, PSLLDQ, PSRLDQ, SHUFPS, SHUFPD, UNPCK*PS/PD |
| `VNARROW` (signed or unsigned saturation) | PACKSSWB, PACKSSDW, PACKUSWB |
| `VMASK` (lane sign bits to a scalar) | PMOVMSKB, MOVMSKPS/PD |
| `VINS`, `VEXT` (a lane to or from a scalar) | PINSRW, PEXTRW |
| bitwise ops on 64-bit halves (base IR, already) | PAND, PANDN, POR, PXOR |
| two or three of the above | PMADDWD, PSADBW |

Eleven opcodes and a lane field, a 128-bit value width, and F ops taking a lane count for
packed float. From the architectures' descriptions, not from a lifter: NEON's integer set
adds pairwise operations, widening and narrowing by halves, by-element multiplies and a
table lookup (`VTBL`, a `VPERM` with run-time indices); AltiVec adds `vperm` (the same),
saturating sums across lanes and a multiply-sum; a vector-only coprocessor adds
predication and a length. A **dynamic `VPERM`** and **pairwise/across reductions** are the
two additions the next consumer would bring; fifteen opcodes would cover the four. 128-bit
temporaries would need the JIT to allocate host vector registers (or 64-bit pairs) and the
interpreter a second temp array: that is the bulk of V's cost, and the reason to build it
for more than one ISA at once.

**What a V profile would win today**, from the study: the x86 vint kernel spends 97.8 % of
its time in 26 ns helper bodies and 6 ns calls per instruction; host SIMD does each in
about 0.6 ns, base-IR SWAR in about 1.3 (PADDB on two 64-bit halves). The reopening rule of
20.1 is the share at which that matters to a board.

### 20.7 The interpreter, and the core's entry points

`src/fp/fp_call.c` (built into `libuam-fp.a`, integer only like the rest; the header
`src/include/uam/fp_call.h` is private to the library and its backends) gives one entry
point per op, operand format and variant, all with one plain integer signature, so a
backend calls any of them as it calls a bridge:

```c
typedef uint64_t (*uam_fpj_fn)(uam_cpu_fp *h, uint32_t env, uint64_t a, uint64_t b,
                               uint64_t c, uint32_t aux);
```

Names are `uam_fpj_<op><w>[s][_r]` (`s` an RF32 op, `_r` REPORT; `cvt32` widens, `cvt64`
narrows, `widen32` is the exact widening), and `uam_fpj_<op><w>_x` for an op with any of
REPORT_OR, RCLASS, RCMP or WIDEN, which reads those bits, REPORT and RF32 from `aux` at
run time. `aux` is read only by the ops whose behaviour it selects at run time (FMA,
FTOI, FFROMI, FCMP and the `_x` entry points). `uam_fpj_entry` gives the entry point of an
op as it stands in a block. Each builds a `uam_fp_ctx` on its stack from `h->arch` and
`env`, calls the core, ORs the flags into `h->acc` and does the op's reports. The plan's
four- and five-argument shapes became one six-argument shape: one call sequence in each
JIT for every op. The executor now links the core (`include/uam/fp.h`'s opening comment);
before step 7 a program that called none of it linked none of it.

The interpreter executes an F op by calling the entry point with `&cpu->fp`, out of line
(`exec_fop`), in both of its forms; its operand temps are unchanged.

### 20.8 The JITs

**The reference path, both hosts** (F2). An F op is a call, not a bridge: the core touches
nothing but `cpu->fp`, cannot fault and cannot change what `chain_check` watches, so the
instruction count is not flushed, no site is recorded and no fault test follows.
`jit_fop_args` (`jit.c`) gives a code generator the entry point, its name for
`--jit-code`, and the operands with the widths they are read at; an FMA reads its FENV's
operand, which the register allocator keeps live up to the FMA, and FENV emits nothing.
x86-64 passes `&cpu->fp, env, a, b, c, aux` in rdi, esi, rdx, rcx, r8 and r9d, the live
temps in caller-saved registers saved around the call, the result taken from rax;
AArch64 the same in x0 to x5 through `blr x16`, a cycle translation's count in x14 kept
as for every call. The emitters are out of line and cold. The register pool and its kept
part are unchanged.

**The native path, x86-64** (F7, F7b), for an op that meets 20.4's rules 1 and 3 when the
block is compiled: the operands moved to xmm0 to xmm2 (`movq`/`movd`), the SSE2 or FMA3
instruction, the result moved back; then the run-time tests of rules 2, 4, 5 and 6, each
a branch to the op's cold path, out of line after it, which makes the reference path's
call with the same operands into the same register and jumps back. With env in a register
a test of its rounding field picks the inline round-to-nearest code or a call of the
form's shared routine; with env an immediate in a directed mode the call alone is
emitted. The routines (one per form, put at the start of the code arena by
`jit_host_stubs`) compute a directed mode (20.4) with the operands in xmm0 to xmm2 (rdx
for `FFROMI`), env in ecx and aux in eax, and make the core's call themselves where a
rule fails, saving the pool's caller-saved registers. A form with no routine sends a
directed mode to the cold path. A native op's branches to its cold path are rel8 where
the op's code is short enough, else rel32. xmm registers are scratch and never
live across an op; nothing else in the JIT holds one. A block without such an op emits
the code it emitted before. The cold path counts only under `uam_jit_fp_count`, which only
tests turn on: a run has no use for the count, and the plan's `--stats` line of F ops by
path was not built (20.9).

**The native path, AArch64** (F8): not landed (20.4).

**What the optimiser and passes learn.** `uam_optimize` treats F ops as effects (20.3) and
the environment's computation like any pure op, so a block computes it once. Coverage,
compare logging and the call tracker declare F (20.2); compare logging of `FCMP` is not in
step 7 (20.17).

### 20.9 Snapshots, the tools, fuzzing

- **Snapshots:** no change of format or record; the fold before every save, the words
  cleared by a restore (20.5).
- **gdb and the monitor:** register reads and writes fold first; float registers read as
  before (they are in the register file). A write of FCSR or the FPSCR recomputes the trap
  bit of the code key (20.2).
- **Traces:** `-t ir` prints F ops with their `aux` bits by name
  (`t3:32  = fadd.64 t1, t2, t0 {rf32,report}`); `--jit-code` names the entry points the
  code calls. No other trace changes.
- **`--stats`** gains a last line, the helper calls by name, most called first
  (`stats: helper calls=N x86_sse=... x86_io_port=...`; `uam_machine_count_helpers`,
  `uam_machine_helper_calls`), harts of one ISA added up, not when fuzzing. A run without
  `--stats` counts nothing: one pointer test per `HELPER` op, which the JIT's helper bridge
  reads from its own context (`ddd71ce`). The reopening rule of 20.1 reads this line. The
  plan's count of F ops by path (reference, native, cold) was not built.
- **Fuzzing:** coverage and the snapshot restore are untouched; restore clears the words
  after the module's state is in place. Compare logging of float compares is not added
  (20.17).

### 20.10 Each FPU's conversion

As landed, with what each ISA leaves on its helper and why. Every form of the four is on
the helper while its control register enables an exception (20.2); the loads, stores and
moves of every ISA were IR before step 7 and stay so; every module's status register
reads and writes fold (20.5).

| ISA | Became F ops | Left on the helper, and why |
|---|---|---|
| x86 SSE (`x86_sse.c`, `x86_sse_fp.c`) | ADD, SUB, MUL, DIV, SQRT, MIN, MAX in PS, SS, PD, SD (MIN and MAX as a signalling FCMP and SELECTs); CMPccPS/PD/SS/SD (one FCMP per element, signalling for LT, LE, NLT, NLE); COMISS, UCOMISS, COMISD, UCOMISD (one FCMP, the outcome to ZF, PF, CF); CVTPS2PD, CVTPD2PS, CVTSS2SD, CVTSD2SS (FCVT); CVTDQ2PS, CVTDQ2PD, CVTSI2SS/SD from 32 and 64 bits (FFROMI); CVT(T)PS2DQ, CVT(T)PD2DQ, CVT(T)SS2SI and CVT(T)SD2SI to 32 and 64 bits (FTOI, the integer indefinite by INVCONST) | RCPPS, RCPSS, RSQRTPS, RSQRTSS (estimates); the integer SSE2 and MMX forms (until V); the forms the helper declines (F2 0F 5B, 0F E6, the MMX 0F 2A/2C/2D); the x87 (decision 6). STMXCSR and LDMXCSR became the folding helpers `x86_stmxcsr` and `x86_ldmxcsr`. Each block's first float instruction calls `x86_sse_check` (20.2) |
| MIPS CP1 (`mips_fpu.c`) | ADD, SUB, MUL, DIV, SQRT, RECIP (FDIV of 1) in S and D; ABS and NEG (a quiet reporting compare of the operand with itself and a SELECT of the default NaN over the sign operation), MOV (the move and a reporting compare of two zeros: Cause cleared); RSQRT (FSQRT then FDIV) and MADD, MSUB, NMADD, NMSUB (FMUL then FADD or FSUB, rounded twice as before), whose Cause is REPORT then REPORT_OR (`63af8cb`); the sixteen C.cond in S and D (one FCMP, its INVALID as Cause, the condition code from the outcome); ROUND, TRUNC, CEIL, FLOOR, CVT to W and L (FTOI, 2^31-1 or 2^63-1 by INVCONST), CVT.S.D and CVT.D.S (FCVT), CVT.S and CVT.D from W and L (FFROMI). Every op reports | MOVF, MOVT, MOVZ, MOVN (they clear Cause only when they move); the C.cond encodings with bits 7:6 set (reserved); the DSP ASE (Q, step 12). CFC1 and CTC1 keep their helpers, which fold |
| PowerPC (`ppc_fpu.c`, `ppc_lift.c`) | with Rc = 0: fadd, fsub, fmul, fdiv, fsqrt in both precisions and frsp (a result report: FR, FI, FPRF; single precision rounded once and widened, `RF32` and `WIDEN`; frsp a narrowing FCVT); fmadd, fmsub, fnmadd, fnmsub (one FMA, NaN order frA, frB, frC, the negations in aux); fcmpu and fcmpo (one FCMP, fcmpo signalling; a compare report: FPCC; crfD written in IR from the outcome); fctiw and fctiwz (FTOI; a flags report: FR, FI; the high word 0xFFF80000, a NaN's 0x0000000080000000 chosen in IR) | the record forms, Rc = 1 (CR1 copies the FPSCR, which the helper folds first); fres and frsqrte (estimates, their FR and FI the helper's own); fsel (the plan had it as IR; it stayed); mffs, mcrfs, mtfsf, mtfsfi, mtfsb0, mtfsb1; lfs's and stfs's conversions, which stay the pure helpers `ppc_sp2dp` and `ppc_dp2sp` (the plan had them as FCVT) |
| Xtensa (`xtensa_lift.c`, `xtensa_fpu.c`) | ADD.S, SUB.S, MUL.S; MADD.S and MSUB.S (one FMA, MSUB's product negated); FLOAT.S and UFLOAT.S (FFROMI scaled by 2^-t); TRUNC.S, ROUND.S, FLOOR.S, CEIL.S (signed FTOI scaled by 2^t in their own mode) and UTRUNC.S (unsigned FTOI whose invalid result is operand b, as the helper substitutes it). No op reports (FSR's flags are sticky), and no code key bit is needed. CONST.S became an immediate `PUT` (`6625ad0`: between the F ops of libgcc's reciprocal sequences the helper call cost more than the F ops saved) | the seven compares OEQ, OLT, OLE, UN, UEQ, ULT, ULE (an FCMP and the insertion of the predicate's bit into BR took the interpreter 32 ns against the helper's 16; the plan had them as F ops); MADDN.S (no flags, always to nearest); DIV0.S, SQRT0.S, RECIP0.S, RSQRT0.S, NEXP01.S, ADDEXP.S, ADDEXPM.S, MKDADJ.S, MKSADJ.S, DIVN.S (seeds and steps). RUR FSR and WUR FSR became the folding helper `xt_fsr` |

### 20.11 What must not move, and how it is measured

**Must not move, in any stage:** every row's console, `-d` output and state digest
(`tools/identity.sh base REF`), with the new float rows of F0 among them; the emitted code
of every row whose ISA emits no F op and of every block without a float instruction
(`tools/identity.sh code REF`, whose differing blocks each stage lists and which must hold
a float instruction); each ISA's pin through lifted code on both backends; the device pins;
the snapshot format and every record; the speed of a default board. All held (20.1): 276
identity files identical at every stage; the operating-system images (`tools/xbench.sh
--os`) 0.978 to 1.021 of the stage's start; the fuzz throughput A/B on `rv32-ref` havoc
0.990 to 1.019.

**The bars**, on F0's kernels in `tests/bench/fbench.c` through `tools/xbench.sh --float`
(JIT unless the row says otherwise; four copies a side, interleaved, `taskset -c 4`,
medians), each kernel's time against the same kernel on the runner of before the float
work:

| Path | Bar | Measured | |
|---|---|---|---|
| reference path, x86 SSE scalar float kernels (sdot, ddot, smat, dmat, dsqdiv, cvt) | 0.35 | 0.18 to 0.23 | met |
| reference path, SSE packed float (vflt) | 0.6 | 0.41 | met |
| reference path, PowerPC and PIC32MZ float kernels | 0.6 | PowerPC 0.29 to 0.47, PIC32MZ 0.29 to 0.32 | met |
| reference path, Xtensa (no image: each pin form through lifted code, per call) | 0.6 | 0.39 to 0.53 | met |
| native path, x86-64, scalar float kernels | 0.15, and at most 0.5 of the reference path's | SSE scalar 0.067 to 0.112, packed 0.150; cvt 0.61 of the reference path | 0.15 met; 0.5 missed on cvt, whose FTOI is not native. PowerPC and PIC32MZ: no op is native (every op reports); Xtensa has no kernel: per form in a directed mode 0.73 to 0.99 of the reference path (F7b) |
| interpreter, float kernels | 1.0 (no slower) | 0.72 to 0.98; vflt 1.09 | missed on vflt |
| integer kernels and default boards, both backends | within noise | within noise (above) | met |

Per op, the native path costs about 1.1 ns against 5 to 7 ns for the core's call; a
directed op 0.23 to 0.60 of the call (`FMA` at binary64 1.00: on the reference path).
What is left on the scalar SSE kernels is mostly `x86_sse_check`, the helper call each
block's first float instruction makes (20.2). x86's dsqdiv moved about 0.5 % slower with
F7b, unexplained (20.17). The per-form check beside the kernels (each pin's `--time`
through lifted code, no form slower than the helper) was run for Xtensa only
(`test_xtensa_fpu_pin --lifted ... --time`, every rounding mode since `5dfa217`), not for
SSE, MIPS or PowerPC.

**The interpreter's vflt** is the one bar missed on a converted form: its four lanes
cost four calls and their `GET`s, `PUT`s and the moves between, where the helper made one
call per instruction. 32-bit lanes (`5e90aca`) and the environment from the check
(`8dcdc3c`) took it from 1.42 to 1.09. What could close it is an interpreter pass that
forwards a `PUT` to the `GET` that reads it and drops a `PUT` a later one overwrites, or a
packed F op; neither is in step 7 (20.17).

### 20.12 Tests

- **Pins through lifted code** (F0, `cd71f8d`; PowerPC `376d10a`): `test_x86_sse_fp`,
  `test_mips_fpu_pin`, `test_ppc_fpu_pin` and `test_xtensa_fpu_pin` take `--lifted
  interp|jit`: each case's instruction is placed in guest memory, followed by one that
  raises an exception, and run from the machine through the lifter, the optimiser and the
  backend (`tests/unit/lifted_pin.h`), against the same golden files; the lifted mode keeps
  the code key as the guest's control-register write would and folds after each run. Eight
  meson tests, `*-lifted-interp` and `*-lifted-jit`. The x86 pin is 1 512 groups, 8 113 128
  cases; the PowerPC pin 578 groups. Through lifted code the PowerPC pin first differed
  from its golden file: the helper recomputed FEX and VX after fmr, fneg, fabs and fnabs,
  which the architecture says leave the FPSCR alone and the lifter's inline moves did.
  `536e966` fixed the helper and rewrote both golden files (`ppc_fpu_pin_golden.txt`: 48
  of 578 groups, those four mnemonics only, FEX, VX and the CR1 bits copied from them;
  `ppc_fpu_golden.txt`: 16 groups); decision of 2026-12-18 (20.16).
- **`test_fprofile`** (F1, F2, F5b): every vector of `fp_vectors.txt` whose operation is an
  F op (349 107 of them, every mode, rule set, `ftz`, `daz` and `wrap`), each as an IR
  block, its operands from the register file or immediates by turns, plain, reporting and
  with the extended reports, from flag words that hold something already, on the
  interpreter as lifted and as optimised and on the JIT on both: 1 123 419 cases, result
  bits and all three words checked. Digests `0x4650694aceb86682` (`0x68b8dec7dc66a802`
  before the denormal rule) and, for the extended reports, `0x942b8925ac939b96`; the same
  from `fprofile-portable` (the core built with `UAM_FP_PORTABLE`) and on an AArch64 build.
  Each plain case at env 0 runs once more from an accumulator holding INEXACT and
  ROUNDED_UP, so the x86-64 JIT's native path keeps what its checks let through (outside
  the digest). Also the verifier's, printer's and optimiser's rules for F ops, the fit
  rule, the rule sets set at sealing, the folds at every point of 20.5 and the clears.
- **`test_fp`**: 592 344 vectors, digest `0xd5f433f0c6945b5c` since `3bed926`
  (`0x23bfe03ec4b7035c` before); the elementary functions' `0xb31712006b0e8dfd` did not
  move.
- **`test_fp_host`** (F7, `ce47f5e`; F7b): every op the native path may take, and a few it
  must not, as two-op blocks over operands aimed at each result edge, every rule set and
  environment (immediate or from the register file; every rounding mode, flush rule,
  denormals-are-zero and wrap setting), on the JIT and the interpreter against the core's
  entry points called directly; it predicts kept and cold per op and checks the JIT's cold
  count against it (`uam_jit_fp_count`), and MXCSR's control after blocks that end at an
  exit, a faulting helper and a faulting load. 92 variants; 2 000 000 cases by default
  (`fp_host`), with seed 2 under `UAM_JIT_BASELINE` (`fp_host-baseline`: FMA on the
  call), 30 000 000 at F7b's gate with no difference; `--time` times each op. Without the
  native path (AArch64, `UAM_JIT_FNATIVE=0`) every op runs on the reference path and the
  same comparisons hold. It is not run on AArch64 hardware: there is none.
- **`test_jitdiff`** levels F and TF (`8a54ecf`, `4ae079e`, `ce47f5e`): level B's random
  blocks with F ops among them, every op, both formats, random `aux` bits and reports,
  operands with float edge values, environments immediate, computed from the register file
  or shared, a rule set drawn per block, flag words holding something already, about a
  third shaped for the native path; TF on a cycle clock. The three words are part of every
  outcome compared, and every block must compile natively.
- **Firmware rows** (F0, `939f14c`, `05f468f`): `tests/bench/fbench.c` (the study's
  kernels) at 16 rounds as `x86-fbench`, `x87-fbench`, `ppc-fbench` and `pic32-fbench` on
  both backends, split by snapshots, cut, on unit cycles and in the identity table;
  `x86-fbench` checks its results against the host build's, the others are pinned by their
  digests. At full rounds in `tools/xbench.sh --float` for the bars (`497de41`).
- `test_xtensa`'s `test_fsr_fold` (FSR after an inexact MUL.S, WUR then RUR, FSR folded from
  outside; both byte orders, both backends); `test_cov`'s passes declare F; `test_cut`
  folds before the module's `dump_state`, as `-d` does.
- **`no-host-float`** keeps checking `src/fp/` and the FPU files; the x86-64 emitter is the
  only place host float instructions appear, behind 20.4's checks.

`meson test -C build`: 615 Ok and 1 expected fail at F7b's end (609 at F0's).

**Guest-visible changes: none,** in any stage, on any board.

### 20.13 Stages

**Landed one at a time on main,** each gated against the commit it started from. Order as
landed: F0, F1, F2, the three commits before F3, F3, F4, F5, F5b, the MIPS follow-up, F6,
(checkpoint), F7, F7b, F9; F8 did not land. F5b and F7b were not in the plan. **Every
stage passed:** `meson compile -C build`; `meson test -C build`; `tools/identity.sh base
REF` identical (276 files) and `code REF` identical but in blocks that hold a float
instruction; the lifted pins against their golden files; `skills/tests/run-tests.sh` (157
passed); the default bench and fuzz A/B (20.11).

| Stage | Commits | ABI | What it changed, and where it departed from the plan |
|---|---|---|---|
| **F0. Pins and measurement** | `cd71f8d` lifted pins (x86, MIPS, Xtensa), `940823e` helper counts, `b3c9966` `--stats` line, `939f14c` `fbench.c`, `05f468f` rows, `497de41` `xbench --float`, `ddd71ce` bridge reads its count from the JIT context | | The PowerPC pin differed through lifted code and was left out (the helper's moves, `536e966`). |
| **F1. The profile in the IR** | `4a25f9b` opcodes, verifier, printer, `uam_isa`/`uam_cpu`/`uam_pass`, `918d0e0` `fp_call.c`, `6f690e4` interpreter, `41dd4c3` fit rule and rules at sealing, `f5a5102` folds, `512ee5c` `test_fprofile`, `ce3d23b` docs, `0da239b` | 64 | Twelve ops; FCMP with an optional env; one six-argument entry shape (20.7). |
| **F2. Both JITs, reference path** | `7a3588c` call arguments, `530a0d3` x86-64, `f9a4d0c` AArch64, `8a54ecf` jitdiff F and TF | | As planned. |
| **Before F3** | `839eada` fold points, `536e966` PowerPC helper moves, `376d10a` PowerPC lifted pin | | Four fold points 20.5 had not listed and the hart reset's clear; a helper fault found by the lifted pin, two golden files rewritten (20.12); decisions of 2026-12-18. |
| **F3. SSE** | `1a4a6aa` passes know F, `15992da` declared and folds, `56f6f0e` arithmetic, `1feabad` compares, `7708bf5` conversions, `3bed926` denormal rule, `7a0b10a` DE from it, `5e90aca` 32-bit lanes, `8dcdc3c` env from the check, `526a199` the rule's cost | 65 | Trap-enabled code by `X86_KEY_SSE_TRAP`; DE first in IR, then the core's rule (20.5); env from the check helper (20.2). Interpreter vflt 1.09 (20.11). |
| **Checkpoint** | | | The model as SSE used it: the denormal rule in the core (20.5), the environment from the check helper (20.2); no other contract of 20.2 to 20.5 changed. |
| **F4. MIPS CP1** | `4d5df52` declared and folds, `c29750f` arithmetic, `af46ffb` compares, `1bc8c39` conversions | | `MIPS_KEY_FPTRAP`; RSQRT and the multiply-adds left on the helper (their Cause is a union) until `63af8cb`. |
| **F5. PowerPC** | `8422e22` declared, folds, `PPC_KEY_FPTRAP`; `7669c1a` fctiw, fctiwz; `7a21832` fold without a call | | Stopped on FPRF and FPCC, which REPORT cannot carry (20.14's stop rule). |
| **F5b. The report rule** | `895d0d7` RCLASS, RCMP, REPORT_OR, WIDEN, `87fe4f5` binary32 path, `4ae079e` tests, `bd7a517` docs, `82e2812` PowerPC arithmetic, multiply-adds, frsp, compares | 66 | Not in the plan: the reports of 20.5 (decision of 2026-12-19). |
| **MIPS follow-up** | `63af8cb` | | RSQRT and the COP1X multiply-adds on F ops through REPORT_OR. |
| **F6. Xtensa** | `26f8343` lifted `--time`, `24d0c5c` declared and `xt_fsr`, `79d6147` arithmetic, multiply-adds, conversions, `6625ad0` CONST.S | | The compares stayed on the helper (20.10). |
| **Checkpoint** | | | Before any host instruction: F7 started narrow (round to nearest, the ops of 20.4's rule 1, x86-64 only); decision of 2026-12-19. |
| **F7. Native, x86-64** | `7034446` native path, `ce47f5e` `test_fp_host`, `a818e45`, `24f0cf7` cold count for tests only | | Rule 5 in place of host flags; rule 6; no MXCSR access (20.4, 20.5). The REPORT-clearing pass not built. |
| **F7b. Native, the rest of env** | `9ee20c9` only env's rounding field, `5dfa217` Xtensa timing per directed mode, `a0e4203` directed modes | | Not in the plan: the follow-up of 2026-12-19. MXCSR set per op measured and rejected. |
| **F8. Native, AArch64** | | | Not landed: no AArch64 hardware; the reference path stays (decision 7). |
| **F9. Docs and the record** | this section, the documents (20.15) | | |

The ABI moved three times (F1, F3, F5b) where the plan had once; no stage moved the
snapshot format's version.

### 20.14 Risks, and what became of them

- **The gate sees little float:** as expected; the lifted pins (8.1 million SSE cases, the
  other three pins whole), `test_fprofile`'s 1.1 million cases and the fbench rows carried
  the proof, and the lifted PowerPC pin found a helper fault the gate could not (20.12).
- **The emitted-code check moves** on every block that holds a float instruction: each
  stage listed the rows that moved, and the lifted pins and `test_fprofile` stood in for
  the check there.
- **A fold forgotten** at one observation point: 20.5's list was short by four, found by
  reading before F3 and wired (`839eada`) with a test for each.
- **Spills around the call** on register-hungry blocks: not seen on the JIT (vflt 0.41);
  the interpreter's vflt is the one bar missed (20.11).
- **AArch64 unmeasured:** F8 landed nothing; the reference path runs there, correct under
  user-mode emulation (`test_fprofile`'s digest, `test_jitdiff`), unmeasured for speed.
- **Host flags polluted by C code** between native ops: gone with the host flags (20.4,
  rule 5); `test_fp_host` runs blocks with a float-computing helper between the ops.

**A stage stopped and came back** when a contract of 20.2 to 20.5 had to change beyond
what SSE showed: F5, on FPRF and FPCC (F5b followed). The fold points 20.5 had not listed
and the PowerPC helper fault came back before F3, and the denormal rule within F3; each
became a decision of 20.16.

### 20.15 Departures from 5.2 and 6.4 as written, and older sections corrected

- **5.2, "V and F" as one step:** F only; V waits for its reopening rule (20.1), with its
  model in 20.6.
- **5.2's F, "native float with rounding, NaN propagation, denormal and flag behaviour
  stated per op":** stated per architecture (`uam_fp_arch`, the hart's, now with its
  denormal rule) and per op's environment operand, not per opcode; the opcodes are
  format-generic.
- **5.2, "a native op is followed by a check of its result, and a NaN is redone in
  software":** the check is wider: zero, subnormal, the smallest normal binade (in a
  directed mode a wider margin), infinity and NaN results go to the core, and so do
  subnormal operands and an accumulator that lacks what the op would raise (20.4).
- **5.2, "flags lazily: computed only when the guest can read them":** computed always on
  the reference path (an OR, as cheap as not), folded only where read; on the native path
  never computed, since a kept op raises only what the accumulator holds.
- **5.2's opcode ranges and docs/uam-isa.md section 11:** opcodes appended with a profile
  bit (decision 9).
- **5.2, "a backend or pass that does not know a profile is a fit failure":** for passes
  as written; both JIT emitters know every F op, and an emitter that lacked one would
  interpret that block, as it does for any op it declines.
- **5.2's table, "V ... for SSE, NEON, AltiVec, vector-only coprocessor ISAs" and 3.2's
  "float and SIMD go through HELPER":** both remain true of the vector half after step 7.
- **6.4, "the reference for the F profile":** the F profile has no semantics of its own:
  each op is defined as a call of the core.
- **Section 14's two questions:** answered in 20.6 (V's size, from SSE2's 69 forms and the
  three architectures' descriptions) and 20.4 (host exactness: on x86-64 for the four rule
  sets under rules 1 to 6, round to nearest and the directed modes, held by
  `test_fp_host`; AArch64 from the architecture's text, unmeasured; the x87 never native;
  a non-IEEE mode such as PowerPC NI is not modelled at all, 17.27).

**Older sections and documents corrected** at F9 (2026-12-19): the status at the top, 3.2's
bullet on float and SIMD, a closing pointer under 5.2 and 6.4, section 7's fit table,
section 12's step 7, section 14's two questions, 17.17's `uam_fp_arch` (the denormal
rule) and 17.20's list of `test_fp`'s digests; `TODO.md`; `docs/uam-isa.md` (sections 1,
7.4, 7.8, 10a, 10c, 10j, 10k, 11, and a new 10l for an ISA author adopting the profile);
`docs/architecture.md` (the headers' rows,
the dependency rules and file lists, the hosts paragraph, the passes, the tests);
`docs/jit-perf.md` (`--stats`' helper line, the float kernels, the native path's
switches); and the skills (the `fit:` line of a pass that does not know F, `--stats`'
helper line, and the build requirements, which named libm, gone since step 4).

### 20.16 Decisions

The ten recommendations of the specification were accepted on 2026-12-17, before the
work, and the text builds on them:

1. **The shape of step 7:** F as 20.1 says, V deferred with its reopening rule. *Not
   taken: F and V now, V for SSE2 alone; or all of step 7 deferred until a board shows
   float work.*
2. **Order of paths:** the reference path on both JITs first, host instructions as F7/F8
   after a checkpoint. *Not taken: host instructions from the start; or the reference path
   only.*
3. **Who gets the profile:** the ISA module declares it and every hart of that ISA uses it,
   as 5.2 says. *Not taken: a brick a board places per hart, the default staying on
   helpers.*
4. **The environment:** an operand computed from the guest's control register, dynamic.
   *Not taken: the mode in the code key, retranslating on every mode change; or read by
   the entry point from the register file.* (x86 computes it in the check helper the block
   already called, 20.2; still an operand, still dynamic.)
5. **Trap-enabled environments:** lifted to the helper while an enable bit is set, the
   enables in the code key (x86 as well as MIPS and PowerPC). *Not taken: F ops with a trap
   check after each.*
6. **The x87** stays on its helper. *Not taken: x80 F ops on the reference path only.*
7. **Host instructions on AArch64** only after `test_fp_host` and the bars pass on AArch64
   hardware. *Not taken: from the architecture's description, tested under user-mode
   emulation.* There was no hardware; F8 did not land.
8. **The bars** of 20.11. *Not taken: none beyond "faster than today".*
9. **Opcode numbering:** F ops appended after `COST` with a profile bit, section 11
   rewritten. *Not taken: a gap so F ops sit at 0x40.*
10. **SSE packed float:** one F op per lane in step 7. *Not taken: left on the helper until
    V.*

**Taken during the work:**

- **Fix the PowerPC helper and wire the extra fold points** (2026-12-18, before F3): the
  helper's moves leave the FPSCR alone as the architecture says, with both golden files
  rewritten (`536e966`), and register access by name, rules and `--log-pc` fold, a hart
  reset clearing the words (`839eada`).
- **The denormal rule in the core** (2026-12-18, F3): a per-rule-set rule in `uam_fp_arch`
  rather than DE computed in IR by the lifter (20.5). *Not taken: keep the lifter's IR.*
- **Add the report rule** (2026-12-19, after F5 stopped): RCLASS, RCMP, REPORT_OR and
  WIDEN inside the op's call (F5b). *Not taken: PowerPC's arithmetic left on the helper.*
- **Start F7 narrow** (2026-12-19, at the checkpoint): x86-64, round to nearest, no
  reporting op; rule 5 in place of host flags.
- **Run the F7 follow-up** (2026-12-19): every value of env's other fields, then the
  directed modes by an exact error term (F7b), after MXCSR set per op was measured slower
  than the reference call.

### 20.17 Open after step 7

What the stages recorded as left, and what a later reading found. None of it changes what
a guest sees; each fix is a gated change of its own.
Gone through again on 2026-12-27, at the end of the clean-up stage (12.1): what it closed is
taken out, and an entry marked *(not re-checked)* rests on the stage that wrote it (a time
measured then, a run not repeated, a document not at hand); the others were held to the
code by reading it.

**Speed** (every figure *not re-checked*)

- The interpreter's packed SSE float (vflt) at 1.09 of the runner before step 7, against a
  bar of 1.0 (20.11). Ways to close it: an interpreter pass that forwards a `PUT` to the
  `GET` that reads it and drops a `PUT` a later one overwrites, or a packed F op.
- `FTOI` is not native: the cvt kernel's native time is 0.61 of its reference path's,
  against 20.11's 0.5.
- The per-block `x86_sse_check` helper call is now the largest cost left in the scalar SSE
  kernels on the JIT.
- x86's dsqdiv kernel moved about 0.5 % slower with F7b; unexplained.
- No MIPS or PowerPC F op is native: every one reports, and the pass that would clear a
  report a later one overwrites was not built.
- Host instructions on AArch64 (F8): no hardware to prove exactness or measure speed on.
- 20.11's per-form `--time` check was run for Xtensa only, not for SSE, MIPS or PowerPC.

**Correctness and tests**

- The lifted pins exercise the native path's fallback more than the path itself: each case
  starts from a fold, so the accumulator lacks INEXACT and ROUNDED_UP and rule 5 sends the
  op cold. `test_fprofile`'s second pass and `test_fp_host` cover the kept path.
- PowerPC: `fsel` on the helper summarises FEX and VX again, which the architecture's "no
  FPSCR change" does not; `mffs` returns the FPSCR as it was before the helper's
  summarising, which differs only where the summaries were stale. Both are the helper's,
  from before step 7, and left as they are: every guest write of the FPSCR leaves it
  summarised (`mffs` around `fsel.` over 400 FPSCR states, interpreter and JIT, showed no
  difference), so only a board's or a debugger's write of an unsummarised FPSCR shows it.
- MXCSR's bit of the code key after an outside write (`uam_isa.regs_written` recomputes it,
  12.1): no test tells a stale one, because the F ops give what the helper gives.
- `cycles_pic` takes more than ten minutes under AArch64 user-mode emulation *(not
  re-checked)*.

**Checked, not a defect**

- x86's idot kernel on the interpreter at full rounds prints 1 231 296 556 instructions
  for about 61 s: the JIT's run prints the same count, the 200-round build 12 408 556 (a
  hundredth, the fixed part aside), and the counter is 64 bits wide; no wrap. The x86
  interpreter runs the fbench kernels tried (idot, sdot, imat, smat) at 20 to 25 M
  instructions per second, where on idot PowerPC's runs at 75 and PIC32MZ's at 62: that
  rate, not the count, is what makes the run look long.

**Not in step 7, by choice**

- The V profile (20.6) and its reopening rule (20.1).
- Compare logging of float compares (`FCMP` as a CMPLOG source) and float-aware mutation.
- The x87, MIPS DSP, AVR32 DSP and SIMD and the SSE integer forms stay helpers.
- `--stats` counts no F ops by path; the cold count is for tests only.

**Before step 7, and still open**

- No float-heavy firmware in the tree: the bars rest on kernels written for the study.
- Xtensa LX6/LX7 and AVR32 have no toolchain on the build machine: Xtensa's figures are its
  pin's per-call times; AVR32's DSP and SIMD were not timed.

---

## 21. Step 8: boards of several machines

Section 5.7 says what a board of several machines is and why it is a world of machines;
5.5 what a cross-machine wire is; 8.1 what the tools and the fuzz harness owe such a board.
This section says what was written for step 8 of section 12, as sections 19 and 20 do for
steps 6 and 7. It was written on 2026-12-19 from the tree at `19050e7` (ABI 66) and a
sizing study made for it (21.1; the notes, every figure and how to reproduce it are in
`plans/step8/sizing.md`, untracked); its fourteen decisions were accepted that day (21.15).
It replaces 4.6's and 4.9's sentences on several machines, 5.5's and 5.7's on
cross-machine wires, shared regions and ties, 8.1's fuzzing paragraph and 16.9's last
sentence wherever they differ; 21.14 names each place.

Step 8 landed between 2026-12-19 and 2026-12-20 (21.12). The subsections are kept as the
record of what was specified, made true to the tree at `653ad3b` (ABI 72): each states the
model as built, and where the tree departs from the draft (a name, a signature, a rule, a
measurement that changed the plan) the departure is gathered in 21.14. "Before step 8"
describes the tree at `19050e7`. File references are to `653ad3b`; what is left is in
21.17.

### 21.1 What step 8 covers, and what the study found

**Status.** Done, 2026-12-20, ABI 72 (66 before; 67 for the runner's time, 68 cross wires,
69 remote windows, 70 world snapshots and format 5, 71 the tools' calls into the turn
runner, 72 partial restores and the fuzz harness on a world). Every stage landed on main
(`7ae7b49..653ad3b`, then W8), one ABI version or none each, with no guest-visible change on
any board of one machine: the identity gate (`tools/identity.sh base` and `code`) was
identical at every stage. Every bar of 21.10 holds.

**Before step 8.** A world held as many machines as a board made (`uam_machine_new`);
sealing filled, fitted, joined and reset all of them, and the name resolver already took
`machine/brick` and refused a bare name in a world of several machines. The world's turn
runner (`uam_world_run`) needed a link port on every machine; in a timed mode of the
world's in-process hub it reported every machine's link time to the hub on each pass,
picked the machine furthest behind whose grant was ahead of its clock and ran it to its
grant; under the hub's `free` mode it ran slices of instructions. What the turns held was
not saved. **Link messages were all that crossed between machines:** every join refused
two machines (wires, ports, clock nodes, reset domains, a device's clock and space), and
so did a shared store. Two unit tests built worlds of two machines; no board did, and the
link tests ran several processes on `uam-link-hub`.

**What assumed one machine** (the inventory, `plans/step8/sizing.md` section 2): about 15
places in the core and model, 30 in the runner and 12 in the tools. `uam-run` refused a
board of more than one machine and held one `uam_machine *m` from there on: images, MMIO
rules, `--caches`, its own `--link` nodes, rules, call tracking, snapshots, history,
traces, hooks, guards, coverage, pacing and limits, the SIGINT handler, the monitor, gdb,
fuzzing, the exit status, `-d`, `--state-digest`, `--stats`. The monitor, the gdb stub and
the fuzz harness were made on one machine (the harness required `UAM_NEED_ONE_MACHINE`); a
snapshot was of one machine (format 4); the host loop's pacing counted one machine's ticks.
Of all this only the time between machines, the snapshot and the fuzz harness needed new
mechanism; the rest was a machine prefix and a loop over machines.

**The study.** Machines and harts of RV32, a busy counting loop at 0.20 ns an instruction
on the JIT (the fastest guest the tree has, so every overhead looks its largest), one
process, `taskset -c 4`, medians of interleaved runs:

| | Cost |
|---|---|
| a slice switch between two harts of one machine | 19 to 20 ns |
| a turn between two machines, the hub's `free` or `exact` mode | 40 to 46 ns |
| two machines, exact, a lookahead of 64 / 256 / 1024 / 4096 / 16384 instructions, against one machine running the same instructions | 4.20 / 1.80 / 1.20 / 1.05 / 1.00 |
| the same with the hub of another process (docs/link.md: 500, 50, 5 us of latency) | 7.4 / 22 / 205 |
| 2 / 4 / 8 / 16 machines, exact, lookahead 1024, 400 M instructions in all | 95 / 173 / 1 176 / 15 670 ms (free: 98 / 101 / 126 / 156 ms) |
| a link message between machines of one process (send, route, timer, delivery) | about 85 ns |
| an access through a device window onto another machine's RAM | about 17 to 20 ns (inline RAM: 0.3; W0's bench gives 20.2) |
| the owner brought up to the access's time first (a nested run of the owner) | + 33.8 ns |
| a store into another machine's code line, through a shared store | about 2.5 us per invalidate and translate again, as in one machine; a data line beside the code: nothing |
| a 4 KiB page copied (what a versioned page costs per first write) | 31 ns cached, about 390 ns from DRAM |
| restoring a stock board's machine that did not run since its snapshot (rv32, mips, arm, ppc, x86-64 refs) | 0.86, 0.97, 0.61, 2.45, 3.77 us |
| one fuzz exec of the rv32 target (7031 instructions) | 6.7 us |
| a snapshot of one machine: take, file | 1.2 to 15.2 ms (the first scan of RAM), 9 to 33 KB |

**What followed from it.**

- **In one process a boundary between machines is cheap.** A turn costs twice a hart's
  slice; the 7x to 205x of 5.7's boundary rule are socket round trips. A lookahead of a
  thousand instructions cost 20 % on the fastest guest, a few thousand under 5 % (and
  after W1, 13 % and 4 %: 21.10).
- **The time between machines had to leave the hub.** The hub's settle relaxes every
  member against every other on each report, O(N^3) with an O(P^2) neighbour test inside,
  and the runner reported every machine on every pass: at 16 machines a turn cost about
  40 us, a hundred times the free mode's. Lookahead from a graph made at sealing is
  O(neighbours) a turn.
- **On one thread the owner of shared memory never has to run ahead of a reader:** the
  runner chooses the order, and bringing the owner up to the access's time costs 34 ns.
  Versioned pages buy only parallelism, which is step 9's (21.4).
- **Restoring every machine is affordable and right by construction:** 0.6 to 3.8 us a
  machine against an exec of 1.5 to 6.7 us (21.8). W7 restores only the machines a run
  reached, which is the same state for less.
- **Nothing in the tree needed it yet.** No board of several machines existed; the
  consumers are the link tests and the test boards step 8 added. Section 10's rows that
  do (a management controller beside host processors; coprocessors reaching main memory
  by DMA) are out of the tree. So the bricks are built small: a cross-machine wire carries
  a level, a remote window carries data.

**In step 8, as landed** (decision 1):

- **Time between machines kept by the world's runner** (21.2): lookahead from the
  declared latencies of every cross-machine connection, every machine taking part, turn
  state saved; the hub routes messages and serves other processes.
- **Cross-machine wires** (21.3): a level with a latency, delivered as a timer of the
  receiving machine.
- **Remote windows** (21.4, section 14's first question): a region in one machine's space
  onto another's RAM or ROM, answered by its owner brought up to the access's time; a bulk
  call for DMA.
- **Reset and names across machines** (21.5): resets over cross wires, the machine part in
  every tool's names.
- **The tools on a world** (21.6): `uam-run` on a board of several machines, host input,
  one monitor over the world, a gdb stub per machine; traces, rules and stats per machine.
- **World snapshots** (21.7): format 5, for every snapshot.
- **The fuzz harness on a world** (21.8, section 14's second question): one machine under
  test, the others live beside it, the machines a run reached restored before each input.
- **Two test boards of several machines** (`pair-test`, `rv32-mips-pair-test`) and a test
  that one process and several processes on an exact hub give the same run (21.11).

**Not in step 8:** versioned pages and timed request-and-reply for shared memory (with
step 9's threads); plain shared stores across machines (one machine by 5.7's boundary
rule); fuzzing one machine with the others replayed; a rule whose action reaches another
machine; gdb's multiple inferiors on one connection; a world machine on a timed hub of
another process (the runner's `--link` on a world); free and loose time between machines
of one process (decision 5); typed cross-machine ports (a link message stays the
cross-machine port); plugging a machine in at run time; a board of several machines in
`boards/` (21.11).

### 21.2 Time and turns

**World time** is counted in the world's unit: the picosecond, or the world hub's unit
where its configuration sets another (`uam_link_hub_config.unit_hz`). A machine's root
clock has its rate (`uam_clock_set_hz`, 16.2); a machine's world time is its clock's now
converted at that rate, rounding down; a time in world units becomes the machine's ticks
rounding up, as the link node's conversions do.

```c
uint64_t uam_machine_world_time(const uam_machine *m);      /* its clock's now, in world units */
uint64_t uam_world_time(const uam_world *w);                /* the least of them */
uint64_t uam_machine_world_span(const uam_machine *m, uint64_t ticks);  /* ticks as world time, rounding up */
```

**The lookahead graph.** Every cross-machine connection declares a latency when the board
records it: a link port (`uam_machine_add_link_port`), a cross-machine wire (21.3), a
remote window (21.4: latency 0, from the reader to the owner). Sealing makes the graph,
kept as groups: one per bus of the world's hub two or more machines share, each member's
latency the least of its ports on that bus; one per pair of machines a cross wire joins,
at the least latency of the wires between them, in which only the sender is heard. A
port of latency 0 on a bus another machine is on is refused at sealing, naming both
ports (neither machine could run ahead of the other).

**Grants.** A machine may run while its world time is below its grant: the least, over
the machines it hears from, of the earliest time each can act plus the latency. A running
machine can act at its world time; one that waits with nothing armed (its harts asleep, no
timer, nothing in flight to it) only when a message or a wire's change reaches it, so at
the earliest a machine it hears from can act plus that latency (relaxed over the graph at
most once per machine); a stopped one never. A machine that hears from no machine has no
grant: only `until` and its own limits stop it. A reader's grant is further bounded by
what bounds the owners it reads (21.4).

**Turns** (decisions 4 and 6). The runner picks the machine furthest behind in world time
whose grant is ahead of it, ties to the machine created first, and runs it with
`uam_machine_run` to the least of its grant, `until` and its own time limit
(`uam_machine_set_max_time`); after a turn only the machines that hear from it have their
grant made again (every machine's in a world with windows). A turn costs O(the machine's
groups' members). Under the instruction clock and a cycle clock alike a machine's turn is
any number of its own slices or rounds, which are saved and so do not move where the
machine is cut (2.1): where a machine is cut changes nothing its guest sees.

- **Every machine takes part.** A machine with no link port, or on no bus with another,
  hears from nobody and runs to the bound in one turn. `uam_world_run` also runs a world
  of one machine, its one turn to the bound; `uam-run` still calls `uam_machine_run` for a
  board of one.
- **The hub routes, the runner keeps time.** In-process nodes do not report to the hub; a
  message is sent through it (its media: broadcast, point-to-point, arbitrated, custom) and
  delivered into the receiving node as a timer from the sender's turn. An arbitrated bus
  settles what it holds for a time once every sender on it has passed that time, which the
  runner tells it. The world's hub is made keeping exact time, and sealing refuses its
  `free` and `loose` settings wherever a machine has a link port, naming the hub (decision
  5): they are for hubs of other processes.
- **Stopping.** `uam_world_run(w, until)` returns true when every machine has stopped or
  waits for what cannot come, or when the run was ended; false when every machine that
  runs has reached `until`. `uam_world_stop(w, status)` ends a run between two turns, from
  a device, a hook or a signal handler (`uam_world_stopped` says so afterwards; between
  runs, the next run returns at once, `uam_world_stop_pending`). A machine that stops
  holds nobody back and the others run on (`UAM_WORLD_END_ALL`, the default), unless
  `uam_world_set_end(w, UAM_WORLD_END_FIRST)` (what `uam-run` uses, decision 8) makes the
  first stop in world time end the run: once one machine has stopped, the machines behind
  it run up to its time and no further, and one that stops before it is the first
  (`uam_world_ended_by`). A machine that stops inside a catch-up of a remote window's
  owner ends the run at once (21.4).
- **The tools' calls** (W6, W7): `uam_world_resume(w, i)` lets a machine whose stop was a
  tool's (a breakpoint, a watchpoint, a guard) take part again as if it had not stopped;
  `uam_world_step(w, i, insns, &done)` runs until machine i has retired `insns`
  instructions more, the others taking their turns as in any run (exact time kept);
  `uam_world_step_until` adds a bound in world time (a fuzz input's run);
  `uam_world_caught_stop` names a stop inside a catch-up, after which neither going on nor
  a snapshot is sound.
- **Turn state is the world's:** each machine's done, parked and reason, and the messages
  it received and has not yet seen, are in a world snapshot (21.7).
- **`uam_machine_new` after sealing** returns NULL with a line naming the machine: a
  machine added later would have no place among the edges.
- **Host input** (W6): a machine's host input reaches it only from its own run; a machine
  that waits with no timer parks instead of blocking in the host loop; the runner wakes a
  machine whose input came and, when every machine waits, waits for host input itself
  (21.6).

```c
bool            uam_world_run(uam_world *w, uint64_t until_time);
uam_stop_reason uam_world_reason(const uam_world *w, unsigned i);
void            uam_world_set_end(uam_world *w, uam_world_end end);  /* _END_ALL, _END_FIRST */
void            uam_world_stop(uam_world *w, int64_t status);
bool            uam_world_stopped(const uam_world *w, int64_t *status);
int             uam_world_ended_by(const uam_world *w);
int             uam_world_caught_stop(const uam_world *w);
bool            uam_world_stop_pending(const uam_world *w, int64_t *status);
bool            uam_world_resume(uam_world *w, unsigned i);
bool            uam_world_step(uam_world *w, unsigned i, uint64_t insns, bool *done);
bool            uam_world_step_until(uam_world *w, unsigned i, uint64_t insns,
                                     uint64_t until_time, bool *done);
```

### 21.3 Cross-machine wires

A level from an output end in one machine to an input end in another, with a latency.

```c
/* A recorded join (4.7) across machines; the wire is a brick of the output's machine,
 * kind wire, type "cross-wire", named "<out brick>.<out line>" (a further one from the
 * same output ".2", ".3", ...). */
uam_status uam_wire_cross(uam_line *out, uam_line *in, uint64_t latency_ps);
uam_status uam_wire_cross_named(uam_world *w, const char *out, const char *in,
                                uint64_t latency_ps);       /* "a/uart0:irq", "b/pic:in3" */
uint64_t   uam_line_latency(const uam_line *out, const uam_line *in);
```

- **Delivery.** At sealing the output's signal gains a sink that, on a change, arms a
  timer in the receiving machine at the sender's world time plus the latency, converted to
  the receiver's ticks rounding up. At one tick of the receiving machine its own timers
  come first, whenever armed; then the cross wires' changes due there, by their time in the
  world, then the sending machine in the order created (decision 6), then the order made;
  then the link messages due there. A pulse is two changes. The wire is an edge of the
  lookahead graph from sender to receiver, so a change is never late and a waiting receiver
  is woken by it. No hub message: a change sent and delivered costs 48 ns, a message 80.
- **The level at sealing** is replayed to the input at once, as a level wire's is, before
  time begins; a change made while sealing runs reaches the input at once too. From the
  first reset on a change takes its latency.
- **Reset.** Neither machine's reset touches the wire. What the sender's devices drive in
  their reset travels as any change, a latency later; changes in flight to a machine that
  is reset arrive; the input is not handed its level again after the receiver's reset.
- **Fit.** Refused at sealing, naming both ends: a latency below one tick of the receiving
  machine; two ends of one machine (that is `uam_wire`); an input already driven, but one
  that takes many (a wired-OR's `in`, the reset requests), which then ORs across machines;
  an output also wired within its machine (a fan-out brick takes both). A path that names
  no line is refused when `uam_wire_cross_named` is called; a cross wire drawn while
  sealing runs (a seal op) is refused. Several cross wires from one output are allowed. A
  device a cross wire runs from or into cannot be removed.
- **State.** Changes in flight are the receiving machine's: one record `state/cross-wires`
  in its snapshot, for a machine a cross wire runs into, written always (the level each
  wire has handed its input, the changes in flight in order, the timer), so a machine
  without cross wires into it saves what it saved before.
- **Tools.** The receiving machine's line observers see what a cross wire delivers, and
  `uam_line_drive` holds its input as any input's.
- **Reset lines** are cross wires into the receiving machine's `reset` brick (`system`,
  `cpu`) or a reset domain's `reset` line (21.5).
- `UAM_LINK_LEVEL` stays the message kind for a line carried over a link to another
  process.

### 21.4 Shared regions: remote windows

*Section 14's first question: is an owner answering timed requests enough, or do some
boards need versioned pages so the owner can run ahead of a reader?* On the turn runner
the owner never needs to run ahead: the runner orders the turns, and bringing the owner up
to the time of an access costs about 35 ns. Versioned pages let an owner run ahead only so
that the owner and its readers can run at once, on two threads; their worth can only be
measured with the threaded runner, and they wait for it (decision 2).

| Option | What a reader sees | Cost per access (measured) | On threads |
|---|---|---|---|
| **owner caught up** (built) | the owner's memory as at the access's time | 62.7 ns with the catch-up (28.1 ns onto an owner that waits) | the pair runs in lockstep on that edge |
| timed request and reply, latency L >= 1 | the same at time + 2L; the reader's hart waits | two messages, about 170 ns, and 2L of guest time | parallel up to L; needs a hart state that waits for a reply |
| plain shared store across machines | the owner as at its last turn's end | none (inline) | not deterministic |
| versioned pages | exact for readers behind the owner | 31 to 390 ns per page per first write per turn, a lookup per read | the owner runs ahead |

```c
/* A recorded join: [base, base+size) of `reader` maps [owner_base, +size) of `owner`, a
 * space of another machine of the world. */
uam_status uam_space_map_remote(uam_space *reader, const char *name, uint64_t base,
                                uint64_t size, uam_space *owner, uint64_t owner_base,
                                const uam_map_attrs *attrs);
/* For a device of the reader's machine (a DMA engine): one catch-up for a whole block. */
uam_status uam_remote_read(uam_region *window, uint64_t off, void *buf, size_t len);
uam_status uam_remote_write(uam_region *window, uint64_t off, const void *buf, size_t len);
uam_status uam_remote_get_stats(uam_region *window, uam_remote_stats *out);
```

- **What an access does.** A window is a device region of the reader's space (a brick of
  the reader, kind device, type `remote-window`, named as the region), so it is never on
  the inline path and the reader's TLB never holds the owner's memory. An access first
  brings the owner's machine up to the access's world time: the runner runs it to the
  owner's first tick at or after that time, from inside the access, on the same thread,
  with everything of the owner at that tick excluded (its timers, cross-wire changes and
  link messages due there, and its instructions): an access at a tick comes before all of
  the owner's events at it. The owner runs to that tick as a turn would, so a delay slot or
  an instruction of several cycles may leave it past the tick; such an access is counted
  as `ahead`. A waiting owner that nothing woke and a stopped one are not run. The access
  is then made in the owner's space as a tool's access (`uam_bus_tool_read`/`_write`; the
  window little-endian, so either byte order sees memory order): a write marks the owner's
  pages dirty and drops its translations of them through the owner's own code-write
  subscribers, under the owner's page generations (the reader caches nothing of the owner,
  so the machine's counter is the right one). A bulk call is one catch-up and one copy
  (`uam_bus_dma_read`/`_write`, no master). A debugger's read of a window (`peek`) reads
  the owner without running it. `uam_remote_get_stats` counts reads, writes, catch-ups
  that ran the owner, accesses that found it past their time (`ahead`) and refusals.
- **The owner's lookahead.** Every window adds an edge of latency 0 from its reader to its
  owner: the owner never passes its reader's time. The edge alone is not exact: an access
  at the reader's time t lets the owner act at any time below t, so t must not pass what
  bounds the owner from every other machine. The runner keeps that bound per owner (its
  other in-edges at their act plus latency, what the hub holds for it, and along a chain
  the bounds of the owners it reads) and bounds the reader's grant by it; a stopped owner
  bounds nothing. What the owner sends back during a catch-up (a cross-wire change, a
  message) is due no sooner than the reader's grant, so it is never late.
- **Fit.** Sealing refuses, naming the windows: windows that form a cycle, and two
  machines with windows onto one owner (each catch-up would wait for the other reader).
  One reader may have windows onto several owners, and a chain (a reader of a reader) is
  allowed: a catch-up of the middle catches the last up from inside it. The owner's range
  must be wholly RAM or ROM (an alias of either counts): sealing refuses a hole, a device,
  ROMD or MMIO region and a device to be mapped over it, naming the window and what is
  there. After sealing the owner's map is held to it as it changes: a region of the owner
  enabled, disabled or moved (`uam_space_region_enable`, `_move`), an alias of a device's
  region (`uam_space_map_alias`) or an MMIO rule decoded in the range is refused as the
  call is made, naming the window, the map as it was (clean-up stage 4b; a rule or alias
  under memory of its priority or above throughout the range is placed). The call refuses a window onto its own machine
  and onto another world; the window is mapped before sealing and cannot be removed.
- **Data only.** A hart does not fetch from a window; a fetch there faults as a fetch from
  a device region does.
- **Nesting.** The catch-up is a run of one machine from inside a device access of
  another. W3's audit:

  | What | Per | In a nested run |
  |---|---|---|
  | origin provider (`uam_origin`) | thread | `uam_run_harts` saves and restores it |
  | JIT write-protection switch (`arena_write`) | thread | each write puts execute back; nothing spans the nested run |
  | run loop: current hart, stop state, `in_run`, time and instruction limits | machine | the owner's own; its limit set and put back around the catch-up |
  | JIT context, arena, block caches, tcache reaping | machine | the owner's; the reader's reaped only when it is not in a run |
  | reader's clock mid-block | machine | the JIT brings `icount` up to date before a device access, so the access's time is exact |
  | the reader itself | machine | marked busy: running it (`uam_machine_run`), and taking or restoring its snapshot, refused |
  | the owner already in a run (an access from inside the owner's own run, through a device of the owner calling back into the reader) | machine | the catch-up refused, the access faults, logged once per window |
  | timers, inboxes, the hub | machine / world | the owner's own; deliveries to the reader land after its turn |
  | `uam_world_stop` from inside a catch-up | world | ends the reader's turn, as any stop |
  | the owner stopping in a catch-up | world | the run ends at once (`uam_world_caught_stop`), naming the owner |
  | the monitor and gdb | world | a stop in a catch-up ends the run for them (21.6) |
  | the fuzz harness | world | the catch-up's run marks the owner reached (21.8) |

  The nested run needed nothing of `handles.c`, `src/core/bus.c` or `src/exec/run.c`. No
  fallback was needed. A device of the owner that resets the reader (`uam_machine_reset`,
  `uam_machine_perform_reset`) from inside a catch-up is refused, logged, the reader
  untouched (clean-up stage 4b): the reader is inside an instruction then, and a reset
  deferred to the catch-up's end would land inside it still; a refusal is the same at every
  cut. A cross wire into the reader's reset line reaches it at its own time.
- **Snapshots and reset.** The window holds no state: each machine's memory is in its part
  of the world's snapshot (21.7), which restores owner and reader together with their
  turns; either restored alone is refused, and so is the world's snapshot taken or
  restored inside a catch-up. A reset of either machine touches nothing of the other, and
  the window stays.
- **Not built:** plain shared stores across machines (`uam_space_map_shared` keeps its
  refusal; if ever built, page generations must come from the store's own counter, not
  the machine's); versioned pages; requests with a reply message.

### 21.5 Reset and names

- **A world reset is not built.** The draft's `uam_world_reset(w)` (a system reset of
  every machine, in creation order, between turns) has no caller and was not written: a
  program resets a machine with `uam_machine_reset` between runs, and the monitor's `reset`
  acts in one machine, the client's selected hart's (`hart b/hart0`, then `reset`), or in
  the domain it names (`reset b/DOMAIN`); `reset` with neither is refused with the
  machines.
- **A reset across machines** is a cross-machine wire into the other machine's `reset`
  brick or a reset domain's `reset` line (16.5, 16.9). Domains stay of one machine. Power
  domains stay out (16.9).
- **Names** (decision 10). 16.9's grammar takes the machine everywhere:

  ```
  [MACHINE/]BRICK[:END]      MACHINE required where the world has several
  hart=[MACHINE/]NAME        space=[MACHINE/]NAME        machine=NAME (the runner's)
  ```

  The resolver (`uam_name_sel`, `name.c`) is unchanged; `machine=` is the runner's: an
  option's machine is its `machine=` item, else the machine part of its `hart=` or
  `space=`, and the two must agree. Where the world has several machines no tool guesses
  one: a name without its machine is refused with the list. Where it has one, every
  command line that worked before works unchanged, and `machine=` must name its machine
  (`main` on the reference boards).
- **Output** names the machine where the world has several: every line a machine's
  traces, logs and `-d` write is headed `MACHINE: ` (a line-prefixing stream per machine,
  `src/runner/prefix.c`), the hart named inside as on a board of one; the runner's own
  lines `uam-run: MACHINE: `. The origin records and `--log-stamp` are unchanged. A world
  of one machine prints what it printed.

### 21.6 The tools on a world

**`uam-run` on a board of several machines** (W5; `src/runner/runner.c`, `run_world`).
The board's machines are built, sealed and run with `uam_world_run` under
`UAM_WORLD_END_FIRST` when there are several, with `uam_machine_run` when there is one
(the path before step 8, byte for byte). A board of several machines in the tree lives in
`tests/boards/` and is registered by `build/tests/uam-test-run` only (21.11; the owner's
rule on where boards go, 21.15 decision 13).

- **What a board takes by machine.** Images by name (`--image MACHINE=PATH`, which the board
  reads with `uam_board_config_image(cfg, "a")` and places with `uam_machine_add_image`);
  the IMAGE operand, `--raw-base` and `--entry` are refused, naming the machines. A
  machine's console is `--console MACHINE/SPEC`, the world's backend `/MACHINE.console`
  (a plain `--console SPEC` is refused); its network ports `--nic MACHINE/PORT=SPEC`, the
  backend `/MACHINE.PORT`; its options `-o MACHINE/KEY=VALUE`.
- **Host input** (W6). Consoles and network ports the host reads from a descriptor
  (`stdio`, a pty, a socket, a host interface, `udp:`) are taken. A machine's input
  reaches it only from its own run, at its time: the host loop's seat of each machine
  services that machine's sources (and those of no machine), and marks another machine's
  run state (`uam_run.host_input`) when its source has input waiting; between turns nothing
  is serviced. A waiting machine with no timer parks (its idle returns instead of blocking
  in `poll`); the runner wakes a machine whose input came and, when every machine waits,
  asks the host loop to wait for host input (`uam_world_set_host_wait`, internal; none for
  a world without host input, so no per-turn cost). The woken machine first skips to the
  world time of the machine furthest on: input comes from outside world time, and its
  answer reaches the others no sooner than where they stand. A stop the world asked for is
  seen by an idle machine before it skips (`uam_world_turn_ending`). Two machines'
  consoles on stdio are refused (one stdin). A run fed from a pipe or a socket is as
  deterministic as its input's arrival; scripted consoles (`string:`, `script:`,
  `file:,in=`) have no host descriptor and stay deterministic.
- **Per machine**, through `machine=NAME` or the machine part of `hart=`/`space=`: `-t`,
  `--break`, `--log-pc`, `--on`, `--on-file FILE,machine=M`, `--guard`, `--watch`,
  `--dump-mem`, `--history`, `--mmio-rule`; `--quantum`, `--caches` and `--map` in the
  machine named, in every machine when none is. A symbol is looked up in that machine's
  image. Every machine: the backend options (`--jit`, `--no-chain`, `--no-opt`,
  `--no-verify`, `--block-insns`), `--max-stall`, `--virtual-time`, `--trace-file`,
  `--trace-range`, `--trace-mmio-range`, `--trace-after`, `--log-stamp`, `-v`, `-s`, `-d`,
  `--state-digest`.
- **Refused on a world, naming the option:** `-n` and `--max-ticks` (an instruction or tick
  count of one machine is no bound of a world: `--max-time`), `--ram`, `--uart-input`,
  `--unknown-mmio`, `--mmio-input`, `--snapshot-at` (a world's snapshot is refused inside
  a turn), `--guard-returns`, `--return-ok`, `--backtrace`, `--link`, `--link-name`,
  `--link-tick-hz`, `--link-stop-at`, `--realtime`, `--monitor-script`, `--monitor-log`,
  and outside a fuzz run the coverage options, the fuzz options and an extension's options
  (a fuzz run takes them, 21.8); `--max-time` together with `--gdb` or `--monitor` (the
  monitor's `run-for` runs for a time); `--gdb` and `--monitor` together, as on a board of
  one.
- **Stop and status** (decision 8): the run ends at the first machine that stops by
  request, fault, guard, breakpoint or rule, first in world time (21.2). The closing lines
  come last: every other machine where it stands (`waiting`, `running`, or why it stopped,
  with its world time), then the one that ended the run; the exit status is that
  machine's, as on a board of one (its firmware's status, 127 a breakpoint or rule, 129 a
  guard); 124 at `--max-time` (`uam-run: world: time limit`), 130 after SIGINT or SIGTERM
  (`uam_world_stop`), 125 when no machine can go on.
- **`-d`, `--state-digest`, `--stats`:** every machine, in creation order: `-d` prints each
  machine's harts, every line headed `MACHINE: `; `--state-digest` a digest per machine and
  one for the world (21.7); `--stats` a line per machine (blocks, exceptions, interrupts,
  idle ticks, its clock, its instructions) and one for the run with its world time. The
  world's turns, catch-ups, cross-wire changes and messages are not counted.
- **Snapshots:** `--save-snapshot` and `--load-snapshot` take and load the world's snapshot
  (`uam_world_save_snapshot`, `uam_world_load_snapshot`, 21.7); a run loaded from one saved
  at `--max-time` goes on as the run would have.
- **`--max-time TIME`** bounds the run in world time (it takes a unit, `2ms`); on a board of
  one it bounds the machine's clock's time.

**gdb** (decision 11; W6, `uam_gdb_serve_world`). `--gdb MACHINE/PORT` gives a machine its
stub (a machine of harts of several kinds takes PORT, PORT+1, ... as on a board of one,
the runner naming which is which); the user names each machine's port. All-stop: the world
runs while every stub still taking part has a client that let it go on (continue or
step), so one client's `continue` alone runs nothing. A breakpoint, watchpoint or guard of
any machine, or a client's Ctrl-C (its socket watched through the host loop while the
world runs), stops the world between two turns: the run is `UAM_WORLD_END_FIRST`, so the
machines behind the stopped one run up to its time first, and the stopped machine's stop
is taken back (`uam_world_resume`) when the world goes on. Every client hears a stop: the
one concerned its own (`T05 swbreak`, a watch, `T02` for its Ctrl-C), the others `T00` at
their thread. A step runs `uam_world_step` until the stepping thread's machine has retired
one instruction of that thread, the others taking their turns as in any run. A client
that detaches lets its machine go; a kill ends the run for all (`X09` to the others, exit
130); a machine that stops for good ends the run (`W` with its status to every client). A
stop inside a catch-up is shown and the next resume ends the session. gdb's `monitor CMD`
and gdb's multiple inferiors on one connection are not offered.

**The monitor** (W6, `uam_monitor_create_world(w, host, cfg)` beside an unchanged
`uam_monitor_create`). One monitor runs over the world: its clients, ways in and run
control are the world's, and a machine's monitor per machine
(`uam_monitor_machine_monitor`) runs the commands acting in that machine. A command names
its machine with `hart=MACHINE/HART`, `space=MACHINE/SPACE` or a first argument
`MACHINE/NAME` (`bricks`, `dev`, `lines`, `ports`, `irq`; `send`, `expect`, `tap`, `input`
take the prefix off), else acts in the machine of the client's selected hart (`hart
MACHINE/HART`); naming none, two, or one not there is refused with the machines. The
world's own commands: `help`, `json`, `hart`, `status` (each machine's world time, count
and harts; the machine that stopped or ended the run), `stop` (between two turns; it also
ends a wait of every machine for host input), `cont`, `wait`, `quit`, `step [N]
[hart=MACHINE/HART]` (`uam_world_step`), `run-for TIME` (world time, in picoseconds),
`snap` (the world's snapshots, named and in files, only while stopped). A breakpoint, guard
or rule of any machine stops the world (reason `MACHINE: break N`), and `cont` takes that
stop back. A stop inside a catch-up ends the run (`caught: yes`): `cont` and `snap save`
are refused from there, `snap load` brings the world back. `until` is refused (a
breakpoint and `cont` do it); there is no `turns` command (grants are not shown, `status`
gives each machine's world time); `bricks` lists a machine's bricks and the world's
backends, not the cross-machine connections. Ctrl-A m on a world's stdio console is not
offered; `--monitor stdio` is refused where a machine's console is on stdio.

**Traces:** placed per machine, every line headed `MACHINE: `; `-t link` taps the machine's
node in the world. The draft's `wire` and `remote` lines of `--trace link` (a cross-wire
change, a window access) are not built.

**Rules** (`--on`) act in their own machine; the action of a rule cannot reach another
machine.

**Pacing:** `--realtime` is refused on a world of several machines, which runs on virtual
time; the host loop's pacing still counts one machine's ticks.

### 21.7 Snapshots of a world

*As W4 built it (`src/machine/snapshot.c`, `include/uam/snapshot.h`).*

**Format version 5, one format for every snapshot** (decision 9):

```
"UAMSNAP\0", u32 version (5), u32 flags (0)
str board, u32 machine count, u64 world time (the least of the machines', world units)
u64 world state length, world state stream     (a world of several machines: one record
                                                 "turn/NAME" per machine in the order
                                                 created: done, parked, the reason, the
                                                 messages received and not yet seen;
                                                 a world of one machine: empty)
per machine, in creation order:
    str machine, then the body of format 4 from its brick list to its regions
u64 checksum of every byte before it
```

- **A world of one machine** writes a count of 1 and an empty world state: its file is the
  file `uam_snapshot_save` writes of its machine, byte for byte, and its digest is its
  machine's. No record of a machine's state stream moved, and the gate's digests did not
  either. A machine's snapshot saved alone is that file; `uam_snapshot_load` reads a file
  of one machine and refuses one of several, naming the count. A machine's part of a
  loaded world's file carries the world's time, which `uam_snapshot_save` of it writes in
  its header.
- **The turns are the world's** (the records `turn/NAME`, holding what the runner cannot
  make again: done, parked, the reason, the messages received and not yet seen; the times,
  acts and grants are made again by the next `uam_world_run`). **What is in flight stays
  the receiving machine's**: a link message in its node's record, a cross-wire change in its
  record `state/cross-wires`. Both are timers armed on the receiving machine's clock, which
  only that machine's stream saves and arms again (a take refuses an armed timer no record
  of its machine saves). A window holds nothing.
- **Taking** happens between two runs of the world: a world of several machines refuses it
  inside a remote window's catch-up (naming the reader and the owner), inside a turn of
  `uam_world_run` and while a machine is in a run; a world of one machine is as its machine
  (a pc hook may take it). A take refuses machines that name different boards. Each
  machine stands where its turns ended, at its own world time; two machines are within a
  lookahead of each other only where they share an edge and both run: a machine with no
  in-edge runs to `until` in one turn, a stopped one stays where it stopped, a waiting one
  where it began to wait. A tool that wants every machine at one time runs the world to it
  first.
- **Restoring** checks, before anything changes: that the snapshot's machines and the
  world's match by name (clean-up stage 4b, `927bc35`: the order either was created in does
  not matter; a machine on one side and not the other is refused, the line naming it; a
  world of one machine takes a machine of another name), then each machine as a machine's
  restore checks it (the line names the machine). Then every machine goes back, then the
  turns; a stop asked of the world after the snapshot is dropped. Ties between machines
  still go by this world's creation order, so a world created in another order runs on as
  that world runs: a cross wire's change in flight names its sender by its index, which the
  restore turns into this world's. The hub keeps nothing of a run but what an arbitrated
  bus holds, and that is the world's state (clean-up stage 4b, `91261c9`): the world
  state's record `held` (bus, member, port, time, key, flags, kind, sender, sequence and
  data of each message, sorted so that the record does not depend on how runs were cut),
  written only while the hub holds one, so format 6 is unchanged for every other world;
  a restore puts the hub's held messages back as the snapshot had them, the nodes staying
  attached, no port seeing its link go down and up. **A restore
  into one machine of a world of several is refused** (`uam_snapshot_restore`, naming the
  machine and the world's call): owner and reader are restored only together, with their
  turns. A machine's own snapshot may still be taken there (its digest).
- **Partial restores** (W7, `uam_world_snapshot_restore_changed`): a machine whose baseline
  the snapshot's part is and that nothing reached since is left as it stands. Reached
  means: its turn or a catch-up ran it, a cross wire's change was put in flight to it, a
  message reached its node, a remote window wrote its memory, the runner skipped its clock,
  or it was reset; and (clean-up stage 4b, `daa084c`) every change made from outside a run
  through ember's calls: a direct `uam_machine_run`, a memory or register write (the
  tools', gdb's, the monitor's, the rules engine's), a read of a device, a region moved or
  enabled, a ROM device's mode or backing, a line driven, a clock node set, a reset domain
  pulsed, a hart's steal, host input into a stream one of its devices took, a message sent
  or injected. Each marks the machine with one flag store, nothing on the per-block path.
  A board's host code that changes a device itself between runs calls
  `uam_machine_note_changed(m)` (or its caller restores whole). The hub's held messages
  go back whole.
- **Digest:** a world of one machine's is its machine's; a world of several hashes each
  machine's digest in the order created, then the world state.
- **Calls:** `uam_snapshot_take(m)` and its kin stay the per-machine part; the world's are
  `uam_world_snapshot_take`, `_restore`, `_restore_changed`, `_save`, `_load`, `_digest`,
  `_free`, `_forget`, `_nmachines`, `_machine` (a machine's part, for its digest, info and
  list), `_time`, and the one-shot `uam_world_save_snapshot`, `uam_world_load_snapshot`.
- **Older files** are refused with one line, as every format change before (`the file is
  from an older ember (format version 4; this one reads version 5)`); no migration. A
  `--fuzz-snapshot` file is made again once, as its fingerprint holds the ABI.
- **Measured** (`wbench wsnap`, `tools/xbench.sh --world`; four RV32 machines, against the
  same four each in a world of its own): take 1.02, restore 1.02 apart; take 1.03, restore
  1.02 on one bus of the hub (bar 1.1). The file is the sum of the machines' files, 20
  bytes more (the count, the time, the state's length) and a turn record of about 30 bytes
  a machine.

### 21.8 Fuzzing a board of several machines

*Section 14's second question: every machine restored, or one under test?*

| Option | Right when | Cost per exec | Needs |
|---|---|---|---|
| **one under test, the others live, the machines a run reached restored** (built) | always | + what the others run; + 0.6 to 3.8 us for each further machine reached | world snapshots, partial restores, a machine under test |
| one under test, the others' messages replayed from a baseline run | the others never react to the input | none beyond the target | a recording of the baseline, a check on every exec that the target sends what the baseline sent, a fallback when it does not |
| keep refusing (a link port as the input) | the usual case before step 8 | none | nothing |

The figure that decided: restoring a further machine that did nothing costs 0.61 (arm-ref)
to 3.77 us (x86_64-ref), against 6.7 us for an exec of the rv32 fuzz target. Built, the
target beside an idle rv32 peer runs at 0.95 of the target alone (0.65 when every input
restores the whole world, the cost W7's partial restores removed).

- **The machine under test.** `uam_fuzz_create(m, cfg, err, errlen)` takes it; in a world of
  several machines the harness takes a world snapshot at the begin pc and, before every
  input, restores the machines something reached since (21.7). An iteration runs the
  world (`UAM_WORLD_END_FIRST`, `uam_world_step_until`) until the machine under test
  reaches an end pc, stops, retires its instruction budget, or the world reaches the
  iteration's bound in world time (`uam_fuzz_config.iter_time`, by default the time the
  budget takes on the target's clock): a timeout while it runs, a hang while it waits, as
  is every machine waiting.
- **Boundaries, oracles and limits** (begin and end pcs, crash pcs, exception classes,
  guards, redzones, the guarded heap) are the machine under test's; another machine's
  crash pcs and exception classes are refused. Another machine's stop is the oracle: any
  stop first in world time but a finish (request or halt with status 0) ends the input
  with a verdict of its own, `UAM_FUZZ_CRASH_PEER` (`crash-peer machine=NAME (REASON,
  status=N) pc=... detail=...`, exit 27), whose detail is
  `UAM_FUZZ_PEER_DETAIL(index, reason, low)` (the machine's index + 1 in the top byte, its
  stop reason, its status or pc). To a brain it is `ORACLE` with that detail, whose top
  byte keeps the identities of a peer's stop and the target's own crashes apart.
- **Input routes** are the machine under test's (`MACHINE/route` of it is its route); a
  route into another machine, and a `mem:` route in its memory, are refused: on the turn
  runner an input put into a machine that waits does not wake it (only timers, messages,
  wires and host input do). The target's firmware hands the input on over the links.
- **Coverage** (decision 12): the machine under test's map; the others pay no
  instrumentation. One map over several machines (`--cov-machines`) is not built.
- **Needs:** `UAM_NEED_RESTORABLE` and `UAM_NEED_SNAPSHOT` over the world, as on one
  machine. The harness no longer asks for `UAM_NEED_ONE_MACHINE` (removed in clean-up
  stage 6: no tool asks for it).
- **`uam-run`** (W7): the machine part of `--fuzz-begin`'s `hart=` names the machine under
  test (or, with a boundary file, `--fuzz-input MACHINE/ROUTE`); every fuzz, coverage and
  extension option, `-n`, `--mmio-input`, `--guard-returns`, `--return-ok` and
  `--backtrace` act on it, and `--mmio-rule`, `--caches` and `--quantum` go to the machine
  they name before sealing. Symbols resolve in the target's image. `--fuzz-snapshot` saves
  and loads the world's snapshot (its fingerprint holds the command line, every image and
  the ABI). Refused on a fuzz run of a world: consoles that take host input and `--nic`
  (what the host sends would reach a machine outside the input and the snapshot), an option
  naming another machine, and what a world refuses anyway (21.6); `--gdb`, the monitor and
  `--save-snapshot` as on a board of one. The summary adds the peer crashes and the
  machines restored and left as they stood.
- `uam_fuzz_info` names the machine under test's ISA; the campaign protocol does not
  change. A node connected to a hub of another process stays refused.
- **Replay** is not built. It is reopened when a board's other machines cost more than
  half of its exec under the harness, with a divergence check as its first test; an idle
  peer costs 5 % of an exec, a live one what it runs.

### 21.9 What step 8 leaves the threaded runner

The turn runner stays one thread. The in-process hub still delivers from the sender's
turn, and cross wires arm a timer in the receiver from it; both are what step 9 replaces
with its atomics. A remote window makes its reader and owner run in lockstep on any
runner: step 9 decides between requests with a reply and versioned pages for windows that
must run in parallel, with its own measurements. The lookahead graph of 21.2 (its groups
and the owners' bounds) is what step 9's grants are computed from. Host input reaches a
machine only from its own run, which a thread per machine keeps. *(What step 9 did with
each of these: 22.4, 22.5 and 22.15.)*

### 21.10 What must not move, and the bars as measured

**Must not move, in any stage:** every row's console, `-d` output and state digest
(`tools/identity.sh base REF`) and emitted code (`tools/identity.sh code REF`): no row of
the table is a world of several machines, and none moved; the logs of `test_link`'s and
`test_world`'s exact worlds (which word arrives at which tick) and the process link tests
(`tests/link/link-check.sh`, exact: the guests' last lines and `--trace link`); every
record of a machine's state stream; the speed of a default board: `tools/xbench.sh
--per-kernel --times` and `--os` within noise, the fuzz throughput A/B on `rv32-ref` within
2 %. The snapshot file moved once, at W4, to format 5: the file of every machine grew by 20
bytes of header; no digest and no record of a machine's stream moved. Single-machine
xbench stayed within 1.7 % of the base on every guest (W6); the one-machine fuzz A/B was
1.004 (W4), 1.007 (W5), 1.005 (W6) and 0.991 (W7, against `e84a27c`).

**The bars** (a stage that missed one would have stopped, 21.13), measured with the study's
shapes (`tests/bench/wbench.c`, `tools/xbench.sh --world`), JIT, interleaved, medians; the
last column is `653ad3b`'s, measured for this record:

| What | Bar | Study (before step 8) | Final |
|---|---|---|---|
| two busy machines, lookahead 4096 instructions, against one machine running the same instructions | 1.10 | 1.05 (through the hub) | 1.04 |
| the same, lookahead 1024 | 1.25 | 1.20 | 1.13 |
| 16 busy machines, lookahead 1024, against the same on free turns | 1.5 | 100 (15.7 s against 0.16 s) | 1.16 (109 ms against 94) |
| a cross-wire change, sent and delivered | 100 ns | (a message: 85) | 48.3 ns (a message: 80.2) |
| a remote-window access, the owner caught up | 100 ns | 55 (stand-in) | 62.7 ns (28.1 onto an owner that waits; worst cases 66.4, an owner of two harts, and 128.1, a chain of three) |
| a world snapshot's take and restore against the sum of its machines' | 1.1 | | take 1.02, restore 1.02 (four machines apart); take 1.03, restore 1.02 (on one bus) |
| fuzzing the rv32 target with one idle rv32 peer, against the target alone (executions per second) | 0.8 | 0.88 (restore cost alone) | 0.95 (0.65 restoring the whole world every input; 0.84 joined to the peer as `pair-test` joins) |

**Free turns**, the 16-machine bar's denominator: the same 16 machines with no link
between them, run in turn by the bench itself (`wbench freen`), each `uam_machine_run` for
a slice of the lookahead's instructions, the machines in creation order. The study's free
figure was the hub's `free` mode, which a world no longer has (decision 5).

Other figures of the final run: a turn between two machines 20.0 to 25.1 ns (the study's
41); 2, 4 and 8 machines 1.00, 1.02 and 1.06 of free turns; the fuzz target alone 471 800
executions a second, asking a live peer every input 142 900.

### 21.11 Tests

- **`test_world`** (W1): grants from the lookahead graph, ties in creation order, a machine
  with no edge running to `until`, a machine that stops holding nobody back, the first stop
  in world time under `UAM_WORLD_END_FIRST`, `uam_world_stop` from a device and between
  runs, a waiting relay, cut runs giving the same logs, a 16-machine smoke run under a time
  bound, `uam_machine_new` after sealing refused.
- **`test_cross_wire`** (W2): level and edge-sensitive sinks across machines at unlike
  clock rates; the tick of delivery; several changes at one tick in order; changes in
  flight through a snapshot; the refusals (latency below a tick, one machine, an input
  driven twice), each naming both ends.
- **`test_remote`** (W3, W6): an owner writing its time to a word every tick and a reader
  that reads, through a window, its own time back; writes through a window dropping the
  owner's translations; the bulk calls; a fetch from a window faulting; cycles and two
  readers of one owner refused; a catch-up into a machine in a run refused; through a world
  snapshot; interpreter and JIT; the tools' calls (`uam_world_resume`, `_step`,
  `_caught_stop`).
- **`test_world_snapshot`** (W4): every snapshot through format 5, a world's take and
  restore, the checks before anything changes, the refusals, digests unchanged.
- **The test boards** (W5, decision 13; `tests/boards/test_boards.c`, registered by
  `uam-test-run` only): `pair-test`, two RV32 machines `a` and `b`, each `rv32-test`'s
  machine (the message port `msg0` on the bus `words` at 20 us, a doorbell `bell` whose
  output rings the other machine's over a cross wire of 1 us, `b`'s 64 KiB window onto
  `a`'s RAM at `0x80F00000`; `-o join=none` leaves every join between them out, `-o only=a`
  builds `a` alone), running `tests/firmware/pairtest.c` (built as `pairtest-a.elf`,
  `pairtest-b.elf`) or `linktest.elf`; and `rv32-mips-pair-test`, an RV32 `rv` and a
  big-endian MIPS32 `mips` at 80 MHz (`tests/firmware-mips/pairtest.c`). Their rows are not
  in the identity table (the base commit's runner cannot run them); `world-run` and
  `world-hub` hold them.
- **`world-run`** (W5): the exchange, the variant, names, refusals, a board of one, the
  first stop (a breakpoint, a guard, a rule in the second machine), a world snapshot saved
  at `--max-time` and loaded, three repeated runs on each backend.
- **One process against several: `world-hub`** (W5): the test board's `--trace link`,
  consoles, closing lines and `-d` equal those of two `uam-run` processes on an exact
  `uam-link-hub` as W0 recorded them (`tests/link/hub-trace.sh`, `hub-trace.ref`: the
  words scenario through `msg0`, the frames scenario through each machine's `net0` on a
  link port of the world), on the interpreter and the JIT; as `uam-run` ends at `a`'s stop,
  `b`'s end comes from a second run loaded from the world's snapshot saved there.
- **`world-input`, `world-monitor`, `world-gdb`** (W6): scripted consoles repeated alike, a
  pipe-fed console waking its machine beside a waiting or a busy one
  (`tests/firmware/echotest.c`); the monitor's machine parts, all-stop at a breakpoint,
  step, a world snapshot saved and loaded, stops while a machine and while every machine
  waits for host input; a stub per machine on `pair-test` and `rv32-mips-pair-test`
  (continue rule, breakpoints both ways, step, detach, Ctrl-C, kill). `a324b36` (W8) made
  their ports unshared across parallel runs.
- **`world-fuzz`, `world-fuzz-run`** (W7): `tests/firmware/fuzzpair.c` (a target that asks
  its peer over a cross wire and a remote window; a planted bug only the two reach
  together; a poison question that stops the peer); `test_world_fuzz` (the verdicts, the
  peer's, an input's verdict and map whatever ran before it on both backends, partial
  restores against the begin snapshot's digest, coverage of the target alone, the
  refusals) and `world-fuzz-run` (`uam-run`: replays, `--fuzz-snapshot`, a campaign of the
  brain finding the planted bug in under 3000 executions, the refusals, a board of one).
- **Benches:** `tests/bench/wbench.c` (the study's shapes, `wire`, `window`, `catchup`,
  `chain`, `wsnap`, `fuzz`) and `tools/xbench.sh --world`; `world-smoke`, a 16-machine
  run.
- Every new fit rule has a test that the refusal fires and names both bricks (8.3).

**Guest-visible changes: none,** in any stage, on any board of one machine.

### 21.12 Stages

**Landed one at a time on main,** each gated against the commit it started from, each
closed by at most one ABI version; measurement first, the model before the tools, a
checkpoint between them. Order as landed: W0 to W3, the checkpoint (no contract of 21.2 to
21.4 had changed and no bar was missed), W4 to W8. **Every
stage passed:** `meson compile -C build`; `meson test -C build`; `tools/identity.sh base
REF` and `code REF` identical; `test_link`'s and `test_world`'s exact logs unchanged;
21.10's bars; the default bench and the fuzz A/B.

| Stage | Commits | ABI | What it changed, and where it departed from the plan |
|---|---|---|---|
| **W0. Measurement and pins** | `7ae7b49` `tests/bench/wbench.c` and `world-smoke`, `dee07ee` its beacons, `80acd8c` `xbench --world`, `757794d` `tests/link/hub-trace.sh` and `.ref`, `61344b2` the decisions | | The figures matched the study's within noise. |
| **W1. Time in the runner** | `0122e97` a machine after sealing refused, `8896627` the runner (the graph, the grants, the turns, `uam_world_stop`, `_set_end`, the times, the turn record), `e9fff06` a node's snapshot without its hub's progress (the `--state-digest` defect of a process hub), `fd2fe7b` docs, `1f34138` the record | 67 | Edges kept as groups; a waiting machine acts when a message can first reach it; the turn record in each machine's stream until W4; `UAM_NEED_ONE_MACHINE` kept; a port of latency 0 refused (21.14). 16 machines 1.18 against free turns, two machines 1.03 (4096) and 1.13 (1024). |
| **W2. Cross-machine wires** | `486572f` the cross wire (`uam_wire_cross`, `_named`, `uam_line_latency`, the record `state/cross-wires`, the refusals) and `test_cross_wire`, `292dde1` `wbench wire`, `c30950e` docs, `8feebdd`, `2f6400b` the record | 68 | One record per receiving machine, written always; the order at one tick; no reset of the wire (21.14). A change sent and delivered 47.8 ns. |
| **W3. Remote windows** | `7c8b708` the window (`uam_space_map_remote`, `uam_remote_read`, `_write`, `_get_stats`; the edge and the owner's bound; the catch-up; the refusals), `a1ac64a` `test_remote`, `f6ae8c7` `wbench` on the real window, `5d0870a` docs, `fd00166`, `5d8ad4a` the record | 69 | RAM or ROM of the owner only; two readers of one owner refused; the owner's bound beyond the edge; the access as a tool's (21.14). 62.5 ns with the catch-up; the nested run needed nothing of `handles.c`, `bus.c` or `run.c`. |
| **Checkpoint** | | | No contract of 21.2 to 21.4 changed, no bar missed. |
| **W4. World snapshots** | `036e1fe` the world's snapshot (format 5 for every snapshot, `uam_world_snapshot_*`, the turns `turn/NAME`, the refusals, a machine of a world of several restored alone refused), `d7bc049` `test_world_snapshot`, `07001b4` `wbench wsnap`, `cd42daa` docs, `2a593ea` the record | 70 | Machines matched in the order created; the hub detached only when it holds a message; taking enforced between runs (21.14). Take 1.02 and 1.03, restore 1.02 and 1.01 of the sum of the machines'. |
| **W5. `uam-run` on a world** | `351418a` the runner (`run_world`, `machine=`, the machine part, each option's treatment, the refusals, the closing lines, world snapshots, `--max-time`, `src/runner/prefix.c`), `c2ee1cf` the test boards and their firmware, `b509014` `world-hub` and `world-run`, `e4bb4fc` docs, `e84a27c` the record | | No ABI change; the test boards in `tests/boards/`; many options refused rather than carried; output headed `MACHINE: ` (21.14). |
| **W6. The monitor and gdb on a world** | `c867bbf` W5's use after free at the end of a run of one machine with `--link`, `7f61f9b` `UAM_WORLD_END_FIRST` at the first stop in world time, `8830cf3` host input, `a155783` the turn runner's tool calls (`uam_world_resume`, `_step`, `_caught_stop`, `_stop_pending`), `3d4bfe3` the monitor over a world and a gdb stub per machine, `world-monitor`, `world-gdb`, `66e5fe6` two sanitizer findings in the monitor tests, `8fc0952` docs and the record | 71 | Host input taken (W5 had refused it); `--gdb MACHINE/PORT`; no `turns` command, `until` refused; a stop inside a catch-up ends the run (21.14). Single-machine xbench within 1.7 % of the base on every guest. |
| **W7. The fuzz harness on a world** | `73dea3b` partial restores, `uam_world_step_until`, `uam_machine_world_span`, `f39e09c` the harness on a world (`UAM_FUZZ_CRASH_PEER`, `tests/firmware/fuzzpair.c`, `test_world_fuzz`), `d194327` `uam-run` fuzzing a board of several machines (`world-fuzz-run`), `b307439` `wbench fuzz`, `653ad3b` docs and the record | 72 | Partial restores rather than every machine; routes of the target only; no prefixed oracles, the peer's own verdict; the world's time bound (21.14). Fuzz beside an idle peer 0.94 to 0.95 of the target alone. |
| **W8. Docs and the record** | `a324b36` the gdb and monitor tests' ports, then this section, `TODO.md`, `docs/world.md` and the other documents, the skills | | `world-gdb` failed about one run in a hundred under load: its port came from the clock, and two parallel runs took the same ports; the stub was not at fault. |

### 21.13 Risks, and what became of them

- **Nested runs.** The catch-up runs a machine from inside another's device access. W3's
  audit (21.4) found nothing per thread or per run that needed a change; the fallback (end
  the reader's block and turn to the owner) was not needed. A device of the owner that
  resets the reader from inside a catch-up is refused (clean-up stage 4b, 21.4).
- **The turn sequence moved in W1.** Grants computed by the runner cut turns where the
  hub's did not; nothing a guest observes moved: the exact logs of `test_link`,
  `test_world` and link-check stayed identical.
- **The tools' meaning on a world** (gdb all-stop with machines at unlike times, a monitor
  `step` that runs other machines): written down per tool (21.6) and tested on the test
  boards. At a tool's stop the machines behind the stopped one stand at its time, those
  ahead where their turns were cut: a pause point of the world, not one instant of it.
- **The snapshot file moved for every board** in W4: no digest moved; a `--fuzz-snapshot`
  file is made again once, as its key holds the ABI.
- **One consumer.** The test boards are the only users of cross wires and windows; both are
  built at their smallest (a level, data only), and what they leave out is listed (21.17).
- **Default boards** saw none of it: every new path is behind a world of several machines
  or a placed brick, and the identity gate, the bench and the fuzz A/B held at every
  stage.

**A stage would have stopped and come back to the owner** when a row of the identity gate
or the emitted code moved, an exact log of `test_link`, `test_world` or link-check moved, a
bar of 21.10 was missed, the equivalence test differed, the nesting audit found state that
could not be made safe, or a contract of 21.2 to 21.4 had to change. None did.

### 21.14 Departures, gathered

**From sections 4, 5, 8 and 16 as written:**

- **4.6, "`uam_world_run` needs every machine of the world to have a link port":** every
  machine takes part; one without a cross-machine edge runs to `until`.
- **4.9, "a snapshot is of one machine; a snapshot of a world at one virtual time comes
  with step 8":** format 5 for every snapshot, of a world; its machines stand where their
  turns ended, at one time only when the tool runs to one; the turns are saved.
- **4.9, "the machine's name is written and not compared":** compared in a world of
  several machines, in the order created.
- **5.5, "between two machines a wire ... is delivered as a timed message (5.7)":** a timer
  armed in the receiving machine, with the delivery rule of a message, and no message.
- **5.7, "an edge's latency is the lookahead":** a remote window is an edge of latency 0
  from its reader to its owner, and the owner is caught up.
- **5.7, "ties resolve in (time, machine name, sequence number) order":** creation order
  (decision 6), as sealing orders everything else (4.7).
- **5.7's shared region, "a timed request answered by the owner at the request's time":**
  the request is the access itself, answered by bringing the owner to its time; no message,
  no latency; data only. "A bulk transfer is one request" holds (`uam_remote_read`,
  `_write`).
- **5.7's boundary rule, "a latency of at least a few thousand instructions":** that is the
  figure for another process. In one process a turn costs 20 to 25 ns: a lookahead of a
  thousand instructions costs 13 % on the fastest guest, a few thousand under 5 %.
- **5.10, "a world holds ... the ports and wires between them":** a cross wire is a brick of
  its output's machine and its changes in flight are the receiver's; the world holds the
  lookahead graph and the turns.
- **8.1, "a map per machine or one for the board, chosen by the fuzzer":** the machine
  under test's map only (`--cov-machines` not built). **8.1, "later, one machine under test
  with the others' messages replayed":** still later, with its reopening rule (21.8).
- **16.9, "`uam-run` still runs a world of one machine (step 8 lifts that)":** lifted.
- **docs/link.md, "fuzzing several live emulations together ... not planned":** a world of
  several machines in one process is fuzzed (21.8); several processes stay refused.

**From this section's draft:**

- **21.2, "a neighbour that has stopped, or waits with nothing armed and nothing in flight
  to it, holds nobody back" (W1):** true of a stopped one, not of a waiting one: a message
  can wake it and its answer arrive a latency later. A waiting machine acts at the earliest
  a machine it hears from can act plus that latency.
- **21.2, the edges as per-machine in-edges (W1):** kept as groups, one per bus two machines
  share and one per pair a cross wire joins; the same grants, a turn O(the machine's groups'
  members).
- **21.2, "World time is the hub's unit, the picosecond" (W1):** the hub's unit where its
  configuration sets one (`unit_hz`), the picosecond by default; rounding down from ticks,
  up to ticks.
- **21.2, "turn state is the world's" (W1):** until W4 each machine of a world of several
  had the record `state/world-turn` in its own stream; W4 moved it into the world's stream
  (`turn/NAME`).
- **21.2, "`UAM_NEED_ONE_MACHINE` goes" (W1, W7):** the harness stopped asking for it in
  W7; it stays in the public enum with no user but `test_seal`.
- **21.2, "a world of one machine never enters this code" (W1):** `uam-run` still calls
  `uam_machine_run`; `uam_world_run` also runs a world of one machine.
- **21.2, "`uam_machine_new` after sealing is refused (`UAM_ERR_SEALED`)" (W1):** NULL and a
  line naming the machine; it returns no status.
- **21.2's API (W1, W6, W7):** beside it `uam_world_stopped`, `uam_world_ended_by`,
  `uam_world_resume`, `_step`, `_step_until`, `_caught_stop`, `_stop_pending`,
  `uam_machine_world_span`.
- **21.2, `UAM_WORLD_END_FIRST` (W5, fixed in W6):** W5 ended at the first stop in turn
  order; `7f61f9b` made it the first in world time.
- **A port of latency 0 between machines (W1):** refused at sealing, naming both ports.
- **What an arbitrated bus holds is not in a snapshot (W1, W4):** a restore with one held
  lost it, until clean-up stage 4b (12.1).
- **21.10, a node's record (W1):** a node connected to a hub of another process no longer
  saves the grant its hub had brought it to, nor its grant timer: the host's timing decided
  both, and `--state-digest` of an exact pair differed from run to run. The record keeps
  its layout with a grant of 0, and a restored node waits for its hub's next grant.
- **21.3, the record `state/cross-wire/NAME`, "written only while changes are pending"
  (W2):** one record per receiving machine, `state/cross-wires`, written always: one record
  keeps the order of two wires of one sender changed at one tick, and the level handed over
  does not depend on the order the machines are restored in.
- **21.3, the name "unless named" (W2):** no call names a cross wire; a further one from
  the same output is `OUTBRICK.OUTLINE.2`, `.3`, and so on.
- **21.3, ties (W2):** at one tick the receiving machine's own timers first, then the
  cross wires' changes, then the link messages: each delivery steps behind the machine's
  own timers, and two kinds that both stepped behind each other would never fire.
- **21.3, fit and reset (W2):** an output wired within its machine and across is refused;
  several cross wires from one output are allowed; a path naming no line is refused at the
  call; a cross wire drawn while sealing runs is refused; neither machine's reset touches
  the wire; a device a cross wire touches cannot be removed.
- **21.1, "`UAM_LINK_LEVEL` is defined and unused" (W2):** it stays the message kind for a
  line carried to another process.
- **21.4, "a window onto a device region of the owner reaches the device" (W3):** refused at
  sealing: RAM or ROM of the owner only, the whole range.
- **21.4, cycles (W3):** two machines with windows onto one owner are refused too; a chain
  is allowed.
- **21.4, "its own instructions at that tick excluded" (W3):** everything of the owner at
  the access's tick is excluded; an owner left past the tick (a delay slot, an instruction
  of several cycles) is counted `ahead`.
- **21.4, `uam_space_read`/`_write` (W3):** the access is a tool's (`uam_bus_tool_read`,
  `_write`), the window little-endian; the bulk calls are `uam_bus_dma_read`/`_write` with
  no master.
- **21.4, beyond it (W3):** `uam_remote_get_stats`; a debugger's `peek` reads the owner
  without running it; a waiting owner nothing woke and a stopped owner are not run; a
  refused catch-up faults the access, logged once; the reader marked busy; a window cannot
  be removed after sealing.
- **21.4's lookahead (W3):** the reader's grant is also bounded by what bounds the owner
  (`windows_bound`); every grant is made again after each turn of a world with windows.
- **21.5, "A world reset (`uam_world_reset(w)`, the monitor's `reset` with no machine)"
  (found at W8):** not built. The monitor's `reset` acts in the client's selected hart's
  machine or the domain it names; with neither it is refused.
- **21.5, `machine=` and the names (W5):** taken by the runner, not by `name.c`
  (`uam_name_sel` unchanged, no ABI change); on a board of one `machine=` must name its
  machine and `--console MACHINE/SPEC` is refused.
- **21.5, "`-d` heads each hart's dump `MACHINE/HART:`; log stamps, guard and rule lines
  print `MACHINE/HART`" (W5):** every line a machine writes is headed `MACHINE: `, the hart
  named inside as on a board of one; origin records and `--log-stamp` unchanged.
- **21.6, the per-machine options (W5):** `--unknown-mmio`, `--mmio-input`,
  `--guard-returns`, `--return-ok`, `--backtrace`, `--snapshot-at`, coverage, `-n` and
  `--max-ticks` are refused on a world (a fuzz run takes several of them for its target);
  `--quantum`, `--caches` and `--map` without a machine apply to every machine.
- **21.6, `--stats` (W5):** a line per machine and one for the run; the world's turns,
  catch-ups, cross-wire changes and messages are not counted.
- **21.6, the runner's `--link` nodes and `--realtime` (W5):** refused on a world (not
  built).
- **21.6, consoles and network ports (W5, W6):** `--console MACHINE/SPEC` and `--nic
  MACHINE/PORT=SPEC`; W5 refused those the host reads from a descriptor, W6 takes them
  (21.6's host input); two machines' consoles on stdio are refused.
- **21.6, traces (W5):** `--trace link`'s `wire` and `remote` lines are not built.
- **21.6, gdb (W6):** `--gdb MACHINE/PORT` per machine, not consecutive ports for the whole
  world; a stop stops the world between two turns, not "after the running turn's
  instruction"; the continue rule; gdb's `monitor CMD` not offered.
- **21.6, the monitor (W6):** `uam_monitor_create_world` beside an unchanged
  `uam_monitor_create`; `run` is `cont`; `until` refused; no `turns` command; `bricks` a
  machine's; `step [N]` of one machine; `--monitor-script`, `--monitor-log` and
  `--max-time` with a tool refused; Ctrl-A m on a world's stdio console not offered.
- **21.6, a stop inside a catch-up (W6; 21.4's "ends it as any stop"):** it ends the run
  for the tools: the monitor refuses `cont` and `snap save`, gdb ends the session at the
  next resume.
- **21.7, the machines' times, the turn record, the hub, the calls (W4):** as 21.7 now says:
  machines within a lookahead only where they share an edge and both run; the record holds
  only what the runner cannot make again; matched by name in the order created and the hub
  detached only when it holds a message (both until clean-up stage 4b: by name alone, the
  nodes attached throughout, 21.7); taking enforced between runs; the calls beyond the
  draft's (`_free`, `_forget`, `_nmachines`, `_machine`, `_time`, the one-shot pair).
- **21.8, the restore (W7):** not the whole world: the machines something reached since the
  snapshot (`uam_world_snapshot_restore_changed`).
- **21.8, input routes and oracles (W7):** the target's routes only; no prefixed oracles: a
  peer's stop is `crash-peer` (exit 27), a verdict of its own rather than a crash verdict
  naming the machine.
- **21.8, the end of an input (W7):** also the world's bound in time (`iter_time`).
- **21.8, needs (W7):** `UAM_NEED_DETERMINISTIC` is not asked (the harness asks on a world
  what it asked on one machine).
- **21.8, the tools while fuzzing (W7):** a fuzz run of a world refuses consoles that take
  host input and `--nic` (a board of one fuzzes with them: its harness never polls the
  host).
- **Decision 13, "in `boards/` as test boards" (W5):** in `tests/boards/`, the tree's place
  for test boards (`rv32-test`, `rv32-mips-test`), registered by `uam-test-run` only;
  `uam-run` ships no board of several machines. Not put to the owner when it was taken;
  settled since by the owner's rule of 2026-12-20 (21.15, decision 13), under which
  `tests/boards/` is where they belong: no longer an open departure.
- **21.11, the test board (W5):** `pair-test` runs `linktest.elf` for the equivalence and
  `pairtest.c` for the doorbell and the window; the variant's MIPS machine runs
  `tests/firmware-mips/pairtest.c`, not `tests/mixed`'s image; the boards' rows are not in
  the identity table.

### 21.15 Decisions

The fourteen recommendations of the draft were accepted on 2026-12-19, before the work,
and the text builds on them:

1. **The shape of step 8:** as 21.1 says: time in the runner, cross wires, remote windows,
   world snapshots, the tools and the fuzz harness on a world, a test board. *Not taken:
   the same without remote windows, deferred until a board asks; or the runner, the
   snapshots and the tools only, boards writing their own glue on link messages.*
2. **Shared memory between machines** (section 14's first question): remote windows
   answered by the owner caught up to the access's time, the owner never ahead of its
   readers; timed requests with replies, or versioned pages, decided in step 9. *Not
   taken: timed requests and replies now; plain shared stores across machines on the turn
   runner; versioned pages now.*
3. **Fuzzing** (section 14's second question): every machine restored, one machine under
   test; replay reopened by 21.8's rule. *Not taken: one machine under test with the
   others replayed; or keep refusing a world of several machines.*
4. **Who keeps time between machines of one process:** the world's runner, from a
   lookahead graph made at sealing; the hub routes and serves other processes. *Not taken:
   the hub, its settle made incremental.*
5. **Time modes between machines of one process:** exact only; `free` and `loose` refused
   there and kept for hubs of other processes (`test_link`'s free and loose pairs move to
   the process tests or go). *Not taken: all three kept.*
6. **Ties between machines at one time:** creation order. *Not taken: the machine's name,
   as 5.7 wrote.*
7. **Cross-wire latency:** declared per wire, at least one tick of the receiver, refused
   below. *Not taken: one world-wide latency.*
8. **How `uam-run` ends a world:** at the first machine that stops by request or fault,
   its status the exit status; `uam_world_set_end` lets a program wait for every machine.
   *Not taken: when every machine has stopped, the status from a named machine.*
9. **Snapshot format:** version 5 for every snapshot, a world of one machine writing a
   count of 1. *Not taken: version 4 kept for a machine and a world file beside it.*
10. **Names in a world of several machines:** the machine required wherever more than one
    could be meant, the positional image refused. *Not taken: the first machine as the
    default.*
11. **gdb on a world:** a stub per machine and ISA, all-stop over the world. *Not taken:
    one stub, the machines as gdb's inferiors.*
12. **Coverage when fuzzing a world:** the machine under test's map, several machines
    opt-in. *Not taken: one map for the board by default.*
13. **The test board:** in `boards/` as test boards, `pair-test` and
    `rv32-mips-pair-test`. *Not taken: unit tests only.* (As landed they are in
    `tests/boards/`, registered by `uam-test-run` only: 21.14.) **The owner's rule,
    2026-12-20:** boards designed for tests go in `tests/boards/`; reference boards go in
    `boards/`. A reference board is a board for an architecture of high generic
    applicability (the x86 reference board supplies the common components universal to
    every x86 machine), and it is also the worked example of how a board is put together:
    a true reference design. `pair-test` and `rv32-mips-pair-test` are test boards and stay
    in `tests/boards/`.
14. **The bars** of 21.10. *Not taken: none beyond "no default board moves".*

Taken during the work, each recorded with its stage: the edges kept as groups and a
waiting machine's earliest act (W1); one cross-wire record per receiving machine, written
always (W2); windows onto RAM or ROM only, one reader per owner (W3); machines matched in
the order created, the hub detached only when it holds a message (W4); the options a world
refuses rather than carries, output headed `MACHINE: `, the test boards in `tests/boards/`
(W5); host input taken, `--gdb MACHINE/PORT`, `UAM_WORLD_END_FIRST` at the first stop in
world time (W6); partial restores, the target's routes only, the peer's own verdict (W7).

### 21.16 Older sections and documents corrected

At W8 (2026-12-20): the status at the top, a pointer under 4.6, 4.8's table of rules
(fuzzing no longer needs one machine), a pointer under 4.9, 8.1's fuzzing bullets, section
12's step 8, 16.9's line on `uam-run` and a world of one machine; `TODO.md` (a "Left open by
step 8" part; the `uam_machine_new` defect W1 fixed removed); `docs/world.md`, new, the
guide to boards of several machines, with `docs/link.md`'s world sections moved there and
its stale lines fixed (its limits listed `uam-run` driving more than one machine as not
built; its API map named a `uam_world_set_slice` the tree does not have);
`docs/architecture.md`, `docs/threads.md`, `docs/clock.md`, `docs/monitor.md`,
`docs/fuzzing.md` and the README pointing at it and listing the world tests; the W2 row of
21.12, whose commit hashes were of commits not on main; the skills (21.17 has what they
do not cover).

### 21.17 Open after step 8

What the stages recorded as left, merged, with what later stages closed taken out, and
what W8's reading found. Nothing here changes what a guest sees on a board of one machine;
each fix is a gated change of its own.
Gone through again on 2026-12-27, at the end of the clean-up stage (12.1): what it closed is
taken out, and an entry marked *(not re-checked)* rests on the stage that wrote it (a time
measured then, a run not repeated, a document not at hand); the others were held to the
code by reading it.

**Defects and quirks**

- *(Fixed in step 9's T1: `0128286`, `6a66a8e`, `8dd7ffa`; 22.13.)* **The run-loop quirk:
  a stop requested from a device timer while the machine's harts wait.** In a turn, such a
  machine either parked (no later timer: the idle returned DEADLOCK with the stop pending,
  and under `UAM_WORLD_END_FIRST` the world ran on to its bound or to 125) or had its clock
  skip to the turn's limit before the stop was seen (with `test_world`'s probe machines at
  `653ad3b`: the stop at 1 us seen at 1.2 us). A board of one exited 125 instead of the
  stop's status. The same defect as 19.22's stop followed by a spin skip; a busy hart on the
  JIT likewise ran its chain to the deadline. Now the stop is seen at the tick asked, and
  the idle's stall count does not depend on where a run is cut (22.1).

**Remote windows**

- One reader per owner (two machines with windows onto one owner are refused); no window
  onto a device, ROMD or MMIO region of the owner; no cycles.
- A window access the owner's run left past its tick (a delay slot, an instruction of
  several cycles) is counted `ahead`, not prevented.
- Versioned pages and windows answered by a request and a reply message: left to step 9,
  which can measure them on threads (decision 2). *(Step 9, 22.5: measured and not taken;
  a window's reader and owner share a thread group. Request-and-reply windows stay open,
  22.17.)* Plain shared stores across machines are not built.

**Snapshots**

- A partial restore (21.7) does not see a board's own host code that sets a device's fields,
  arms a timer or drives a signal itself between runs without calling
  `uam_machine_note_changed`.

**The tools on a world**

- Still refused on a world: `-n`, `--max-ticks`, `--ram`, `--uart-input`,
  `--unknown-mmio`, `--mmio-input`, `--snapshot-at`, `--guard-returns`, `--return-ok`,
  `--backtrace` (the last four taken by a fuzz run for its target), `--link`,
  `--link-name`, `--link-tick-hz`, `--link-stop-at` (a world machine on a hub of another
  process is not designed), `--realtime` (pacing counts one machine's ticks), and outside a
  fuzz run the coverage options.
- `--monitor-script` and `--monitor-log` are refused (their timed lines count one
  machine's instructions; a world's count would be a new format), as are `--max-time` with
  `--gdb` or `--monitor`; the monitor's `until` is refused (a breakpoint and `cont` do it).
- Not offered: a `turns` command (grants are not shown), gdb's `monitor CMD`, Ctrl-A m on a
  world's stdio console, gdb's multiple inferiors on one connection, a world reset (the
  draft's `uam_world_reset`), `--trace link`'s `wire` and `remote` lines, the world's
  turns, catch-ups, cross-wire changes and messages in `--stats`.
- Host input is as deterministic as its arrival; a source whose input the guest never takes
  (its receive FIFO full, its interrupt off) keeps its machine awake in its turn at no
  progress, as a machine of one spins on such a descriptor. *(read)*
- At a tool's stop the machines behind the stopped one stand at its time, those ahead where
  their turns were cut: a pause point of the world, not one instant of it.

**Fuzzing a world**

- Not built: one coverage map over several machines (`--cov-machines`, decision 12's
  opt-in); input routes into another machine (the runner would have to wake a machine an
  outside input reached); another machine's crash pcs and exception classes and its own
  oracles beyond its stop; fuzzing over a hub of other processes; 21.8's replay (its
  reopening rule unmet: an idle peer costs 5 % of an exec, a live one what it runs).
- A peer's fault is only its stop: the detail holds its reason and its first hart's pc,
  not the cause or the faulting address (a plain run of the world from the begin snapshot
  shows more).
- Restoring the target alone on `pair-test` costs more than on `rv32-test` (its `msg0`,
  bell and window are state); the peer joined as `pair-test` joins it costs 0.84 of the
  target alone against 0.95 apart (the 1 us wire bounds the target's turns) *(not
  re-checked)*.

**The model**

- Typed cross-machine ports, rules whose action reaches another machine, plugging a
  machine in at run time: not in step 8. `uam-link-hub` keeps its O(N^3) settle for nodes
  of other processes, fine for a few and not for many.

**Not measured**

- Cycle-clock machines in a world (a turn's cost should not depend on the clock); AArch64
  (no hardware); a firmware of several machines beyond the test boards' (the figures rest
  on loops, the stock boards' images and `fuzzpair.c`).

---

## 22. Step 9: the threaded runner

Section 5.8 says what a runner is, what the threaded runner was meant to be ("a host thread
per machine, same exact time") and what its grants were to cost; 8.2 what the determinism
tester was to prove; 21.9 what step 8 left this step. This section says what was written
for step 9 of section 12, as section 21 does for step 8. It was written on 2026-12-20 from
the tree at `8fa4000` (ABI 72) and a sizing study made for it (22.1; the notes, every
figure, the prototypes and how to reproduce them are in `plans/step9/sizing.md` and
`plans/step9/proto/`, untracked); the owner took its eleven decisions as recommended that
day (22.16). It replaces 5.8's paragraphs on the threaded runner and 8.2 wherever they
differ, and answers the question 21.4 and 21.15's decision 2 left to this step.

Step 9 landed between 2026-12-20 and 2026-12-21 (22.13). The subsections are kept as the
record of what was specified, made true to the tree at `518f6f4` (ABI 74): each states the
runner as built. Where the tree departs from the accepted decisions or from the older
sections, 22.15 says so in a line; "before step 9" describes the tree at `8fa4000`. What is
left is in 22.17.

Words used throughout: a **thread group** is a set of machines one host thread always runs
together (22.2); a **worker** is a host thread of the runner; a machine's **act** is the
world time from which it may next do something another machine can see; a **crossing
event** is a link message or a cross-wire change that goes from a machine of one thread
group to a machine of another; a **pause point** is where `uam_world_run` returns.

### 22.1 What step 9 covers, and what the study found

**Status.** Done, 2026-12-21, ABI 74 (72 before; 73 for the reader of a cross wire's late
count, 74 for a timer's order class). Every stage landed on main (`3c3c292..518f6f4`, then
T6), one ABI version or none each. The identity gate (`tools/identity.sh base` and `code`)
was identical at every stage: no board of one machine and no world on the turn runner sees
anything new, but for T1's fix of the run-loop quirk and `7ac9ae3`'s stall count, which no
board in the tree meets (22.12). Every bar of 22.11 holds on a quiet host (22.11 has the
figures of record and how a loaded host moves them).

**Before step 9.** No thread was started anywhere in the library: the only `pthread_create`
calls were in `tests/unit/test_threads.c` and `tests/unit/test_instruments.c`. A world ran
on the thread that called it, and the turn runner (`src/machine/turn_runner.c`) ran its
machines one at a time: the machine furthest behind in world time whose grant was ahead of
it, run with `uam_machine_run` bounded by `uam_machine_set_max_time`, the grant being the
least, over the machines it hears from, of their act plus the edge's latency (21.2). Three
paths wrote one machine from another's run: the in-process hub's delivery of a link message
(`uam_link_hub_msg` ending in the receiver's `uam_link_node_input`, a timer armed on the
receiver's clock), a cross wire's change (`cross_put` into the receiver's inbox), and a
remote window's catch-up (the owner run, nested, from the reader's access). Senders also
wrote the hub's per-send counts and the receiver's `snap_touched`; the stop flags were
`volatile bool`; a line of the per-block trace, a register dump or a prefix stream was
written in several calls; and no machine published its time: the runner read every
machine's clock directly. 5.8's rules held only because one thread ran a world; its two
promises for threads, a clock published in an atomic and a waiting machine that costs
nothing, were not built.

**The study.** Prototypes in `plans/step9/proto/` linked `build/libuam.a` through the
public API: RV32 machines of `wbench`'s shape (one hart, a busy loop at 0.2 ns an
instruction on the JIT, clocks at 1 GHz so a tick is an instruction), all in one world, each
worker thread running its own machines with `uam_machine_run` bounded by its grant; grants
published with release stores and read with acquire loads; crossing events through a
single-producer, single-consumer queue per (sender, receiver). The host: 6 cores, 12
hardware threads, a virtual machine. Medians of interleaved runs, 50 M instructions a
machine:

| | Turn runner | Threads | Speed-up |
|---|---|---|---|
| 2 machines, lookahead 256 / 512 / 1024 / 4096 / 16384 ticks | 27.6 / 23.9 / 22.2 / 20.1 / 19.7 ms | 37.6 / 22.5 / 15.8 / 11.3 / 10.5 | 0.73 / 1.06 / 1.40 / 1.78 / 1.88 |
| 4 machines, lookahead 1024 / 4096 | 45.6 / 40.9 | 19.3 / 12.2 | 2.36 / 3.35 |
| 8 machines, lookahead 256 / 512 / 1024 / 4096 / 16384 | 164.4 / 119.1 / 99.2 / 84.0 / 79.2 | 107.3 / 57.6 / 33.4 / 15.5 / 11.4 | 1.53 / 2.07 / 2.97 / 5.42 / 6.95 |
| 16 machines, lookahead 1024 / 4096, 6 workers | 223.6 / 173.3 | 92.0 / 47.0 | 2.43 / 3.69 |
| the same, 12 workers | | 126.7 / 49.6 | 1.76 / 3.49 |
| the same, 16 threads (more than the processors) | | 6548 / 1659 | 0.03 / 0.10 |
| 2 / 4 / 8 / 16 machines with no link, against that many times one machine's time | 19.6 / 39.2 / 78.4 / 156.8 | 9.8 / 10.2 / 10.7 / 20.3 | 2.0 / 3.84 / 7.33 / 7.72 |
| two machines, each turn run to the whole grant (lookahead 1024 / 4096) | 22.2 / 20.1 | 23.2 / 19.1 | 0.96 / 1.05 |
| messages to every other machine every 1000 ticks, lookahead 1024: 2 / 4 / 8 machines (the left column the prototype's sequential runner, the turn runner's rule) | 19.4 / 53.5 / 176.6 | 11.9 / 17.2 / 32.8 | 1.63 / 3.11 / 5.38 |
| a crossing event, sent, queued, taken in, sorted in and delivered (the prototype, sequential) | 89 to 125 ns, the guest's word written included | | (step 8, in a turn: a message 80, a cross-wire change 48) |
| a remote-window access every 7 / 105 / 1005 / 10005 / 100005 instructions, owner busy: nested catch-up against reader and owner on two threads in lockstep | 378 / 33.9 / 12.4 / 9.9 / 9.5 ms | 1010 / 81.6 / 15.7 / 7.9 / 6.2 | 0.37 / 0.42 / 0.79 / 1.25 / 1.53 |
| a window access onto a waiting owner; inline RAM | 28.9 ns; 0.6 ns | | |
| a handoff between two threads, round trip: spinning / sleeping on a futex | | 50 to 54 ns / 31 to 39 us | |
| a thread started and joined | | 58 us | |
| one machine on a worker thread against the calling thread (100 M instructions) | 9.7 ms | 9.7 ms | 1.00 |
| a fuzz exec of 7031 instructions: alone / a peer thread woken and answering each exec, spinning / sleeping | 1.39 us | 1.56 / 39.3 us | 0.89 / 0.035 |

**Equivalence.** Beacons: every machine's device sends the guest's word to every other
machine every P ticks, due a lookahead later, and the receiver folds what arrives into a
word its guest adds into its loop, so every delivery's tick reaches the guest's state. In
eight configurations (2, 4, 8, 16 machines; lookahead 1024 and 4096) a sequential reference
with the turn runner's rule, the same cut every 333 ticks, and 40 threaded runs each with a
perturbed schedule: 320 runs, every digest equal, no event found late, 30 s in all.

**What followed from it.**

- **The unit is the machine, or a group of machines, never the hart.** Machines exchange
  only timed events, and conservative synchronisation over the lookahead graph keeps the
  turn runner's result exactly. Harts of one machine share memory with plain loads and
  stores: their lookahead is 0, and the only exact parallel form is speculation (step 13).
- **Never more threads than processors.** Sixteen threads on twelve hardware threads ran 10
  to 30 times slower than the turn runner: a waiter spins on a neighbour that is not
  scheduled, then sleeps, and a wake costs 31 to 39 us.
- **A turn on threads ends at half the lookahead.** Run to the whole grant, two machines
  fall into alternation (one runs while the other waits, then the other): 0.96x and 1.05x.
  Cut at half, 1.40x and 1.78x; a quarter and an eighth were slower again.
- **Read the grants, then take the events in.** The study's first prototype took the queues
  in first; a sender could queue an event after that and publish its time before the grant
  was read, and the receiver passed the event's tick (late events, digests that differed at
  4 and 8 machines). Reversed, nothing was late in 320 perturbed runs.
- **The lookahead bounds the gain.** On the fastest guest two machines gain nothing below
  about 500 ticks of lookahead; eight still gain at 256 (1.53x). Machines joined only by
  long edges, or by none, scale to the processors.
- **Remote windows stay on one thread** (22.5): lockstep on two threads loses below a few
  thousand instructions between accesses and wins at most 1.5x above ten thousand.
- **Fuzzing gains nothing.** An exec is one machine's work; a peer on another thread adds
  12 % per exec when it spins and 28 times the exec when it sleeps.
- **The run-loop quirk of 21.17 becomes a determinism defect** (a stop asked from a timer
  while the harts wait was seen where the turn was cut, which on threads is host timing),
  and so does the idle's stall count, which counted a round wherever a run was cut inside
  an idle. Both were fixed first, in T1 (decision 6; 22.13).
- **A default board is untouched.** `uam-run` calls `uam_machine_run` for a board of one;
  the turn runner stays the default; a threaded runner placed on a world of one machine
  runs it on the calling thread at the same speed.

**In step 9, as landed** (decision 1):

- **The threaded runner**, a world brick (22.8): workers, at most one per processor, the
  calling thread one of them; each runs its own thread groups of machines (22.2) by the
  turn runner's rule, with grants from the other groups' published acts (22.3).
- **Crossing events through queues** (22.4): link messages on broadcast and point-to-point
  buses, and cross-wire changes, taken in by the receiver's thread in exact order.
- **Remote windows**: reader and owner in one thread group; the catch-up unchanged (22.5).
- **Pause points** (22.6): a run bounded in world time ends with every queue taken in, its
  world snapshot the turn runner's byte for byte.
- **The run-loop quirk and the stall count fixed** (T1, and `7ac9ae3` in T4b).
- **The determinism tester** (22.10), short in `meson test`, long in its own suite, and
  under the thread sanitizer.
- **`uam-run --threads[=K]`** and `--threads-group TIME` (22.9), with what threads do not
  take refused.

**Not in step 9:** harts of one machine on threads (step 13); versioned pages, windows on
two threads and windows answered by timed requests and replies (22.5); arbitrated and custom
buses of the world's hub on two workers (decision 7); the monitor, gdb, host input and the
fuzz harness on threads (decision 8); a world machine on a hub of another process; pacing;
a threaded runner that changes its groups while it runs.

### 22.2 The unit of threading: thread groups

A **thread group** is a set of machines that one worker runs, always together, by the turn
runner's rule. Sealing makes the groups from the lookahead graph of 21.2:

- the reader and the owner of every remote window are in one group (a chain of windows joins
  every machine on it);
- with `group_below` set (22.8, decision 3), two machines joined by an edge (a bus of the
  hub both are on, a cross wire) of a latency below it are in one group;
- every other machine is a group of its own.

Groups are a matter of speed only: where a machine is cut never changes what its guest sees
(2.1), so which machines share a worker, and in which order a worker runs them, change no
result. Groups are dealt to workers round robin in the order of their first machines (a
`perturb_seed` deals them in a drawn order). A world whose machines form one group, or a
runner of one worker, runs the turn runner's code on the calling thread (`uam_world_turns_run`).
Within a group, events take the sender's direct path, as on the turn runner; at the end of
each turn of a machine that has mates, its worker counts in again every parked mate that a
timer or a message has since reached (`wake_mates`, `e9d36a2`), before the act is
published, as the turn runner's wake does.

**Harts of one machine stay on one thread** under every proven runner (section 11).
Lockstep between threads costs more than the slice switch it would replace, before any
memory is shared; translation caches and JIT arenas are per hart and code-write subscribers
per bus, so a store into code would have to reach another thread's caches. The speculative
hart runner (step 13) is the route.

### 22.3 Grants on threads

**What a machine publishes.** Each machine of a world has a published slot
(`src/include/uam/machine_core.h`), written only by the thread that runs the machine:

```c
enum { UAM_PUB_RUNNING = 0, UAM_PUB_PARKED = 1 };
typedef struct uam_pub {
    _Alignas(64) _Atomic uint64_t act;        /* written after every turn */
    _Atomic uint32_t state;
    _Alignas(64) _Atomic uint64_t sleepers;   /* written seldom */
    _Atomic uint32_t park;
} uam_pub;
```

- **After every turn** the worker stores the machine's world time in `act` with release
  order; a machine that stops, or reaches the run's bound, publishes `UAM_LINK_NEVER` (it
  bounds nobody); one that waits with nothing armed publishes state `PARKED` (below). The
  turn runner publishes too (one release store a turn, `5a8e583`) and reads none of it.
- The second cache line is written by other threads: `sleepers`, a bit per worker waiting
  on this slot (each worker sleeps on a word of its own, `wseq`, which a publish of a slot
  it waits on kicks), and `park` (1: parked with nothing in flight and counted out of the
  machines that may run; a sender's exchange to 0 counts it in again).
- **A grant** is computed by the worker from the published acts of the machines its
  machine hears from outside its group (acquire loads): the least of act plus latency, as
  the turn runner's `heard` does; within the group, from the turns as the turn runner keeps
  them. A parked neighbour acts at the earliest a message can reach it: the least over its
  own in-edges of their published act plus latency (the relaxation of the turn runner's
  grants). Published values only grow, so a stale read gives a smaller grant, never a larger
  one: stale is slower, never wrong.
- **Then the events are taken in** (22.4): after the grant is read, never before (22.1).
- **The quick path:** where the grants of a worker's last read still give the machine it
  would pick a whole turn, the read is left out (a grant read before a take-in is good
  after it).
- **The turn** runs the machine to the least of its grant, the run's bound, its own time
  limit and its time plus **half the smallest latency of its in-edges from other groups**
  (none: no such cut). A cut is invisible (2.1); this one keeps neighbours from falling into
  alternation.
- **Waiting.** With no machine of its own runnable, a worker spins for `spin_ns` (default
  50 us, about one wake's cost on the study's host), then sets its bit in the binding
  slots' `sleepers`, passes the heavy fence, looks at the acts again and sleeps on its own
  word only if nothing moved. A publish kicks the slot's sleepers (one load when none
  sleeps, no system call).
- **The hot path gains nothing:** the grant becomes `max_time`, the hart's deadline, which
  the JIT checks already; slots are read once per turn at most, per in-neighbour of another
  group.

**Store-then-load pairs and the asymmetric fence.** Several orders are pairs in which one
thread stores x then loads y and another stores y then loads x, one of which must see the
other's store: a publish and the sleepers, a send and `park`, a turn's start and
`uam_world_stop`. Where one side runs every turn or every send and the other seldom, the
frequent side has a compiler barrier and the seldom side the host's heavy fence, the
private expedited membarrier on Linux, which makes every running thread of the process pass
a full barrier (`src/core/hostwait.c`); elsewhere both sides take a full fence. The header
of `src/machine/threaded_runner.c` holds the argument, pair by pair; it is the reference
for anyone changing an order.

**Why it is exact** (the conservative argument). A machine at world time t can send nothing
due before t plus the latency of the edge it sends on. A receiver's grant g was computed
from a published act p of each sender. Either the sender queued its event before it
published p (program order): then p's release and the grant's acquire make the event
visible to the take-in that follows the grant read. Or it queued it after: then the event
was sent at a time of at least p, so it is due at p plus the latency or later, which is at
least g; the receiver runs only to g, its events at g excluded, and takes it in at a later
turn before it passes its tick. So no event is late, and the receiver orders what it takes
in by its time in the world, then the sending machine in the order created, then the
sender's own order: never by when it arrived. A machine's run is then a function of its own
state and the events that reach it, as on the turn runner, wherever its turns were cut.

**Where it limits speed.** A turn on threads is at most half the lookahead, at a fixed cost
of about 60 ns beyond its instructions (the run call, a release store, a cross-core read),
so on the fastest guest two machines break even near 500 ticks, and eight still gain at
256. Any machine bounds everything that hears from it: one slow machine (a slower guest, a
slower clock, dearer devices) holds every neighbour to its pace. Machines joined by short
edges are better grouped (`group_below`, decision 3).

**Parked machines and the end of a run.** `active` counts the machines that may run (not
stopped, not parked with nothing in flight, not at the bound); whoever takes it to 0 ends
the run, and `uam_world_run` returns true, as the turn runner's does when every machine
waits for what cannot come. A machine whose turn ends waiting with nothing armed is parked
by its worker in this order (`159879c`): `park` set to 1, the heavy fence, then its queues'
flag looked at; only if nothing is queued is state `PARKED` published (kicking the slot's
sleepers) and the machine counted out; otherwise the park is taken back and published
`RUNNING`, never with `PARKED`. A sender stores the queue's flag (release), passes a
compiler barrier, then looks at `park`; it finds 1 and exchanges it to 0, counting the
machine in and waking its worker, or the parker sees the flag. A reader takes a machine as
parked only from `park` 1 and then state `PARKED`, both read after the acts, so a reader
that read a sender's act from after a send never takes the machine parked with that send in
flight, and no due time of what is in flight needs keeping.

**Stops.** A machine that stops (a request, a fault, a halt, a guard, a rule) publishes
`UAM_LINK_NEVER` and records its reason in its turn, as on the turn runner.

- `UAM_WORLD_END_ALL`: the others run on.
- `UAM_WORLD_END_FIRST`: the world keeps an atomic **first stop**, the least (world time,
  machine index) of the stops so far, lowered before the stopped machine publishes
  `UAM_LINK_NEVER`; a look reads it again after the acts, so no machine runs past the stop
  on the grant that `NEVER` gives. The machines behind it run up to its time, a later stop
  earlier in world time replaces it, and ties go to the machine created first: which stop
  ends the run is the turn runner's. The machines ahead of it are marked
  (`uam_world_ahead`) and stand where host timing left them (decision 5; 22.6).
- `uam_world_stop(w, status)`, from any thread or a signal handler, however many workers:
  the world's stop flag (a C11 atomic, `e932c18`) after its status (an atomic of the
  runner's). On two workers or more, then the heavy fence and each worker's running machine
  asked to end its turn at the next block boundary; a turn begun after the stop is not run.
  On one worker (or one thread group) the run is the turn runner's code on the calling
  thread, which alone writes the turns and the running machine's run state: that thread
  looks at the flag once a turn and, inside a turn, at each machine's host poll (every 2^20
  blocks, and native code chains that far between two looks, 4096 without a poll; the run
  state's host bridge, which the host loop's refusal leaves free), where it
  ends the turn as the turn runner's stop does; a stop from that thread itself (a device, a
  hook, its handler) ends the turn at once, as on the turn runner. The workers block every
  signal, so a handler runs on the calling thread or one of the program's own.

**Turn records.** A run's end gathers each machine's `done`, `parked`, `seen` and reason
into the runner's turns, which only its worker writes during a run, so
`uam_world_reason`, `uam_world_ended_by`, the world's snapshot (`turn/NAME`, 21.7) and the
closing lines read what they read on the turn runner.

**Workers.** The calling thread is worker 0. The others are started at the world's first
threaded run (58 us each), sleep between runs and are joined when the world is freed
(`uam_world_runner_free` calls the runner type's destroy). A run wakes them, a wake each
(31 to 39 us on the study's host): a tool that calls `uam_world_run` in many short pieces
pays that per piece.

### 22.4 Crossing events

What crosses between thread groups crosses through **queues**
(`src/include/uam/xq.h`, `src/core/xq.c`): one per (sending machine, receiving machine) pair
that an edge joins, made at sealing, single producer and single consumer, growing by 4 KiB
segments the producer allocates and the consumer frees (one spare segment handed back, so a
steady stream allocates nothing), so a sender never waits for room (a sender waiting on a
receiver that waits on the sender's publish would never end). Within a group, events take
the sender's path unchanged.

- **A record** begins with a word that is 0 until its commit stores the length (release),
  which the consumer's peek loads (acquire); records take whole cache lines and a segment
  comes to the producer zeroed, so an event moves the lines of its own record between the
  threads and no other (`6b16284`). A link message's record carries the message's fields
  and up to 8 bytes of data in one line; a cross-wire change's carries the wire's fields.
- **Link messages.** The hub's routing is read at sealing into a table per sending port
  (`src/include/uam/link_route.h`, `uam_link_hub_routes_seal`, made again after
  `uam_world_relink`): for a broadcast or point-to-point bus, the receiving members' ports
  and the source number. A send then reads the table and writes nothing of the hub: none of
  `n_sent`, `quiet`, `told_quiet` or `unseen` is written for members of this process
  (nothing read them for such members); a hub with a member of another process keeps its
  old path whole. Outside the group the message goes into each receiver's queue with its
  time and the sender's sequence number; the receiver hands it to `uam_link_node_input`,
  which orders it among the node's pending messages as on the turn runner.
- **Cross-wire changes.** Outside the group `cross_send` queues (time, sending machine, end,
  level); the receiver hands each to `uam_cross_put`, which orders by (time, sending
  machine) after the changes of that key already in flight and arms its timer on its own
  clock.
- **Taking in** (`uam_machine_take_in`). After reading the grants the worker takes its
  machine's queues in, whole, one after another in the order their senders were created
  (the first record of each fetched at once), and sets the machine's `snap_touched` itself:
  no other thread writes it. No merge is needed: `uam_cross_put` orders by (time, sending
  machine) and `uam_link_node_input` by (tick, time, source, sequence, port), total keys. A
  receiver's flag (`xin_dirty`, alone in its cache line, set with release after a put and
  taken with an acquiring exchange) spares a look at empty queues.
- **Order at one tick** stays the receiver's (21.3): its own timers, then cross-wire changes
  by their time, then link messages. A timer has an **order class** (`uam_timer.order`,
  `clock.h`, `6d7f1f9`): a cross wire's inbox and a link node's deliveries rank after every
  ordinary timer of their tick, whenever they were armed, since their arming follows a
  take-in whose moment is host timing. Every other timer in the tree has class 0, so a board
  of one machine and the turn runner's worlds are unchanged.
- **Late events.** An event found due before the receiver's time is counted `late`, as
  link ports and cross-wire inboxes count it (the inbox's count readable since `8baeafc`:
  `uam_machine_cross_late`, `uam/wire.h`); on threads a late event is a defect of the
  runner, and every test requires every count 0.
- **On the turn runner** the queues are not used: the queued path cost 1.05 to 1.38 of the
  sender's on every bench row that sends, so the turn runner keeps the sender's path. The
  queued path is an internal switch, `uam_world_set_crossing_queues`, which the threaded
  runner turns on where it has two workers or more, and which the `-queued` builds of the
  world tests turn on under the turn runner: every output equals the sender's path's.
- **Arbitrated and custom buses** hold and settle in the hub, which every member's thread
  would touch: on two workers or more such a bus is refused at sealing, naming the bus and
  the runner, whatever the groups (decision 7 refused it only where machines of two groups
  share the bus; 22.15).
- **Cost:** a crossing event between threads 91 to 103 ns of thread time on a quiet host,
  against 51 for a message delivered in a turn (22.11).

### 22.5 Remote windows on threads

*The question 21.4 and 21.15's decision 2 left to this step: on threads, is an owner caught
up enough, or do some boards need versioned pages or timed requests and replies?*

| Option | Exact | Measured | On threads |
|---|---|---|---|
| **reader and owner in one thread group, the catch-up nested as before** (decision 4, built) | yes, the turn runner's result | 66 ns an access (28.9 onto a waiting owner) | the pair is one thread; other groups run beside it |
| reader and owner on two threads, the access waiting until the owner reaches its tick (lockstep) | yes | 0.37x at an access every 7 instructions, 0.42x every 105, 0.79x every 1005, 1.25x every 10005, 1.53x every 100005 | a round trip per access, about 177 ns |
| versioned pages | only with every owner store into a shared page kept with its tick | the store leaves the inline path: 0.6 ns to at least 28.9 ns; a lookup per read | the owner runs ahead of its readers by what its log holds |
| timed request and reply, latency L | yes, with other timing: the reader's hart waits 2L | two crossing events, 180 to 250 ns of thread time; parallel up to L as the busy figures | a new window brick and a hart state waiting for a reply |

The window's edge has latency 0: its owner may never pass its reader, and its reader may
never pass what bounds its owner, so on threads its parallel slack cannot be bought back
without changing what the guest sees (a reply's latency) or logging every shared store.
The reader and the owner share a group, the catch-up and everything 21.4 says of it stand,
and the owner's bound `xb` takes the published acts of the owner's in-edges from other
groups. A catch-up that finds the owner parked counts it in again. A board that needs a
parallel coprocessor reaching another machine's memory places a link port or a cross wire
with a latency (a DMA engine that sends its transfers as messages), not a window. Lockstep,
versioned pages and request-and-reply windows are not built.

### 22.6 Pause points and snapshots

A **pause point** is where `uam_world_run` returns. On threads it is reached when every
worker has parked; then every queue is taken in by its receiver (in the order of 22.4) and
every turn record gathered.

- **Bounded in world time** (`uam_world_run` returned false): every machine that runs stands
  at the bound; a waiting one with a timer armed (a message or a cross wire's change in
  flight to it among them) idles on to the bound; a parked one (nothing armed) where it
  began to wait; a stopped one where it stopped; and every event in flight is in its
  receiver as the turn runner would have put it. The world's state is the turn runner's,
  byte for byte: a world snapshot taken there has the turn runner's bytes and digest. The
  runner brick is not in a snapshot's brick list, so a snapshot taken under one runner is
  restored under the other.
- **Ended by every machine stopping or waiting:** the same.
- **Ended by a first stop** (`UAM_WORLD_END_FIRST`): the stopped machine and every machine
  at or behind its time are the turn runner's **in their own state** (their clocks, harts,
  memory and devices, the events they took in and in which order), but not in their
  snapshots' bytes: a machine's snapshot holds the events in flight to it (21.7), and
  machines ahead of the stop, where host timing left them, may have sent it more than on the
  turn runner. The machines ahead are marked (`uam_world_ahead`) and stand where host timing
  left them (decision 5). A world snapshot is refused while any machine is marked; the mark
  stays over later runs whose bound does not reach the machine, and goes with a run whose
  bound does, or a restore. (The stricter contract, snapshot bytes behind the stop included,
  was decided against on 2026-12-21: this behaviour is kept, documented and warned of;
  22.17.)
- **Ended by `uam_world_stop`:** every machine where host timing left it, as a signal's stop
  on the turn runner leaves them where the turns were cut: a pause point of the world, not
  one instant of it. Run on to a bound, the result is the uninterrupted run's.
- **Restore** happens between runs, on the calling thread, with every worker asleep; a
  restore empties every queue (what was in flight is in the receivers' records, 21.7).
- **Partial restores** (21.7) read `snap_touched`, which only the machine's own thread
  writes, or the calling thread between runs (clean-up stage 4b's marks of changes made
  from outside a run); unchanged in meaning.

### 22.7 What stays single-threaded

- **A machine:** its harts, devices, timers, translation caches and JIT arenas, on one
  thread at a time (5.8's rule, now enforced by the queues).
- **A thread group:** a window's reader and owner; machines grouped by `group_below`.
- **Building, sealing, snapshots, restores and every tool's call between runs:** on the
  calling thread, with the workers asleep.
- **The hub's arbitration and custom media** (refused on two workers, decision 7).
- **The fuzz harness, the monitor, the gdb stub and the host loop** (refuse the threaded
  runner, decision 8).
- **The runner program** (`uam_run_main`: its statics, its signal handler; 16.11).
- **A board of one machine:** `uam-run` calls `uam_machine_run`; no world runner is
  involved, by either runner.

### 22.8 Opt-in: the brick

The threaded runner is a world brick of kind runner, type `threaded-runner`, placed before
sealing as the turn runner is (one runner a world). Nothing else chooses it: no environment
variable, no board option. A world that places no runner gets the turn runner, unchanged.

```c
/* include/uam/world.h */
typedef struct uam_threaded_runner_config {
    unsigned threads;      /* workers, the calling thread one of them; 0: the least of the
                            * world's thread groups and the online processors */
    uint64_t group_below;  /* world units: machines joined by an edge of a latency below this
                            * share a thread group; 0: windows only */
    uint32_t spin_ns;      /* how long a waiting worker spins before it sleeps; 0: 50 000 */
    uint64_t perturb_seed; /* the determinism tester's (REDESIGN 22.10): 0 none. Draws
                            * yields, sleeps, cuts of turns, the workers (1 to the groups
                            * and processors; with `threads`, that many) and the order of
                            * groups on workers from the seed; a diagnostic, changes no
                            * result, off by default */
} uam_threaded_runner_config;

uam_brick   *uam_world_add_threaded_runner(uam_world *w, const char *name,
                                           const uam_threaded_runner_config *cfg);
unsigned     uam_world_workers(const uam_world *w);
unsigned     uam_world_thread_groups(const uam_world *w);
int          uam_world_thread_group(const uam_world *w, unsigned i);
bool         uam_world_ahead(const uam_world *w, unsigned i);
typedef struct uam_threaded_stats { uint64_t turns, waits, sleeps, runs; } uam_threaded_stats;
bool         uam_world_worker_stats(const uam_world *w, unsigned k, uam_threaded_stats *out);
```

- **`uam_world_run`, `_stop`, `_set_end`, `_reason`, `_stopped`, `_ended_by`,
  `uam_world_time`** take either runner; `uam_world_run` tests the runner's type once on
  entry (one compare per call, none per turn) and the turn runner's code is otherwise
  untouched. `uam_world_step`, `_step_until` and `_resume`, the tools' calls, refuse the
  threaded runner with a line (decision 8).
- **Fit** (refused at sealing, naming the runner and the other brick): `threads` above the
  online processors or above 64 (a refusal, not a silent cap); on two workers or more, a
  bus of the world's hub with an arbitrated or custom medium; a live backend (input read
  from the host as the machine runs) taken by a device of a machine, checked after the seal
  ops, since a stream's taker is set by its device's seal op (scripted input is taken). The
  fuzz harness, the monitor and the gdb stub refuse a world with the threaded runner when
  they are made, through `uam_world_require(w, UAM_NEED_ONE_THREAD, ...)`, and the host
  loop refuses to attach (`uam_host_attach`), each naming the runner.
- **Cost when not placed:** nothing. The structures of 22.3 and 22.4 are allocated at
  sealing by the threaded runner only; the turn runner's paths, the run loop and the JITs
  gain no branch on the hot path. The changes on the turn runner's path are the stop flags' type
  (C11 atomics read relaxed, the same load), the one release store of a turn's publish, and
  the timer's order class (22.4), which every timer but two leaves at 0.
- **Determinism:** deterministic, by 22.3's argument; the tester (22.10) is its check. Not
  `UAM_NEED_DETERMINISTIC`-refused anywhere.

### 22.9 The tools on threads

- **`uam-run --threads[=K]`** places the threaded runner on a board of several machines
  before sealing, K its `threads` (from 1; none: the default); **`--threads-group TIME`**
  (only with `--threads`) its `group_below`, TIME converted to the world's unit
  (`src/runner/runner.c`, `threads_place` and the end of `run_world`). No host loop is
  attached on threads. Without `--threads` nothing changes.
- **Line order.** Each machine's lines (its stream's, headed `M: `, and the runner's about
  it, `uam-run: M: `) are the turn runner's in their order, each whole: the prefix stream
  (`src/runner/prefix.c`) passes each line on in one `fwrite` when its newline comes, the
  per-block trace takes its stream's lock across its two calls (`1f99a21`), and `--log-pc`
  and `--break` write theirs under the stream's lock (`b36b959`). Two machines' lines come
  in the order the host wrote them; everything printed after the run (the closing lines,
  `--stats`, `-d`, `--dump-mem`, the digests, the snapshot's line) is the turn runner's, in
  place. Two consoles on one host file interleave as byte streams.
- **At `--max-time`:** `-d`, `--state-digest` and `--save-snapshot` print and save the turn
  runner's bytes, and so does `--stats` but for its blocks translated and executed, which
  count translations and block entries: a block stopped at a turn's end is translated again
  from where it stopped, so they follow where turns are cut, on the turn runner under other
  cuts as on threads. The guest's counts (exceptions, interrupts, resets, idle ticks,
  virtual time, instructions) are equal.
- **At a stop** (the first stop in world time ends a `uam-run` world): each machine
  `uam_world_ahead` marks has `(ahead of the stop: where host timing left it)` at the end of
  its closing line, and its `-d` and `--dump-mem` are left out with a line each; no state
  digest is printed, a line saying why in its place (decision 5 had the world line and the
  digests of the machines not ahead printed; 22.6 says why they are not); `--save-snapshot`
  is refused with a line (exit 2 where the run's status was 0); the exit status is
  otherwise the turn runner's.
- **Refused,** one line each naming `--threads` and the other option, before anything runs:
  `--gdb`, `--monitor` (`--monitor-wait`, `--monitor-hold`), a fuzz run, K above 64 or the
  online processors, `--threads=0`, `--threads-group` alone (all before the board is
  built); a board of one machine (after it is built); a console or `--nic` whose backend has
  a host descriptor or says it is nondeterministic (before sealing: `uam-run` holds its
  consoles until the run starts, so the library's live-backend refusal would not see them).
  Scripted consoles (`string:`, `script:`, `file:,in=`) are taken. An arbitrated or custom
  bus on two workers stays the library's refusal at sealing (`fit: /runner
  (threaded-runner): bus wire of the world's hub is arbitrated, ...`).
- **An oversubscribed host.** Once, after sealing and before the run, where the workers
  (two or more) are more than the online processors less the host's load average over a
  minute (`getloadavg`): `uam-run: --threads: warning: 2 threads where the host has 12
  processors and a load of 11.3: ...`. It is the one line a threaded run may add; a host
  with room says nothing, and a run without `--threads` never.
- **`--stats`** adds `stats: threads: workers=W thread groups=G late events=N` (every link
  port's and cross-wire inbox's late count, which must be 0), a line a thread group (`stats:
  thread group 0: a (worker 0)`) and, on two workers or more, a line a worker (`stats:
  worker 0: turns=147 waits=81 sleeps=1 runs=1`).
- **Instruments, coverage, guards, watches, rules, history:** per machine already;
  unchanged. **Snapshots:** at pause points (22.6); refused while a run is in progress, as
  before.

### 22.10 The determinism tester

*Rule 9: a run on several host threads gives the state hash of the run on one.* The tester
(`tests/threads/dtester.c`) proves this by sampling: many schedules, forced adversarial ones
among them, each compared with the turn runner at common pause points.

- **Its worlds,** each built so that the time of every crossing event reaches its guests'
  state: `beacons` (sixteen RV32 machines on one bus whose devices send their guest's word
  to every other machine and fold what arrives into a word the guest adds into its loop),
  `wires` (eight machines in a ring of cross wires at eight rates), `relays` (machines
  asleep until a message wakes them, passing it on), `windows` (a window chain beside
  machines exchanging messages), `pair` and `mips-pair` (the test boards `pair-test` and
  `rv32-mips-pair-test` with their firmware, one thread group each, beside two of the
  tester's machines on their bus and wires), `cycles` (two 6502s on their cost tables, an
  RV32 of two harts on cycle clocks in rounds, one at 2/3 of its root, one on the
  instruction clock, a 6502 at one cycle an instruction), `takeback` (a relay asleep hearing
  two senders on one bus: messages queued to it as it parks, and due at the tick its turn
  ended on), `stops` (six machines at unlike rates of which three stop, beside messages,
  cross wires and a relay asleep), `parks` (bursts of messages to five machines asleep and
  nothing between, a pause point in each silence) and `mates` (a busy machine and a mate
  asleep in one thread group, the mate passing on to a machine of another group): eleven,
  and `cycle-costs` (pinned as a defect until 22.17's fix, now one of them), with `held`
  since (machines held short of their grants at once, 22.17). The board worlds take their images by
  `--image-a`, `--image-b` and `--image-mips` (meson passes them; a world without its
  images is left out with a line).
- **The reference** (`dtester check`, the unit suite's `tester-reference`): the turn runner
  run to pause points t1 < ... < tk drawn from the world's seed, half on event times (or
  from a probe run's events where a world has no formula for them), through five routes
  that must give one record: the whole run, short steps, random bounds, bounds at each
  event and a picosecond either side, and a world snapshot taken at the middle point,
  restored and run again. A record at each pause point is the world snapshot's digest, each
  machine's own, and each machine's event order (how many crossing events its devices took
  in, and a hash of them in the order taken), so that a mismatch names the first machine and
  whether its events or its state differ. Since clean-up stage 4b (`cc6ad1e`) also ahead
  runs, the world counterpart of `test_cut --ahead`: the snapshot at the middle point, the
  world run on past it for a stretch drawn from a seed (a picosecond to the end), restored
  whole and with `uam_world_snapshot_restore_changed`, the world's and each machine's digest
  and event order then the middle point's, and every later record the reference's: eight
  stretches a world, each restored both ways; `--interp` runs every machine on the
  interpreter (`tester-reference-interp`).
- **The threaded runs** (`dtester threaded [SEEDS]`): each world on its default workers, on
  two, restored, ahead (two stretches, restored whole and partly), and on SEEDS perturbed schedules (`perturb_seed`), one in four with
  `group_below` set, against the reference at every pause point, and every late count (link
  ports, cross-wire inboxes) 0. A world with stops runs under `UAM_WORLD_END_FIRST`: each run
  must end at the next stop in world time, there the stopped machine and every machine at
  or behind its time must equal a turn-runner run bounded at that time in their own state
  (clock, events and their order, guest word: not snapshot digests, 22.6), and the machines
  past it must be exactly those `uam_world_ahead` marks.
- **The turn check** (clean-up stage 8). Each turn is held to the reference as it ends: its
  start the last one's end, its end within its limit, no event of the reference's passed
  untaken, each event the reference's of that number, and no machine left able to run on
  where a run returned at its bound (`uam_world_turns_forced` asked again). The repeated run
  on the turn runner gives the reference's turns one by one; a threaded turn's limit is host
  timing's and is judged by what it passed. A mismatch names the first turn. The core's two
  run functions are wrapped at link time: no hook in the library.
- **The draws.** At each look of a worker a seed draws a yield (1 in 8), a sleep of up to
  63 us (1 in 256), a yield between the read and the take-in (1 in 8), a pause of 1 to 16 us
  between the reads of the acts and of the parks (1 in 8), a pause of a machine parking
  before its park is set (1 in 4 parks), a pause after a turn's publish (1 in 64), a pause of
  a sender that woke a parked machine (1 in 4 wakes, clean-up stage 8) and a cut of the turn
  (1 in 4); at sealing, the workers (1 to the least of the groups and the
  processors; `threads` if set) and the deal of groups to workers. Each draw is counted
  (`uam_world_threaded_draws`, internal). A seed draws the same choices on every run; how
  many looks a run has, and so which turns the cuts fall on, is the host's timing.
  `dtester draws` checks that every kind is taken and that two runs of a seed draw alike.
- **Replay.** A failing run prints `dtester replay WORLD SEED [--route R] [--restored]
  [--threads K] [--group-below PS] [--planted]`, which reruns it, says where it first
  differs and prints the choices drawn.
- **Watchdog.** A run in which no machine moves for `--watchdog S` seconds of host time
  (default 20, 0 none) is a hang: the tester prints it with its replay line and fails. (Until
  clean-up stage 8 a run of over 20 s was one, which eight testers on two processors reached.)
- **The planted race** (`dtester planted`, `tester-planted`): a test hook of the runner
  takes a machine's queues in before its grants are read, the order 22.1 found wrong, and
  the workers step by a token (each step the read and turn of one look and the take-in of
  the next), so the reversal bites at every look whatever the host's timing; it must be
  found, and is, at the first seed (`c33b253`).
- **In the suite.** Short mode in `meson test` (unit suite): `tester-reference`,
  `tester-threaded` (8 seeds a world), `tester-planted`, `tester-draws`, about 7 s alone on
  the 12-processor host. Long mode is the `threads-long` suite (`meson test -C build
  --suite threads-long`), left out of the default run by the default test setup: a test a
  world (`tester-long-WORLD`, 200 seeds, every route, one run in eight restored), about 75 s.
  `tester-cycle-costs` was an expected failure until 22.17's fix.
- **The thread sanitizer.** `test_threaded`, the tester's modes, `test_xq`, the world tests'
  threaded builds and `uam-run --threads` over the pair boards ran with no report in a
  sanitizer build (`docs/threads.md` has the recipe). The sanitizer does not see the loads
  and stores of emitted code, and models the asymmetric fence's pairs as relaxed atomics
  (it checks them for races, not for the store-load order); the digests see the first.
- **What it found.** Two defects of the runner and one of the run loop, each fixed with a
  test: a machine parked and counted out that a mate of its group handed an event was never
  woken (`e9d36a2`); a parking machine's park could be taken back unseen by a reader
  (`159879c`); a stall round was not counted when a message due at a turn's end was taken
  in after the turn (`7ac9ae3`, 22.12).
- **Its limits.** It samples schedules; it cannot prove that none is wrong. Six reversals of
  the runner's protocol were planted by hand, one at a time in a scratch copy, not
  committed:

  | Reversal | Short mode | Long mode |
  |---|---|---|
  | a turn's act published before its events are queued | found: 8 worlds, the first run of each | found |
  | the dependencies' park and state read before their acts | found: 4 worlds (relays first, seed 4), after the pause between the reads was added (`f60c6eb`) | found |
  | a parking machine's look at its queues' flag removed | found: `takeback`, `parks` (after T4b's worlds) | found |
  | a group mate woken after the act's publish, not before | found: `mates` | found |
  | END_FIRST's bound not read again after the slots | missed | missed |
  | the heavy fence after a park's store removed | missed | missed |

  The last two are blind spots by their nature. The first lets a machine take, on a grant a
  stop further on would have lowered, at most one more turn of half its least lookahead:
  the turn is valid (its events are all in), it ends where host timing could have left it
  anyway, and the machine is marked ahead, so no record under 22.6's contract shows it. The
  second is a store buffer's window on the sender's side (on x86-64 the light fence is a
  compiler barrier and the parker's sequentially consistent exchange a full barrier on its
  own side only): no drawn pause widens it, and the sanitizer does not model store-load
  order; on x86-64 it cannot be reached. Both rest on the protocol's reasoning in
  `threaded_runner.c` only (22.17).
- **The schedule seed of 5.8 is another thing:** it changes the interleaving of harts, which
  a guest sees. `perturb_seed` changes only the host's schedule, which no guest sees.

### 22.11 What must not move, and the bars

**Must not move, in any stage:** every row of the identity gate (`tools/identity.sh base
REF` and `code REF`); the logs of `test_link`'s and `test_world`'s exact worlds and the
process link tests; every world test on the turn runner (`world-run`, `world-hub`,
`world-input`, `world-monitor`, `world-gdb`, `world-fuzz`, `world-fuzz-run`, `world-smoke`);
every record of a machine's state stream and the snapshot format; the speed of a default
board (`tools/xbench.sh --per-kernel --times` and `--os` within noise, the fuzz throughput
A/B on `rv32-ref` within 2 %); `tools/xbench.sh --world` within noise. None moved (22.13).

**The bars,** threads against the turn runner on the same host, the study's shapes
(`wbench`'s busy loop, 50 M ticks a machine, turns of half the lookahead), read by
`tools/xbench.sh --threads`: each shape under the turn runner and the threaded runner,
interleaved, medians of 5 runs (25 for the shapes with crossing events and their twins
without, a crossing event's figure being a difference of two medians of processor time).

**The figures of record,** 2026-12-21, at `518f6f4` (the tree of this section: T6 changes
no code), on the 12-processor host (6 cores, a virtual machine) quiet: the one-minute load
average 0.65 to 0.96 before each run, nothing else running. Five `xbench --threads` runs
one after another; each cell is the median of the five runs' figures, the range in
brackets. Turn and threads in ms (a crossing event in ns of thread time, the tester in s);
the ratio is turn / threads, the speed-up:

| Figure | Bar | Turn runner | Threads | Ratio | Verdict |
|---|---|---|---|---|---|
| digests at every pause point, every tester world and seed | equal, 0 late | | equal | | pass, 5 of 5 |
| two busy machines, lookahead 4096 | 1.6 | 19.8 [19.6..19.8] | 11.3 [11.2..11.3] | 1.75 [1.74..1.76] | pass, 5 of 5 |
| two busy machines, lookahead 1024 | 1.25 | 21.5 [21.3..21.6] | 16.3 [16.1..16.3] | 1.32 [1.31..1.33] | pass, 5 of 5 |
| four busy machines, lookahead 4096 | 2.8 | 40.1 [39.8..40.2] | 12.0 [11.9..12.2] | 3.33 [3.29..3.37] | pass, 5 of 5 |
| eight busy machines, lookahead 4096 | 4.5 | 82.4 [81.7..82.7] | 13.7 [13.5..13.9] | 6.02 [5.95..6.04] | pass, 5 of 5 |
| eight busy machines, lookahead 1024 | 2.5 | 97.6 [97.3..97.9] | 30.7 [30.4..31.9] | 3.19 [3.06..3.21] | pass, 5 of 5 |
| sixteen busy machines, lookahead 4096, default workers | 3.0 | 172.2 [170.4..172.4] | 33.0 [32.7..41.9] | 5.19 [4.11..5.27] | pass, 5 of 5 |
| eight machines with no link, against eight times one machine | 6.0 | 76.5 [75.9..76.8] | 10.3 [10.3..10.5] | 7.37 [7.25..7.44] | pass, 5 of 5 |
| a world in one thread group, against the turn runner | 0.97 | 45.1 [44.6..45.5] | 44.7 [44.6..45.1] | 1.006 [1.000..1.010] | pass, 5 of 5 |
| a world on one worker, against the turn runner | 0.97 | 45.1 [44.6..45.5] | 44.9 [44.6..45.1] | 1.009 [0.994..1.010] | pass, 5 of 5 |
| a world of one machine, against the turn runner | 0.99 | 9.56 [9.49..9.60] | 9.49 [9.46..9.53] | 1.006 [1.000..1.011] | pass, 5 of 5 |
| a crossing event, thread time (turn: a message in a turn) | 150 ns | 51.0 [50.5..51.3] | 97.0 [91.1..102.8] | | pass, 5 of 5 |
| eight machines, a message each every 1000 ticks, lookahead 1024 | 4.0 | 112.4 [111.6..112.6] | 27.1 [27.0..27.9] | 4.13 [4.04..4.18] | pass, 5 of 5 |
| the tester's short mode (turn: the reference check; threads: `dtester threaded 4` and `planted 16`) | 15 s | 0.44 [0.43..0.44] | 1.17 [1.17..1.19] | | pass, 5 of 5 |
| eight machines with no link, against the turn runner | | 75.4 [75.2..76.3] | 10.3 [10.3..10.5] | 7.28 [7.18..7.39] | (no bar) |
| eight machines, the folding loop without messages | | 55.1 [54.9..55.3] | 13.5 [13.5..13.8] | 4.07 [3.99..4.09] | (no bar) |
| eight machines in a ring of cross wires, a change each every 1000 ticks | | 56.7 [56.5..56.9] | 14.6 [14.5..14.6] | 3.89 [3.88..3.92] | (no bar) |
| a cross-wire change, thread time (turn: in a turn) | | 73.4 [72.8..74.6] ns | 177.4 [162.7..181.5] ns | | (no bar) |

Every row meets its bar in the median and in every one of the five runs. The study's
figures for the same rows are in the table of bars below; the turn runner's column matches
the study's turn-runner column within 2 %, and the message row's study figure (176.6 ms)
was the prototype's own sequential runner, slower than ember's turn runner (112.4).

**The figures depend on the host being quiet.** The threads wait for each other at every
half lookahead, so a worker whose processor is taken by other work holds back every machine
that hears from it. Readings of the same rows on this host while other work ran were 30 to
40 % lower on the rows with crossing events: eight machines exchanging messages 2.7 to 3.2
(against 4.13 quiet) and a crossing event 160 to 176 ns (against 97). The misses recorded at
T3 and its fix round (22.13: messages 2.55 to 3.29, a crossing event up to 193 ns before
`6b16284`) are of that order; the host's load at those readings was not recorded. Read the bars with the one-minute load
average below 1.0 and nothing else running; `uam-run --threads` warns where the host has
fewer idle processors than workers (22.9).

The bars as set, and the study's figures beside them:

| What | Bar | Study |
|---|---|---|
| the threaded runner's digests at every pause point against the turn runner's, every tester world and seed | equal, 0 late | equal in 320 runs, 0 late |
| two busy machines, lookahead 4096 / 1024 | 1.6 / 1.25 | 1.78 / 1.40 |
| four busy machines, lookahead 4096 | 2.8 | 3.35 |
| eight busy machines, lookahead 4096 / 1024 | 4.5 / 2.5 | 5.42 / 2.97 |
| sixteen busy machines, lookahead 4096 (default workers) | 3.0 | 3.69 (6 workers), 3.49 (12) |
| eight machines with no link, against eight times one machine | 6.0 | 7.33 |
| a world in one thread group, or on one worker, against the turn runner | 0.97 | (the turn runner's code) |
| a world of one machine under the threaded runner, against the turn runner | 0.99 | 1.00 |
| a crossing event between threads, thread time (`wbench tbeacon`) | 150 ns | 89 to 125 |
| eight machines exchanging a message each every 1000 ticks, lookahead 1024 | 4.0 | 5.38 (against the prototype's sequential runner) |
| the tester's short mode in `meson test` | 15 s | 30 s for 320 runs (prototype) |

The study's host had 6 cores; on a host of fewer the multi-machine bars scale down and are
read as the same ratios.

### 22.12 Tests

- **`test_threaded`** (`tests/unit/test_threaded.c`, the unit suite's `threaded`): what is
  the threaded runner's own. Six machines (a bus, a relay asleep in `wfi`, a ring of cross
  wires at unlike rates, a machine alone) on 1 to 6 workers and on 6 perturbed seeds;
  machines stopping; `group_below` and a window chain; cuts at random bounds; END_FIRST with
  the marks and the snapshot refusal; stops from another thread and from a signal handler;
  snapshots across the runners; every refusal naming both bricks; `test_group_wake` (a
  sleeper woken by its group, `e9d36a2`) and `test_takeback` (a relay that takes its park
  back, `159879c`), each against the turn runner at every pause point.
- **The world tests again on threads:** the `-threaded` and `-threaded-seeded` builds of
  `test_world`, `test_cross_wire`, `test_link`, `test_remote` and `test_world_snapshot`
  (`tests/unit/threaded.h`, which fails a build in which no world ran on two workers), and
  their `-queued` builds (the turn runner on the queued path).
- **`test_xq`**: the crossing queue, with a two-thread stress.
- **`test_stop_wait`** (`tests/unit/test_stop_wait.c`) and `stop-wait-run`
  (`tests/runner/stop-wait-run.sh`): the run-loop quirk's probes, fixed by T1. A stop asked
  from a timer while the harts wait stands at the tick asked, with and without a later
  timer, on a world of two and on a board of one, whole and cut every 333 ns, under seven
  variants of the stopped machine (one hart or two; the instruction clock or a cycle clock
  per hart; asleep in `wfi` or spinning on a jump to itself), a stop from the host bridge's
  idle or poll, and the stall count's livelock, which comes at the same tick however a run
  is cut, a timer armed at a piece's end before or after the piece ran included
  (`7ac9ae3`).
- **The tester** (22.10): `tester-reference`, `tester-threaded`, `tester-planted`,
  `tester-draws`, `tester-cycle-costs` (an expected failure until 22.17's fix) and the
  `threads-long` suite.
- **`world-threads`** (`tests/world/world-threads.sh`, the `world` suite): `uam-run
  --threads` against the turn runner. The pair boards are one thread group each (their
  window), so their runs (whole and to `--max-time`, `--threads`, `=2`, `--threads-group`)
  must equal the turn runner's byte for byte. Two thread groups that talk are `pair-test -o
  join=none` with `linktest.elf` on both and `net0` of each on the bus `wire` at 50 us: to
  `--max-time` on the interpreter and the JIT, with `--threads`, `=2` and `--threads-group`
  below and above 50 us, each machine's lines in order, every line, the closing part in
  place, consoles, `-d`, digests and the saved snapshot byte for byte; the turn runner's
  snapshot loaded and run on threads; `--stats`' lines; runs ended by a's stop (0) and by a
  breakpoint in b (127) with the marks and lines of 22.9; every refusal (an arbitrated bus by
  `pair-test -o arbitrated=BUS`, `0cb15f0`); scripted consoles taken; `--help`.
- **Benches:** `wbench` shapes `tbusy N L T`, `tapart N T`, `tbeacon N L P T` and `twire N L
  P T`, each taking a runner (`turn` or `threads[=K][,group=TICKS]`); `tbeacon` and `twire`
  with P = 0 send nothing (the baseline a crossing event's cost is measured against); runs
  print `cpu=`, the process's processor time. `wbench tsmoke` is the unit suite's
  `world-threads-shapes`: every shape small, the instructions asked, the twins equal.
  `tools/xbench.sh --threads` runs the table of 22.11.

**Guest-visible changes:** none on a board of one machine but T1's (decision 6), which
changes where a machine stands when a timer or the host stops it while its harts wait, spin
or run on the JIT, and the stall count of a run cut inside an idle; and `7ac9ae3`'s, which
counts a stall round where its timers fire, so a timer armed after a run that stopped at
its limit short of the next, due at that very tick, counts the round it did not before (a
board of one's livelock tick moves only if its program arms such timers between runs). No
board in the tree meets either: the identity gate and the emitted code were identical
across both.

### 22.13 Stages

**Landed one at a time on main,** each gated against the commit it started from, each
closed by at most one ABI version. Order as landed: T0 to T3, the fix round after T3, the
checkpoint, T4, T4b, T5, T6. **Every stage passed:** `meson compile -C build`; `meson test
-C build`; `tools/identity.sh base REF` and `code REF` identical; `test_link`'s and
`test_world`'s exact logs unchanged; the default bench (`--os`) and the fuzz A/B; from T3,
the tester's long mode, the thread sanitizer build and 22.11's bars (read, and reported
where missed).

| Stage | Commits | ABI | What it changed, and where it departed from the plan |
|---|---|---|---|
| **T0. Bench and pins** | `3c3c292` this section's draft, `060a26f` `wbench`'s threaded shapes and `xbench --threads`, `74e6466` `dtester`'s reference half, `b24fabb` the quirk's probes pinned, `a6cd9a8` the decisions | | No library change. The turn runner's figures matched the study's turn-runner column within 2 %. The tester found the stall count's dependence on cuts (22.1), carried as an exception until T1. |
| **T1. The run-loop quirk** (decision 6) | `0128286` a stop asked from a timer, after timers fired or the host poll, seen at its tick (a busy hart on the JIT too), `6a66a8e` the stall round counted after the skip is cut, `8dd7ffa` the probes turned, `367bc17` docs | | Guest-visible only where the quirk is met, which no board does; the identity gate identical. 138 of `test_stop_wait`'s 190 checks failed before. Step 6's "stop followed by a spin skip" (19.22) was the same defect. OS timings 0.982 to 1.007, fuzz 1.002. |
| **T2. Ground, still one thread** | `e932c18` the stop flags C11 atomics, `40c79fd` the crossing queue and `test_xq`, `1277cc3` the hub's routing table, `3dd0d9c` crossing events through queues behind an internal switch, `5a8e583` published slots, `1f99a21` whole lines, `8baeafc` `uam_machine_cross_late`, `fc8c7c9` docs | 73 | The turn runner keeps the sender's path (the queued one cost 1.05 to 1.38 of it); the queues serve threads only. `--world` rows 0.92 to 1.01, OS timings 0.992 to 1.017, fuzz 0.995. |
| **T3. The threaded runner** | `6d7f1f9` a timer's order class, `9e9b629` the runner (`threaded_runner.c`, `hostwait.c`, the refusals, `test_threaded`), `1d4816f` the world tests on it, `8271eb9` `dtester threaded` and `planted`, `wbench`'s placement, `f13b7fe` a test's socket file, `9d83906` docs | 74 | The slot's `seq` and a due time of what is in flight dropped; a mask of sleepers and a word per worker; the asymmetric fence; the quick path; the order class (22.3, 22.4, 22.15). Every tester world and seed equal, 0 late; the planted race found; the thread sanitizer silent. One bar missed on that day's readings: messages 3.17 against 4.0; a crossing event 147.9 ns [134.8..155.2], at the bar's edge. Fuzz 0.977 to 0.982 of `fc8c7c9`. |
| **Fix round after T3** | `5e77ead` the restore's scan of clean dirty-bitmap words in a loop of its own, `93c599f` `xbench --threads` runs the event shapes 25 times, `6b16284` an event moves one cache line between the threads, `c33b253` the planted race made certain by a token schedule, `884d205` docs | | The fuzz loss was the restore loop's placement in the link, not the runner: fuzz 1.026 of `fc8c7c9` after. A crossing event 193 ns before `6b16284`, 140 after; messages 2.55 to 2.90, still missed (97 ns and 4.13 on the quiet host of 22.11). |
| **Checkpoint** | | | The owner saw T3's figures and went on. |
| **T4. The tester as a suite** | `e9d36a2` **a runner defect**: a machine asleep woken by a mate of its thread group (`test_group_wake`), `f2b5a5c` the draws counted, a seed's workers taken from `threads`, `1480f7f` the worlds `pair`, `mips-pair`, `cycles`, the pinned `cycle-costs`, long mode, replay, draws, `threads-long`, `f60c6eb` three drawn pauses, `320204c` docs | | Machines on cost tables are not exact under cuts, on either runner (22.17; fixed since). Short mode 6.8 s alone, long mode 67 s. The AArch64 build passed the short mode and three worlds' long mode under user-mode emulation on the x86-64 host. `xbench --threads` within noise after each runner change. Fuzz 1.023 of `fc8c7c9`. |
| **T4b. The tester strengthened** | `159879c` **a runner defect**: a parking machine's park taken back unseen (`test_takeback`), `7ac9ae3` **a run-loop defect**: a stall round counted where its timers fire, `7209a87` the worlds `takeback`, `stops`, `parks`, `mates`, END_FIRST ends compared, the watchdog, `3538ee3` docs | | Four of the six planted reversals found, two blind spots (22.10). Several harts on cycle clocks keep the old count (22.17). Short mode 6.9 s, long mode 73 s. OS workload 0.987 to 1.019 (geometric mean 1.003). |
| **T5. `uam-run --threads`** | `b36b959` `--log-pc` and `--break` lines under the stream's lock, `0cb15f0` `pair-test -o arbitrated=BUS`, `c9472d8` the options, refusals, marks and lines at a stop, `--stats`' lines, the warning, `--help`, `3a49032` `world-threads`, `518f6f4` docs | | No library change. No digest at all at a stop with a machine ahead (decision 5 had some); the runner refuses host input itself; `--stats`' block counts follow the cuts (22.15). `world-threads` 20 times on 8 processes and 30 beside ten busy loops, no failure; `meson test` 656 ok and 2 expected failures; `threads-long` 11 ok; the AArch64 build passed `world-threads` and `world-run` under user-mode emulation; fuzz 1.006 of `320204c`. |
| **T6. Docs and the record** | `8b26451` comments (`world.h`, `machine_core.h`, `hostloop.c`), then this section, `docs/threads.md`, `docs/world.md`, `docs/link.md`, `docs/architecture.md`, the README, `TODO.md` and the skills | | No code change: the identity gate and emitted code identical to `518f6f4`. The figures of record in 22.11, every bar met on a quiet host. END_FIRST's contract stated as it holds (22.6). |
| **After T6: `uam_world_stop` on one worker** | `b095a77` the stop from any thread on one worker or one thread group (`test_threaded`'s `stop_one`), then 22.3, this row and 22.17, `world.h`, `machine_core.h`, `docs/threads.md`, `docs/world.md`, `TODO.md` | | On one worker the stop stores only the flag and its status; the thread running the world ends the turn at each machine's host poll (every 2^20 blocks), by the turn runner's own path; the turn runner's code unchanged (`stop_one` drew its stop over host time and failed under load, the run ending before the stopper woke: `af767c6` places it, before the run, after it, or in it with the machine held at a drawn tick until the stop is asked, every placement then certain). `meson test`, the threaded tests 20 times, `threads-long` and `world` 10 times passed; the tester equal. The sanitizer reported 9 to 11 races on the new test at `d50c0b6`, none after. The identity gate and emitted code identical to `d50c0b6`; `xbench --threads`' one-group, one-worker and one-machine rows 0.995, 0.998, 1.005 (1.007, 1.007, 1.003 before). |

### 22.14 Risks, and what became of them

- **A missed ordering edge.** One wrong memory order between publishing, reading and taking
  in gives a rare late event and a silent divergence (the study's first prototype). The
  order is written in one place (`threaded_runner.c`'s header), the late counts are checked
  in every test, and the tester found two such defects of the built runner (`e9d36a2`,
  `159879c`) and four of six planted reversals; two orders remain covered by reasoning only
  (22.10, 22.17).
- **A path that writes another machine.** The library's own are the three of 22.1, now
  through queues; a board's are its own: `docs/threads.md` states the rule (a device reaches
  another machine only through a link port, a cross wire or a window), and the sanitizer
  build ran the tester's board worlds and `uam-run --threads` over the test boards.
- **Hosts.** The figures are one host's: 6 cores, a virtual machine whose sleeping wake
  costs 31 to 39 us; a loaded host reads far lower (22.11). Nothing was run on an AArch64
  host: the AArch64 build passes the tester and `world-threads` under user-mode emulation on
  x86-64, whose ordering is stronger than the AArch64 hardware's (22.17).
- **Workloads unlike the study's.** The busy loop is the fastest guest the tree has, so turn
  costs look their largest; machines of unlike speed bound each other; real firmware of
  several machines exists only in the test boards.
- **Stop-ended runs** (decision 5) are where a threaded run and a turn runner's differ: the
  tools that read a world there are refused or marked, and the contract is the machines'
  own state, not their snapshots' bytes (22.6).

**A stage would have stopped and come back to the owner** when a row of the identity gate
or the emitted code moved, an exact log moved, a world test on the turn runner changed, the
tester found a mismatch or a late event the stage could not explain and fix, the sanitizer
reported in library code, a bar was missed by more than noise at T3 (reported at the
checkpoint, not tuned past), or a contract of 21.2 to 21.4 had to change. The tester found
three defects, each explained and fixed in its stage; nothing else did.

### 22.15 Departures, gathered

**From the accepted decisions (22.16) and the plan above:**

- **Decision 5's digest at a stop:** decided as the world line and `-d` printed for the
  machines not ahead. The world line is a world snapshot's digest, refused while a machine is
  ahead, and a machine's own digest behind the stop varies with what machines ahead sent it
  (22.6): `uam-run --threads` prints no digest at such an end, a line saying why; `-d` is
  printed for the machines not ahead.
- **Decision 7:** arbitrated and custom buses are refused on two workers or more whatever
  the groups, not only where machines of two groups share one (the per-group condition is
  not built).
- **Decision 8, host input:** the library refuses a live backend at sealing after the seal
  ops; `uam-run`, which holds its consoles until the run starts, refuses them itself before
  sealing.
- **22.3's slot:** `seq` and a due time of what is in flight are gone; `sleepers` is a mask
  of workers, each sleeping on a word of its own; `park` is a word of the slot; the
  asymmetric fence and the quick path were not in the plan.
- **A timer's order class** (ABI 74), not in the plan: needed for snapshots of one result to
  be byte-equal whatever the moment of a take-in.
- **`uam_world_ahead`** and its mark over later runs, not in the plan (a machine of no edge
  runs to a run's bound in one turn and stands past a lower bound of the next run).
- **`--stats` at a pause point:** its block counts follow the cuts (22.9).
- **Several harts on cycle clocks** keep the stall count at the idle (`7ac9ae3`; 22.17).
- **The test boards are one thread group** each (their window), so `world-threads` adds two
  thread groups that talk from `pair-test -o join=none`.

**From older sections as written:**

- **5.8, "a host thread per machine":** a worker per thread group, at most one per
  processor, the calling thread one of them.
- **5.8, "each machine publishes its clock and its promise to stay quiet (until its next
  timer)":** it publishes the world time from which it may act and whether it is parked; a
  promise until its own next timer is not published (any instruction can send). 19.8's floor
  and promise of a cycle machine are not published either: its act is its world time.
- **5.8, "reads its neighbours' and takes a new one":** it reads them, then takes its queues
  in, in that order; a turn ends at half the smallest latency from another group.
- **5.8, "a machine with nothing to run sleeps; its thread costs nothing":** a worker spins
  for about one wake's cost before it sleeps, and a wake costs 31 to 39 us.
- **5.8, "the in-process hub delivers into a peer's node from the sender's thread; the
  threaded runner replaces that path":** across groups, a queue per (sender, receiver);
  within a group, and on the turn runner, the path stays.
- **5.8, "run on as many host cores as there are machines":** on as many as there are
  groups and processors; a window joins its reader and owner.
- **8.2:** the tester runs one workload under the turn runner and the threaded runner,
  randomising the host's schedule by yields, sleeps, pauses, cuts and worker counts, not
  affinities, and compares world snapshot digests at pause points bounded in world time.
- **2.1's table, "number of host threads: always":** at pause points bounded in world time,
  and at a stop-ended one for the stopped machine and every machine behind it in their own
  state; not for the machines ahead of a stop.
- **Section 10:** parallel coprocessors come from step 9 only where they are coupled by link
  messages or cross wires with a latency; a remote window joins its reader and owner.
- **21.9:** host input is refused on threads (decision 8); the step 8 text stands for the
  turn runner.
- **21.4 and 21.15's decision 2:** answered: reader and owner in one group; neither
  versioned pages nor timed requests and replies (22.5).

### 22.16 Decisions, as taken

The owner took all eleven on 2026-12-20, each as recommended: 1(a), 2(a), 3(a), 4(a), 5(a),
6(a) (the run-loop quirk fixed in this step, first, as T1), 7(a), 8(a), 9(a), 10(a), and 11
as written. Each is kept below with the options it was chosen from and what it costs, for
the record; 22.15 says where the tree departs from one.

1. **The shape of step 9.** (a) A threaded runner of workers over thread groups of machines,
   harts of a machine on one thread, crossing events through queues, windows grouped, the
   tester, `uam-run --threads`. (b) The same without `uam-run`. (c) A thread per machine as
   5.8 wrote, no groups, windows in lockstep on two threads. *Taken: (a).* (c) is 10 to 30
   times slower than the turn runner past the processor count and 0.37 to 0.79 of it on
   windows accessed more often than every few thousand instructions.
2. **How many workers by default, and how they wait.** (a) The least of the groups and the
   online processors; spin about one wake's cost (50 us) then sleep; more threads than
   processors refused. (b) The physical cores only. (c) Spin without sleeping. *Taken:
   (a),* with `threads` and `spin_ns` in the config for the board that knows better; (c)
   burns a processor per waiting worker for the whole run.
3. **Grouping machines joined by short edges.** (a) Windows only by default; `group_below`
   (and `--threads-group`) groups below a latency the user names. (b) A default threshold.
   (c) Adaptive grouping at run time. *Taken: (a):* the break-even depends on the machine
   count and the guests' speed, which a default cannot know.
4. **Remote windows on threads.** (a) Reader and owner in one thread group, the catch-up
   unchanged. (b) Lockstep on two threads. (c) Versioned pages. (d) A window brick answered
   by timed requests and replies. *Taken: (a)*; (d) left until a board asks for a parallel
   coprocessor reaching memory through a window rather than through messages.
5. **What a run ended by a stop promises on threads.** (a) Mark the machines ahead of the
   stop in the closing lines; refuse `--save-snapshot`, and print `--state-digest`'s world
   line and `-d` only for the machines not ahead. (b) Print and save everything, marked as
   host-timed. (c) Keep a world snapshot at each pause bounded in time and replay from the
   last one on one thread up to the stop. *Taken: (a)* (as built, no digest at all: 22.15).
6. **The run-loop quirk of 21.17.** (a) Fix it in this step, first (T1). (b) Leave it and
   document that on threads such a stop's time is host-timed. (c) Refuse the threaded
   runner on a world whose devices can stop their machine. *Taken: (a).*
7. **Arbitrated and custom buses of the world's hub on threads.** (a) Refused at sealing
   where machines of two groups share such a bus. (b) Settled under a lock of the hub. (c)
   Such a bus's members grouped onto one thread. *Taken: (a)* until a board asks (as built,
   refused on two workers whatever the groups: 22.15); (c) is the cheap later step.
8. **The tools on threads at first.** (a) Refused: the monitor, gdb, host input, the fuzz
   harness, the tools' calls; taken: scripted consoles, traces, rules, guards, watches,
   history, snapshots at pause points, `-d`, `--state-digest`, `--stats`. (b) All-stop for
   the monitor and gdb on threads. (c) Host input handed by the calling thread to a
   machine's queue. *Taken: (a);* a user debugging or fuzzing drops `--threads`, which
   changes no result.
9. **How threads are chosen.** (a) A world brick placed by a program and by `uam-run
   --threads[=K]`. (b) A board option. (c) An environment variable. *Taken: (a)* (rule 2: a
   choice is a brick placed; nothing changes a default).
10. **The tester in the suite.** (a) Short mode in `meson test`, long mode in `--suite
    threads-long`, the sanitizer build run at each stage from T3. (b) Everything in `meson
    test`. (c) Long mode only, by hand. *Taken: (a).*
11. **The bars** of 22.11. *Taken: as written.*

### 22.17 Open after step 9

What the stages recorded as left, merged, with what later stages closed taken out. Nothing
here changes what a guest sees on a board of one machine or a world on the turn runner
unless it says so; each fix is a gated change of its own. What the owner has decided since
is under "Decided after step 9". The items marked *fixed* are kept as the record the code
and the tests refer to. Gone through again on 2026-12-27; *(not re-checked)* as in 21.17.

**Defects and contracts**

- **Several harts on cycle clocks and the stall count.** `7ac9ae3` counts a stall round
  where its timers fire, except on a machine of several harts on cycle clocks, which keeps
  the count at the idle (its rounds fire timers met inside a round uncounted, and counting
  at the fire would change its livelock tick, `test_stop_wait`'s 212992). On threads such a
  machine, asleep and woken by a message due at the tick its turn ended on, could count a
  stall round fewer than on the turn runner. *Re-tested after the turn cuts (23.19, "Turn
  cuts"):* the tester's `takeback-harts` world (takeback with its relay two harts in rounds
  on unit-cost cycle clocks, both asleep) showed it, and wider than written: the stall count
  in such a machine's snapshot depended on where its runs were cut **on the turn runner
  already** (the random and events routes differed from the reference), on `8d5f5b1` as
  after the turn cuts. *Fixed* (2026-12-23, P2-pre of the turn-cuts study, no ABI or
  format change): two ways a run that ended in the rounds' idle went on otherwise than the
  run not cut. (1) An idle that stopped at the time limit short of its timer left the round
  over for the next run, which then fired what was due at the floor between turns before
  its idle: a timer armed in between and due at that tick (a message due where the turn
  ended) fired uncounted, where the idle of the run not cut reached it and counted it
  (the random route). (2) An idle that stopped with nothing armed (`UAM_STOP_DEADLOCK`: a
  machine that parks) left the round at its start, and the next run, woken by a message,
  began a round whose harts met the message's timer by catching up to it, uncounted (the
  events route, and threads). Now an idle that stops the run (the time limit, nothing
  armed, a stop asked) leaves the round over with nothing run in it (`slice_left` 0,
  `slice_cpu` past the last hart: state the rounds record holds already), and the next
  run goes on with the idle itself, before anything else, as the run not cut does: a
  timer due where it stopped is reached by the idle (a skip of 0) and counted there. The
  count's place (the idle) is unchanged, so no run that is not cut changes: `test_stop_wait`
  (212992 among its 196 checks) as before, `tools/identity.sh base` and `code` against
  `3cb9d5c` identical (276 and 176 files). `takeback-harts` is an ordinary world on the
  turn runner now (`tester-takeback-harts` kept by name, among `tester-reference`'s
  worlds); its threaded runs showed the next item, so the threaded modes left it out unless
  named (`DT_TURN_ONLY`) until that was fixed; it is among the threaded modes' and
  `threads-long`'s worlds again. Counting at the fire on such
  machines (7ac9ae3's rule as it stands) was not needed and would have moved the livelock
  tick.

- **A message due at the tick a turn paused at** (found 2026-12-23; *fixed* the same day,
  the owner's choice (a), below). With `takeback-harts` in the threaded modes, about one
  threaded run in 150
  differed from the reference at a pause point (`dtester replay takeback-harts 0 --route
  whole --threads 4`: 10 of 1500 at `d3bb2a0`, 3 of 900 after P2a; at `7c53bb6`, the stall
  count left out of the digest, 65 of 1500; seen in `tester-threaded` and `tester-draws`, in
  three of four rounds of `--repeat 20`): m2's second hart
  behind. The run to the bound (274400, both harts in wfi, the round's end 274500) differs
  by whether the message due at 274400 is armed before it: armed, the first hart's wait
  reaches its barrier (the timer) at the limit, the limit falls on the barrier and ended the
  turn (the barrier was tested first then), the second hart catches up to it, and the
  run pauses with both at 274400 (the reference's state); not armed yet (on threads a
  message due at the bound may be taken in after the run), the first hart pauses inside its
  turn at the limit (19.9, decision 1B) and the second stays at 274280. The run after is the
  same either way (the first hart at its barrier ends its turn, the second catches up, the
  timer fires), so only the state at the pause differs: its digest at that time point
  depends on the order the message was taken in. Not a stall-count matter (with the stall
  count, the rounds record or `fire_floor` left out of the snapshot it still differs; the
  harts' cycles do). Two ways to make the pause state one: (a) a limit that falls on a
  barrier pauses inside the turn as any limit does (the barrier tested after the limit), so
  the second hart is behind in both orders; this changes the state at such pauses on the
  turn runner (cut pins where a cut falls on a timer's tick may move); or (b) the runner
  takes in, before a run of such a machine to a bound, every message due at the bound (a
  runner-side rule; on threads that waits on senders). Machines of one hart are not affected
  (a timer at the limit fires after the pause in both orders). The pause-state study
  (2026-12-23) found it a machine property, not a runner one: any run of such a machine to
  T with a timer due at T armed after the run (a board's host code, a tool) meets it, and
  the rounds' idle had the same split (armed, its skip reached the timer at T, counted a
  stall round and began a new round before stopping; not armed, it stopped short of it).
  (b) leaves the machine-level split and stalls worlds whose lookahead is one tick of the
  receiver; a third, settling at the pause point, covers world pauses only. *Fixed* by (a)
  with the idle's half (`7c4d263`; 19.9 as now written; 23.19, "The limit before the
  barrier"): the limit is tested before the barrier, and the idle counts no stall round at
  the limit and stops there whether or not a timer is due at it. `turn-cut-armed` pins it
  (108 of 432 checks fail before, 0 after); `takeback-harts` is back in the threaded modes
  and `threads-long`.

- **A run ended with a machine short of its bound** (*fixed* 2026-12-27, clean-up stage 8;
  seen 2026-12-21 at `27897eb` as one mismatch not explained). One run of `tester-draws` in
  twelve rounds of the threaded tests differed: world `stops`, seed 2, 4 workers, pause point
  1 (172038600 ps), m0's digest alone, m0 at tick 172027, 12 short of the bound; some 35 000
  runs did not show it again. (One failure in 640 runs of the eight threaded tests on
  2026-12-27, its test's name not kept, may be the same; nothing else was found.) The cause: a sender that queued something to a parked machine cleared its `park`
  first and counted it in (`active`) after. In between, the machine's worker could see the
  park cleared, run the machine and count it out: `active` one short, and with every other
  machine counted out at the bound it reached 0 with the sender still in its turn, which
  ended the run. m0 sends at every 4000th tick (172000) to the relay asleep, and its turn was
  cut at 172027. The world went on correctly at the next run, so only a state read at that
  pause point (a digest, a snapshot) was wrong. Widened by 20 us in that gap, the same seed
  failed 161 times in 3000 at that pause point, m0 at 172001 to 172038. Now the sender counts
  the machine in before it clears its `park` (`uam_threaded_sent`), and a drawn pause of a
  waking sender with the tester's `wakes` world (one busy machine, six asleep) pins it: with
  the old order 57 of 100 short runs of that world fail, with the new one none. After the
  fix the eight tests ran 83 325 times over two hours (alone; 8 and 16 at once; 8 beside
  twelve busy loops; 8 on two processors; 4 on one; all eight together, on twelve
  processors): one failure, the tester's watchdog on a run that was slow and not hung
  (`held-harts`, 8 on two processors), which has judged progress since (22.10).

- **What came from another machine depended on where a run was cut, twice** (*fixed*
  2026-12-27, clean-up stage 8; found by the tester's new `steal-harts` world, on the turn
  runner as on threads). (1) On a machine in rounds a timer fires when every hart has reached
  it, the timeline then reading as far as the hart furthest on; a cross wire's inbox and a
  link node handed over everything due by the timeline's now, so an event due between the
  two came with the earlier one if it was queued by then, and at its own tick, a round later,
  if the run was cut before it was sent. They now go by the tick the round fires to
  (`uam_sched_due_now`), so it comes at its own tick always. (2) A machine whose time rests
  past its limit (a clock slower than its root, a branch's delay slot) took an event due
  exactly at that limit as late if it came after the run (a message marked late and handed
  over at once), and on time if it came before. Late is now before the limit the last run
  ended at (`uam_sched_on_time`). `turn-cut-arrivals` cuts a world at every tick: up to 108
  of 240 cuts differed from (1), up to 16 from (2), none now. **Open:** that limit
  (`uam_sched.ran_to`) is in no snapshot, so a world restored while a machine rests past
  its last limit takes an event due at exactly that tick as late still. *(read)*

**Decided after step 9**

- **Machines on cost tables overran their grant by one instruction** (decided 2026-12-21
  by the owner, "Fix 1"; fixed in `21acc19`, tested in `cdd6c97`, no ABI change). A hart
  on a cycle clock with a cost table stopped before an instruction that starts at or past
  its time limit, so an instruction of several cycles begun just before a turn's end
  carried the machine past its grant; an event due in that stretch, sent later by a
  machine the grant waited on, arrived late, and where a run was cut changed the result,
  on the turn runner as on threads (the tester's `cycle-costs` world, pinned as an
  expected failure). The rule now: a machine on a cost table never runs past its time
  limit. Its hart stops before an instruction that would **end** past it: the
  instruction's worst (its static cost and every dynamic cost of an immediate, as taken)
  must end at or before the hart's last cycle at the limit. Where a block's every
  instruction fits at its worst (the longest instruction of the hart's blocks so far,
  `uam_exec.max_cost`, from the limit), the old start rule runs at a deadline that much
  earlier; nearer, the block's instructions are walked and the block stops before the
  first that does not fit (`run.c`'s `limit_rule`, `run_loop.inc`). Where a guarded cost
  is not taken the hart stops up to that cost early, never late; a board of one machine
  stands at most one instruction before its limit where it stood up to one past it. Only
  harts that charge costs take the rule: every other machine's code, emitted code and
  results are as before (both identity runs against `e5e2e7b` identical).
  **Progress.** An instruction that does not fit at all ends the run at once with
  `UAM_STOP_TIME_LIMIT`, the hart before it and `uam_exec.hold` naming the tick it would
  end at; a run whose limit reaches that tick runs it. So a run never loops in place: a
  board of one machine moves when its limit is far enough; several harts in rounds pause
  the run where the running hart is held (since the turn cuts, 23.19; before them the run
  ended when every hart had reached the limit or was held so, a held hart holding the
  round's timers beyond it). In a world a held machine is not runnable on a grant short of its
  **need** (`uam_turn.need`, the world time the held instruction's end converts to); where
  every machine left is held so at once, none at the run's bound (the instructions longer
  than the latencies between machines), the machine furthest behind (ties: the first
  created) runs one turn to its need, past its grant by that one instruction
  (`uam_world_turns_forced`): the only place a grant is passed, decided by the world's
  state at the fixpoint alone, so the same on both runners however runs are cut. The
  threaded runner detects the fixpoint as every worker asleep with no turn to take, ends
  the run and has the calling thread make that one turn before it goes on. Events due in
  that one instruction may be late, as many in every run (the tester's `held` world
  checks that count). Not foreseen, as before: a device's stall (`uam_device_stall`) and
  a dynamic cost computed rather than named (no cost table's lifter emits one), and an
  idle hart's catch-up at a divider, which ends at its first cycle at or past the limit.
  The link subsystem's exact time, a timer, keeps the start rule. Tests: `test_cycles`'
  `test_limit_ends` (many limits on three ratios, in pieces, the progress case, two harts
  in rounds), the tester's `cycle-costs` (now ordinary) and `held` worlds, in short and
  long mode; since the turn cuts also `held-harts` (`held` with its first machine two 6502
  harts in rounds on their cost tables: that machine is the one made to move at 6515 of
  the reference's 9769 forced turns, the same on both runners; it passes on `8d5f5b1` as
  well, a held hart having ended the run there).

- **END_FIRST's contract behind the stop** (decided 2026-12-21 by the owner: the behaviour
  is kept). At a run ended by the first stop on the threaded runner, the stopped machine
  and every machine at or behind its time equal the turn runner's in their own state, but
  not in their snapshots' bytes or digests: a machine's snapshot holds the events in flight
  to it, and machines ahead of the stop may have sent it more than on the turn runner
  (22.6). A world snapshot is refused while a machine is ahead; `uam-run --threads` prints
  no digest there and saves no snapshot. The rule, as documented (`docs/threads.md`,
  "Snapshots and digests on threads"): on threads take a snapshot at a time budget, not at
  a machine's stop. `uam-run --threads` with `--save-snapshot` or `--state-digest` and no
  `--max-time`, on two workers or more, warns of it before the run; at such an end its
  lines name the stop, the machines ahead and the remedies (`--max-time` short of the stop,
  or the run without `--threads`); the library's refusal says to run on to a bound at or
  past the machines ahead, or restore (`158af97`, `295f109`, no ABI change). The stricter
  contract, snapshot bytes behind the stop equal too (a stop-ended pause point leaving out
  of a machine's record what was sent from past the stop's time, or decision 5's option
  (c), a replay on one thread), is not built and not planned.

**What the tester cannot see**

- **Two orders rest on reasoning only** (22.10): END_FIRST's bound read again after the
  slots (a missing re-read gives a valid turn past the stop, marked ahead, which no record
  under 22.6's contract shows; a stricter tester would have the runner report the grant
  each turn took and check it against the stops seen), and the heavy fence after a park's
  store (a store buffer's window on the sender's side, which no drawn pause widens, which
  the thread sanitizer does not model, and which cannot be reached on x86-64).
- **Not run on an AArch64 host.** The AArch64 build passed the tester's short mode, three
  worlds' long mode, `world-threads` and `world-run` only under user-mode emulation on an
  x86-64 host, which keeps x86-64's stronger ordering. The protocol uses only release,
  acquire and sequentially consistent operations and the fences as written, but its weaker
  orders have never met real AArch64 hardware: run `threads-long` and the sanitizer recipe
  there when a host is at hand.

**Refused on threads** (each runs on the turn runner with the same result; drop
`--threads`)

- **Arbitrated and custom buses** of the world's hub, on two workers or more, whatever the
  groups. Decision 7's per-group condition (refused only where machines of two groups share
  the bus) is not built, nor its cheap later step, grouping such a bus's members onto one
  thread.
- **The monitor, the gdb stub, host input** (consoles and network ports read from host
  descriptors, the host loop), **the fuzz harness** and the tools' calls
  `uam_world_step`, `_step_until` and `_resume` (decision 8). All-stop for the monitor and
  gdb on threads, and host input handed through the calling thread, are a stage each.

**Speed**

- **The bars depend on a quiet host** *(not re-checked)*. The figures of record (22.11:
  2026-12-21, `518f6f4`, 12 processors, one-minute load below 1.0, five runs) meet every
  bar; on the same host under load the rows with crossing events read 30 to 40 % lower
  (messages 2.7 to 3.2 against the bar 4.0; a crossing event 160 to 176 ns against 150). A
  process that runs several worlds at once (a campaign of fuzz workers in one process) can
  oversubscribe the host itself: each world's workers are its own, and no process-wide
  budget of workers exists.
- **`--stats`' block counts** (blocks translated and executed) follow where turns are cut,
  on either runner, so on threads they differ from run to run; the guest's counts do not.
- **Lookahead for coupled machines.** Boards whose machines talk every few microseconds
  will see little gain. Whether such a board wants grouping by default, or a study of its
  real traffic, waits for one.
- **Unlike machines.** One slow machine bounds every machine that hears from it. A worker
  could run several fast machines beside one slow one (grouping is free of results), but no
  load balancing across groups is built.
- **Not measured:** cycle-clock machines in a world of threads (only checked for equality,
  in the `cycles` world); any firmware of several machines beyond the test boards.

**Not built**

- **Windows answered by timed requests and replies:** a brick for the board that needs a
  parallel coprocessor reaching another machine's memory; its hart state waiting for a reply
  is the same one a bus with stall cycles (step 10) needs. Versioned pages and lockstep
  windows on two threads were measured and not taken (22.5).
- **Harts of one machine on threads:** the speculative hart runner, step 13.
- **The schedule seed of 5.8** (a seeded interleaving of harts, guest-visible) is still a
  brick nobody has placed; a turn-runner matter, not a threads one.
- **A threaded runner that changes its groups while it runs; a world machine on a hub of
  another process; pacing on threads.**

---

## 23. Step 10: bus timing, the stepped interpreter, and the video, audio, input and recorder backends

Section 5.4 says what bus timing was meant to be ("the lifter marks each memory access with
its cycle offset") and what the stepped interpreter is for ("the last resort ... and the
reference the offset scheme is tested against"); 5.9 what the recorder, video, audio and
input bricks are; 19.10 what step 6 left this step (the flush's immediate becoming the
offset, a stall at the access's cycle, a DMA stealing cycles). This section says what is
written for step 10 of section 12, as sections 21 and 22 do for steps 8 and 9. It was
written on 2026-12-22 from the tree at `3cb9d5c` (ABI 74) and a sizing study made for it
(23.1; the notes, every figure, the prototypes and how to reproduce them are in
`plans/step10/sizing.md` and `plans/step10/proto/`, untracked). It replaces 5.4's
paragraphs on bus timing and 5.9's paragraphs on the recorder, video, audio and input
wherever they differ, and answers, in general terms, section 14's question on the stepped
interpreter (23.6). Its decisions (23.16) were taken by the owner on 2026-12-22.

Words used throughout: an access's **offset** is the cycle inside its instruction at which a
memory or I/O access is made, counted from the instruction's start; a **schedule** is the
list of offsets an ISA's lifter gives an instruction's accesses; the **sample point** is how
many cycles before an instruction's end a processor last looks at an interrupt line; a
**steal** is cycles a device takes from a hart that made no access of its own (a DMA that
holds the bus); a **log** is the recorder's file; an **entry** is input entering a stream
(`uam_stream_input`).

### 23.1 What step 10 covers, and what the study found

**Status.** 10a complete (2026-12-22, ABI 79): B1 (ABI 75) and B2 (ABI 76) the recorder and
the replayer; B3 in part (ABI 77: the video stream class and its sinks; the VGA presenter and
`uam-run --video` held for a decision, 23.18); B4 (ABI 78: the audio stream class, its sinks,
a sample-generating test device, `uam-run --audio`); B5 (ABI 79: the input stream class, the
scripted input file, the 8042's glue on a test board, `uam-run --input`); B6 (no ABI change:
`docs/record.md`, the skills, section 7's fit rule, this section made true). After it, the
turn cuts (2026-12-23): a time limit pauses inside a turn (P1, no ABI change), passive timers
(P2a, ABI 80, snapshot format 6) and on them the VGA presenter and `uam-run --video` (P2b,
which completes B3). 23.19 has each as landed; 23.18 is the open list. 10b: T1 landed
(2026-12-23, ABI 81: offsets in LD/ST `aux`, both executors, the bus timing brick; 23.19);
T2 landed (2026-12-24, ABI 82: due timers before a device access, the sample point, the
`bus/HART` record; 23.19); T3 landed (2026-12-24, ABI 83: the 6502's schedules on every
model, its sample point and `irq_held`, the cycle-stamping test device and `6502-test`;
23.19); T4 landed (2026-12-24, no ABI change: the stepped interpreter, the 6502's bus-cycle
table, `test_bus_6502`, and a restore's interrupt stamp fixed; 23.19); T5 landed (2026-12-24,
ABI 84: declared stalls in the limit rule, steals; 23.19); T6 landed (2026-12-24, no ABI
change: the Z80's schedule, its bus-cycle table, `test_bus_z80`, `z80-test`; 23.19); T7 landed
(2026-12-24, no ABI change: `docs/clock.md`'s bus timing chapter, the skills' guide and worked
example, this section made true; 23.19). Step 10 is complete; 23.18 is its open list, 23.2 to
23.17 say where the landed stages departed from them.
Two steps of unequal size and unrelated
code: bus timing (the IR, both executors, the lifters, the scheduler's bridge) and the
backends (the stream contract, a log, timers, sinks). 23.13 proposes them as 10a and 10b
with the backends first.

**Before step 10.** On a cycle clock, the time of a device access is the accessing hart's
time after the instruction's IMARK ran: the instruction's start plus its static cost plus
the dynamic costs already run, which is its end as far as it is known (19.10). The
interpreter adds the static cost before the instruction's first op; the JIT's form L writes
`cycles` before every bridge to C as the instruction's start plus the pending cost (`cp`,
`cyc_flush`) and takes it back after (`cyc_after`). A device page is never in the data TLB,
so every device access is a call from inside the block through `jit_br_load` /
`jit_br_store`: there is no exit from translated code to add. `uam_device_stall` adds cycles
to the accessing hart's `cycles` inside the access; the time limit does not foresee it
(docs/clock.md). `sync` is called by `dev_read` / `dev_write` before the access; one device
in the tree has it (the 8051's timers); the others move only in their timer callbacks and
their accesses. Interrupt lines reach a hart through `uam_cpu_irq_sink`, which calls the
ISA's `irq_input` and requests an exit; the run loop takes interrupts between blocks only.
The 6502 already delays an interrupt by one instruction where its I flag changes
(`defer_irq`, `poll_i0`). Every lifter with a cost table (6502, Z80, 8051, AVR, PIC) reaches
its devices through LD and ST (the Z80's ports and the 8051's SFRs and XDATA included), and
writes 0 in their `aux`, which nothing reads.

On the backend side: input enters a stream only through `uam_stream_input(b, time, data,
len)`, stamped with `uam_backend_now` (the taking machine's root time); observers
(`uam_stream_add_observer`) are told what was queued with its time, before the frontend; a
chardev's ring (4096 bytes) and a netdev's queue are the taking machine's state
(`backend/NAME`). Live sources (stdio, pty, sockets, tap, tun, udp) are read at the host
poll, between blocks, and refused by `UAM_NEED_DETERMINISTIC` and by the threaded runner;
scripted sources (`string:`, `in=`, `script:`, `,after=`) are deterministic and taken
everywhere. Pacing is virtual by default, real time with `--realtime`. The VGA device
renders on request (`uam_vga_render`, `uam_vga_text`) and nothing presents it; the i8042
takes key codes by call (`uam_i8042_key`, `uam_i8042_type`); there is no audio device and no
video, audio or input stream class.

**What the study found** (`plans/step10/sizing.md`; host: 12 threads, taskset to one):

- **Offsets cost nothing where they are not placed and about nothing where they are.** A
  prototype carried the offset in LD and ST's `aux` and gave the 6502 a schedule: on
  6502-ref's bench (2.84 G instructions, JIT, medians of five interleaved) the cycle clock
  ran 2.531 s, the prototype without bus timing 2.548 s (noise: its IR and code bytes are
  head's, on both clocks), with bus timing 2.538 s (1.003 of the cycle clock), the bench's
  checksum unchanged; IR ops +2.2 % and code bytes +2.3 %, all of it the dummy reads of
  crossed pages. The interpreter ran 4.480 s against 4.333 s for 100 M instructions (noise).
  The inline RAM path is untouched; a device bridge differs by an immediate.
- **The times are right.** A probe image of every addressing mode against a timer, on
  interpreter and JIT alike, gave each device access the cycle the processor's documented
  cycle-by-cycle operation gives it (a read-modify-write's read, dummy write and write at
  T3, T4, T5 of a 6-cycle instruction, where today all three are at its end), and the dummy
  read of a crossed page reached the device it addresses (today it is not made).
- **A timer due inside an instruction is a defect today on every cycle clock.** A timer
  loaded to expire 10 cycles after its enabling write was read as not expired by a read one
  cycle after its expiry (today: a read at 24 after an expiry at 22 sees 0), because a
  timer fires only at the next boundary. Offsets alone leave it; firing due timers before a
  device access fixes it: 2.0 ns per device access as prototyped (a call); one compare
  against the hart's next event first would make it a load and a branch (not measured).
- **A recorder costs 17.6 ns an entry** (an observer writing a 24-byte record through a
  buffered file: 22.0 ns against 4.4 ns without an observer, 20 M one-byte entries). A
  keyboard's or a console's rate makes that nothing; a host network port at a million
  frames a second makes it 1.8 % of a second.
- **Replay by virtual time alone is exact on one hart and not on several in rounds**
  (argued, 23.8): live input entered at a poll mid-round lands where harts behind its time
  have not been; a timer at that time is a barrier they all reach first. Delivering live
  input by a timer one tick after the poll's time makes live and replayed input take the
  same path on every clock and hart count.
- **Not measured:** the AArch64 JIT (the change is the same immediate; not built); a Z80
  schedule; the sample point and steals (designed, not prototyped); the stepped
  interpreter's speed (estimated at 76 to 205 ns an instruction on the 6502, 1.7 to 4.7
  times the interpreter, from the interpreter's 43 to 45 ns and 3.22 cycles an
  instruction); a frame digest's cost (estimated at 50 to 100 us for 320x240 pixels).

### 23.2 The model

- **Bus timing is a brick of a hart on a cycle clock with a cost table.** A hart with it
  makes each access its lifter schedules at its offset, fires timers due before a device
  access first, samples its interrupt lines at its model's sample point, and takes stalls
  and steals at the cycles they happen. A hart without it is today's, byte for byte.
- **The executors gain no new path.** The offset is an immediate the interpreter adds and
  the JIT folds into the bridge's flush. Blocks of a bus-timed hart are translated with
  offsets; the decision is at translation (rule 5). *As landed:* the JIT's is so (the flush's
  displacement, and bus bridges in front of the plain ones, `jit_br_load_bus` and
  `jit_br_store_bus`); the interpreter has a form of its own for a bus-timed hart
  (`interp_bus.c`, 23.19 T1 departure 4), and a bus-timed JIT hart with a steal pending runs
  on it (T5 departure 9).
- **The stepped interpreter is a test executor**: it runs one hart's lifted IR an
  instruction at a time, cycle by cycle, from an independent per-ISA table of bus cycles,
  bringing every device and timer up at each cycle. It is the reference the offsets are
  tested against; it does not make two processors sharing plain RAM exact (23.6). *As
  landed* core-private (`src/include/uam/stepped.h`) and refused by every tool (23.19 T4).
- **Live input is the only nondeterminism, and the recorder makes it a file.** A recorder
  placed on a world writes every entry of the live streams it watches, at its virtual time;
  a replayer placed in its stead enters the same bytes at the same times from timers. A run
  with a replayer is deterministic, so everything that refuses live input accepts it.
- **Video, audio and input are streams.** Video and audio are output only: frames and
  samples leave the machine with their virtual times, to sinks that digest them, write them
  to files or pipe them out; nothing returns. Input is typed events entering through the
  same stream rule as a console's bytes, so the recorder takes them without knowing what
  they are.
- **ember ships the contracts, the recorder, the sinks and a scripted input source; a board
  ships which device presents what, at which rate, with which key map** (rule 11).

### 23.3 The offset contract

- **Where the offset lives.** In the `aux` of `UAM_OP_LD` and `UAM_OP_ST` (and of the
  sysreg and atomic ops only if a lifter needs it; none does): `aux = offset + 1`, 0 meaning
  "at the instruction's start plus its cost", today's rule. No new op; no field grows. *As
  landed* (23.19 T1): not on a store-conditional (`ST.X`, refused by the verifier), an `AMO`
  or a `CAS`, which carry none and fire no timers; the offset also counts any stall an
  earlier access of the instruction returned.
- **What it counts from.** The instruction's start plus the dynamic costs (`UAM_OP_COST`)
  that ran before the access in IR order. A lifter places a page-crossing cost before the
  read it delays (the 6502's indexed reads) and after an access it follows; the offset then
  stays a constant of the instruction, and the same IR is right on both paths.
- **Builder.** `uam_lift_bus(b)` says whether the block is translated with offsets (set by
  the executor from the hart, as `uam_lift_cycles` is); `uam_bus_at(b, offset)` gives the
  next access its offset; `uam_imark` clears it. A lifter calls `uam_bus_at` only behind
  `uam_lift_bus`, so a block without bus timing is byte-identical (the prototype's identity
  held on both clocks). *As landed* the next access takes the offset and no later one
  inherits it (23.19 T1 departure 1).
- **Verifier.** An LD or ST with a nonzero `aux` is refused in a block built without bus
  timing, and its offset must be below the instruction's static cost plus the dynamic costs
  that can run after it in the instruction (the instruction ends after its last access; as
  landed, 23.19 T1: those before it are already in what the offset counts from).
- **Interpreter (cycle form; as landed a form of its own, 23.19 T1).** At an LD or ST with an offset: the hart's `cycles` is set to
  the start plus the dynamic costs so far plus the offset for the access, then back to the
  instruction's end plus any stall the access returned. The instruction-clock form ignores
  `aux` (a bus-timed hart is on a cycle clock).
- **JIT form L (x86-64 and AArch64).** The bridge's flush writes `cycles` from the offset
  instead of the pending cost; after the bridge the pending cost becomes the cost less the
  offset, or is taken back by the offset on a join with the inline path (`repend`). The
  inline RAM path and every bridge of a block without offsets are unchanged.
- **Dummy accesses** are accesses: a lifter of a bus-timed hart emits the reads and writes
  the processor makes and discards (the 6502's read of a crossed page's wrong address, its
  NMOS read-modify-write's dummy write, the Z80's none), guarded where they depend on a
  page crossing. A hart without bus timing makes none of them (today's IR). *As landed*
  (23.19 T3): the NMOS read-modify-write's write-back was lifted before step 10 and still is
  on every hart; the 6502's read of the stack at S is not made (T3 departure 2; 23.18).
- **Fetches** are not accesses: a code page's device is never read for an opcode (5.3), and
  a code region's wait states are folded into the static cost when the block is translated
  (its region is known then). A device that must see opcode fetches is out of scope (23.15).
- **An ISA declares** that it has schedules (`uam_isa.bus_timing`); bus timing on a hart of
  any other ISA, on a unit-cost cycle clock or on an instruction clock is refused when the
  machine is sealed, naming the hart (and on a machine of several harts, 23.5; the messages
  are in `docs/clock.md`, "Placing it").

### 23.4 Timers, interrupts, stalls and steals

- **Due timers fire before a device access.** On a bus-timed hart the device bridges are a
  second variant, chosen when the block is translated: before the access they compare its
  time with the hart's next event (the deadline the run loop already holds) and, at or past
  it, bring the timeline up and run what is due, in the scheduler's order; then `sync` and
  the access. A timer due inside the instruction thus fires before an access that follows
  it, as the processor would see it. RAM and ROM accesses do not check (5.4's rule; a board
  that needs a RAM access to see a device places watched pages, 5.3). Bar in 23.11. *As
  landed* (23.19 T2): the interpreter's bus form makes the same test (`cycles >=
  icount_deadline || exit_request`: an exit request is how a timer armed inside the
  instruction says so), and the block stops at the instruction's end after a fire.
- **The sample point.** A model declares how many cycles before an instruction's end it last
  samples its interrupt lines (`irq_sample`; 0 = at the end, today's behaviour). The core
  stamps a line's change with the time it is made (`uam_device_now` in the sink: an
  access's time, or a timer's); at the boundary, a change later than the instruction's end
  less the sample point is held for one more instruction, by the mechanism the 6502 already
  uses (`irq_take` declines and requests an exit, so the next block runs one instruction).
  A model whose latency depends on the instruction (a flag write that delays the next
  interrupt) keeps doing that in its ISA, as today. Cost: one compare at an interrupt
  boundary of a bus-timed hart; none elsewhere. *As landed* (23.19 T2, T3): a change made
  from a timer's callback is stamped with the time the timer was due, not `uam_device_now`
  (the time it fires at); only rising lines are stamped, and a waiting hart is never held;
  a hold skips `irq_take` for every line; the ISA is told a hold began (`irq_held`, a hook
  added in T3) so that its own latency and the hold add up only where both apply; the cycle
  run loop tests the sample field on every cycle hart (two tests a pass of a field that is 0
  without the brick).
- **Stalls.** A device returns stall cycles as today (`uam_device_stall`); on a bus-timed
  hart they are added at the access's time and move every later access of the instruction.
  The time limit's rule (stop before an instruction that would end past the limit) must
  hold with them: a device that stalls declares the most it stalls an access
  (`uam_device_max_stall`), and the rule adds it for each access of the instruction a
  translated block cannot prove reaches RAM or ROM (23.16 decision 4). A machine whose
  devices declare nothing stalls nothing past a limit, and pays nothing. *As landed*
  (23.19 T5 departure 1): the allowance is blanket, the sum of the machine's declarations
  for every `LD`, `ST`, `AMO` and `CAS` on every cost-table hart (a block's accesses carry
  no proof of their region); open in 23.18. The accesses an interrupt's entry makes are
  foreseen since irq-entry-past's fix (74ba17b, 23.18), and an exception's, a reset's and a
  helper's since d4a78ef (23.18): the ISA declares their most (`entry_accesses` by kind,
  `uam_helper_desc.accesses`), each with the same allowance. Since the four paths' fix
  (23.18): the allowance is per call into a device, not per access, so an access the bus
  serves in pieces (across regions, a byte at a time, or in a device's register units, a
  partial unit read to merge) is foreseen at its width's and kind's most calls
  (`uam_bus_dev_calls`; an `AMO` or `CAS` a read and a write), and an entry's, a helper's
  and a system register op's accesses each at the most of an access up to the ISA's widest
  (`widest_access`); a PowerPC SPR served in "spr" is foreseen by the ISA's
  `sysreg_accesses`; a table walk's write stalls nothing (`UAM_ACC_WALK`).
- **Steals.** A device that takes the bus (a DMA, a video fetch that halts the processor)
  arms a steal: cycles taken from a hart from a time on. A bus-timed hart applies it at its
  first access at or after that time of a kind its model halts on (the NMOS 6502 halts on
  read cycles only; the Z80 grants the bus at the end of a machine cycle, any access), and at
  the instruction's end if none follows; the cycles move every later access, like a stall,
  and are foreseen the same way. A hart without bus timing takes a steal at its next
  boundary (as a stall of its next instruction). *As landed* (23.19 T5, T6): a steal is
  taken at its own cycle where the model halts on cycles that are no access (`steal_halts`,
  `UAM_STEAL_OTHER`), else at the next access of a kind that halts; after the last access
  at the instruction's end where `OTHER` halts, else at the boundary; one inside a stall
  lands after the stall; a waiting hart takes what is left of it when it wakes; at most 8
  pend; the Z80's lands at its own T-state, not at the end of its machine cycle (the core
  has no mark for a machine cycle's end; 23.18); while one pends a bus-timed hart runs on
  the interpreter, and the run loop's deadline is lowered to its time.
- **What the hart saves.** Offsets and the bridge's base are transient; a held interrupt
  change and a steal not yet taken are state of the hart, saved as a record (`bus/HART`)
  only when there is one, so a bus-timed machine that holds nothing saves what it saved.
  *As landed*: the record's first byte says what it holds (1 a stamp that can still hold,
  2 a hold, 4 pending steals, 8 the landings of the last instruction its boundary has not
  read), and it is accepted for any hart of a cycle machine (a hart without bus timing
  holds steals).

### 23.5 Composition with steps 6, 8 and 9

- **The time limit (22.17's rule).** Every access is at or before its instruction's end, and
  an instruction is never begun past the limit, so no access is ever past a limit or a
  grant. With declared stalls, neither is a stall (23.4). `uam_exec.hold`, `uam_turn.need`
  and the forced turn are unchanged. *As landed*, but for the entries: an interrupt's pushes
  and vector reads in a device that stalls could carry the hart past a limit or a grant
  (irq-entry-past, found in T6); fixed since in 74ba17b (23.18): an entry that would not fit
  is held at its boundary, `uam_exec.hold` its end, and a forced turn takes it. An
  exception's entry, a reset's vector reads and a helper's accesses could too, until
  d4a78ef (23.18): an instruction that may raise an exception runs only where its
  exception's entry fits, a fetch fault and a reset are held at their boundary as an
  interrupt is. An access the bus serves in pieces, a PowerPC table walk's write and an SPR
  a board serves could too, until the four paths' fix (23.18); a board's hooks never could
  (their accesses are a tool's or a DMA's, which stall no hart).
- **Several harts in rounds.** A shared device reads the monotone timeline, up to a quantum
  ahead of a hart behind it; per-access times are exact only for devices on the hart's own
  clock. Bus timing is refused on a machine of several harts in step 10 (23.16 decision 12;
  reopened in 23.17).
- **Worlds and grants.** A bus-timed machine is a cycle machine to the world runner: its
  accesses lie inside its grant. A remote window's owner is brought up to the reader's
  access time by the window's catch-up, which runs whole instructions, so a write the owner
  makes inside an instruction that straddles that time is not seen: the case 5.4 names, not
  covered (23.6).
- **The threaded runner.** Nothing new: a machine's accesses, timers and steals are all on
  its own thread. *As landed* (23.19 T5 departure 8): the runner honours a boundary's hold
  on every cycle-clock hart, unit cost included (a steal held at a boundary). Tested since
  clean-up stage 8, as is a bus-timed machine on threads (the tester's worlds `steals`,
  `steals-held`, `steal-harts`, `bus`).
- **Snapshots.** Taken between instructions, as now; 23.4's records. Format unchanged
  (records only).
- **The fuzz harness.** Accepted: everything is deterministic. Throughput is the bus-timed
  bridges' and the dummy accesses' (23.11). *As landed*; a `--fuzz-replay` on a bus-timed
  6502 was run in T7. A fuzz throughput with the brick placed was not measured.
- **The monitor and gdb.** Step stays an instruction. A trace of device accesses prints the
  access's time on a bus-timed hart (it is `uam_device_now`), so a bring-up can read the
  cycle of each access. Stepping by cycle is the stepped interpreter's (23.15). *Not as
  landed* (found in T7): `--trace mmio` printed an access's pc and instruction count and no
  time, on any hart. *As landed since `9c6b67f`* (2026-12-25, the owner's ruling, 23.18): a
  bus-timed hart's access carries ` cycle=N`, its own cycle (the hart's time less what the
  device stalled it); other harts' lines are as before.

### 23.6 The stepped interpreter

**What it is.** A test executor placed on one hart (`uam_hart_set_stepped`, test-only:
refused by `uam-run` and the fuzz harness), on a bus-timed hart of an ISA with a **bus-cycle
table**: for each instruction form, the list of its bus cycles (cycle, read or write, which
address: operand, pointer, stack, vector, effective address, a dummy), transcribed from the
processor's documentation independently of the lifter's schedule (the way
`cycles_*_manual.inc` transcribes cost tables a second time). It runs the lifted IR of one
instruction at a time in the interpreter, and at every cycle of the instruction: fires the
timers due, calls `sync` on every device that has one, applies steals, and makes the access
the table names at that cycle, checking that it is the IR's next access (address and
direction); it samples the interrupt lines at the table's sample cycle. Its results are the
instruction's state and the log of device-visible accesses (address, direction, value,
time). *As landed:* core-private (`src/include/uam/stepped.h`, no ABI), and every tool's
`uam_world_require` refuses it (`uam-run` has no option for it); two modes, reference (the
table decides: its reads the IR lacks are made, its poll is the poll) and check (the IR
decides, the model's sample point); an IR access no cycle names is made where the walk
stands; a table that gives more cycles than the core charged reports it and is not walked
past them; steals land at the plan's data cycles only (T5 departure 5); a continuation
(`UAM_IMARK_CONT`) is stepped as an instruction of its own, and I/O and refresh are kinds
of cycle (T6).

**Why this one.** Two kinds were weighed (`plans/step10/sizing.md` 5): a second
implementation of every ISA as resumable per-cycle state machines, or the IR run per cycle
with an independent table. The first is exact for two processors sharing plain RAM, and is a
second semantics per ISA to keep equal to the first (the 6502's is estimated at 1500 to 2500
lines, a Z80's several times that). The second shares the semantics, which the ISA tests and
the jit differential already check, and is independent exactly where an error of bus timing
can be: offsets, access order, dummy accesses, the sample point. As the reference the offsets
are tested against, the second is what is needed, and one engine serves every ISA.

**The differential test.** For every instruction form of a bus-timed ISA, and each
page-crossing and branch outcome: run it from a fixed state against a cycle-stamping test
device (a test board's device in `tests/boards` that records the time of each access) on the
interpreter, the JIT and the stepped interpreter; the access logs and end states are equal.
Then a firmware run (the bench, the ISA's test firmware) on a bus-timed hart and on the
stepped interpreter: equal access logs and state digests. *As landed:* `test_bus_6502` and
`test_bus_z80` run four executors (the bus-timed interpreter, the JIT, the stepped
interpreter's reference and check modes) and accept by name only the differences the
ISA's notes justify; the firmware run is `--image`, behind an argument (the bench image
needs the cross toolchain); the 6502's hand-written probes are `test_bus_probe_6502`.

**Cost.** Estimated 1.7 to 4.7 times the interpreter (23.1). It is a test executor; speed is
reported, not a bar. *Measured:* about 200 ns an instruction on the 6502 bench (4.6 times
the bus-timed interpreter), 313 to 369 on the Z80 (23.19 T4, T6).

**Which machines need more than offsets** (section 14's question, in general terms). One
processor with devices that `sync`, timers, interrupts at the sample point, wait states,
stalls and steals is covered by offsets: every device-visible access is at its documented
cycle, and the stepped interpreter checks it. A device or DMA reading plain RAM the processor
writes is covered by watched pages (5.3). Not covered: two processors on one bus sharing
plain RAM where one's write must be seen inside the other's instruction at an exact cycle.
Processor documentation describes such sharing as arbitration (one master at a time, the
other halted), which is a steal and is covered; interleaving with cycle-exact dependence is
a property of a particular board, and no public document says how much software relies on
it. A resumable per-cycle executor for that case waits for such a board (23.17).

### 23.7 Which ISAs, and the work each takes

| ISA | Unit | What the documentation gives | Value of offsets | In step 10 |
|---|---|---|---|---|
| 6502 (all models) | clock | every cycle of every addressing mode is a bus cycle, dummy reads and the NMOS read-modify-write's dummy write included; interrupts sampled before the last cycle | high: 2 to 7 cycles, dummy accesses reach devices | schedule, table, differential test; *landed* (T3, T4), but for the stack read at S and four accepted differences (23.18) |
| Z80 | T-state | machine cycles and T-states of every instruction, the kind of each (fetch, memory, I/O with its wait state), WAIT sampled in T2, INT on the last clock | high: 4 to 23 T-states, I/O inside | schedule, table, differential test; *landed* (T6) |
| 8-bit PIC | instruction cycle | Q1 to Q4: a file register read in Q2, written in Q4 | medium; the hart would count Q-states (its cost table times four), a change of unit | deferred (23.17) |
| 8051 | machine cycle | MOVX and port sampling phases inside a machine cycle | low: offsets of 0 or 1 | deferred |
| AVR | clock | LD/ST data in the second cycle, stack cycles of PUSH, POP, CALL, RET | low: offsets of 0 to 3 | deferred |

Per ISA the work is a schedule beside the cost table (the 6502 prototype's is 40 lines for
the documented opcodes; the full one adds the store and read-modify-write dummy reads of the
indexed modes and the undocumented opcodes of the NMOS models), the dummy accesses where they
reach memory, the model's sample point, the kinds of access a steal halts on, and an
independent bus-cycle table with the differential test. The Z80's schedule comes from its
machine-cycle list, about 60 patterns over the prefixed tables (estimate). Every test is on
a test board with the cycle-stamping device; none names a product. *As landed:* the
schedules are one function each (`ea` in `m6502_lift.c`, `schedule` in `z80_lift.c`); the
test boards are `6502-test` and `z80-test` (`-o bus=1`, `tests/boards`), with the devices
`stamp` and `busram`; a model's sample point is the ISA's (`irq_sample` 2 on both), with
`irq_held` and `steal_halts`.

### 23.8 The recorder

**What is recorded.** Every entry of a live stream the recorder watches: the stream's name,
the entry's virtual time (the taking machine's root ticks), its bytes. Scripted sources are
not recorded: they are deterministic, they enter inside a guest write (a prompt matched),
which a timer cannot reproduce, and the replay runs them as themselves; the log names each by
its spec and a digest of its file (23.16 decision 8).

**How live input enters under a recorder.** At the host poll the recorder's stream does not
enter what it read; it keeps it and arms a timer on the taking machine's clock at the poll's
time plus one tick, in a new order class after the tick's link deliveries
(`UAM_TIMER_ORDER_INPUT`). The timer enters what the frontend has room for (an entry the
observers see and the recorder writes), keeps the rest, and the host loop reads no more while
anything is kept. Why: at the poll, no hart stands past its time (the timeline is the latest
any hart showed), so the next tick is a barrier every hart reaches, on one hart, on several in
rounds, on a world. The cost is that live input enters a tick later than today, which no
deterministic run sees. Without a recorder a live stream enters as today.

**Replay.** A replayer placed with a log arms, on each taking machine, a timer in the same
order class (one, armed again for each next entry as landed, 23.19 B1), and enters the logged
bytes at the logged time. Live and replayed input take the same path, so a replay is exact by
construction: the machine's run is the same function of the same entries. The replayer is
deterministic (not `NONDETERMINISTIC`), so `UAM_NEED_DETERMINISTIC`, snapshots and the
threaded runner take it; `uam-run` refuses it with fuzzing (a fuzz input leaves the log's
run; logs as seeds are 23.17's).

**The log.** A header: a magic, the format version (2 as landed; 1 still read), ember's
version (shown, not compared), the world's brick list (as format 5 snapshots write it), how
the run began (power-on or a restored snapshot) with the world's state digest then, the
streams with their places at the start, the scripted streams by spec and digest. Then
records: time, stream index, length, bytes; a closing record with the end time, every
machine's time and state digest, the world's digest, time and last bound, and what was armed
and not entered. A replay refuses a log whose format it does not read, or whose brick list,
scripts or start differs, naming the difference; it stops at the closing record (as a
`--max-time` stop does) and reports whether the digests agree (23.19, B1 and B2).

**Snapshots.** The replayer's place (the entries each stream has taken and a hash chained
over them) is state of the taking machine, saved as `replay/NAME` by the recorder and the
replayer alike once the stream has entered something. A snapshot taken during a replay
restores into the replay at that place; one taken during recording, with the log, replays
from it; one taken before the first entry replays from the log's start only. A restore while
recording ends the log and begins a new one (`PATH.1`, ...) whose start is that snapshot's
digest.

**Worlds and threads.** Each taking machine's entries are timers on its clock, so the
replayer is per machine and runs on its machine's thread; a world of several machines records
and replays (times are each machine's). Recording on threads stays refused with live input in
step 10 (23.16 decision 9); replay on threads is accepted.

**The tools.** The monitor and gdb read a recorded or replayed run freely. A write they make
(memory, a register, a monitor `send`; the whole list is 23.19 B1's) while recording is
refused, naming the recorder, and ends a replay ("diverged"), in step 10 (23.16 decision 8;
tool actions in the log are 23.17's).

**How exactness is tested.** A test live source (a stream flagged live whose entries are
placed by a host-seeded generator at host-timed polls) recorded, then replayed: equal closing
digests and equal pause-point digests, on the interpreter and the JIT, on one hart, two in
rounds, a world of two machines on the turn runner and on threads; the replay twice, equal;
a snapshot mid-replay restored and run on, equal. As landed: `test_record`'s loop of 100
rounds over eight configurations (two of them input streams, B5), `record-run.sh` and
`record-tools.py` through `uam-run` (23.19).

### 23.9 Video, audio and input

**Video.** A stream class for frames (`UAM_BACKEND_VIDEO`): a device or a board's presenter
calls `uam_video_frame(b, time, w, h, format, pixels, stride)` at a virtual time. Output only:
nothing returns. Sinks: **digest** (a 64-bit digest and the time of each frame, for tests and
for a replay to compare), **file** (a binary PPM a frame, as landed), **pipe** (raw frames
with a header per frame to a descriptor, for any program on the host to show). The VGA
presenter (`uam_vga_presenter_create`, `dev/vga.h`) is an observing instrument that calls
`uam_vga_render` at a rate the board names and presents; a timer of the scheduler is not
invisible to the guest's run (23.19 B3), so it runs on a **passive timer** (`clock.h`), which
the guest's run never sees (23.19, "Passive timers"); `uam-run --video SINK` opens the stream
(23.19, "The VGA presenter"). A live window is not in the library (23.16 decision 10).

**Audio.** A stream class for samples (`UAM_BACKEND_AUDIO`): `uam_audio_samples(b, time, rate,
channels, format, data, n)` at the device's rate; output only. Sinks: **digest**, **WAV
file**, **pipe**; `uam-run --audio SINK` (23.19 B4). Resampling to a host's rate and pacing to a host's audio clock belong to a
live player, which is not in step 10.

**Input.** A stream class for events (`UAM_BACKEND_INPUT`): an entry is a list of typed
events (`{device, kind, code, value}`: key down and up, button, axis, pointer motion),
entered with `uam_stream_input` like bytes, so the recorder and replayer take them unchanged.
A device frontend takes events (an i8042's glue turns key events into its key codes; a board's
key map is the board's). Sources: a **scripted input file** (events at virtual times, or after
a pattern on a console, as `script:` does for bytes), deterministic, `uam-run --input FILE`;
a live source is a host window's, outside the library (a program's, through
`uam_input_push`, 23.19 B5). Console scripted input stays bytes; the input file's grammar
follows `script:`'s, so one person writes both the same way.

**Pacing.** Real-time pacing only sleeps; a run without live input paced in real time is the
run paced virtually. Section 7's fit rule (a pacer refused by fuzzing unless a recorder) is
replaced: pacing is never refused; only live input is (23.16 decision 11). Section 7's table
says so since B6. No code refused pacing: `uam-run --realtime` with a one-machine fuzz run is
taken (checked in B6: a `--fuzz-replay` gives the same verdict with and without it; step 10
changed none of its handling), and the fuzz harness asks nothing of the host loop's pacing; on a
board of several machines `--realtime` is refused for another reason, the host loop's pacing
counting one machine's ticks (21.6), with fuzzing or without.

### 23.10 What is ember's and what is the board's

ember: the offset contract, the bus-timed bridges, the sample point, stalls and steals, the
schedules and bus-cycle tables of the ISAs in step, the stepped interpreter, the
cycle-stamping test device (and, as landed, the logging memory device `busram` and the test
boards `6502-test` and `z80-test`); the recorder, the replayer and the log; the video, audio and
input stream classes, the digest, file and pipe sinks, the scripted input source, passive
timers and the VGA presenter. The board: which harts are bus-timed, which device presents
frames or samples and at what rate, key maps, a device's declared stall. `uam-run` places
what its switches name (`--record LOG`, `--replay LOG`, `--audio SINK`, `--input FILE`,
`--video SINK`) on the boards that offer the streams, as `--console` does.

### 23.11 What must not move, and the bars

- **Identity.** No board that places none of step 10's bricks changes: `tools/identity.sh
  base` and `code` identical at every stage, on the instruction clock and on cycle clocks
  without bus timing (IR and code bytes equal).
- **Bus timing's speed.** On the 6502 bench (6502-ref, JIT and interpreter), a bus-timed hart
  within 1.05 of the cycle clock's time (prototype: 1.003); with due timers checked, a device
  access within 3 ns of the cycle clock's (prototype as a call: 2.0 ns); measured as 23.1.
  *Met* (23.19): the 6502 JIT 1.025 to 1.031 (T3 to T6), the Z80 JIT 1.001 (T6); a device
  access +0.4 to +0.9 ns on the JIT, +1.0 to +2.3 ns on the interpreter (T5); the
  interpreters, reported: the 6502 about 1.07, the Z80 1.10.
- **Bus timing's correctness.** The differential test of 23.6 equal for every instruction
  form of each ISA in step; the probe of 23.1 giving the documented cycles; the timer read of
  23.1 seeing its expiry. *Met* (23.19 T3, T4, T6), with the accepted differences of 23.18
  named in the tests.
- **The recorder.** Unplaced: nothing (identity). Placed: within 30 ns an entry on
  `recbench` (prototype observer 17.6 ns). Replay: 23.8's tests equal in every run of a
  tester-style loop of 100 (short mode in `meson test`). Met at each of B1 to B5 (21 to 23
  ns over plain recording, 23.19).
- **Video and audio.** Unplaced: nothing. A digest sink's cost per frame reported (estimate
  50 to 100 us at 320x240), not a bar. Reported: 21.4 us a frame at 320x240, about 0.1 ns an
  audio sample (23.19 B3, B4).

### 23.12 Tests

- `test_bus_offsets`: IR with offsets on both executors, the flush and `repend` paths, the
  verifier's refusals, an instruction-clock hart ignoring `aux`; since T2 the timer read,
  due timers' order, callbacks, the sample point, cuts and snapshots holding a change, a
  passive timer, a world message and a recording, on a toy ISA.
- `test_bus_6502`, `test_bus_z80`: the differential test against the stepped interpreter for
  every instruction form; the probe images; dummy accesses; the timer-read case; the sample
  point (a line raised one cycle before and one after it); a stall and a steal moving later
  accesses; the limit never passed with declared stalls. *As landed* the 6502's probes are
  a test of their own, `test_bus_probe_6502` (meson `bus_probe_6502`); the stall and steal
  cases are in `bus_offsets` and `bus_6502` (no new test in T5); the Z80's probes are in
  `bus_z80`; `bus_6502` and `bus_z80` have a `--long` mode. The skills tests run a board of a user's with a DMA
  engine (step 8, T7).
- `test_record`: record and replay of a test live source, chardev and netdev, every clock
  and hart count, a world, threads; snapshots mid-replay; refusals (format, brick list, a tool
  write). As landed, with `record-run.sh` and `record-tools.py` through `uam-run`.
- `test_video`, `test_audio`, `test_input`: sinks' output and digests; the VGA presenter (on
  a VGA in an RV32 machine); the scripted input file into an i8042 on a test board. As
  landed, with `video-run.sh`, `audio-run.sh` and `input-run.sh` through `uam-run` on
  `rv32-test`.
- The identity gate at every stage; `meson test` short mode; the bench rows of 23.11.

### 23.13 Stages

Step 10a, the backends (first: it gives every board with a live port repeatable sessions):

| Stage | What it changes | Gate |
|---|---|---|
| B1 | the recorder and replayer for chardev and netdev; the input order class; the log format 1; `--record`, `--replay` | `test_record` on one hart; identity; recbench bar. **Landed** 2026-12-22, ABI 75 (23.19) |
| B2 | replay places in snapshots; restores while recording; several harts, worlds, replay on threads; the tester-style loop | `test_record` whole; `threads-long` unchanged. **Landed** 2026-12-22, ABI 76 (23.19) |
| B3 | the video stream class, digest, file and pipe sinks, the VGA presenter | `test_video`; identity. **Landed**: the class and the sinks 2026-12-22, ABI 77; the presenter and `--video` 2026-12-23 on passive timers (P2a, ABI 80; P2b, no ABI change; 23.19) |
| B4 | the audio stream class, digest, WAV and pipe sinks; a sample-generating test device | `test_audio`; identity. **Landed** 2026-12-22, ABI 78 (23.19) |
| B5 | the input stream class, the scripted input file, i8042 glue on a test board; recorded and replayed | `test_input`; identity. **Landed** 2026-12-22, ABI 79 (23.19) |
| B6 | docs (a recorder and media guide), skills, the fit rule of section 7, this section made true | review. **Landed** 2026-12-22, no ABI change (23.19) |

Step 10b, bus timing:

| Stage | What it changes | Gate |
|---|---|---|
| T1 | offsets in LD/ST `aux`, builder, verifier, interpreter, both JITs; the bus timing brick and its refusals | `test_bus_offsets`; identity on both clocks. **Landed** 2026-12-23, ABI 81 (23.19) |
| T2 | the bus-timed bridges firing due timers; the sample point; `bus/HART` records | the timer-read and sample-point cases; device-access bar. **Landed** 2026-12-24, ABI 82 (23.19) |
| T3 | the 6502 schedules (every model, dummy accesses), the cycle-stamping test device | probe images; bench bar. **Landed** 2026-12-24, ABI 83 (23.19) |
| T4 | the stepped interpreter and the 6502 bus-cycle table; the differential test | `test_bus_6502`. **Landed** 2026-12-24, no ABI change (23.19) |
| T5 | declared stalls in the limit rule; steals | stall and steal cases; limit never passed. **Landed** 2026-12-24, ABI 84 (23.19) |
| T6 | the Z80 schedule, table and differential test | `test_bus_z80`. **Landed** 2026-12-24, no ABI change (23.19) |
| T7 | docs/clock.md's bus timing, skills, this section made true | review. **Landed** 2026-12-24, no ABI change (23.19) |

Each stage one ABI version or none, landed on main and pushed before the next (the owner's
rule), the identity gate identical at each.

### 23.14 Risks

- **Schedules transcribed wrong twice the same way.** The stepped interpreter's table and the
  lifter's schedule come from the same documents. Mitigation: the table is written from the
  cycle-by-cycle listings, the schedule from the addressing-mode summaries; a probe of each
  addressing mode is checked by hand against the documentation (as 23.1's was).
- **The due-timer check on a device-heavy loop** costs 7 % as prototyped (a device read every
  three instructions). The compare-first form should take most of it back; if not, the bar
  of 23.11 says so before T3. (T2, as landed: 4.1 to 5.1 % on the interpreter, 2.3 to 3.6 %
  on the JIT; 23.19.)
- *Outcome of the first risk* (T4, T6): the tables were written by agents that did not read
  the lifters; the 6502's differed in four places, each accepted by name (23.18), the Z80's
  in none, so where the Z80 manual is silent both transcriptions chose alike and nothing
  judged the choice (the table's open points, 23.18).
- **Live input a tick late** under a recorder: a guest that measures input latency in ticks
  sees one more. Accepted: it is a live run.
- **Logs and boards drift.** A log is tied to a brick list; a changed board refuses old logs.
  Accepted: the redesign owes no compatibility.

### 23.15 Departures from the older sections

- 5.4's "more exits from translated code around device accesses" does not happen: device
  accesses are already calls from inside blocks; the cost is an immediate and, with due
  timers, a compare.
- 5.4's "interrupts sampled at the cycle the lifter marks": the model declares the sample
  point, the core stamps line changes; lifters mark nothing for it.
- 5.4's "stall cycles lengthen the instruction" adds: the limit foresees declared stalls.
- 5.2's stepped interpreter "runs an instruction as its bus cycles": it does, over the IR,
  as a test executor, and is not the multi-master exact executor (deferred).
- 5.9's recorder "placed between live backends and the machine": it is, and it also changes
  how live input enters (a timer one tick on) so replay is exact on several harts.
- Section 7's pacer refusal is dropped (23.9; the table changed in B6).
- Step 10b's, as landed (each argued in 23.19 and marked in 23.2 to 23.7): the interpreter's
  bus form is a path of its own; the sample point stamps a timer's change with its due time
  and the ISA is told a hold began (`irq_held`); the allowance for declared stalls is
  blanket; steals land per the model's halting kinds, inside a stall after it, on the Z80 at
  their own T-state; the stepped interpreter is core-private with two modes; the 6502's
  stack read at S is not made; the interrupt's entry is not foreseen by the limit rule
  (foreseen since 74ba17b, an exception's, a reset's and a helper's accesses since d4a78ef,
  an access in pieces, a table walk's write and an SPR in "spr" since the four paths' fix,
  23.18);
  `--trace mmio` printed no access time (a bus-timed hart's access carries its cycle since
  `9c6b67f`, 23.5).

### 23.16 Decisions, as taken

The owner took all twelve on 2026-12-22, each as recommended: 1(a), 2(a), 3(a), 4(a), 5(a),
6(a), 7(a), 8(a), 9(a), 10(a), 11(a) and 12(a). Each is kept below with the options it was
chosen from and what it costs, for the record.

1. **The shape of step 10.** (a) Two steps, 10a the backends (recorder, replayer, video,
   audio, input) then 10b bus timing. (b) One step, both. (c) Bus timing first. *Taken:
   (a).* Repeatability: 10a gives every board with a live console or port a reproducible
   session at once; bus timing helps a class of machine no board in the tree is. Speed and
   control: unaffected by the order.
2. **Where the offset lives.** (a) In LD/ST's `aux` (offset + 1, 0 = today). (b) A new op
   before each access. (c) A side table per block. *Taken: (a):* no new op, no field,
   the IR of every unplaced block byte-identical, the JIT change an immediate. (b) costs an op
   per access in every pass; (c) separates the time from the access it times.
3. **Timers due inside an instruction.** (a) Bus-timed bridges fire due timers before a
   device access. (b) Every device does its timer work in `sync`. (c) Leave it (a read can
   miss a timer by up to an instruction). *Taken: (a):* correct for every device as it
   is; (b) rewrites devices; (c) is the defect 23.1 found. Speed: 2 ns a device access as a
   call, less with a compare first; nothing on unplaced harts.
4. **Stalls and the time limit.** (a) Devices declare their most per access and the limit
   rule adds it. (b) Allow a stall past the limit, counted and documented. (c) Owe the
   overrun to the next grant. *Taken: (a):* keeps "never past the limit" exact
   (repeatability on worlds and threads); cost in `limit_rule` only. (b) is today's
   documented gap; (c) puts debt in the turn runner.
5. **What the stepped interpreter is.** (a) The IR interpreter per cycle from an independent
   bus-cycle table, a test executor. (b) A resumable per-cycle executor per ISA, exact for
   shared RAM. (c) None: schedules checked by hand. *Taken: (a):* independent where
   bus-timing errors are, one engine for every ISA; (b) waits for a board (23.17).
6. **Which ISAs in step 10.** (a) 6502 and Z80. (b) 6502 only. (c) All five. *Taken:
   (a):* the two whose documentation gives every cycle and whose offsets matter most; the
   others when a board asks.
7. **How live input enters under a recorder.** (a) By a timer one tick after the poll, in a
   late order class, recorded at entry. (b) At the poll as today, recorded with every hart's
   instruction count, replayed by stopping there. (c) Record only on machines of one hart.
   *Taken: (a):* exact on every clock, hart count and runner by one path; (b) needs a
   stop at a per-hart position, which rounds do not have; (c) leaves out every board of
   several harts.
8. **What a log holds.** (a) Live streams' entries only; scripted sources named by spec and
   digest; tool writes refused while recording and ending a replay. (b) Every stream's
   entries, scripted ones as timers (not exact: a script enters inside a guest write). (c)
   (a) plus tool writes as records applied at pause points on a time barrier. *Taken:
   (a)* in step 10, (c) reopened (23.17). Control: a monitor write during recording is
   refused, the cost of exact logs.
9. **Recording on threads.** (a) Refused, as live input is; replay accepted. (b) Allowed: the
   recorder's timers make the recorded run deterministic on threads too. *Taken: (a)*
   in step 10: live input on threads also needs parking and waking work 22.8 refused; (b)
   reopened with it.
10. **A live window and host audio.** (a) Not in the library: ember's pipe sinks, and an
    optional program outside libuam built only where its host libraries are present. (b) An
    optional brick in libuam behind a host dependency. (c) The board's. *Taken: (a):*
    libuam keeps no host graphics or audio dependency; any viewer reads the pipe.
11. **Pacing and fuzzing.** (a) Pacing never refused; only live input is. (b) Keep section
    7's refusal. *Taken: (a):* pacing only sleeps.
12. **Bus timing on several harts in rounds.** (a) Refused in step 10. (b) Allowed, with
    shared devices at the timeline's time. *Taken: (a):* (b) gives times that look
    exact and are not.

### 23.17 Deferred, with the rule that reopens each

- **A resumable per-cycle executor for processors sharing plain RAM:** when a board's
  software is shown to fail under offsets because one processor's write must be seen inside
  another's instruction.
- **Bus timing on several harts in rounds:** when a board of several bus-timed harts sharing
  devices asks; it needs the device brought to the accessing hart's own time.
- **PIC, 8051 and AVR schedules:** when a board on them depends on a device's state inside an
  instruction.
- **Data wait states of memory regions** (a timed region: every access through the bridge):
  when a board's memory has data wait states its software observes.
- **Opcode fetches seen by devices:** when a board has a device that decodes fetch cycles.
- **Tool writes in a log:** when a recorded session must include monitor or gdb writes.
- **Recording on threads:** with live input on threads.
- **A live window, live audio, an audio pacer:** when a board wants them in the library (the
  optional program first).
- **Logs as fuzz seeds and mutating logs:** when a fuzz campaign starts from an interactive
  session.
- **Stepping by cycle in the monitor and gdb:** when the stepped interpreter is placeable
  outside tests.
- **Per-machine `--audio MACHINE/SINK` and `--input MACHINE/FILE`:** when a board of several
  machines has more than one device that makes sound or takes keys (today `/audio` and
  `/input` are the world's one stream each, and the board's code picks the taker).
- **Input devices beyond the 8042, and an input controller wired to interrupts:** a board's,
  by the same frontend (`uam_input_set_frontend`), when a board has one.
- **The 8042's mouse wheel:** when a board's guest enables a wheel extension.

Deferred by the owner's ruling of 2026-12-25, each when a board that depends on it is built
(23.18 has what each affects and the options it was given):

- **WAI and STP on the W65C02S: 3 cycles or 2** (stays 2; accepted by name, `wai-stp`).
- **The 6502's taken branch that crosses no page** delaying an interrupt by one instruction
  (accepted by name, `branch-poll`).
- **BBR and BBS: a second read of the zero page in cycle 3** (accepted by name,
  `bbr-reread`).
- **The read of the stack in the cycle S moves** (PLA, PLP, PLX, PLY, RTS, RTI, JSR's;
  accepted by name, `stack-at-S`).
- **Which cycles the 65C02s halt on** (the R65C02 the NMOS rule, the W65C02S every cycle).
- **Where a Z80 bus request lands** (the core at its own T-state; the processor at the end
  of the machine cycle).
- **The Z80's interrupt acknowledge** (no T-states charged; its pushes at the boundary).

Deferred by the owner's ruling of 2026-12-26, when a board that depends on it is built:

- **A hold per line** (`a3f71ba`). The boundary hold stays: a line that rises after the
  poll holds the boundary for every line, one raised in time too (deterministic and
  cut-independent). Measured and pinned on every model and executor
  (`test_hold_every_line` in `test_bus_6502` and `test_bus_z80`): on the 6502, IRQ at cycle
  0 and NMI at 1 of a NOP take NMI after instruction 2 and no IRQ before it (a hold per
  line would take IRQ after 1), NMI at 0 and IRQ at 1 take NMI after 2 (per line after 1);
  on the Z80 the same with /NMI or /INT at T-state 3 of a NOP. A hold per line needs what
  the core cannot do alone (the lines' levels and the NMI edge latches are the ISA's,
  `irq_input`): a new optional `uam_isa` op giving each bus-timed ISA's interrupt entry a
  mask of held lines, honoured by the 6502's and the Z80's entries, and the late lines as
  state in the `bus/HART` record (a field after a new flag bit; snapshots without the bit
  read as before).

Not taken, or put off, by the owner's rulings of 2026-12-26 on the steps that follow:

- **Steps 12, 13 and 14, and the V profile (20.6):** until a real need.
- **A seeded interleaving of a machine's harts** (5.8's schedule seed, 22.17) and **float
  compares as a compare-logging source** (20.17): deferred.
- **Registers named by the state an access moves** (17.27, 17.16's "not named" column): no.

### 23.18 Open

Step 10's open list, as T7 left it (2026-12-24): what 10a (B1 to B6, the turn cuts) and
10b (T1 to T6) left, gathered in one place. Each item says what it affects and, where
there is a choice, the options; where a stage report leaned to one, it says whose. Where
each is argued: 23.19 under the stage named. Closed since they were listed: the VGA
presenter's timer (passive timers), the pause state at a timer on the limit (the limit
tested before the barrier), whether `uam_device_now` in a callback is the timer's time (it
is not; the stamp takes the deadline, T2), the compare-first form of the due-timer check
(measured, T2), the stepped interpreter's speed (measured, T4), a poll at the last cycle
for the Z80 (`irq_sample` 2 and `poll < n` serve it, T6), the AArch64 JIT's offset flush
(built and tested under emulation, T1), code in a RAM region that does not hold its 4 KiB
page's base not invalidated by its own writes (found in T4; fixed in b28f324: a bus page
that no one region holds whole, on a page of its own, takes the highest generation of the
region pages it shows and of the map, the code is marked in every region that holds it,
and a page that shows two pages of its region keeps no inline store where either holds
code; `test_code_pages`; `docs/architecture.md`, "Code wherever it is mapped"),
irq-entry-past, an interrupt's entry carrying a hart past the time limit (found in T6;
fixed in 74ba17b by option (a): `uam_isa.irq_entry_accesses`, ABI 85, the most bus accesses
an ISA's entry makes, the Z80 4, the 6502 5, the 8-bit AVR 2 or 3, AVR32A 8, x86-64 a
bound from reading of 4608, none on the rest; on a cost-table hart whose machine declares
stalls the entry's need is that many times the allowance, folded into a block's worst
cost, a hart within it of the limit run an instruction a block, and an interrupt whose
entry would not fit held at the boundary where the ISA's wake condition holds, the hart's
`hold` the entry's end, taken there by the next run or a forced turn; cut-independent
because every boundary where it could hold is a boundary of every timeline;
`test_bus_z80`, `test_bus_6502`, `test_cycles_avr`, a world case on both runners;
`docs/clock.md`, the time limit), and the same of an exception's entry, a reset's vector
reads and a helper's accesses (read after T7; fixed in d4a78ef, ABI 86, by option (a)
again: `irq_entry_accesses` became `uam_isa.entry_accesses(cpu, kind)`, `UAM_ENTRY_IRQ`,
`_EXC` and `_RESET`, and `uam_helper_desc` gained `accesses`. Counted from the code: an
exception's entry x86-64 544 (four delivery attempts, each at most a task gate's 136, its
page walks read as a debugger reads and so not counted, which also brought its interrupt
bound from 4608 to 544), AVR32A 2, none on the rest (the 8-bit ISAs halt); a reset's the
6502 2 (its vector), counted twice for every hart of the machine; helpers: x86-64's far
transfers, task switches, state saves and MSRs, PowerPC's `lswx`/`stswx` and DCRs, Xtensa's
external registers, the PIC's indirect core registers. A group that may raise an exception
(an op with `UAM_P_FAULT`, a helper with `UAM_HELPER_MAY_FAULT`) runs only where it fits
with the exception's entry, by its worst; the groups after it arrive by its worst alone (an
exception ends the block); the exception is folded into a block's worst cost (`max_cost`).
A fetch fault, at a block's start, and a requested reset are held at their boundary, the
hart's `hold` their end, as an interrupt is; cut-independent for the same reason (every
place a hold is decided is the true arrival at a boundary of every timeline, the pending
state architectural or saved: the pc, `reset_request`). One defect found on the way and
fixed in the same commit: a reset a timer requested between blocks was taken after the
next block, whose end depends on where the run was cut; the run loop now takes it at that
boundary. `test_entry_held` (x86-64 #DE, #DE after an access, INT3, UD2 and an NMI; AVR32A
an address exception, SCALL, a fetch fault and INT0; Xtensa's RER: interpreter and JIT, cut
at every limit, and a world on both runners), `test_bus_6502`'s one-device and reset
cases; `docs/clock.md`, the time limit), and the four paths the rule still did not
foresee (read after d4a78ef; fixed in be39542, ABI 87): (1) an access the bus serves in
pieces stalls once per call into a device, and was counted once: the allowance is now
per call, `uam_bus_hart.acc[kind][width]` from each declaring device's most calls
(`uam_bus_dev_calls`, the bus's own unit rule: a partial unit written without
`write_masked` read first, a misaligned one in more units) or a byte at a time where the
access crosses regions, less the one call already in the sum; an `AMO` or `CAS` a read and a
write; an entry's, a helper's and a system register op's accesses at the most of an access
up to the ISA's widest (`uam_isa.widest_access`, new; 0 = 8); (2) PowerPC's referenced and
changed bits, written by the walk of any translation, a fetch's included (at a block's
translation, `spin.c`, the instruments), whose time depends on where a run was cut: no
count could be cut-independent, so the write is marked `UAM_ACC_WALK` (access.h, new) and
`uam_device_stall` ignores it, as it ignores a tool's and a DMA's; (3) an SPR a board serves
in the hart's "spr" space: `uam_isa.sysreg_accesses(cpu, id, write)` (new), the PowerPC 1
for every SPR number (a bound), read by the rule for `SYSRD` and `SYSWR`; the only ISA
whose system register ops reach a register space (x86-64's MSRs, Book E's DCRs and Xtensa's
external registers go through helpers, counted); (4) a board's hooks: unreachable, proved by
reading every way a board reaches the bus (a tool's access, `uam_space_*`, names no master;
a DMA's names its device; a steal is foreseen as before), but for
`uam_cpu_reg_space_read`/`_write`, which made a hart-mastered access and were public: moved
to the core's private `uam/bus.h`, for ISA modules only, so no board can make one. With the
fix, `block_worst` adds the larger of the two entries, not their sum (an exception ends the
block at a boundary of every timeline). `test_entry_held` (x86-64 a store a byte at a time,
across the device's end, merged; AVR32A XCHG a byte at a time, its stack in byte units;
RISC-V a load a byte at a time, across the device's end, an AMO; PowerPC a load's and a
fetch's walk, MFSPR; the 6502's merged store and IRQ, the Z80's merged store on every
executor; a reset hook's accesses; a reset the host poll requests).

**Decisions for the owner.** None open: the owner ruled on every item listed here on
2026-12-25, and on the hold per line on 2026-12-26 (accept what serves a generic framework,
snapshots, replay, debugging and fuzzing; note and defer what serves one processor or
board). Where each went:

**Decided 2026-12-25, and done.**

- **`--trace mmio` gives a bus-timed hart's access its cycle** (`9c6b67f`, ABI 88): ` cycle=N`
  after the origin on the line of an access a bus-timed hart made, the access's own cycle
  (the hart's time less the cycles the device stalled it, `uam_hart_stalled_cycles`); a run
  without the trace pays nothing; a hart on a cycle clock without bus timing, or on the
  instruction clock, prints the line as before. `test_trace_bus`.
- **A digest sink's chain survives a restore** (`ae63761`, snapshot format 6 kept): the
  chain (count, running digest) is a record `backend/NAME` of the machine whose device took
  the stream, written only once the sink has begun, outside the state digest; a run cut by
  a snapshot and run on ends with the uncut run's `video:`/`audio:` line. `test_video`,
  `test_audio`, `video-run.sh`, `audio-run.sh`.
- **A replay compares media digests itself** (`ac91332`): `--replay-media`
  (`uam_replayer_compare_media`); the log, now format 3, ends its closing record with every
  digest sink's chain (always written, free without a sink). A chain that differs is a
  disagreement (exit 133) naming the stream; the switch is refused for a log of format 1
  or 2 (which replay as before without it), a log without sinks and a run whose sinks are
  not the log's. `test_video`, `record-run.sh`.
- **A stop of the replay's own keeps its exit status** (`003de3e`): a `--break`, an `--on`
  stop, gdb or the monitor 127, a guard 129, a signal 130, an unmapped stop 131, a bound
  124, each with "no digests compared"; a stop by the guest short of the log's end, a
  digest that differs and a tool's write stay 133. `record-run.sh`, the skills test.
- **Live input with fuzzing in `uam-run` is refused** (`02f7fdf`), on one machine as on a
  board of several: `uam_world_require(w, UAM_NEED_DETERMINISTIC, "fuzzing")` once the run
  is set up; a fuzz run's default console is output only; scripted input stays taken.
  `fuzz-live.sh`.
- **A steal inside a stall: the rule kept** (lands after the stall's last cycle plus one),
  now pinned (`d1a665c`): `test_bus_6502` (LDA, INC and STA abs from a stalling device,
  every model and executor, the line swept, cut at every limit), `test_bus_z80`'s steals by
  hand cut at every limit. A landing at the steal's own cycle is caught; one at the stall's
  last cycle instead of the cycle after it is not separable on the 6502 (its poll is two
  cycles before the end).
- **A hold is for every line: measured, the boundary hold kept** (`a3f71ba`), pinned by
  `test_hold_every_line` on both bus-timed ISAs and documented (`docs/clock.md`); a hold
  per line was deferred on 2026-12-26 (23.17 has the measured case and what it needs).

**Decided 2026-12-25, kept as they are** (stated as properties in `docs/record.md`,
`docs/clock.md`).

- **Hit counts of `--on` and `--log-pc` are machine state**: an instrument a run adds is
  part of that run, so a replay with one ends in another digest (exit 133); a replay that
  should agree runs with the recording's instruments.
- **The stall allowance is blanket**: it only ever stops a machine earlier at a limit,
  never later; a proof per access (the region resolved at translation) serves no board
  today.
- **A replay cut before the log's first entry stays refused**: allowing it would need a
  record in every snapshot of a recorded run; cut after the first entry or replay from the
  start.
- **Frames on several harts in rounds are up to a quantum late**: a board that needs a
  finer point lowers its quantum or presents from a guest event.

**Deferred 2026-12-25 to 23.17** (processor-specific; each reopens when a board that
depends on it is built). The tests that accept them by name stay (`wai-stp`,
`branch-poll`, `bbr-reread`, `stack-at-S`): WAI and STP on the W65C02S (3 cycles or 2,
stays 2); the 6502's taken branch that crosses no page delaying an interrupt; BBR and BBS's
second read of the zero page; the read of the stack in the cycle S moves; which cycles the
65C02s halt on; where a Z80 bus request lands; the Z80's interrupt acknowledge.

**Known limits** (documented in `docs/clock.md` and `docs/record.md`; no decision pending).

- Bus timing on one hart, on the 6502 and the Z80 only, on the model's costs; PIC, 8051
  and AVR schedules, data wait states of a region, opcode fetches seen by devices, several
  bus-timed harts and the multi-master executor are 23.17's.
- `--record` and `--replay` refuse a link port on a hub outside the process that keeps time
  (exact or loose), and one there that no recorded stream takes (a device's own): its input
  is not, or not whole, in the log (`docs/record.md`, "Links and host networks";
  `record-link`). The entries for it are step 11's (section 12).
- A remote window's owner is brought up by whole instructions: a write inside an
  instruction that straddles the reader's time is not seen (23.5).
- The 65C02s' unused opcodes make no access (neither transcription establishes the reads
  T3 assumed); the NMOS undocumented opcodes' bus behaviour is their modes'.
- A bus-timed hart with a steal pending runs on the interpreter until it is taken.
- A hold is for every line: a line raised after the poll holds the boundary for every line,
  one raised in time too (measured, `test_hold_every_line`; a hold per line deferred
  2026-12-26, 23.17).
- Hit counts of `--on` and `--log-pc` are machine state; the stall allowance is blanket; a
  replay cut before the log's first entry is refused; frames on several harts in rounds are
  up to a quantum late (all four decided 2026-12-25, above).
- x86-64 on a cost table foresees every entry at its bound, 544 accesses, each at the most
  an access of 8 bytes can take (8 calls a byte at a time, 16 where each byte of a device's
  unit is read to merge), so with stalls declared it stops before an instruction that
  touches memory up to some 545 x 8 allowances early, and a world forces its turns there
  (its cost table is a cycle an instruction).
- The per-call bound is a bound: an access of 8 bytes is foreseen as made a byte at a time
  wherever any declaring device could see it so (across regions), and a system register or
  an entry's access at the ISA's widest; a machine whose stalling devices serve every width
  whole pays a little more than before only where its accesses could cross a region.
- A PowerPC table walk's referenced and changed bits written into a device that stalls do
  not stall (`UAM_ACC_WALK`): a fetch's translation writes them at a block's translation,
  whose time depends on where the run was cut, so a stall there could not be
  cut-independent. Such a device must not arm a steal from that write (none in the tree
  does).
- The stepped interpreter: a poll at an instruction's last cycle is not expressible
  (`poll < n`; neither ISA needs it); a table's cycles past the IR's count are reported, not
  walked; it is not placeable outside tests (stepping by cycle in the monitor and gdb is
  23.17's).

**Not established** *(not re-checked: no part and no listing at hand)*.

- The cycles against silicon: both transcriptions of each ISA are of documents.
- The Z80 table's twelve open points (`tests/unit/bus_table_z80.c`, its head): where a long
  machine cycle's extra T-states go, INI's machine cycles, the byte order of two-byte stack
  and memory accesses, the refresh address, the DD CB forms' fourth byte, the undocumented
  forms' cycles, a repeating iteration's 5 T-states as internal, CPIR's repeat, the poll for
  EI, HALT and a lone prefix. The lifter made the same choices from the same manual, so the
  test cannot judge them; a cycle-by-cycle listing would. The CMOS part's timing
  differences (one table for both).
- Any DMA's timing on silicon: no device in the tree arms a steal but the test devices and
  the skills' example; the 2A03's sprite and sample DMA are a board's.
- How many boards need the multi-master executor (23.6).
- The AArch64 speed of every figure (cross builds, under user-mode emulation only).
- That the OS rows above 1.005 in T1's tables are noise and not a fixed cost.
- x86-64's `entry_accesses` (544) and its helpers' counts: bounds from reading the delivery,
  task-switch and state-save code, not counts measured (real mode's 3 pushes are run,
  `test_entry_held`); AVR32A's are run on a stalling stack (`test_entry_held`), the 8-bit
  AVR's too (`test_cycles_avr`); the PowerPC's and the PIC's helper counts are read, not
  run.

**Test gaps.**

- **Mutations not caught** (T5, T6): a steal inside a stall landing at the stall's last
  cycle rather than the cycle after it (a landing at its own cycle is caught since
  `d1a665c`); `steal_halts` without `OTHER` on the Z80 (the core's rules cannot tell
  the two on its instructions); the stepped interpreter's continuation polling as an
  instruction's end (the table's poll and the model's differ nowhere on the Z80). Since
  d4a78ef: the exception's entry dropped from a block's worst (`block_worst`, now the
  larger of the two: every ISA's interrupt entry is at least its exception's, so the
  mutation changes nothing in the tree), and
  x86-64's count lowered within its bound (544 against real mode's 3 pushes: lowered to 2
  it is caught). The 6502's reset count lowered to 1, or counted once a hart, is caught only
  by `test_bus_6502`'s pinned hold (the hart at 0 under a limit of 3): one reset of one
  hart reads 2, under either. Since the four paths' fix: a reset's accesses at the bare
  allowance, not at the widest access's (the only reset that reads, the 6502's, reads a
  byte, never more than one call).
- **Fuzz throughput with the brick placed**: not measured (T7 ran a `--fuzz-replay` on a
  bus-timed 6502: taken, verdicts ok).
- From 10a: a host of big-endian byte order (the audio digest, the input encoding); a WAV
  file past 4 GiB; two-hart cycle-clock machines with the tone device (by hand only).

### 23.19 As landed

**B1** (2026-12-22, ABI 75; commits `ca4a302` the decisions as taken, `b61e735` the input
order class, `022ce12` the recorder, the replayer and the log, `a3ff58e` the tools,
`bf1dc84` `--record` and `--replay`, `f07bd87` the tests, `cc172fb` recbench, `40e23db` a
refusal's wording, and this section's commit).

What landed: `uam/record.h` (`uam_world_add_recorder`, `uam_recorder_watch`, `_watch_all`,
`_script_spec`, `_begin`, `_end`, `_entries`; `uam_world_add_replayer`, `uam_replayer_begin`,
`uam_replayer_result` with `uam_replay_result`; `uam_record_tool_write`); a brick kind,
`UAM_KIND_RECORDER` (types `recorder`, `NONDETERMINISTIC`, and `replayer`), one per world, of
no machine and in no snapshot's brick list; `UAM_TIMER_ORDER_INPUT` (clock.h); a gate pointer
in `uam_backend`, NULL without a recorder or replayer (the ABI change), tested once in
`uam_stream_input` and in a chardev's and a netdev's poll and descriptor; a `digest` op on
`uam_backend_ops`, which the scripted chardevs (`string:`, `script:`, `in=`) have;
`uam_chardev_room`; the log format 1 as record.h writes it out; `uam-run --record FILE`,
`--replay FILE`, exit 133 for a replay that diverged or whose digests differ;
`tests/unit/test_record.c`, `tests/runner/record-run.sh`, `tests/bench/recbench.c`.

Figures: recbench (one-byte entries, a tick between them, best of seven, one core) 6.1 ns
an entry with no recorder, 28.7 ns recording (22.6 ns over), 11.4 ns replaying (5.3 ns
over): under the 30 ns bar. The identity gate (`base` and `code` against `3cb9d5c`)
identical: a world without a recorder runs as before.

Departures from 23.8, and why:

- **One replay timer, armed again per entry**, not one per entry armed at begin: the next
  entry is armed when the last fires, in the same order class, so a device timer armed by
  an entry for the same tick fires before the next entry, as it did when recorded (each
  recorded stream's timer was armed by its own poll); one timer is a few bytes whatever the
  log's length.
- **The recorder's and the replayer's timers are host timers** (`uam_timer.host`): written as
  not armed, counted in no rank, and skipped by the snapshot's check that every armed timer
  was saved by its owner (that check now skips host timers; a link node's, the other host
  timer, is saved by its node as before). So a snapshot taken while recording and one taken
  at the same time in the replay have the same digest, which the pause-point test checks;
  the replayer's place in snapshots (`replay/NAME`) is B2's.
- **An entry's time is the timer's**, the poll's time plus one, whatever time the source
  stamped; a kept remainder is armed again at the next poll (plus one). Input kept and not
  entered when the recording ends is dropped, not logged, so a replay ends where the
  recording did.
- **The start's digest is written for a power-on start too** (the world's state digest at
  begin): a replay on another image, reset entry or board option is refused at begin
  rather than diverging in silence. `uam_record_start` says which start it was, and a replay
  must begin the same way.
- **ember's version** is written as `ABI N` and not compared: the brick lists and the digests
  are what a replay needs to be exact.
- **A scripted stream's digest** is of its steps (what it sends and waits for), the same for
  `string:` and `script:FILE` with the same steps; the replay checks the digests before the
  start's, so a changed script is named as such.
- **The tools' writes** are more than 23.8 lists: a monitor `write`, `load`, `reg` with a
  value, `send`, `input`, `link inject`, `irq`, `reset`, `rule`, `mmio-rule`, and gdb's `G`,
  `P`, `M` and a continue at an address. A snapshot restore is refused while a recorder or
  replayer is begun (B1; 23.8's "a restore while recording ends the log" is B2's), and
  `UAM_NEED_RESTORABLE` refuses a world with one placed.
- **A replayed chardev entry that does not fit** (the ring took fewer bytes than the log
  holds) ends the replay as diverged rather than running on inexactly.
- **Refused in B1, for B2**: a world of several machines, a machine of several harts, replay on
  the threaded runner (recording on threads is refused for good, decision 9), a restore
  while begun, the tester-style loop; `uam-run` refuses `--record`/`--replay` with
  `--threads`, fuzzing, `--fuzz-snapshot`, each other, and on boards of several machines.
- **Commits**: the gate, the recorder, the replayer and the log landed as one commit, since
  the gate's functions are the recorder's and replayer's; the tools, the runner, the tests
  and the bench are separate.

**B2** (2026-12-22, ABI 76; commits `b14f953` the idle's skip and the stall under an armed
entry, `bf9b853` the cross wires' order class, `8535e14` the recorder's and replayer's B2,
`f75dcf1` `uam-run`, `230c8f5` the tests, and this section's commit).

What landed: the PLACE of each stream a recorder or replayer takes (the entries entered
and a hash chained over time, length and bytes), state of the taking machine, written alike
by both as the snapshot record `replay/STREAM` (none while it entered nothing), so the
pause-point digests of a recording and its replay are equal; a snapshot taken while
recording or replaying replays from the middle of the log (`uam_replayer_begin` finds each
machine's next entry from the places, refusing places no prefix of the log gives); a
restore during a replay puts it at the snapshot's place; a restore while recording closes
the log and begins the next (`uam_recorder_log`: `PATH`, then `PATH.1`, `PATH.2`, ...) of a
restored start whose digest is the restored state's; `UAM_NEED_RESTORABLE` holds with
either placed. Several harts and worlds of several machines record on the turn runner and
replay on it and on the threaded runner, each machine's entries timers of its own clock
(fired by its own worker on threads); `uam_replayer_until`; `uam_replay_result.ahead` and
`.world_differs`; `uam_recorder_stop_input`. The log's format 2 (format 1 still read).
`uam-run`: `--record` and `--replay` on any board, `--replay --threads`, with
`--load-snapshot` and `--save-snapshot`; SIGINT or SIGTERM while recording closes the log
where the run went on to (exit 130). Tests: `test_record` whole (one hart, two in rounds,
two machines busy or one asleep, every clock kind, interpreter and JIT, snapshots, the
host's stop, the loop), `record-run.sh` extended, `record-tools.py` new.

Figures: recbench (as B1's) 6.4 ns an entry plain, 28.1 ns recording (21.7 over), 12.6 ns
replaying (6.1 over): under the 30 ns bar. The tester-style loop, 100 rounds of record,
replay on the turn runner (and on threads for the worlds) and compare over six
configurations, takes 1.3 s in `test_record` (2.3 s whole), so it runs in the unit suite.
Fuzz rate (`tests/fuzz/throughput.py`, rv32-ref, one core, three alternations against
`3cb9d5c`): havoc 0.993, i2s 0.997, trim 0.988 of the reference, plain 1295 against 1299 M
instructions/s: noise; B1's checks in the hot path cost nothing measurable. The identity
gate (`base` and `code` against `3cb9d5c`) identical. `threads-long` 13 of 13; the
determinism tester's round four times 140 of 140. `xbench.sh --world`: every bar passes.
`xbench.sh --threads`, alternated three times each against `3cb9d5c` and against B1 (host
load 2 to 4): the two- and four-machine rows equal or a little faster; the eight busy
machines at lookahead 1024 row 38 to 42 ms on threads against 35 to 38 (B1 and `3cb9d5c`),
under its 2.5 bar in some runs; not code placement but false sharing, fixed after B2
(below).

Departures from 23.8 and 23.13, and why:

- **The log's format 2.** Format 1 could not hold what B2 needs: a log after a restore does
  not begin at the streams' zero, so the header carries each stream's place at the start;
  the closing record carries the world's digest and time, the bound of its last run (a
  world's replay runs to it), each machine's PENDING times (entries armed and not entered
  when the log closed: a replay arms a timer at each that enters nothing, since such a
  timer bounds how far harts in rounds run, a hart on a cost table held short of the limit
  keeping the others at the timer) and whether its harts all waited with nothing armed
  (the replay is given one tick more to stop the same way, an idle round and then the
  stop). A machine held short of its limit by a hart on a cost table ends at the limit.
- **The place is written only once a stream entered something**, so a snapshot of a run
  without input has the record list of one without a recorder; a snapshot taken before the
  log's first entry replays from the log's start only (the start's kind and digest are
  compared then, not in the middle).
- **A restore during a replay re-enters the log** at the snapshot's place even after the
  replay diverged; a place not in the log ends it as diverged. Divergence still lets the
  streams go (B1).
- **The next log's name**: `PATH.1`, `PATH.2`, ... (`uam-run` says which is the last).
- **Worlds end at the recording's last bound** (`uam_replayer_until`), not by a time limit
  on each machine: a machine's own limit would mark its turn done and change how
  `UAM_WORLD_END_FIRST` and the turn records go.
- **Where host input meets the turns** two rules keep a recording and its replay alike:
  a machine woken by host input after waiting parked skips no further than the earliest
  time a message can still reach it (the others ran on grants that took it to wait), and at
  the end of a bounded run (or an `END_FIRST` run's first stop) a parked machine taking a
  recorded or replayed stream runs on, waiting, to the bound (the replay, its next entry
  armed, runs it so). Both only under a recorder or replayer.
- **Three fixes the replay exposed**, none changing a run without a recorder (the identity
  gate): the idle's skip went past a timer the host's poll had just armed (the entry fired
  late, at another time than its log's); a stalled machine waited on the host while its
  input was armed already; a cross wire's inbox re-armed itself before an input-class
  timer at its tick for ever (it now waits only for timers of an earlier class).
- **A signal while recording** (`uam-run`): the input stops (what is kept dropped), the
  signal's stop and status are taken back (they are state, and the replay has none), the
  run goes on to one tick past the machine furthest on, and the log closes there; exit
  130, the replay agrees.
- **On threads**, a replay that ends at a machine's stop with machines ahead (22.6)
  compares no digests and `uam-run` keeps the run's exit status, not 133; bounded in world
  time it compares them as on the turn runner. A replayed stream is no live input to the
  threaded fit.
- **Refused, with the reason**: recording on threads (decision 9: record on the turn
  runner, replay with `--threads`); `uam-run --replay` (and `--record`) with fuzzing or
  `--fuzz-snapshot` (a fuzz input leaves the log's run; logs as seeds are 23.17's).
- **`uam-run`**: a replay cut short by a time bound of the run's own (`--max-time`, `-n`,
  `--max-ticks`) says so and keeps exit 124, so that its `--save-snapshot` replays on.
- **Found, open**: several harts in rounds are not cut-insensitive at a time limit (the
  rounds' (19.9), not B2's; found by a replay, reproduced without one, and on the threaded
  runner nondeterministic: below, "After B2").
  `test_record`'s host-stop case cuts the replay where the recording was cut for that
  configuration. A signal while recording such a board cuts it where host timing has it;
  its replay then says it disagrees (exit 133) rather than passing.

**After B2** (2026-12-22; the three things B2 left open looked at; commit `2272cc4` the
threaded workers' arrays in lines of their own, and this section's commit).

- **Eight busy machines on threads** (`xbench.sh --threads`, "eight busy machines,
  lookahead 1024", bar 2.5). Real, not host noise: `wbench tbusy 8 1024` against `3cb9d5c`
  (and B1 in three of the rounds), alternated 11 times a round, 17 rounds at loads of 1.1 to
  2.7, took 37 to 40 ms on threads at `ca865fd` against 29 to 37 ms for `3cb9d5c` and B1 in
  the same rounds (the turn runner's 98 to 100 ms alike), and more processor time (279 to
  308 ms against 214 to 283). Not code placement: `3cb9d5c` with 832 bytes of
  padding ahead of the threaded runner, which puts its code where `ca865fd` has it, ran as
  `3cb9d5c`. False sharing: each worker's arrays that it writes at every look (`view`,
  `rd_act`, `rd_state`, `rd_park`, `vpark`) were allocated by `malloc`, one worker's after
  another's, so a line could hold the end of one worker's and the start of the next one's;
  which did was where the heap stood, and B2's `uam_runner.last_until`/`last_bounded` (16
  bytes in an allocation made earlier) moved it. Removing those two fields ran as
  `3cb9d5c`; aligning the runner, or the machines' records (`tr_mach`), did not. Fix: the
  arrays (and `ms`, `deps`) each in cache lines of their own. Then 29.5 to 30.3 ms against
  `3cb9d5c`'s 29.3 to 30.1 (three rounds of 11, load 1.2); `3cb9d5c` with the arrays so (and
  the machines' records too) ran as before, 29.2 to 31.0 ms. Nothing computed changes.
  `xbench.sh --threads` alternated with `3cb9d5c` (four runs of it, three of this tree, load
  1 to 1.8): eight busy machines at 1024 3.20 to 3.56 (28.2 to 31.3 ms on threads) against
  2.65 to 2.84 (35.0 to 37.5 ms; `3cb9d5c` has the old allocation, its luck varying with the
  host); the messages row 3.87 to 3.99 against 3.66 to 3.79, under its 4.0 bar in every run
  of both; every other bar passes.
- **The fuzz rate about 1 % low for a board with no recorder.** Real (`fz.py` against
  `3cb9d5c`: 0.986 to 0.989 in three runs, 0.989 in a 16-round rotation), and all of it in
  the snapshot restore: timing each phase of `uam_fuzz_run_one` (`rdtsc`, the same harness
  patch on each tree, eight runs) put the restore at 5164 cycles on `3cb9d5c`, 5331 on B1
  and 5361 on `ca865fd`, the run, the input's delivery and the rest unchanged. Inside it,
  the devices' restore callbacks (the PLIC's 978 to 1057, the UART's 100 to 145) and the
  record loop; the code they run is the same instruction for instruction (`objdump`), on a
  byte-identical snapshot, and B1 and B2 add only two or three tests of `world->rec` on the
  path. Bisected over B1: `b61e735` as `3cb9d5c`, `022ce12` (the recorder, the gate, 33 KB
  of code ahead of the rest of the machine module) +140 cycles, `bf1dc84` (`uam-run` alone,
  nothing on the restore path) about +60 more. And `3cb9d5c` with 1728 bytes of padding after
  `chardev.c` (code nothing runs) restored in 5321 cycles and fuzzed at 0.986 of itself: a
  shift of code alone costs as much as B1 and B2 do. Tried without effect on the gap: the
  restore split off a cold path (GCC split `uam_snapshot_restore`), `idle()`'s B2 lines
  reverted, `world->rec` in the world's first line, the heap moved by 32 bytes, padding of
  2 to 32 KB at `backend.c` on either tree; with the restore path's core functions grouped
  under `UAM_HOT` both trees restored faster (5030 and 5222) and the gap stayed. Code and
  heap placement, which nothing done here controls; not removed. After `2272cc4`, `fz.py`
  against `3cb9d5c` five times: 0.990, 0.990, 0.991, 0.982, 0.990. (No hardware counters on
  this host: `perf_event_paranoid` 3.)
- **Several harts in rounds and a cut at a time limit.** Reproduced without a recorder or
  replayer: a 6502 machine (RAM, a device whose timer ticks every 37 root ticks, whose
  counter and the low byte of the time the harts read and mix into shared RAM), run whole to
  2000 ticks against run to T1 then on to 2000, T1 swept over 1 to 1999, state digests
  compared. Two harts in rounds on a cost table: 1607 of 1999 cuts end in another state
  (guest RAM differs, the harts' cycles not); on unit cost 1874; at a fixed ratio of 2/3
  (unit cost) 1848; with no timer at all 1998 and 1992. One hart on a cost table, one on
  unit cost, one at 2/3, two on the instruction clock: 0 of 1999. Interpreter and JIT
  alike. The mechanism is 19.9's own rule: a hart's turn runs to its barrier, min(round
  end, time limit, next timer), so a time limit ends every hart's turn. Run whole, hart 0
  runs [a, B) and then hart 1 [a, B); cut at T1 inside that stretch, hart 0 runs [a, T1),
  hart 1 [a, T1), and the next run hart 0 [T1, B), hart 1 [T1, B): hart 1's accesses in
  [a, T1) come before hart 0's in [T1, B), and what hart 1 reads of the timeline (the
  monotone timeline, 19.9) is T1 rather than B. A cut that falls on a round's end or a
  timer moves nothing on unit cost (no counterexample at quantum 8, 64 or 4096); on a cost
  table it still can, since the limit holds a hart before an instruction that would END past
  it (22.17) where a barrier stops one that STARTS at or past it: 40 of the 54 timers' ticks
  are cuts that differ (B2's "near a timer"). The instruction limit, snapshots and hooks
  stay cut-insensitive (19.9, `test_cut`). **On threads it is a determinism defect**: a
  machine's grants are its time limits, and on the threaded runner they fall where the
  other workers have got to. The same machine beside a one-hart machine, a cross wire of 3
  us each way, run to 200000 ticks: on unit cost, 40 threaded runs (two workers, no
  perturbation) gave two final states (37 and 3), neither the turn runner's; with the
  tester's perturbation seeds 0 to 39, 40 states. On the instruction clock, and with one
  hart on a cost table, all 40 equal the turn runner's; two harts on a cost table also did
  here (not explained, and not to be relied on given the single machine's figures). The
  tester's `cycles` world has such a machine (m2) but its guest cannot tell an
  interleaving from another (each hart folds what the device wrote at timers, which are
  barriers in every run). Not changed: every way out changes the results of
  uncut runs or what a time limit means. The options, for the owner:
  (a) keep it, and make the limits part of a run's definition: a replay cuts where the
  recording was cut (the log keeps each machine's bounds), as `test_record`'s host-stop
  case does by hand; free, exact for replays and snapshots (a snapshot at a cut and run on is
  the cut run), but a pause at a time (the monitor, gdb, `--max-time` then on) still
  changes such a board's run, and on threads it leaves the defect below as it is.
  (b) a time limit stops the run as the instruction limit does, inside the running hart's
  turn: the later harts stand behind the limit at the stop, up to a round, and the next run
  goes on in the turn order the uncut run has; cut-insensitive by construction, no speed
  cost, but every bounded run ends in another state than today (digests, pause-point
  snapshots, the identity rows of several harts), and a world's grant no longer brings all
  of a machine's harts to it (the turn runner and the threaded runner take the machine's time
  as the timeline, and what a message to a hart behind it means needs settling).
  (c) time limits honoured only at round ends (the quantum's grid): cut-insensitive where the
  grid is the only cut, but a limit lands up to a quantum early or late (4096 root ticks by
  default), every bounded run changes, and worlds whose lookahead is below the quantum need
  the forced turn often.
  (d) a quantum of one root tick: (c)'s grid everywhere at a large speed cost, and on a cost
  table the hold rule still differs from the barrier's.

**B3, in part** (2026-12-22, ABI 77; the library, the tests, and this section's commit).

What landed: `uam/video.h`, a fourth backend class `UAM_BACKEND_VIDEO` (`uam_video`,
`uam_video_ops` with a `frame` op, `uam_video_new`, `uam_brick_video`): `uam_video_frame(v,
time, w, h, format, pixels, stride)`, `uam_video_frames`, `uam_video_dropped`; two pixel
formats, `UAM_PIXEL_XRGB8888` (a host `uint32_t` 0x00RRGGBB, `uam_vga_render`'s) and
`UAM_PIXEL_RGB888` (what the file and pipe sinks write); the frame digest
(`uam_video_frame_digest`: width, height and each pixel's red, green and blue, the same in
either format, at any stride, on any host); the sinks in `src/host/video_backends.c` and
`uam_video_open`'s specs: `digest` (each frame's time and digest, `uam_video_digest_marks`;
a running digest chaining them and the count, `uam_video_digest_get`), `file:PREFIX` (a binary
PPM, netpbm's P6, a frame: `PREFIX<n>.ppm`), `pipe:PATH` and `fd:N` (a 32-byte header,
"UAMV", version, time, index, width, height, little-endian, then RGB888 rows; video.h spells it
out). A video stream is never live, takes no input and no observer, is not watched by a
recorder, and holds nothing a snapshot keeps (`machine_stream` and the record reader skip
the class). `tests/unit/test_video.c`.

Figures: the digest sink, one core, best of seven rounds of 200 frames of XRGB8888: 21.4 us a
frame at 320x240, 85 us at 640x480 (23.11 estimated 50 to 100 us at 320x240; four lanes of
the snapshot digest's multiply and shift, two pixels a word). The identity gate (`base` and
`code` against `3cb9d5c`) identical; nothing places a video stream by default.

Decisions, local, with the reason:

- **Nothing of a sink in snapshots; a restore leaves a sink as it is.** A sink is the host's
  record of what was shown, in the host's order, as a console's output file is: a snapshot
  that held a sink's place would depend on which sinks a run opened (backends are in no brick
  list) and would change the guest's state digest with a sink against without one. A test
  compares the frames presented after a restore with the first pass's (`uam_video_digest_marks`
  keeps each frame's time). If a replay or a cut run must end with the uncut run's running
  digest, the digest sink's chain would have to be machine state (`backend/NAME`, only when
  begun): not done, for the owner if wanted.
- **One file a frame, PPM.** Every image tool opens one as it is, and a file is whole once
  written; a stream of frames for a program is the pipe's. An existing file of the name is
  replaced.
- **The pipe drops, never blocks.** A frame the descriptor has no room for is dropped whole; a
  frame a write took in part is finished before any later frame (later ones dropped until it
  is), so a reader always finds a header where a frame begins; SIGPIPE is kept from the
  process (blocked around the write and taken back if the write raised it); a FIFO without a
  reader drops frames and is opened again at the next frame, so a viewer can come and go; on
  any other descriptor a closed reader drops every later frame. Blocking would tie the run's
  speed to a viewer's; the guest's state depends on neither, since nothing returns.
- **The `digest` op of `uam_backend_ops` is not the video digest.** B1 gave it to scripted
  streams: its presence names a stream in a recorder's log, and a replay compares it at begin.
  A video digest is the run's output, known at its end, so a video sink has no `digest` op;
  a replay compares frames by placing a digest sink in each run and comparing
  `uam_video_digest_get` (what the presenter's tests do; `uam-run --video digest` prints
  it).

**Held: the VGA presenter, and with it `uam-run --video`.** A presenter as 23.9 and 23.13 have
it, a timer brick at the board's rate, is not invisible to the guest's run, whether or not its
timer is a host timer (`uam_timer.host` only keeps a timer out of snapshots and ranks; it is
still on the scheduler's list). Shown with a scratch program on this tree (RV32, no presenter
code, a host timer re-armed every 1000 ticks standing for one): (1) one hart in WFI with
nothing armed stops with `UAM_STOP_DEADLOCK` at tick 1; with the timer it runs to the time
limit (`--max-time`), its state digest another, and with a stall bound instead (`max_stall`
1000) it ends in `UAM_STOP_LIVELOCK` at tick 1000000; a timer firing while every hart waits is a stall
round, so it also moves where a livelock is declared for a guest that has timers of its own;
(2) two harts in rounds on unit-cost cycle clocks running a shared counter: 64570 without the
timer, 78030 with it, at the same time limit, since a timer is a barrier that ends every hart's
turn (19.9; the same mechanism as "After B2"'s cut); (3) on the instruction clock, two harts in
slices, and one hart on any clock that does not wait: no difference. A world adds a fourth
(argued, not run): a machine whose harts all wait with nothing armed parks; with the timer it
runs on through its grants. So the rule "a run with and without a presenter has the same guest state" cannot hold
for a presenter on a timer of the scheduler. Options, for the owner:
(a) a **passive timer** class in the scheduler: a timer on a list of its own that never is a
deadline for anything the guest's run depends on (not a barrier of rounds, not a target of the
idle's skip, not a stall round, not counted for parking or a world's grants); on one hart and
on the instruction clock it still ends a block at its tick (invisible there: the instruction
limit, snapshots and hooks are cut-insensitive, `test_cut`), so a frame is the state at its
time exactly; in rounds on cycle clocks it fires between turns once every hart has passed it,
so the frame is the state at the first turn boundary past its time (deterministic for a run
not cut by a time limit, which moves the guest's run there anyway); while every hart waits its
ticks are fired as the idle skips over them; with no guest timer armed and nothing to wait for
the run ends as it does today and the frames end with it. Cost: a second next-time read where
a block's deadline is computed and in the idle's skip, and changes to the run loops, the
scheduler and the idle that the identity gate must show change nothing unplaced; invisible by
construction; frames on several harts in rounds are of the turn boundary, not of the tick.
(b) a presenter on a **guest timer** as 23.9 says, documented as changing the run of a waiting
or multi-hart machine (and its digest), opt-in only for boards that accept it: simplest, but
breaks "a board without it is byte-identical" only in the sense that a board with it is
another run, and a recording made with a presenter replays only with one.
(c) a presenter **driven by the host**, at host polls or the run's stops, frames stamped with
the time rendered: invisible, costs nothing in the run loop, but the frames (and so their
digests) are not deterministic, which a replay cannot compare.
(d) a presenter **driven by the guest's own events**: a device that presents at its own
accesses (vertical retrace read, a register write), as `test_video`'s test device does;
invisible and deterministic, but it presents only what a guest touches, and the VGA's
retrace bit is read by polling loops at the guest's pace, not at a rate the board names.
Nothing of (a) to (d) is built. `--video SINK` waits for it: no board offers a video stream
until a presenter or a device presents. (Decided since: (a), the turn-cuts study's D5; passive timers
and the presenter on them landed 2026-12-23, "Passive timers" and "The VGA presenter" at the
end of this section.)

**B4** (2026-12-22, ABI 78; commits `b004e1a` the sinks' pipe writer shared, `1860a16` the
audio stream class and its sinks, `77a1dec` the test device, `b564e9a` `uam-run --audio`,
`48b2268` the tests, and this section's commit).

What landed: `uam/audio.h`, a fifth backend class `UAM_BACKEND_AUDIO` (`uam_audio`,
`uam_audio_ops` with a `chunk` op, `uam_audio_new`, `uam_brick_audio`):
`uam_audio_samples(a, time, rate, channels, format, data, n)` (n frames of `channels`
interleaved samples at the device's rate, `time` the first frame's), `uam_audio_chunks`,
`uam_audio_dropped`, `uam_audio_frames`; two sample formats, `UAM_SAMPLE_S16` (`int16_t`,
host order) and `UAM_SAMPLE_U8` (128 silence); the chunk digest (`uam_audio_chunk_digest`:
rate, channels, frame count and every sample's value); the sinks in
`src/host/audio_backends.c` and `uam_audio_open`'s specs: `digest` (each chunk's time,
digest and frame count, `uam_audio_digest_marks`; a running digest chaining time and digest,
the counts, `uam_audio_digest_get`), `wav:PATH` (`uam_audio_wav_files`), `pipe:PATH` and
`fd:N` (a 40-byte header, "UAMA", version, time, index, rate, channels, frames, bytes,
little-endian, then S16 little-endian samples; audio.h spells it out). As video: never live,
no input, no observer, not watched by a recorder, nothing in snapshots (`machine_stream`, the
record reader and the recorder's watch skip the class). The video sinks' pipe writer, the
`fd:N` number, the kept buffer and the digest step moved to `src/host/media_sink.c`
(internal) and serve both. The test device `tests/boards/tone.c` (a tone, a saw or a held
sample, S16 or U8, mono or stereo, a chunk of BLOCK frames from its own timer at its rate,
frame k at start + floor(k * clock rate / rate) ticks), on `rv32-test -o tone=1`. `uam-run
--audio SINK`. `tests/unit/test_audio.c` (the `audio` test), `tests/runner/audio-run.sh`
(`audio-run`).

Figures: the digest sink, one core, best of seven rounds of 20 s of audio, three runs: 9.5 to
9.6 us a second of 44.1 kHz stereo S16 in chunks of 441 frames (10 ms), 8.3 to 9.3 us in
chunks of 4410 (about 0.1 ns a sample; four lanes of the snapshot digest's step, four
samples a word). The identity gate (`base` and `code` against `3cb9d5c`) identical: 276 and
176 files; nothing places an audio stream by default, and the video sinks write what they
wrote. `meson test` 663 and the one expected failure; `audio`, `video` and `audio-run` 20
times over four rounds, the record, threaded and determinism tester tests twice, the world
suite ten times: no failure; `test_audio` and `audio-run` clean under the address and
undefined-behaviour sanitizers and under the thread sanitizer.

Decisions, local, with the reason:

- **Two sample formats, and the value is what counts.** S16 in host order (a device's
  register or buffer as it has it) and U8 (what 8-bit sound hardware gives); a U8 sample u
  is the value (u - 128) * 256. The digest and every sink take values, so one sound in
  either format has one digest and one file, and the digest is the same on any host (it
  reads values, not bytes; a fixed chunk's digest is fixed in the test). The file and pipe
  sinks write S16 little-endian whatever the device gave, as the video sinks write RGB888:
  one format for every reader. More formats (24-bit, float, planar) wait for a device that
  has them.
- **The chunk is the unit.** A device presents what it made since the last call, so the
  sinks, the digest marks and the pipe's header go by chunks; the running digest chains
  each chunk's time and digest, and two runs that chunk the same sound otherwise differ (as
  two runs presenting other frames do). The digest covers rate, channels and frame count
  besides the values.
- **WAV: the header rewritten after every chunk** (two 4-byte writes at offsets 4 and 40):
  a run killed or crashed leaves a file whose lengths are those of the whole chunks in it;
  a chunk whose write fails is cut off again (the file truncated to what the header says).
  **A new rate or channel count begins the next file**, `PATH.1`, `PATH.2`, ..., the
  recorder's naming (B2), rather than refusing the chunk: a guest that reprograms its
  sound loses nothing and each file is a right WAV; the same when the data would pass what
  a WAV's 32-bit lengths hold. A sample format change needs no new file (the file is S16).
  The file is created when the stream is opened (a path that cannot be written is refused
  then, not at the first chunk) and its header written at the first chunk, so a stream that
  presented nothing leaves it empty; a next file that cannot be made ends the sink (every
  later chunk dropped, logged once).
- **The pipe: a 40-byte header** (magic, version, time, index, rate, channels, frames, the
  byte count that follows, so a reader can skip a chunk without reckoning), and the video
  pipe's rules by the same code: dropped whole, never blocking, SIGPIPE kept from the
  process, a FIFO opened again for the next reader.
- **The test device takes the stream when it is created** (the board's build), not at
  sealing: `uam-run` asks right after the build whether a device took `/audio`, before the
  two run paths (one machine, several) part. **`--audio` is one stream, `/audio`, the
  world's**: on a board of several machines the board's code decides which device takes it.
- **`uam-run --audio` refused with fuzzing** (`--fuzz-*`, `--fuzz-replay`,
  `--fuzz-snapshot`): every input's run would present to the one sink, restores and all,
  and the digest sink would keep 24 bytes a chunk for the whole campaign. With `--record`
  and `--replay` it is taken: a replay presents the recording's chunks, and the digest
  lines agree (`audio-run`). With `--threads` too: the stream is not live.
- **The digest sink's line** (`uam-run: audio: N chunks, M sample frames, digest 0x...`) is
  printed at exit whenever `--audio digest` is given, as `--state-digest` prints its digest:
  the sink is the switch's output, not a new diagnostic. The WAV and pipe sinks print
  nothing.
- **The test device** lives in `tests/boards` (not the library's device set): its timer is
  the machine's, saved and restored, and it makes its samples whether or not a stream takes
  them, so the guest's state is the same with any sink or none (`test_audio`, `audio-run`).
  Register changes take effect at the next chunk; a new rate starts the run's timing again
  at that chunk's time, which keeps every frame's time an exact integer function of the
  start, the rate and the clock's rate.

Not tested: a host of big-endian byte order (the digest's definition and the fixed value are
there for one; the AArch64 cross build ran `audio`, `audio-run`, `video`, `backends` and
`record`, little-endian); a WAV file past 4 GiB (the rule is the rate change's, which is
tested); two-hart cycle-clock machines with the device (kept off, "After B2").

Open, for later stages or the owner: a per-machine `--audio MACHINE/SINK` on boards of
several machines (none has sound yet); whether a replay should compare the audio digest
itself (the log has no place for it; `uam-run` prints the line in both runs; B6 left it to
the owner, 23.18);
`--video` and the presenter stay held (B3, in part).

**B5** (2026-12-22, ABI 79; commits `a57ba78` the script's text shared, `5aa7169` the input
stream class, `41f71fc` the scripted input file, `5c66eb3` the 8042's glue, `26932a1` the
test board's 8042 and kbdtest, `3f35565` `uam-run --input`, `91fa123`, `e2cbca5`, `dc2f897`
and `ca1ba11` the tests, and this section's commit).

What landed: `uam/input.h`, a sixth backend class `UAM_BACKEND_INPUT` (`uam_input`,
`uam_input_ops` with `fd`, `poll` and `restored` ops, `uam_input_new`, `uam_brick_input`).
An event is `{device, kind, code, value}` (`uam_input_event`), of four kinds: a key
(`UAM_INPUT_KEY`, the code a `uam_key`, value 1 pressed or 0 released), a pointer button,
relative motion along X, Y (down positive) or the wheel, and an absolute axis. Keys are in
ember's own numbering (letters, digits, the main block, modifiers, locks, F1 to F12, the
navigation block, the keypad: 105 keys, `UAM_KEY_COUNT` 106) with names
(`uam_key_name`, `uam_key_from_name`: `a`, `enter`, `left-shift`, `f1`, `kp-7`, ...); what a
key becomes is the frontend's. The fixed encoding: 8 bytes an event (device, kind, code
little-endian 16, value little-endian 32 two's complement; `uam_input_encode`, `_decode`,
`UAM_INPUT_EVENT_SIZE`), host-independent; an entry is whole events entered with
`uam_stream_input`, a partial or unknown event refused before any gate, so the recorder and
the replayer take an input stream as a chardev's bytes, unchanged (decision 7: under a
recorder live events enter by its `UAM_TIMER_ORDER_INPUT` timer one tick after the poll). The
frontend (`uam_input_set_frontend` in a device's seal op: how many events it takes now and
the taking) gets whole events; what it has no room for waits in the stream's queue
(`UAM_INPUT_QUEUE`, 256 events) until `uam_input_accept_input`. The queue and a source's
place are the taking machine's state (`backend/NAME`, as a chardev's ring: only when there is
any). `uam_input_hold` as a chardev's; a live source is a program's (`uam_input_new` with its
ops, `uam_input_push` from its poll, `uam_input_room`, `uam_host_add_input`: the host loop
polls input streams as it polls netdevs); the library has none (decision 10).

The scripted input file (`src/host/input_script.c`; `uam_input_script_open`, `_create` from
text, `_watch` the console its `expect` steps read, `_left`): a console script's grammar,
escapes and pattern matcher (`src/host/script_text.c`, moved out of the chardev backends and
shared); steps `expect TEXT`, `wait TIME`, `at TIME` (ticks, or N with ns, us, ms or s by the
clock's rate, rounded up, saturating), `down`/`up`/`press KEY...`, `type TEXT` (a US layout,
left-shift around shifted characters), `button N down|up`, `click N...`, `move DX DY`,
`wheel D`, `axis N VALUE`, `device N`; event lines in a row are one entry; a refusal names
the file, the line and what is wrong. Its digest (of its steps) names it in a recorder's log
(decision 8), and a replay with another script is refused.

The 8042's glue (`uam_i8042_take_input`, `devices/i8042.c`): device 0's keys become set-2
scan codes as the keyboard sends them (the extended keys with E0, print screen and pause
their sequences), translated to set 1 by the controller's existing path under configuration
bit 6; buttons and X/Y motion become the mouse's 3-byte movement reports while it reports
(sign and overflow bits, Y up positive, a report's motion clamped to -256..255); the wheel,
axes and other devices are left. The test board's 8042 (`rv32-test -o kbd=1`, data at
0x10030000, status/command at 0x10030004, its interrupts not wired) takes `/input`;
`tests/firmware/kbdtest.c` prints every byte it reads. `uam-run --input FILE` opens
`/input`, holds it until the run starts, refuses a board on which no device took it, and
names the script to a recorder; `--help` names it beside `--uart-input`. Tests:
`tests/unit/test_input.c` (`input`), `tests/runner/input-run.sh` (`input-run`), and two
configurations of test_record's loop with a live input stream.

Figures: `test_input` 830 checks in 0.02 s (the 8042 runs on both
backends included); test_record's loop of 100 rounds with the two input configurations 1.3
s, 800 rounds clean three times. recbench (best of seven, one core, three runs): recording
21.1 to 21.3 ns an entry over plain, replaying 6.4 to 6.6 ns, under the 30 ns bar (the gate's
path is a chardev's; an input entry adds the whole-event check). The fuzz rate against
`3cb9d5c` 1.009, 1.006 and 1.000 (no fall). The identity gate (`base` and `code` against
`3cb9d5c`) identical: 276 and 176 files; nothing opens an input stream by default and the
8042 without one saves and runs as before. `meson test` 665 and the one expected failure;
the record, audio, video and input tests 20 times over four rounds (140 each), the threaded
and determinism tester tests 20 times over two rounds (140 each), the world suite ten times
(80): no failure (one round's `input-run` failure was the test script edited while the round
ran, and the round was run again). `test_input`, `input-run` and `record` clean under the
address and undefined-behaviour sanitizers and the thread sanitizer; the AArch64 cross build
ran `input`, `input-run`, `record`, `record-run`, `audio`, `audio-run`, `video` and
`backends`. The skills tests: 176.

Decisions, local, with the reason:

- **No timer order class for the script.** The script's wait is an ordinary timer of the
  taking machine (order 0), armed at a time the guest's run decides, and a snapshot keeps
  its rank, so it fires at the same place in its tick in a recorded run, a replay and a run
  cut by snapshots; a class of its own would change `clock.h` for no repeatability gained.
  An `expect` enters inside the guest's console write, as a console script's does.
- **The 8042 takes an event only with room for its longest sequence** (8 bytes, pause): no
  byte of a key is ever lost to a full queue; the rest waits in the stream, so a guest that
  reads slowly gets every key in order. Keys arriving while the keyboard does not scan or its
  interface is off are dropped, as `uam_i8042_key` drops them (the device's own rule, not the
  stream's).
- **The 8042 saves its button state only when it took a stream**: a controller without one
  saves what it saved before, so the default bricks are byte-identical (the identity gate).
- **A script begins when its stream is taken and not held, or when released**; `uam-run`
  holds it until after the power-on reset and any `--load-snapshot`, as the console. A
  restore without a recorder puts it at the snapshot's place and arms its wait again (at the
  due time, or now if that has passed).
- **Device 0 is the 8042's**; mouse buttons 0 to 2 (left, right, middle). A board with
  several input devices numbers them its own way.
- **`--input` is one stream, `/input`, the world's**, as `--audio`: on a board of several
  machines the board's code decides which device takes it, and the script's `expect` steps
  watch the console of the machine that took it (or the runner's console).

Departures, and why:

- **A begun script's place is saved from its first step to its last** (`midway`), where a
  console script's is saved only once it has entered something: the input script's wait is a
  timer of the machine from the start, and a snapshot refuses an armed timer its owner does
  not save; saving the place whenever the script has steps left makes every cut exact (the
  test cuts at 1000 to 20100 ticks, before and after each step). A snapshot taken mid-script
  restores only into the same script, as a console script's.
- **The live test source is in the tests only** (`test_input`'s and `test_record`'s), the
  library offering the API to push events (decision 10); 23.9's "a host window's" live
  source is a program outside the library, not written in step 10.
- **The input file's `type` knows one keyboard layout** (US), as a scripted line of bytes
  knows none: another layout is written with `press` and key names.

`uam-run --input` with `--threads` end to end is tested since clean-up stage 8
(`world-threads`: `pair-test -o a/kbd=1`, its digests and snapshot in the middle of the script
and at the end those of the turn runner). Not tested: a host of big-endian byte order (the
encoding is defined byte by byte and fixed in the test); the 8042's mouse wheel (no wheel
extension modelled: the stream's wheel motion is left).

Open, for later stages or the owner: a per-machine `--input MACHINE/FILE`; a board with an
input controller wired to interrupts (the test board polls); input devices beyond the 8042
(a USB HID or a matrix keypad is a board's, by the same frontend).

**B6** (2026-12-22, no ABI change; commits `37f4c24` section 7's fit rule, `d228c56`
`docs/record.md`, `906178c` the skills, and this section's commit).

What landed: `docs/record.md`, the guide to recording, replaying and the media streams (every
command in it run, its output a real run's), linked from the README, `docs/architecture.md`,
`docs/world.md` and `docs/threads.md`; the README's `--input` line no longer says it runs on
`--threads`. Section 7's table: the pacer refuses nothing, the live backend's "unless a
recorder is placed" gone, rows for the recorder and the replayer; 5.8's pacer row likewise
(decision 11). No code refused pacing (23.9), so no code changed. The skills:
ember-dev-build's `references/record-replay.md` (a session recorded and replayed, what a
replay takes, a replay cut into a snapshot, `--input` and `--audio` on a board), its PC
template's 8042 taking `/input`, `run.sh`'s comments; ember-fuzz's "Reaching the handler"
(keys by `--input`, a session replayed to a snapshot and fuzzed from it); ember-fuzz-triage's
"A crash from a recorded session". The skills tests: 13 more, 189 in all. This
section: 23.1's status, 23.8 to 23.13 as landed, 23.17 and 23.18 gathered.

Found while checking the guide against the code, and left as they are (23.18): a pc hook's
step-past note kept in the state digest and `--record` after a snapshot that holds places
(both fixed after B6, below); a replay cut before the first entry refused; a `--break` in a
replay reported as 133; hit counts of `--on` and `--log-pc` in the digest; `--backtrace` and
`--guard-returns` refused by a replay the recording did not have them in (they add state:
documented, not a defect); a live console taken by `uam-run`'s fuzz runs.

**After B6: a pc hook's note** (2026-12-22, no ABI or format change). A hart that a pc hook
stopped (`--break`, `--snapshot-at`, the monitor's `break`) keeps `hook_fired` with that pc
and icount in its `exec` record; the run loop's step 4 skips the hooks at that (pc, icount),
so the hart, continued or resumed from a snapshot taken there, steps past them instead of
firing them again. Nothing cleared the note once the hart had moved on, so it stayed in the
snapshot and its digest: a run cut at a hook ended with another digest than the uncut run
(rv32-ref selftest: `2fe62bc5575f6a81` uncut, `ebfb8f44a4c7d3fd` cut), and a replay so cut
disagreed. Now `save_exec` writes the note only while it is live, the hart at that pc and
icount (the very test step 4 makes), and writes none (false, 0, 0) otherwise: what a restore
of either does is the same, so no run's instructions change, and nothing is cleared in the
run loop (no cost there). A snapshot taken at the stop still holds the note and resumes past
the hook. What changes: a snapshot taken after some pc hook ran, the hart gone on since,
holds none in its place of the stale pc and icount, and its digest is the run's without the
hook (also for hooks that only return, so `test_cut`'s hooks and mixed runs are now held to
the whole run's digest as well); the identity gates' rows place no hooks and are unchanged.
Tests: `test_snapshot` (a hook stop continued, and resumed from its snapshot on another
machine with the hook, one hart and two, interpreter and JIT: the uncut digest, the stopping
arrival not fired again), `test_cut` (digests of the hook cuts), `hook-split-rv32-selftest`
and `hook-split-rv32-smptest` (`snapshot/hook-split-check.sh`: `--snapshot-at`, `--break`
and `--load-snapshot`, four harts on hart1), the monitor's break and cont, and
`record-run`'s replay cut at a `--break` and replayed on from its snapshot.
\n

**After B6: `--record` from a snapshot that holds places** (2026-12-22, no ABI or format
change). A snapshot taken during a recording or a replay holds each stream's place (records
`replay/NAME`); restored into a world whose recorder had not watched the stream yet, the
recorder passed the place over (it kept places only for streams it watched), and uam-run
places the recorder, restores `--load-snapshot`, then watches: the new log began at places
0 and its replay from that snapshot was refused (`the world stands at a place not in this
log`). The recorder now holds a place restored for a stream it does not watch
(`rec_held`: machine, stream name, place) and `uam_recorder_watch` takes it as the stream's
place, so the log begun starts at the restored places whichever order the restore, the
watching and the begin come in (a restore after begin was already the next log's start).
Only a world with a recorder placed and a snapshot holding places is touched. Tests:
`test_record` (the three orders from a mid-replay snapshot, each recorded and replayed from
the snapshot: agrees), `record-run` (a replay cut at a time bound saved, a recording begun
from that snapshot replayed from it).

**Turn cuts: a time limit pauses the running hart inside its turn** (2026-12-23, no ABI or
format change; the owner's decisions of the turn-cuts study: D1 pause inside the turn, D2
bounded runs of several harts on cycle clocks change result, D3 each hart's time where it
is shown, D4 B2's recorder workaround and the caveats dropped; commits `8c0135d` the rule
and its tests, `c8d1f81` the recorder's side and the monitor, this section's commit the
text, two tester worlds and the re-tests). "After B2" found several harts in rounds not
cut-insensitive at a time limit: the limit was part of the barrier, `min(round end, time
limit, next timer)`, so a cut ended every hart's turn, and on the threaded runner, whose
grants are time limits, such a machine's run depended on host timing. Option (b) is
landed.

- **The rule** (19.9 as now written). The barrier is `min(round end, next timer)`; the
  time limit is a pause, as the instruction limit already was. The barrier is tested
  first, so a limit on a round's end or a timer ends the turn there as before (reversed
  since: the limit is tested first, "The limit before the barrier" below). Else the
  running hart pauses (`UAM_STOP_TIME_LIMIT`; `slice_cpu`, `slice_left` and `round_ran` as
  they stand) where it would start an instruction at or past the limit (`first(limit)`
  folded into the turn's deadline: the monotone timeline makes `first(min(a, b))` the
  lesser of the two firsts), where its cost table's hold rule applies (`limit_rule`
  unchanged; on several harts it now returns the time limit at once), or where a waiting
  hart's catch-up to its barrier would pass the limit (it catches up to `first(limit)`,
  its cycles idle, and the run pauses with it still waiting). The next run goes on in that
  turn. Unchanged: the end-of-turns step, the idle at a round in which no hart ran (a
  limit inside its skip already stopped with the round over), the instruction limit,
  timers, the monotone timeline, the interpreter's and both JITs' code (the deadline is
  the run loop's). Gone: the end-of-turns stop for a held hart (`run_held`; a held hart
  now pauses the run at once, so nothing reaches it) and with it `harts_moved`.
- **Where the harts stand at such a pause:** those before the paused hart in the round at
  their barriers, the paused hart at the limit, those after it where their last turn ended,
  up to a round behind. The machine's time (`uam_clock_now`, what a world reads, publishes
  and grants against) is the timeline, the latest time a hart has shown it: the limit, or
  its first cycle past it at a clock slower than the root. A message or a cross wire's
  change to such a machine is a timer at or past that time, so it is a barrier to every
  hart, the later ones included, and fires once all stand there, as in the run not cut:
  nothing else was needed for worlds (option (b)'s "what a message to a hart behind it
  means" settles so). Where the round stands was already in the rounds record, so
  snapshots are unchanged in format; a snapshot at a pause holds the harts apart.
- **D3, each hart's time:** `-d` already printed each hart's `cycles=` (seen at a pause at
  60000 ticks: hart 1 at 57344); the monitor's `status`, on one machine and on a world,
  now adds ` cycles=N` to each hart's line on a machine of several harts on clocks of
  their own. The stop line is unchanged (a new line would be a diagnostic on by default).
- **What changes** (D2): every bounded run of several harts on cycle clocks whose limit
  falls inside a turn ends in another state (the later harts behind it), its digest and
  pause-point snapshots with it; boards without several harts on cycle clocks are
  untouched (`tools/identity.sh base` and `code` against `3cb9d5c`: identical, 276 and 176
  files). `test_cycles`' two checks of where harts stand after a time limit (8 checks over
  two backends and three quanta) follow the new rule, with comments saying it (moved to
  the rule's commit from the recorder's, so each commit passes).
- **Tests and what each catches** (each fails on `8d5f5b1`):
  `test_turn_cut cuts` (`turn-cut`): 6502 machines of one to four harts mixing a device's
  count and the time into shared RAM, on the instruction clock, unit cost, the cost table
  and 2/3 of the root, interpreter and JIT, run whole to 2000 ticks against cut once, in
  pieces and by a snapshot restored into a new world, with a hart that waits between
  interrupts and with rounds of 64 and of 8 (short mode: a stride of cuts plus every
  barrier and its neighbours; `--long` every cut); on `8d5f5b1` 72 of its 172 checks fail
  (every row of several harts on a cycle clock: 302 to 341 of 425 cuts differ on four
  harts, 21 of 21 piecewise runs, 6 to 12 with a waiting hart, 76 to 375 of 1173 at a
  quantum of 8). `test_turn_cut world` (`turn-cut-world`): the machine beside two of one
  hart (one asleep) in cross wires of 3 us, on the turn runner in one run and in seven,
  against the threaded runner on two and three workers, perturbation seeds 0 to 3 (40 in
  `--long`); 18 of 24 checks fail on `8d5f5b1`. The tester's `cycles` world: its RV32 of
  two harts now runs a guest that mixes both harts' stores into one word (`G_MIX`; the old
  guest folded only what timers wrote and could not tell interleavings apart); on
  `8d5f5b1` its random, fine and events routes differ at the first pause point.
  `test_record`: the host-stop case now cuts harts in rounds at the host-timed point like
  every other shape (the workaround cut them where the recording was cut), and the loop
  gains two harts on their cost tables, interpreter and JIT, cut once anywhere; 5 to 9
  checks of a run of 100 fail on `8d5f5b1`. `record-run`: two busy harts on unit-cost
  cycle clocks recorded, stopped by SIGINT and replayed (agrees on `8d5f5b1` too: a
  signal's stop is a request, already a pause), and four harts in rounds of 97 recorded
  from a pipe, replays cut at four times inside turns and replayed on from each snapshot
  (all four disagree on `8d5f5b1`, exit 133). `test_turn_cut --long` passes (220 checks
  of cuts in 93 s; 42 of worlds, 40 seeds to 200000 ticks, in 15 minutes).
- **The recorder** keeps log format 2's pending times (a timer is a barrier, so one due at
  the log's end decides whether a turn ended there or the run paused inside it; the
  comment says so now) and its waits flag (a deadlock stop and a time limit close at
  different ends). With either left out (a scratch build) `test_record` still passes three
  loops of 100: the cases they serve, a barrier and the end at one tick, are met by chance
  only; they are format, not workaround, and stay. `docs/record.md`'s caveat is gone; no
  skills reference carried one.
- **Re-tested.** The monitor at a pause inside a round (`rv32-ref -o cpus=2 -o clock=unit
  --quantum 97`, smptest): `run-for 5011` stops with hart 0 at 5011 and hart 1 at 4947
  (`status` shows both `cycles=`), `step 3` steps hart 0 on inside its turn, `snap save`
  there, `run-for 20000`, `snap load`, `run-for 20000` again: both at 25014 with the same
  harts, and the run's digest is the uncut `--max-ticks 25014` run's (`bbc957acaeb2f93c`;
  `8d5f5b1`'s uncut run gives another, D2). gdb has no time limit of its own (`monitor
  run-for` is refused under it, as before): its `stepi` and breakpoints are instruction
  pauses, which were already inside turns; `info threads` and `monitor status` show the
  harts apart, and a `stepi` on a hart whose turn has not come runs the round's earlier
  harts to their barriers first (the turn order). The forced turn (22.17) on a machine of
  several harts: the tester's new `held-harts` world, whose first machine is two 6502
  harts in rounds on their cost tables, is the machine made to move at 6515 of the
  reference's 9769 forced turns, on both runners, and passes (on `8d5f5b1` too). The
  stall count of 22.17: the new `takeback-harts` world shows it on the turn runner
  already, before and after the turn cuts (pinned at first; fixed since, 22.17). `--suite threads-long`: all
  fourteen worlds, `held-harts` among them, pass.
- **Hosts and sanitizers:** the AArch64 cross build ran `test_turn_cut` (both parts),
  `test_cycles`, `test_record`, `dtester check` and `dtester threaded 8` under user-mode
  emulation: all pass. The address and undefined-behaviour sanitizers and the thread
  sanitizer on `test_turn_cut`, `test_cycles`, `test_record 100`, `dtester check` and
  `dtester threaded 8`: nothing reported.
- **Speed** (quiet host, load about 1, pinned, medians of alternated fresh copies against
  `8d5f5b1`; ratio is time): four harts in rounds on the interpreter (`rv32-ref -o cpus=4
  -o clock=unit`) 1.007 in the 12-round table, then 1.004, 1.006 and 1.005 in three
  rounds of 16; every other row 0.991 to 1.008 (JIT rows of four harts on unit cost 0.997,
  1.000, 1.000, 1.001; OS workloads 0.993 to 1.008). No placement work was needed. Against
  `3cb9d5c`: the fuzz rate 1.003, 0.998, 0.998, 1.006, 1.009; OS timings 0.993 to 1.009.
  `xbench.sh --world`: every bar passes. `xbench.sh --threads`: every bar passes but the
  messages row (3.87 to 3.95 against its 4.0), which `8d5f5b1` misses alike in the same
  rounds (3.81, 3.86): the loaded-host reading of 22.17's item, not this change (worlds of
  one-hart machines run as before).

**Passive timers** (P2a, 2026-12-23, `740f89f`; the turn-cuts study's 3.2 to 3.4, 6.5,
6.6 and 7, decisions D5(a), D6(a), D7(a); D8 left as it is). A presenter must fire at a
fixed rate of virtual time without changing the guest's run; no timer on the scheduler's
list can (the barrier of rounds, the idle's skip and deadlock test, the stall count and
parking all read it).

- **The API** (`clock.h`): `uam_clock_arm_passive(clock, t, period)` fires `t` at every
  multiple of `period` root ticks, from the first at or past the machine's settled tick;
  the clock arms it a period on after each fire; `uam_clock_cancel_passive`. Departure
  from the study's prototype (`arm(t, when)`): the period is the core's, so the phase
  comes from virtual time and is never stored, and a restore needs nothing of the owner.
  Its own list in `uam_sched` (`passive`, sorted, ties in the order armed), which
  `uam_sched_next`, `uam_clock_next` and everything reading them never see: no barrier, no
  idle target, no wake, no stall round, no park, no JIT chain check; in no snapshot. Its
  callback must not change the guest; a build without `NDEBUG` aborts where one arms or
  cancels a guest's timer, or where a passive timer is armed or cancelled as a guest's (a
  write to guest memory is not caught: the scheduler cannot see it). The check walks the
  guest's timer list before and after each passive callback (its head, first tick and
  count), in builds without `NDEBUG` only.
- **Fire points** (rule 3): one hart and harts on the instruction clock fire at the top of
  the run loop, before the guest's timers and the stop checks, where a block ended at its
  tick + 1 (folded into the block's deadline), and once more as a run returns; the idle's
  skip fires those of the ticks it skips at their ticks; several harts in rounds on cycle
  clocks fire between turns, those before the floor F, before the guest's timers due at F,
  never at a pause. The rounds' turns meet no new test (in the run loop's cycle form the
  checks sit in the `!smp` branches; the instruction form has no rounds).
- **The content rule:** a fire at tick p shows tick p complete, so a run to T has frames up
  to T minus a period (at 60 Hz, 20 ms of virtual time gives 199 frames at ticks k x
  period, k = 1 to 199, not 200). **On several harts in rounds a frame is up to a quantum
  late** (the state at the first point between turns past its tick); a run of several
  harts that stops in its first round shows none (23.18).
- **The settled tick** (`uam_machine_settled`): the machine's time, or on several harts in
  rounds the run state's `fire_floor` (set between turns and after an idle's skip). It is
  in the rounds record (D7(a)): **snapshot format 6**, and **ABI 80** (`uam_sched` grows
  two pointers, `uam_run` a u64). After a restore the core re-arms every passive timer at
  its first tick at or past the restored settled tick.
- **What changes:** the digests of snapshots of several harts on cycle clocks, once (the
  record's new u64, the same with or without a passive timer): seven cut pins
  (`cut-rv32-smptest-unit`, `cut-mips-smptest-be-unit`, `cut-arm-smptest-thumb-be-unit`,
  `cut-x86-smp-unit`, `cut-ppc-smptest-unit`, `cut-rv32-mips-unit`, `cut-rv32-mips-div2`;
  with `fire_floor` not written the old pins come back). `tools/identity.sh code` against
  `3cb9d5c` identical (176 files); `base` differs in exactly 10 of 276 files, the state
  digest line of `rv32-smptest-unit`, `mips-smptest-be-unit`, `arm-smptest-thumb-be-unit`,
  `x86-smp-unit` and `ppc-smptest-unit`, interpreter and JIT. Nothing else of any run.
- **Speed** (quiet host, pinned, medians of alternated runs; ratio is time). No passive
  timer, against `7c53bb6` (12 rounds, the P2b tree): OS workloads 0.991 to 1.005, the
  rv32/ppc/x86 bench rows of one and four harts (unit cost among them) 0.995 to 1.002, four
  harts in rounds on the interpreter 0.987; against `3cb9d5c`: the fuzz rate (executions, not
  time) 1.001, 0.995, 1.001, 0.996, 1.004, OS timings 0.987 to 1.005. One passive timer at 60 Hz (a 6502 cut
  program at 1 MHz, 20 s of virtual time, 1199 fires, the callback empty) against none: 0.993
  to 1.002 on one to four harts, the instruction clock, unit cost and the cost table,
  interpreter and JIT; the row of one hart on unit cost on the JIT read 1.008 once and
  1.005, 0.997, 1.003 in three rounds after (its spread), the interpreter's 1.019 once,
  1.002 and 0.999 in two rounds of 16. With the stand-in presenter's own work (768 byte
  reads a frame) the JIT rows of 0.1 s read 1.04 to 1.05: the callback's cost, not the
  timer's.
- **Tests and what each catches:** `test_turn_cut passive` (`turn-cut-passive`, 352
  checks), a stand-in presenter that digests 768 bytes of guest RAM a frame: the guest's
  state the same with and without one at periods 167, 111 and 64, on the instruction clock,
  unit cost, the cost table and 2/3, one to three harts, busy and waiting, interpreter and
  JIT; one hart waiting with nothing armed deadlocks at the same tick with and without;
  frames and state equal across single cuts, pieces and snapshot restores, interpreter =
  JIT; a world of three machines (one parks) with a presenter each, turn runner against
  threads on two and three workers. With `fire_floor` not kept in the rounds record, 24
  checks fail (frames after a restore on two and three harts in rounds, 394 of 425
  restores); re-arming at the harts' floor instead, 24 still fail (8 to 34 of 425); with
  the presenter on the ordinary list as a host timer, 102 of 352 fail (state, deadlock,
  restores).

**The VGA presenter and `uam-run --video`** (P2b, 2026-12-23; 23.9, 23.10, B3's held part).

- **The brick** (`uam/dev/vga.h`, `devices/vga_present.c`): `uam_vga_presenter_create(m,
  name, vga, video, period)`, an observing instrument (type `vga-presenter`, in no brick
  list) that renders `uam_vga_render` into a 2048 x 2048 buffer on a passive timer of
  `period` root ticks and presents XRGB8888 to the stream, stamped with the timer's tick.
  It takes the stream (`uam_backend_take`): a second presenter on one stream is refused (on
  threads two would interleave in the host's order). A mode the renderer does not render
  is skipped (`uam_vga_presenter_skipped`). Refused: no machine, a device that is not a VGA
  of m, no stream or one taken, a period of 0. No ABI bump (functions only).
- **`uam-run --video SINK`** (`digest`, `file:PATH` one PPM a frame, `pipe:PATH` the
  stream's framing): opens `/video` before the board is built, so a board that places a
  presenter takes it; a board that places none is refused (`board '...' offers no video
  stream (no presenter of it takes /video)`); refused with fuzzing as `--audio` is; at the
  exit `uam-run: video: N frames, digest 0x...` only when asked. The test boards place one
  when asked: `x86_64-test` (its VGA, `-o vga-hz=N`, default 60), `rv32-test -o vga=1` (a
  VGA at I/O 0x10040000 and memory 0x10100000) and `pair-test -o M/vga=1`; the period is
  the root's rate over the frames a second, rounded.
- **Tests and what each catches:** `test_video`'s presenter part (356 checks in all): a
  hand-assembled RV32 pixel writer on a 160 x 100 chain-4 mode, one and two harts, the
  instruction clock and unit cost, interpreter and JIT, cut and restored at nine times
  (1 to 150013 ticks), and a world of two on the turn runner against threads in seven
  pieces: 199 frames, each frame's stamp and pixels, and the guest's state the same as a
  run without a presenter. With the presenter on an ordinary timer 18 checks fail (stamps,
  restores, state on two harts unit); without `fire_floor` saved, 2 (restores on two harts
  in rounds). `video-run` (`tests/runner/video-run.sh`, 14 checks): the digest line on
  both backends and on two harts in rounds, the state the same with `--video digest`,
  `file:` and none, 199 PPM files, the pipe's header and frame sizes, runs cut by a
  snapshot (99 + 100 frames), `pair-test` on the turn runner against `--threads=2`, the
  refusals. The identity rows carry no VGA, so guest-state equality is shown on these
  rows instead. The skills tests gain a `--video digest` check (190 in all).

**The limit before the barrier** (2026-12-23, no ABI or format change; the owner's choice
(a) of the pause-state study, which closes 22.17's "A message due at the tick a turn paused
at"; commits `2a84954` the cycle interpreter's placement, `7c4d263` the rule and its test,
`0ad931d` the tester, this section's commit the text). On a machine of several harts in
rounds on cycle clocks the state at a pause at T depended on whether a timer due at T was
armed before the run to T or after it: armed, the barrier (tested first) ended the turn at
T and the later harts caught up; not armed, the hart paused inside its turn and the later
harts stayed behind; the rounds' idle likewise counted a stall round and began a new round
at a timer on the limit, and stopped short of it otherwise. What runs after was the same;
the pause state, its snapshot and digest were two. A world meets it when a message due at
a bound is taken in after the run to it (threads), and so does any host code arming a timer
at the time a machine stands at.

- **The rule** (19.9 as now written): the limit is tested before the barrier. A hart that
  reaches `first(min(limit, barrier))` pauses when the limit is at or before the barrier
  (`run_loop.inc`), else its turn ends; a waiting hart's catch-up pauses when the limit is
  at or before its barrier (`run_smp`); a turn that stopped at the time limit does not
  advance `slice_cpu`, a barrier on the limit or not; the idle counts no stall round for a
  skip that ends at the limit, and a run whose idle reaches the limit stops there whether
  or not a timer is due at it (the next run goes on with the idle, P2-pre's rule, which
  reaches the timer with a skip of 0 and counts it: one count either way). One hart and
  the instruction clock are untouched (their code is the same objects' as before; only the
  cycle unit changed). No hart of a machine in rounds passes the limit, and the run pauses
  where the first one reaches it, whatever is due there. The recorder's closing record
  keeps its pending times (a timer before the log's end and not entered is still a
  barrier); its comment says one at the end decides nothing now.
- **Tests and what each catches:** `test_turn_cut armed` (`turn-cut-armed`, 432 checks):
  the 6502 machine of `test_turn_cut` with a timer of the delivery order class at T, armed
  before the run to T against after it, for every T in 1..100 (1..1500 in `--long`), on the
  instruction clock, unit cost, the cost table and 2/3, one to three harts, busy, hart 0
  waiting between interrupts or every hart waiting (only hart 0 woken: rounds that idle),
  rounds of 4096, 64 and 8, interpreter and JIT: the same stop and digest at T, and both run
  on 300 ticks as the run not cut. Before the rule 108 checks fail (8064 of 21600 pauses
  differ: every row of several harts on a cycle clock; one hart and the instruction clock
  clean); the study's probe (`T` to 400, run on to 700) reads 15568 of 43200 on both
  backends at `7768a8f` as in the study, 0 after. `takeback-harts` is back in the threaded
  modes and among `threads-long`'s worlds (fifteen), `DT_TURN_ONLY` gone; the study's replay
  sweep (`dtester replay takeback-harts`, seeds 0 to 3, routes whole, random and events, 2,
  3 and 4 workers, 1500 replays each) gives 0 of 54000 differing, against 292 of 54000 at
  `7768a8f` on the same host that day (150 in the study: rare and host-dependent, so the
  armed test is the evidence); every tester mode with the world named (check, threaded 8
  and 40, planted 16, draws 4 and 20, threaded 200 `--long`) passes.
- **What changes:** the state at pauses where a timer or a round's end falls exactly on the
  limit, on such machines only. No pinned value moved: the default suite (673 and one
  expected failure), `--suite world` ten times (80), `--suite cut` (109), `--suite
  threads-long` (15), `test_turn_cut --long` (1046 checks, the armed part's 324000 pauses
  among them, none failed, in 30 minutes), `test_record 1000` three times (99165 checks
  each), the skills tests (190), and four rounds each of the threaded and the recorder,
  media and cut tests at `--repeat 20` (160 and 360 runs a round, none failed).
  `tools/identity.sh
  code 3cb9d5c`: identical (176 files); `base 3cb9d5c`: the state digest line of the five
  `*-unit` SMP rows only, as at `7768a8f`, and the head recordings equal `7768a8f`'s on all
  138 runs (276 files). Not pinned, moved: `dtester ref takeback-harts` point 1 (235600000
  ps), digest `f2d521966126c4e7` to `76b75e9bc03874e2` (the idle's half), as the study
  found.
- **Speed** (quiet host, load below 1, pinned, medians of alternated fresh copies against
  `7768a8f`; ratio is time). The prototype's 2 % on four harts in rounds on the interpreter
  (`rv32-ref -o cpus=4 -o clock=unit`) was measured again (1.026, then 1.025 and 1.023) and
  placed: the rule shrinks the cycle unit's run loop and turn runner by about 0x1d0 bytes,
  which moved `uam_interp_block_cycles` and everything after it by 512 bytes; the same
  build with a dead pad in the cycle unit restoring that layout ran at 0.999. None of the
  rule's statements is on that row's per-block path. `2a84954` puts the cycle interpreter
  in the `UAM_HOT` group under a key after every other (`90_interp_cycles`; a first key of
  `80_interp_cycles` sorted before `80_mips` and moved MIPS's hot functions, and was not
  kept): the row is then 0.910 of `7768a8f` with the old rule and 0.911 with the new (eight
  runs a side; 0.916 in the twelve-run table), so the rule costs nothing there at a fixed
  placement (0.999 of the placement alone). Every other row of the table, twelve runs a
  side: one hart on the instruction clock and unit cost 1.002 and 1.003, four harts 1.001
  and 0.999 (rv32), 1.004 and 1.000 (ppc), 0.997 and 1.000 (x86); the instruction clock's
  interpreter 1.001. OS workloads: in the table 0.999 to 1.005 but `os-x86-h4` 1.014,
  `-kpti` 1.013 and `os-mips` 1.026; `ab9.py` against `7768a8f` 0.986 to 1.009 but `mips`
  1.013 (against `3cb9d5c` 0.983 to 1.011); again 24 runs a side of those rows against
  `7768a8f`: `os-mips` 1.003, `-h4` 0.996, `-h8p` 1.002, `os-x86-h4` 0.996, `-kpti` 0.996,
  `os-ppc-h4` 1.000. These rows move up to 1.5 % per file copy (19.15); the placement alone
  read 0.990 to 1.000 on them in the same run. Fuzz against `3cb9d5c` (execs/s, higher is
  faster): 1.004, 1.002, 1.004, 1.002, 1.001. `xbench.sh --world`: every bar passes;
  `xbench.sh --threads`: every bar passes, the messages row at 4.03 this time.
- **Sanitizers:** the address and undefined-behaviour sanitizers and the thread sanitizer
  on `test_turn_cut` (cuts, world, passive, armed), `test_cycles`, `test_record 100`,
  `dtester check` and `dtester threaded 8`: nothing reported.

**T1** (2026-12-23, ABI 81; commits `3c0cc78` the IR, the builder and the verifier,
`fa10ba3` the executors, `b2bb8f3` the brick and its refusals, `a480dee` the test, this
section's commit the text). 23.3 as landed, with the departures below.

- **What landed.** The offset in the `aux` of `UAM_OP_LD` and of a non-`X` `UAM_OP_ST`
  (`aux = offset + 1`, 0 today's rule; `uam_insn_offset`), counted from the instruction's
  start plus the `COST`s before the access in IR order and any stall an earlier access of
  the instruction returned. The builder's `uam_lift_bus` and `uam_bus_at`; the verifier's
  refusals (`uam_verify_ctx.bus`); `{at=N}` in the printer. `uam_isa.bus_timing`;
  `uam_hart_set_bus_timing` / `uam_hart_bus_timing` (before sealing), the builder's flag
  set at sealing beside `costs`, so the decision is taken when a block is translated.
  Sealing refuses the brick, naming the hart, on an ISA without schedules, on the
  instruction clock, on unit cost and on a machine of several harts. The interpreter's
  third form, `uam_interp_block_bus` (`interp_bus.c`), which the cycle run loop calls for a
  bus-timed hart. JIT form L on x86-64 and AArch64: `cst` (the instruction's static cost)
  and `boff` (the access's offset plus one) beside `cp`; `jit_cyc_disp` is the flush's
  displacement (`cp`, or at an offset the offset less `cst - cp`); after the bridge a
  `repend` path takes the stop register back by it, another leaves `cst` less the offset
  pending, or takes the register back where the offset is past `cst`. No ISA sets
  `bus_timing` yet (T3); not in a snapshot (a parameter, as the clock is; T2 adds the
  records).
- **Departures.** (1) `uam_bus_at` gives the *next* access its offset and that access takes
  it (`uam_imark`, `uam_imark_cont` and a new block drop one not taken): one at a time, so
  an access a lifter adds later never inherits one (the prototype kept it for every
  following access). `uam_stx` takes none. (2) The verifier's bound is the static cost plus
  the `COST`s that can run *after* the access up to the next `IMARK` (a computed one bounds
  nothing, one under a false constant guard runs never): 23.3 said "the dynamic costs that
  can run in it", but a cost before the access is already in what the offset counts from,
  and counting it again let an access fall past the instruction's end. (3) A store-
  conditional, `AMO` and `CAS` carry no offset (23.3 had them "only if a lifter needs it";
  none does): the verifier refuses an offset on `ST.X`. (4) The interpreter's offsets are a
  form of their own, not the cycle form: in the cycle form (an `aux` test at each access,
  out-of-line enter and leave so that the access stays inlined) four harts in rounds on
  the interpreter ran 1.051 of `7c33ae0`; as a third form outside the hot group, chosen by
  a test before the cycle form's call, 1.003 (the same choice as a selected function
  pointer compiled to an indirect call: 1.008). The hot group is laid out as at `7c33ae0`,
  every function at the same address and size. (5) An offset past the static cost (a cost
  after the access makes room) takes the stop register back on both paths rather than
  leaving a negative pending cost, which AArch64's immediates cannot hold (on x86-64 the
  wrapped unsigned cost happened to add the same through a sign-extended immediate).
- **Tests and what each catches** (`test_bus_offsets`, unit suite, 1642 checks; a toy ISA:
  rv32's hart with the test's own lifter of template instructions whose descriptor sets
  `bus_timing`, and a model of each access's time written in the test). Every probe access
  at the model's time and the hart's cycles the model's on both executors (the JIT native
  only), for three sets of templates (inline-capable accesses: the `repend` joins; physical
  ones: the bridge with nothing to join; mixed), with offsets and today's rule in one
  instruction, constant, guarded and computed costs before and after, stalls 0 and 3,
  blocks of one and of many instructions, ratios 1 and 2/3; interpreter = JIT on every
  case; a hart without the brick whose lifter calls `uam_bus_at` gets today's times; the
  instruction clock ignores a raw offset, a cycle hart without the brick refuses it at
  translation; the builder, printer and 15 verifier blocks; the seal refusals and the
  setter after sealing; snapshots at twelve points of a bus-timed run (in two = whole,
  restored on a fresh machine runs to the same end). Each part broken on purpose (x86-64,
  and the JIT parts on AArch64 too): the flush without the bias 59 checks fail (AArch64 59),
  `repend` by the pending cost 89 (89), nothing pending after an offset 54 (54), the JIT
  ignoring offsets 48 (48), no take-back past the static cost 0 on x86-64 (see (5)) and 48
  on AArch64; the interpreter dropping the stall 36, ignoring the offset 72, the run loop
  never choosing the bus form 48; the verifier counting costs before the access 1, allowing
  offsets in any block 5, counting a false-guarded cost 1; two harts not refused 2, unit
  cost not refused 2; the builder giving offsets on any block 205, keeping one for later
  accesses 49, an `IMARK` keeping one 1, `uam_stx` taking one 2; the flag never set at
  sealing 48. No mutation found fails the snapshot case alone (it guards the parameter's
  rule for T2's records).
- **Gates.** The default suite 674 and one expected failure; four rounds of the threaded
  group and of the recorder, media, cut and cycle group with `bus_offsets` at `--repeat 20`
  (160 runs each, none failed); `--suite world` ten times (80), `--suite cut` (109),
  `--suite threads-long` (15); `test_record 1000` (99165 checks); the skills tests (190).
  `tools/identity.sh code 3cb9d5c`: identical (176 files); `base 3cb9d5c`: the state digest
  line of the five `*-unit` SMP rows only (10 files), and the head recordings equal a
  `7c33ae0` build's on all 138 runs (276 files). AArch64 (cross build): `test_bus_offsets`
  1642, `test_jit` 1164, `test_jitdiff` 80170, `test_cycles` 87376 checks, none failed. The
  address and undefined-behaviour sanitizers on `test_bus_offsets`: nothing reported. Each
  commit builds.
- **Speed, the brick unplaced** (quiet host, load below 1, pinned, medians of alternated
  fresh copies against a `7c33ae0` build, twelve runs a side; ratio is time). One hart on
  the instruction clock and unit cost (rv32) 1.002 and 1.003; four harts 0.998 and 1.001
  (rv32), 1.008 and 0.998 (ppc), 0.993 and 0.993 (x86); four harts in rounds on the
  interpreter 1.001 (before it was a form of its own 1.051, see (4)). OS workloads in the
  table 0.981 to 1.010 (`os-ppc-h8` 1.010, `os-mips` 1.008); again 24 runs a side:
  `os-mips` 1.010, `-h4` 1.012, `-h8p` 1.003, `os-ppc` 0.990, `-h4` 1.007, `-h8` 1.000
  (`os-mips` read 0.977 and 1.021 in two earlier tables of the same build's code: these rows
  move up to 1.5 % per file copy, 19.15). `ab9.py` against `3cb9d5c`: 0.990 to 1.012 but
  `mips` 1.016. The hot group is byte-placed as at `7c33ae0` and the JIT's emitted code is
  identical (the code gate); what the OS rows run that changed is translation (a field set
  per op) and objects outside the group, shifted. Fuzz against `3cb9d5c` (execs/s, higher is
  faster): 0.993, 1.001, 0.998, 1.011, 0.999. `xbench.sh --world`: every bar passes;
  `xbench.sh --threads`: every bar but the eight-machine messages row (3.94 against 4.0,
  the known hover).
- **What an offset access costs** (`test_bus_offsets --bench`, x86-64, a loop of 4194304
  device accesses, best of five): the interpreter 23.02 ns an access without bus timing,
  25.05 at offsets (+2.03 ns: the bus form's two out-of-line calls); the JIT 16.23 and
  16.27 (+0.04 ns: the flush's displacement and the take-back are the same instructions
  with other immediates).
- **Not established:** that the OS rows above 1.005 are noise and not a fixed cost (no
  placement found that moves them; the code they run per block is the same bytes); the
  AArch64 speed (only run under emulation); a real ISA's schedule (T3).
- **For T2 to T6.** The bus form (`interp_bus.c`) is where the stepped and timer-firing
  work of the interpreter goes, leaving the cycle form alone; the JIT's `boff` is read only
  at bridges, so T2's due-timer check belongs in the bus-timed bridge path; `cst` and `cp`
  give the access's time at compile time as `start + dyn + (boff - 1)`. An `AMO`, `CAS` or
  `ST.X` carries no offset (the verifier refuses one on `ST.X`; an `AMO`'s `aux` is its
  sub-op): a schedule for an atomic needs a field elsewhere. The snapshot holds no bus state.

**T2** (2026-12-24, ABI 82; commits `f43698d` the due timers and the sample point, `583979c`
the `bus/HART` record, `b468a81` the test, this section's commit the text). 23.4's first,
second and last bullets as landed (the steal half of the record is T5's), with the
departures below.

- **What landed.** A bus-timed hart's device access (an I/O region, a ROMD in device mode,
  the unmapped device, any byte of an access that spans regions; not RAM or ROM) first fires
  the timers due by its time, in the scheduler's order. The interpreter's bus form tests
  `cycles >= icount_deadline || exit_request` before each `LD` and `ST` (the deadline the
  run loop holds; an exit request is how a timer armed since, inside the instruction,
  says so); the JITs' bus-timed bridges `jit_br_load_bus` and `jit_br_store_bus`, chosen
  at translation (`uam_jit.bus`), make the same test and then call the bridge every other
  hart calls. At or past it `uam_bus_due_at` (`bus_timing.c`) translates the address as
  the access will, looks the region up, and for a device brings the timeline to the
  access's time (`uam_cycle_moved`) and fires what is due (`uam_sched_run_due_noting`, the
  scheduler's own loop that notes each timer's deadline before its callback). The block
  stops at the instruction's end (its deadline was passed, or an exit asked) and the run
  loop comes round with the next timer's deadline. The sample point: `uam_isa.irq_sample`
  (read at sealing; 0 or none: at the end) and `uam_bus_hart` in `uam_exec` (`sample`, the
  stamp, the hold). `uam_cpu_irq_sink` stamps a rising line on a hart that samples early
  (one test of a field that is 0 elsewhere); the run loop's cycle form, for such a hart
  alone, fires the boundary's timers through the noting loop and asks `uam_bus_irq_held`
  before `irq_take`: a stamp later than the instruction's end less the sample point holds
  the interrupt for one instruction (`irq_take` not asked, an exit requested: the next
  block runs one instruction), and the spin pass is not taken while one is held. The
  record `bus/HART` (u8 what it holds: 1 a stamp, 2 a hold; u64 the stamp), written after
  the hart's exec record only while a stamp can still hold at the next boundary or a hold
  is pending; a restore clears every hart's first; a reset clears the hart's. Snapshot
  format 6 unchanged.
- **How each case is handled.** A callback raising the hart's interrupt: the sink requests
  an exit and stamps the rise with the timer's deadline; seen at the instruction's end, or
  one instruction later past the sample point. Arming or cancelling timers: the noting loop
  is the scheduler's (each pass takes the head again), so a timer a callback arms due by
  the access fires before it, one cancelled never fires; the arming kicks an exit as
  before. Stopping the run: `uam_machine_stop` requests an exit; the instruction completes
  (its later accesses made) and the run returns at its end. A message in a world: sent with
  the callback's time (the access's), one latency on, exact time keeping its grants since
  every access is at or before an instruction that began inside the grant. The run loop's
  deadline after: recomputed at the boundary, the block having stopped. The time limit:
  only timers due by the access's time fire, and an access is never past the limit (23.5);
  no fire past it at any cut. The recorder's and the replayer's timers are scheduler timers
  like any other: an entry due inside an instruction enters at its device access, in the
  recording and in the replay alike. Passive timers are on their own list, which the noting
  loop does not read: invisible. Snapshots stay between instructions; a stamp or a hold
  pending there is the record.
- **Departures.** (1) The stamp of a change made from a timer's callback is the first
  hart cycle at whose tick the timer was due (`uam_cycle_first` of its deadline), not
  `uam_device_now` in the sink: in a callback that is the time it fires at, the access's
  time or the boundary's, which is at or after the deadline (23.18's open question,
  answered). A change made in a device access is stamped with the access's time
  (`cpu->cycles`). (2) Only rising lines are stamped; a falling line is seen as it is at
  the boundary, and a hart that waits is never held (it samples all the time). A hold
  skips `irq_take` at that boundary for every line, so an interrupt that became takeable
  there for another reason (an enable that the last instruction set) waits the one
  instruction too; a model whose latency matters there keeps it in its ISA (23.4). (3) The
  run loop's cycle form tests `sample` on every cycle hart (two tests a pass, of a field
  that is 0 without the brick or without a sample point): 23.4 said none elsewhere; the
  instruction clock's form is untouched. (4) `AMO`, `CAS` and `ST.X` fire nothing (they
  take no offset, T1). (5) The JIT's bus bridges are in `bus_timing.c`, a unit of their own
  outside the hot group, calling the hot bridges: placed in `jit.c` they changed what gcc
  inlined into `jit_br_store` and moved the group; there it is laid out as at `8a9f6e9`,
  every function at the same address and size, and its code the same instructions.
- **Tests and what each catches** (`test_bus_offsets`, unit suite, 61209 checks, about one
  second; T1's toy ISA with a timer device of the test's: four timers armed by a write at
  its time plus a delay, a status read, callbacks that raise or lower the toy's line, arm,
  re-arm or cancel a timer, write RAM, stop the machine, send a link message; the toy's
  interrupts a line per bit of `x31`, taken between instructions, its `irq_sample` the
  test's). The timer read (23.1's probe shape, every delay 1 to 11): seen by a later read of
  the instruction and not by an earlier one, at the boundary after on a hart without the
  brick; one armed by the instruction's own write (the deadline never held, the exit
  request alone). Three timers due before one read fire there in the scheduler's order.
  RAM accesses fire nothing (at the device access after, or the boundary). A callback
  arming another due inside the instruction (fired at the later read) or past it (at the
  boundary), cancelling another (never fired, either hart). A stop from a callback: the
  instruction completes, the run returns at its end, and goes on from there. The sample
  point 0 to 3: a line raised by a timer at the boundary, by a timer fired at a read (its
  stamp the due time), by a write at every cycle of the instruction, held exactly when
  later than the end less the sample point, never with 0 or without the brick; a rise and
  a fall inside one instruction not taken; a late fall holding nothing; a hold before a
  spin and inside a spin the run loop skips; each write case cut after the instruction and
  restored on a fresh machine (a record exactly where the change is held); a reset
  dropping a hold. Cuts of a loop of two periodic timers (one raising the line, one
  writing RAM) with reads at offsets, ratios 1 and 2/3: at every tick by the time limit
  (never past it, no fire past it, the log the whole run's start) and at every instruction,
  run on and restored from a snapshot on a fresh machine (402 of them carrying a record),
  each the whole run's end and log; the same loop sampling at the end takes its interrupts
  elsewhere. A passive timer every 3 ticks: the run is the run without it. A world of two
  machines on exact time: each message sent from a callback arrives at the fire's time
  plus 50 ns (the access's on the bus-timed hart, the boundary's without). A recording of a
  live test stream entering the timer device: every entry entered at a device access (65
  to 80 a run), the replay agreeing, with the same accesses, fires and interrupts.
  Interpreter = JIT on every case; a machine holding nothing saves the bytes T1 saved (a
  digest of every snapshot of T1's snapshot case, pinned from an `8a9f6e9` build). Each
  part broken on purpose (failing checks on x86-64; the JIT-facing ones on AArch64 too,
  the same counts): no fire at a device access 22 (AArch64 22), the compare without the
  exit request in the interpreter 6, in the JIT bridges 3 (3), RAM firing too 9 (9), the
  JIT taking the plain bridges 42 (42), the interpreter's check removed 62, the stamp at
  the firing time rather than the due time 19, the boundary's fire not noting 16 (the
  noted time wrong) and 12 (not noting), a hold without the exit request 43 (43), never
  holding 16, holding at the end less the sample point too 19, holding past the one
  instruction 42 (42), no stamp from the sink 26, falls stamped 1, the sample point not
  read at sealing 26, no record saved 14 (14), a record always 2495, a restore dropping the
  hold 4 or the stamp 6, the spin pass ignoring a hold 1 (1), a reset keeping the hold 36.
  One mutation fails nothing: a hold for a hart that waits (the toy cannot wait; T3's ISAs
  can).
- **Gates.** The default suite 674 and one expected failure; four rounds of the threaded
  group (160 runs each) and of the recorder, media, cut and cycle group with `bus_offsets`
  (240 each) at `--repeat 20`, none failed; `--suite world` ten times (80), `--suite cut`
  (109), `--suite threads-long` (15); `test_record 1000` (99165 checks); the skills tests
  (190). `tools/identity.sh code 3cb9d5c`: identical (176 files); `base 3cb9d5c`: the state
  digest line of the five `*-unit` SMP rows only (10 files), and the head recordings equal
  an `8a9f6e9` build's on all 138 runs (276 files). The hot group at `8a9f6e9`'s addresses
  and sizes, its code the same instructions but for data displacements. AArch64 (cross
  build): `test_bus_offsets` 61209, `test_jit` 1164, `test_jitdiff` 80170, `test_cycles`
  87376 checks, none failed. The address and undefined-behaviour sanitizers on
  `test_bus_offsets`: nothing reported. Each commit builds.
- **Speed, the brick unplaced** (quiet host, load below 1, pinned, medians of alternated
  fresh copies against an `8a9f6e9` build, twelve runs a side; ratio is time). One hart on
  the instruction clock and unit cost (rv32) 1.004 and 0.997; four harts 0.998 and 0.998
  (rv32), 1.000 and 0.999 (ppc), 0.993 and 1.003 (x86); four harts in rounds on the
  interpreter 0.998. OS workloads 0.988 to 1.013 (`os-x86-h4` 1.012, `os-mips` 1.012,
  `-h4` 1.013); again 24 runs a side: `os-x86` 1.007, `-h4` 1.000, `-kpti` 0.988,
  `os-mips` 0.990, `-h4` 0.998, `-h8p` 0.999. `ab9.py` against `3cb9d5c`: 0.959 to 1.005
  (a first run 0.935 to 1.026 on a host settling). Fuzz against `3cb9d5c` (execs/s, higher
  is faster): 0.999, 0.997, 1.000, 0.997, 0.996. `xbench.sh --world`: every bar passes.
  `xbench.sh --threads`: every bar but four rows, which an `8a9f6e9` build misses the same
  way on this host the same hour (eight busy machines at 4096 4.34 against 4.47 for
  `8a9f6e9`, bar 4.5; at 1024 2.49 against 2.47, bar 2.5; the crossing event 155.9 against
  164.4 ns, bar 150; the messages row 2.89 against 2.86, bar 4.0, which hovered at 4.0 in
  earlier stages: the host's, not this stage's).
- **What a device access costs with due timers checked** (`test_bus_offsets --bench`,
  x86-64, pinned, best of seven, three runs; T1's loop of 4194304 device accesses, and
  23.14's of one device read every third instruction). Dense, the cycle clock 23.6 to 23.8 ns an access on the
  interpreter, bus-timed with due timers checked 26.0 to 26.2 (+2.29 to +2.49 ns; T1's
  offsets alone +2.0, so the check +0.3 to +0.5); with a timer firing every 997 cycles
  +2.28 to +2.46. The JIT 16.5 to 17.0 and 17.3 to 17.8 (+0.71 to +0.83; with the timer
  +0.59 to +1.01): the bus bridges' call in front of the bridge. The bar of 23.11 (3 ns)
  met on both. The device-heavy loop (23.14's risk, 7 % as prototyped): the interpreter
  +4.3 to +4.5 % (+2.57 to +2.72 ns an access), with the timer +4.1 to +5.1 % (+2.51 to
  +3.09 ns: past 3 ns in two runs of three, an access there carrying the bus form of the
  two instructions beside it); the JIT +2.6 to +3.6 %, with the timer +2.3 to +2.8 %. The
  compare-first form (the compare inline, the call only past it) is what landed; inlining
  the compare into the emitted code (the JIT's +0.7 ns) is not tried.
- **Not established:** a hold for a hart that waits (the toy has no wait; the rule
  is that it is never held); the threaded runner on a bus-timed machine (the brick's
  refusal of several harts stands; a world of one bus-timed machine on threads is not
  run); an `irq_sample` other than a constant (the hook takes the cpu, read once at
  sealing); the AArch64 speed (under emulation only).
- **For T3 to T6.** T3's schedules give `irq_sample` its real values (the
  6502's last cycle, the Z80's) and its probe images the timer read on a real ISA; an ISA
  whose own latency defers interrupts (the 6502's after CLI/SEI, PLP) still declines in
  `irq_take`, and with a hold the two add up only where both apply: T3 checks the
  documented cases. The stepped interpreter (T4) fires due timers per cycle and samples at
  its table's cycle: the noting loop and the stamp rule are its model. T5's steals join
  the record (`bus/HART` holds a u8 of what it holds: room for a steal bit and its fields
  after the stamp, the format staying the record's own). A hold skips `irq_take` for
  every line (departure 2); a model that needs one line held and another taken at one
  boundary needs the hold per line.

**T3** (2026-12-24, ABI 83; commits `99a3401` the schedules, the sample point and `irq_held`,
`399dba4` the cycle-stamping device and `6502-test`, `f2573f8` the test, this section's
commit the text). 23.3's dummy accesses and 23.4's sample point on the 6502, every model, with
the departures below.

- **What landed.** `isa/m6502/m6502_lift.c`: behind `uam_lift_bus` each access at its cycle
  (cycle 0 the opcode fetch), from the addressing-mode summaries of each model's
  documentation, in one function (`ea`) that gives the effective address, the data access's
  cycle and the dummy reads before it. NMOS (6502, 2A03): zp 2; zp,X and zp,Y 3 after a read
  of the base at 2; abs 3; abs,X and abs,Y a read at the base's page and the indexed low byte
  at 3, the data at 3 (no crossing) or 4 (crossing: the read at 3 guarded by it and placed
  before the crossing's `COST`); stores and read-modify-writes of those modes always make
  the read at 3 and their access at 4; (zp,X) the base read at 2, the pointer at 3 and 4, the
  data at 5; (zp),Y the pointer at 2 and 3, the read in the pointer's page at 4 (guarded for
  a read, always for a store or read-modify-write), the data at 4 or 5 (5 for stores and
  read-modify-writes); a read-modify-write's read at t, the unmodified byte written at t+1,
  the result at t+2. 65C02 (W65C02S, R65C02): the same data cycles and no indexed dummy
  reads (its extra cycles read instruction bytes, which are fetches); a read-modify-write's
  read at t, a second read at t+1, the write at t+2; abs,X read-modify-writes at 3 on the
  W65C02S in one page (6 cycles) and 4 across, at 4 on the R65C02 (7 cycles); (zp) the
  pointer at 2 and 3, the data at 4; JMP (abs) the pointer one cycle later than the NMOS (4
  and 5, across a page on the 65C02, within it on the NMOS); JMP (abs,X) at 4 and 5; BBR
  and BBS the zero page at 2; RMB, SMB, TRB and TSB as read-modify-writes; decimal ADC and
  SBC the extra cycle after the data. Every model: PHA, PHP, PHX, PHY push at 2; PLA, PLP,
  PLX, PLY pull at 3; JSR pushes at 3 and 4; RTS pulls at 3 and 4; RTI at 3, 4 and 5; BRK
  pushes at 2, 3, 4 and reads the vector at 5 and 6. NMOS undocumented opcodes by their
  modes (a NOP with an operand reads it, the combined read-modify-writes as read-modify-
  writes, SHA/SHX/SHY/TAS as indexed stores). Without the brick the lifter emits what it
  emitted (the dummies are not emitted, `uam_bus_at` is not called, JMP (abs) and BRK keep
  their one expression). `m6502_system.c`: `bus_timing`, `irq_sample` 2 (the poll in the
  cycle before the last: a line raised in the last cycle is held one instruction), and a new
  optional hook in `uam_isa`, `irq_held` (the ABI change), which the core calls when a hold
  begins (`uam_bus_irq_held`); the 6502's clears its CLI/PLP deferral (`defer_irq`) and its
  SEI/PLP poll of the old I (`poll_i0`). `tests/boards/stamp.c`: a generic cycle-stamping
  device (`test,stamp`: a read returns the low bits of its time, every access logged with
  time, offset, value and kind; a register drives an output line; saved and restored).
  `tests/boards/m6502_test.c`: `6502-test`, 6502-ref with a stamp device at 0x7F40 on IRQ 2
  and `-o bus=1` placing the brick (off by default; refused at sealing on the instruction
  clock or unit cost, as the brick is). `src/exec/interp.c`: the bus form's `bus_enter` and
  `bus_leave` inlined (the bus form is a unit of its own, `interp_bus.c`; the other forms'
  code is unchanged).
- **The sample point and the 6502's own latency.** The 6502 polls in the cycle before an
  instruction's last; after CLI and PLP (I cleared) the next instruction's poll still sees
  the old I, and SEI's and PLP's (I set) own poll sees the old I clear. A hold says the held
  instruction's poll is the one that saw the line: without the hook a hold after CLI added
  the deferral (two instructions late), and after SEI a hold followed by `poll_i0` took the
  interrupt after the instruction after SEI, with I set. With it the two add up only where
  both apply: a line raised before CLI's poll waits the deferral alone; one raised in the
  last cycle of an instruction before CLI is held, and the deferral spent at CLI's boundary
  is not added again; a line raised in the last cycle of the instruction before SEI is
  taken after SEI (SEI's poll sees the old I), with I set in the pushed P. Tested on every
  model, interpreter and JIT.
- **Departures.** (1) `irq_held`, a hook 23.4 did not name: 23.4 said a model whose latency
  depends on the instruction keeps it in its ISA, and T2's notes asked that the two add up
  only where both apply; without telling the ISA that a hold began it cannot know, and
  the hold alone delays CLI's case by two instructions and takes SEI's with I set. (2) The
  read of the stack in the cycle S moves (PLA, PLP, PLX, PLY, RTS, RTI at 2; JSR's at 2) is
  not lifted: it cost 4 % of a bus-timed hart's JIT time on the 6502 bench (2428 against
  2333 ms, three rounds, with it and without) and reaches a device only on a board with a
  device in page 1, where every push and pull goes too; it is in 23.18. (3) The 65C02's
  unused opcodes make no access (cost only, as they were lifted); the W65C02S's reads of
  some NOPs' operand address are not made. (4) The taken branch that crosses no page is not
  given its interrupt delay (one constant sample point per ISA; 23.18). (5) The interpreter's
  bus form changed (inlined calls) outside the lifter: as two calls `bus_enter` and
  `bus_leave` cost the bus-timed 6502 interpreter 9 % of its time; inlined, the interpreter
  bar of 23.11 that T3 reports (not a bar) went from 1.18 to 1.07, and a device access on
  `test_bus_offsets --bench` from +2.2 to +3.2 ns to +0.0 to +1.1 ns. Spec silent, done
  because they can address a device: the zp,X / zp,Y / (zp,X) base reads (the zero page can
  hold a device), the always-made read of indexed stores and read-modify-writes, BRK's
  vector reads at their cycles. Branch dummy fetches: none (fetches, 23.3).
- **Tests and what each catches** (`bus_probe_6502`, unit suite, `tests/unit/test_bus_probe_6502.c`,
  227159 checks, about 2.5 seconds; a one-hart machine on a cycle clock, five stamp devices
  in the zero page, the stack page, at 0x2000, at the end of that page and over the vectors,
  the general-purpose timer at 0x3000 on IRQ 1, the stamp at 0x2000's line on IRQ 2). The
  probes: 79 instructions, every addressing mode and class (reads, stores, read-modify-
  writes, NMOS undocumented, 65C02-only, stack, jumps, BRK, decimal, branches), each from a
  fresh machine on each of the four models, with the brick and without, interpreter and
  JIT, each access's device, offset, kind and cycle and the instruction's cycles against an
  expectation written by hand with its reasoning in the test (a crossed page's read reaching
  the device it addresses, a read-modify-write's three accesses at their cycles, the NMOS
  dummy write and the 65C02's dummy read, JMP (abs)'s page bug on the NMOS, BBR's outcome
  depending on the time the device returns); without the brick, every access but the dummy
  ones at the instruction's end and no dummy; the interpreter's log the JIT's, values
  included. The timer read: a timer armed by a store at its cycle (11), expiring 1 to 14
  cycles later, read by LDA, LDX, LDY at 15, 19, 23: each sees it iff at or after the
  expiry; without the brick at the boundaries. The sample point: a timer's line raised at
  every cycle of NOP, INC abs, LDA abs,X crossing, JSR, CLI, PLP and SEI, taken after the
  first instruction whose poll (end less 2) sees it, with CLI's and PLP's deferral and SEI's
  old I; lines raised by device writes (STA abs and abs,X in the last cycle: held; LSR abs's
  NMOS dummy write raising it before the last cycle: taken after it, the 65C02's write in the
  last: held; a store's last-cycle write before CLI and before SEI, and after CLI); WAI on the
  W65C02S never held (the handler's read at its cycle), woken with I set and not taken. Cuts:
  a loop of device read-modify-writes, crossings and indexed stores with a periodic timer
  interrupt, cut by the time limit at every tick 1 to 639 (no access and no hart past it),
  run on, and snapshotted there and restored on a fresh machine and run on: the whole run's
  registers, RAM and access log each time, every model, interpreter and JIT. The board:
  `6502-test` without `bus` and with `bus=0` places no brick, `bus=1` places it on every
  model, the instruction clock and unit cost refuse it at sealing, `bus=2` is refused.
- **Each rule broken on purpose** (failing checks of 227159, x86-64): the NMOS crossed
  read's page read removed 20, made unguarded 40; the indexed store and read-modify-write
  page read removed 56, placed after the crossing's `COST` 56; the zp,X base read removed
  48; the (zp,X) base read removed 20; base reads on the 65C02 too 44; indexed page reads on
  the 65C02 too 52; the 65C02 read-modify-write's second read removed 48; a read-modify-
  write's three accesses at one cycle 86; the NMOS write-back at the result's cycle 42;
  abs,X stores at 3 44; the W65C02S's abs,X read-modify-write as the R65C02's 26; (zp),Y
  stores at 4 16; the (zp),Y pointer a cycle early 8; the (zp,X) pointer a cycle early 8;
  the (zp,X) data at 4 24; zp,X data at 2 80; the 65C02's JMP (abs) as the NMOS's 8;
  JMP (abs,X)'s pointer a cycle early 4; BRK's vector a cycle early 8; PLA and PLP pulling at
  2 12; JSR pushing at 2 and 3 8; RTI pulling at 2 to 4 8; the stack read at S lifted for
  PLA 12; no offsets at all 551; the dummy reads on a hart without the brick too 112; the
  sample point 1 86, 0 134, 3 14; no `irq_held` 24; `irq_held` keeping the CLI/PLP deferral
  16, keeping SEI's old-I poll 8; the core not calling it 24; a waiting hart held 1 (and 0
  for the first of T2's two tests alone: the second releases a waiting hart); `6502-test`
  ignoring `bus=1` 7.
- **Gates.** The default suite 675 and one expected failure (T2's 674 and `bus_probe_6502`);
  the recorder, media, cut and cycle group with `bus_offsets` and `bus_probe_6502` at
  `--repeat 20` (260 runs), none failed; `--suite world` ten times (80), `--suite cut`
  (109), `--suite threads-long` (15); `test_record 1000` (99165 checks); the skills tests
  (190). `tools/identity.sh code 3cb9d5c`: identical (176 files); `base 3cb9d5c`: the state
  digest line of the five `*-unit` SMP rows only (10 files), as at T2. The hot group at
  `6a1e271`'s addresses and sizes (every function up to `uam_bus_irq_held`, which grew by
  the hook's call and lies outside it). AArch64 (cross build, under user-mode emulation):
  `test_bus_probe_6502` 227159, `test_bus_offsets` 61209, `test_jit` 1164, `test_jitdiff`
  80170, `test_cycles` 87376 checks, none failed; five of the mutations above there, the
  same counts (the crossed read unguarded 40, one cycle 86, no offsets 551, sample point 0
  134, no `irq_held` call 24). The address and undefined-behaviour sanitizers on
  `test_bus_probe_6502`: nothing reported. Each commit builds.
- **Speed.** The bar of 23.11 (quiet host, pinned, medians of seven interleaved runs;
  `6502-test` on the cycle clock, 6502-ref's bench at 16 rounds, 2.84 G instructions): the
  JIT bus-timed 2331 ms against 2271 ms without the brick, **1.026** (bar 1.05); the
  interpreter, 100 M instructions, 4448 against 4145 ms, 1.073 (reported, not a bar; 1.18
  before the inlining). IR ops lifted with the brick +3.9 % and code bytes +4.4 % with the
  stack reads (the variant measured; without them less). What the bus-timed JIT's time goes
  to (three rounds, the stack reads still lifted: 2428 ms against 2305): the stack reads
  95 ms, the zp,X base reads about 40, the rest the indexed and read-modify-write dummies
  and the offsets. `test_bus_offsets --bench` (best of seven, three runs, against a
  `6a1e271` build): the interpreter's bus form +0.0 to +1.1 ns a device access (`6a1e271`
  +2.2 to +3.3), the JIT's unchanged (+0.4 to +0.9 ns). The brick unplaced against
  `6a1e271` / `3cb9d5c` (ratio is time unless said): fuzz (execs/s, higher is faster)
  0.996, 1.003, 1.000, 0.992, 0.997; `ab9.py` OS rows `os-x86` 0.997, `-h4` 0.999, `-kpti`
  0.992, `os-ppc` 0.984, `-h4` 1.006, `-h8` 1.001, `os-mips` 0.963, `-h4` 0.983, `-h8p`
  0.992 (one run; rows swing 1.5 %); 6502-ref's bench on the cycle clock (JIT) 2277 to
  2284 ms against `6a1e271`'s 2302 to 2314.
- **Not established:** the cycles against silicon or against an independent table (T4's
  differential test); the wired-OR and NMI cases of a hold for one line and not another
  (23.18); the taken branch's delay (23.18); the 2A03's DMA steals (T5); a bus-timed
  6502 in a world on threads (refused with several harts; a world of one such machine not
  run); the AArch64 speed (emulated only).
- **For T4 to T6.** T4's bus-cycle table is to be written from the cycle-by-cycle
  appendix independently of `ea` and compared, access by access, against the lifter for
  every opcode, model and crossing: the probe table here is the hand-written subset, and
  `6502-test` with `bus=1` and the stamp device is the board for its images. The stepped
  interpreter samples at its table's cycle and can model the taken branch's delay, which
  the lifter cannot (23.18); `irq_held` is its contract too if it uses the core's hold.
  The stack reads not lifted (departure 2) are in the table and are the first difference
  T4 must accept or reopen. T5: the NMOS halts on read cycles, and the dummy reads are
  read cycles (a steal lands on them); the 2A03's DMA is a board's, `6502-test` has none.
  T6: the Z80's schedule follows this shape (`ea`-like placement, guarded dummies none,
  `irq_sample` its last T-state); the stamp device and the probe-test layout carry over;
  an ISA with its own interrupt latency (the Z80's EI) gives `irq_held` the same way.

**T4** (2026-12-24, no ABI change; commits `7d25e74` the stepped interpreter, `997f49f` a
restore's interrupt stamp, `447c8f5` the logging memory device, `8b8f0c7` the table and the
test, this section's commit the text). 23.6's stepped interpreter and differential test on
the 6502, every model, with the departures below.

- **What landed.** `src/include/uam/stepped.h` (core-private, test-only) and
  `src/exec/stepped.c` (its own unit, outside the hot group): `uam_hart_set_stepped(h,
  table, mode, diff, ctx)` places the stepped interpreter on one hart before sealing, with a
  bus-cycle table (`uam_bus_table`: `begin` keeps what it needs at an instruction's start,
  `plan` lists its cycles given the values read so far, each `INTERNAL`, `FETCH`, `READ` or
  `WRITE` with an address and a dummy mark, and `poll`, the last cycle whose line change
  the poll sees). The hart's blocks then run in a fourth form of the interpreter, built in
  `stepped.c` from `interp.c` (`UAM_INTERP_STEPPED`: the bus form with every access handed to
  the executor, a stop at every instruction after the first). Per instruction: the table's
  plan; each cycle walked (the hart's time there, the timers due fired through bus timing's
  noting loop, so a callback's line is stamped at its deadline, every device with a `sync`
  op synced); each IR access matched to the table's next data cycle by address and
  direction and made at that cycle; at the end the counts and the poll compared. Two modes:
  reference (the table decides: a read the IR lacks is made by the executor, the poll is the
  table's) and check (the IR decides, every access the IR's, the poll the model's sample
  point); in both every disagreement goes to the callback (table-only read, unmade write,
  IR-only access, offset, cycles, sample). Sealing refuses a placement on a hart without bus
  timing (so on every hart bus timing refuses) and a table of another ISA, naming the hart;
  every tool's `uam_world_require` (the fuzz harness, the monitor, the gdb stub) refuses a
  world with a stepped hart. `tests/unit/bus_table_6502.c`: the 6502 family's table, every
  opcode of the NMOS 6502, 2A03, W65C02S and R65C02, written from the MOS hardware manual's
  single-cycle summary, the W65C02S data sheet's opcode matrix and addressing-mode listing
  and the R65C02 sheet's matrix and differences, by a sub-agent that did not read the
  lifter; what the documents leave open is in its head (13 notes). `tests/boards/busram.c`
  (`test,busram`): a logging memory device (every access with its time, address, value,
  kind; a line driven by a write or by a timer of its own; a `sync` op that counts time
  going backwards). `tests/unit/test_bus_6502.c` (meson `bus_6502`, unit suite). `docs/uam-
  isa.md`: checking a schedule with a table.
- **Every table-against-schedule disagreement and how it was settled.** The table and the
  lifter were compared on every opcode and model from 8 states each (the first four fixed:
  every flag set with decimal, or every flag clear, each branch taken in two of them and not
  in the others, to its page and to the next; X = Y = 0xFF and operands that cross; a
  pointer at a page's end), and the line raised at every cycle of every instruction from
  two of them. Four disagreements, none fixed on either side:
  (1) **`stack-at-S`**: the table reads the stack at S in cycle 2 of PLA, PLP, PLX, PLY,
  RTS, RTI and JSR (the MOS summary's "S on the bus while it is incremented"); the lifter
  does not (T3's departure 2, 4 % of the bus-timed JIT's time; the documentation is clear,
  but the fix costs above this stage's 1.05 bar's margin, and only a device in page 1 sees
  it). Accepted by name. (2) **`branch-poll`**: a taken branch that crosses no page polls
  before its added cycle (the table's poll 0 of 3 cycles), the core's sample point is one
  constant (2): a line raised in the branch's cycle 1 is taken one instruction earlier on
  the core. `irq_sample`'s contract unchanged; the stepped interpreter's reference mode
  models it (its poll is the table's), the bus-timed executors do not; options in 23.18.
  Accepted by name. (3) **`bbr-reread`**: the table gives BBR and BBS a second read of the
  zero page in cycle 3 (from the R65C02 sheet's 5 cycles, head note 7); the lifter reads it
  once, at 2. No cycle-by-cycle listing of the mode was found: not established, accepted by
  name, in 23.18. (4) **`wai-stp`**: the table gives WAI and STP 3 cycles on the W65C02S
  (its opcode matrix), the cost table and `cycles_6502_manual.inc` 2. For the owner (23.18);
  accepted by name. Agreed, where T3 had flagged a doubt: the 65C02's unused opcodes make no
  access on either side (the sheets give bytes and cycles only; T3's reads are not
  established by either); branch dummy reads are fetches on both; the NMOS RMW write-back,
  the 65C02 second read, the indexed page reads, the zp,X/(zp,X) base reads, JMP (abs)'s
  page wrap, SHA/SHX/SHY/TAS's address on a crossing, the CMOS decimal cycle, and the
  W65C02S/R65C02 abs,X RMW timing agree access for access. Each accepted exception must still
  be seen as its kind of disagreement, or the test fails.
- **Departures.** (1) The dispatch: one test of a pointer at the end of `uam_hart` at the
  entry of the bus form (`interp_bus.c`, not hot): a bus-timed hart on the interpreter pays
  a load and a branch a block; no other form, and no JIT, reaches `stepped.c`
  (`uam_hart_set_jit` refuses the JIT for a stepped hart). 23.6 is silent on the way in.
  (2) Core-private: 23.6 says refused by `uam-run` and the fuzz harness; `uam-run` has no
  option for it at all, and every tool's `uam_world_require` refuses it. No ABI change (the
  interface and `uam_hart` are core-private). (3) The poll: 23.6 says the executor samples
  at the table's cycle. In the reference mode it does so by leaving the core's bus timing
  state as the core's hold rule reads it (a rise the table's poll saw: no stamp; one it did
  not: a stamp at the end, which the model's sample point holds), so `irq_take`,
  `irq_held` and the `bus/HART` record work unchanged and a snapshot between instructions
  restores on any executor; the executor saves nothing. (4) An IR access no cycle names is
  made where the walk stands, in both modes (not at its own offset in the check mode: time
  must not go back for the cycles still to walk). (5) A table that gives more cycles than
  the IR charged reports `CYCLES` and its extra cycles are not walked: the core's cost
  stands (a reference mode in which the table's count decides would need the run loop to
  take a cost from the executor; 23.18). (6) Steals: none (T5). (7) A restore fix beyond the
  spec (`997f49f`): a device whose record drives its line again stamped a rise on a
  bus-timed hart and replaced what `bus/HART` said, so a cut and restored run took an
  interrupt at another instruction than the whole run; the bus timing state is now put
  back from its record (or to none) after every record is read. Found by the cuts; T2's
  and T3's tests had no device that re-drives its line on restore. (8) The table reads the
  registers through the ISA's debugger view with the numbers found once:
  `uam_hart_reg_read` by name cost 1.6 us an instruction (most of a stepped instruction).
  (9) The test's code RAM is one whole 4 KiB page: a pre-existing defect (found here, fixed
  since in b28f324) hid a guest's writes to code in a region that does not hold its
  page's base. (10) The
  firmware run of 23.6 (the bench on the stepped interpreter) is `test_bus_6502 --image`,
  behind an argument, as the bench image needs the cross toolchain.
- **Tests and what each catches** (`bus_6502`, unit suite, 93928 checks, about 4 seconds;
  a hart on a cycle clock with two logging memory devices at 0x0000-0x0FFF and
  0x2000-0xFFFF around a code RAM at 0x1000, the low device's line on IRQ 1, the vector at
  0x1700; four executors: the bus-timed interpreter I, the JIT J, the stepped interpreter's
  reference mode R and check mode C). Every opcode, every model, 8 states (8192 runs): I = J
  = C in access log (cycle, address, kind, value), cycles, registers and memory; R = I but
  for the reads the accepted exceptions name (each found in R's log at its cycle); every
  disagreement reported accepted; every instruction retired; the NMOS write-back's value
  the byte read; every branch's three cycle counts (BRA's two), a crossing and not for
  abs,X, abs,Y, (zp),Y reads, decimal and not for the 65C02's ADC and SBC, seen. The sample
  point: from two states of every opcode and model, the line raised by the device's timer at
  each cycle 0 to n (10412 runs): the interrupt after the same instruction on I, J, C, and
  on R one instruction later exactly where the `branch-poll` difference is reported.
  Sequences (24 a run, 6 a model, seeded): random instructions of every model (no BRK, JSR,
  RTS, RTI, JMP, SEI, PLP, WAI and STP on the W65C02S, JAMs) with short forward branches, a loop, a
  periodic line and a handler that lowers it (13050 instructions, 550 interrupts on I): I =
  J = C in the whole log and the state digest; each device synced at least once a cycle
  stepped and never back in time; every disagreement accepted; cut by the time limit at
  three points each, run on, and snapshotted and restored on a fresh machine of the same
  executor and across (I on C, C on I, J on C, R on R; 432 cut runs): the whole run's end
  each time. Refusals: a mode that is none, a hart without bus timing, a table of another
  ISA, after sealing, the fuzz harness's and the monitor's needs (the reason names it), a
  bus-timed hart without the placement taking the JIT and a tool. `--long` (96 states, 64
  sequences a model): 98304 states, 82744 sample-point runs, 256 sequences (20 of them writing over their own code, judged as the rest), 4608 cut runs, 942288 checks, none failed, 37 seconds. `--image` on the 6502 bench (3 M instructions, 6502-test
  with bus=1): I, J, R and C end with the same state digest and cycles on the NMOS, the
  2A03, the W65C02S and the R65C02 (the 65C02 image); the only disagreements are 16396
  (NMOS) and 24588 (65C02) `stack-at-S` reads, which in R read RAM.
- **Each rule broken on purpose** (failing checks of 93928, x86-64, one at a time). The
  table: the NMOS zp RMW write-back removed 1572; the NMOS abs,X/Y read always reading the
  wrong page 198; (zp,X)'s pointer not wrapped in page 0 43; the NMOS (zp),Y store's page
  read removed 94; the NMOS zp,X base read removed 1849; the NMOS JMP (abs) across the page
  30; the R65C02's abs,X RMW given the W65C02S's timing 107; no CMOS decimal cycle 420; the
  taken branch's poll at n - 2 1; PLA/PLP pulling S + 2 898; RTS a cycle short 96; BRK's
  vector two bytes low 198; the R65C02 given WAI and STP 28; the CMOS zp RMW writing back
  (the NMOS rule) 3012; SHA/SHX/SHY keeping the address on a crossing 115; the 65C02 NOP 44
  a cycle short 42; the CMOS (zp) store a cycle late 142. The stepped interpreter: no due
  timers fired in a walked cycle 3; the poll normalised the wrong way 36; no table-only
  reads in the reference mode 1342; no device sync 48; the offset compared off by one 15456;
  the poll never compared 1; the counts never compared 1; a read matching a write cycle 264;
  cycle 2 walked a cycle late 15956. The lifter: the NMOS zp,X base read removed 2555;
  abs,X/Y reads at 4 1057; the NMOS indexed read's page read unguarded 519; the (zp,X)
  pointer a cycle early 8641; the (zp),Y store a cycle early 1519; the NMOS write-back of
  the result 887; the CMOS second read removed 3677; the W65C02S's abs,X RMW as the
  R65C02's 81; the NMOS JMP (abs) across the page 30; no crossing cycle on a taken branch
  318; SHA/SHX/SHY keeping the address 115; zp a cycle late 1162. Every mutation is caught.
  Three were not on the first try and the test was extended for them: the instruction that
  no longer translated (every executor faulted alike: now each must retire), JMP (abs)'s
  page wrap (no state had a pointer at a page's end: now two fixed states do), the NMOS
  write-back value (the table gives no values: now checked from the log); and two removed
  rules made the accepted exception disappear silently (each must now be seen).
- **Gates.** The default suite 676 and one expected failure (T3's 675 and `bus_6502`); the
  recorder, media, cut and cycle group with `bus_offsets`, `bus_probe_6502` and `bus_6502` at
  `--repeat 20` (280 runs), none failed; `--suite world` ten times (80), `--suite cut` (109),
  `--suite threads-long` (15); `test_record 1000` (99165 checks); the skills tests (190).
  `tools/identity.sh code 3cb9d5c`: identical (176 files); `base 3cb9d5c`: the state digest
  line of the five `*-unit` SMP rows only (10 files), as at T2 and T3, and all 138 runs
  identical to `ccd3c5c`'s runners. The hot group at `ccd3c5c`'s addresses and sizes (every
  function of `hot.h`'s sections; the only symbols that moved are four non-hot statics
  after it). AArch64 (cross build, under user-mode emulation): `test_bus_6502` 93928,
  `test_bus_probe_6502` 227159, `test_bus_offsets` 61209, `test_jit` 1164, `test_jitdiff`
  80170 checks, none failed; no mutation run there. The address and undefined-behaviour
  sanitizers on `test_bus_6502` (default mode, and `--image` for 300 k instructions):
  nothing reported. Each commit builds.
- **Speed.** The bar of 23.11 (quiet host, pinned, medians of seven interleaved runs; `6502-test`
  on the cycle clock, 6502-ref's bench at 16 rounds, the JIT): bus-timed 2338 and 2346 ms
  against 2269 and 2276 without the brick, **1.031** twice (bar 1.05; `ccd3c5c`'s runner the
  same hour 2318 against 2257, 1.027): the JIT does not reach the new code, the 0.4 % is the
  layout's. The bus-timed interpreter (100 M instructions, where the dispatch test is):
  4327 ms against `ccd3c5c`'s 4349, 0.995. The stepped interpreter: **198 ns an instruction**
  in the reference mode and 200 in the check mode on the 6502 bench (10 M instructions,
  6502-test; the bus-timed interpreter 43 ns there, so 4.6 times; the study's estimate 76
  to 205 ns, 1.7 to 4.7 times); 370 ns on the test's rig, where the bus-timed interpreter
  takes 100 (every access is a device's). Before the table read registers by number it was
  1.8 us. Nothing placed, against `ccd3c5c` / `3cb9d5c` (ratio is time unless said): fuzz
  (execs/s, higher is faster) 0.999, 0.998; `ab9.py` OS rows `os-x86` 0.994, `-h4` 1.009,
  `-kpti` 0.999, `os-ppc` 0.988, `-h4` 1.000, `-h8` 1.008, `os-mips` 1.005, `-h4` 0.986,
  `-h8p` 0.997 (one run; rows swing 1.5 %).
- **Not established:** the cycles against silicon (both transcriptions are of documents);
  the four accepted exceptions' truth on the parts (WAI/STP's count, BBR/BBS's second read);
  the NMOS undocumented opcodes' bus behaviour beyond their modes (the table's assumption);
  a 2A03 difference (none in either: its DMA is T5's); the stepped interpreter with a stall
  (`step_leave` moves the rest of the instruction by a stall an access returns; no test
  device stalls: T5); a stepped hart in a world of several machines or on threads (bus
  timing refuses several harts; a world of one such machine not run); the AArch64 speed
  (emulated only).
- **For T5 and T6.** T5 (declared stalls in the limit rule, steals): a steal belongs in
  the walk (`walk()` in `stepped.c`), which knows each cycle's kind from the plan: the NMOS
  halts on read cycles, which the plan marks (`READ`, dummy or not), so a steal can land on
  the first read cycle at or after its time and move the rest; the stall path
  (`step_leave`) is in place and untested; the time limit with the stepped interpreter is
  exact (one instruction a block run). A stall/steal case in `test_bus_6502` needs a busram
  option that stalls. T6 (the Z80): the plan's `poll < n` must widen (the Z80 samples INT at
  the last T-state: `poll == n`, seen at this boundary) or the table must say why not; the
  cycle kinds need I/O (IN, OUT, the block I/O instructions address the port space, not
  memory: a kind or a space for `step_enter`'s match, and a logging I/O device beside
  busram); M1's refresh cycle is a fetch-like non-access; 32 cycles a plan hold the Z80's
  longest instruction (23 T-states), and LDIR/CPIR are one plan an iteration. The test's
  shape carries over (four executors, accepted exceptions by name and each required,
  mutations per mode family and model); the Z80's EI latency is `irq_held`'s, as T3 said.

**T5** (2026-12-24, ABI 84; commits `18dbf48` steals and declared stalls in the core, `4a4ab21`
the DMA-like test device, `cd0f8f3` the stall and steal cases, this section's commit the text).
23.4's stalls in the limit rule and steals, on every executor and the stepped interpreter,
with the departures below.

- **What existed.** `uam_device_stall` (a device's stall cycles added to the accessing
  hart's time; on a bus-timed hart at the access's time, so the later accesses and the end
  moved, T1 and T2) and the stepped interpreter's stall path (`step_leave`, T4, untested).
  The time limit's rule (22.17) knew only the cost table: a stall could carry a hart past a
  limit or a world's grant. No steals.
- **What landed.** `uam_device_max_stall(dev, cycles)` (device.h, before sealing): the most
  one access to the device adds to the hart that makes it, its stall and the steals it arms
  from its access or its timers' callbacks; the sum of the machine's declarations (`allow`,
  saturating) is added by the limit rule (`group_cost`, `block_worst`, run.c) for each
  access of an instruction. `uam_hart_steal(h, when, cycles)` and `uam_hart_steal_pending`
  (hart.h): cycles taken from a hart from a root tick on, up to 8 pending, sorted by time.
  The ISA declares the kinds of cycle a steal halts on (`steal_halts`, isa.h:
  `UAM_STEAL_READ`, `_WRITE`, `_OTHER`; none: every cycle); the 6502's is read and other on
  the NMOS, 2A03 and R65C02, every cycle on the W65C02S (`rdy_writes`, new in its config).
  How each hart takes one:
  - **Bus-timed, at an access** (`uam_bus_due_at`'s loop, `steal_at_access`): a steal due
    before the access lands at its own cycle where the model halts on cycles that are no
    access (moved past any stall or steal the instruction already took there, `land_at`),
    else at the access if its kind halts, else it waits for the next access; the cycles move
    the access and everything after it. Taken steals and stalls are noted per instruction
    (`land`, with a stall mark) for the sample point: the poll is late by what landed after
    it (`uam_bus_poll_late`).
  - **Bus-timed, after the last access**: at the instruction's end where `OTHER` halts (the
    run loop calls `uam_bus_steal_inside` after a block while one pends), else at the
    boundary.
  - **At the boundary** (the run loop's step 1b, `uam_bus_steal_boundary`): every hart
    without bus timing, and the rest of a bus-timed one's; the timers due in the cycles
    taken fire before the boundary's interrupts; a steal that would end past the limit
    stops the run before it (held, as the limit rule's hold).
  - **Waiting**: a steal due inside the instruction that began the wait is taken before it
    waits; one due later is cut to what is left of it where the wait's time catches up (none
    once over), wherever the wait is cut.
  The run loop lowers its deadline to the first pending steal's time, so a block stops at
  it; a bus-timed hart with a steal pending runs on the interpreter's bus form (no JIT, no
  spin pass) until it is taken; a JIT hart's dTLB is flushed when one is armed. The `bus/HART`
  record carries the pending steals (flag 4) and the landings of the last instruction its
  boundary has not read (flag 8), each only when there is one: a machine that holds nothing
  saves the bytes it saved (T2's pinned digest holds), format 6 unchanged. The record is now
  accepted for any hart of a cycle machine (a hart without bus timing holds steals). The
  stepped interpreter: `walk()` takes a steal at the table's data cycles (`READ`, `WRITE`,
  dummy or not) by the bus executor's rule, walks the stolen cycles as cycles (timers due
  fire, devices sync), and its poll counts what landed before it; a stall is added through
  `step_leave`; the reference mode's own table-only reads take no stall (the IR did not make
  them, so the core's time is the IR's). `uam_stepped_diff.moved`, the stall at the time of a
  difference. The threaded runner honours a hold on every cycle-clock hart, not only on one
  with a cost table (a steal at a boundary holds on a unit-cost hart too).
  `tests/boards/busram.c`: a stall option (`test_busram_set_stall`, which declares it), a
  DMA option (a write to its register steals the value's cycles, capped, from the next
  cycle: `test_busram_set_dma`, declared) and a steal timer (`test_busram_dma_every`), the
  timer saved only when the option is set. `docs/uam-isa.md` (stalls and steals, for an ISA
  writer); `docs/architecture.md`'s device and hart rows.
- **Departures.** (1) The allowance is added for every memory access of an instruction on
  every cost-table hart, not only the accesses a block cannot prove reach RAM or ROM (decision
  4): a block's accesses carry no proof of their region; the cost is an earlier stop at a
  limit on a machine that declares stalls, none on one that does not (23.18). (2) A steal
  after the last access on a model whose other cycles do not halt waits for the boundary
  (23.4: "at the instruction's end"): the same time on the hart, and the timers due in it
  fire before the interrupts of that boundary either way. (3) A steal inside a stall lands
  past the stall (a stalled cycle counts as no access; the stalled access ends it): 23.4 is
  silent; the conservative reading, shared by every executor (23.18). (4) A waiting hart:
  23.4 is silent; it takes what is left of a steal when it wakes, and a steal due inside the
  instruction that began the wait before it waits (found by the sequences: a timer fired at
  the end of a JAM armed one the interpreter left to the wake and the stepped interpreter
  took). (5) The stepped interpreter takes a steal only at a data cycle of the plan, by the
  bus executor's rule for one due before it, not at a plan's fetch or internal cycle: the
  executors are judged on the IR's accesses and the cycles a landing moves are the same; a
  table that names a fetch the IR does not is not a second landing place. (6) The reference
  mode's own reads take no stall (the IR's time stands, T4's rule). (7) The 65C02s' kinds
  are not established from a listing (23.18). (8) The threaded runner's hold, widened as
  above (not in the spec; without it a held boundary steal on a unit-cost hart would run on
  past the grant). (9) A pending steal diverts a bus-timed JIT hart to the interpreter (the
  JIT's bridges do not land steals): a cost only while one pends.
- **Tests and what each catches** (no new meson test: the cases are in `bus_offsets` and
  `bus_6502`). `test_bus_offsets` (277132 checks, the toy ISA; interpreter and JIT, bus
  timing and not): a steal from every cycle of an instruction against a model, for each
  halting kind (read only, read and other, any) and a hart without bus timing (the access
  moved and the end, interp = JIT); armed by a timer callback, by the instruction's own
  access, across a boundary; a steal and a stall cut at every tick by the time limit, run on
  and restored on a fresh machine (1181, 2213 and 1179 cuts, 631, 499 and 560 snapshots with
  a steal pending): the whole run each time, never past the limit; a steal armed before the
  run cut at every tick with nothing declared; passive timers unaffected; a waiting hart (a
  steal due inside the wait instruction, one cut by the wake); a world of two machines on
  exact time with steals, its barrier never passed; the recorder with steals, recorded and
  replayed alike (55 of 95 entries at a device access); T2's pinned digest of a machine that
  holds nothing. `test_bus_6502` (653445 checks, about 17 s, every model): every opcode and
  8 states with a stalling device and with a steal at each cycle k (12451 states), I = J = C
  in log, cycles and state, R = I but for the accepted exceptions; a steal on a read cycle
  and not a write (INC abs: on the NMOS, the 2A03 and the R65C02 a steal due at the dummy
  write or the write waits for the next instruction's first cycle; the W65C02S takes it at
  either) and on a dummy read (LDA abs,X crossing, every model); the sample point
  with a stall and a steal (3919 sweeps): the interrupt after the same instruction on I, J,
  C; 16 sequences with the DMA and the steal timer (I = J = C, every disagreement
  accepted), cut at three points each and restored on a fresh machine across executors (how
  many cuts held a steal pending is counted on the toy, not here). `--long`: 49549 stall and steal states,
  128 DMA sequences, 1901632 checks, none failed.
- **Each rule broken on purpose** (failing checks in `test_bus_offsets` / `test_bus_6502`,
  x86-64, one at a time): the limit rule without the allowance 6 / 117; blind to pending
  steals 1 / 0; a boundary steal never held at the limit 7 / 0; the ISA's kinds ignored 5 /
  16; no landing before the access 2 / 3366; pending steals not saved 3402 / 12; no wake
  conversion 16 / 6; a wait cut not converted where its time catches up 6 / 6; a wait's own
  steals left to the wake 2 / 0; steals after the last access left to the boundary 0 / 128;
  the run loop not taking them at the block's end 0 / 128; the JIT not diverted 0 / 6;
  landings ignored by the poll 0 / 1269; stalls not noted as landings 0 / 1269; blocks not
  stopped at a steal's time 601 / 22532; the stepped walk taking no steal 0 / 68120; the
  stepped steal attributed to the access's cycle 0 / 2138; the reference reads taking their
  stall 0 / 31. Not caught: a stall span taken for a steal span (departure 3: every
  executor shares `land_at`, and no model pins it), and the threaded runner's widened hold
  (caught since clean-up stage 8, the tester's `steals`). Caught only after the tests grew:
  the wait instruction's own steals (a toy wait with a cost), the pending steals in the limit
  rule (a steal armed before the run, cut at every tick), the ISA's kinds (a toy model
  read-only).
- **Gates.** The default suite 676 and one expected failure; the recorder, media, cut and
  cycle group with `bus_offsets`, `bus_probe_6502`, `bus_6502`, `jit` and `jitdiff` at
  `--repeat 20` (280), the threaded group at `--repeat 20` (160), `--suite world` ten times
  (80), `--suite cut` (109), `--suite threads-long` (15), none failed; `test_record 1000`
  (99165 checks); the skills tests (190). `tools/identity.sh code 3cb9d5c`: identical (176
  files); `base 3cb9d5c`: the state digest line of the five `*-unit` SMP rows only (10
  files), as at T2 to T4. The hot group at `cff60b2`'s addresses and sizes (38 symbols).
  AArch64 (cross build, user-mode emulation): `test_bus_offsets` 277132, `test_bus_6502`
  653445, `test_bus_probe_6502` 227159, `test_jit` 1164, `test_jitdiff` 80170 checks, none
  failed; no mutation run there. The address and undefined-behaviour sanitizers on
  `test_bus_offsets`, `test_bus_6502` and `test_bus_probe_6502`: nothing reported. Each
  commit builds.
- **Speed.** The bar (quiet host, pinned, medians of seven interleaved runs; `6502-test` on
  the cycle clock, 6502-ref's bench at 16 rounds, the JIT): bus-timed 2708 and 2703 ms
  against 2642 and 2633, **1.025** and **1.027** (bar 1.05; T4 1.031). The device access
  cost (`test_bus_offsets --bench`, best of 7): interpreter +1.0 to +2.3 ns, JIT +0.4 to
  +0.9 ns, `cff60b2`'s +1.1 to +1.8 and +0.4 to +0.8 the same hour (bar 3 ns). Nothing
  placed, against `cff60b2` / `3cb9d5c`: fuzz (execs/s) 0.999; `ab9.py` OS rows (time)
  `os-x86` 0.995, `-h4` 1.012, `-kpti` 1.011, `os-ppc` 1.014, `-h4` 0.997, `-h8` 0.999,
  `os-mips` 0.980, `-h4` 0.992, `-h8p` 0.995 (one run; rows swing 1.5 %).
- **Not established:** the 65C02s' halting kinds (23.18); any DMA's timing on silicon; a
  steal on several harts or on threads (argued); the JIT on a steal itself (diverted); the
  AArch64 speed.
- **For T6 and T7.** T6 (the Z80): its `steal_halts` is every kind (23.4: the bus is
  granted at the end of a machine cycle, any access), but a grant at a machine cycle's end
  is not a cycle of an access: where BUSREQ lands within an M-cycle, and whether a WAIT
  (a stall, `uam_device_stall`, at the access's T-state) and a bus request inside one
  instruction meet as `land_at` has them (a steal inside a stall lands after it), is the
  schedule's to say; the stepped interpreter's walk lands a steal at data cycles only, so a
  Z80 table whose cycles are T-states needs the landing at an M-cycle's last T-state (a
  plan mark, or a kind) and the I/O kind T4 noted; the cases of `test_bus_6502` part 4 carry
  over (a stalling and a stealing device, the sample point with both, sequences with a DMA
  timer). T7: docs/clock.md's bus-timing chapter (stalls declared, steals, which hart takes
  them where, the blanket allowance), and the skills' device guide (`uam_device_max_stall`
  for a device that stalls, `uam_hart_steal` for a DMA).

**T6** (2026-12-24, no ABI change; commits `0f3cd4b` the stepped interpreter's I/O and refresh
kinds and continuations, `14404c4` the Z80's schedule, `41d43e9` and `1c62fbf` `z80-test`,
`b0ba5f1` the table and the test, this section's commit the text). No public type or call
changed (the descriptor's `irq_held` and `steal_halts` were there; `stepped.h` is
core-private), so no ABI version; snapshot format 6 unchanged. 23.7's Z80 row: the schedule on both
models, its bus-cycle table and `test_bus_z80`, with the departures below.

- **What landed.** `isa/z80/z80_lift.c`: behind `uam_lift_bus` every memory and I/O access
  at its T-state from the instruction's start, given in one function (`schedule`) for every
  page (main, CB, ED, DD, FD, DD CB, FD CB) and taken by the access helpers in the IR's
  order. The placement rule, stated there once: a memory read or write in its machine
  cycle's T3 (offset 2 in the cycle), an input or output in the T3 after the automatic wait
  state TW (offset 3), the extra T-states of a longer machine cycle (INC (HL)'s 4-T-state
  read, LDI's 5-T-state write, the (IX+d) forms' 5 internal T-states) after T3; opcode
  fetches, operand reads and refreshes are no accesses. A block instruction is one
  iteration (its repeat's 5 T-states a dynamic cost after the last access). Under the brick
  EX (SP),HL/IX/IY writes the high byte (SP+1) before the low (SP), as the processor does;
  without it the one 16-bit store as before. `isa/z80/z80_system.c`: `bus_timing`;
  `irq_sample` 2; `irq_held` clears EI's latency (`ei_shadow`); `steal_halts` every kind.
  `include/uam/isa/z80.h` describes them. The stepped interpreter (`stepped.h`,
  `stepped.c`): kinds `REFRESH` (no access), `IO_READ` and `IO_WRITE` (an I/O space's
  access at its bus address, matched by address as `READ` and `WRITE`, a read or a write
  for a steal); a continuation (`UAM_IMARK_CONT`: the instruction after EI, an ignored
  prefix) is stepped as an instruction of its own, its own plan and cycles, its end
  deciding no poll, and the hart's pc is the continuation's when the table's `begin` reads
  it (only the stepped form of the interpreter changes). `tests/boards/z80_test.c`:
  `z80-test`, z80-ref with its RAM cut short of the top page and a cycle-stamping device
  (`stamp`) and a logging memory device (`busram`) in that page and in the I/O space (the
  memory stamp's line to /INT, the I/O one's to /NMI), `-o bus=1` placing the brick (off by
  default). `tests/unit/bus_table_z80.c` (written by its own agent from the Z80 CPU user
  manual without reading the lifter, its twelve open points in its head) and
  `tests/unit/test_bus_z80.c` (meson test `bus_z80`). `docs/uam-isa.md`: the new kinds, the
  continuation rule, the Z80's sample point, its schedule as a second worked example.
- **The sample point** (T4's note). The Z80 samples /INT (and /NMI) at the rising edge of an
  instruction's last T-state: a change in that T-state is seen an instruction later, one in
  any earlier T-state at this end. In the core's rule (`stamp + sample > end` holds) that is
  `irq_sample` 2, and in a table's `poll`, `n - 2`: `poll < n` needs no widening, and T4's
  note ("`poll == n`") came from taking the sample's T-state for the poll's. Every
  instruction's poll is `n - 2` (EI, HALT, a lone prefix, a repeating iteration too).
- **EI's latency and the hold.** The core runs the instruction after EI as a continuation of
  EI's block, clearing EI's flag (`ei_shadow`) as it starts; a block that ends at EI (a pc
  hook on the next instruction, the instruction bound) leaves the flag for `irq_take` to
  spend at the next boundary. A hold at that boundary (a line raised in EI's last T-state)
  would leave the flag unspent, and the interrupt would come an instruction late; but the
  hold and EI's latency both put the interrupt after the one instruction after EI, so they
  must not add up there (they add up nowhere else: no other Z80 instruction delays one).
  `irq_held` clears the flag. Only a
  case that ends the block at EI shows it (the hand case's pc hook); NMI is not delayed by
  EI and needs nothing.
- **Steals and WAIT** (T5's note). The Z80 grants a bus request at the end of the machine
  cycle in which it is sampled, whatever the cycle does: `steal_halts` is every kind. The
  core cannot say "the end of a machine cycle": it lands a steal at its own T-state (`land_at`)
  where other cycles halt, so an access in the machine cycle in which the request arrives is
  made after the stolen T-states, where the processor makes it before (departure 3). With
  every access at its machine cycle's T3, a WAIT (a stall, at the access's T-state) ends the
  stalled machine cycle, and `land_at`'s rule for a steal inside a stall (after the stall's
  last T-state plus one) is the end of that machine cycle on the Z80: the two meet as the
  processor has them there. The stepped interpreter lands a steal at the plan's data cycles,
  which are the T3s: no plan mark is needed.
- **Departures.** (1) `irq_sample` 2 with `poll < n` kept, not `poll == n` (above). (2) The
  interrupt acknowledge's T-states are not modelled: `irq_take` pushes the pc and reads IM
  2's vector at the boundary, at the hart's time, and charges nothing (the cost table's rule
  before T6; the 6502's entry is the same): a board's device sees those accesses at the
  boundary, and the 11 to 19 T-states of the acknowledge and the call are not in the
  hart's time (23.18). (3) A steal lands at its own T-state, not at the end of its machine cycle
  (above): an access in the same machine cycle moves by the stolen T-states, and with a
  request in the last machine cycle a line change in the stolen T-states is seen by this
  instruction's poll, where the processor's is already past. The grant is up to a machine
  cycle early: the nearest the core expresses without the machine cycles' ends, shared by
  every executor; for the owner if a board needs the exact grant (23.18). (4) Continuations stepped as
  instructions: before, the stepped interpreter checked a continuation's accesses against
  the plan of the instruction it continued, which a table of instructions cannot give. (5)
  EX (SP),HL's two writes in the processor's order under the brick only (the hart without it
  keeps its one store: the identity gate). (6) No I/O device of its own: `busram` sits at
  `UAM_Z80_IO_BASE` as any region (its base is 32 bits); the table takes a board's port
  decode through its `ctx` (a `uint16_t` mask, NULL: 0xFFFF), as `uam_z80_set_io_decode`
  gives it to the core (`--image` on `z80-test`: 0x00FF). (7) `z80-test` keeps z80-ref's
  RAM below 0xE000, its devices in the page at 0xE000 and RAM (`ram-top`) in the last page:
  the devices first sat in the last page above the RAM, where z80-ref's start code puts the
  stack (0xFF00), and a page shared with a device is never in the JIT's data TLB (the bench
  ran 12 times slower; fixed in `1c62fbf`). (8) The test's default run is about 20 s, not a
  few: the Z80's 1792 opcodes on two models against the 6502's 256 on four; the sweeps (sample point, a steal at each
  T-state) run on every main and ED opcode, CB's (HL) forms, DD and FD where the prefix
  changes the instruction and an eighth of DD CB and FD CB; `--long` on all.
- **Every disagreement between the table and the schedule.** None: on the first run the
  stepped interpreter reported none of the six kinds on any opcode, state, sweep or
  sequence, and none since; no exception accepted. The disagreements met were the test's
  and the stepped interpreter's: the continuation's pc (the table read the pc of the
  instruction before; fixed in `stepped.c`), a latched /NMI left pending at the end of a
  short run on one executor and taken on another (the sweeps run 8 instructions), the
  register outcome read through names the ISA does not export (read from the register
  file). Both transcriptions read the same manual, so where it is silent they chose alike
  and nothing judged the choice (the table's open points, 23.18).
- **Tests and what each catches.** `test_bus_z80` (916640 checks, about 20 s alone, 22 s in
  the suite): probes of 45 instructions of each machine-cycle pattern against T-states
  derived by hand from the manual (the reasoning beside each), both models, I and J, with
  the brick and without (every access at the instruction's static end); EI's latency by
  hand (13 cases, IM 1 and 2, uncut, cut by the limit at 4 and 8, a pc hook ending the block
  at EI; every executor); every opcode of every page on both models from 7 states (flags all
  set or clear: conditions taken and not; BC and B at 1, 0 and not: block instructions
  ending, repeating, 65536; A equal to the byte CPIR reads; displacements 0, 7F, 80, FF, 01;
  the stack across a region's edge and wrapping) on I, J, R and C: I = J = C exactly in log
  (T-state, address, kind, value, memory and I/O), cycles, registers, interrupt state and
  code RAM, R = I, every disagreement accepted (40755 states, 16 opcodes checked to show
  both counts); the sample point at every T-state (/INT in IM 0, 1 and 2, /NMI on the main
  page, EI before six instructions in every mode: 122272 runs); 30 sequences of 200 to 600
  bytes with a periodic /INT in IM 0, 1 and 2, cut at three points and restored on a fresh
  machine of the same executor and another (seven pairs, 630 cut runs, the whole run's end
  each time; 495 interrupts); stalls (every access 1 T-state, and 2 with a steal inside), a
  steal of 2 or 3 at every T-state (every other off the main page), the sample point with
  both (12975 states, 2580 sweeps); by hand, LD A,(nn) twice with a steal of 3 at five
  T-states, with and without wait states; 6 sequences with the DMA and its timer, cut and
  restored; irq-entry-past pinned (23.18; fixed since in 74ba17b, the pin now a check of the
  hold); refusals (the stepped placement without the
  brick, bus timing on the instruction clock and on unit cost, a table of another ISA, the
  fuzz harness's needs, `z80-test` `bus=2`). `--long`: 12657291 checks, 418056 states,
  1367393 sample runs, 176 sequences, 3696 cut runs, 217352 stall and steal states, 48 DMA
  sequences, none failed (3 min 37 s). `--image` on the bench image (3 million
  instructions): the four executors' digests equal, no disagreement.
- **Each rule broken on purpose** (failing checks of 915933 in the default run, before the
  EI hand case was added; in brackets the disagreements the stepped interpreter reported,
  by kind):
  the table's memory read at T2 (its cycle's length kept) 404148 (offset 569964); its memory
  write at T2 395604 (offset 458436); its input a T-state short (no TW) 11706 (offset 7535,
  cycles 4980, sample 213); its output in TW 24927 (offset 9358); its poll at `n - 1` 17725
  (sample 9816). The lifter: CB's (HL) write a T-state early 7277 (offset 2507); BIT b,(HL)'s
  read late 2118 (736); DD CB's write early 82220 (28733); LDI's write late 5864 (3793);
  INI's input without TW 4852 (2556); IN r,(C) and OUT (C),r without the wait state 10127
  (3495); RETN's second read early 354713 (121562: every /NMI handler returns by it); (IX+d)
  read early 27731 (9609); the main page's (HL) access early 24732 (9639); PUSH's first write
  early 358563 (123559: every handler pushes); RET cc's reads as if its M1 were 4 6388
  (2128); IN A,(n) and OUT (n),A without TW 16877 (5764); EX (SP),HL writing the low byte
  first 3480 (unmade-write, IR-only and offset 1201 each); RRD's write early 2318 (776). The
  ISA: `irq_sample` 1 17725 (sample 9816), 3 19916 (sample 10621); `irq_held` not clearing
  EI's flag 0 at first, 8 of 916607 once the hand case of a block ended at EI was added (the
  pc hook; a hold after EI arises only there); `steal_halts` without `OTHER` 0, and the
  stepped interpreter's continuation polling as an instruction's end 0 (both 23.18: neither
  can be told apart on the Z80 by the core's rules). Found by running, not by mutation:
  irq-entry-past (23.18; `--long` only, then pinned by hand; fixed since in 74ba17b).
- **Gates.** The default suite 677 and one expected failure (`bus_z80` the new test; run before
  and after `1c62fbf`, the repeated groups below before it, which touches `z80-test` only); the
  recorder, media, cut and cycle group with `bus_offsets`, `bus_probe_6502`, `bus_6502`,
  `bus_z80`, `jit` and `jitdiff` at `--repeat 20` (300), the threaded group at `--repeat 20`
  (160), `--suite world` ten times (80), `--suite cut` (109), `--suite threads-long` (15),
  none failed; `test_record 1000` (99165 checks); `test_bus_6502 --long` (1901632 checks);
  the skills tests (190). `tools/identity.sh code 3cb9d5c`: identical (176 files); `base
  3cb9d5c`: the state digest line of the five `*-unit` SMP rows only (10 files), as at T2 to
  T5. The hot group at `1a4d14c`'s addresses and sizes (38 symbols). AArch64 (cross build,
  user-mode emulation): `test_bus_z80` 916640, `test_bus_6502` 653445, `test_bus_probe_6502`
  227159, `test_bus_offsets` 277132, `test_jit` 1164, `test_jitdiff` 80170 checks, none
  failed; no mutation or `--long` run there. The address and undefined-behaviour sanitizers on
  `test_bus_z80`: nothing reported (916640 checks). Each commit builds; `test_bus_6502` at
  `0f3cd4b` (the stepped interpreter's change alone) 653445 checks, none failed.
- **Speed.** The bar (quiet host, pinned, medians of seven interleaved runs, the JIT): `z80-test`
  on the cycle clock, z80-ref's bench at 8 rounds (1.1 billion instructions, about 1.8 s),
  bus-timed 1792 ms against 1791, **1.001** (bar 1.05); `6502-test`, 6502-ref's bench at 16
  rounds, 2332 against 2270, **1.027** (T5 1.025 and 1.027). The interpreter on the Z80
  bench (2 rounds, 274 million instructions): 70.7 ns an instruction without the brick, 77.5
  with it (1.10). The stepped interpreter: 313 to 316 ns an instruction on a generated
  sequence (`test_bus_z80 --bench`, the bus-timed interpreter 28.9 on it), 369 on the bench
  image's first 3 million (`--image`; the bus-timed interpreter 55, the JIT 1.8). Nothing
  placed, against `1a4d14c` / `3cb9d5c`: fuzz (execs/s) 0.9997, 0.9982, 1.0006 (three runs);
  `ab9.py` OS rows (time) `os-x86` 1.003, `-h4` 1.013, `-kpti` 0.995, `os-ppc` 0.994, `-h4`
  0.995, `-h8` 1.004, `os-mips` 0.974, `-h4` 0.989, `-h8p` 0.999 (one run; rows swing 1.5 %;
  `os-mips` faster, as at T5's 0.980). Nothing of T6 is on those paths (the stepped form,
  the Z80's lifter and test code), so no cause was looked for.
- **Not established:** the table's twelve open points (23.18); the acknowledge cycles; where
  a bus request lands inside a machine cycle on silicon; the CMOS part's differences in
  timing (the manual gives one table; both models share it); the AArch64 speed.
- **For T7.** docs/clock.md's bus-timing chapter has a second ISA: the Z80's T-states and
  machine cycles (the placement rule, `irq_sample` 2 read as the rising edge of the last
  T-state, EI's latency and `irq_held`), its steal departure, the stepped interpreter's
  continuations and I/O kinds; the skills' device guide can name `z80-test -o bus=1` as a
  worked board. irq-entry-past (23.18) bears on the limit rule's description (fixed
  since in 74ba17b; `docs/clock.md`'s limit rule and known limits say so).

**T7** (2026-12-24, no ABI change, no library code; commits: the docs, the skills, this
section). 23.13's row T7: `docs/clock.md`'s bus timing, the skills, this section made true.

- **What landed.** `docs/clock.md`: a chapter "Bus timing" (when a board needs it, placing
  it with the sealing refusals as printed, what changes for devices, the sample point and
  held interrupts, declared stalls and the blanket allowance, steals and who takes them
  where, snapshots, recording, fuzzing and tools, worlds and threads, the 6502 and the Z80,
  checking a schedule, what it costs, known limits), and its stale lines fixed (below).
  `docs/uam-isa.md` 6.2: the stalls-and-steals paragraph cut to what an ISA declares
  (`steal_halts`, the Z80's every kind, the machine-cycle grant not expressible, the
  interrupt's entry), the device side linked to `clock.md`, and "Adding bus timing to an
  ISA, in order" (six steps, from the descriptor to the bench). `docs/architecture.md`,
  `docs/world.md`, `docs/record.md`, `docs/threads.md`, `README.md`, `TODO.md` (the step
  line, "Left open by step 10b"). The skills: `ember-dev-build/references/bus-timing.md`
  (when, how to place it, a device that stalls, a device that steals through a hook the
  board gives, since a device file may not include `uam/hart.h`; a worked example with its
  cycles worked by hand), the example device `references/examples/soc_dma.c` (a block-copy
  DMA behind wait states: `uam_device_stall`, `uam_device_max_stall`, a steal), pointers
  from `SKILL.md` (its description: "or bus-timed", 1020 characters), `device-anatomy.md`,
  `board-skeleton.md` and the board template's time comment; `ember-fuzz`'s `harness.md`
  and `ember-fuzz-triage`'s `flags.md` say what bus timing changes for them. The skills
  tests' step 8: the 6502 scaffold on `skills/tests/fixture/bus/m6502_test_board.c` with the
  example device; the worked example's program to its hand-worked cycles (69 with one wait
  state on the interpreter and the JIT; 62 with the brick and 71 without when there is
  none, the engine read busy only without it), a snapshot after the start holding the
  pending steal (`bus/hart0`) restored on the JIT, `--max-ticks 80` stopping at cycle 58
  and the rest from its snapshot, the refusal on the instruction clock; and a check that
  `SKILL.md` links the page (7 checks; 190 before, 197 after).
- **Stale statements found and fixed.** `docs/clock.md`: "Not modelled: bus timing ... A
  device's access happens at the instruction's start plus its static cost"; "Limits: No bus
  timing, interrupt-entry cycles or stepped interpreter"; the time limit's "not foreseen: a
  device's stall" (declared stalls are foreseen since T5); "the 6502's dummy reads (their
  time is charged, the access is not made)" (so only without the brick); its API map without
  `uam_device_max_stall`, bus timing or steals. `docs/world.md`: "the only place a grant is
  passed" (irq-entry-past was another, until 74ba17b). `docs/architecture.md`: the source
  layout without `bus_timing.c` and `stepped.c`, the `hart.h`, `isa.h` and `ir.h` rows
  without bus timing. `TODO.md`: "10b ... has its first two stages ... and no ISA schedule
  yet". This document: section 12's "10b (bus timing) not started", 5.4's "Bus timing is
  step 10's" and its bricks' rows, 5.6's stall line, 7's fit rows, 19's pointers to step 10,
  23.1's "T7 not started"; 23.2 to 23.7 annotated where the stages departed (*As landed*).
- **Found untrue of the tree.** 23.5's "a trace of device accesses prints the access's time
  on a bus-timed hart": `--trace mmio` prints the pc and the instruction count only (run on
  `6502-test -o bus=1` and on the skills' board); 23.5 annotated, in 23.18 for the owner.
  Nothing in 23.19 T1 to T6 was found untrue where it was checked (the refusals and their
  messages, `6502-test`'s `bus=2` refusal, `z80-test`'s T-states of `IN A,(n)` and `LD
  A,(nn)` with the brick and without, a `--fuzz-replay` and a monitor script on a bus-timed
  6502).
- **23.18** rewritten as one list: decisions for the owner (thirteen of bus timing, seven
  of 10a), known limits, not established, test gaps.

---

## 24. Step 15: high-level emulation (HLE) beside low-level (LLE)

Asked for by the owner on 2026-12-26. Not started, not yet specified: this section is the
brief for the study stage that specifies it. No machine is its target.

### 24.1 What it is for

Ember does low-level emulation (LLE): every register a guest touches is answered by a
device, and the guest's own system software runs on top. That stays, and stays the
default. High-level emulation (HLE) is what this step adds beside it. Some machines are
too large to model that way to any purpose (a full operating
system over dozens of devices, where the program of interest only ever calls the system).
For those a board answers the *expectation* instead of the hardware, which is HLE: a
system call or a library call is served by host code (a *service*), and what the host can
do natively it does.

The two are not modes of ember but kinds of brick in one machine. A board may run the
processor and memory exactly and answer the operating system by HLE, or answer
one device by HLE and model the rest, brick by brick.

### 24.2 What exists

| Piece | State |
|---|---|
| Host code at a guest address | Done: board hooks, `--on` rules, continuation hooks |
| A service's state in a snapshot | Done: named state parts |
| The outside world (files, network, input, time) | Done: backends with recorded streams, the clock |
| Loading a program | Regions, images and hooks are enough; formats and import tables are the board's |

### 24.3 What is to be built

1. **The service brick.** An ISA hands its system-call instruction (and any other trap the
   board names) to a host handler instead of raising the exception into the guest. The
   handler declares what it may do, as helpers do today (touch memory, fault, switch
   thread, pass time), so the limit rule, the JITs and bus timing can foresee it. Small per
   ISA; one generic contract.
2. **The user-mode hart.** A hart profile with no privileged side: a flat address space,
   no translation walk, system registers refused. Overlaps step 12's host-mapped spaces,
   and can land before them on the ordinary data TLB.
3. **Thread contexts at run time.** A service creates, switches and destroys guest
   threads; today a hart is a fixed processor placed before sealing. Contexts are state
   (saved, restored, named in the tools, visible to gdb as threads), scheduled by the
   service on the harts the board placed. The one new concept of the step.
4. **The repeatability rule, enforced.** A service sees time only through the machine's
   clock and the world only through backends. Then snapshots, replay and fuzzing hold on an
   HLE board as on any other. A brick declares that it keeps the rule; the fit
   check refuses record, replay and fuzzing on a machine with one that does not, as it
   refuses live input today.
5. **The tools.** Traces of service calls (opt-in, like `--trace mmio`), the monitor and
   gdb showing thread contexts, a service's objects readable by name.
6. **A worked example and its tests.** A user-mode program on an ISA ember already has,
   on a test board with a handful of services (write, time, thread create and join, a
   lock), run on the interpreter and both JITs, cut at every limit, snapshotted, recorded
   and replayed, and fuzzed. In `tests/boards`, generic to no product.
7. **Docs and the skills.** When to choose which level, and what a service must not do.

Not in this step: a command-level graphics stream (the video class presents pixels; a
stream of drawing commands for a host graphics API is its own piece of work, the same
size at either level of emulation), and any one operating system's services, which belong
to that board's tree.

### 24.4 What it does not change

- A board of LLE bricks is byte-identical and pays nothing (the identity
  gates).
- The speed of a large machine still rests on steps 12 and 13 and the V profile. HLE
  removes the system software and most devices from what must be modelled, not the
  processors' work.

### 24.5 The trade-off, to be kept in the docs

An LLE run executes the real system software, so a fault found in it is a fault
of the firmware. A service is only as faithful as it was written: a crash on an
HLE board may be the service's. Fuzzing under HLE is therefore for
application code, not for the system software a service stands in for. Keeping the level
a choice per brick is what makes that acceptable.

### 24.6 For the study stage to settle

- The handler's contract: which effects it declares, and how a call that blocks (a wait,
  a sleep) yields the hart without the handler holding host state across a snapshot.
- Thread contexts against harts: how many contexts run at once, who schedules, and what
  the world's runners and the determinism tester see.
- Whether a service call costs time on a cycle clock, and who says how much.
- How a service's objects are named in the tools.
- Where the user-mode hart meets step 12, and which lands first.

---

## 25. Step 11: slots, I2C, SPI, the media base, recording at the link node

Section 5.1 says what hot-plug was meant to be (a slot, a plug between blocks, the topology
part of the snapshot, a person's plug in the input log); 5.7 left "a bus with children" and
6.2 the peripheral buses to this step; 6.3 storage media; 23.18 and `docs/record.md` the link
ports `--record` refuses. This section says what is written for step 11 of section 12, as
sections 21 to 23 do for steps 8 to 10. It was written on 2026-12-28 from the tree at
`6a2d6e7` (ABI 94, snapshot format 6, record log format 3) and a design study of it made by
reading; one probe was run (25.1). It replaces 5.1's paragraphs on hot-plug and 6.2's rows on
I2C and SPI wherever they differ (25.15). Its decisions (25.16) were taken by the owner on
2026-12-28. What is built is in 25.19.

Words used throughout: an **occupant** is a device that may sit in a slot; it is **parked**
while it does not; a **position** is a bus's named place for one target; a **target** is a
device a bus's controller talks to; a **medium** is a store a drive may hold; a **change** is
a plug, an unplug, or a medium put in or taken out; a **source** is anything a log records
from (a stream, a slot, a drive, a link node); a message's **arrival** is when the node read
it from its hub, its **delivery** when the port's frontend is offered it.

### 25.1 What step 11 covers, and what the study found

**In the step:** slots and hot-plug; an I2C bus brick; an SPI bus brick; a media base for
devices that keep sectors; the recording and replay of link ports on a hub outside the
process; record log format 4, which the first, the fourth and the fifth share. Each bus and
the base come with a generic test device; ember names no real part.

**Not in the step:**

- a device built, or a type loaded, after sealing (decision 1); a hart or a remote window in
  a slot; plugging a machine into a world;
- several controllers on one I2C bus, arbitration, a target stretching the clock, lines a
  guest drives bit by bit (decision 5; 25.17);
- hot-plug on PCI: `devices/pci.c` has no notion of a function being present;
- parts for the buses (a memory, a sensor, a clock), SD, USB, raw NAND (6.2, 6.3): a board's,
  or a later step's when one is asked for;
- the AHCI, NVMe and IDE controllers on the media base (decision 4);
- a machine of a world of several on a hub of another process (21.17), fuzzing over a hub;
- a fuzz input that plugs: a board publishes an input of its own (`uam_machine_add_input`)
  that calls the slot.

**What exists that the step stands on** (read in the code; line numbers of `6a2d6e7`):

| Piece | Where | What it gives or lacks |
|---|---|---|
| Sealing | `src/machine/seal.c`: `record` 669, `uam_world_seal` 1036, the brick list at 1168 | joins, bricks and stall declarations are refused once the world is closed; the brick list, the wires and the ports never change after it |
| Regions | `src/core/bus.c`: `uam_bus_region_enable` 1443, `uam_bus_seal_places` 1471 | any region is switched at run time; only MMIO regions can be removed (`uam_bus_unmap_mmio` 1485) |
| Snapshots | `src/machine/snapshot.c`: `same_list` 626, `compatible` 1567, `save_places` | an equal brick list and equal regions are required; the record `places` holds a region's enable bit where it differs from sealing, and is put back first |
| Ports | `src/machine/port.c`: `uam_port_carry_out` 187, `uam_machine_ports_drop` 208 | a join fills the needing end's reference; a reference can be cleared; an offering end takes one peer unless its type says `UAM_PORT_MANY` |
| The recorder | `src/machine/record.c`: `rec_fire` 384, `refused_port` 110, `uam_record_tool_write` 2068 | sources are streams only; an entry enters a tick after its poll in `UAM_TIMER_ORDER_INPUT`; tool writes are refused while recording |
| Link nodes | `src/core/link.c`: `delivery_fire` 210, `enqueue` 234, `uam_link_node_input` 587, `uam_link_node_save` 797 | messages wait in the node for their tick; the queue is saved whole |
| Idle rounds | `src/exec/run.c`: `stall_fired` 1040 | a timer that fires while every hart waits is counted, and the count is saved |
| Stores | `include/uam/blockdev.h`, `src/host/blockdev_file.c` | read-only, volatile (an overlay saved by the controller) or persistent, the last the default; no snapshot or log names the image |
| Storage devices | `devices/{ahci,nvme,ide,fdc}.c`, `devices/cfi_flash.c` | each writes attach, save and load by hand; every transfer completes inside the access or the DMA that asked for it |
| I2C, SPI | nothing in `include/`, `src/`, `devices/`, `boards/` | private examples with the target built into the controller, in the skills only |

**What the study found:**

- **A link delivery due at the tick of an input entry never fires.** `delivery_fire` steps
  behind any other timer due at its tick by arming itself again there; an entry's timer
  (`UAM_TIMER_ORDER_INPUT`, 3) sorts after a delivery's (`UAM_TIMER_ORDER_DELIVERY`, 2), so the
  delivery is ahead of it again. Probed on 2026-12-28 with a scratch program against the
  library: two calls of `uam_sched_run_due` fired 4096 timers each, no message was delivered,
  the input timer did not fire and the next deadline stayed where it was. Two link nodes of
  one machine with a delivery each at one tick do the same to each other. An ordinary timer
  at that tick is right (two fires, the message delivered). By reading, a machine of a world
  whose console is recorded can reach the first case today; no run of `uam-run` was made.
  Stage S0.
- **The flash device writes its host file itself.** `uam_cfi_flash_set_backing_file` opens it
  and `write_through` calls `pwrite`; it is no backend. The reference board and the skills'
  fixture note their machine unrestorable beside the call; the setter does not, the skills'
  board template does not, and nothing tells the recorder. S0 for the interim, S6b for good.
- **Which medium is in a floppy drive is state nobody saves.** `uam_fdc_insert` works at any
  time; the `changed` flag is saved, the medium is not, and the change is in no log. S6b.
- **`uam_machine_remove_device`** (the core's own unit tests' call) leaves joins already
  carried out that name the freed device, its declared stall and its access bits; a device
  later allocated at the same address would inherit the last two. S0. Slots do not use it.
- **Why a hub that keeps time cannot be recorded today:** the recorder sees the stream's bytes
  and not the message. The replay lacks the delivery timer's firing (one idle round fewer per
  message while the guest sleeps) and the message under way at a cut.

### 25.2 The model

- **Everything a run may ever hold is placed before sealing.** An occupant and a medium are
  built, named, joined and checked like any brick, then switched in and out. Nothing is
  allocated, freed, joined or listed at run time, as a parked hart already is not (5.1). So
  sealing checks the whole of it, a restore constructs nothing, the brick list a snapshot and
  a log compare is fixed, and every bound sealing computes (stalls, lookahead) holds.
- **A change is an event of the machine's virtual time.** It is made by a timer of the
  machine's root clock, between blocks, never inside a device access.
- **A change from outside the run is input.** It enters as a console's byte does under a
  recorder, one tick after the moment it was asked for, and is a log entry.
- **A bus is a brick with positions, and its transactions are calls.** Time belongs to the
  controller. A position is a port end, so it can be a slot's.
- **The media base is a library, not a brick:** a device embeds it, as it does a register
  table (17).
- **A link is recorded where messages come in,** at the node, with the tick each is due; the
  replay hands them to the same queue, so the same timer delivers them.
- **Formats.** The snapshot format stays 6: every new piece of state is a device's own record
  or an optional record written only when there is something to say. The record log goes to
  format 4 once, in S1, with room for everything the later stages write.
- **What is not placed costs nothing** and leaves every byte as it was (25.11).

### 25.3 Slots

A **slot** is a device brick with no registers. It is declared with its occupants, and owns
the edge between them and the board: the regions, the lines and the ports.

```c
/* include/uam/slot.h */
typedef struct uam_slot uam_slot;

/* Before sealing. A slot of machine m called `name`, empty at power-on unless
 * uam_slot_initial names an occupant. NULL, logged: as uam_device_new. */
uam_slot   *uam_slot_add(uam_machine *m, const char *name);
uam_device *uam_slot_device(uam_slot *s);
/* dev may sit in s, under its brick name. It is in one slot at most and has a `detach` op. */
uam_status  uam_slot_occupant(uam_slot *s, uam_device *dev);
uam_status  uam_slot_initial(uam_slot *s, uam_device *dev);

/* Occupant dev's region, decoding only while dev is in: as uam_space_map_device. A ROM or
 * RAM of the occupant's is mapped by the board as any other and handed over by name. */
uam_status  uam_slot_map(uam_slot *s, uam_device *dev, uam_space *sp, uint64_t base,
                         uint64_t size, const uam_map_attrs *attrs);
uam_status  uam_slot_region(uam_slot *s, uam_device *dev, uam_space *sp, const char *region);

/* A line end of the slot, joined to the board by its name (wire.h) and, for each occupant
 * that has one, to the occupant's end `theirs`. An output reads `idle` while nothing is in;
 * an input of a parked occupant is held at `idle`. */
uam_status  uam_slot_line_out(uam_slot *s, const char *end, int idle);
uam_status  uam_slot_line_in(uam_slot *s, const char *end, int idle);
uam_status  uam_slot_line_to(uam_slot *s, const char *end, uam_device *dev, const char *theirs);
/* The same for a port of any type, either way round. */
uam_status  uam_slot_port(uam_slot *s, const char *end, const uam_port_type *type, bool offer);
uam_status  uam_slot_port_to(uam_slot *s, const char *end, uam_device *dev, const char *theirs);

/* In the run (a device's callback, a rule, a script): put dev in, or NULL: take out what is
 * in, at root tick `when` (at or before now: the next tick). One request stands at a time; a
 * later one replaces it. */
uam_status  uam_slot_request(uam_slot *s, uam_device *dev, uint64_t when);
/* From outside the run (a person, a tool, the host program), between runs or at a host poll:
 * at the next tick, as input (25.8). UAM_ERR_ILLEGAL, logged: while a replay follows its log,
 * or on a world the threaded runner is running. */
uam_status  uam_slot_change(uam_slot *s, uam_device *dev);
uam_device *uam_slot_now(const uam_slot *s);        /* NULL: empty */
```

and one optional op in `uam_brick_type`, after `destroy`:

```c
    /* Optional: the brick is taken out of its slot (slot.h). It cancels every timer it owns
     * and drops what it had under way. Its lines and regions are the slot's to switch. What
     * survives being unplugged (a memory's contents) stays. */
    void (*detach)(uam_brick *b);
```

**Taking out**, in this order: the line `present` goes low; the slot's outputs go to their
idle level and the occupant's inputs to theirs; the ports are let go; the regions are
disabled; `detach` runs. **Putting in:** the occupant is reset (`UAM_RESET_SYSTEM`), its
regions enabled, its ports and lines connected (the slot's outputs take its levels, its inputs
the board's), then `present` goes high. A request that names another occupant while one is in
takes the one out and puts the other in at the same tick; one that names what is already in
does nothing.

- **`present`** is an output line every slot has. How a guest learns of a change beyond it (a
  register, an interrupt, a rescan) is the board's.
- **An access to an empty slot** decodes as any unmapped address does.
- **Ports.** The slot's end stands between the board's end and the occupants': sealing carries
  the board's join to whichever occupant is in, and a change writes the needing end's
  `uam_port_ref` or clears it. So a brick outside that calls into a slot asks
  `uam_port_joined` before each call and keeps no copy of the reference; its end is optional.
  An occupant that needs a service of the board's (a DMA channel) is reached the same way, so
  several occupants share one offer that takes one peer.
- **A reset of the machine** skips parked occupants (they would arm timers) and changes no
  occupancy: a reset does not move a card. `uam_slot_initial` is where sealing leaves it.
- **A parked occupant** makes no access, arms no timer and drives nothing. A stream it took
  keeps what arrives, as one whose device has no room does.
- **What an occupant may be:** any device, one with cross wires included (the edge stays and
  idles). Not a remote window, a wire, a hart, a slot.

**Save and restore.** The slot's record holds the occupant's index (0: empty), the pending
request, its timer, and its lines' levels. Every occupant saves its own record, parked or not.
A region switched away from where sealing left it is in `places`, which a restore puts back
before memory; the slot's restore then sets its port references and calls no sink. A change
marks the machine for a partial world restore (`uam_machine_touch_`). The device table a
fuzz restore keeps stays right, since no brick comes or goes.

**Runners.** A change is a timer of one machine and makes no new edge between machines, so
both world runners and several harts in rounds need nothing for it.

### 25.4 The I2C bus

Transactions, not lines. The bus is a brick with `n` positions; a **controller** needs its one
`bus` offer; position `k` is a needing end `t<k>` a target's offer, or a slot's, is joined to.

```c
/* include/uam/i2c.h */
extern const uam_port_type uam_port_i2c_bus;       /* one peer: one controller */
extern const uam_port_type uam_port_i2c_target;

typedef struct uam_port_i2c_ops {                  /* both types: the bus passes them on */
    /* A start, or a repeated one: the 7-bit address and the direction. True: acknowledged. */
    bool    (*start)(void *ctx, uint8_t addr, bool read);
    bool    (*write)(void *ctx, uint8_t byte);     /* true: acknowledged */
    uint8_t (*read)(void *ctx, bool ack);          /* ack: the controller wants another */
    void    (*stop)(void *ctx);
} uam_port_i2c_ops;

typedef struct uam_port_i2c_ref { uam_port_ref ref; } uam_port_i2c_ref;
void uam_port_offer_i2c_target(uam_brick *b, const char *name, const uam_port_i2c_ops *ops,
                               void *ctx);
void uam_port_need_i2c_bus(uam_brick *b, const char *name, uam_port_i2c_ref *r, unsigned flags);
/* The controller's calls, on a joined reference. */
bool    uam_i2c_start(const uam_port_i2c_ref *r, uint8_t addr, bool read);
bool    uam_i2c_write(const uam_port_i2c_ref *r, uint8_t byte);
uint8_t uam_i2c_read(const uam_port_i2c_ref *r, bool ack);
void    uam_i2c_stop(const uam_port_i2c_ref *r);

uam_device *uam_i2c_bus_create(uam_machine *m, const char *name, unsigned positions);
```

- A start is offered to every position with a target. Those that acknowledge are **selected**
  until the next start or stop, and later calls go to them alone. None: not acknowledged, a
  write is not acknowledged and a read gives 0xFF, which is what the wire gives.
- **Two targets at one address** answer as the wire has it: an acknowledge is either's, a read
  is the AND of both. A bus cannot know a target's address before it is asked, so sealing
  refuses nothing here; `--trace i2c` shows who answered.
- A 10-bit address is what it is on the wire: a prefix in the first byte, the rest in the
  second. It is the target's to decode.
- **Time is the controller's:** it arms its own timer for what a byte takes, and calls the bus
  when the byte is done. A target's answer is in the call.
- **State:** the selected positions and the direction, in the bus's record. A position
  unplugged in the middle of a transaction is no longer selected.
- **Test devices** (`tests/boards`): `test,i2c-ctl` (address, data, control and status
  registers, a byte time in ticks, an interrupt) and `test,i2c-mem` (a memory with an address
  pointer, its contents kept over `detach`).

### 25.5 The SPI bus

The same shape, and the same positions code inside. The **select** of each position is a line,
not a call, so that a controller's own output or a general-purpose pin drives it.

```c
/* include/uam/spi.h */
extern const uam_port_type uam_port_spi_bus;       /* one peer */
extern const uam_port_type uam_port_spi_target;

typedef struct uam_port_spi_ops {
    void     (*select)(void *ctx, bool on);        /* a target's; the bus's own is NULL */
    /* `bits` (1 to 32) out and in at once, the first bit sent the highest; mode 0 to 3. */
    uint32_t (*transfer)(void *ctx, uint32_t out, unsigned bits, unsigned mode);
} uam_port_spi_ops;

typedef struct uam_port_spi_ref { uam_port_ref ref; } uam_port_spi_ref;
void     uam_port_offer_spi_target(uam_brick *b, const char *name, const uam_port_spi_ops *ops,
                                   void *ctx);
void     uam_port_need_spi_bus(uam_brick *b, const char *name, uam_port_spi_ref *r,
                               unsigned flags);
uint32_t uam_spi_transfer(const uam_port_spi_ref *r, uint32_t out, unsigned bits, unsigned mode);

/* Input lines "select0".. (1: selected; an active-low pin is the board's to invert). */
uam_device *uam_spi_bus_create(uam_machine *m, const char *name, unsigned positions);
```

- With nothing selected a transfer reads all ones; with several, the AND of what they send.
- A target is told the mode of each transfer and decides what a wrong one reads.
- A target plugged into a position whose select is up is selected as it comes in.
- **State:** the select levels, in the bus's record. Time is the controller's, as in 25.4.
- **Test devices:** `test,spi-ctl` (data, control, select and status registers, a word time,
  an interrupt) and `test,spi-mem` (a command, an address, then data, in and out).

Data moved by DMA, several data lines and memory-mapped reads are the controller's business:
it makes the transfers and answers the reads.

### 25.6 Stores and the media base

**Stores.** A store opened with no flags is volatile (decision 2); writing the host file is
asked for by name.

```c
/* include/uam/blockdev.h */
enum {
    UAM_BLK_READONLY      = 1u << 0,
    UAM_BLK_WRITE_THROUGH = 1u << 1,   /* writes reach the host file (a persistent store) */
};                                     /* neither: volatile */
/* A store of the world's in host memory, zeroed; volatile. */
uam_blockdev *uam_blockdev_create_memory(uam_world *w, const char *name, uint64_t sectors,
                                         uint32_t sector_size);
/* A digest of what the store held when it was opened: the image, without what was written
 * over it. Reads all of it once; the answer is kept. */
uam_status    uam_blockdev_identity(uam_blockdev *bd, uint64_t *digest);
```

`UAM_BLK_VOLATILE` goes. A board's option `KEY-mode` (`uam_board_open_disk`) is `volatile`
when absent; `rw` writes through as it did. A write-through store still notes its machine
unrestorable.

**The base.** A device embeds one `uam_media` for each drive it has.

```c
/* include/uam/media.h */
typedef struct uam_media uam_media;     /* a member of the device; its fields are not read */
typedef void (*uam_media_done)(void *ctx, uint32_t tag, uam_status st, const uint8_t *data,
                               uint32_t len);          /* data: what a read brought */
typedef void (*uam_media_changed)(void *ctx, uam_blockdev *now);      /* NULL: empty */

/* In the device's create function. `drive` names it among the device's drives. */
void       uam_media_init(uam_media *d, uam_device *dev, const char *drive, uint32_t sector_size,
                          uam_media_done done, uam_media_changed changed, void *ctx);
/* Ticks of the device's clock from a request to its completion; 0 (the default): at once,
 * inside the request. */
void       uam_media_set_latency(uam_media *d, uint64_t per_request, uint64_t per_sector);
/* A medium the drive may hold, before sealing; `initial`: it is in at power-on. */
uam_status uam_media_declare(uam_media *d, uam_blockdev *bd, bool initial);

uam_blockdev *uam_media_now(const uam_media *d);
uam_status uam_media_request(uam_media *d, uam_blockdev *bd, uint64_t when);   /* NULL: eject */
uam_status uam_media_change(uam_media *d, uam_blockdev *bd);         /* from outside (25.8) */

uam_status uam_media_read(uam_media *d, uint32_t tag, uint64_t lba, uint32_t sectors);
uam_status uam_media_write(uam_media *d, uint32_t tag, uint64_t lba, const void *data,
                           uint32_t sectors);
void       uam_media_cancel(uam_media *d);             /* in the device's reset and detach */

/* The last things of the device's own save and restore. */
void       uam_media_save(uam_media *d, uam_state_writer *w);
void       uam_media_restore(uam_media *d, uam_state_reader *r);
```

- **Media are parked** as occupants are: declared before sealing, chosen by index. A change
  goes the way of a slot's: a root-clock timer, one pending at a time, an INPUT entry when it
  comes from outside. `changed` is called at its tick; what the guest sees of it (a flag, an
  interrupt) is the device's.
- **Requests** complete in the order made, each by a timer of the device's clock. The time
  is the declared one, never the host's (5.6). A write's data is copied when it is asked for
  and reaches the store at its completion; a read takes the store's contents at its
  completion. A medium taken out fails what is still waiting, in order, at the tick of the
  change.
- **State:** the medium's index and the requests waiting (a write's data among them), written
  only when the medium is not the one of sealing or something waits (as landed: always by a drive
  that declares several, 25.19), then the overlay of every
  declared medium by `uam_blockdev_save`, as today's controllers write theirs. A drive with
  one medium and nothing waiting saves the bytes a hand-written controller saves.
- **A restore** with nothing written since the snapshot costs what it does today (the store's
  snapshot id).
- **Test device:** `test,disk` (sector, count, data window, status, an interrupt; a drive of
  two media) over a memory store.

The base has no partitions, no geometry and no erase blocks: those are the device's.

### 25.7 Recording at the link node

What a hub outside the process sends enters the machine at `uam_link_node_input`. There the
recorder, or the replayer, stands in the node's **gate** (one pointer, NULL without them, tested
once a message). A message is recorded whole, with its arrival and its delivery tick.

| Case | Recording | Replay |
|---|---|---|
| **in time:** the hub keeps time and the message is due at or after now | goes into the node's queue as without a recorder; the recorder writes an entry | the message stands in the node's queue before its tick, so `deliver_t` fires at the same tick, in the same class, in the same order of ties |
| **at once:** the hub keeps no time, or the message is late on a loose hub | kept, and handed to the port at the poll's tick plus one from an INPUT timer; the late flag kept | the same, from the log |
| **the hub is lost** | the event is handed to the ports the same way, at the next tick | the same |

- **Why the idle rounds agree:** the round is counted when `deliver_t` fires while the harts
  wait. In the replay the same timer fires at the same tick. Waiting for a grant counts
  nothing in either.
- **Arrived and not arrived.** The replay puts a message into the queue ahead of its
  arrival; the guest cannot tell, but a snapshot could. Such a message is marked, its timer
  is a host's (`uam_timer.host`), and a save writes only what had arrived by now. At the log's
  end the closing record's count decides, so that the message under way at the cut is in
  both closing digests.
- **The place** of a node is the count of messages arrived and the hash chained over them, in
  the record `replay/node:NAME`. It is the only new record, and only a recorded or replayed
  run writes it.
- **What the guest sends.** The replay has no hub: a transport of its own (`"replay"`) answers
  with the recorded mode, unit, tick rate and line state, takes what is sent and drops it, and
  grants all time. `--link PORT=none` is then the way to name the port for a replay; a hub is
  not needed any more, nor refused for want of one.
- **A stream on such a port** (a console, a network port) is fed by the node and not gated
  as well: its bytes are in the log once, as messages. So a console on a free hub is recorded
  by its node too.
- **Not covered, still refused:** nothing by the kind of hub or port. Recording on the threaded
  runner stays refused (23.16 decision 9).
- A restore of an earlier snapshot while recording ends the log and begins the next, as now;
  the hub outside does not go back, which `docs/link.md` says already.

```c
/* include/uam/record.h */
/* Record what the hub outside sends node n (bound to a machine of r's world). Before begin.
 * uam_recorder_watch_all takes every such node beside the streams. */
uam_status uam_recorder_watch_node(uam_recorder *r, uam_link_node *n);
```

### 25.8 The record log, format 4

One bump, in S1, for every source of the step. The layout below is written, read back and
refused by S1's tests with entries of every kind, before the stage that produces them lands.
Logs of formats 1 to 3 are read as now; a new recording is always format 4.

Changes against format 3 (`uam/record.h`; integers little-endian, `str` as there):

- **The source table** takes the stream table's place: u32 count, per source: u8 class, str
  name, u32 machine index, u64 entries and u64 hash of its place at the log's start. A
  class below 16 is a stream's `uam_backend_class`; **16** a slot (its brick's name), **17** a
  drive (`DEVICE.DRIVE`), **18** a link node (its name), followed by u8 how its hub keeps time,
  u64 unit rate, u64 tick rate, u8 line up, u32 ports, per port: str name, str bus, u64 latency.
- **The stores**, after the scripts: u32 count, per store a device took, in the order opened:
  str name, u8 mode, u32 sector size, u64 sectors, u64 identity.
- **Entries.** Tag 1 is as it was. **Tag 3, a change:** u64 time, u32 source, u32 index (0: out;
  k: the k-th declared occupant or medium), str its name. **Tag 4, a message:** u64 arrival, u32
  source, u8 in time (1) or at once (0), u64 delivery tick, u32 port, u64 time, u64 key, u32
  flags, u32 kind, u32 sender, u32 sequence, u32 length, the payload. **Tag 5, a line event:**
  u64 time, u32 source, u8 event.
- **The closing record** gains, after the digest sinks, per source its u64 entries and u64 hash
  at the end.

Rules:

- **A change made in the run** (a request by a device, a rule, a script) is not in the log: the
  replay makes it again.
- **A change from outside** is an entry under a recorder, and `uam_record_tool_write` does not
  refuse it. Under a replayer the call is refused while the replay follows its log; the
  monitor's command goes the way of its writes: the replay ends as diverged, then the change
  is made.
- **One asked for and not yet entered** is in no snapshot, as input a recorder keeps is not;
  the closing record holds its time among the pending ones.
- **Without a recorder** an outside change enters at the next tick in the same class, so a
  run is the same with a recorder as without.
- **The places** are `replay/slot:NAME`, `replay/media:DEVICE.DRIVE`, `replay/node:NAME`, written
  as the streams' are, once the source has entered something. (`:` is in no brick's name.)
- **A replay refuses** a world whose sources, stores, occupants or media differ, naming the
  first.
- **A log of format 3 or less** names no store: the replay says so in one line at `info` and
  compares nothing, as before.

### 25.9 Refusals

Each names what it refuses; the text in quotes is what S8's documents show.

| What | When | Line (abridged) |
|---|---|---|
| an occupant without `detach` | sealing | `fit: main/slot0 (slot) and main/card (my-card): it cannot be taken out: its type has no detach op` |
| a device in two slots; a remote window, a slot or a hart in one | the call | `slot0: card is an occupant of slot1 already` |
| a required end joined into a slot | sealing | `fit: main/ctl:bus and main/slot0:bus: a required end cannot run into a slot, which may be empty` |
| an occupant, line, port or medium declared after sealing | the call | `slot0: declaring card: the world is sealed` |
| a change to a device that is not an occupant, a store not declared | the call | `slot0: uart0 is not one of its occupants (card, card2)` |
| an outside change on a running threaded world | the call | `slot0: a change from outside on threads is refused, as live input is` |
| a second I2C or SPI controller | sealing | the existing one: an offering end joined twice |
| `--record` or `--replay` with a write-through store (decision 3) | before the run (exit 2) | `the store /disk writes through to its host file: a replay would start from what the recording left there; open it volatile (the default)` |
| a replay on another image | before the run (exit 2) | `the store /disk's image differs from the log's (digest 0x..., the log's 0x...)` |
| a replay on another node | before the run (exit 2) | `the link node n0's port net0 has latency 50 us in the log, 20 us in the world` |

### 25.10 What is ember's and what is the board's

Ember's: the slot, the two buses, the base, the memory store, the test devices, the log. The
board's: which devices are occupants, where they decode, how the guest learns of a change
beyond `present`, the controllers and the targets of a bus, byte times and latencies, what a
drive does when its medium changes. The tools gain:

- `uam-run --plug SLOT=OCCUPANT@TICK` and `--plug SLOT=@TICK`, `--medium DEVICE.DRIVE=STORE@TICK`
  (`MACHINE/` first on a world): a request in the run, so in no log, given again for a replay;
- the monitor's `slot [NAME [OCCUPANT|-]]` and `medium [DRIVE [STORE|-]]`: the list, or a change
  from outside;
- `--trace slot`, `--trace i2c`, `--trace spi`: opt-in, nothing printed or paid without them.

### 25.11 What must not move, and the bars

**The standing gates,** at every stage, against the commit it started from unless said:

1. `meson test -C build` whole (832 and one expected failure at `6a2d6e7`, plus the stage's
   own tests).
2. The repeat sets: the threaded set and the record, snapshot, turn-cut, remote and
   world-snapshot set, each at `--repeat 20` in rounds, and `test_record 1000`, no failure; a
   one-off is written down with its test's name.
3. `--suite cut --repeat 3`, `--suite world --repeat 10`, `--suite places --repeat 10`,
   `--suite threads-long`, `--suite fuzz`.
4. `tools/identity.sh code 3cb9d5c`: identical. `tools/identity.sh base 3cb9d5c`: the 28 state
   digest lines in 14 files that 12.1 accounts for (4 of the files outside the `*-unit` rows)
   and nothing else. New rows are marked new. A stage that would change either states and
   justifies it here first; none is expected to.
5. `skills/tests/run-tests.sh`: 198, plus what the stage adds.
6. Speed: the fuzz throughput A/B and `tools/xbench.sh --os` within the noise of the same
   binary against itself, measured the same day; `tools/xbench.sh --world` with 0 misses.
7. The build free of warnings with gcc and clang; the stage's own tests clean under the address
   and undefined-behaviour sanitizers, those with threads under the thread sanitizer.

**What a run that uses none of it pays:** nothing on any path a block, an access or a restore
takes. One NULL op in the brick type; one bit tested per brick in a machine's reset; one NULL
test per message a node receives from a hub.

**The step's own bars:**

- *Slots:* a fuzz restore with the occupancy unchanged within 1 % of the same board without
  the slot; a change's own cost (links dropped, the TLB flushed) reported, no bar.
- *Buses:* a transaction's byte on `test,i2c-ctl` and a word on `test,spi-ctl` within 20 ns of
  the same device with its target built in (`regbench`).
- *Base:* a request at latency 0 within 5 % of the hand-written path of the device S6b
  converts; a restore with nothing written as today's.
- *Node recording:* within 30 ns a message over the unrecorded node plus the payload's copy
  (`recbench`, 23.11's bar); a replay equal in every one of 100 rounds.

### 25.12 Tests

- **`test_slot`** (unit): plug, unplug and exchange; every order of the taking-out steps seen
  by a probe device; the refusals of 25.9; a request replaced; a machine reset with a parked
  occupant (no timer armed, occupancy kept); ports let go and joined again; a snapshot with a
  request pending; a restore across a change both ways; a partial world restore after one. A
  parked occupant's own record does not change over a run (the check that `detach` kept its
  promise, 25.14).
- **`rv32-test -o slot=1`** with a firmware of its own (`slottest.c`): two `test,card`s (an id,
  a counter, a timer, an interrupt, a small RAM) for one slot, changed by `--plug` and by the
  guest itself; its rows in the `cut-`, `ahead-`, `cutu-` and `aheadu-` table, in the identity
  table (new rows), split by a snapshot, and `restore-repeat-slot` in the fuzz suite.
- **dtester world `slots`:** two machines, each changing its slot on its own schedule while they
  exchange messages; every route, both runners.
- **`test_i2c`, `test_spi`** (unit): every call against a scripted target; no answer; two
  targets at one address or select; a repeated start; an unplug inside a transaction; a
  snapshot inside one. `rv32-test -o i2c=1` and `-o spi=1` with firmware, and their cut rows.
- **`test_media`** (unit): order of completions, latency 0 and not, a change with requests
  waiting, saves and restores with either, identity, volatile by default and written through
  when asked (the file compared after). `rv32-test -o disk=1` with firmware, cut rows,
  `restore-repeat-disk`.
- **`test_record`:** a log of format 4 with every source and entry kind; logs of formats 1 to 3
  kept in the tree as files, replayed; changes from outside at random polls, recorded and
  replayed on one hart, on several in rounds, on a world, replayed on threads; from a snapshot
  in the middle.
- **`record-link.sh`:** its refusals turned into round trips: a console, a network port and
  `msg0`, on a free, a loose and an exact hub, a guest that sleeps and one that polls, the
  recording stopped with a message under way and with none, the hub killed in the middle;
  replayed with no hub, interpreter and JIT.
- **`test_link`:** a delivery sharing its tick with an INPUT timer, with another node's
  delivery, with both and an ordinary timer; the order the same whichever was armed first.
- The skills tests gain a slot and a bus target in the fixture board (S8).

### 25.13 Stages

Each is sized for one agent, lands on main and is pushed before the next (the owner's rule),
passes 25.11's standing gates, and takes one ABI version or none. The ABI numbers are those of
the order written; a stage landed in another order takes the next free one. The snapshot
format stays 6 throughout.

| Stage | What it changes | Own gate | Needs | ABI, format |
|---|---|---|---|---|
| **S0** Defects first | below | below | | none expected |
| **S1** The log and the stores | log format 4 whole (25.8), its source classes and entry kinds, streams the only ones producing; `UAM_BLK_WRITE_THROUGH`, volatile by default, `KEY-mode`; `uam_blockdev_identity`; `--record` and `--replay` refuse a write-through store | `test_record`; the kept logs of formats 1 to 3 replay; recbench's bar; a default disk's file unchanged after a run that wrote | S0 | 95; log 4 |
| **S2** Slots | `uam/slot.h`, `detach`, the reset's skip, the port and line switching, requests in the run, `--plug`, `--trace slot`, `test,card`, `rv32-test -o slot=1` | `test_slot`; the slot rows; dtester `slots`; the slot bar | S0 | 96 |
| **S3** Changes from outside | `uam_slot_change` as an INPUT entry, the monitor's `slot`, the places, the replay | the changes of `test_record`; `record-tools.py`; a replay on threads and from a snapshot | S1, S2 | 97 |
| **S4** I2C | the positions code, `uam/i2c.h`, the bus, its two test devices, `--trace i2c`; a slot at a position | `test_i2c`; the I2C rows; the bus bar | S0 (the slot case: S2) | 98 |
| **S5** SPI | `uam/spi.h`, the bus, its two test devices, `--trace spi` | `test_spi`; the SPI rows; the bus bar | S4 | 99 |
| **S6** The media base | `uam/media.h`, the memory store, `test,disk`, `--medium`, the monitor's `medium`; a drive's outside change recorded | `test_media`; the disk rows; `restore-repeat-disk` | S1; the shared request code: S2; the outside change: S3 | 100 |
| **S6b** The floppy controller and the flash file | below | below | S6 | 101 |
| **S7** Link nodes | the node's gate, the replay transport, the node's place, `uam_recorder_watch_node`; `refused_port` goes | `record-link.sh`; `test_record 1000`; the message bar | S0, S1 | 102; no new format |
| **S8** Documents and skills | `docs/record.md`, `link.md`, `architecture.md`, `monitor.md`, a guide to slots, buses and media; the skills' examples on the buses and the base; 23.18, 6.2 and this section made true | review; the skills tests | all | none |

**Independent of each other** once S0 is in: S1, S2, S4 (without its slot case); then S7 beside
S2 to S6. S7 closes a refusal users meet today and may go straight after S1. S3 needs both
halves; S5 follows S4 for the positions code.

**S0, defects first.** Failing test first, for each:

1. *The delivery and the entry at one tick* (25.1). `delivery_fire` (`src/core/link.c`) steps
   behind timers of a class before its own only: what sorts after it is no reason to wait. Two
   nodes at one tick deliver in a fixed order, that in which they were bound to the machine,
   whichever message was read first. Tests: `test_link`'s cases of 25.12; and through
   `uam-run`, a `pair-test` recording whose log the test rewrites so that a console entry falls
   on the tick of a message's delivery, replayed on both backends: it must reach its end with
   the message and the byte both taken. (Its digests differ from the log's, which was of another
   run: the test asks for progress and content, not agreement.) Should no such run reach the
   state, the agent says so and keeps the unit test.
2. *The flash file, for the interim.* `uam_cfi_flash_set_backing_file` itself notes the machine
   unrestorable and marks it as writing through, for S1's refusal to see; the boards' own notes
   beside the call go. No conversion here: S6b's.
3. *`uam_machine_remove_device`:* **fixed now.** It drops every join that names the device,
   carried out or not, its declared stall and its access bits. Small, in the core alone, and
   the allowance for stalls is a sum a stale entry inflates.
4. *The medium of a floppy drive:* **left to S6b.** A fix here would design the record, the
   request and the entry the base gives it, and then be thrown away. Until then
   `uam_fdc_insert` called after sealing logs a warning once: the change is in no snapshot and no
   log.
5. *The benches' start code.* Secondary harts are parked under `PARK_SECONDARIES`, defined by
   `tests/bench/meson.build` alone, in the start code of the rv32, mips and mipsel, arm and
   thumb, and ppc benches (`tests/firmware/start.S`, `-mips`, `-arm`, `-ppc`): the hart reads
   its number first and waits if it is not 0. Diagnosed on 2026-12-28: every hart took the same
   stack, cleared the same `.bss` and ran `main` on the same data; a guest with a stack and
   data per hart gives the right total on every round length, interpreter and JIT, so the fault
   is the guest's and not the emulator's. The firmware tests' images stay byte for byte. Gate:
   `bench-*.elf -o cpus=4` prints the host's checksums on every one of those boards.
6. *The row "four harts" of 19.15's table* was measured on such images, rv32's and PowerPC's
   among them, computing wrong totals: a note there says so, and S0 measures it again on the
   parked images. What it then measures is one busy hart and three waiting, and the row says
   that; a figure for four busy harts needs an image with a stack and data per hart, taken if
   the agent keeps one in the tree. S0 checks whether the x86-64 image was affected (its
   other processors wait to be started) before it repeats that figure.
7. *One sentence in the documents* (`docs/architecture.md`, where `--quantum` is described): a
   reservation ends with its hart's slice, so with `--quantum 1` or `2` a load-reserved /
   store-conditional loop never succeeds and the guest livelocks.

**S6b, the conversions** (decision 4). *The floppy controller* embeds two drives of the base;
`uam_fdc_insert` becomes a declaration before sealing (`uam_fdc_declare`) and a request or a
change after it; the drive's `changed` flag follows the base's callback; a drive with one medium
saves the bytes it saved. *The flash device's file* becomes a store the board opens and hands
over (`uam_cfi_flash_set_store`): its contents are read from it, a program or an erase writes the
sectors it touched, at once, and only when the store writes through; the array itself stays
the region's memory, saved by the bus, so a volatile flash store keeps no second copy. An
image that is no whole number of sectors is refused for writing through (a store rounds its
size down). `-o persist` opens the store with `UAM_BLK_WRITE_THROUGH`. Its gate: the floppy boot
check (`bios-check.py`), `test_core`'s flash and floppy cases, a change of medium saved, restored,
recorded and replayed; no direct file access left in `devices/`; the request bar of 25.11. AHCI,
NVMe and IDE stay as they are.

### 25.14 Risks

- **What is under way on an exact hub at an arbitrary cut may depend on the host.** A message
  joins the queue when the host reads it, and the queue is saved. `docs/link.md` says the state
  digest on an exact hub is the same in every run; that is argued for `--link-stop-at`, where
  everything sent has been handed over, and by reading not for a run ended by `-n` or
  `--max-time`. S7 measures it first, and corrects the document or the save. 25.7 does not
  rest on it: the log holds the count.
- **A message that arrives in the very tick of a pause.** The replay counts as arrived what the
  log has at or before now. A snapshot taken by the recording in that tick, before the message
  was read, and one taken by the replay there may differ in the queue though the runs do not.
  Only the log's end is exact, by the closing record's count. S7 says it in `docs/record.md`.
- **Several harts in rounds on a hub that keeps time** were not studied for recording. S7 tests
  them; if a case fails and has no small fix, it is refused by name rather than run inexactly.
- **Two frames in one poll on a free hub.** A suspicion from the clean-up stage, not confirmed:
  the port's retry timer, which is saved, may be armed in the recording and not in the replay.
  Recording at the node should remove it; S7 has a test for it.
- **`detach` is a promise.** A timer has no owner the core could ask. The test of 25.12 (a parked
  occupant's record stands still) catches a forgotten timer in ember's devices; a board's own
  device has the same check to call, `uam_slot_check` in a debug build, if S2 finds it cheap.
- **A device that keeps a copy of a port's reference** would call into an occupant that is out.
  The devices in the tree were not gone through for it; S2 does so before it lands.
- **A change drops translated links and flushes the TLB.** A guest that toggles a slot in a loop
  is slow. Accepted.
- **Volatile by default** (decision 2): a user who expected the file to change finds it as it was.
  `--help`, `uam/boards.h` and the skills say so where they name `KEY-mode`; a run prints
  nothing about it (new diagnostics are opt-in). A long run that writes much holds it in host
  memory.
- **The digest of an image reads all of it** at the start of a recording: seconds for a large
  one. Paid only when recording or replaying.

### 25.15 Departures from the older sections

- 5.1's "its regions are removed" and "the address space must learn one thing: removing a
  region": regions are switched, not removed; no such call is added. Its "a device's timers are
  cancelled (its `destroy` op)": the new `detach` op does, since the device is not destroyed.
- 5.1's "the topology becomes part of the snapshot": the brick list does not change; the
  occupancy is the slot's state.
- 4.3's row "any time, through hot-plug ... regions added and removed": as above.
- 5.7's "a bus with children" as one shared port type: each bus has its own type pair, and the
  children stand at named positions. PCI's functions and a storage controller's drives keep
  the structures they have.
- 5.5's open-drain wire stays unbuilt: the I2C bus resolves its answers itself.
- 6.2's parts for I2C and SPI are not in the step; the generic test devices are.
- Section 12's item 11 names "the idle round each delivery adds" and "a message under way" as
  entries to design: neither is an entry. The message is, and both follow from it.

### 25.16 Decisions, as taken

The owner took all five on 2026-12-28, each as recommended: 1(a), 2(b), 3(a), 4(b), 5(a).

1. **What may be plugged.** (a) Only devices declared before sealing, parked until then. (b)
   Devices of types declared before sealing, built when plugged. (c) Anything. *Taken: (a).*
   Repeatability: a restore constructs nothing and the brick list of a snapshot and a log is
   fixed. Cost: the board lists its candidates and pays their memory; two alike are two
   occupants. (b) needs construction inside a restore, a region list that changes and a new
   snapshot format; it can be added over (a).
2. **The default of a store.** (a) Written through to the file, as today. (b) Volatile; written
   through only when asked. *Taken: (b).* Every default run is repeatable, can be restored and
   fuzzed. Cost: a board or a command line that relied on the file changing must say so.
3. **Recording with a write-through store.** (a) Refused. (b) Recorded on an overlay written back
   at a clean end. (c) Allowed, the image's digest refusing the replay. *Taken: (a).* (b) is
   25.17's.
4. **Existing storage devices on the base.** (a) None. (b) The floppy controller and the flash
   device's file, in a stage of their own after S6. (c) All five. *Taken: (b):* it closes the two
   defects; (c) moves tested code on hot paths for nothing a guest sees.
5. **What the buses model.** (a) One controller, whole transactions. (b) That, and several
   controllers with arbitration and clock stretching. (c) Lines, bit by bit. *Taken: (a).* A
   guest that drives the two I2C lines from general-purpose pins is not served; it waits for
   the open-drain wire.

**Settled without a ruling,** by the priorities (repeatability first, nothing paid when unused):

- The snapshot format stays 6; the log takes one bump, whole, in S1.
- `--replay` refuses a write-through store too: a replay that wrote the file would spoil the
  next one.
- Decisions 2 and 3 and the image's digest land with the log (S1), not with the base (S6): the
  log's header needs them, and a user with a disk image gains by them at once.
- A machine reset changes no occupancy and skips parked occupants.
- The SPI select is a line and not a call.
- Two targets at one I2C address are no refusal: the bus answers as the wire would.
- An outside change without a recorder enters by the same path as with one.

### 25.17 Deferred, with the rule that reopens each

- **Types built when plugged** (decision 1(b)): when a board's candidates cannot be listed, or
  their memory is too much.
- **Several I2C controllers and arbitration; a target that stretches the clock:** when a board's
  software depends on losing the bus or on being held.
- **Lines driven bit by bit, and the open-drain wire (5.5):** when a board's software drives a
  bus from general-purpose pins.
- **Recording over an overlay written back at the end** (decision 3(b)): when a session must both
  be recorded and keep its writes.
- **AHCI, NVMe and IDE on the base:** when one of them needs a change of medium or a latency.
- **PCI hot-plug:** when a board has a slot its guest expects to change; it needs presence in
  `devices/pci.c`.
- **A plug as a fuzz input of ember's own:** when a campaign needs one that a board's own input
  does not serve.
- **Parts for the buses; SD, USB, raw NAND:** as boards ask.
- **The image's digest in a snapshot,** so that a restore over another image is refused: when a
  snapshot is found restored so by mistake (a new optional record; format 6 takes it).

### 25.18 Open

What the stages find and leave, each entry saying how it is known (seen, read, not re-checked).

- **A replay of a log of format 1 with entries disagrees at its end** (exit 133), all of them
  entered. Format 2 made the streams' places part of the state (23.19, B2), so a replay's
  digests hold them and the log's do not; with the places left out they are equal. The same at
  `bb997e3`: older than S1, found by its kept logs. The document says it; nothing was changed.
  *(seen)*
- **A message's time in a log is its arrival,** and a log's entries of one machine must not go
  back in time: S7 writes a message handed over at once when it arrives, not when it is handed
  over, or a console entry between the two makes the log unreadable. *(read)*
- **A recording of a world ended by the monitor's `quit` has no bound,** where SIGINT gives it one:
  its machines stand where host timing left them and the log closes at the earliest's time. The
  replay of a world with a busy machine then does not end by itself. No slot is needed, nor an
  entry: older than S3, found by its world test. *(seen)*
- **A change asked for as a recording ends, of a machine whose harts all wait with nothing
  armed:** the closing record holds its time among the pending ones and not that the machine
  waits, so the replay stops at the log's end by its time limit and not as the recording did
  (a deadlock). The digests agree. *(read)*
- **A figure for four busy harts** (19.15's note) needs an image with a stack and data per
  hart. *(read)*
- **`--quantum 3` and `4` can livelock a load-reserved / store-conditional loop too**, where
  the loop and the slices keep step: the RISC-V self-test of several harts ends at 3 and not
  at 4, the MIPS one at neither. The document says so; nothing was changed. *(seen)*

### 25.19 As landed

**S0** (2026-12-28, ABI 94 unchanged; commits `fcd28f4` the link delivery, `4e01176` the flash
note, `6198f09` the removal, `00d3ff4` the floppy warning, `022c0e3` the benches, and this
section's commit).

1. *The delivery and the entry at one tick.* `delivery_fire` waits for timers of an earlier
   order class only. Two nodes at one tick are kept in the order bound where the timer is
   armed, not where it fires: the timer list, and so a snapshot's ranks and the count of
   timers fired, does not depend on which message was read first. A node's place is set by
   `uam_link_node_bind`. `test_link` arms a delivery, a second node's, an input entry and an
   ordinary timer in every order; `record-tick` reaches the state through `uam-run`: the
   recording's console entry moved to the tick of a message's delivery. Before the fix its
   replay did not end. The guest that reads the console there is `echotest`, not
   `pair-test`'s own.
2. *The flash file.* The setter notes the machine unrestorable, once; the notes in the
   reference board and the skills' fixture are gone, and the skills' board template, which had
   none, has it by the setter. There is no mark beside the note (25.18).
3. *`uam_machine_remove_device`* drops every join that names the device, those recorded in
   another machine of the world too, its declared stall and its access bits.
4. *The floppy drive's medium.* One warning a controller, at the first change after sealing.
5. *The benches' start code.* The images are entered at `_park`, a block under
   `PARK_SECONDARIES` at the end of each start file, and not at a test inside `_start`: lines
   added there moved the line numbers in the self-tests' debug information. The 39 images of
   the firmware tests are the same bytes but for the assembler's temporary file name, which
   differs in every build. `fbench-ppc.elf`, of the same start code, is parked too. Every
   `bench-*.elf` prints the host's checksums at `cpus=1` and `cpus=4`, interpreter and JIT.
6. *The row of 19.15* is measured again and says what it measures; the x86-64 image was not
   affected.
7. *`--quantum`* and reservations: `docs/architecture.md`.

**S1** (2026-12-28, ABI 95, record log format 4, snapshot format 6; commits `7314f85` the mark, `a5a3687`
the stores, `7f0dafc` the log, and this section's commit).

1. *The mark.* `uam_machine_note_write_through(m, what, remedy)` notes the machine unrestorable
   as before and marks the item; `uam_machine_writes_through(m, i)` reads the mark. The flash's
   backing file and `uam_backend_take` of a persistent store both call it, so the recorder and the
   replayer look at one list and need to know no device.
2. *Stores.* As 25.6. `UAM_BLK_READONLY | UAM_BLK_WRITE_THROUGH` and unknown flags are refused; every
   refusal of `uam_blockdev_open_file` and of `KEY-mode` is logged, none was. A backend tells its
   image through an optional op, `read_image`; one without it cannot be recorded. A store written
   through has an identity until it is written to. The digest is of the whole sectors' bytes and
   their count, not of the sector size, which the log holds beside it. A volatile store reads a
   run of sectors it has not written with one host read, no longer one a sector: it is the
   default now.
3. *The log.* As 25.8, with what it left open settled so: a place's hash takes, for a class
   above the streams', the entry's bytes after its source index; a change's name is empty exactly
   when its index is 0; a message is not due before it arrived, its port is one of the node's and
   its payload within `UAM_LINK_MAX_MSG`; a store's mode is read-only or volatile. Reading a
   log checks each source's count and hash at the end against its entries, so a log changed
   anywhere in them is refused, not run. A log with a source of class 16 to 18 is read
   whole and refused at begin: "the log records the slot slot0, which this ember reads and does
   not replay yet". The library has no writer for tags 3 to 5: `test_record` puts such a log
   together byte by byte from `record.h`, and S3, S6 and S7 write the entries they produce.
4. *Refusals.* The two rows of 25.9 that are S1's, at begin of both. The line for a store names its
   type and the device that took it too. A replay also refuses a store in another mode, of
   another size, missing or added.
5. *Logs of formats 1 to 3* are kept in `tests/unit/record-logs`, each written by the ember of its
   time (`5dbee45`, `230c8f5`, `bb997e3`). 2 and 3 replay to every pause's digest, interpreter, JIT
   and threads; 1 enters every entry and disagrees at the end (25.18).
6. *Found on the way, fixed:* reading a corrupt log whose count of altering instruments was too
   large freed memory it had not allocated; `test_record`'s sweep of changed bytes found it.
7. *What relied on the file being written:* nothing in the tree but tests that opened a store
   with no flags to get a persistent one (`test_world`, `test_fuzz`), which ask for it now.
8. *Gates.* The full suite 834 and the one expected failure (`store-run` is the new one); the
   repeat sets, `threads-long` and `test_record 1000` without a failure; the generated code
   identical to `3cb9d5c`'s, the base set's 28 lines in the 14 files that differed before S1;
   skills 198. An entry costs a recorder 22.8 and 24.3 ns over a plain one in two runs, 23.5 and
   23.9 at `bb997e3` on the same loaded host (bar 30); no bar of the world bench missed.

**S2** (2026-12-28, ABI 96, snapshot format 6, record log format 4; commits `8ad814b` a defect
found on the way, `c788cb5` the slots, `8caec1e` the runner's options, `503d718` the tester's
world, and this section's commit).

1. *The interface* is 25.3's, but for `uam_slot_change`, which is S3's. Beside it: what a slot is
   asked (`uam_device_slot`, `uam_slot_pending`, `uam_slot_noccupants`, `_occupant_at`, `_find`) and
   an observer of changes for tools (`uam_machine_add_slot_observer`). Behind each end of the slot
   stands one end per occupant, `END.OCCUPANT`, wired or joined to the occupant's when it is
   declared: every join is carried out once, at sealing, and a change passes a level on or holds
   it, writes a reference or clears it.
2. *A change* is a timer of the slot's on its machine's clock, between two blocks (on a bus-timed
   hart, between two accesses). A request replaces the one that stands and outlives a reset. An
   input of the occupant put in is handed its level even where that is the level it had, as
   when sealing connects a wire: the reset before may have forgotten it.
3. *Sealing* connects the slots after the clocks and parks the occupants that are not in after the
   seal ops, before the first reset: their regions go off, their inputs idle, `detach` runs. Two
   occupants of one slot may share a place at one priority; any other overlap is refused.
4. *The record* holds one thing 25.3 did not name: the occupant that is in at power-on. The
   snapshot's `places` say only what is away from where sealing left it, so a machine sealed with
   another initial occupant would be put together wrongly; it refuses ("initial occupant is 1 in
   the snapshot but 2 in this machine").
5. *`detach`'s promise* (25.14) is checked at each change, in every build: a timer still armed
   within the device's own allocation is logged as an error naming the device. A timer in memory
   the device allocated apart is not seen; `test_slot` compares a parked occupant's record over a
   run. No device in the tree keeps a copy of a port's reference beyond a call.
6. *`--plug [MACHINE/]SLOT=[OCCUPANT]@TICK`* is an altering instrument ("plugs"). A timer one tick
   ahead makes the slot's request, so the change falls on its tick on every backend and runner;
   tick 0 or 1 is the first tick. A snapshot taken with it is resumed with the same options; one
   taken without takes whatever is given, ticks it is past left out with a line. Where a hart runs on
   a cycle clock, an instruction that spans the tick before and the tick itself makes the change
   land late, the same in every run: by one instruction (S3, below, item 7). `--trace slot` prints a line a change, and is in
   `--trace all`.
7. *Recording.* A change made in the run is in no log: a recording of `slottest` with `--plug` has
   no entry for it, and its replay with the same options agrees in every digest, interpreter
   and JIT. A replay without them is refused at begin (the altering instruments differ).
8. *Tests.* `test_slot`; `slottest.c` on `rv32-test -o slot=1`, changed by itself through
   `test,slot-control` (a second test device, 25.12 did not name it) and by `--plug`: its rows in
   the snapshot, identity, cut and cycle tables, the suite `slot`, two restore-repeat rows; the
   world `slots` of the determinism tester. `pair-test` takes `-o M/slot=1`.
9. *Found on the way, fixed* (`8ad814b`): the run loop made the JIT's data TLB coherent with the bus
   before it fired timers, polled the host and called pc hooks, not after. A region one of those
   switched or moved was still served to the first block after it, when that block was already
   translated: one more access went to the old memory. No slot is needed to see it. The check
   stands after them now, at the same cost; `test_jit` has the case. The world `slots` found it.
10. *Figures.* With the same two cards mapped by the board or in a slot, a havoc batch on
    `rv32-test` makes 172 472 and 172 243 executions a second (medians of nine: 0.13 %, bar 1 %);
    a restore alone costs 40 to 80 ns more, of 600. An exchange of two cards costs about 0.85 us, the
    translation again of a small loop included. Without a slot the throughput is as
    before (182.7 and 181.0 thousand a second), and the operating-system workload's times are
    0.97 of the base's in the mean on a loaded host.
11. *Gates.* The full suite 849 and the one expected failure (15 new rows); the repeat sets,
    `cut`, `world`, `places`, `kept`, `threads-long`, `fuzz` and `test_record 1000` without a
    failure; the generated code identical to `3cb9d5c`'s, the base set's 28 lines in the 14
    files that differed before, `rv32-slot` a new row in both; skills 198; no bar of the world
    bench missed. Built with gcc and clang without a warning; the slot rows clean under the
    address and undefined-behaviour sanitizers, the threaded ones under the thread sanitizer.
    Ten changes that break the switching, the save or the restore were each caught.

**S3** (2026-12-28, ABI 97, snapshot format 6, record log format 4; commits `f946d99` a defect
found on the way, `14ef970` the change and the log, `083ec8a` the monitor's command, `7d364a9` the
cycle clock's rule, and this section's commit).

1. *The interface* is 25.3's `uam_slot_change`. Beside it `uam_slot_asked`: a change asked for and not
   entered yet. A second one before the first has entered takes its place and keeps its tick; a
   request of the run's that stands is left standing, and one for the same tick is made first.
2. *How it enters.* With a recorder and without one alike: at the tick after the one its machine's
   clock shows when it is asked for, from a host timer of the class `UAM_TIMER_ORDER_INPUT`, so
   as the last thing of that tick; on a cycle clock at the first instruction boundary at or after
   it. No snapshot holds it, a restore drops it. A machine asleep in a world of several has no
   armed timer for it (the others may have run past its clock): the world wakes the machine as
   for a console's input, and it enters the tick after the time it is woken at. A world run that
   ends first, or a window access that brings the machine forward, does the same.
3. *The log.* Every slot of the world is a source of class 16, watched or not; a change is an entry
   of tag 3 at the tick it was made at, one that changes nothing too. Its place,
   `replay/slot:NAME`, is written once it has entered something, after the streams' places in the
   order of the sources, whichever changed first. A replay enters it from the timer its streams'
   entries use. A change asked for after `uam_recorder_end` enters and is in no log.
4. *Refusals.* 25.9's for threads holds for a world whose runner is the threaded one, between its runs
   too. Beside it: a machine whose replay follows its log (one that diverged takes changes
   again), a recorder told to stop its input, a world not sealed, a device that is no occupant. A
   replay refuses a slot the world lacks, one missing in the log, an occupant of another name at
   the entry's number, and a change that stands when it begins.
5. *The monitor.* `slot [[MACHINE/]NAME [OCCUPANT|-]]`; the reply is `tick: N`, or `tick: wake`. It is
   input, not a write: made and logged while recording; during a replay it ends the replay as
   diverged (`uam_record_tool_input`), then is made.
6. *Found on the way, fixed* (`f946d99`): in a world of several, a machine that waits with
   nothing armed read its host input at the time it had fallen asleep at when a bounded run ended
   or a cross wire's change woke it. The input entered behind the others, what it did in answer
   reached them late, and the replay's digests differed: about one in some hundreds of the
   recordings of that shape in `test_record`, once its sleeper really slept. No slot is needed.
   Such a machine now waits on first, no further than what is armed on it and than a message can
   still reach it, and the host is not looked at in that stretch
   ([`docs/world.md`](docs/world.md)).
7. *A change on a cycle clock* (25.18's open point, settled by `test_plug`): `--plug`'s timer for tick T
   fires at the first instruction boundary at or after T - 1, and the request it makes is carried
   out at the next. So the change is made at T where an instruction ends at T - 1, and one
   instruction late where one spans both ticks. It is the same in every run: interpreter and JIT,
   cut at every tick, resumed from a snapshot at any, recorded and replayed. The exact tick is
   checked on one hart; for two harts in rounds and for a bus-timed hart, that it is not before T
   and the same everywhere.
8. *Tests.* `test_slot`, `test_record` (hands and guests change slots at every shape; a log its recorder
   wrote cut anywhere and with every byte changed), `test_plug` (new), `record-tools`, `world-monitor`.
   Six planted faults were each caught: the change a tick late on replay, the entry left out of
   the place on either side, the monitor's change made as a request, and item 6's two halves put
   back (these two only by `test_record 1000`, which is run by hand).
9. *Gates.* The full suite 850 (`plug` is the new one) and the one expected failure; the repeat sets,
   `slot`, `world`, `kept`, `places`, `cut`, `fuzz`, `threads-long` and `test_record 1000` without a
   failure; the generated code identical to `3cb9d5c`'s and the base set's differences those
   before S3, `rv32-slot`'s new row apart; against `a98899c` the base set is identical; skills 198.
   An entry costs a recorder 21.2 ns over a plain one (median of five runs, load below 3, bar 30).
   No bar of the world bench missed. The tests this stage touched are clean under the address
   and undefined-behaviour sanitizers, `test_record` and the world's under the thread sanitizer.

**S4** (2026-12-29, ABI 98, snapshot format 6, record log format 4; commits `472f62f` the bus, its
test devices and rows, `1f8989c` `--trace i2c`, `bcdb162` the bench, and this section's commit).

1. *The interface* is 25.4's, in `include/uam/i2c.h`. Beside it: `UAM_I2C_POSITIONS_MAX`, 64, the
   most positions a bus takes (a mask of 64 bits holds the selected ones), and an observer of
   the calls for tools (`uam_machine_add_i2c_observer`), as slots have one.
2. *What 25.4 left open*, settled so: the address is cut to 7 bits before it is offered; a write in
   a transaction that reads, and a read in one that writes, reach no target (not acknowledged,
   0xFF); a target that did not acknowledge a byte is still selected; a stop goes to the selected
   targets alone, and to nobody when none is; a start nobody acknowledges ends the transaction
   before it. A reset, and the bus's own `detach` (a bus may be in a slot itself), end a
   transaction without a stop.
3. *The positions* (`src/include/uam/positions.h`, `src/machine/positions.c`) are the needing ends
   `t0`.., their references, the mask, the walk over the joined ones of a mask, the save, the
   restore with its check of the count, and the monitor's lines. They know no I2C: S5 gives its own
   port type and its own `moved`.
4. *A slot at a position.* A reference alone does not show that its target left and came back
   between two calls, or that two occupants were exchanged. So a slot tells a needing end that asked
   (`uam_port_watch_`, the core's own) when a change in the run moves what it is joined to; the bus
   clears the position's bit. What comes in hears nothing before the next start; the other selected
   targets go on. Sealing and a restore tell nothing: the record holds the bit. S5 needs the same
   call, for a target put in where the select is up.
5. *The record:* the count of positions, the selected ones, the direction. A bus of another count
   refuses it. The bus arms no timer; a snapshot falls inside a transaction wherever the
   controller's time lets it.
6. *Tests.* `test_i2c`; `i2ctest.c` on `rv32-test -o i2c=1` (`pair-test` takes `-o M/i2c=1`), whose guest
   changes the slot inside transactions: rows in the snapshot, identity, cut and cycle tables,
   the suite `i2c`, restore-repeat rows begun between two transactions and inside one, and
   `i2c-run`. The memory's last 16 bytes are read-only, so that a byte refused is seen.
7. *Figures.* `regbench`, on a quiet host (load 1.0), the same in three runs: a byte read costs
   12.1 ns over the bus and 10.4 ns with the memory built into the controller, a byte written 12.2
   and 10.5: 1.7 ns a transfer (bar 20). A start costs 15.1 ns with one target and 20.1 to 20.4 with
   eight, 10.1 to 10.3 built in.
8. *Gates.* The full suite 865 (15 new rows) and the one expected failure; the repeat sets with the
   I2C rows, `slot`, `world`, `cut`, `kept`, `places`, `threads-long`, `fuzz` and `test_record 1000`
   without a failure; the generated code identical to `3cb9d5c`'s but for the new rows
   `rv32-slot` and `rv32-i2c`; the base set identical to `a61e129`'s but for `rv32-i2c`; skills 198;
   no bar of the world bench missed. gcc and clang build without a warning; the I2C and slot suites
   clean under the address and undefined-behaviour sanitizers, `i2c-run`, `slot-run` and `threaded`
   under the thread sanitizer. Nine planted faults were each caught, among them an address match
   left out, a byte refused turned into one acknowledged, the selection not saved and a target
   still reachable after its slot emptied.

**S5** (2026-12-29, ABI 99, snapshot format 6, record log format 4; commits `e2c6849` what a reset of
an I2C bus alone does, `8f98d4e` the bus, its test devices and rows, `74cde23` `--trace spi`, `80cef76`
the bench, and this section's commit).

1. *The interface* is 25.5's, in `include/uam/spi.h`. Beside it: `UAM_SPI_POSITIONS_MAX`, 64, and an
   observer of the selects and words for tools (`uam_machine_add_spi_observer`), as the I2C bus has.
2. *What 25.5 left open*, settled so: what is above `bits` is cut from what is sent and from what
   comes back, so "all ones" is as many as were asked for; a call for no bits or for more than 32
   reaches no target and gives 0xFFFFFFFF; the mode is cut to two bits; a target may leave `select`
   out; one that has nothing to send returns ones, since the bus takes the AND. A select nothing
   is wired to is 0.
3. *A slot at a position.* The mask holds the levels of the select lines, whatever is at their
   positions, so a change of a slot leaves it alone: what goes out is reached no more, its
   reference being cleared, and is told by its `detach` and not by its select; what comes in under
   a select that is up is told so by the bus, from the positions' `moved`, after its reset and
   before any word. It hears the words from there on as the first of a frame of its own: a word
   under way in the controller at the change is one of them, whole, since a word is a call made
   when it is done. The positions code is S4's, unchanged.
4. *Resets, for both buses* (the point S4 left in 25.18). 16.9 rules: a domain's reset touches what is
   under it and nothing else. So a bus reset without its targets tells them nothing. The I2C bus
   forgets its transaction, which is its own record, and the targets end theirs at the next start,
   which all of them see. The SPI bus has no reset op: its record is the levels of lines, which are
   their drivers', so a select that stays up selects on, and a controller whose reset lowers its
   selects tells the targets by that. A target reset alone stays selected on either bus and is not
   told again; what it answers then is its own. No code of the I2C bus changed: both headers
   state the rule and both tests hold it.
5. *A select up before the world is sealed* is in the bus's record and is told to nobody: wires are
   carried out before joins. A target's reset leaves it as if just selected, so nothing is missed.
6. *The record:* the count of positions and the levels of the selects. The bus arms no timer; a
   snapshot falls inside a frame wherever its select is up. A restore tells the targets nothing.
7. *Tests.* `test_spi`; `spitest.c` on `rv32-test -o spi=1` (`pair-test` takes `-o M/spi=1`), whose guest
   sends words of 8, 16 and 32 bits to one memory or several at once, selects one of them by a
   pin of another device (the output `hold` of the slot's control) and changes the slot under a
   select: rows in the snapshot, identity, cut and cycle tables, the suite `spi`, restore-repeat rows
   begun between two frames and inside one, and `spi-run`, which checks in the trace that the slot
   is reached exactly while its select is up and something is in it.
8. *Figures.* `regbench`, medians of five rounds at a load of 1.6 to 1.9: a byte read costs 12.4 ns over
   the bus and 10.1 with the memory built into the controller, a byte written 12.4 and 10.3, 32 bits
   read 14.7 and 11.6: 2.1 to 3.1 ns a word (bar 20), with one target on the bus or eight. A select
   put up and down again costs 22.1 ns and 19.1 built in. The I2C bus's figures are those of the
   binary built before S5, run in turn with it, within 0.2 ns.
9. *Gates.* The full suite 880 (15 new rows) and the one expected failure; the repeat sets with the SPI
   rows, `slot`, `i2c`, `spi`, `world`, `cut`, `kept`, `places`, `threads-long`, `fuzz` and
   `test_record 1000` without a failure; the generated code identical to `3cb9d5c`'s but for the new
   rows `rv32-slot`, `rv32-i2c` and `rv32-spi`; the base set's differences the 14 files of before beside
   those three rows; skills 198; no bar of the world bench missed. gcc and clang build without a
   compiler warning; the SPI, I2C and slot suites clean under the address and undefined-behaviour
   sanitizers, `spi-run`, `i2c-run`, `threaded` and two of the cut rows under the thread sanitizer.
   Thirteen planted faults were each caught, among them the selects not saved, a word handed to a
   target not selected, a target still reachable after its slot emptied, one put in under a select
   and not told, and the reset rule broken four ways.

**S6** (2026-12-29, ABI 100, snapshot format 6, record log format 4; commits `e46c3e0` one request
code for a slot and a drive, `4cdac1c` the memory store, `8817c75` the base, its test device and
rows, `ef26609` the monitor's `medium`, `fb6c298` `--medium`, `3561262` the recorder's test,
`ca76354` the bench, `d7bf1fc` a sleeping machine woken once, and this section's commit).

1. *The interface* is 25.6's, in `include/uam/media.h` and `blockdev.h`. Beside it, for tools:
   `uam_media_name`, `_count`, `_at`, `_find`, `_waiting`, `_pending`, `_asked`,
   `uam_machine_next_media` and `uam_machine_find_media`. The struct's one field points to the
   library's part, which the machine lists and frees; `uam_machine_remove_device` refuses a device
   with a drive.
2. *One request code.* `src/machine/change.c` holds what 25.8 rules for a change, the run's and
   the one from outside; `slot.c` and `media.c` give it the switching. The recorder, the replayer
   and the turn runner know neither slot nor drive, only a change of a class; `--plug` and
   `--medium` are one instrument, and a snapshot is resumed with the same ones of both.
3. *What 25.6 left open about a request*, settled so. A refusal is the call's status, and `done`
   is not called for it: nothing in (`UAM_ERR_FAULT`), no sectors or some beyond the medium
   (`UAM_ERR_INVALID`), a write to a read-only medium (`UAM_ERR_ILLEGAL`). One accepted completes
   once, at the later of its own latency and the request before it. All due at a tick complete in
   one firing, so no change falls between them. A reset cancels requests by the device's own reset
   (`uam_media_cancel`) and leaves the medium and a change asked for as they are.
4. *A change:* the medium comes out, what waits fails in order with nothing in, the new one goes
   in, `changed` is called. To the medium already in: nothing at all. A device parked in a slot
   has its media changed and is not told; an occupant whose `detach` leaves a request waiting is
   named as one that leaves a timer is.
5. *The record* differs from 25.6 in one point: a drive that declares several media always writes
   which is in, not only when it is not the one of sealing. A reader could not tell the two forms
   apart otherwise, and nothing is bound to such a record. With one medium, in, and nothing
   waiting, it is the store's own bytes, as specified. A restore refuses media of other names or
   order.
6. *The log:* a drive is a source of class 17, `DEVICE.DRIVE`. A drive is no brick, so the brick
   lists do not show one added: a replay of a log of format 4 refuses a world with a slot or a
   drive that the log does not name (`the drive disk0.a of machine main is not in the log`).
7. *Tests.* `test_media`; `disktest.c` on `rv32-test -o disk=1` (`pair-test` takes `-o M/disk=1`):
   rows in the snapshot, identity, cut and cycle tables, the suite `disk`, `restore-repeat-disk`
   begun at rest and with a request under way, `disk-run`; `test_record`'s worlds have drives;
   `record-tools` and `world-monitor` change a medium. No trace: 25.13 names none.
8. *A defect found on the way*, S3's: a change asked of a sleeping machine in a world run without
   a host loop marked the machine's run, and only a host poll took the mark, so the runner woke it
   without end. The runner takes it now where no poll does (`d7bf1fc`).
9. *Figures.* `regbench`, a request at latency 0 made in the write of a command register, to a
   store in host memory, best of ten at a load of 0.4, three rounds: a sector read costs 23.3 to
   24.2 ns through the base, and 24.9 to 25.4 by a device's own call into a buffer and on from
   there; a sector written 20.0 to 20.2 and 17.8 to 18.2; four sectors read 52.5 to 53.0 and 52.3
   to 57.0, written 41.6 to 44.3 and 38.1 to 51.1. So a read is within the bar on its own and a
   write is 2 ns, 11 to 13 %, over the bare call. **The bar** is set against the device S6b
   converts: its sector goes through the DMA controller a byte at a time, which with the store's
   call costs 4.1 to 4.3 us, and 2 ns of that is 0.05 %. A device that reads straight from the
   store into its own window saves the base's buffer: 16.7 ns against 23.3. *S6b measures the
   converted controller itself.*
10. *Gates.* The full suite 895 (15 new rows) and the one expected failure; the repeat sets with
   the disk rows, `slot`, `i2c`, `spi`, `world`, `cut`, `kept`, `places`, `threads-long`, `fuzz`
   and `test_record 1000` without a failure; the generated code identical to `3cb9d5c`'s but for
   the new rows, `rv32-disk` the fourth; the base set's differences the 14 files of before beside
   those four rows; skills 198; no bar of the world bench missed. Fuzz throughput without a disk
   level with a binary built before S6 run in turn with it (medians of eight, within 1.1 % and
   inside that binary's spread against itself); a disk placed and not written to costs 0.1 to 0.2
   us an execution. The recorder's cost an entry 21.2 ns (bar 30), as before. An image file's read
   of eight sectors measured 1.9 % slower (503 ns against 494, most of it the host's call), the
   overlay's level. gcc and clang build without a compiler warning; the tests added and touched
   clean under the address and undefined-behaviour sanitizers, `disk-run` with its threaded world
   among the seven run under the thread sanitizer. Twelve planted faults were each caught, one of
   them only after a test was added for it, which found the defect of 8.
