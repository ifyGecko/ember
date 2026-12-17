# REDESIGN: a framework of bricks

Status: steps 1 to 5 of section 12 are done (2026-12-06, 2026-12-08, 2026-12-10,
2026-12-13 and 2026-12-15): the cache fixes of the default hart; the model of section 4,
which is what the tree is built on; the contracts of every kind, section 16; the register
tables and the software float core, section 17; and kept caches, several translations per
pc and the refill path, section 18. Sections 4.5 to 4.10 describe the model as it landed,
sections 16, 17 and 18 the contracts, libraries and caches as they landed (16.12, 17.23
and 18.7 say how). Step 6 is specified (2026-12-14), section 19, and not yet built.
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
| number of host threads | always (new; rule 9) |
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
  modelled.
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
  `reset` op.
- **Topology is fixed when the board is built.** No hot-plug path exists.
- **The tools address one machine:** runner, monitor, gdb stub, rules, guards, traces.
  They name its harts and spaces (16.9). Fuzzing is refused on hubs.
- **The core was written for one thread,** but next to nothing in it is process-global any
  more: two machines run on two host threads today (`tests/unit/test_threads.c`; 5.8 lists
  what is left). One machine is still one thread.

Speed:

- **No vectors or native float in the IR.** The `V` and `F` opcode ranges are reserved, not
  defined. Float and SIMD go through `HELPER`: a C call with spills, opaque to the
  optimiser. Helper-heavy guests run at about half the speed of the others.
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
  slice, but the clock still runs at the others' pace.
- **A software data-TLB probe per access,** and a count per instruction.

Generic work a board author repeats today:

- no declarative register tables (planned in `docs/architecture.md`); since step 4: `uam/regs.h`
  (section 17);
