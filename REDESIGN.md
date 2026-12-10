# REDESIGN: a framework of bricks

Status: steps 1 to 3 of section 12 are done (2026-12-06, 2026-12-08 and 2026-12-10): the
cache fixes of the default hart; the model of section 4, which is what the tree is built
on; and the contracts of every kind, section 16. Sections 4.5 to 4.10 describe the model
as it landed, section 16 the contracts as they landed (16.12 says how). The next is step 4.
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
| x86-64 and AArch64 hosts | always, native float and vectors included (5.2). Today: tested for the x87's software format, and for the PowerPC FPU helpers, which compute on the host's FPU and are pinned by a vector file that passes on both (`tests/unit/test_ppc_fpu.c`). The MIPS FPU and x86 SSE float, which also compute on the host's FPU, are not checked |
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
  one clock. The 6502, Z80, AVR and PIC cores list instruction timing as not modelled.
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
  losses first listed here are fixed (5.2). What stands:
  - every address-space switch calls `uam_cpu_xlate_changed`: the data TLB (4 sets of
    2 x 1024 entries, a set per privilege class) is cleared, every chain link is unpatched
    one by one, the ISA's walk cache is dropped, and each translated block re-runs
    `isa->translate` at its next lookup. Nothing is tagged with an address-space id; x86
    has no PCID, ARM models no ASID;
  - **every change of privilege unlinks the chained blocks** (the link epoch moves): each
    system call and interrupt. 4.66 M epochs on MIPS in the workload;
  - a block whose mapping went away is dropped at its next lookup and lifted again when the
    mapping returns: 336 016 times on MIPS in the workload, most of what that guest still
    pays;
  - some invalidations that name an address still drop everything (Book E, AVR32, Xtensa,
    MIPS pages larger than 4 KiB), and so do mode changes outside PowerPC (MIPS
    `Status.ERL`, ARM `SCTLR.M`, x86 CR0/CR4/`EFER.NXE`, SMM entry and exit);
  - translated blocks are keyed by virtual pc, one block per pc: two processes with
    different code at one address evict each other at every switch, and so does code run
    under two privilege keys.
- **A translation cache per processor.** 64 processors translate one kernel 64 times.
- **Reloaded code is retranslated** (overlays, programs copied into place again and again).
- **Time is skipped only when every processor waits.** A waiting processor gives up its
  slice, but the clock still runs at the others' pace.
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
uam_clock   *ck = uam_clock_cycles(m, 8000000);         /* 5.4: placing it is the choice */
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
  checks' table on the interpreter and on the JIT (70 runs over every reference board),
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
throughput stayed within noise. What is left for the bricks below is in 3.2: links that do
not survive a privilege change, blocks dropped and lifted again, one block per pc.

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
| **tagged** | data TLB and translations tagged with an address-space id | one more operation in the inline probe; wider keys |
| **shared translations** | one translation cache for a group of like harts | read-mostly sharing; readers take no lock (the JIT has epochs already) |
| **translations by content** | translated code kept by a hash of the guest code | a hash per translated block |

*Why tagged:* a guest with processes switches address space constantly, and each switch
clears the data TLB, unlinks every chained block and makes every block prove its mapping
again. This gates every operating-system guest: a router's, a server's.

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
  instruction and branches to a stop stub when the deadline passes, and writes the count
  back before every bridge to C (device access, fault) and at the block's end. With costs:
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
| Router running an OS | tagged caches; peripheral buses, MDIO, NAND |
| SoC with unlike cores sharing RAM | unlike harts; an address space per core; clock tree and reset domains; cycle clock |
| DSP board | cycle clock; word-addressed regions; an ISA with the Q profile; devices with `sync` |
| 8-bit / 16-bit console | cycle clock with bus timing; devices with `sync`; video, audio, input; recorder |
| Console with a main processor and DMA-coupled vector coprocessors | a machine per processor; ports and shared regions; threaded runner; cycle clocks (cost 1); translations by content; ISAs with V and F; region tier; a device doing host-side rendering |
| Server board, firmware phase | further address spaces (SMM) |
| Server board, OS with every core busy | tagged caches; shared translations; cycle clock (cost 1); the speculative hart runner if it proves out |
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
   rest; can run beside steps 1 to 3.
5. **Tagged caches** (5.2). Step 1 has shown what is left (3.2). The workload switches
   address space too rarely to size this step; it needs a heavier one first.
6. **Cycle clock** (5.4): a clock per hart, cost tables, costs in both JITs, per-hart idle
   and spin skipping; the clock tree. Needed by steps 10 and 13; steps 8 and 9 do not wait
   for it.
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
- The three cache fixes of 5.2 recovered 1.4x (MIPS) to 6.7x (PowerPC) on the OS workload.
  How much is left for tagging on a guest that switches address space as often as a busy
  operating system does? The workload does not show it.
- Does the number of data-TLB sets stay a build-time constant, or become what a hart
  allocates for the classes its ISA has?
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
(step 5).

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
  parameters of the ISA module.
- **Timers are armed on a clock,** in that clock's ticks. One machine has one timeline:
  when a machine holds several clocks (step 6), the scheduler orders all their timers on
  it. Step 3 writes the functions so that nothing a device calls names the scheduler;
  what stands behind a second kind of clock is step 6's.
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
