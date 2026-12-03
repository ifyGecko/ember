# REDESIGN: performance and determinism together

Status: brainstorm. Nothing here is started. This note records what came up while asking
whether ember could carry a PS3 (Cell Broadband Engine) emulator, why it could not today,
and a general architecture that would let ember be fast on large heterogeneous
multiprocessor machines while staying exactly deterministic for snapshots and fuzzing.
Every existing board must keep working unchanged. The PS3 is the motivating example, not
the goal.

Reference used for PS3 detail: rpcs3 (`~/rpcs3`, `rpcs3/Emu/Cell`, `rpcs3/Emu/RSX`).

---

## 1. The motivating machine: the PS3

| Part | What it is | Why it matters to ember |
|---|---|---|
| PPU | 64-bit PowerPC (Book III-S), 2 hardware threads, FPU, AltiVec (VMX, 128-bit), 3.2 GHz | ember has 32-bit PowerPC only (`isa/ppc32`); the lifter treats 64-bit instructions and AltiVec as illegal |
| SPU x 6 usable (7 on die, 1 reserved by the OS) | Its own ISA: 128 registers of 128 bits, every instruction a SIMD op; a private 256 KiB local store; reaches main memory only by DMA (the MFC) and channel instructions | a second, unrelated ISA in the same machine; vector-only; ember's multiprocessor boards are all one ISA |
| MFC | Per-SPU DMA engine: GET/PUT, tag groups, list DMA, atomic reservations on 128-byte lines (`getllar`/`putllc`), mailboxes, signal notification | explicit, recognisable cross-core interaction points (see 4.2) |
| RSX | NVIDIA-derived GPU, command FIFO, its own local memory | an enormous device model; must render on the host GPU |
| OS | hypervisor (lv1), kernel (lv2), system libraries (PRX modules) | low-level (boot real firmware on modelled hardware) or high-level (replace the OS layers) |

Size of rpcs3's subsystems (lines of C++ and headers, `rpcs3/Emu`): Cell about 260k (of which
system-library replacements about 135k and lv2 about 44k), RSX about 133k, I/O about 26k.
Interpreters alone: `PPUInterpreter.cpp` about 7.9k lines, `SPUInterpreter.cpp` about 3.4k,
`SPULLVMRecompiler.cpp` about 10.9k.

### 1.1 Two routes into a PS3 emulator

- **Low-level:** boot real system firmware (lv1/lv2) on modelled hardware. This is ember's
  natural fit (real firmware, modelled devices) and the route nobody has finished.