- peripheral buses: PCI, ATA and links only;
- no video, audio or controller backend (the VGA renders into a buffer nothing shows);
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
| **runner** | who executes when, on which host threads | the world's turn runner (`uam_machine_run`, `uam_world_run`), which holds the host loop (`uam_host`) | 5.8 |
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
reaches a hub in another process (`uam/host.h`, the runner's `--link`).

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
/* UAM_NEED_DETERMINISTIC, UAM_NEED_RESTORABLE, UAM_NEED_SNAPSHOT, UAM_NEED_ONE_MACHINE */
```

The rules the tree had before the model, each a fit rule or a requirement now and each
with a test that the refusal fires and names its bricks (`tests/unit/test_seal.c`):

| Rule | Where |
|---|---|
| a snapshot needs every stateful brick to have `save` and `restore` | `UAM_NEED_SNAPSHOT` |
| fuzzing needs every store to be restorable | `UAM_NEED_RESTORABLE`, over `uam_machine_note_unrestorable` |
| fuzzing needs one machine | `UAM_NEED_ONE_MACHINE` |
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
step 8. Its header gains the list, and the file's version becomes 2. Version 1 files are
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
| **stepped interpreter** | runs an instruction as its bus cycles, every device synchronised at each (5.4, tier C's last resort) | very slow; small machines only |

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
| **bus timing** | C | on a cycle clock: each bus access at its own cycle, stall cycles from devices, interrupts sampled at the CPU's sample point | more exits from translated code around device accesses |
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
  wait state, a DMA that steals cycles). Ignored on an instruction clock.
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
  lock. The threaded runner replaces that path.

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
| **pacer** | virtual time held back to the host clock; today's `--realtime` | only with an input log (5.9) | waiting |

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
  `--quantum` instructions per hart, in hart order, round after round. Nothing below may
  change which interleaving that is.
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
  volatile overlay is saved with a snapshot, and a board names what a restore cannot undo
  (`uam_machine_note_unrestorable`), which the fuzz harness refuses.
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
| **video** | a frame of pixels at a virtual time; the backend shows or records it | output only |
| **audio** | samples at the device's rate; the backend resamples to the host's | output only |
| **input** | controllers, keyboard, pointer | through the recorder |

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
`x86_f80.c` is gone.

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
| speculative hart runner | a cycle clock on its machine | |
| bus timing | a cycle clock; an ISA module that marks access offsets | a host-mapped space on pages a device watches |
| stepped interpreter | a cycle clock | the region tier on the same hart |
| region tier | a block-translated hart | |
| host-mapped space | regions of whole pages with an 8-bit address unit | guards, redzones and the uninitialised-read check on that space; fuzzing |
| kept caches | an ISA module that keeps (`isa->keeps_scopes`): x86-64, classic PowerPC, MIPS | |
| tagged caches | an ISA module that supplies an address-space id | |
| shared translations | harts of one ISA and one model | |
| a hart whose ISA emits a profile | a backend and passes that know the profile | |
| free runner | | fuzzing; snapshots |
| pacer | | fuzzing, unless a recorder is placed |
| live backend | | fuzzing, unless a recorder is placed |
| cross-machine wire, port, shared region | a latency of at least one tick | |
| a brick plugged after sealing | a slot of its kind, declared before sealing | being reached by pointer |
| parked hart | to be placed before sealing | |
| persistent store | | fuzzing |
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
  test ROM where one exists), and bus-timing offsets against the stepped interpreter.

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
   for it. **Specified** (2026-12-14), section 19; step 5's stage 0 built the instruments
   it uses.
7. **V and F profiles** (5.2), interpreter and both JITs. Independent of threading.
8. **Boards of several machines** (5.7): shared regions and cross-machine wires under the
   turn runner; the tools on several machines; fuzzing such a board.
9. **Threaded runner** (5.8): atomic grants, the determinism tester.
10. **Bus timing** (5.4) with the stepped interpreter as its reference; video, audio, input
    and the recorder (5.9).
11. **Peripheral buses, storage, device bases** (6.2 to 6.6), as boards ask; **slots and
    hot-plug** (5.1) with region add and remove, after in-machine ports.
12. **Shared translations, translations by content, host-mapped spaces** (5.2, 5.3); scale
    (section 9). **Q profile and word-addressed regions** with the first DSP ISA.
13. **A prototype of the speculative hart runner,** then a decision.
14. **Region tier** (5.2).

New ISAs (3.2) are separate pieces of work that can start now that step 3 is done.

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
- Shared regions between machines: is an owner answering timed requests enough, or do some
  boards need versioned pages so the owner can run ahead of a reader?
- How small can the V profile stay and still cover SSE, NEON, AltiVec and a vector-only
  ISA?
- Which host instructions are bit-exact for which guest float modes (x87, a non-IEEE vector
  mode, single precision without denormals)?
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
- Bus timing: how many real machines need the stepped interpreter, and is the offset
  scheme's interrupt sample point enough for the rest?
- How does the fuzz harness treat a board of several machines: every machine restored, or
  one under test?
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
made. The last is still so (a second kind of clock is step 6's).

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
  effect arrives with the cycle clock (step 6).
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
  heads each with `cpu N:`.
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
  machine prefix.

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
binary128, paired single, decimal, the x87's BCD (FBLD/FBSTP stay `#UD`) and the IEEE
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
  `0x23bfe03ec4b7035c` (F7). `fpbench` (`tests/bench/fpbench.c`) times each operation.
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

**FBLD and FBSTP** stay `#UD`: not built.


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

**The register library**

- The fast path (17.13) serves no array, window, bank, alias, read-to-clear or
  self-clearing register, no constant without storage, no narrow or lane access to a
  wider register, no `write_masked` access and nothing through `uam_regs_access`, and no
  table without a direct map. Decision 7 left these on the engine; a speed pass is what
  a full table device on a hot path would need first.
- A generated save or restore lost to hand code on every device measured (17.13); not
  profiled. The plan moves each field of a run through a byte loop (`put_le`/`get_le`)
  into or out of one `uam_state_put_raw`/`uam_state_take` block. A group cannot hold
  fields of two strides in one repeat, so the i8237's and the PIC32 controller's records
  cannot be written as items.
- A save plan is compiled for every table that is not names-only, also when the device's
  brick names its own save and restore: memory and creation time spent for nothing on
  every stock device.
- The table checks and index cost start-up time (about 1 % of a `-n 1` run of
  `x86_64-ref` and `rv32-ref`, 30 us of an 8051 run); not profiled.

**Devices**

- Done (`1730001`, ABI 55, 2026-12-13): a PCI function model names its own configuration
  registers through an optional `const struct uam_reg_table *names;` appended to
  `uam_pci_func_ops` (`include/uam/dev/pci.h`), names-only, merged by the CAM and ECAM
  with the function's name winning the bytes it covers, checked by `uam_pci_register`
  (17.11); `q35_mch` in the skills names its registers. Proposed in R7.
- acpi_pm: when a board's layout makes blocks overlap, the later block is left out of the
  table (no names, no peek there); a layout with no block at all gets no table (no
  names, no peek, no listing).
- Names that cannot be given because the register an access reaches depends on state the
  access itself moves (17.16's "not named" column): naming by the written value, or
  before the access, would be a new rule of the `regs` op.
- The quirks of 17.12 are kept as they were.
- ahci: `uam_ahci_attach` keeps a hand-written port reset beside the table's reset hook,
  so a port's reset values are stated twice.
- The device pins hold every device's behaviour as it was before step 4; none was
  checked against its manual in step 4.

**Float, per ISA**

- Xtensa: whether ULT.S and ULE.S are quiet (the code raises V on a NaN operand, as the
  ordered compares do) is unsettled without the ISA reference manual. No identity row
  runs the Xtensa FPU: the LX6 and LX7 self-test images need toolchains the build machine
  lacks, and the big-endian board has no row.
- PowerPC: fres and frsqrte keep the module's formulas (a correctly rounded reciprocal;
  the reciprocal of the rounded square root, two roundings), inside the architecture's
  bound but not a processor's estimate tables; the non-IEEE mode (NI) is not modelled.
  `tests/unit/test_ppc_fpu.c:321` calls `rng()` twice in one expression, whose order is
  unspecified, so its golden file depends on the compiler's choice.
- MIPS: FCSR.FS flushes subnormal results only; whether it also flushes subnormal
  operands is unsettled without the MIPS32 manual.
- SSE: RCPPS/RCPSS/RSQRTPS/RSQRTSS round their estimates in MXCSR.RC, which the manual
  says does not affect them (the results are inside the error bound); UE for an exact
  tiny result with UM clear follows the masked rule; DAZ is applied to the conversions
  to integers, not checked against a processor; LDMXCSR raises no #GP for reserved bits.
  #XM is not delivered (decision 6).
- x87: C1 is left as it was when PE is not raised; `fpu_ip` is never set and `fpu_dp` is
  set by every memory form; FBLD and FBSTP are `#UD`; a partial FPREM/FPREM1 reduces by
  63 places, not checked against a processor's partial remainders; an unmasked UE is reported
  as masked and #MF is not delivered (decision 6). The transcendentals apply no precision
  control, reduce with the mathematical pi rather than a real x87's 66-bit pi, and were
  checked against exact references, not against a processor.

**Tests and tooling**

- `-Dbuildtype=release` fails to build under `-Werror` (format truncation) in
  `src/machine/seal.c`, `src/machine/snapshot.c:1408` and, since R1,
  `src/core/regs.c:730`.
- `rv32-mips-gdb` failed once during R7 and passed when run again; not investigated.
- `skills/tests/run-tests.sh` was seen to stop silently after a failure, without its
  summary line; not investigated.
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

**The data TLB and the keep**

- `dtlb_fill` (`jit.c:81-120`) translates each access a second time: the bridge's access
  (`jit_br_load`, `jit.c:184-197`, and the store's twin) has just translated it through
  `uam_execops_load`, and the fill translates the same address again to learn its page,
  shift and scope. A fill that took them from the access would save a walk-cache lookup
  (or an ISA walk) per fill on every hart.
- The x86 full changes that do not call `x86_tlb_flush` leave the region table as it was:
  the startup IPI, A20M, the SMM_FEATURE_CONTROL MSR, the SMRR MSRs,
  `uam_x86_set_smm_map`, `uam_x86_preset_amd_smm` and `uam_x86_set_smm_confine`
  (`x86_system.c:657`, `:716`, `:982`, `:993`, `:1042`; `x86_msr.c:382`, `:391`). Reset and
  INIT empty it with the rest of the state. Harmless: a full change keeps no entry, so no
  answer is wrong, but the stale regions keep their slots and are path-checked at every
  CR3 load until a walk-cache flush.
- The run loop's full data-TLB flush when a page becomes a code page (`run.c:743-750`)
  empties a kept hart's data TLB with the rest: a JIT write entry of that page is all that
  must go.
- `keeps_scopes` is asked at the fit step of sealing (`seal.c:389-394`), before the seal
  ops run and the model is fixed: an ISA whose answer depends on what a seal op settles
  would answer for the model as it was before it.
- A scoped change leaves `xlate_tables` set (no entry records where its answer came from),
  so a restore after one drops more than it must.
- `dtlb-kept` counts the entries left in the sets a change visits; the entries of sets it
  skips are kept and not counted.

**What no image tests**

- PAE paging on a kept x86 hart is tested at the translate level in `test_keep`, and by
  no operating-system image (`os-x86.S` runs 4-level paging); 32-bit paging the same.
- A multi-hart kept MIPS board is untested: `os.c` runs one hart, and `test_keep` runs
  several kept harts only on PowerPC (`tlbie` on four).
- The AArch64 host was checked under user-mode emulation only (18.5): no timing of any
  stage on that host.

**Tools**

- The skills tests need about 2.5 GB in an empty `TMPDIR` (at 2.2 GB four failed); the
  machine's `/tmp` has no more than that free.
- `tools/identity.sh` cannot mark a row as new: when a stage adds a row its REF cannot
  run (a kept row before the brick existed), the gate reports that row's files as
  different, and the reader must tell them from a real difference.

**Left by choice**

- Shared-code h8 is 0.6 to 0.9 % slower since stage 4 (18.6), most likely the bucket walk
  before a revalidation.
- Stage 2's refill rule costs MIPS h4 1.3 % placement-averaged, likely `tlb_match` over
  the 16 entries for both new pages before every write (18.6).
- A kept PowerPC hart may run old code after a page-table edit that skips `tlbie` and is
  followed by a write of another segment register (stage 9's links, 18.9), as decision 1
  allows for data; an x86 kept hart may likewise after an edit of a global PTE with no
  INVLPG.
- A kept MIPS hart pays about 2 % where switches are rare (orig 1.020, m4 1.017), so the
  brick pays only on a busy multi-process guest; a kernel that maps itself non-global on
  x86 (kpti) keeps nothing.
- Tagging, x86 PCID and `INVPCID`, Book E, ARM, AVR32 and Xtensa keeps: not in step 5
  (18.1), each with its condition.

---

## 19. Step 6: the cycle clock

Section 5.4 says what a clock is and why a cycle clock; 5.6 says what stall cycles are;
5.8 what the runners promise. This section says what will be written for step 6 of
section 12, as section 18 does for step 5. It was written on 2026-12-13 from the tree at
`3f173bb` (ABI 55) and an inventory of time, counting and cost in it (every clock, timer,
deadline, limit, wait site, consumer of the instruction count, and the hot paths of the
interpreter and both JITs); the user accepted every recommendation on 2026-12-14, and the
decisions, which the text cites as decision 1 to 8, are in 19.21. It replaces 5.4, 5.6
and 5.8 wherever they differ; 19.19 names each place. File and line references are to
`62dfb2c`, the tree step 5 left (ABI 58, section 18); the code they cite is as it was at
`3f173bb`, where only its lines moved.

### 19.1 What step 6 covers

**In step 6:**

- **Instructions and time apart.** `cpu->icount` stays a count of instructions on every
  hart. A hart on a cycle clock counts its own time beside it, in cycles, and only time
  is what its deadlines, timers and devices see (19.2).
- **A cycle clock per hart:** a clock brick a hart advances by the cost of what it runs,
  derived from the machine's root clock by a ratio (19.3, 19.4).
- **Costs:** a static cost on every instruction marker and one new IR op for a cost
  known only at run time (a taken branch, a skip, a page crossing), emitted by lifters
  only for a hart on a cycle clock (19.5; decision 5).
- **Both JITs and the interpreter** charge costs and stop a block exactly where they stop
  it today, in time instead of instructions (19.6, 19.7).
- **Idle and spin skipping per hart** (19.8), and per-hart time on a machine of several
  harts under the turn runner, after the checkpoint (19.9; decisions 1 and 2).
- **`uam_device_stall` takes effect** on a cycle clock (19.10; decision 6).
- **The clock tree:** nodes with a parent, a multiplier, a divider and a gate, on any
  machine, changed at run time with every pending timer below rescaled exactly (19.11;
  decision 7).
- **Cost tables** for the five 8-bit families, whose documents give a cycle count per
  instruction, the proving set first; their reference boards stay on the instruction
  clock and opt in to a cycle clock (19.12; decisions 3 and 4).
- **A unit-cost cycle clock:** per-hart time at one cycle per instruction for any ISA,
  the honest brick for cores whose cycle count is a fiction (5.4).

**Not in step 6**, each with the step that owns it:

- Bus timing: a cycle offset per access inside an instruction, interrupts sampled at a
  marked cycle, wait states of a region, a DMA that steals another hart's cycles, the
  stepped interpreter (step 10). Step 6 leaves the hooks step 10 needs (19.10).
- The threaded runner and the atomic publication of a machine's clock and promise
  (step 9); 19.8 says what a cycle machine will publish, so nothing is rebuilt.
- The speculative hart runner (step 13); 19.9 states the properties it relies on.
- Cycle tables for out-of-order or deeply pipelined cores (x86-64 and the 32-bit ISAs):
  they get the unit-cost cycle clock only (decision 3).
- Baud timing of serial ports, power domains, PLLs beyond multiplier, divider and gate, a
  node gating a hart's own clock, widened spin detection (the TODO at
  `src/exec/spin.c:192-201`), per-hart time across machines (the link subsystem joins
  machines' clocks, unchanged).

**Order against step 5** (decision 8). Step 5 landed first (section 18, 2026-12-15). Its
stage 0 built the instruments the two share: the emitted-code check (`--jit-code`,
`tools/identity.sh code`, `83f2be1`, `3dd64af`) and the `--stats` counters of translation
changes (`532ed87`); this step's C0 starts on a tree that has them and builds neither
again. The two steps touch different code (step 5 the translation cache, the data-TLB
fill, the link epoch and the MMUs; step 6 the clocks, the run loop and the IMARK's
emission); this step's stages land one at a time, each gated against the commit it starts
from.

**Three rules hold in every stage, beside those of section 1:**

- **Nothing on a hot path moves for a hart without a cycle clock.** Its IR, the JIT's
  emitted code for it (the same bytes, checked by the emitted-code check of 18.5 on every
  gate row, 19.15), the interpreter's per-op loop and the run loop's per-block work gain
  no instruction and no indirection. Every choice between the two clocks is made when a
  block is translated or when a hart is sealed, never per instruction.
- **No signature of a device's `read`, `write`, `write_masked`, `peek` or `sync`
  changes.** A device counts the cycles of the clock the board joins it to; the stock
  devices on the 8-bit boards need no code change to count cycles (19.12).
- **The state stream of default bricks stays byte for byte,** and the snapshot format's
  version does not move. New records appear only on a machine that holds a cycle clock
  or a clock node (19.13).

Opt-in: a board that places no cycle clock and no clock node runs today's ember, by
construction and by the gate.

### 19.2 The model: cycles, instructions and time

**What a cycle is.** The unit in which the CPU model's own documentation states its
instruction timings: a machine cycle of twelve oscillator periods for the classic 8051, a
system clock for the pipelined 8051 model (`cip51`), a T-state for the Z80, a clock for
the AVR and 6502 cores, an instruction cycle (four oscillator periods) for the 8-bit PIC
cores. A hart's cycle clock runs at the rate of that cycle; the board derives it from its
oscillator with a divider (19.3). A cost table is in these units, so it is a transcription
of the manual and nothing else.

**Three counts.**

| Count | Where | Unit | Who advances it |
|---|---|---|---|
| instructions | `cpu->icount`, every hart | instructions (IMARKs executed, as today, `include/uam/cpu.h:222`) | every hart, on either clock |
| a hart's time | `cpu->cycles`, a hart on a cycle clock | cycles of its clock | that hart alone: costs, stalls, idle catch-up |
| the machine's timeline | the machine's clock (the root) | root ticks | on an instruction clock as today (`now = icount + idle`, `src/include/uam/sched.h:52`); on a cycle machine, the time of the running hart, or the point every hart has reached between slices (19.9) |

On the **instruction clock** nothing changes: time is the instruction count plus idle
ticks, one clock follows the running hart (`run.c:193-198`), and `cpu->cycles` is not
read.

On a **cycle clock** `icount` keeps counting instructions and stays the unit of everything
that counts instructions today: `-n`, the fuzz budgets and "instructions per exec", the
`@ICOUNT` and `--trace-after` origins, trace and history stamps, gdb and monitor steps,
`minstret`, MIPS Random, and the "no instruction in between" checks
(`hook_fired_icount`, `last_fetch_fault_icount`, `stall_icount`, x86 SMM `io_icount`).
Time is `cpu->cycles`: what the hart's deadline check compares, what its clock's
`uam_clock_now` returns, what devices on its clock count. 19.14 lists every consumer.

**Costs are at least one cycle.** A static cost is 1 to 4095; a dynamic cost adds 0 or
more. So time strictly increases with every instruction, and an instruction limit can be
turned into a time bound (19.6): L cycles of budget run at most L instructions.

**Units when rates differ.** Every clock counts its own cycles; the timeline counts root
ticks. A clock X other than the root has an exact ratio to the root, `r = num/den` (the
product of the multipliers over the product of the dividers on its path, reduced), with
`r <= 1`: the root is the fastest clock of its machine (a fit rule and a run-time
refusal, 19.11), so every cycle edge of every clock falls on a distinct root tick and
every event lands exactly. Since the last change of its ratio (its epoch: root tick `t0`,
count `c0`):

```
count_X(T) = c0 + floor((T - t0) * num / den)     cycles of X completed by root tick T
tick_X(c)  = t0 + ceil((c - c0) * den / num)      the first root tick at which X reaches c
```

The two are exact inverses (`count_X(T) >= c` exactly when `T >= tick_X(c)`), computed
in 128 bits, with no remainder carried and so no drift however often a rate changes. A
hart on cycle clock H stands at timeline tick `tick_H(cpu->cycles)`; a hart's count is
its own and is never recomputed from the timeline. With `num = den = 1` both are the
identity and the run loop takes no multiply (19.6).

**Exactness.** Integer arithmetic only, every conversion in one direction rounded one
way (a deadline up, a count down), every quantity a function of guest state. Nothing in
19.6 to 19.11 depends on how a run is cut, on the backend, on the host or on host time.

### 19.3 The clock header: `include/uam/clock.h`

What a board sees. `uam_clock_now`, `_arm`, `_cancel`, `_next`, `_set_hz` and `_hz` keep
their signatures and, on an instruction clock, their behaviour.

```c
/* ---- The root: the machine's clock (uam_machine_clock), as today ----
 * Its rate is set before sealing (uam_clock_set_hz). It is the machine's timeline. Its
 * type is "instruction-clock" unless a hart of the machine counts on a cycle clock;
 * then sealing makes it a "timeline" (19.4). Every other clock below is derived from it. */

/* ---- Clock nodes: a derived clock, on any machine (5.4's "clock tree node") ---- */
uam_clock *uam_clock_node(uam_machine *m, const char *name, uam_clock *parent,
                          uint32_t mul, uint32_t div);    /* before sealing; mul, div >= 1 */
/* Any time, sealed or not: the node's new ratio to its parent, or its gate. A change takes
 * effect at the time of the call (uam_device_now of the calling device, else the
 * timeline's now) and rescales every pending timer on this node and below (19.11). A
 * cycle in progress restarts at the change. UAM_ERR_INVALID: a clock below would run
 * faster than the root, or a hart counts on a clock below a gate. */
uam_status uam_clock_node_set(uam_clock *c, uint32_t mul, uint32_t div);
uam_status uam_clock_gate(uam_clock *c, bool running);

/* ---- Cycle clocks: a clock its hart advances (5.4's "cycle clock") ---- */
uam_clock *uam_cycle_clock(uam_machine *m, const char *name, uam_clock *parent,
                           uint32_t mul, uint32_t div);    /* before sealing */

/* ---- Every clock ---- */
uam_clock *uam_clock_parent(const uam_clock *c);           /* NULL: the root */
/* The exact rate in Hz, num/den (uam_clock_hz stays: the rate rounded down). */
void       uam_clock_rate(const uam_clock *c, uint64_t *num, uint64_t *den);
```

- **A clock's count.** `uam_clock_now(c)` is the count of `c` at the timeline's now:
  ticks for the root, cycles for a node (`count_X`), the hart's `cpu->cycles` for a cycle
  clock. A node's count is continuous across a change of its ratio and stands while it
  is gated; a device that counts the cycles of its clock therefore needs nothing when
  the rate changes (19.11).
- **Timers are armed in their clock's count,** as today in ticks: `uam_clock_arm(c, t,
  when)` with `when` a count of `c`. The machine's one scheduler orders every clock's
  timers on the timeline (16.2, 5.4).
- **`uam_clock_set_hz` is for the root.** On a node or a cycle clock it returns
  `UAM_ERR_INVALID`: their rate is their ratio. The root's rate stays fixed at sealing.
- **The conversions of `uam/dev/clock.h`** (`uam_clock_cycles`, `uam_clock_ticks`,
  `:16-30`) are exact for a clock whose rate never changes, which is every clock a board
  does not reprogram; their comment says so. A device on a clock that changes rate counts
  that clock's cycles instead, as the gptimer, the CTC and the 8051's timers already do.
  The constructor is named `uam_cycle_clock` because `uam_clock_cycles` is that
  conversion.
- **A board writes, for an 8051 at 11.0592 MHz:**

  ```c
  uam_clock *osc = uam_machine_clock(m);
  uam_clock_set_hz(osc, 11059200);
  uam_clock *mc = uam_cycle_clock(m, "hart0.clock", osc, 1, 12);   /* a machine cycle */
  uam_hart_set_clock(h, mc);
  uam_device_set_clock(timer, mc);         /* Timer 0 and 1 count machine cycles */
  ```

**The timer,** an author type whose size is in the ABI handshake, gains two members:

```c
struct uam_timer {              /* the clock's to link and unlink: owners read nothing here */
    uint64_t     when;   /* absolute tick of the machine's timeline (the root clock) */
    uam_timer_fn fn;
    void        *ctx;
    bool         armed;
    uam_timer   *next;   /* sorted by when, ties in the order armed */
    uam_clock   *clock;  /* the clock it was last armed on; NULL: the root */
    uint64_t     due;    /* its deadline in that clock's count; unused on the root */
};
```

Arming on the root stores what it stores today (`when`) and nothing else; arming on any
other clock stores `clock`, `due` and `when = tick_X(due)`. The scheduler's code
(`src/core/sched.c:64-125`) does not change: it orders `when` as now.

**Fit rules** (each a refusal naming both bricks, `tests/unit/test_seal.c`):

- every hart of a machine counts on a cycle clock, or none does (the instruction clock
  follows whichever hart runs and cannot stand beside a hart counting its own time);
- a cycle clock is counted on by exactly one hart (devices may also count on it);
- a node's or cycle clock's parent is of its machine, and parents form no cycle;
- no clock is faster than the root at sealing (`r <= 1`);
- a hart's clock has no gate above it that is closed at sealing.

What is fixed at sealing (4.3's row "which clock brick a hart counts on, and its tick
scheme"): whether a hart counts cycles, and whether it charges its model's table or one
cycle per instruction. What may change at any time (4.3's "a clock node's rate"): a
node's ratio and gate.

### 19.4 Harts on a cycle clock: `uam/hart.h`, `uam/cpu.h`

```c
/* hart.h. A recorded join (4.7): sealing sets cpu->clock to c. Before sealing. */
uam_status uam_hart_set_clock(uam_hart *h, uam_clock *c);
/* Before sealing: charge one cycle per instruction whatever the CPU model's table says
 * (the honest brick for an out-of-order core, 5.4). An ISA without a table charges one
 * cycle per instruction anyway. */
uam_status uam_hart_set_unit_cost(uam_hart *h, bool unit);
/* The hart's time: its clock's count. 0 on an instruction clock. */
uint64_t   uam_hart_cycles(const uam_hart *h);
```

```c
/* cpu.h, in uam_cpu as today. */
uint64_t icount;          /* instructions issued (IMARKs executed), on every clock */
/* The deadline and native stop, in the unit the hart's clock counts: instructions on
 * the instruction clock, cycles on a cycle clock. */
uint64_t icount_deadline;
bool     exit_request;
uint64_t icount_stop;
...
/* cpu.h, last in uam_cpu. */
uint64_t cycles;          /* on a cycle clock: this hart's time, in its clock's cycles */
```

The two fields keep their names (16.1's rule against renaming without a change of
state; on the instruction clock their meaning is today's), and the comment states the
unit. `uam_cpu_request_exit` (`include/uam/cpu.h:442-447`) is unchanged. The new field
goes at the end of `uam_cpu`, not after `icount`: there it would move offsets native code
uses and change default rows' emitted bytes, which 19.15 forbids (C0's prototype and C1
place it last). It changes `uam_cpu`'s size: ABI.

At sealing, a hart whose clock is a cycle clock gets `x->cycles = true` in its translator
(`uam_exec`); the run loop, the interpreter and the JIT choose their form from it
(19.6, 19.7), and the lift builder is told (19.5). The machine's clock brick becomes the
type `timeline` (it keeps its name `clock` and its place in the list, after the first
hart, `src/machine/machine.c:570-576`), and each cycle clock and node is a brick of kind
clock with types `cycle-clock` and `clock-node`.

### 19.5 Costs in the IR: `uam/ir.h` and the lifter's calls

**A static cost on the instruction marker.** IMARK's `flags` (16 bits) has two bits in use
(`UAM_IMARK_CONT` 0x1, `UAM_IMARK_BREAK` 0x2, `include/uam/ir.h:170`, `:209`):

```c
/* Bits 4..15 of an IMARK's flags: the instruction's static cost in cycles of the hart's
 * clock, 1 to 4095; 0 (every lifter's IMARK today) means 1. Set only for a hart on a
 * cycle clock (uam_cost); an instruction-clock hart's blocks never carry it. */
#define UAM_IMARK_COST_SHIFT 4
#define UAM_IMARK_COST_MAX   4095u
static inline uint32_t uam_imark_cost(const uam_insn *in)
{
    uint32_t c = in->flags >> UAM_IMARK_COST_SHIFT;
    return c ? c : 1;
}
```

4095 is AArch64's add immediate, so a static cost is always one host instruction on both
hosts (19.7). A cost beyond it is the rest added by a dynamic cost.

**A dynamic cost: one new op** (decision 5).

```c
/* UAM_OP_COST a: the hart's time advances by the value of a (a temp or an immediate,
 * width 1..64, zero-extended), now. An effect: never removed, never moved across an
 * IMARK, a bridge or an EXIT. Emitted only for a hart on a cycle clock. */
```

A taken branch is the guarded form (`guard` = the branch condition, `a` = the extra
cycles); a page crossing, a skip of one or two words, or a multiply whose time depends on
its operand computes `a` with ordinary ops first. One op covers every data-dependent cost
of the tables in 19.12, and the interpreter and both JITs implement it alike.

**The lifter's calls** (`include/uam/ir.h`, builder):

```c
bool uam_lift_cycles(const uam_builder *b);  /* is this block for a cycle-clocked hart? */
void uam_cost(uam_builder *b, uint32_t cycles);  /* the static cost of the last IMARK */
void uam_cost_dyn(uam_builder *b, uam_ref a);    /* emit UAM_OP_COST a (with the guard */
                                                 /* set by uam_guard, as for any op) */
```

Both do nothing when the hart is on an instruction clock or charges unit cost, so a
lifter calls them unconditionally and **an instruction-clock hart's IR is today's byte
for byte**: the property every later proof by construction stands on. The verifier
(`src/ir/verify.c:139`) admits the cost bits and the op; the optimizer keeps COST in
place like a store; `blk->n_guest` keeps counting IMARKs (`src/ir/opt.c:508-517`); the
spin candidate test (`src/exec/spin.c:17-100`) accepts COST as pure (19.8).

**Where the table lives.** In the ISA module, per CPU model (5.4): each 8-bit module's
model config (`uam_mcs51_config` and its peers, public in `uam/isa/*.h`) gains one member
naming its timing column, so a board's own model chooses a column like the reference
ones. A board does not edit a table in step 6: memory wait states, the board-side reason
to, are bus timing (step 10). Where the table says nothing (an ISA without one, or the
unit-cost parameter), every instruction costs one cycle.

### 19.6 What a block does on a cycle hart: interpreter and run loop

**The interpreter** (`src/exec/interp.c:81-101`), per IMARK on a cycle hart:

```c
if (!first && !cont && (BREAK || cpu->exit_request || cpu->cycles >= cpu->icount_deadline))
    return INTERRUPTED;                       /* before this instruction, as today */
...
cpu->icount++;
cpu->cycles += uam_imark_cost(in);
```

and `UAM_OP_COST` adds its operand to `cpu->cycles`. The stop point is today's rule read
in time: a block stops before the first instruction (not the block's first, not a
continuation) whose start is at or past the deadline; an instruction that starts before
the deadline runs whole even if it ends past it, as a processor finishes an instruction
before it takes an interrupt. A faulting instruction is charged its static cost (its
IMARK ran); an interrupted one is not. The interpreter's loop is instantiated twice from
one source by a compile-time constant (`static inline` with a `const bool cyc`), and
the run loop calls the instantiation of its own form: the instruction-clock instantiation
is today's code.

**The run loop** (`run_loop`, `src/exec/run.c:1123`) is instantiated the same way and
chosen once per slice (`run_on`), not per block. Its cycle form differs at three places:

1. **The deadline** (`run.c:1240-1248`), in the hart's cycles:

   ```
   deadline = min( cyc(next timer),          the hart's first cycle at or past it
                   cyc(time limit),
                   cyc(slice end),            several harts only (19.9)
                   cycles + insns_left )      the instruction limit as a time bound
   cyc(T)   = c0 + ceil((T - t0) * num / den)     (= T when num = den = 1)
   ```

   `cyc(next timer)` is cached by (timer head's `when`, the clock's epoch generation):
   a block pays two compares unless the head or the epoch moved, and the identity ratio
   pays none. A timer on the hart's own clock (`clock == cpu->clock`) gives its `due`
   directly.
2. **The instruction limit as a time bound.** Every instruction costs at least one
   cycle, so a deadline of `cycles + L` lets at most L instructions start (instruction
   j starts at `cycles + j` or later). The block may stop sooner (costs above one); the
   loop comes round with the rest. Near the end of a budget this converges in a few
   rounds (each runs at least `L / max cost` instructions; a 10^8 budget at Z80 costs
   ends in a few hundred), and with L = 1 it runs exactly one instruction, as gdb's
   step wants. So `-n`, the slice of a single-hart run, the fuzz budgets, the gdb and
   monitor steps and `--snapshot-at` stay **exact in instructions** with no instruction
   compare in native code. On the instruction clock the same formula is today's
   (`cycles` is `icount`).
3. **Idle and spin** (19.8).

Everything else in the loop (firing due timers, interrupts between blocks, hooks, reset,
the data-TLB checks) is unchanged and runs on the timeline.

### 19.7 The hot path in native code

**What the JIT emits today:** per checked IMARK, x86-64 `inc r13 ; jg stub`
(`src/exec/jit_x86.c:1521-1532`), AArch64 `adds x23,x23,#1 ; b.gt stub`
(`src/exec/jit_a64.c:1501-1504`); `r13`/`x23` is `icount - icount_stop`, negative until
the block must stop. The check works because "old count >= stop" is "old + 1 > stop" (the
comment at `jit_x86.c:1527-1530`). **With an add of c > 1 the same pair would test
"old > stop - c" and stop up to c - 1 cycles early.** Three forms keep the stop point
exact; C0 measures them and the rule below chooses.

**Form L (lag): add the previous instruction's cost at the next marker.** The register
holds `cycles - stop` at the *start* of the current instruction; the current
instruction's static cost is *pending* (p), a translate-time constant, until the next
IMARK adds it. At IMARK i, p is `c(i-1)`; adding it gives the start of i, which is exactly
the quantity the stop test compares:

| Place | x86-64 | AArch64 | Today |
|---|---|---|---|
| prologue | `mov r13,[r14+cycles] ; sub r13,[rbx+ic_base]` | `ldr x23,[x21,#cycles] ; ldr x17,[x19,#ic_base] ; sub x23,x23,x17` | same count, other offset |
| first IMARK of a block | nothing (p = 0); p := c(0) | nothing | `inc` / `adds` |
| checked IMARK, p > 0 | `add r13,p ; jge stub` (add+jcc fuse) | `adds x23,x23,#p ; b.ge stub` | 2 / 2 |
| checked IMARK, p = 0 (after a bridge) | `test r13,r13 ; jns stub` | `cmp x23,#0 ; b.ge stub` | 2 / 2 |
| unchecked (CONT) | `add r13,p`, or `lea r13,[r13+p]` with flags live | `add x23,x23,#p` | 1 / 1 |
| UAM_OP_COST | `add r13,reg` (or `add r13,[rbp+k]` spilled) | `add x23,x23,xN` | new |
| stop stub | no undo (the register is the stop point already) | no undo | `dec` / `sub` removed |
| bridge before | `mov rax,[rbx+ic_base] ; lea rax,[rax+r13+p] ; mov [r14+cycles],rax ; add qword [r14+icount],k` | `ldr x17,[x19,#ic_base] ; add x17,x17,x23 ; add x17,x17,#p ; str x17,[x21,#cycles]` + icount (3) | 3 / 3 |
| bridge after | `mov r13,[r14+cycles] ; mov rcx,[r14+icount_stop] ; mov [rbx+ic_base],rcx ; sub r13,rcx` ; p := 0 | `ldr x23,[x21,#cycles] ; ldr x16,[x21,#icount_stop] ; str x16,[x19,#ic_base] ; sub x23,x23,x16` | 4 / 5 |
| chained EXIT | `add qword [r14+icount],k ; add r13,p ; jge out` | icount (3) ; `adds x23,x23,#p ; b.ge out` | `test ; jns` / `tbz` |
| any other way out (epilogue, fault, BREAK) | `add r13,p` and the icount add on that path, then the shared epilogue | the same | |

`k` is the number of IMARKs since the last place the instruction count was written, a
translate-time constant: a block is straight-line with guarded exits, so both p and k
are known at every point. The instruction count leaves the hot register on a cycle
hart: it is written where the run loop or C can read it (bridges, exits), never per
instruction.

Why the stop point is exact: at a checked IMARK i the register is `start(i) - stop`
(previous static costs added, dynamic costs added where they ran, a bridge's reload
included), and the stub is taken exactly when `start(i) >= stop`, the interpreter's
test. Every observable place (a bridge, an exit, a stop) sees `start + p` or `start`, as
the interpreter's eager add does. On the default path the stop test is untouched.

**Form A (check, then add):** `test r13,r13 ; jns stub ; add r13,c(i)` on x86-64 (one
uop more per checked instruction than today); `tbz x23,#63,stub ; add x23,x23,#c` on
AArch64 (`tbz` reaches 32 KiB and a block's code may be 64 KiB, `CBUF_MAX`,
`src/exec/jit_impl.h:158`, so a far stub needs `cmp ; b.ge`). Simpler than L, slower.

**Form P (per block):** no per-instruction work. The static cost of a run of
instructions is added once where it ends (folded into the chain test: `add r13,S ; jge
out`), and a check `cmp r13,-R ; jge slow` stands at the block's entry and at the first
IMARK after each bridge or COST, R being the static cost from there to the start of the
run's last checkable instruction: if the deadline cannot fall inside, nothing more is
checked. The slow path stops at that IMARK if `start >= stop` (as L does, so an exit
request from a bridge still stops before the next instruction); otherwise it returns to
the run loop with the pc of that instruction, and the run loop runs the rest of the block
on the interpreter, which stops exactly. Deadlines fall inside a block once per timer
event, so the slow path is rare. Fastest in principle; the most emitter work, and a block
lifted at a mid-block pc after every deadline.

**What C0 measures, and the rule.** C0 (19.17) builds L, A and P in a throwaway worktree
on x86-64 (and on AArch64 hardware if there is any; without it, AArch64 is decided by
instruction counts and checked for correctness under user-mode emulation, as step 4's
float stages were), and measures a unit-cost cycle clock against the instruction clock
on the same build:

- `tools/xbench.sh --per-kernel --times` and `--os`, the kernels of every ISA with a
  reference board;
- the fuzz throughput A/B (`tests/fuzz/throughput.py`, 15 to 20 interleaved rounds,
  medians) on `rv32-ref` and on the 8051 fuzz target (`tests/firmware-mcs51/fuzztarget.c`);
- two sub-choices: the instruction count at exits as a memory add (above) or, on
  AArch64, in the free caller-saved register `x14` (`jit_a64.c:52-53`: x14 and x15 stay
  free; saved around bridges by the flush), and the deadline cache of 19.6 against
  recomputing it per block.

**Take L if it is within 5 % of the instruction clock (geometric mean) and no kernel is
more than 10 % slower; take P only if L misses and P meets it; A only if neither builds
cleanly on AArch64.** 5.4 expected "about neutral"; this is the number that says so. The
prototype is not landed; its figures go into this section.

**C0's figures (2026-12-15, at `7176d64`).** The prototype: L, A and P in both emitters,
chosen at JIT creation by an environment switch, on a unit-cost cycle hart (`cycles` =
`icount` at every native entry; the native code keeps `cycles - stop` in r13/x23 and
writes the instruction count at bridges and exits, k). It put `cycles` at the end of
`uam_cpu` so that no offset native code uses moved. Correct on both hosts: `test_jitdiff`
with the time pin, 125300 checks per form (P's mid-block slow paths, which need the run
loop, skipped there: 617 on x86-64); the identity gate's 176 files under each form equal
to the instruction clock's (AArch64: the cross build under user-mode emulation, equal to
x86-64's too); with the form unset, the gate and the emitted-code check identical to
`7176d64`. Speed on x86-64 (Ryzen 9 7950X, `taskset -c 4`, 11 interleaved rounds,
medians; the xbench kernels built at 2000 rounds; the 19 full-length OS variants); "pa"
marks a figure averaged over four placements (dead pads of 0, 0x1C0, 0x640, 0xA80 bytes
in the runner, geometric mean of the four ratios); a ratio above 1 is slower:

| Against | Kernels, 12 ISAs (96) | AVR kernels (8) | OS variants (19) | Fuzz havoc rv32 / 8051 | 8051 plain |
|---|---|---|---|---|---|
| form unset / `7176d64` (default hart) | 1.0007, worst 1.023 (pa) | 1.0014 | 1.0084, worst 1.025 os-mips-h4, MIPS 1.018 (pa) | 0.997 / 1.012 | 0.999 |
| L, `inc r13 ; jge` at p = 1 / unset | **1.0156, worst 1.091 list/x86** (pa) | 1.0068, worst 1.018 | 1.0102, worst 1.020 os-ppc-m4 (pa) | 0.998 / 0.985 | 1.002 |
| L as tabled, `add r13,1 ; jge` / unset | 1.024 (104 with AVR), worst 1.120 matmul/lx106, 1.113 crc/rv32 | in the 104 | 1.013, worst 1.039 | | |
| A / unset | 1.069 (104), worst 1.180 matmul/pic32mx | in the 104 | 1.028, worst 1.098 os-ppc | 0.995 / 0.973 | 0.880 |
| P / unset | 0.922, worst 1.083 list/thumb (pa) | 0.991 | 0.997, worst 1.010 (pa) | 0.994 / 1.008 | 1.199 |

The unmarked rows are at one placement (pad 0). L with the table's `add r13,1` misses the
per-kernel bar (two kernels over 10 %); the same form with `inc r13` where p is 1 (one
byte shorter, the same flags for `jge`) meets it: 1.0149 over all 104 kernels, no kernel
over 10 % (the worst, list/x86, at 1.091 placement-averaged), OS 1.010, the 8051 fuzz
target within 1.5 % (havoc 0.985, i2s 0.987, trim 0.986). A misses. P is faster than the
instruction clock itself (it drops today's per-instruction check) and meets the bar too.
**The rule takes L** (with `inc` where p = 1). The default hart's cost is the
prototype's: run-time switches in the run loop and in `uam_jit_run`; with the run-loop
switches it was 1.019 on the OS variants (MIPS 1.042), without them 1.008 (MIPS 1.018),
the rest of the default figures within noise; the instantiation per form at compile time
(19.6) is what keeps the default path free of them.

Emitted bytes (`--stats` code bytes over the emitted-code check's 63 runs, geometric mean
of each run's ratio to the instruction clock; bytes per block over all of them):

| Host | Instruction clock | L | A | P |
|---|---|---|---|---|
| x86-64 | 1481 per block | 1.067 (`inc`; 1.072 with `add`), 1583 | 1.077, 1581 | 0.933, 1499 |
| AArch64 | 1341 per block | 1.172, 1573 | 1.154, 1541 | 1.022, 1488 |

The two sub-choices. **The instruction count at exits:** the memory add costs nothing
measurable on x86-64 (form L with the chained exit's `add qword [r14+icount],k` left out:
crc/rv32 0.096 s either way, against 0.103 s for the `add r13,1` encoding); on AArch64 it
is three instructions (`ldr ; add ; str`, 12 bytes) at every exit, stop stub and bridge,
against one `add x14,x14,#k` with x14 (plus a store before and a load after each bridge,
x14 being caller-saved), most of AArch64's 17 % growth against x86-64's 7 %: x14 is the
cheaper choice there by instruction count (no AArch64 hardware here to time it). **The
deadline cache:** against today's deadline, form L with the cache 1.0004 on the kernels and
1.0006 on the OS variants, with the 128-bit multiply and divide recomputed per block
0.9993 and 1.0004: within noise either way (the run loop is reached once per unchained
exit, not per block).

**Proof by construction that nothing changes without a cycle clock.** The emitter
branches on `x->cycles` once per IMARK, bridge and exit *at translate time*; the
instruction-clock branch is the present code, textually unchanged. An instruction-clock
hart's IR is unchanged (19.5), so the same emitter sees the same input and emits the
same bytes. The interpreter and the run loop are instantiated per form at compile time,
and the instruction-clock instantiation is today's body. Checked, not assumed: the
emitted-code check of 18.5 (block bytes and `--stats`'s code bytes,
`src/runner/runner.c:3211-3215`) is identical on every gate row in every stage; the gate;
the bench within noise.

**The rebase and a bridge that changes time.** Today `ic_rebase` reconstitutes the
absolute count from the register and does not reload `cpu->icount`, so a bridge that
wrote the count would be overwritten at the next flush. On a cycle hart the after-bridge
sequence *reloads* `cpu->cycles` (the table above; four instructions on x86-64 as today,
four on AArch64 against five), so whatever a bridge adds to `cpu->cycles` takes effect
before the next stop test: a stall (19.10), a rate change's restart of the hart's epoch
(which moves no count, 19.11). The instruction clock's rebase does not change: no bridge
of a default board changes the count.

### 19.8 Idle and spin

**One hart, idle.** As today (`run.c:1192-1202`, `idle()` `run.c:971-1011`), on the
timeline: the hart's time jumps to `cyc(next timer)`, the first of its cycles at or past
the timer; idle cycles are counted for `--stats`; the stall-round count, the livelock and
deadlock stops and the host bridge's shortening of a skip are unchanged and read root
ticks. The WAIT instruction costs what its table says (`test_core.c:2028`'s "WAIT took
one tick" pins the instruction clock and stays as it is; a cycle-clock twin pins the
table's cost).

**Several harts, idle: each hart catches up.** On a cycle machine a hart that waits, with
no wake, has its time set to its slice deadline (19.9: the round's end or the next timer,
whichever first) and gives up the slice. It costs nothing, its time keeps up with the
others', and its wake is seen at its own time, not one round of the others' quanta later
(today's behaviour, which stays on the instruction clock). When a whole round retired
nothing, the machine skips to the next timer as today (`run.c:1429-1444`).
Deterministic: the catch-up target is a function of the timer list and the round, both
guest state.

**Spin skipping** (`src/exec/spin.c`, `run.c:1250-1280`). On a cycle hart the pass is
evaluated first (`uam_spin_fixed` already runs one pass on a copy of the register file,
`spin.c:110-190`); the evaluation also sums the pass's cost, static and dynamic. With the
state fixed, every pass costs the same, so `k = (deadline - cycles) / pass_cost` whole
passes are added at once: `k * pass_cost` to `cpu->cycles`, `k * n_guest` to
`cpu->icount`. Dynamic costs in a pass are allowed (a Z80 `JR NZ,$` is taken every pass).
The deadline already holds the instruction bound, so the skip never passes an instruction
limit (`pass_cost >= n_guest`). With several harts the skip stops at the slice end, as
today, so no other hart's write is skipped over. Nothing else changes: the candidate test,
the give-up count, `UAM_SPIN_SKIP=0`.

**What the threaded runner (step 9) will read.** A machine, not a hart, is the unit of
threading (5.8). A cycle machine keeps, as plain fields of its run state, the two numbers
step 9 will publish atomically: its **floor**, the timeline tick every hart has reached
(the start of the current round, or of the part of it before a timer), and its
**promise**, the next timer's `when`. Both are functions of guest state at a round
boundary, so publishing them later changes nothing a run computes.

### 19.9 Several harts on cycle clocks

Stage C8, after the checkpoint (decision 1).

**Rounds of time.** On a cycle machine the turn runner (`run_smp`, `run.c:1369-1448`)
runs rounds of `--quantum` **root ticks**, not instructions: round n covers the timeline
`[n q, (n+1) q)`. Each hart, in hart order, runs from its own time to its slice deadline,
`min(round end, next timer)`. **A timer is a barrier:** no hart passes it, every hart
reaches it, then it fires, then the round goes on. Interrupts it raises are seen by each
hart at its own time of the timer. Harts' times differ by at most one quantum.

**What a shared device sees** (decision 2). Inside the round, hart 0 has run to the
round's end before hart 1 starts, so hart 1 may touch a device at an earlier time than
hart 0 did. The machine's timeline is kept **monotone**: it is the latest time any hart
has shown it (at an access, a bridge, a slice end), and a device on the root or on a node
reads that. A device on a hart's own clock reads that hart's count. So a device never
sees time go back (every lazy device computes `now - last`, unsigned), the error is
bounded by the quantum, and the order of accesses inside a round is the turn order, which
is what it is today.

**Per-hart devices.** A board joins each hart's local timer device (the LAPIC, a CLINT
slot, the ARM generic timer, MIPS Compare live in the ISA module or a device) to that
hart's clock where it wants that hart's time; the ISA modules' counters read
`cpu->clock`, which is the hart's own clock (19.14).

**What stays.** A reservation is dropped at a slice end (`run.c:1419`); the stall count
is rounds in which no hart retired an instruction; `-n` counts every hart's instructions
(each hart's run gets the rest as an instruction bound, 19.6); the record of where the
round stands is in snapshots (19.13).

**What the speculative runner (step 13) relies on**, and step 6 guarantees: a hart's
cycles depend only on what it ran, the stalls of its own accesses and catch-ups to
deadlines computed at round boundaries; its clock state is three plain words in its
`uam_cpu` and its clock (`cycles`, `icount`, the epoch), cheap to copy per slice; and an
epoch ends at the next timer, as a slice does here.

**Unlike harts at unlike rates** (`rv32-mips-test` with two cycle clocks, `tests/mixed/`)
are the case the rounds of time are for; a test board holds it (19.16).

### 19.10 Stall, and the time of an access

**Time of an access stays what it is:** the accessing hart's time after its instruction
was counted, now the instruction's start plus its static cost and the dynamic costs
already run. On a cycle clock with unit cost that is today's number, which keeps the
equivalence of 19.16. Step 10 replaces "plus its static cost" by "plus the access's
offset": in form L that is the flush's immediate `p` becoming the offset, nothing more.

**`uam_device_stall(dev, cycles)` takes effect on a cycle clock** (decision 6;
`src/machine/seal.c:720-725` is a no-op today): it adds `cycles` of the accessing hart's
clock to that hart's `cpu->cycles` (the master is in the access record, 16.3; a stall
from a tool's access or a device's DMA does nothing). The interpreter reads `cpu->cycles`
directly; both JITs reload it after the bridge (19.7). The rest of the instruction, its
later accesses and the next stop test see the stalled time. On the instruction clock it
stays ignored, which `tests/unit/test_clock.c:266-277` pins.

Why here and not in step 10: the reload after a bridge is the cycle form's rebase anyway
(it costs nothing more than today's), so step 10 would otherwise change the cycle
clock's emitted code a second time; the semantics is the one 16.6 wrote; and the call is
already the contract and already in the skills' device example
(`skills/ember-dev-build/references/examples/reg_stride.c`). What stays for step 10 is
what needs offsets: a stall at the cycle of the access, and a DMA stealing cycles from a
hart that made no access.

### 19.11 The clock tree at run time: rate changes and exact rescale

Nodes change ratio and gate after sealing (decision 7). **A change at root tick T** of
node X's ratio (`uam_clock_node_set`) or gate:

1. X and every clock below it take a new epoch at T: `c0 = count(T)` under the old ratio
   (the partial cycle in progress restarts at T, as the header states), `t0 = T`. A
   cycle clock below takes its epoch at its hart's own time with `c0 = cpu->cycles`.
2. Every armed timer on X or below keeps its `due` (a count of its clock, which did not
   move) and gets `when = tick(due)` under the new epoch. The affected timers are taken
   out and put back in order of (new `when`, old position), so ties keep their order:
   exact, deterministic, and independent of how the list was built.
3. A gated clock's count stands; its timers park (`when` = `UAM_SCHED_TIME_MAX`, still in
   the list, still saved) and are converted again when the gate opens.
4. Each hart whose clock is X or below is asked to leave its block
   (`uam_cpu_request_exit`), so the run loop computes its deadline in the new ratio.
5. A setting that would make a clock below faster than the root, or close a gate above a
   hart's clock, is refused with `UAM_ERR_INVALID` and changes nothing; the device that
   asked decides what its register reads back. Gating a hart's clock is power
   management, not step 6's; a core's sleep is its WAIT (19.8).

Cost: a walk of the timer list per change; a change is a guest register write, not a hot
path.

**Lazy device counters across a change** (the CTC, the 8051's timers, the gptimer): each
counts the cycles of its clock, and a clock's count is continuous across a change, so
`now - last` stays right with no code in the device. **Devices with a fixed input rate**
(PIT, ACPI PM, HPET) convert root ticks with a constant: a board that wants them to follow
a clock places them on a node of their rate whose ratio never changes, which they already
allow (`uam_device_set_clock`). The LAPIC's `bus_hz` parameter stays the LAPIC's.

**Who changes a node:** a board's clock-controller device, in its write op; an ISA module
through `cpu->clock`'s parent where an architecture has a clock register. No reference
board has either in step 6; the tree is exercised by a test device (19.16).

### 19.12 Cost tables for the ISAs, and the devices on those boards

**Which ISAs** (decision 3): the five 8-bit families, every model, whose documents give a
cycle count per instruction and whose firmware counts on it; the proving set (the 8051
and cip51, the Z80) first.

| ISA, models | Unit | Dynamic costs | Source | Device that counts cycles on its board |
|---|---|---|---|---|
| 8051, 8052 | machine cycle (12 oscillator periods): 1, 2 or 4 | none | the MCS-51 family user's manual, instruction set table (oscillator periods per instruction) | Timer 0/1 (`devices/mcs51_timer.c`) on the hart's clock: one count per machine cycle, as the core counts |
| cip51 | system clock | taken conditional branches (the "n/m" entries) | the CIP-51 instruction set summary of the data sheets of parts with that core | the same timers, on the system clock or a /12 node per the model |
| Z80 (nmos, cmos) | T-state | JR cc, DJNZ, CALL cc, RET cc taken; LDIR/LDDR/CPIR/CPDR/INIR/INDR/OTIR/OTDR repeating | the Z80 CPU user manual's T-state counts | the CTC (`devices/z80_ctc.c`) on the hart's clock: its prescaler of 16 or 256 counts T-states, as the part's does |
| AVR (e, eplus, xm, xt, rc) | clock | branches and skips taken (1/2/3 by the size of what is skipped); per-core columns for loads, stores, calls, returns, PUSH/POP | the AVR instruction set manual's per-core cycle columns | the gptimer on the hart's clock (`boards/avr_ref.c:122`) |
| 6502 (nmos, 2a03, 65c02) | clock | branch taken (+1, +2 crossing a page), indexed reads crossing a page (+1), 65C02 decimal ADC/SBC (+1) | the 6500 family programming manual's cycle appendix; the 65C02's data sheet for its differences | the gptimer (`boards/m6502_ref.c:106-107`) |
| PIC (baseline, mid, enhanced, pic18) | instruction cycle (4 oscillator periods) | skips taken (2, 3 for a two-word PIC18 instruction), PIC18 conditional branches taken | the instruction set summaries of the data sheets of each core family | the gptimer (`boards/pic_ref.c:134`) |

Every module's comment that "instruction timing (every instruction is one tick of
virtual time)" is not modelled (`isa/avr8/avr_system.c:10-13`,
`isa/m6502/m6502_system.c:9`, `isa/mcs51/mcs51_system.c:11-12`, `isa/z80/z80_system.c:8`,
`isa/pic8/pic_system.c:12-13`) becomes "modelled on a cycle clock, per the model's column;
on the instruction clock, one tick". The 6502 lifter's dummy reads of page-crossing
indexed modes (`m6502_lift.c:16-17`) stay out: their *time* is charged, the extra
*access* is bus timing.

**How each is tested** (three ways, each catching what the others cannot):

1. **A cycle pin per ISA** (`tests/unit/test_cycles_<isa>.c`): every opcode, every model,
   run alone on a cycle-clocked one-hart machine, its time compared with a table the
   test transcribes itself from the same document, each dynamic case on both paths. Two
   transcriptions, written apart, catch a misread entry in either.
2. **A firmware self-test that measures with the board's own timer:** start it, run a
   fixed sequence (branches taken and not), stop, compare the count with the sum worked
   out by hand from the manual and written in the source; then a delay loop calibrated in
   cycles must end in the documented number of timer interrupts. Built with the tree's
   toolchains (`as31`, `sdasz80`, `avr-gcc`, `sdas6500`, `gpasm`, all on the build
   machine); each is a new identity row on both backends.
3. **Interpreter = JIT in time** and **cut-anywhere** (19.16), on those rows.

The 8051's timer header (`include/uam/dev/mcs51_timer.h:10-11`, "one per tick of virtual
time (one per instruction)") becomes "one per cycle of its clock: a machine cycle when the
board joins it to the hart's clock". The 8051 serial port's baud timing stays unmodelled
(`include/uam/dev/mcs51_serial.h:9-11`).

**The reference boards** (decision 4) stay on the instruction clock by default: each
8-bit board takes `-o clock=insn|cycle|unit` (`insn` the default) and `-o osc=HZ` (its
oscillator, the root's rate, with a documented default per board). `cycle` places the
hart's cycle clock with the model's divider and table and joins its timers to it; the
cycle runs are new identity rows. `unit` places a cycle clock at the root's own rate,
charging one cycle per instruction, and leaves every device where it is: the brick of
the equivalence check (19.16). Every single-hart board of the gate (reference and test
boards, `x86_64-test` included) takes `-o clock=insn|unit` from C3; the multi-hart ones
from C8.

### 19.13 Snapshots

- **Default bricks: no byte moves.** No new record, field or flag; the format stays
  version 4 (`src/machine/snapshot.c:25-41`); the `sched` and `smp` records as they are.
- **A machine with a cycle clock or a node** (and only such a machine):
  - its brick list holds `timeline`, `cycle-clock` and `clock-node` bricks (4.9's list
    takes any type);
  - one record per clock other than the root, `clock/NAME`: epoch (`t0`, `c0`), ratio
    (`mul`, `div` as set), gate, and for a cycle clock the hart's `cycles`;
  - `timeline` in place of `sched`: the timeline's now and floor (the `sched` record's
    "now minus the first hart's icount", `snapshot.c:815-819`, means nothing when harts
    count time apart);
  - `rounds` in place of `smp` on several harts: the hart whose slice it is, the round's
    end tick, the part of the round before a timer, whether any hart ran
    (`snapshot.c:820-840` is the instruction form);
  - a timer saved by its owner gains a `u16` index of its clock among the machine's
    clocks, so restore arms it on that clock with its `due` (`uam_state_put_timer`,
    `src/core/state.c:132-150`; the reader re-arms in rank order as now, `:311-335`).
    The state writer and reader stay bound to the machine's one scheduler
    (`include/uam/state.h:124`, `:134`).
- **The header's** `u64 pc, u64 icount, u64 now` (`snapshot.c:33`) keeps its layout:
  `now` is the timeline's.
- **Cut anywhere.** A snapshot between blocks, at an instruction limit inside a block
  (19.6's convergence stops between instructions) or from a pc hook restores to the same
  continuation; pinned per stage (19.16).

### 19.14 Consumers: what each reads after step 6

| Consumer | Instruction clock | Cycle machine: what a user sees change |
|---|---|---|
| `-n/--max-insns` (`machine.h:376-377`) | instructions | instructions, exact (19.6) |
| `--quantum` (`runner.c:1880`) | instructions per slice | root ticks per round (19.9) |
| `--max-ticks`, `max_time` (`runner.c:2958-2961`) | ticks | root ticks |
| `--max-stall` (`run.c:952-962`) | rounds retiring nothing | the same |
| fuzz `iter_insns`, `boot_insns`, `r->insns` (`fuzz/harness.c:1066-1088`) | instructions | instructions; a fuzz timeout is still `INSN_LIMIT` or `TIME_LIMIT` |
| throughput "instructions per exec" (`tests/fuzz/throughput.py:269-283`) | derived | derived, the same meaning |
| `--trace-after`, `@ICOUNT`, `--snapshot-at`, `--log-pc`, count breakpoints | instructions | instructions |
| trace and history stamps (`icount=`, `run.c:284-336`, `src/runner/trace.c:32`) | instructions | instructions; no new field (rule 5) |
| exit lines, `cpu N: icount=` (`runner.c:3279-3280`) | as today | ` cycles=N` added for a hart on a cycle clock |
| `--stats` (`runner.c:3197-3215`) | as today | per hart: cycles, idle cycles |
| monitor `icount`, `time`, `runfor`, `step` (`src/monitor/monitor.c:1480-1487`, `:1741-1747`; `monitor_instr.c:422-473`) | as today | `time` is the timeline; `runfor` root ticks; `step` instructions; `hart` shows cycles |
| gdb limits and steps (`src/debug/gdbstub.c:862-907`) | instructions | instructions |
| rules `delay=N` (`src/machine/rules.c:789`) | ticks, on the scheduler | root ticks, through `uam_clock_arm` on the machine's clock (C1) |
| console scripted input, stream stamps (`src/machine/backend.c:223-227`) | patterns; ticks | patterns; root ticks |
| real-time pacing (`src/host/hostloop.c:268-315`) | ticks at `--realtime` TPS | root ticks at that rate; its rate still from the option (`TODO.md:77-79`, not step 6's) |
| link node (`src/machine/world_link.c:69-70`, `src/core/link.c`) | the machine's clock | the root; the idle promise and delivery read the timeline (C1 moves them onto clock calls) |
| devices | ticks | the count of the clock the board joins them to |
| MIPS Count, PPC TB/DEC, ARM CNTPCT, AVR32 COUNT, Xtensa CCOUNT, x86 TSC | the machine clock | the hart's clock: cycles (and MIPS's half rate, PPC's `tb_div`, as parameters of the module) |
| RISC-V `mcycle`, `minstret` (`isa/riscv/rv_system.c:155-167`) | both instructions | `mcycle` the hart's cycles (C8), `minstret` instructions |
| MIPS Random (`mips_system.c:437`), x86 SMM `io_icount`, `hook_fired_icount`, `last_fetch_fault_icount`, `stall_icount` | instructions | instructions: "no instruction in between" holds as today |
| spin skip | instructions | instructions and the pass's cost (19.8) |
| snapshot header | first hart's pc, icount, now | the same, `now` the timeline |

### 19.15 What must not move, and how it is measured

**Must not move, in any stage:** every default board's console, `-d` output and state
digest (the identity gate, `tools/identity.sh base REF`: its 35 rows on both backends,
70 runs, and the rows step 5 added: 88 runs and 176 files at `f210378`, 18.5); the
emitted code of every gate row and OS variant (the emitted-code check of 18.5, which step
5's stage 0 built: 63 runs and 126 files at `f210378`); the device
pins (`tests/unit/test_device_pins.c`, `device_pins.txt`, which advance time through the
scheduler); the snapshot format version and every record name and byte of a default
machine; the speed of a default board: `tools/xbench.sh --per-kernel --times` and `--os`
within noise, the fuzz throughput A/B on `rv32-ref` within 2 % (17.13's method); the 5
SMP rows' interleaving; the meaning of every instruction count on every machine.

**Bars for a cycle-clocked hart** (new): unit-cost cycle clock within 5 % (geometric
mean, no kernel over 10 %) of the instruction clock on the bench (19.7); the 8051 fuzz
target on a cycle clock within 5 % of its instruction-clock throughput.

**Every stage passes:** `meson compile -C build`; `meson test -C build`; the identity gate
identical but for rows the stage lists (none of the default rows moves in any stage); the
emitted-code check; the device pins; the `headers` test; the bench and fuzz A/B against
REF; `skills/tests/run-tests.sh` where a stage touches a template or a device header;
from C3, the unit-cost equivalence (19.16); from C5, the new cycle rows. Stages that touch
AVR32 or big-endian Xtensa code check them by hand (16.12's note).

### 19.16 Tests

- **Pins first** (C0), recorded from the unchanged tree: `test_jitdiff` compares, beside
  `icount` (`tests/unit/test_jitdiff.c:338`), the clock's now and the time of every
  device access (a recording device) on random programs; a cut-anywhere test
  (`tests/unit/test_cut.c`) runs each single-hart gate row whole and cut at seeded points
  (instruction limits inside blocks, snapshots taken and restored, pc hooks) and compares
  the end state.
- **The clock tree** (`tests/unit/test_clock_tree.c`, C2): exactness of `count`/`tick`
  against a reference in arbitrary precision over random ratios; random sequences of rate
  changes and gates with armed timers, firing times compared with the reference, ties in
  order; snapshot round trip with pending timers on several clocks; the refusals (faster
  than the root, a gate above a hart, `set_hz` on a node).
- **The cycle core** (`tests/unit/test_cycles.c`, C3): a test ISA module's table with
  costs 1 to 4095 and dynamic costs; deadlines inside a multi-cycle instruction (the
  instruction finishes, the next stops); the instruction bound's convergence (`-n 1`,
  `-n` of each value up to a block's length); idle catch-up to a timer between two cycle
  edges; spin skips with dynamic costs; stalls; interpreter against both JITs on all of
  it.
- **Unit-cost equivalence** (from C3 on the interpreter, C4 on the JITs): every
  single-hart gate row with `-o clock=unit` gives the same console and the same `-d`
  (less the new `cycles=` field) as the row on the instruction clock: per-hart time at one
  cycle per instruction is today's time, so this checks the whole cycle path, deadlines,
  idle, spin and devices included, against 30 known rows on both backends. Rows whose
  guest reads `mcycle` are listed if C8's change reaches them.
- **Per-ISA cycle pins and firmware rows** (C5 to C7, 19.12).
- **Several harts** (C8): the SMP self-tests on unit-cost cycle clocks as new rows (a new
  interleaving each, recorded once); `rv32-mips-test` with two harts at two rates;
  per-hart idle (a waiting hart's wake time equals its timer); snapshots mid-round.
- `test_core.c:2028` ("WAIT took one tick") and `test_clock.c:266-277` ("a stall
  changes nothing") stay as pins of the instruction clock; each gets a cycle-clock twin.

**Expected guest-visible changes: none on any default board, in any stage.** On a board
that opts in: timers count cycles, so delay loops and timer-calibrated code take the
documented time; the 8051's timers count machine cycles instead of instructions and the
CTC T-states; ISA counters count cycles; idle harts catch up at once; several harts
interleave by time, a round being `--quantum` root ticks. The cycle rows are new rows,
recorded when they land.

### 19.17 Stages

**Landed one at a time on main,** each gated against the commit it starts from, each
closed by at most one ABI version; **pins and the measurement first; a proving set of
two ISAs, one static and one dynamic; a checkpoint before widening.** One behaviour
change per commit: a stage that both adds a mechanism and switches something to it lands
the mechanism first, unused. C0 starts on the tree step 5 left (19.1): the emitted-code
check and the `--stats` additions it relies on are step 5's, and C0 builds neither.

| Stage | Goal | Touches | Gate beyond the common | ABI / snapshot | Size | Stops on |
|---|---|---|---|---|---|---|
| **C0. Pins and measurement** | the pins of 19.16; forms L, A, P prototyped in a worktree and measured (19.7), not landed; uses step 5's emitted-code check and `--stats` | `tests/unit/test_jitdiff.c`, `tests/unit/test_cut.c`; a worktree | pins identical on two runs and on AArch64 (user-mode); the figures recorded in 19.7 | none / none | medium: ~700 lines of test | no form within the bar (to the user) |
| **C1. Core plumbing, default only** | `cpu->cycles`; the timer's `clock` and `due`; rules, link node and host loop through clock calls, not the scheduler; the `sched.h` comment corrected; run loop and interpreter split into two instantiations, only the default one reachable | `include/uam/{cpu,clock}.h`, `src/core/{sched,state}.c`, `src/exec/{run,interp}.c`, `src/machine/rules.c`, `src/core/link.c`, `src/host/hostloop.c` | gate, emitted code, pins identical; bench within noise; fuzz A/B within 2 % | +1 (`uam_cpu`, `uam_timer` sizes) / none | small-medium | any default number moving |
| **C2. The clock tree** | `uam_clock_node`, `_node_set`, `_gate`, `_rate`, `_parent`; epochs; exact rescale; `clock/NAME` records and timer clock indices; fit rules; works on instruction-clock machines | `include/uam/clock.h`, `src/core/sched.c`, `src/machine/{handles,seal,snapshot}.c`, `src/core/state.c` | `test_clock_tree`; `test_seal` refusals; gate identical | +1 / new records where nodes are placed | medium-large: ~900 + ~600 test | a rescale that is not exact against the reference |
| **C3. The cycle clock on the interpreter** | `uam_cycle_clock`, `uam_hart_set_clock`, `_set_unit_cost`, `uam_hart_cycles`; IMARK cost, `UAM_OP_COST`, the builder's calls; the cycle run loop (deadline, instruction bound, idle, spin); stall real; `timeline` record; the JIT declines cycle harts (`UAM_JIT_INTERP`); `-o clock=insn\|unit` on single-hart boards; per-hart cycles in `--stats` | `include/uam/{ir,hart,device}.h`, `src/ir/{builder,verify,opt}.c`, `src/exec/{run,interp,spin}.c`, `src/machine/*`, `boards/*` | `test_cycles`; unit-cost equivalence on the interpreter for every single-hart row; gate identical | +1 / `timeline`, `clock/NAME` | large: ~1200 + ~800 test | equivalence failing on a row; a default number moving |
| **C4. Both JITs** | the form C0 chose, x86-64 then AArch64 (one commit each), the reloading rebase | `src/exec/{jit,jit_x86,jit_a64}.c`, `jit_impl.h` | `test_jitdiff` in time; equivalence on the JIT; emitted code of default rows identical; the cycle bar of 19.15; AArch64 correctness under user-mode | none / none | large: ~500 per host + tests | the bar missed (to the user, with P's figures) |
| **C5. Proving set 1: the 8051** | the 8051/8052 machine-cycle table (static only); `-o clock=cycle`, `-o osc=` on `mcs51-ref`; Timer 0/1 on the hart's clock; the cycle pin; `selftest-cycles` | `isa/mcs51/*`, `include/uam/isa/mcs51.h`, `boards/mcs51_ref.c`, `tests/unit/test_cycles_mcs51.c`, `tests/firmware-mcs51/` | new rows identical on both backends and through snapshots; the two default mcs51 rows identical | +1 (model config member) / none | medium | the firmware's hand sums and the table disagree with the manual's reading |
| **C6. Proving set 2: the Z80 and cip51** | T-states with dynamic costs; the CTC on the hart's clock; cip51's taken branches; pins and firmware rows | `isa/z80/*`, `isa/mcs51/*`, `boards/z80_ref.c`, tests, `tests/firmware-z80/` | as C5; spin skips on `JR`-loops counted in time | none / none | medium | a dynamic-cost case the COST op cannot say |
| **Checkpoint** | the mechanism reviewed on two unlike ISAs: the cost of the cycle path as measured, the API as two boards use it, what C5/C6 changed in 19.3 to 19.7 | this section | a note of every change; the user is asked only if a contract changed or a bar was missed | | | |
| **C7. AVR, 6502, PIC** | the remaining tables, one ISA per commit group: pin, table, board option, firmware row | `isa/{avr8,m6502,pic8}/*`, their boards and tests | as C5 per ISA | +1 (model config members) / none | large | as C5 |
| **C8. Several harts** | rounds of time, timers as barriers, per-hart catch-up, the monotone timeline, `rounds` record; `-o clock=unit` on multi-hart boards; `mcycle` reads cycles on a cycle clock (its own commit); `rv32-mips-test` at two rates | `src/exec/run.c`, `src/machine/snapshot.c`, `isa/riscv/rv_system.c`, boards, `tests/smp/`, `tests/mixed/` | SMP cycle rows recorded and stable across backends, cuts and repeated runs; default SMP rows identical | none / `rounds` | large | an interleaving that depends on the backend or the cut |
| **C9. Docs and the record** | `docs/architecture.md` (time, the 8-bit timing lines `:850-902`), the clock guide, the skills' board template (a commented cycle-clock block), REDESIGN section 19 as landed, TODO | docs, skills, REDESIGN | `skills/tests/run-tests.sh`; `tests/build-external.sh` | none / none | small-medium | |

**C0 landed** (2026-12-15): the pins (`dc0a4f8`, `b1c3974`; the `cut` suite, one test
per single-hart gate row, 39 rows), identical on two runs and under AArch64; the forms
measured and L chosen (19.7, figures there); no ABI, layout or emitted-code change.

**C1 landed** (2026-12-15, ABI 59): `cpu->cycles` and the timer's `clock` and `due`, each
last in its struct; rules, the link node and the host loop on clock calls (two core-side
ones beside clock.h's, `uam_clock_skip_to` and `uam_clock_next_other`); the `sched.h`
comment corrected; the interpreter's cycle form built from `interp.c` in a unit of its own
(`interp_cycles.c`) and the run loop's body in `run_loop.inc`, included twice, the cycle
form unreachable. `interp.c`'s and `run.c`'s objects disassemble as before; the gate, the
emitted code and the pins identical; bench and fuzz A/B within noise.

**C2 landed** (2026-12-16, ABI 60): clock nodes on any machine (`uam_clock_node`,
`_node_set`, `_gate`, `_parent`, `_rate`, and `uam_clock_node_set_parent` beside them),
their fit rules and run-time refusals; epochs and the exact rescale in the scheduler
(`f6e0937`, `1511b6f`); `clock/NAME` records and each saved timer's clock index and count,
written only where nodes are placed (`585f6b8`). `test_clock_tree` checks count and tick
against a 256-bit reference, random trees under random changes, gates and reparenting
against a tick-by-tick model, and snapshot round trips; `test_seal` the fit rules. Parked
timers wait at `UINT64_MAX`, not `UAM_SCHED_TIME_MAX`, which time reaches. No in-tree
board places a node; the gate, the emitted code and the pins identical.

**C3 landed** (2026-12-16, ABI 61): instruction costs in the IR (an IMARK's static cost in
its flag bits 4..15, `UAM_OP_COST` with or without a guard, `uam_lift_cycles`,
`uam_cost`, `uam_cost_dyn`; `2398689`); the run loop's cycle form in a unit of its own,
`run_cycles.c` (`d3394c0`); cycle clocks (`uam_cycle_clock`, `uam_hart_set_clock`,
`uam_hart_set_unit_cost`, `uam_hart_cycles`, and `uam_hart_idle_cycles` for `--stats`),
their fit rules, the timeline following the hart (counting its cycles at ratio 1,
following them otherwise), deadlines at the first cycle at or past a tick, catch-up,
spin passes at their own cost, real stalls, the JIT declining the hart, and `timeline`
with the hart's cycles in its `clock/NAME` (`6c1d65a`); `-o clock=insn|unit` on every
stock board and `x86_64-test`, and the `cycles` suite of unit-cost equivalence on the 39
single-hart rows (`13db874`); `--stats` per hart (`e046e9f`); the deadline and catch-up
inline, without a division at ratio 1 (`a8a4180`). As landed: the first cycle at
or past T is `count(T - 1) + 1` (the `ceil` form of 19.6 is not its inverse below ratio
1, e.g. 2/3 at T = 2); the guard of a dynamic cost is `uam_cost_dyn`'s argument (19.5's
`uam_guard` does not exist); no deadline cache; a cycle machine's digest differs from the
instruction clock's by its records of time, so the suite compares every other record and
the regions. A machine of several harts with a cycle clock is refused at sealing (C8). The
gate, the emitted code, the pins and default snapshots identical. Unit cost on the
interpreter costs 13 % over the instruction clock (geometric mean of five kernels and an
OS image, worst 18 % on x86): 19.15's 5 % bar is not met on the interpreter.

**C4 landed** (2026-12-16): a hart on a cycle clock runs in native code on both hosts, form
L of 19.7 (`ff880e5` entry and bridges unused, `db69cf8` x86-64 with the run loop's
switch, `ae358a5` the JIT against the interpreter in time, `a55d45e` AArch64, `6a845e1`
frameless bridges, `d2e2228` constants past 2^31 and 2^32). No ABI or snapshot change;
`uam_jit` gains `cyc`, `cp` and `ck` at its end. As landed: the count pending at an IMARK
(`cp`, and the IMARKs not yet in the instruction count, `ck`) is subtracted back where a
path that called a bridge joins one that did not; a bridge on a timeline that shadows the
cycles (ratio other than 1) goes through a wrapper that makes it follow first; on AArch64
x14 holds the instruction count and every C call stores and reloads it; a COST from a
spilled temp takes two instructions and none uses `lea`. test_jitdiff's time part (random,
pattern, long and ring blocks with random costs, stalls and deadlines) passes on both
hosts, test_cycles runs every case on both backends, `cutu-*` rows run the cut suite on
unit cost; 58 single-line mutants all caught. The 19.15 bar is met on the JIT: unit cost
over the instruction clock 1.2 % on the kernels (worst 9.3 %), 2.0 % on the OS images
(worst 2.9 %). Emitted default code, the pins and identity unchanged; default speed
within 0.5 % except the MIPS OS images at 2 %, a layout effect (the reference with the
same code shift is as slow).

**C5 landed** (2026-12-16, ABI 62): the 8051's machine cycles on a cycle clock. `ef31f46`
the model's timing column (`uam_mcs51_config.timing`, last, in the struct's tail padding:
its size, 32, and offsets unchanged; `UAM_MCS51_TIMING_NONE` or `_CLASSIC`, and
`uam_mcs51_osc_per_cycle`, the column's divider); `7fb1eb6` the classic column, an opcode
map in the lifter (`mcs51_cycles[column][256]`, room for C6's), set on the IMARK by
`uam_cost` only where the block charges costs, and `test_cycles_mcs51`; `f1a231c`,
`77fbf38` `-o clock=insn|cycle|unit` and `-o osc=` on `mcs51-ref`: on `cycle` the root is
the oscillator (11059200 Hz by default, the classic crystal), `hart0.clock` its twelfth,
the timer block on that clock; `dd4c0d6` the pin checks what the options build; `be5eb6a`
`selftest-cycles` (a sequence of 134 machine cycles timed by Timer 0, summed by hand per
line, and a delay loop of 2067 cycles ending in 10 Timer 0 interrupts), with rows on the
8051 and 8052 models. The pin's table was transcribed apart from the lifter's, from the
manual's instruction list rather than an opcode map: the two agree on all 255 defined
opcodes, and the firmware's measurement agrees with both. As landed: the CIP-51 model
names no column yet and `clock=cycle` refuses it; `osc` sets the root on every clock,
and without it `insn` and `unit` keep the machine's default rate; 0xA5 is charged one
cycle; interrupt entry costs no cycles (the part's hardware call takes two), which the
firmware's interrupt count does not depend on; a row that chooses its clock gets no
`cutu-` or `cycles-` twin. The identity gate's 176 files and the emitted code's 126 of
c56af8d's rows are identical (8 and 4 new), and the cut, cycles and jitdiff output too.
Default speed within noise: OS images x86 1.003, ppc 0.997, mips 1.007 (one of four
placements 2 to 5 % slower; a reference padded to the same text addresses did not
reproduce it); kernels 1.002; fuzz rv32 havoc 1.005. **19.15's 8051 fuzz bar is not
met:** on `clock=cycle` the fuzz target runs at 0.72 of the instruction clock's havoc
throughput (i2s 0.74, trim 0.55). Two parts of C3's and C4's mechanism make it: the
timeline shadowing the hart's cycles at 1/12 (every bridge and helper call makes it
follow; the same table at ratio 1 reaches 0.95 on havoc), and the instruction bound
read as a time bound, which stops blocks part-way when costs exceed one, so blocks start
at new pcs (251 translations against 78 on the same inputs). For the checkpoint.

**C5b landed** (2026-12-16, ABI 62): the bar met. `545f7ab` a whole divider (num 1)
follows by a multiply and finds a count by one 64-bit division (the values unchanged);
`a5c3880` a shadowed timeline is no longer followed at every bridge (the `jit_brc_*`
wrappers are gone): native code and bridges leave it behind, the run loop brings it up
after native code, and the readers a bridge can reach (`uam_clock_now`, `uam_device_now`,
a clock change) bring it up first; `2c2d6c4` the instruction bound, a time bound on a
cycle clock, is set where it was reached rather than at every pass of the run loop, so a
repeated input stops at the same pcs (the trim figure measured one timed-out input's new
translations). No time a guest sees moves; the cycle rows' emitted code differs only in
the bridges' names. `clock=cycle` over the instruction clock: havoc 0.97, i2s 0.99,
trim 0.98 (were 0.70, 0.70, 0.54 measured again).

**C6 landed** (2026-12-16, ABI 62): the Z80's T-states and the CIP-51's system clocks.
`04d33ea` the Z80 table in the lifter (main and ED opcode maps; DD/FD the main figure plus
4, the (IX+d) forms 19 and their INC/DEC 23; CB 8, (HL) 15, BIT (HL) 12; DDCB 23, BIT 20;
a prefix that does nothing 4; an undefined ED 8), set on the IMARK where the block charges
costs, and the dynamic costs as COSTs under the instruction's own condition before its
exits: JR cc and DJNZ +5, CALL cc +7, RET cc +6, a repeating block instruction +5 each
time it repeats; `a9d37c2`, `12e99e8` `-o clock=insn|cycle|unit` and `-o osc=` on
`z80-ref` (on `cycle` the root is the oscillator, 4000000 Hz by default, `hart0.clock` at
its rate charging the table, the CTC on that clock); `dfd3d4e` `selftest-cycles` (a
sequence of 1136 T-states timed twice by the CTC at two phases, a delay loop of 7618
T-states with 10 CTC interrupts, a JR spin counted in time), rows on both models;
`045dae9` the CIP-51 column (`UAM_MCS51_TIMING_CIP51`, a new value of the existing
member, no layout change; divider 1) and its taken branches, one clock more under the
branch's condition (`mcs51_taken[column]`); `600597f` `clock=cycle` takes `cip51`: the
hart counts system clocks at the oscillator's rate and Timer 0/1 a twelfth of them on a
node `timer.clock` (the prescaler at reset; the clock-control register is not modelled);
`f35e343` `selftest-cycles-cip51` (a sequence of 169 clocks run 12 times so a count of the
/12 timer is exact at any phase: 173; a delay loop of 25003 clocks with 10 Timer 0
interrupts) and the CIP-51 self-test on the cycle clock. Both pins were transcribed apart
from the lifter (`cycles_z80_manual.inc`, `cycles_cip51_manual.inc`) and every opcode runs
alone both ways on both backends (615371 and 46216 checks); 23 single-line mutants all
caught. As landed: the Z80 models share one table, so its config gains no member (19.5's
"each model config gains a member" not followed); interrupt acceptance costs no T-states
on either ISA, as C5; HALT costs 4, then the idle catch-up. **Not met:** spin skipping on
Z80 loops: every Z80 instruction advances R, so a JR or DJNZ self-loop writes a register
each pass and `uam_spin_candidate` refuses it on any clock (`JR $` for 10^8 instructions
2.31 s skipping, 2.30 s not; the 8051's `SJMP $` 0.004 s against 1.72 s); widening the
detection is outside step 6 (19.1) and would touch the default path, so the JR loop's time
is pinned without it. And the Z80 fuzz target on `clock=cycle` runs at 0.52 of the
instruction clock's havoc throughput (i2s 0.82, trim 0.93) at the same plain speed, while
`clock=unit` on the same machinery reaches 0.99: the table's costs of 4 to 23 a
instruction make it, not yet traced. For the checkpoint. Default rows: the identity gate's
196 files and the emitted code's 136 of f64a39e's rows are identical (12 and 6 new, the
three new cycle rows); OS images x86 0.996 to 1.005, ppc 0.987 to 1.000, mips 0.998 to
1.009; fuzz rv32 havoc 0.998. Z80 kernels on `clock=cycle` over the default: geomean
1.040, worst 1.072; the 8051 fuzz target havoc 0.97, i2s 0.98, trim 0.98.

**C6b landed** (2026-12-16, ABI 62): the Z80 fuzz target's havoc bar, at its edge. The
cause, measured: no timer runs in that target, so every round of a timed-out exec ended at
the instruction bound, a time bound that the Z80's costs of 4 to 23 reach part-way through
a block, about sixty times an exec, each at a new pc; the target's library code shares a
64-byte line with a variable written every exec, so its page's blocks are dropped every
exec and those stops were translated again each time (2.5 times the instruction clock's
translations; translation four fifths of an exec). `b67400c` where the bound is what stops
a hart whose blocks charge costs, the run loop bounds it by whole blocks: a block that fits
runs with the timers' deadline only and chains into as many more as fit at the size of the
largest block the hart translated (`uam_exec.max_guest`, at the end of the struct); the
block the limit falls inside runs alone, to a deadline at the start of the instruction it
stops at, from the block's static costs. Every run stops at its bound with the cycles it
had, timers fire where they fired, the translations are the instruction clock's; no
emitted code changes. `d800cf0` three costed loops to bounds 1 to 500, with dynamic costs
before and after the bound's instruction, blocks of two sizes, a timer and runs in pieces,
at 1 and 1/12, both backends (12 of 13 single-line mutants caught, the 13th equivalent:
`<` for `<=` where the two deadlines are equal; 272 failures on 8d3727f).
Departure: at costs above one the bound is by whole blocks, not only a time bound (19.6;
still no instruction compare in native code). `clock=cycle` over the instruction clock, 12
rounds: havoc 0.953 (0.941 in an earlier set), i2s 0.970, trim 0.931 (were 0.395, 0.811,
0.933); 8051 havoc 0.978, i2s 0.972, trim 0.968. **Not met:** trim, and havoc with no
margin: the rest is the cycle form's dearer translation (about 3 %, made large by the
target's retranslation) and its dynamic costs (about 3 %). Left open: native help (a hop
budget refilled from a bridge), folding a guarded COST into the exit after it, or placing
that target's code off the written line. Default rows: identity 196 and code 136 files
identical to 8d3727f; OS images 0.991 to 1.007; fuzz rv32 havoc 1.004; Z80 kernels on
`clock=cycle` over the default geomean 1.029, worst 1.066.

**C7 landed** (2026-12-16, ABI 63): AVR, 6502 and 8-bit PIC on a cycle clock, one group
each: the board's `-o clock=insn|cycle|unit` and `-o osc=` (on `cycle` the root is the
oscillator, the hart on `hart0.clock`, the board's timers on that clock), the table set on
the IMARK by `uam_cost` with what a run decides as COSTs under the instruction's own
condition, a pin against a transcription written apart from the lifter (every first word
or opcode alone, on both backends, from states that take every way), and a
`selftest-cycles` timed by the board's timer with snapshot rows. AVR: `c5fbf55`
`avr-ref` (16 MHz default, the timer counting CPU clocks); `f67fd93` the columns of AVRe
and AVRe+, AVRxm, AVRxt and AVRrc (one more for a 22-bit PC on calls and returns), a
taken branch +1, a skip +1 per word skipped, and `test_cycles_avr` (2952425 checks);
`93cc72e`, `0af3099` `selftest-cycles` on all five models (sequences of 71 to 108 clocks,
a loop of 2003 clocks). 6502: `65e2074` `6502-ref` (1 MHz default, both timers);
`fc613bd` `uam_m6502_config.timing` (last, in the tail padding: size and offsets
unchanged; `UAM_M6502_TIMING_DATASHEET` or `_W65C02S`, the 65c02 model names the latter,
refused on NMOS), the NMOS and CMOS columns by operation and mode, an indexed read that
crosses a page +1 under the crossing, a branch or BBR/BBS taken +1 and +1 to another page,
CMOS decimal ADC/SBC +1, and `test_cycles_6502` (115688 checks); `27b31a1`
`selftest-cycles` per model (141 NMOS, 182 CMOS; a loop of 803 cycles). PIC: `17930ca`
`pic-ref` (4 MHz default; `hart0.clock` a quarter of it, the instruction cycle, the timer
on it; the baseline model has no timer); `e06d41e` the families' tables (2 for GOTO, CALL,
the returns, the enhanced core's BRA, BRW, CALLW, PIC18's BRA, RCALL, MOVFF, LFSR, the
table reads and writes and the extended two-cycle forms), a skip that skips +1 (on PIC18
the skipped second word of a two-word instruction then runs as a NOP: the table's 3 over
two instructions), a PIC18 branch taken +1, a PCL write +1 on a one-cycle instruction
(static where its address is constant, under the core write's result through an FSR or
BSR), an enhanced indirect access through an FSR into program memory +1, and
`test_cycles_pic` (2117584 checks, 6332916 at every word); `984effe` `selftest-cycles`
on mid (27), enhanced (45) and PIC18 (38), a loop of 401 cycles. Each table's
single-line mutants: AVR 27, 6502 23, PIC 34 (those that did not build replaced by
variants), all caught but one PIC mutant that was equivalent (a guard on the skip's cost
that the jump's exit already gave; the code was removed). As landed (departures from 19.5, 19.12): the AVR and PIC configs gain no
member (the core and the PC width or XINST name the column); AVRxm loads one clock less
below 0x1000 and AVRrc's "a/b" read as below 0x40 / not, a reading of the manual; DES is
1 after a DES word in program memory; SPM costs 1; AVRxt's extra clocks for NVM-mapped
data are not modelled; the 6502's undocumented NMOS opcodes and the 65C02's unused ones
by stated rules, JAM, WAI and STP 2; the W65C02S read-modify-write abs,X 6; the mid-range
OPTION and TRIS, which its table lacks, and the enhanced core's 0x0040 NOP form 1; an
encoding a model lacks (a debug stop) 1 on every ISA; interrupt entry 0 as before.
Default rows: the identity gate's 240 files and the emitted code's 158 of 8807978's rows
are identical but for the 11 new rows (44 and 22 files); OS images 0.988 to 1.004 (one
set's mips 1.029 did not reproduce: 0.992 in the next); fuzz rv32 havoc 1.000. Kernels on
`clock=cycle` over the default: AVR geomean 1.013 (worst 1.039), 6502 1.067 (1.143),
65c02 1.062 (1.105); PIC has no kernel variant. Fuzz targets on `clock=cycle` over the
instruction clock: AVR havoc 0.981, i2s 0.992, trim 0.989; PIC 1.008, 0.988, 0.989.
**Not met:** the 6502 target: havoc 0.906, i2s 0.938, trim 0.961. The same target on
`clock=unit` gives 0.952 and 0.927 (the machinery, as C6b's Z80 before its fix), and
with its dynamic costs removed (a scratch build) 0.94 and 0.90: about 3 % is the page
crossing and branch COSTs, the rest the cycle form itself on that target; left for the
checkpoint, no core change.

**C8 landed** (2026-12-16, ABI 63, unchanged: no public layout or call moved): several
harts on cycle clocks. `2af312f` the core: sealing refuses a machine where one hart counts
on a cycle clock and another does not, and no longer one of several harts each on its
own; the turn runner's cycle form (`run.c` under `UAM_RUN_CYCLES`, the default turn runner
and run loop untouched, their objects as before) runs rounds of `--quantum` root ticks,
the round's end `(now / q + 1) q` set as it begins and held in `slice_left`; each hart in
hart order runs to its barrier, `min(round end, next timer, time limit)`, in its own
cycles, read again as timers are armed and cancelled; what is due fires between turns
once the floor (the least of the harts' ticks) has reached it (`uam_sched_run_due_to`),
the time limit when the floor reaches it; a waiting hart catches up to its barrier,
counted idle, and gives up its turn; a round where nothing retired and nothing woke
skips as the instruction clock does; the reservation is dropped at each turn's end; the
instruction limit only stops a run (a delay slot may pass it by one, the rest saturating
at 0), never ends a turn, so cuts do not move the interleaving. The timeline is monotone:
every hart of such a machine is followed through its shadow (ratio 1 too), never below
`lo`, the timeline as its turn began; the machine's `cycle` names the running hart's
clock; a stall lengthens the master hart's time; a rate change puts a cycle clock's epoch
at its hart's own time. Snapshots: `timeline` keeps the floor (at most now), `rounds`
(the hart whose turn it is, the round's end, whether a hart retired in it, the running
hart's work so far included) replaces `smp`; default snapshots unchanged. `71ffa93` the
-d lines gain ` cycles=N` per hart on its own clock. `13c0cef` `mcycle` reads the hart's
clock where it has its own (`uam_clock_parent`), else instructions. `de4c402`
`rv32-mips-test` `-o clock=unit` and `-o mips-div=N`. `904f06c`, `c99411c`, and the edge
cases after the mutants: the five SMP rows on `-o clock=unit` join the identity table and
snapshot splits, the mixed board at one rate and at two, `test_cut` for several harts
(every hart's pc, count, cycles and state; seven rows pinned by digest with `--pin`),
`test_cycles` rounds (barriers at quanta 7 to 4096 and rates 1/2 and 2/3, a timer past a
round's end, catch-up, both waiting, stall, rate change, monotone reads, cuts, restores
and hook snapshots on both backends). As landed (departures from 19.9, 19.13): the
barrier is read again mid-turn, not only at round boundaries; the part of the round
before a timer is not saved (it is computed); a timer fires with now at the latest time a
hart has shown (at 2/3 a tick past it); a hart after the first in a round reads the
timeline as the first left it. Gates: identity base 260 files and code 168, only the 5 new
rows differ (20 and 10 files: the reference refuses them); the seven SMP cycle rows give
one digest on the interpreter and the JIT, x86-64 and AArch64, cut by limits, snapshots
and hooks, and twenty runs each the same; default OS images 0.988 to 1.009, fuzz rv32 havoc 0.9999,
the 8051 target on a cycle clock havoc 0.996; four harts on `clock=unit` over the default
on the bench (JIT): rv32 1.022, PowerPC 1.033, x86-64 1.041 (the interpreter's 1.30 is
mostly its single-hart cycle form, 1.22). Mutants: 16, all caught but two equivalent in
effect (the running hart's work in `rounds`, seen only by the stall count, and naming
the running hart's clock, which only the first hart of a round can pass).

**C7b landed** (2026-12-17, ABI 63, unchanged): the 6502 target on `clock=cycle`.
Measured at 39bde64 (a throughput havoc batch of 42001 inputs): the same 65 translations
and blocks on every clock, but 996608 entries from the run loop on the cycle clock
against 144421 on the instruction clock: the instruction bound by whole blocks (C6b) gave
each chain `(left - n_guest) / max_guest` hops, max_guest 32 (parse's blocks) against hot
blocks of 2 and 9 instructions, so each round spent a fraction of what was left, ~34
rounds per timed-out exec at ~36 ns; the taken branches' guarded COSTs about 3 % more.
`07689fb` where the block fits whole, the run loop hands the chain the limit and the rest
of the poll's allowance (`uam_jit_chain_refill`), and a cycle translation's chained exit
whose hop budget is spent calls `jit_br_refill`, which gives the next budget by the same
rule from the settled count, not where chain_check would stop (entries 996608 to 282085,
the same virtual time and cycles); `edd5640` a guarded constant COST right before an EXIT
under the same guard is added to that EXIT's pending cost (6502, AVR, PIC, CIP-51; not
the Z80, whose writes come between); `37c048d`, `0c1a634` `test_cycles` (refill loops at
bounds 97 to 65537 and ratios 1 and 1/12, the run loop's entries bounded, timers armed in
the pass whose budget runs out, taken branches at every tick and count, both backends);
`bc1a7ca` jitdiff's ring compiled again when the arena fills while it compiles (a harness
flaw the longer spent path exposed on AArch64). As landed (departures from 19.6, 19.7):
the cycle form's spent path calls a bridge and may jump back to the hop; a guarded COST
before its EXIT is emitted with the EXIT. Gates: identity base 260 files identical, code
only the 20 cycle and unit rows differ (40 files); default OS images 0.995 to 1.007, fuzz
rv32 havoc 1.0005; 6502 kernels on `clock=cycle` over the default geomean 1.037 (worst
1.080), 65c02 1.022 (1.056). Fuzz targets on `clock=cycle` over the instruction clock: 6502
havoc 0.945, i2s 0.939, trim 0.985 (before 0.900, 0.938, 0.966); 8051 0.988, 0.990, 0.973;
Z80 0.945, 0.975, 0.959. **Not met at this build's layout:** 6502 havoc 0.945; the target
moves 0.92 to 1.00 on the instruction clock alone with a few bytes of padding at each
chained exit, and averaged over eight paddings the cycle/insn havoc is 0.963 (0.926
before), i2s 0.957 (0.948). Mutants: 17 single-line, 2 did not build; 8 caught, 7 without
a visible effect (checks that only drop the refill or the fold, bound the host poll, or
that an exit request already covers).

C1 and C2 are independent of the JIT and land before anything a guest can see. The ABI
moves in C1, C2, C3, C5 and C7 (five times; C5 and C7 only if a model config gains its
member, 19.5); each takes the next number when it lands. Step 5 left the ABI at 58, so
the first is 59.

### 19.18 Risks, and when a stage stops

**Risks.**

- **A path out of native code that forgets the pending cost** (form L) or the instruction
  count gives a time that differs from the interpreter's by one instruction's cost. The
  jitdiff in time over random programs with random costs, and the unit-cost equivalence
  over 30 rows, are the net; the pending cost is one variable in the emitter, written by
  one function at every way out.
- **The cycle path costs more than 5.4 expected.** C0 measures before anything lands; P
  is the fallback; the bar is a decision the checkpoint can revisit, not a surprise in C4.
- **The two instantiations of the run loop and interpreter move the default's code**
  (inlining, layout). The emitted-code check says nothing about C; the bench does, with
  17.13's rule: a difference counts only after it survives rebuilding both sides aligned,
  or a disassembly shows other instructions.
- **A misread manual:** two transcriptions and a firmware measurement per ISA.
- **The gate sees cycle machines only** through the new rows and the equivalence; the
  cycle pins and `test_clock_tree` carry the rest.
- **Several harts** (C8) is new semantics (device time ahead of a hart by up to a quantum,
  timers as barriers); its rows are recorded once and then pinned.
- **Timer struct growth** touches every device's layout: the pins and fuzz A/B in C1.
- **No AArch64 hardware:** speed on AArch64 is then argued from instruction counts
  (19.7's table: equal per instruction, one more per chained exit).

**A stage stops and comes back to the user when:** the gate, the emitted code or the
device pins move on a default row; a default speed measure is outside its bar; the cycle
bar is missed with every form; a contract of 19.3 to 19.5 has to change beyond what the
proving set showed; a manual contradicts a table or a firmware sum; an interleaving or a
time differs between backends, hosts, repeated runs or cuts; a record name or a brick
type would have to change.

### 19.19 Departures from 5.4, 5.6 and 5.8 as written

- **5.4, "the increment becomes an add of the instruction's cost, and the deadline check
  stays per instruction":** the check stays at the places it is today (not a block's
  first instruction, not a continuation); the add is of the *previous* instruction's cost
  (form L), or per block (form P) if C0 so decides. The instruction count leaves the hot
  register on a cycle hart.
- **5.4, "where the cost depends on the outcome, the lifter emits the addition on that
  path":** one op, `UAM_OP_COST`, guarded or computed, not an addition per path.
- **5.4, "a hart's time never depends on another hart":** holds for its count; what it
  reads from a shared device is the machine's monotone timeline, which may be ahead of
  its own by up to a quantum (19.9).
- **5.4, "the scheduler orders events of all clocks on one timeline":** yes, in root ticks;
  and no clock may be faster than the root, so the root is the board's fastest rate.
- **5.4, "clock tree node: a derived clock, multiplier, divider, gate":** as written; a
  gate may not stand above a hart's clock in step 6.
- **5.4, cycle clock "a table per CPU model":** per model column; a unit-cost parameter of
  the hart is the out-of-order brick, not a separate brick type.
- **5.6, stall cycles "ignored on an instruction clock":** as written, and on a cycle clock
  they take effect in step 6, not with bus timing.
- **5.8, the turn runner's "slices of `--quantum` instructions per hart" and the threaded
  runner's "the JIT checks an instruction budget":** on a cycle machine the slice and the
  budget are time; instruction limits are kept exact through the time bound of 19.6.
- **5.2 and 4.3:** unchanged; the hart's clock and its cost scheme are among what is fixed
  at sealing.

### 19.20 Older sections corrected

Facts the code contradicts were corrected in place when this section was written:

- 3.2 lists the 8051 with the cores that do not model instruction timing
  (`isa/mcs51/mcs51_system.c:11-12`).
- 4.2's sketch names the cycle clock's constructor `uam_cycle_clock` (`uam_clock_cycles`
  is the conversion of `uam/dev/clock.h:16-30`).
- 4.10 says which boards the 70 runs leave out (`avr32-ref`, `xtensaeb-ref`; Xtensa only
  as lx106).
- 5.4 says where today's deadline check is (not at a block's first instruction or a
  continuation, `jit_x86.c:1510`, `jit_a64.c:1485`, `interp.c:89`), and that its one
  add and one branch rely on an increment of one.
- 16.2 names the counters that read the instruction count rather than the clock
  (`rv_system.c:155-167`, `mips_system.c:437`, `isa/x86/x86.h:494-497`) and the three
  users that are not devices and still name the scheduler (rules, the link node, the
  host loop; `rules.c:789`, `link.c:196-229`, `hostloop.c:275`), which C1 moves onto
  clock calls.

5.6's "the scheduler [calls `sync`] before the device's own events" is not corrected: 16.6
records the departure and the code follows 16.6 (`devices/mcs51_timer.c:141-145`). The
comment of `src/include/uam/sched.h:6-11` describes one hart (with several, `idle`
absorbs the others' counts, `run.c:193-198`); C1 corrects it.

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
3. **All five 8-bit families get cost tables** (8051/8052 and cip51, Z80, AVR, 6502, PIC,
   every model), the proving set first (19.12). *Not taken: the proving set only, or also
   in-order 32-bit cores, better done with bus timing.*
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
   share instruments.** The emitted-code check and the `--stats` additions are built once,
   in step 5's stage 0 (18.7; built, `532ed87`, `83f2be1`), and C0 uses them (19.1,
   19.17). *Not taken: step 6 alone
   next, step 5 waiting; or steps 7 or 8 before step 6.*