- **High-level (rpcs3's route):** load the game executable and replace the OS with native
  code (ember's PC hooks). Faster to results, but large, and it uses none of ember's
  strengths.

### 1.2 Suggested first milestones (for a research-grade emulator)

1. `isa/ppc64` integer lifter (no AltiVec) on a `cell-ref` board.
2. A test executable or lv2-style program with a few system calls hooked.
3. The IR's V profile (section 5.1), then AltiVec.
4. `isa/spu`, mixed-ISA execution, then the MFC.
5. RSX only as far as the research needs (for example capturing command buffers).

---

## 2. Where ember stands

Numbers from `docs/jit-perf.md` ("Parity across ISAs", JIT, whole bench run):

| Guest | MIPS |
|---|---:|
| RV32 | ~2200 |
| MIPS32 | ~2100 |
| PowerPC (32-bit) | ~1645 |
| ARM / Thumb-2 | ~1380 |
| x86-64 | ~1320 |

Single-core scalar speed is good. (An early note in this brainstorm quoted 255 MIPS; that was
the pre-optimisation OVMF baseline and is out of date.)

What ember is today, as far as this note cares:

- An IR with widths 1-64 bits. The `V` (128-bit, vector) and `F` (float) opcode ranges are
  reserved but not defined (`docs/uam-isa.md`, sections 1 and 11). Floating point goes
  through `HELPER`.
- Per-block translation; temporaries in host registers within a block; guest registers in
  the register file in memory between blocks.
- Several processors (`-o cpus=N`) are interleaved deterministically in instruction slices by
  processor 0's executor, on **one host thread**. Where the interleaving stands is machine
  state, so split and restored runs interleave as one run.
- Memory through the bus with an inline data-TLB probe in the JIT; pages holding translated
  code carry a tag the inline probe never matches, so stores to them take a slow path.
- Devices run synchronously, on the CPU thread, when the guest touches them.
- Links between emulations with free, loose or exact timing through a hub that grants time
  (`docs/link.md`).

---

## 3. Problems: why a PS3 game would crawl on ember today

Rough order of cost.

### 3.1 All processors on one host thread (the largest factor)

The PS3 runs the PPU (2 threads) and up to 6 SPUs, all at 3.2 GHz: about 8 guest cores. On
one host thread, ~1.6 G guest instructions/s shared 8 ways is ~200 M per guest core against
~3.2 G on hardware: **about 15x short before anything else**. This is a consequence of
ember's single global deterministic interleaving.

### 3.2 No vectors or native floating point in the IR

Every SPU instruction is a 128-bit op, usually 4 floats. AltiVec and FPU code is most of a
game's hot math. Through `HELPER`, each vector op is a C call with spills to and reloads from
the register file: one host SIMD instruction becomes dozens of host instructions. Ember's own
Xtensa notes show helper-heavy cores at about half the speed of the others. Estimated
another **5-20x** on SPU-heavy code.

### 3.3 Block-at-a-time translation, guest registers in memory

Guest registers are loaded and stored at block boundaries. The SPU has 128 vector registers
and mostly runs tight kernels. rpcs3's SPU LLVM recompiler analyses the whole SPU program,
keeps values in host registers across blocks, and runs LLVM's optimiser. Ember's template
JIT is right for firmware and leaves a lot on the table here.

### 3.4 Always-on correctness overheads (small each)

- An instruction-count check per guest instruction (`inc r13; jg stub`).
- A software data-TLB probe per load and store. rpcs3 reserves the 4 GiB guest space in the
  host, so a guest load is about one host load (base plus offset).
- Precise faults: deferred register writes and fault bookkeeping.

### 3.5 PS3 patterns that the current design punishes

- **SPU code is reloaded constantly** (programs and overlays DMA'd into local store).
  Code-page store tracking would retranslate again and again. rpcs3 caches SPU programs by
  content hash.
- **Spinning cores burn their slices.** PPU/SPU synchronisation uses reservations,
  mailboxes and spin loops. Ember's idle skip only applies when *all* processors wait.
- **Devices on the CPU thread.** RSX command processing and rendering would compete with the
  CPUs instead of running on their own thread and the host GPU.

### 3.6 Rough sum

3.1 (~15x) times 3.2 (5-20x on SPU work) gives roughly **1-5% of real speed**: well under
1-2 FPS where a game targets 30. 3.3-3.5 are engineering. 3.1, and partly 3.2, are design
decisions: they are why ember can snapshot, replay and fuzz exactly.

---

## 4. Can threads and determinism coexist?

Yes. Determinism does not require one thread; it requires that **every interaction between
cores happens in the same order, with the same values, on every run**. Between interactions,
cores can run in parallel freely. Known approaches (parallel discrete-event simulation;
deterministic multithreading such as CoreDet, Kendo, DMP, DThreads; record/replay such as rr,
ReVirt):

### 4.1 Three techniques

1. **Quantum barriers with buffered writes.** Each core runs N instructions on its own host
   thread. Stores to shared memory go to a per-core buffer or copy-on-write pages, applied in
   a fixed order (core id) at the barrier. Snapshots at barriers.
   *Cost:* a barrier per quantum and write buffering; cross-core visibility delayed by up to
   one quantum (legal for weakly ordered PowerPC, but a spinlock handoff takes a quantum).
   Short quanta give fidelity, long quanta give speed.
2. **Conservative synchronisation in virtual time.** Each core runs ahead on its own clock
   (instruction count). At an interaction point it waits until every other clock has passed
   that time; interactions resolve in (virtual time, core id) order.
   *Cost:* exact, no added latency; speed depends on how often cores interact.
3. **Record and replay.** Run free and log the interleaving.
   *Cost:* fine for reproducing a crash, poor for fuzzing: each new input makes a new
   interleaving.

### 4.2 Why the PS3 suits technique 2

SPUs **cannot touch shared memory directly**. They see only their local store; everything
else goes through explicit operations:

- MFC DMA (GET, PUT, tag-group waits);
- reservations (`getllar`/`putllc`);
- mailboxes, signal notification, events.

So an SPU can run unsynchronised until it issues a channel instruction, and SPU kernels
usually compute for thousands of instructions between DMAs.

The PPU's two hardware threads (and the lv2 threads scheduled on them) share memory with
plain loads and stores, so the practical split is: **the PPU deterministic on one host thread,
each SPU on its own host thread, synchronised at channel operations**.

The wrinkle: a DMA GET at virtual time *t* must read main memory as the PPU had it at *t*.
Either the SPU waits for the PPU to catch up, or the PPU keeps versioned copies of pages it
writes so it can run ahead, or DMA results become visible at fixed epoch boundaries
(technique 1 for DMA only). Real DMA is asynchronous with latency, so correct games tolerate
the latter.

### 4.3 Expected payoff

- Free-running on 8 host cores: up to ~8x, not repeatable.
- PPU on one thread, SPUs parallel and deterministic: perhaps **3-6x** over today, depending on
  DMA density. The PPU thread then becomes the limit.

---

## 5. A generic architecture

Principle:

> A run is **deterministic** if every observation that crosses from one core to another
> happens at a defined virtual time, in a defined order. It is **fast** if such observations
> are rare and ember can recognise them without checking every instruction.

Ember stops having one global interleaving and gets **execution domains** joined by
**timestamped interactions**. The board declares the structure; the core enforces it.

### 5.1 IR: the V and F profiles (independent of threading; do first)

- **V:** 128-bit values and lane ops (8/16/32/64-bit lanes; add, sub, mul, shifts, shuffles
  and permutes, compares to masks, select, saturating forms, horizontal ops kept minimal).
- **F:** native float ops with rounding, NaN propagation, denormal and exception-flag
  behaviour stated explicitly (per-op flags or modes the lifter picks), so results are
  bit-exact on every host.
- The JIT maps ops to host SIMD (SSE/AVX, NEON) where the host is exactly right, and to
  helpers where not.
- Beneficiaries: x86 SSE, ARM NEON/VFP, MIPS and Xtensa FPUs, AltiVec, SPU.
- Open: keep the opcode count small (ember's design goal 1). Perhaps a lane-width field plus
  a handful of generic lane ops instead of one opcode per host instruction.

### 5.2 Execution domains

- A **domain** is a set of harts that share memory at instruction granularity. It runs as
  ember runs today: one host thread, deterministic slices.
- A machine is **one or more domains**, each on its own host thread.
- **A single-domain machine is today's ember.** Existing boards keep identical behaviour and
  state hashes. This is the compatibility invariant for every phase.
- Each hart carries its own ISA module, so a machine (or a domain) can mix ISAs: PPU and SPU,
  Cortex-A and Cortex-M, CPU and DSP, the two cores of an ESP32 run apart.

### 5.3 Sharing classes on the bus

The board labels every region:

| Class | Meaning | Cost |
|---|---|---|
| private | mapped by one domain only (SPU local store, tightly coupled memory) | none: inline fast path |
| owned | one domain owns it; an access from another domain is an interaction | a synchronisation point |
| port | message channels: mailboxes, doorbells, DMA queues | a timestamped message |

Implementation reuses the code-page trick: an owned page is tagged so another domain's inline
probe never matches it, and only crossing accesses reach the synchronisation code. Private
memory pays nothing.

### 5.4 Virtual time with lookahead

- Each domain has its own clock in ticks; the board sets each domain's rate (PPU, SPU and RSX
  differ).
- Conservative synchronisation: a domain may run until `min(other clocks) + lookahead`.
- Lookahead is declared per connection by the board (for example a DMA's minimum latency).
  Larger lookahead, more parallelism.
- Interactions resolve in `(virtual time, source domain, sequence number)` order.
- The link hub's exact mode is likely the same idea between processes. Not yet checked: how
  much of `src/host/link*` can be reused inside one machine.

### 5.5 Policy for memory several domains read and write directly

For boards whose cores share memory with plain loads and stores but want parallel speed
(SMP ARM, the PPU's two threads), a board or user picks:

- **same domain:** today's behaviour, exact interleaving, one thread;
- **quantum:** parallel threads, shared stores buffered and applied in a fixed order at
  barriers; deterministic, visibility delayed up to one quantum;
- **free:** no synchronisation, fastest, not deterministic, for play only.

Fuzzing and snapshots require a deterministic mode.

### 5.6 Asynchronous host-side devices

> A device may do its work on any host thread at any time, as long as everything the guest
> can see comes back as timestamped events.

The RSX renders on the host GPU in parallel; frames to the screen are output only. Completion
interrupts, readbacks and labels written to memory reach the guest at a deterministic virtual
time. The same rule covers network, disk and audio backends.

### 5.7 Snapshots, fuzzing, debugging

- **Snapshot:** all domains stop at a common virtual time (global barrier). Saved state is
  every domain plus messages in flight.
- **Fuzz inputs** enter through the same timestamped ports; replaying an input replays the
  run.
- **Determinism tester (new):** run one workload under randomised host thread scheduling
  (random yields, delays, thread affinities) and compare state hashes. Proves the threaded
  executor never leaks host timing into the guest. Belongs in `meson test`.
- gdb stub and monitor: all-stop means a global barrier; per-domain stepping needs thought.

### 5.8 Raw speed, for every board

- **Translations cached by content hash:** reloaded or overlaid code (SPU programs, but also
  bootloaders that decompress and copy code) is reused, not retranslated.
- **A shared, thread-safe translation cache** for harts of the same ISA: read-mostly, readers
  take no lock (RCU-style epochs; the JIT already has epochs for links).
- **Optional host-mapped guest RAM:** reserve the guest address space in the host so RAM
  loads are direct host loads; shared and MMIO pages are protected and fault into the slow
  path. The software data TLB stays as the fallback and for hosts or guests where mapping
  does not fit (64-bit guest spaces, sub-page regions).
- **Registers across chained blocks:** keep hot guest registers in host registers across
  linked blocks (a region or trace compiler), for register-heavy ISAs (SPU, AltiVec).
- **Idle and spin skipping per domain**, not only when all processors wait.

---

## 6. How the PS3 maps onto it

- **Domains:** PPU (both hardware threads), SPU0-5, RSX: eight host threads.
- **Private:** each SPU's local store, no cost.
- **Ports:** MFC DMA, reservations, mailboxes, signals: timestamped messages, DMA latency as
  lookahead.
- **Owned:** main memory by the PPU domain; DMA GETs see it as of their timestamp (wait,
  versioned pages, or epoch visibility; 4.2).
- **RSX:** asynchronous on the host GPU; completions and labels as timestamped events.
- **Translations:** SPU programs cached by content hash.
- **Modes:** deterministic for fuzzing, snapshots and debugging; free for play.

---

## 7. Costs and limits

- Ember's core contract changes: the executor, the bus, snapshots, the ABI. Every phase must
  keep single-domain boards byte-identical.
- **One domain is still one thread.** The PPU stays the bottleneck; cores that interact
  constantly turn back into sequential execution.
- Snapshots, gdb and the monitor become multi-threaded concerns.
- Bit-exact float across hosts constrains which host SIMD instructions the JIT may use.
- Even with all of this, playable PS3 speed probably also needs a stronger optimising
  backend for SPU kernels than a template JIT (3.3).

---

## 8. Suggested order

1. **V and F profiles** in the IR, interpreter and both JITs. Independent, helps every ISA.
2. **Domains and sharing classes on one thread.** Verify the model while output stays
   identical.
3. **One host thread per domain**, virtual-time synchronisation, the determinism tester.
4. **Asynchronous devices, content-hashed translations, host-mapped RAM.**
5. **PS3 board** (section 1.2) on top.

---

## 9. Open questions

- Is the link hub's exact mode reusable as the intra-machine scheduler, or only conceptually?
- How small can the V profile stay while covering SSE, NEON, AltiVec and SPU without one
  opcode per host instruction?
- Float determinism: which host instructions are bit-exact for which guest modes (x87,
  AltiVec non-Java mode, SPU single precision's lack of denormals and its saturation)?
- DMA visibility: wait, versioned pages, or epochs? Which do real games tolerate?
- What quantum length keeps SMP boards usefully parallel in quantum mode without breaking
  guests that assume fast spinlock handoff?
- Per-domain snapshots for fuzzing (resume only the domain under test, replay messages from
  the others)?
- How does the gdb stub present domains: one inferior with threads, or several inferiors?
- Low-level or high-level PS3? Decides whether the first board needs lv1 hardware models or
  lv2 system-call hooks.
- Is a region/trace compiler (5.8) in scope for ember, or a separate backend a board can opt
  into?

---

## 10. Review against the implementation (2026-12-02)

Checked against `src/exec/run.c` (`run_smp`, `clock_to`), `include/uam/sched.h`,
`include/uam/exec.h`, `docs/link.md` and `docs/architecture.md`.

**Verdict.** The design gives determinism and speed to machines whose cores interact through
explicit channels (SPUs, CPU plus DSP, an application core plus a microcontroller core). It
does not give both to cores that share memory with plain loads and stores, so it is not yet
"any board, by design". A busy multi-socket x86 machine is the case it does not solve.

### 10.1 What holds

- The principle of section 5 is right: only the order of cross-core observations in virtual
  time matters, and host threads are then an execution strategy the guest cannot see.
- Section 5.4 exists already: the link hub's `exact` mode is conservative synchronisation
  with a port's latency as the lookahead, a waiting machine's promise to stay quiet included.
  The node side (`src/core/link.c`) knows no transport. Open question 1 is mostly answered.
- The order of section 8 is right. Step 2 defines the semantics on one thread; the threaded
  executor of step 3 then has a reference to be compared with.
- The V and F profiles help boards that exist today (x86 SSE goes through helpers).

### 10.2 Gaps

1. **Quantum mode (4.1 technique 1, 5.5) breaks atomics as written.** Two cores that both
   run a store-conditional or a locked compare-and-swap on one word within a quantum both
   succeed against their own buffers. Weak ordering does not allow that. Atomic operations
   and fences must be interactions, and lock-heavy code is then sequential again. A core
   must also read back its own buffered stores.
2. **Plain shared memory has no lookahead.** The `owned` class helps only where a board can
   declare a latency. An owner at time *t* cannot know that nobody reads at *t*+1, so
   conservative synchronisation degenerates to lockstep. Without something more (section
   10.3), a busy 64-processor guest stays one thread at 1/64 of the speed per processor.
   Firmware is the kinder case: parked processors cost nothing once spin and idle skipping
   are per hart.
3. **Interrupt and reset lines between domains are not covered.** A `signal.h` sink is
   called synchronously. An IPI or a device interrupt into another domain is an interaction
   with no latency and removes every lookahead. Every edge between domains needs a declared
   minimum latency: lines, DMA and timers, not only regions and ports.
4. **Today's clock is not per hart.** With several processors the shared clock follows
   whichever one runs (`clock_to`): now = the sum of all instruction counts plus idle ticks.
   Each of N processors therefore runs at 1/N of the timer rate, and a processor's time
   depends on what the others did. Per-domain clocks with rates (5.4) contradict that, and
   the "byte-identical" invariant of 5.2 would keep it for every multiprocessor board.
   Decide once whether those boards' hashes may change.
5. **Time is an instruction count.** Older game consoles and DSP systems need cycle costs
   per instruction and devices that are brought up to an access's timestamp. That fits the
   principle of section 5, and nothing here says so. The 6502, Z80, AVR and PIC cores list
   instruction timing as not modelled.
6. **The cost goes with 1/lookahead.** The link figures for busy guests: 7.4x slower at
   500 us of latency, 22x at 50 us, 205x at 5 us. Those include a socket round trip per
   grant; a grant inside one process is far cheaper, but the shape stays. The 3-6x of 4.3
   needs a DMA latency of tens of thousands of instructions. Not measured.
7. **One bus per machine.** Processors share the bus. A machine of unlike chips (an SPU's
   local store, a microcontroller core beside an application core, a management controller
   beside the host) needs an address space per domain, with shared backing mapped into
   several.

### 10.3 Smaller points

- Fuzzing stays one thread per instance. A global barrier per restore would cost exec rate,
  and parallel workers scale already. So a multi-domain machine must also run on one thread
  with the same result, which is what the determinism tester compares against.
- Host-mapped RAM fights guards, redzones, the uninitialised-read check and dirty tracking:
  page protection changes in a threaded process are expensive. Optional, as 5.8 says.
- Bit-exact float: reciprocal and reciprocal-square-root estimates differ between host
  vendors, and NaN payloads between host ISAs. Those stay helpers.
- Speculative slices are worth a look for shared-memory SMP: run the slices of a round in
  parallel on isolated views, record the pages read and written, and run again, in order,
  any slice that touched what an earlier processor wrote. The result is the sequential
  interleaving's, so the semantics stay today's. It pays only with quanta far above 4096.
  Not worked through.

---

## 11. Revised direction (2026-12-02)

Still a brainstorm. This replaces sections 5.2-5.5 and 8 where they differ; sections 5.1,
5.6 and 5.8 stand.

### 11.1 Missing pieces or a new architecture?

Mostly missing pieces. The core holds:

- Determinism is built in already. Virtual time consults no host time, and a snapshot keeps
  even where the multiprocessor interleaving stands. The work is to extend it, not to
  retrofit it.
- The interfaces are the right ones. IR, ISA module, bus, scheduler, signals, devices and
  boards are apart, and twelve unlike ISAs fit them, Harvard 8-bit parts with banked
  registers and no exceptions included.
- The synchronisation algorithm exists (link `exact`).

**One architectural change: time** (11.3). It changes the `sched.h` contract, the executor,
both JIT backends and every device that reads the time, and the rest stands on it.

**Assumptions to loosen, not to redesign:**

- one machine is one bus, one ISA and one thread;
- the runner, the monitor, the gdb stub and the fuzz harness address exactly one machine;
- signals and device calls are synchronous (to change only at boundaries between machines).

**Additions:** the V and F profiles; word-addressed regions and a few saturating and
fractional IR ops (11.7); shared regions and timed lines between machines and a threaded
runner (11.2, 11.4); timestamped completions of host-side devices and an input log (11.6).

**Neither:** parallel speed for shared-memory SMP. An open problem in general. Ember stays
exact there on one thread; 11.5 is an optional experiment on top.

### 11.2 Three layers; the board picks the boundaries

| Layer | For | Size of the change |
|---|---|---|
| A world of machines | loosely coupled chips | moderate in the core, large in the tooling |
| Unlike harts in one machine | tightly coupled chips | modest; not verified |
| Speculative epochs (11.5) | shared-memory SMP speed | research |

**A board is a world of machines.** Ember runs several machines on one thread already, in
exact time, with one consistent snapshot of all (`uam_link_world_run`). Use that as the
board model instead of domains inside the executor (5.2):

- each chip is a machine with its own bus, its own clock and today's executor, untouched;
  a board of one chip is what it is today by construction;
- a PS3 is one PPU machine, six SPU machines and an RSX node; a server board is the host
  processors and a management controller;
- missing: memory regions shared between machines, interrupt and reset lines carried as
  timed messages, and a runner that gives each machine a host thread.

**Rule for the boundary:** a boundary between machines is worth having only where a latency
can be declared, of at least a few thousand instructions. Everything else belongs in one
machine.

**Unlike harts in one machine.** Two chips that share RAM with plain loads and stores (an
application core and a microcontroller core on one memory, dual-port RAM) have no latency to
declare: across machines every access would be a timed message. They sit in one machine,
which then needs harts of several ISAs and a bus per hart. `uam_cpu` carries its own `isa`
and `bus` pointers already; what else assumes they are the same for every processor has not
been traced.

What the world model hides:

- **Tooling is probably the larger half.** Runner, monitor, gdb stub, rules, guards and
  traces assume one machine, and fuzzing is refused on hubs. A board of machines needs all
  of them to address "chip 3, processor 0".
- **Thread safety is not audited.** The core was written for one thread; the origin
  provider and logging may be process-global. Not checked.
- **The grant path needs a fast form** (11.4). Ports and queues were designed for sockets.
- **Nothing here helps 64 x86 processors.** That is one machine, hence 11.5.

### 11.3 Time per hart, in cycles (first, everything depends on it)

- Each hart owns a clock at a rate the board declares. A hart's time never depends on what
  another hart did. (Today: one clock, the sum of all instruction counts; 10.2 item 4.)
- The lifter gives each instruction a cycle cost from the CPU model, 1 by default. The JIT
  adds a block's total once and corrects at access points. Possibly cheaper than today's
  increment per instruction; to be measured.
- **Devices catch up lazily:** a device is brought forward to the timestamp of the access
  that touches it. A video chip or a DSP's sample clock stays exact without a step per
  cycle. This is the principle of section 5 applied to devices.
- Cost: the hashes of every multiprocessor board change, once.

### 11.4 Grants without a round trip

The JIT checks an instruction budget in every block already. The grant becomes that budget:

- each machine publishes its clock and its promise to stay quiet (until its next timer) in
  an atomic;
- a machine whose budget runs out reads its neighbours' and takes a new one; it waits only
  on the machines the board's wiring says can reach it, not on a global minimum;
- the hot path pays nothing new: one atomic read per lookahead.

### 11.5 Shared-memory SMP: speculate, then fall back (research)

- Run an epoch of every processor in parallel against the epoch's starting state. Each
  records the pages it read and wrote; the code-page tag makes only the first touch slow.
- If no processor touched a page another wrote, commit: the result is the sequential
  interleaving's.
- Otherwise roll the epoch back (the incremental snapshot machinery) and run it with today's
  interleaver.
- Deterministic because a conflict follows from guest state, never from host timing. The
  epoch length adapts from past conflicts, which are machine state too.
- Device accesses and anything else outside a processor's own state end its speculation.

Expected: compute-bound threads and firmware bring-up run in parallel; a kernel under lock
contention mostly falls back. Not prototyped. False sharing at page size may hurt more than
expected; the bus's 64-byte line tracking suggests a finer grain. A prototype before a plan.

### 11.6 Host-side devices and outside input

- A host-side result (GPU, disk) gets its timestamp from the model, not from when the host
  finished. Virtual time waits for the host, never the reverse.
- Input from the world (keyboard, a live network) is the only real nondeterminism. Logged
  with timestamps at the machine's boundary, a run replays exactly. This is record and
  replay (4.1 technique 3) at the one place it costs little.

### 11.7 DSPs and other odd machines

Mostly lifter work. The core needs:

- **word-addressed memory:** a region declares its address unit, so an address counts 16-
  or 24-bit words;
- **odd widths:** 24-, 40- and 56-bit values in 64 bits with masks; saturating and
  fractional arithmetic as a few IR ops, not helpers;
- **cycle costs** (11.3): DSP code is written against sample timing.

Zero-overhead loops and delay slots are solved already (Xtensa, MIPS).

### 11.8 One reference, always

A world's run on one thread is the definition. The threaded runner and the speculative mode
are optimisations that must give the same state hash, checked in `meson test` under
randomised host scheduling (the determinism tester of 5.7). Fuzzing keeps using the
one-thread form.

### 11.9 Order (replaces section 8)

1. **Time per hart, in cycles** (11.3).
2. **V and F profiles** (5.1), in parallel; independent of the rest.
3. **A board as a world, on one thread:** shared regions and timed lines between machines;
   unlike harts and a bus per hart in one machine; the tooling's addressing.
4. **Atomic grants and a thread per machine** (11.4), with the determinism tester.
5. **Host-side devices and the input log** (11.6); content-hashed translations and the rest
   of 5.8.
6. **A prototype of speculative epochs** (11.5), before deciding anything about it.
7. Word-addressed regions and DSP ops (11.7) when the first such board asks for them.

### 11.10 Open

- Which target board decides the priorities? If it is the multi-socket x86 one, the world
  model is the wrong place to start.
- May the hashes of multiprocessor boards change once (11.3)?
- What does a shared region between machines look like to the bus: owned by one machine
  with timed access from the others, or copied at epochs?
- How does the fuzz harness treat a world: all machines restored together, or one under
  test with the others' messages replayed (section 9)?

---

## 12. What else stands between ember and "any machine" (2026-12-02)

A survey of the tree beyond timing and threads. Checked in the code unless a line says
otherwise. Nothing here is started.

### 12.1 Core limits that would block some machines

- **An access does not say who made it.** `uam/access.h` has byte order, alignment,
  unprivileged, physical, fetch and debug: no master and no security state. x86 SMM works
  around it with an offset on the address (`UAM_X86_SMM_VIEW`). TrustZone, a bus view per
  master, an IOMMU and PCI requester ids need the same two things: attributes on the access
  and an address space per master. This is 10.2 item 7 seen from the bus.
- **A signal is one integer level into one sink** (`uam/signal.h`). No open-drain or
  multi-driver wire, no analogue value, no bundle of wires. Shared interrupt lines, I2C
  lines and tri-state buses need them.
- **No clock tree, reset tree or power domain.** `uam/dev/clock.h` converts ticks to a
  device's frequency and nothing more; reset is the machine's, plus each device's `reset`
  op. Firmware of nearly every SoC reprograms PLLs, gates clocks and resets one block at a
  time. Clocks belong with 11.3: a hart's rate is a node of the tree.
- **Topology is fixed when the board is built.** No hot-plug path was found: cartridges,
  USB devices that come and go, processor and PCI hot-plug.

### 12.2 Performance limits for whole classes of guest

- **Every address-space switch throws work away.** `uam_cpu_xlate_changed` flushes the data
  TLB and drops code translated through non-fixed mappings; nothing is tagged with an
  address-space id. Firmware rarely notices. A guest running an operating system with
  processes switches all the time. Expected to be the largest single cost for such guests;
  not measured.
- **A translation cache per processor:** 64 processors translate one kernel 64 times (the
  shared cache of 5.8).
- **Helpers are opaque to the optimiser.** 5.1 lifts that for float and vectors only.

### 12.3 Generic work every board author repeats today

- **Register tables.** `docs/architecture.md` has declarative registers as planned. The
  largest multiplier: fields, write-one-to-clear, reset values, and save/restore, traces and
  `describe` for nothing.
- **Peripheral buses.** There are PCI, ATA and links. No I2C/SMBus, SPI, SD/MMC, USB, GPIO
  bank, CAN or MDIO framework, and none of the common parts on them (SPI flash, EEPROMs,
  PHYs).
- **Presentation.** `host.h` has console, network and block backends. The VGA renders into
  a buffer nothing shows. A game console needs video out, audio out with resampling, and
  controller input, all through the input log of 11.6.
- **Floating point.** MIPS, PowerPC, Xtensa and the x87 each have their own FPU code. One
  shared software float core would also be the reference for the F profile.
- **Storage media.** Raw NAND with its spare area and ECC, and eMMC.
- **Scaffolding.** A generic software TLB/MMU helper and an interrupt-controller base, so a
  new ISA or SoC does not write them again. A judgement: the existing ones were not compared
  for overlap.

### 12.4 ISA coverage

Breadth, not architecture, but it decides what "anything" means. x86-64 is the only 64-bit
guest. Missing: AArch64, RV64, MIPS64, PPC64, Cortex-M, the older ARMs, m68k, SuperH, SPARC;
and a hypervisor mode or two-stage translation in any ISA.

### 12.5 Ranking

1. **Access attributes and an address space per master.** They change the bus contract,
   and cost least before more devices exist.
2. **Address-space tagging** of the data TLB and translations. It gates every guest with an
   operating system.
3. **Register tables and the peripheral-bus frameworks.** Where board authors spend their
   time.

Clock and reset trees go with step 1 of 11.9; presentation with step 5.
