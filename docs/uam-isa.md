# UAM-IR: The Universal Abstract Machine Instruction Set

Version 0.1 (draft) — core integer profile

This document defines the instruction set of the Universal Abstract Machine (UAM): the
ISA-neutral intermediate representation that every guest instruction set is lifted into and
that every execution backend (interpreter, JIT, analysis pass) consumes. It is the single
contract between *frontends* (ISA modules) and *backends*. See `architecture.md` for how the
IR fits into the rest of the emulator.

---

## 1. Design goals

1. **Small but proficient.** 47 opcodes, plus the instrumentation ops `COV` (§7.5), `CMPLOG` (§7.6) and `FRAME` (§7.7), which only passes insert. (The native JIT was added without adding any: the
   optimizer and an inline memory fast path carried the speed, so the universal opcode set
   stayed exactly as below.)  Enough to express real ISAs (RISC-V, ARM, MIPS,
   PowerPC, x86) directly, without encoding tricks. Not so many that every backend and every
   analysis pass becomes a large switch of special cases.
2. **Total, defined semantics.** No undefined behaviour. Every operation produces a defined
   result for every input (division by zero, over-wide shifts, etc. are specified). Where guest
   ISAs disagree, the IR picks one rule and lifters adapt with explicit ops.
3. **Explicit state access.** Computation happens only on *temporaries*. Guest state is
   touched only by dedicated ops: `GET`/`PUT` (registers), `LD`/`ST`/`AMO`/`CAS` (memory),
   `SYSRD`/`SYSWR` (system registers), `HELPER` (declared native code). An analysis pass can find
   every side effect by opcode alone.
4. **Straight-line blocks.** A block has one entry and no internal control flow. Conditional
   behaviour is expressed with `SELECT` (values), *guards* (conditional side effects), and
   guarded `EXIT`s (side exits). This keeps blocks trivially analysable (taint, symbolic
   execution, dataflow) and trivially compilable.
5. **Precise by construction.** Instruction boundaries are explicit (`IMARK`), and a
   well-formedness rule (§8) ensures that a fault never leaves an instruction half-committed in
   the register file.
6. **Environment-neutral.** The IR knows nothing about MMIO, devices, interrupts, or time.
   Those live behind the core interfaces (bus, scheduler, signals) described in `architecture.md`.

### Non-goals (v0.1)

- Vectors in the base set, and vectors of floats at all. Integer lanes in 128-bit registers are
  the `V` profile (§7.9) and scalar floating point the `F` profile (§7.8), on the ISAs that
  declare them; elsewhere, and for lanes of floats that are not one F op each, a `HELPER`.
- Cycle accuracy. The IR models architectural behaviour, not pipelines.

---

## 2. Execution model

A **hart** (hardware thread) executing UAM-IR has:

| State             | Description |
|-------------------|-------------|
| `pc`              | Guest program counter. Owned by the core, *not* part of the register file. Set by `EXIT`, `TRAP` handling, `WAIT`, and interrupt entry. |
| `regfile`         | A flat byte array whose layout the ISA module defines through a register descriptor table (§3.2). |
| temporaries       | Block-local SSA values `t0, t1, …`. They do not survive past the end of the block. |
| guest memory      | Reached only through the bus interface, with access attributes (§6). |
| system registers  | Reached only through the ISA module's `sysreg` handler (§7.3). |
| `icount`          | Instructions issued. Incremented by every executed `IMARK`. It drives virtual time on the instruction clock. |
| `cycles`          | On a hart whose clock is a cycle clock only: the hart's time, in cycles of its clock. Every executed `IMARK` adds its instruction's static cost, every executed `COST` its operand (§7.3). Deadlines are then in cycles. |
| reservation       | The exclusive-access monitor used by `LD.X`/`ST.X` (§6.3). |

Execution proceeds **one block at a time**:

```
loop:
    block = translate_or_lookup(pc)        # ISA module lifts guest code into IR
    result = execute(block)                # interpreter or JIT
    handle(result)                         # next pc, trap, wait, fault, exit request
    deliver pending interrupts (ISA rule)  # only at block boundaries
```

Ops inside a block execute in order. A block ends at its first taken exit: a guarded `EXIT`
whose guard is true, the final unguarded terminator, or an abort (fault or exit request, §9).

A backend may go straight from one block's `EXIT` into the next block, without the loop's
steps in between (the JIT's block chaining), only when those steps would do nothing: no exit
request pending (§9) and the deadline not reached (the instruction count at which the run
loop wants control back: the next timer event or the end of a slice, `cpu->icount_deadline`),
the same test an `IMARK` makes (in cycles on a cycle clock). The result must
be the same as running the loop.

---

## 3. Types, operands and registers

### 3.1 Widths

Every value is a fixed-width bit-vector. Legal widths are **1, 8, 16, 32 and 64 bits**. There
are no 128-bit values: the `V` profile (§7.9) works on 128-bit slots of the register file.

- Width **1** is the boolean type. Comparisons and flag ops produce it, and `SELECT`, guards and
  `EXIT` consume it.
- Arithmetic wraps modulo 2^W. Values carry no signedness. Opcodes that care about sign come in
  signed and unsigned variants.

### 3.2 Register descriptor table

Each ISA module publishes a table of the registers it keeps in the register file:

```
{ name, offset, width, class }    class ∈ { GPR, FLAG, SYS_SHADOW, OTHER }
```

`GET`/`PUT` address the register file by `(offset, width)`. The table gives
names for trace printing (the gdb stub has its own, `uam_gdb_arch`). The IR itself only sees offsets.
Hardwired registers such as RISC-V `x0` are the lifter's job: `GET x0` is replaced by the
immediate 0, and writes to `x0` are dropped.

An ISA may ask for bytes behind its register file (`uam_isa.regfile_scratch`) that `GET`, `PUT`
and `VOP` reach as well: a place for what one instruction needs between its ops, a V op's
constant operand for example. They are no state. No snapshot, digest or register view has them,
and an instruction reads there only what it wrote.

### 3.3 Operands

An operand (a `ref`) is one of the following:

- a **temporary** `tN`, which has a declared width;
- an **immediate** constant, which takes the width the op requires (and must fit in it);
- **none**, for unused slots.

Every op has an operating width `W` (the `.W` suffix in text form). Unless a rule below says
otherwise, all value operands and the result have width `W`.

### 3.4 Temporaries

Temporaries are in SSA form. Each is defined exactly once, before any use, with a fixed width.
The block header declares how many there are and the width of each.

---

## 4. Instruction format

Every instruction has the same shape:

```
[guard] dst = OP.W  a, b, c   {aux, flags}
```

| Field   | Meaning |
|---------|---------|
| `op`    | Opcode (§5). |
| `W`     | Operating width. |
| `guard` | Optional 1-bit operand: a temporary, or an immediate the optimizer folds. Only effectful ops accept a guard (§4.1). |
| `dst`   | Result temporary, or none. |
| `a,b,c` | Source operands. |
| `aux`   | Opcode-specific 32-bit field: register offset, system register id, helper id, AMO sub-op, trap class, exit kind, fence kind or instruction length. |
| `flags` | Memory access attributes (§6.1) or opcode modifiers. |

### 4.1 Guards

A guard makes a **side effect** conditional. If the guard is false:

- the op has no effect: no store, no register write, no fault, no trap, no exit;
- if the op has a `dst`, `dst` is defined to be **0**.

Pure ops (arithmetic, logic, compares, conversions) **do not accept guards**. Use `SELECT`
instead. This keeps pure dataflow free of control dependence.

Ops that accept a guard: `PUT, LD, ST, AMO, CAS, SYSRD, SYSWR, HELPER (effectful), TRAP, EXIT`.

---

## 5. Opcode summary

| Group | Opcodes | Count |
|---|---|---|
| Instruction marker | `IMARK` | 1 |
| Register file | `GET PUT` | 2 |
| Memory | `LD ST AMO CAS FENCE` | 5 |
| Arithmetic | `ADD SUB MUL MULHU MULHS UDIV SDIV UREM SREM` | 9 |
| Logic | `AND OR XOR` | 3 |
| Shift / rotate | `SHL LSHR ASHR ROTR` | 4 |
| Compare | `EQ NE ULT ULE SLT SLE` | 6 |
| Carry / overflow | `CARRY SCARRY SBORROW` | 3 |
| Bit manipulation | `CLZ CTZ POPCNT BSWAP` | 4 |
| Conversion | `ZEXT SEXT TRUNC` | 3 |
| Select | `SELECT` | 1 |
| Control | `EXIT` | 1 |
| System / escape | `SYSRD SYSWR TRAP WAIT HELPER` | 5 |
| Time | `COST` (only on blocks of a hart that charges costs on a cycle clock, §7.3) | 1 |
| Instrumentation | `COV CMPLOG FRAME` (inserted by passes only, §7.5, §7.6, §7.7) | 3 |
| **Total, base set** | | **51** (48 + 3) |
| Profile V (§7.9, §11) | `VOP` (one opcode, 56 operations; only in blocks of an ISA that declares V) | 1 |
| Profile F (§7.8, §11) | `FADD FSUB FMUL FDIV FSQRT FMA FCVT FTOI FFROMI FCMP FCLASS FENV` (only in blocks of an ISA that declares F) | 12 |

Some opcodes are left out on purpose. `NOT`, `NEG`, `MOV`, `SGT`/`UGT`, `ROTL`, `MULHSU`, and
partial-register insert/extract are all short compositions of the ops above (§10). Leaving them
out keeps every backend smaller. A peephole pass can always fuse common patterns later.

---

## 6. Memory

### 6.1 Access attributes (`flags` on memory ops)

| Flag              | Meaning |
|-------------------|---------|
| `LE` / `BE`       | Byte order of the access. Required, so the IR never assumes host endianness. |
| `ALIGNED`         | A misaligned address raises an alignment fault instead of being split by the bus. |
| `X`               | Exclusive: load-reserved or store-conditional (§6.3). |
| `ACQ` / `REL`     | Acquire and/or release ordering. Both together mean sequentially consistent. |
| `UNPRIV`          | Reserved: the verifier accepts it and the JIT keeps such an access off its fast path, but the executor gives it no meaning and no lifter emits it. |
| `PHYS`            | Bypass address translation. Lifters use it for accesses to a space of its own: AVR `LPM`, PIC `TBLRD`, the x86 string port instructions `INS`/`OUTS`. |

The executor translates an address through `isa->translate`, which sees the hart's privilege
(`cpu->priv`, a value the ISA module defines and keeps: its privilege level and whatever
else selects how code is translated). The bus then decodes the physical address, and uses only the byte order,
`ALIGNED` and the core-only fetch and debug attributes. On the way to a device (never on the
inline path) the record of the access a device may ask for (`uam_device_access`) also carries
the hart's state, which the ISA module reports with its optional `access_state` op:
`UAM_ACC_USER` in its least privileged mode, `UAM_ACC_SECURE` in its secure state (x86 SMM).

Address operands have the hart's **address width** (AW = 32 or 64), which the ISA module declares.

### 6.2 Memory opcodes

| Op | Form | Semantics |
|---|---|---|
| `LD` | `dst:W = LD.W addr {flags, aux=offset+1}` | Read W bits (8–64) from `addr`. May fault. |
| `ST` | `ST.W addr, val {flags, aux=offset+1}` | Write W bits. May fault. With `X`: `dst:1 = ST.W.X addr, val` (§6.3), which takes no offset. |

| `AMO` | `dst:W = AMO.W addr, val {aux=subop, flags}` | Atomically: `old = mem[addr]; mem[addr] = subop(old, val); dst = old`. Sub-ops: `XCHG ADD AND OR XOR SMIN SMAX UMIN UMAX`. |
| `CAS` | `dst:W = CAS.W addr, expected, new {flags}` | Atomically: `old = mem[addr]; if old == expected: mem[addr] = new; dst = old`. |
| `FENCE` | `FENCE {aux=kind}` | Ordering barrier. Kinds: `ACQ`, `REL`, `FULL`, `INSN`. `INSN` synchronises the instruction stream. The op does nothing itself, since a write to translated code already invalidates it; it must be directly followed by the block's terminator, so the next block is looked up afresh. |

An `LD`'s or a non-`X` `ST`'s `aux` is 0, or on a block of a bus-timed hart (`uam_lift_bus`,
`uam_bus_at`; `uam_hart_set_bus_timing`) the access's **offset** plus one: the cycle inside
its instruction at which the access is made, counted from the instruction's start plus the
`COST`s that ran before it in IR order (and any stall an earlier access of the instruction
returned). On a cycle clock the access is then made at that time and the hart goes on from
the instruction's end as known, plus any stall the access returned; with 0 it is made at
that end (the instruction's start, its static cost and the costs so far), as on every block
without bus timing. The instruction clock's executors ignore `aux` on both ops.

On a bus-timed hart a device access (an I/O region, a ROMD in device mode, the unmapped
device; not RAM or ROM) first fires every timer due by its time, in the scheduler's order:
a timer that expires inside an instruction is seen by a later access of that instruction,
not by an earlier one. A callback that fires there acts as it does at a boundary (a line it
drives, a timer it arms or cancels, a stop it asks, which is seen at the instruction's
end). `AMO`, `CAS` and `ST.X` take no offset and fire nothing. An ISA with `bus_timing` may
also give `irq_sample`, the cycles before an instruction's end at which its harts last
sample their interrupt lines (read at sealing; 0 or none: at the end). A line raised later
than the end less that many cycles (at an access's time, or the due time of the timer whose
callback raised it) is not offered to `irq_take` at that boundary: the hart runs one more
instruction first, as the 6502's own latency does. A falling line is not held, and a hart
that waits is never held. A hold is for every line at that boundary; an ISA whose own
interrupt latency is kept in its state (a flag write that delays the next interrupt by one
instruction) may give `irq_held`, called when a hold begins: the held instruction's own
poll is the one that saw the late line, so the latency of the poll before it is spent, and
the hook clears it, or the two would add up (the 6502's clears its CLI, SEI and PLP
deferrals).

**Stalls and steals** (REDESIGN 23.4; for a board and a device author, `docs/clock.md`
"Bus timing"). A device's stall (`uam_device_stall`) is added at the access's time and moves
every later access of the instruction and its end; a steal (`uam_hart_steal`: a device that
holds the bus takes cycles from a time on) is taken at the first cycle at or after its time
of a kind the model halts on, and moves what follows the same way. What the ISA declares is
which kinds those are, with `steal_halts` (read at sealing; none: every cycle):
`UAM_STEAL_READ` for a read, `UAM_STEAL_WRITE` for a write, `UAM_STEAL_OTHER` for a cycle
that is no access of the IR (a fetch, an internal cycle; and the wait cycles of a stall,
which the core cannot tell by kind). The 6502's is read and other on the NMOS, the 2A03 and
the R65C02 (a write cycle does not halt) and every cycle on the W65C02S (`rdy_writes` in its
configuration); the Z80's every cycle. The core sees a steal at the accesses: one due before
an access is taken at its own cycle where the model halts on cycles that are no access, else
at the access if its kind halts, else it waits for the next; one due after the instruction's
last access at the instruction's end (where `OTHER` halts) or at the boundary. A processor
that grants the bus only at the end of a machine cycle (the Z80) is not expressible: the
core has no mark for a machine cycle's end, and lands the steal at its own cycle. An
interrupt's entry (`irq_take`), an exception's (`take_exception`) and a reset's (`reset`)
make their pushes and vector reads at the boundary, at the hart's time, and charge no
cycles; each may stall like an instruction's access. What the ISA declares is how many bus
accesses each makes at most, with `entry_accesses(cpu, kind)`, `kind` one of
`UAM_ENTRY_IRQ`, `UAM_ENTRY_EXC` and `UAM_ENTRY_RESET` (read at sealing; none: 0): every
read or write the entry makes through the bus as the hart, pushes, vector and descriptor
reads, a task switch, a double fault's delivery on the way (a page walk read as a debugger
reads, `UAM_ACC_DEBUG`, has no master and stalls nothing: not counted). Interrupts: the Z80
4, its two pushes and IM 2's two vector reads; the 6502 5; the 8-bit AVR 2, or 3 with a
22-bit pc; AVR32A 8, B 0; x86-64 544, a bound from reading (four delivery attempts, each at
most a task gate's 136; an SMI's state save 82). Exceptions: AVR32A 2 (scall's too), B 0;
x86-64 544, as its interrupts; the 8-bit ISAs halt on an exception: none. Resets: the 6502
2, its reset vector (the core counts two resets of every hart of the machine, a reset with
images resetting the harts twice). The 8051's, the PIC's and every other ISA's entries touch
no bus: none. A helper's accesses are its table's, `uam_helper_desc.accesses` (ir.h: x86-64's
far transfers, task switches and state saves; PowerPC's `lswx`, `stswx`, `mfdcr` and
`mtdcr`; Xtensa's `rer` and `wer`; the PIC's indirect core registers). On a hart on a cost
table whose machine declares stalls, the time limit's rule holds an interrupt whose entry,
each access with the most an access up to the ISA's widest (`uam_isa.widest_access`, in
bytes: 1, 2, 4 or 8; 0 means 8) can add, would not fit before the limit: the hart stops at
the boundary, the interrupt pending, and takes it there when it next runs; it runs an
instruction that may raise an exception (an op that may fault, a helper with
`UAM_HELPER_MAY_FAULT`) only where the instruction and the exception's entry fit; and it
holds a fetch fault and a requested reset at their boundary (`docs/clock.md`, the time
limit). To decide an interrupt's without calling `irq_take`, the core asks `irq_wakeup`: an
ISA's `irq_take` must take nothing where `irq_wakeup` is false (every ISA's does: it is the
wake condition, enables and masks aside). The bus timing brick is not needed for this: a
hart without it stalls the same.

**Writing a schedule.** Behind `uam_lift_bus` the lifter gives each `LD` and `ST` the
cycle the processor makes it in (`uam_bus_at` before the op), and emits the accesses the
processor makes and drops (dummy reads, a read-modify-write's dummy write) as ops whose
value is unused; one that depends on a run-time condition (a crossed page) is guarded by
it, and placed before the `COST` the condition adds, so its offset counts from the
instruction's start alone. Fetches (opcode and operand bytes, the reads of the next byte by
an implied instruction) are not accesses. Without `uam_lift_bus` the lifter emits what it
emitted before, so a hart without the brick is unchanged byte for byte (the identity gate).
The 6502's (`isa/m6502/m6502_lift.c`) is a worked example: the addressing modes give each
access its cycle in one function (`ea`), every model's differences there. The Z80's
(`isa/z80/z80_lift.c`, `schedule`) is another, of T-states and machine cycles: one function
gives every instruction its accesses' T-states (a memory access in its machine cycle's T3,
an I/O access in the T3 after the automatic wait state), and the access helpers take them
in the IR's order.

**Adding bus timing to an ISA, in order.** (1) Set `bus_timing` in the descriptor and give
each access its cycle behind `uam_lift_bus` (above), with the dummy accesses the
documentation lists; check that a hart without the brick lifts the same IR as before
(`tools/identity.sh`). (2) Give `irq_sample` if the processor samples its lines before an
instruction's end, and `irq_held` if the ISA keeps an interrupt latency of its own in its
state (a flag a CLI, SEI, PLP or EI sets for the next boundary). (3) Give `steal_halts`, and
`entry_accesses` if an interrupt's, an exception's or a reset's entry makes any bus access
(its most for each kind, every model counted), and each helper's `accesses` (any ISA on a
cost table needs both, bus-timed or not). (4) Write the bus-cycle table
(below) from the cycle-by-cycle listings, by someone who has not read the schedule, with
what the documents leave open in its head. (5) A test board in `tests/boards` with `-o
bus=1` and the test devices `stamp` (a read returns the low bits of its time) and `busram`
(logging memory with a stall, a DMA and a timer line), and a differential test on the shape
of `test_bus_6502.c` and `test_bus_z80.c`: every opcode of every model on the four
executors, the sample point at every cycle, stalls and steals at every cycle, sequences cut
and restored. (6) Measure the bench with the brick against the
cycle clock without it.

**Checking a schedule: the bus-cycle table.** A schedule is checked against a second
transcription of the same documents, made without reading the lifter: a bus-cycle table
(`uam_bus_table`, `src/include/uam/stepped.h`, core-private, test-only), driven by the
stepped interpreter (`uam_hart_set_stepped`). For each instruction the table's `begin` keeps
what it needs from the hart at the instruction's start (pc, registers, the code bytes
through `uam_stepped_peek`), and `plan` lists the instruction's bus cycles from cycle 0, each
one `INTERNAL`, `FETCH` (opcode, operands, any read of the code stream: not an access, as
above), `REFRESH` (a memory refresh: not an access either), `READ` or `WRITE` with its
address and a `dummy` mark, or `IO_READ` or `IO_WRITE` (an access of an I/O space, at its
bus address: the Z80's at `UAM_Z80_IO_BASE` plus the port; a steal takes an I/O read for a
read), and `poll`, the last cycle
whose line changes the instruction's interrupt poll sees. A cycle whose address depends on
a value read earlier in the instruction (a pointer, a pulled return address, a bit BBR
tests) is given from `val[]`, which holds the reads made so far; the executor plans again
after every read. The stepped interpreter makes each IR access at the table's cycle for it
and reports every difference: an access only one side makes, another cycle, another count
of cycles, another poll. An instruction is what an `IMARK` begins, a continuation's too
(the Z80's instruction after EI, an ignored DD or FD prefix): each has its own plan and its
own cycles, and a continuation's end decides no poll (the interrupt is not taken there). The
table is the test's (`tests/unit/bus_table_6502.c` for the 6502,
`tests/unit/bus_table_z80.c` for the Z80, with what the documents leave open listed in each
head); the differential tests (`tests/unit/test_bus_6502.c`, `tests/unit/test_bus_z80.c`)
run every opcode of every model on the bus-timed
interpreter, the JIT and the stepped interpreter against logging memory devices
(`tests/boards/busram.h`) and accept by name only the differences the ISA's notes justify.
Two things a table writer needs to know: the sample point stays the ISA's one constant
(`irq_sample`); a table whose poll differs for some instructions (the 6502's taken branch
in its page) shows as a reported difference, which the test names. And a poll at an
instruction's last cycle (`poll == n`) is not expressible: `poll < n`. The Z80 needs none:
it samples its lines at the rising edge of an instruction's last T-state, so a change in
that T-state is seen only at the next boundary (`irq_sample` 2; poll `n - 2`, the last
T-state whose change the sample sees).

### 6.3 Exclusive access

- `LD.X` performs the load and sets the hart's reservation to `(addr, W)`.
- `ST.X` succeeds only if the hart holds a reservation covering `(addr, W)`. It returns
  `dst = 1` on success (the store is performed) and `0` on failure (no store). Either way the
  reservation is cleared.
- A reservation is not snooped. With several processors it is dropped at the end of each
  scheduling slice, so a store-conditional may always fail; stores from devices do not clear
  it, unless the device says so (`uam_space_break_reservations`, `uam/space.h`). The ISA's
  exception and interrupt entry and return clear it.

Guest conventions differ (RISC-V `sc` writes 0 on success). Lifters invert as needed.

### 6.4 Faults

Any memory op may fault: unmapped address, permission, alignment, or a device error. A fault
aborts the block precisely (§9). The ISA module turns the fault into a guest exception through
`isa->take_exception`, which receives a `uam_exception` (§9).

---

## 7. Operation semantics

Notation: `u(x)` and `s(x)` read the W-bit value `x` as unsigned or two's-complement signed.

### 7.1 Integer

| Op | Semantics |
|---|---|
| `ADD a,b` / `SUB a,b` / `MUL a,b` | `(a op b) mod 2^W` |
| `MULHU a,b` | High W bits of `u(a) × u(b)` (2W-bit product) |
| `MULHS a,b` | High W bits of `s(a) × s(b)` |
| `UDIV a,b` | `u(a) / u(b)`, truncated. **If b = 0: all ones.** |
| `UREM a,b` | `u(a) mod u(b)`. **If b = 0: a.** |
| `SDIV a,b` | `s(a) / s(b)`, truncated toward zero. **b = 0 → −1. MIN / −1 → MIN.** |
| `SREM a,b` | Remainder taking the sign of the dividend. **b = 0 → a. MIN rem −1 → 0.** |
| `AND OR XOR a,b` | Bitwise. Also legal at W = 1 as boolean logic. |
| `SHL a,n` | `a << u(n)`. **If u(n) ≥ W: 0.** |
| `LSHR a,n` | Logical right shift. **If u(n) ≥ W: 0.** |
| `ASHR a,n` | Arithmetic right shift. **If u(n) ≥ W: every bit equals the sign bit.** |
| `ROTR a,n` | Rotate right by `u(n) mod W`. |

The division edge cases match RISC-V. ARM (x/0 = 0) adds a `SELECT`, and x86 (#DE) adds a
guarded `TRAP`. The shift rule is "mathematical" (no implicit masking). ISAs that mask the
amount emit an explicit `AND` (RISC-V 31; x86 31, or 63 at 64 bits, whatever the operand width), and ISAs that saturate (ARM register
shifts) use the rule as it is.

### 7.2 Compare, flags, bits, conversion, select

| Op | Result width | Semantics |
|---|---|---|
| `EQ NE a,b` | 1 | Equality. Also legal at W = 1. |
| `ULT ULE a,b` | 1 | Unsigned `<`, `≤` |
| `SLT SLE a,b` | 1 | Signed `<`, `≤` |
| `CARRY a,b` | 1 | Unsigned carry out of `a + b` |
| `SCARRY a,b` | 1 | Signed overflow of `a + b` |
| `SBORROW a,b` | 1 | Signed overflow of `a − b` (unsigned borrow is `ULT a,b`) |
| `CLZ a` / `CTZ a` | W | Count leading/trailing zeros. **a = 0 → W.** |
| `POPCNT a` | W | Number of set bits |
| `BSWAP a` | W | Reverse byte order (W ≥ 16) |
| `ZEXT.W a` | W | Zero-extend. Requires `width(a) < W`. A 1-bit source turns a boolean into an integer. |
| `SEXT.W a` | W | Sign-extend. Requires `width(a) < W`. |
| `TRUNC.W a` | W | Keep the low W bits. Requires `width(a) > W`. |
| `SELECT c,a,b` | W | `c ? a : b` (`c` has width 1) |

For conversions, `W` is the *destination* width and the source width comes from the operand.
Comparisons and flag ops take W-bit operands and produce a 1-bit result.

### 7.3 Register file, system and escape ops

| Op | Form | Semantics |
|---|---|---|
| `IMARK` | `IMARK pc {aux=len}` | Starts guest instruction `pc` of `len` bytes. Records the *current instruction pc* for faults, increments `icount`, and is the point where pending exit requests are honoured (§9), except at the block's first `IMARK`, so every block makes progress, and at continuations (an `IMARK` flagged `UAM_IMARK_CONT`: an instruction that must retire together with the one before it, such as a MIPS delay slot; §10a). Bits 4 to 15 of its flags (`UAM_IMARK_COST_SHIFT`, at most `UAM_IMARK_COST_MAX`, 4095) are the instruction's static cost in cycles of the hart's clock, 0 meaning 1; set (`uam_cost`) only on blocks of a hart that charges costs on a cycle clock, never on an instruction-clock hart's blocks. On such a hart the `IMARK` adds that cost to `cycles`, and the deadline test compares the instruction's start in cycles. |
| `GET` | `dst:W = GET {aux=offset}` | Read the register file. Pure storage, no side effects. |
| `PUT` | `[g] PUT val {aux=offset}` | Write the register file. Pure storage, no side effects. |
| `SYSRD` | `[g] dst:W = SYSRD {aux=id}` | Read system register `id` through the ISA module's handler. May have side effects (counters, read-to-clear) and may fault (illegal or privileged). |
| `SYSWR` | `[g] SYSWR val {aux=id}` | Write system register `id` through the ISA handler. May fault. The handler may raise an *exit request* (for example, interrupts enabled or translation regime changed). |
| `HELPER` | `[g] dst = HELPER a,b,c {aux=id}` | Call a native function registered by an ISA module or analysis pass (§7.4). |
| `TRAP` | `[g] TRAP cause, tval {aux=class}` | Raise a synchronous event (`tval` is the value that goes with the cause, as in `uam_exception`: a faulting address, or whatever the ISA defines). Ends the block. Classes: `EXCEPTION` (guest exception, passed to `isa->take_exception` in a `uam_exception` with an ISA-defined `cause`), `DEBUG` (stop into the emulator's debugger, not the guest), `HALT` (stop emulation, e.g. semihosting exit). |
| `WAIT` | `WAIT next_pc` | The hart idles until `isa->irq_wakeup` is true (an interrupt pending and enabled, whether or not interrupts are globally on). The scheduler may fast-forward virtual time to the next event, and execution resumes at `next_pc`. Terminator. |
| `COST` | `[g] COST a` | The hart's time (`cycles`) advances by `a` (a temporary or an immediate of the op's width, zero-extended), there: a cost known only at run time (a taken branch, a skip, a page crossing), added to the instruction's static cost. An effect: never removed, never moved across an `IMARK` or an `EXIT`. Emitted (`uam_cost_dyn`) only on blocks of a hart that charges costs on a cycle clock; every instruction costs at least one cycle in all. |
| `EXIT` | `[g] EXIT target {aux=kind}` | Leave the block and continue at `target`. An immediate target is a *direct* exit, a temporary target an *indirect* one; the JIT may chain both. Kinds `JUMP`, `CALL`, `RET`, `EXC_RETURN`, `RETRY` are hints for analysis (call graphs, the call tracker of §7.7) and do not change semantics; `RETRY` marks an exit that sends the hart back to run the block's own code another way (Xtensa's loop-end check), not a guest branch. A lifter marks `CALL` every transfer that leaves a return address behind and `RET` every transfer through one (`jr ra`, `blr`, `bx lr`, a pop of the pc, `ret`), conditional ones included; transfers that only look like one stay `JUMP`: x86 far calls and returns (firmware switches segments, modes and privilege with them), and a return directly behind a push on the AVR, 8051, 6502 and Z80 (the jump-table idiom; the lifter reads the bytes before the return, and a misreading takes a return for a jump). |

### 7.4 Helpers

Each helper is registered with a descriptor:

```
{ name, n_args, arg_width[3], result_width, effect, fn, accesses }   (HELPER's aux indexes the table)
effect ∈ { PURE, READS_STATE, WRITES_STATE, MAY_FAULT }   (a bitmask)
```

- `accesses`: the most bus accesses one call makes as the hart, whatever its arguments (0:
  none), which the time limit's rule foresees on a cost table, each as an access up to the
  ISA's widest (`widest_access`, §6.2).

- `PURE` helpers are deterministic functions of their arguments. They do not accept guards,
  and optimisers may move or remove them.
- `MAY_FAULT` helpers count as faulting ops for the commit rule (§8). The optimizer never moves
  or removes a `HELPER`, and forgets what it knew about register values across one.
- Instrumentation that needs host code (taint) is inserted as helpers. Edge coverage and
  compare logging are the exceptions, with opcodes of their own (§7.5, §7.6): coverage runs
  on every instrumented instruction and must stay inline in native code, and a compare
  record must cost next to nothing while nothing is logging, which a helper (a pass cannot
  add one to an ISA's table, and a call flushes the instruction count) does not.

A helper for an instruction that reaches registers a board serves (x86 `RDMSR`/`WRMSR`, the
implementation SPRs and DCRs of PowerPC, Xtensa `RER`/`WER`) reads and writes the hart's
register space (`uam_isa.reg_spaces`: a name and a register width) with
`uam_cpu_reg_space_read`/`_write` (the core's `uam/bus.h`, for ISA modules alone: no board can
make an access as the hart): register n is at n times the width, the hart is the master,
`UAM_ERR_INVALID` means nothing serves it there and the module applies its own policy. A
`SYSRD` or `SYSWR` whose register is served so (the PowerPC's SPRs a board serves in "spr")
is foreseen by the time limit's rule through `uam_isa.sysreg_accesses(cpu, id, write)`, the
most bus accesses the op makes (NULL or 0: none; §6.2). A table walk's write of the
page table (a referenced or changed bit) carries `UAM_ACC_WALK`: it stalls nothing, since a
translation for a fetch can be made at a block's translation, at a time that depends on
where a run was cut.

Helpers are the pressure valve for complex semantics (floating point an F op cannot express,
crypto, `mret`-style mode switches). A floating-point helper can compute on `uam/fp.h`, the
software floating-point core: integer arithmetic, the same bits on every host; where the
F profile (§7.8) can express a form, its ops call that core without the helper's cost. The rule of thumb: **if an operation can be expressed in fewer than ~10 core ops, do
not make it a helper.**

### 7.5 Coverage

`COV.32 A, B` counts one edge in the hart's coverage state (`uam_cov_state`, owned by
whoever enabled coverage). The state holds the map, its `mask`, and a history of up to
`UAM_COV_HIST_MAX` (7) earlier `B` values `hist[]`, of which `depth` are folded (0 means 1),
each rotated left by `rot[j]` within the map's width `bits` first (0: no rotation):

```
if skip_repeat: { if last_pc == pc: done; last_pc = pc }   // pc: the instruction's IMARK
idx = A
for j < depth: idx ^= rot[j] ? rotl(hist[j], rot[j]) : hist[j]
idx &= mask
if (map[idx] != 0xff) map[idx]++               // saturating 8-bit counter
hist[depth-1..1] = hist[depth-2..0]; hist[0] = B
rotl(v, r) = ((v << r) | (v >> (bits - r))) & mask      // 32-bit arithmetic
```

`A` and `B` are 32-bit immediates chosen when the block is translated (the `A` of a split
`COV`, below, is a pc of the block's address width). The history shape
(`depth`, `rot`, `bits`, set with `uam_cov_state_init` and checked by
`uam_exec_set_coverage`) and `mask` are fixed while coverage is on: the JIT compiles the
shape in (the default shape costs exactly what the one-predecessor op always did), and
changing it means calling `uam_exec_set_coverage` again, which flushes every translation.
With the default shape (depth 1, no rotation; `hist[0]` is also called `prev`) the rule is
`idx = (A ^ prev) & mask; prev = B`, which covers classic edges (`A = cur`,
`B = cur >> 1`) and block counts (`B = 0`). Deeper histories give N-gram coverage that
folds the last N-1 sites, and rotation makes the fold order-sensitive (the site-list schemes,
[`fuzz-formats.md`](fuzz-formats.md); `uam_cov_count` in `cpu.h` is the reference implementation). `skip_repeat`, also part of
the shape, makes a site count only when it is not the site that counted last (`last_pc`,
which `uam_cov_reset_prev` keeps): back-to-back executions of one site count once and no
site-to-itself edge is ever made (`--cov-mode leapfrog`, the default for site lists; block coverage defaults to `every`, without it). `COV` reads and writes nothing else: no register, no
memory, no bus access, and it does not count as an instruction (`icount` is unchanged). With
no coverage state attached (`cov` is NULL) it does nothing. Lifters never emit it; a pass
inserts it directly after the `IMARK` of an instrumented instruction (§8 rule 8), so it runs
exactly once each time that instruction starts, including when a block is interrupted and
resumed.

**Touched buckets.** A state with a `touched` list (`uam_cov_touched`) also records each
index whose byte goes from 0 to 1 (`idx[n++] = idx` while `n < cap`, else `overflow = 1`),
so that a fuzzer reads and clears the map in time proportional to what an iteration set.

**Block contexts.** Block coverage with contexts (`uam_exec_set_block_coverage_ex`) adds
rare cases, behind one byte, `pending`: when it is set, `COV` runs `uam_cov_count_slow`
instead of the rule above. A block that resumes mid-way (the hart stopped inside a block: a
timer came due, a hook) sets `skip_pc` to its pc, and that `COV` does not count. An
interrupt taken where a covered block is next saves the history (`uam_cov_irq_ctx`) and
starts the handler with an empty one. `COV` with the flag `UAM_COV_ERET`, which the pass
puts before every `EXIT` of kind `EXC_RETURN`, counts nothing and sets `eret`: the next
`COV` then restores the newest context saved at its pc, if there is one (and does not
count if that block was itself a resume). Only an exception return restores, so where an
interrupt lands changes neither the interrupted code's buckets nor the handler's, a
suspended task gets its history back when it is resumed, and code that merely reaches a
saved pc is left alone. `COV` with the flag `UAM_COV_SPLIT` counts nothing: its `A` is the
pc of the next instruction, which it puts in `skip_pc`. The block-coverage pass puts one
at the end of a block that ends only because ember cut it (its length, a page end, an
unfetchable next instruction), so that the block after it does not count: a basic block
counts once however ember had to split it. A split or eret `COV` stands right before its
`EXIT`, or before the fences that must directly precede it; a split one before the block's
final `EXIT`.

### 7.6 Compare records

`CMPLOG.W a, b` (W = 8, 16, 32 or 64; `aux` = a site id, `flags` = what was compared:
`UAM_CMP_EQ`, `UAM_CMP_ORDER`, `UAM_CMP_SIGNED`, `UAM_CMP_IMM`) reports the two values of
one guest compare to the hart's compare state (`cpu->cmp`, a `uam_cmp_state`, `cmp.h`):

```
if cmp != NULL: uam_cmp_note(cmp, aux, W | flags << 8, a, b)   // the log keeps (site, a, b)
```

`a` and `b` are temporaries or immediates of width `W`. Like `COV`, `CMPLOG` reads and
writes no register, memory or bus, cannot fault, does not count as an instruction and
never changes what the guest does; with no state attached it does nothing (native code
tests `cpu->cmp` and branches past it). Lifters never emit it: the compare pass
(`analysis/cmp.c`) inserts one in front of each compare it recognises (`cmp.h` lists the
shapes), anywhere after the block's first `IMARK` (§8 rule 11).

### 7.7 Call frames

`FRAME a, b, c` (width = the address width; `flags` = exactly one of `UAM_FRAME_CALL`,
`UAM_FRAME_RET`, `UAM_FRAME_ERET`) reports the exit it stands before to the hart's call
tracker (`cpu->frames`, a `uam_frame_state`, `frames.h`):

```
if frames != NULL and b == 1:
    CALL: uam_frame_call(frames, a, c)   // a: the address the call returns to, c: its target
    RET:  uam_frame_ret(frames, a, c)    // a: where the return goes, c: the returning instruction's pc
    ERET: uam_frame_eret(frames)         // an exception return; a and c are 0
```

`b` is the exit's guard as a value (the immediate 1 for an unguarded exit), so a
conditional call or return is reported only when taken. A call's `a` is an immediate: the
end of the instruction the exit belongs to (the delay slot included). Like `COV` and `CMPLOG`, `FRAME` reads and writes no register, memory or
bus, cannot fault, does not count as an instruction and never changes what the guest does;
with no state attached it does nothing. Lifters never emit it: the frame pass
(`analysis/frames.c`) inserts one before each `EXIT` of kind `CALL`, `RET` or `EXC_RETURN`,
except a call whose target is its own return address (the get-pc idiom). It stands before
the exit, the fences that must directly precede the exit and any `COV` marker there (§8
rule 12).

A call's `a` keeps the ISA's pc state bits, as the return will present its target. Native
code pushes a call's frame and pops the frame a return matches itself, and calls the
functions above for the rest (a full stack, a return that matches no innermost frame, an
exception return).

What the tracker keeps, and the return guard built on it, is in `frames.h` and
`docs/fuzzing.md` ("Memory oracles").

### 7.8 The F profile: scalar floating point

The F ops compute on binary32 and binary64 values held as base values (a binary32 in 32
bits, a binary64 in 64): no new width, register class or change to `GET`, `PUT`, `LD` or
`ST`. They have no semantics of their own: each op is a call of the software floating-point
core (`uam/fp.h`) under the architecture rules of the hart (`cpu->fp.arch`, the ISA's
`fp_arch`) and the op's *environment*, so a result and its flags are the same bits on every
host and every backend. Only an ISA module that declares the profile (`uam_isa.profiles`
with `UAM_PROFILE_F`) emits them; the verifier rejects them in any other block (§8 rule 13).

An op's width `W` is its operand format, 32 or 64 (`FFROMI`'s is its result format). `env`
is a 32-bit value: the rounding mode (`enum uam_fp_rm`) in bits 0 to 2, the flush rule
(`enum uam_fp_ftz_rule`) in bits 3 and 4, denormals-are-zero in bit 5 and the wrapped
results (`UAM_FP_WRAP_*`) in bits 6 and 7 (`UAM_F_ENV`); bits 8 to 31 are ignored, and env 0
is round to nearest with no flush and no wrap. A lifter computes it from the guest's control
register with base ops, or takes it from a helper the block calls anyway (x86's
`x86_sse_check`); a guest that changes its rounding mode writes a register, and nothing is
translated again. Flags of `aux` are `UAM_F_*` (`ir.h`).

| Op | Form | Result | The core |
|---|---|---|---|
| `FADD` `FSUB` `FMUL` `FDIV` | `dst = Fop.W a, b, env` | W, or 32 with `RF32` (W 64: rounded once to binary32; 64 again with `WIDEN`) | `uam_fp_add` .. `uam_fp_div` |
| `FSQRT` | `dst = FSQRT.W a, _, env` | as above | `uam_fp_sqrt` |
| `FMA` | `FENV env` then `dst = FMA.W a, b, c` | as above: a*b + c, one rounding | `uam_fp_fma`; the negations and the NaN order a, c, b (`UAM_FP_NEG_*`, `UAM_FP_ORDER_ADB`) in aux (`UAM_F_FMA(neg)`) |
| `FCVT` | `dst = FCVT.W a, _, env` | the other format (W 32: 64 bits; W 64: 32 bits, 64 with `WIDEN`) | `uam_fp_convert`; with `EXACT` (W 32 only, no env) `uam_fp_widen`: exact, no flags, a signalling NaN stays signalling |
| `FTOI` | `dst = FTOI.W a, b, env` | 32 bits, 64 with `I64`; signed with `SIGNED` | `uam_fp_to_int`, toward zero with `TRUNC` and otherwise in env's mode, after a scale by 2^`UAM_F_SCALE` (a signed byte of aux). An invalid conversion gives the core's saturated value, or with `INVCONST` the operand `b` (of the result's width; empty otherwise) |
| `FFROMI` | `dst = FFROMI.W a, _, env` | W | `uam_fp_from_int` of the integer `a` of 32 bits (64 with `I64`), signed with `SIGNED`, times 2^`UAM_F_SCALE` |
| `FCMP` | `dst = FCMP.W a, b [, env]` | 8 bits: 0 less, 1 equal, 2 greater, 3 unordered | `uam_fp_compare`, signalling with `SIGNALLING`. env may be empty (env 0); a compare reads only its denormals-are-zero bit |
| `FCLASS` | `dst = FCLASS.W a` | 8 bits, `UAM_FP_C_*` | `uam_fp_class`; raises nothing |
| `FENV` | `FENV env` (width 32) | none | the environment of the `FMA` directly after it, the only F op whose operands leave no room for one |

**Flags.** Every op but `FCLASS`, `FENV` and an exact `FCVT` ORs the `UAM_FP_*` flags it
raised into the hart's accumulator `cpu->fp.acc`. Status fields that hold the last
operation's outcome rather than sticky flags (MIPS Cause; PowerPC FR, FI, FPRF and FPCC)
come from the op's *reports*, `aux` bits of the same ops, which the op's call of the core
does along with the operation:

| Bit | On | What the op also does |
|---|---|---|
| `REPORT` | every op that raises flags | replaces `cpu->fp.last` with its flags and `UAM_FP_LAST_SET` |
| `REPORT_OR` | the same, not with `REPORT` | ORs its flags and `UAM_FP_LAST_SET` into `cpu->fp.last`: a guest instruction made of several rounding steps, whose status is what all of them raised |
| `RCLASS` | `FADD` .. `FMA`, `FCVT`, `FFROMI` | sets `cpu->fp.res` to the class of its result (`UAM_FP_C_*`, of the result's format) in bits 0 to 4 with `UAM_FP_RES_CLASS_SET`; the compare outcome there is cleared |
| `RCMP` | `FCMP` | replaces the compare outcome in `cpu->fp.res` (bits 8 and 9, the op's result) with `UAM_FP_RES_CMP_SET`; the class there is kept |

So an ISA's fold tells three kinds of report apart by what is set: a *result* report
(`REPORT` and `RCLASS`: the instruction replaces the last flags, the result class and the
compare outcome, as a PowerPC arithmetic instruction replaces FR, FI and FPRF), a *flags*
report (`REPORT`: only the last flags, as a conversion to an integer replaces FR and FI and
leaves FPRF) and a *compare* report (`RCMP`: only the outcome, as a compare replaces FPCC
and leaves FR, FI and the rest of FPRF). Applying the class first and then the outcome gives
the status field of any sequence. `WIDEN`, with `RF32` on `FADD` .. `FMA` at W 64 and on
`FCVT` at W 64, delivers the binary32 result as the binary64 of the same value (exact, no
flags) in the same call: PowerPC's single-precision results, kept in binary64 registers.

None of the three words is in the register file. The ISA module's `fp_fold` merges them
into its status register in the register file, by its own rules, and clears them; the core
calls it (`uam_cpu_fp_fold`) before anything outside native code reads or writes the hart's
state (a snapshot save and so a state digest, `-d`, the debugger's and the monitor's
register reads and writes, register access by name, a rule's register read or write,
`--log-pc`, a switch to the hart), and a snapshot restore or a reset of the hart clears the
words. The module itself folds wherever the guest reads its status
register, and before the guest writes its flag bits, so that a cleared flag stays cleared.
The status register then holds whatever eager computation would have put there, at every
point where anything can see it.

**Placement.** Every F op is an effect: it is never removed (an unused result included),
merged with another, constant-folded or moved past an `IMARK`, an `EXIT` or another F op.
No F op takes a guard or faults; a conditional one is computed and its result chosen with
`SELECT`. An `FENV` stands directly before its `FMA`: neither the optimizer nor a pass puts
anything between them (`pass.h`). x86 `MIN`/`MAX` and compare predicates need no op of
their own: an `FCMP` and `SELECT`s or `EQ`s. Packed forms are one F op per lane: a
register lane is a 32-bit `GET` and `PUT` of its own, a memory source two 64-bit loads split
into lanes, every source lane read before any is written.

**Backends.** The interpreter and both JITs call one entry point of the core per op, format
and variant (`src/fp/fp_call.c`); an op with any of `REPORT_OR`, `RCLASS`, `RCMP` or `WIDEN`
calls an entry point of its own that reads those bits at run time, so an op without them
costs what it did before and one with them adds no IR op and no second call. The x86-64
JIT may instead execute an op as a host instruction where its result and flags cannot
differ from the core's (no report, env's rounding mode to nearest, toward zero, up or
down whatever its other fields, the accumulator already holding `INEXACT` and the
`ROUNDED_UP` the op would raise, no subnormal operand, a result neither zero, subnormal,
in the smallest normal binade, infinite nor a NaN, all checked at run time; a directed
mode is computed from the host's round to nearest and an exact error term, never by
changing the host's rounding mode), and redoes it by the call
otherwise (`src/exec/jit_x86.c`); what a block computes is the same either way. A JIT emitter
that does not know the F ops declines a block that holds one, which then runs on the
interpreter.

### 7.9 The V profile: integer lanes in the register file

`VOP` computes on 128-bit **slots of the register file**. A slot is 16 bytes at an offset that
is a multiple of 16, below 4096, and is one little-endian 128-bit integer, the way an x86 XMM
register and a PowerPC vector register lie there. The operands and the result are slots, not
temporaries:

| Field | |
|---|---|
| `W` | the lane width, 8 to 64 |
| `flags` | the operation (`uam_vop_op`) in bits 0 to 7, its immediate in bits 8 to 15 |
| `aux` | four slot numbers (offset / 16), a byte each: `d`, `a`, `b`, `c` from bit 0 on; 0 for those the operation does not read |
| `dst` | none, or the operation's 32-bit summary |
| `guard`, `a`, `b`, `c` | none |

**Order.** A `VOP` reads its sources whole, then writes `d`, which may be one of them, and
touches no other byte of the register file. It never faults. It is an effect at its place in the
block, as a `PUT` is: it counts as one for the commit rule (§8.5), a `GET` of the slot before
and after it reads the value before and after it, and it is never removed, merged or folded.
The optimizer forgets what it knew of `d`'s bytes, and the JIT brings the register writes it
has deferred to `a`, `b` and `c` to the register file first. A machine that stops at an
`IMARK` or takes a fault finds the slots as every instruction before it left them.

**Numbering.** Lanes and bytes are numbered from the most significant end of the slot, 0
first, as PowerPC numbers its elements. An ISA that counts from the other end converts the
number, or swaps even for odd and high for low, when it lifts.

**Operations.** `x`, `y`, `z` are the same lane of `a`, `b`, `c`. Results are cut to the lane
unless it says otherwise; *limited* is replaced by the nearest value the lane can hold.

| Operation | Lanes | Result |
|---|---|---|
| `and` `andc` `or` `xor` `nor` | 64 | `x & y`, `x & ~y`, `x \| y`, `x ^ y`, `~(x \| y)` |
| `sel` | 64 | `y`'s bit where `z`'s is 1, else `x`'s |
| `add` `sub` | 8-64 | the sum, the difference |
| `addus` `addss` `subus` `subss` | 8-64 | the same, limited as unsigned (`us`) or signed (`ss`) numbers; summary S |
| `addc` `subc` | 8-64 | 1 or 0: the carry out of `x + y`, and of `x + ~y + 1` (1 if `x >= y`) |
| `avgu` `avgs` | 8-64 | `(x + y + 1) >> 1`, the sum exact, unsigned or signed |
| `minu` `mins` `maxu` `maxs` | 8-64 | the lesser, the greater |
| `absdu` | 8-64 | the greater less the lesser, unsigned |
| `cmpeq` `cmpgtu` `cmpgts` | 8-64 | all ones if equal, greater unsigned, greater signed, else 0; summary C |
| `shl` `shr` `sar` | 8-64 | `x` shifted by the count `y`: as `SHL`, `LSHR` and `ASHR` (§7.1), `W` or more giving 0 or the sign; with the immediate `UAM_V_MODULO` by `y mod W`, with `UAM_V_MODULO_2W` by `y mod 2W`, with `UAM_V_NEGATED_2W` by `-y mod 2W` |
| `rotl` | 8-64 | `x` rotated left by `y mod W` |
| `shli` `shri` `sari` `rotli` | 8-64 | the same by the immediate, below `W` |
| `bshl` `bshr` | 8 | the whole slot shifted by 0 to 15 bytes, zeros in |
| `concat` | 8 | 16 bytes from byte `imm` (0 to 15) of `a` followed by `b` |
| `splat` | 8-64 | lane `imm` of `a` in every lane |
| `perm` | 8 | of the 32 bytes of `a` followed by `b`, the one the low five bits of `z` number. With the immediate `UAM_V_CONSTANTS` a `z` from 0x80 up stands for a byte itself: 0 below 0xC0, 0xFF below 0xE0, else 0x80 |
| `mergeh` `mergel` | 8-64 | the lanes of `a`'s and `b`'s upper (lower) halves in turn, `a`'s first |
| `pack` | 16-64 | `a`'s lanes, then `b`'s, in `W / 2` bits: the low half |
| `packuu` `packsu` `packss` | 16-64 | the same, limited: from unsigned to unsigned, signed to unsigned, signed to signed; summary S |
| `unpackh` `unpackl` | 8-32 | the lanes of `a`'s upper (lower) half, sign-extended to `2W` bits |
| `mul` `muladd` | 8-64 | `x * y`, `x * y + z`, the low `W` bits |
| `muleu` `mules` `mulou` `mulos` | 8-32 | the whole products, in `2W` bits, of the even lanes (0, 2, ...) or the odd ones, unsigned or signed |
| `mulaeu` `mulaes` `mulaou` `mulaos` | 8-32 | the same products, each plus `c`'s lane of `2W` bits there, cut to `2W` bits |
| `msum` | 8, 16 | in each 32 bits: `c`'s plus the products of `a`'s and `b`'s lanes there. The immediate: `a` and `c` signed (`UAM_V_A_SIGNED`), `b` signed (`UAM_V_B_SIGNED`), the exact sum limited, as signed as `a` (`UAM_V_SATURATE`), rather than cut; summary S |

**Summary.** An op that asks for it defines `dst`, 32 bits. S: `UAM_V_SATURATED` (1) if any
lane was limited, else 0, made to be ORed into a sticky flag (PowerPC: into the VSCR, whose
SAT is that bit). C: `UAM_V_ALL` (1) if every bit of the result is 1, `UAM_V_NONE` (2) if none
is, else 0 (PowerPC: CR6). An op not asked for one computes the same slot.

**Memory.** There is no 128-bit access. `uam_vld` and `uam_vst` (`ir.h`) emit two 64-bit `LD`s or
`ST`s and the `PUT`s or `GET`s of the slot's halves, so that every rule of §6 (faults, order,
byte order, watchpoints, bus timing) is that of ops which already exist. A load writes the
slot after both accesses.

**Why slots and not 128-bit values.** Values of 128 bits would want a second register class in
both JITs' allocators, two words a temporary in the interpreter and in everything that walks
temporaries, and a bridge for them at every call, for an op that in the common case reads its
operands from the register file and writes its result there. Measured on PowerPC, what the helper
cost was the way to it (the call through the ABI, the instruction word decoded again, VSCR and
CR6 read and written through the state's accessors): an op that names its slots is a direct call
of a function that does the one operation, without any new kind of value. The IR also says enough
for a code generator to keep slots in host registers within a block, so that a chain of ops need
not wait on the store of the one before; both JITs' do (`src/exec/jit_vop.c`).

**V op or base IR.** A lifter should use the V op wherever there is one, also for what a few
64-bit ops on the two halves would do (logic, modulo sums, merges): it is one host instruction or
two where the code generator has them and one call in the interpreter. Base IR remains for what
moves between slots and temporaries, loads and stores first of all. A slot written as two halves
and then read as a whole costs a host that loads 16 bytes a failed store forwarding, unless its
code generator loads such a slot by halves, as both do.

**No floats.** AltiVec's float lanes have rules of their own (NaN choice, flush of subnormals by
VSCR[NJ], no flags), which neither an F op nor a host instruction gives alone; they are a helper's.

**Passes.** A pass that walks register accesses must take a `VOP`'s slots into account
(`uam_vop_slot`), which is why a pass has to declare that it knows the profile (§11). The passes
ember ships look at `IMARK`s, `EXIT`s and scalar compares only; a `cmpeq` of lanes is not logged.

**Backends.** One function per operation and lane width in portable C (`src/exec/vop.c`) is the
definition. The interpreter calls it, and so do both JITs, directly, with the addresses of the
slots and the immediate, where they have no host instructions for the operation. The AArch64 JIT
has them for every one (`src/exec/jit_a64_vop.c`: Advanced SIMD, which every AArch64 host has),
the x86-64 JIT for nearly all (`src/exec/jit_x86_vop.c`), by what the host offers:

| Host | Operations that become native with it |
|---|---|
| SSE2 (every x86-64) | all but the ones below |
| SSSE3 | `perm`; `shl`, `shr`, `sar`, `rotl` of 8- and 16-bit lanes |
| SSE4.1, SSE4.2 | none; shorter code for minimum, maximum, 64-bit compares, 32-bit products and `packsu` |
| AVX2 | `shl`, `shr`, `sar`, `rotl` of 32- and 64-bit lanes |
| never | `msum` of 16-bit lanes with one of `a` and `b` signed, and of 8-bit lanes with only `b` signed and the sum limited |

`UAM_JIT_VNATIVE=N` in the environment lowers the level (0 none, 1 SSE2, 2 SSSE3, 3 SSE4.1,
4 SSE4.2, 5 AVX2; on AArch64 0 or 1) and `UAM_JIT_BASELINE=1` makes it SSE2, for the tests; what a block computes is
the same at every level. The native code keeps the slots it uses in host registers from one V op
to the next and stores every result at once, so the register file is never behind. A block with a
`VOP` is not a wait loop to skip (`spin.c`).

---

## 8. Block well-formedness

The verifier (run on every lifted block unless disabled with `--no-verify`) enforces these rules:

1. **Shape.** The block starts with `IMARK` and ends with exactly one terminator: an unguarded
   `EXIT`, `TRAP`, or `WAIT`. Nothing follows the terminator. Guarded `EXIT`s (side exits) may
   appear anywhere.
2. **SSA.** Every temporary is defined exactly once, before any use, and its width matches every use.
3. **Widths.** Operand and result widths follow §7. Immediates fit their width.
4. **Register bounds.** `GET`/`PUT` stay inside the register file.
5. **Commit rule (precise exceptions).** Within one instruction (from one `IMARK` to the next),
   no `PUT` or `VOP` may come before an op that can fault: `LD`, `ST`, `AMO`, `CAS`, `SYSRD`, `SYSWR`,
   `TRAP`, or a `MAY_FAULT` helper. In other words, an instruction does all of its checks into
   temporaries first, then commits register writes. A fault therefore always leaves the register
   file exactly as it was before the faulting instruction, so rollback costs nothing. (Partially
   completed multi-store instructions are allowed, as real hardware does the same.)
6. **Coverage.** A block covers guest code from at most two pages, and it records which pages
   those are so that self-modifying code can invalidate it.
7. **Length.** At most `max_block_insns` guest instructions per block (default 32,
   `--block-insns`), which bounds interrupt latency.
8. **Coverage op.** `COV` has width 32, two immediate operands and no guard, and comes
   directly after an `IMARK` that is not a continuation (`UAM_IMARK_CONT`); with
   `UAM_COV_SPLIT` or `UAM_COV_ERET` (one of them) it comes instead right before an `EXIT`
   (the final one for a split, one of kind `EXC_RETURN` for an eret), with only fences,
   `FRAME`s and other such flagged `COV`s between.
9. **`IMARK` shape.** Its pc is an immediate of address width, its length is non-zero, its only
   flags are `CONT` and `BREAK`, and a `CONT` mark cannot start a block. `n_guest` equals the
   number of `IMARK`s.
10. **Operand limits.** `W = 1` is legal only for `AND`, `OR`, `XOR`, `EQ`, `NE`, `SELECT` and as
    a `TRUNC` destination; everything else, memory and `GET`/`PUT` included, needs `W >= 8`
    (`BSWAP` 16). A conversion's source is a temporary, never an immediate. `TRAP` and `WAIT`
    operands are address-width. The fetch and debug access attributes are core-only and are
    rejected in IR. (The verifier enforces the `W >= 8` limit on the computing, memory and
    register ops; `EXIT`, `TRAP`, `WAIT`, `FENCE` and `HELPER` it holds only to a valid
    width, and lifters give them address width.)
11. **Compare record.** `CMPLOG` has width 8..64, operands `a` and `b` of that width, no `c`,
    no guard and no destination, only `UAM_CMP_*` flags, and does not start a block.
12. **Call frame.** `FRAME` has the address width, exactly one of the `UAM_FRAME_*` flags, no
    guard and no destination, and comes before an `EXIT` of its kind (`CALL`, `RET`,
    `EXC_RETURN`) with only fences, other `FRAME`s and `COV` markers between; its `b` is that
    exit's guard (an immediate if the exit has none), and a call's `a` is an immediate.
13. **Profiles.** An op of a profile (§11) appears only in a block of an ISA that declares the
    profile (`uam_verify_ctx.profiles`). An F op (§7.8) has width 32 or 64 (`FENV` 32), no
    guard and no `flags`, only the aux bits its op takes (`RF32` at width 64 only; `WIDEN`
    with `RF32`, or on an `FCVT` of width 64; not `REPORT` and `REPORT_OR` together), the
    operands and the result width of the table in §7.8, an environment of 32 bits; an `FENV`
    is directly followed by an `FMA` and every `FMA` directly follows an `FENV`. A `VOP` (§7.9)
    has an operation of the table at a lane width it has, an immediate in its range, its slots
    inside the register file and the unread ones 0, no guard and no operands, and a
    destination, of 32 bits, only where the operation has a summary.
14. **Access offsets.** An `LD` or `ST` with a nonzero `aux` (an offset, §6.2) is refused in a
    block not built with bus timing, on a store-conditional, and where the offset is not
    below its instruction's static cost plus the `COST`s that can run after it up to the next
    `IMARK` (one of a computed amount bounds nothing; one under a false constant guard never
    runs): the instruction ends after its last access.

The verifier runs after the lifter, again after the optimizer, and after each pass. The
optimizer (`uam_optimize`) keeps side effects, `IMARK`s and the order of the remaining `PUT`s;
it removes unreachable and dead code and a `PUT` that a later `PUT` of the same guest
instruction overwrites. A pass (`uam/pass.h`) may only insert ops, and never removes or
reorders guest-semantic ops or `IMARK`s.

---

## 9. Block results and asynchronous events

Executing a block returns exactly one of these results:

| Result | Cause | Next `pc` |
|---|---|---|
| `NEXT(target)` | An `EXIT` was taken | `target` |
| `TRAPPED(class, cause, tval)` | `TRAP` | Decided by `isa->take_exception` or the debugger |
| `WAITING(next_pc)` | `WAIT` | `next_pc` once woken |
| `FAULT(kind, addr)` | A memory, sysreg or helper fault | Decided by `isa->take_exception`. The faulting instruction's pc is the last `IMARK`. |
| `INTERRUPTED(pc)` | An exit request, a deadline or a `BREAK` mark (`UAM_IMARK_BREAK`: an `IMARK` the lifter flags so the block is left before that instruction, §10a) seen at an `IMARK` | `pc` of that `IMARK` (instruction not yet started) |

Every exception report (`uam_exception`, `isa.h`) carries the faulting
instruction's `pc` and, when that instruction is a continuation
(`UAM_IMARK_CONT`), the flag `UAM_EXC_F_CONT` and the `parent_pc` of the
instruction it continues. Memory faults distinguish **translation** faults
(`*_XLATE`: `isa->translate` refused the virtual address; `cause` carries the
ISA's sub-cause) from **bus** faults (`*_FAULT`: nothing answered at the
physical address). Alignment is checked before translation.

**Exit requests** are how the outside world interrupts a running block without polling on
every op. Any interrupt line change, `SYSWR` handlers that change interrupt enables, software
interrupt bits or the privilege level, translation changes, writes to translated code, stop
and reset requests, and a timer armed earlier than the current deadline all set
`cpu->exit_request`. The executor checks it at each `IMARK` but a block's first and continuations, and before
chaining into another block. Because of the commit rule, stopping at an `IMARK` is always a clean architectural
boundary. Interrupt acceptance (`isa->irq_take`) runs between blocks, and is guaranteed to be
re-evaluated only after an exit request (chained native code does not return to the loop
otherwise), so an ISA must raise one on every change that can make an interrupt
deliverable.

**Calls** ([`calls.md`](calls.md)). An instrument may answer a call instruction in place of the software it
would enter. Two ways lead to it, and an ISA has the one its instruction needs:

- *The instruction raises an exception* (`TRAPPED`: RISC-V `ecall`, MIPS `break`, ARM `svc`, x86 `int n`). Before
  `take_exception` the core asks `isa->call_of(cpu, exc, &call, &rest)` whether this trap is a call: its class, number
  and the pc behind it, with nothing entered or changed. Answered, `call_answered` (optional) does what completing the instruction
  leaves beside the pc (ARM's IT state, Xtensa's loop count). Code is lifted as without an instrument.
- *It raises none* (x86 `syscall`, the 6502's `brk`, the Z80's `rst`): the ISA sets `lifts_calls`, and where `uam_lift_calls(lc)`
  says someone listens its lifter puts a helper in front that calls `uam_cpu_offer_call`. True, and the helper completes the
  instruction and returns a failure, which raises nothing here and leaves the block. False, and the instruction runs as
  ever. Without a listener the block has no such op; placing the first one, or removing the last, discards the hart's code.

An ISA with neither has no call instruction, and an instrument that answers calls is refused on its harts.

---

## 10. Common idioms

These are canonical compositions that lifters should emit and optimisers should recognise:

| Need | Expression |
|---|---|
| `NOT a` | `XOR a, -1` |
| `NEG a` | `SUB 0, a` |
| move / copy | Use the source operand directly (SSA) |
| `a > b` (unsigned) | `ULT b, a` |
| `ROTL a, n` | `ROTR a, (SUB W, n)` |
| `MULHSU a, b` (signed × unsigned) | `SUB (MULHU a,b), (SELECT (SLT a,0), b, 0)` |
| Insert byte into 32-bit reg | `OR (AND r, ~0xFF00), (SHL (ZEXT.32 v), 8)` |
| Extract bits [hi:lo] | `TRUNC (LSHR a, lo)` or `AND (LSHR a, lo), mask` |
| Conditional store (ARM `STRxx`) | `[c] ST addr, v` |
| Instruction loops (x86 `REP`) | Execute one iteration, then `[more] EXIT <same pc>` |

---

Sections 10a to 10k record, one ISA at a time, what each needed from the IR and the core and
the conventions its lifter follows (the module is named at the start of each). RISC-V, the
first ISA, has no such section: the base rules above were written for it, and §13 shows its
lifting. Which CPU models a module has, what it models and what it leaves out are not
part of this specification: they are in [`architecture.md`](architecture.md), section 5,
and the README's status.

What a module declares besides its lifter is its descriptor, `uam_isa` (`uam/isa.h`), one
per ISA whatever the byte order: its name, address width, byte order (below, §10a) and fetch
order, register table and helpers; `init`, `fini` and `reset`; `take_exception`, `irq_take`,
`irq_wakeup` and `irq_input`; `sysreg_read` and `sysreg_write`; and the optional ones:
`translate` and `xlate_class` (§10a), `gdb` (`uam_gdb_arch`: the target description,
register numbering and widths a gdb stub serves for the harts of this ISA in one byte order,
with `pc_state_bits` where pc bits select an instruction set), `save` and `restore` of the
ISA's own state, `irq_lines` (what the interrupt observer is told), `switch_in` (a
multiprocessor machine is about to run this hart after another: state the platform keeps
once for all processors follows it), `pc_moved` (§10b), `regs_written` (the register file
or the debugger's view was written from outside the guest, by a hook, a tool or a board's
`uam_cpu_regs_written`: recompute `cpu->priv` and `cpu->code_key` from the state, as the
guest's own write keeps them; it runs after every pc hook that fires, so it is cheap and
changes nothing else), `access_state` (§6.1), `reg_spaces`
(§7.4), and bus timing's `bus_timing`, `irq_sample`, `irq_held` and `steal_halts` with
`entry_accesses`, the most bus accesses an interrupt's, an exception's and a reset's entry
make, `sysreg_accesses`, the most one system register op makes, and `widest_access`, the
widest of those and a helper's accesses in bytes, which the time limit's rule foresees on a
cost table (§6.2). A module reaches the rest of the machine
through its hart: `init` publishes the hart's line ends and declares its port ends on the
hart's brick (`uam_cpu_brick`; each input into `uam_cpu_irq_sink`), the module reads time
and arms its timers on the hart's clock (`cpu->clock`), reads the number its guest sees as
the processor's own with `uam_cpu_arch_id`, and a CPU model setter refuses after sealing
(`uam_cpu_model_check`).

## 10a. Delay slots and address translation (added for MIPS32)

These capabilities were added to the core when MIPS32 became the second ISA;
all are ISA-neutral and unused by ISAs that do not need them.

- **Continuation instructions (`UAM_IMARK_CONT`).** A frontend may mark an
  `IMARK` as a continuation of the previous instruction. The executor then does
  not take an asynchronous exit (interrupt / scheduler deadline) at that
  boundary, so an instruction group retires atomically with respect to
  interrupts. MIPS uses this to keep a branch and the instruction in its delay
  slot together: the branch computes its condition and target into temporaries,
  the delay slot is lifted under a continuation `IMARK`, and the block then
  exits - so a pending control transfer can never be lost to an interrupt
  landing between the two. A *synchronous* exception inside a continuation is
  reported with `UAM_EXC_F_CONT` and the branch's `parent_pc`, so the ISA can
  restart the whole group (MIPS: `EPC` = branch, `Cause.BD` = 1).

  A pc hook can only fire where a block starts, and the executor ends blocks before
  hooked instructions only at ordinary `IMARK`s. So the lifter is asked
  (`uam_lift_hooked`, only while the executor has hooks, and only where it would emit a
  continuation) whether the continuation is hooked; if it is, an ISA that can carry the
  group's state across a block boundary ends the block there instead. A hooked
  continuation still emitted fails translation with an error naming the pc and the
  instruction its group begins at (hook that one instead).

  An ISA splits only where the boundary is one the hardware has too, with state it
  already carries: ARM's IT state (in `cpsr`, so exceptions and debug stops inside an IT
  block exist on the hardware), the x86 interrupt shadow and Z80's after `EI` (both
  already carried in `cpu->priv` or the core's state). MIPS does not split: the hardware
  never stops between a branch and its delay slot (an exception or debug stop in the slot
  reports the branch, and both run again), so a hook on a slot is an error, as on AVR
  after `SEI`, the 8051 after an `IE`/`IP` write and Z80 behind a prefix. Hook the
  branch: it shows what the hardware would.

  Cost: nothing for code without such a hook (the lifter only asks while the executor has
  hooks). A hooked continuation pays on every pass: two blocks instead of one and, under
  the JIT, two changes of `cpu->priv`, each of which unlinks chained blocks. In a tight loop that measured about ten times the cost of a hook on an
  ordinary instruction under the JIT (some 300 ns a pass), 15-25% more under the
  interpreter: fine for a breakpoint or a crash pc, noticeable for a hook in a hot loop.
  An interrupt due at the boundary may be taken there (ARM), one instruction earlier than
  unhooked, which the hardware also allows.

- **Optional address translation (`isa->translate`).** An ISA may supply a
  virtual-to-physical translation that the executor calls for every fetch, load
  and store except `PHYS` accesses (and that loaders and debuggers use with the
  side-effect-free `UAM_XLATE_DEBUG` kind). ISAs that address physical memory
  directly (RISC-V M-mode) leave it NULL. A failure returns `UAM_ERR_XLATE`
  plus an ISA-defined sub-cause, which reaches `take_exception` unchanged (MIPS:
  address error, TLB refill, TLB invalid, TLB modified). Translated code stays
  valid while the hart runs at the same `cpu->priv` and, for code fetched
  through a mapping the ISA did not mark `fixed`, while `cpu->xlate_gen` is
  unchanged or, after it changes, while the block's pages still translate to the frames it
  was fetched from; the ISA bumps it with `uam_cpu_xlate_changed()` on TLB writes and
  address-space switches. An invalidation that names one address or one TLB entry calls
  `uam_cpu_xlate_changed_page(cpu, vaddr)` instead (for each page of the entry): the JIT's
  data-TLB entries that mapping may have made go, and only if the translation cache holds
  code fetched through a mapping containing `vaddr` (or code whose translation stopped at a
  fetch that failed, which depends on a page it was not fetched from) does `xlate_gen`
  move. Data entries of other pages stay, and so do the links of translated code. A page
  that gains a translation where it had none (a TLB entry written over a page no entry
  mapped) calls `uam_cpu_xlate_appeared_page(cpu, vaddr)` instead: no data-TLB entry can
  hold it, so none goes, and `xlate_gen` moves only if the translation cache holds code
  whose translation stopped at a fetch that failed (MIPS `TLBWI`/`TLBWR`). Such an
  ISA reports in `uam_xlate.page_shift` the size of every mapping larger than a page, so
  that a large page goes whole (x86-64 `INVLPG`; MIPS `TLBWI`/`TLBWR` of 4 KiB pages, larger ones use
  the full call; PowerPC `tlbie`, at 64 bits for each segment that maps the page; ARM's TLB maintenance by MVA). An answer that came from
  the processor's registers alone (a TLB or protection unit held in registers, translation
  switched off) is also marked `regs_only`; one that read a table in guest memory is not.
  A snapshot restore puts memory back without the guest having said that a mapping
  changed, so it drops every translation, unless the machine was at that snapshot before,
  `xlate_gen` has not moved since (nor a page been invalidated) and nothing was translated
  through such a table: then translated code keeps its links and the JIT's data cache its
  entries for loads, which is what a fuzz harness restoring before every input wants. A
  load or store (not an `AMO` or `CAS`) that crosses a page boundary is translated at
  both ends (its pages may map to unrelated frames); unless they turn out physically
  contiguous the executor moves its bytes one at a time, in the access's byte order, and
  a translation fault on the second page reports that page's first byte as `tval`.
  An answer that holds for less than the page (a page of 1 KiB, a part of a protection
  region) says so with a `uam_xlate.page_shift` below `UAM_PAGE_SHIFT`: the JIT's data TLB
  does not keep it, and code fetched through it is dropped at any change of a mapping. The
  accesses of an ISA that has such answers must not cross such a part. `uam_page_partial(shift)` says whether an answer
  is one, and `uam_page_room(va, shift)` (`uam/space.h`) how many bytes from `va` on it holds for, a page at most: what code
  that asks for a range steps by.
  An ISA whose translation a device may ask for (`uam_hart_offer_dma_map`, [`dma-map.md`](dma-map.md)) supplies `view` and
  `view_privs`: where a load or a store at a named privilege goes, a function apart from `translate`, since it takes of the
  hart's state only what software sets until it changes it, and nothing an exception's entry changes. It sets no bit, fills no cache,
  counts nothing and asks no cache of the module's own. `view_privs` gives the privilege bits the hart's model has, asked
  at sealing. NULL: the offer is refused.
  An ISA may also supply `xlate_class`: the part of a `cpu->priv` value its answers for
  loads and stores depend on (MIPS: the mode; x86: the CPL, mode, SMM, paging and A20M;
  PowerPC and ARM: the user bit). The JIT keeps its data TLB in four sets, one per class
  it has seen, so a change of `cpu->priv` that keeps the class (ARM's IT state, x86's
  interrupt shadow) costs it nothing, and a system call finds the kernel's entries and
  then the user's still in place. Without it every value of `cpu->priv` is a class.
  An ISA that can prove some answers unchanged across an address-space switch supplies
  `keeps_scopes` (whether a hart of its sealed model does) and gives each answer a
  `uam_xlate.scope`: 1..64 naming the part of its translation state the answer depends
  on, 0 for one every change drops (only a kept hart's fills read it, so a translate may
  leave it unset on other harts and keep its default path as it was: classic PowerPC,
  x86 and MIPS do, from a copy of their translate they take only on a kept hart, chosen
  by one test of a mode byte in their state). A board opts a hart in with
  `uam_hart_set_caches(h, UAM_CACHES_KEPT)` before sealing (sealing refuses it, naming the
  hart and its ISA, where `keeps_scopes` is NULL or says no); at its switches the ISA then
  calls `uam_cpu_xlate_changed_scopes(cpu, scopes)` (bit n - 1: scope n): `xlate_gen`
  moves as at a full change, the JIT's data-TLB entries of the named scopes and of scope
  0 go and the others stay, and the ISA drops its own walk cache by the same rule. A
  translated block whose pages were last found through scopes no change has touched
  since is returned with no new translation, and a direct link between two such blocks
  survives the change (jump-table and computed-exit entries do not). On a hart that did
  not opt in the call is `uam_cpu_xlate_changed`. A kept hart is the
  processor's TLB as its architecture describes it: a guest that edits a mapping and
  relies on a switch rather than the architecture's invalidation may see the old mapping.
  Classic PowerPC keeps: an answer through segment register n is of scope n + 1, a BAT's
  or one with translation off of scope 17; a segment register written with a new value
  changes its scope alone (its software-TLB entries that did not come from a BAT go too),
  one written with the value it holds changes nothing; BAT and SDR1 writes, `tlbia`,
  reset and restore stay full changes. Book E keeps nothing, nor does 64-bit PowerPC.
  x86 keeps global pages: an answer whose leaf has G, with CR4.PGE set, is of its
  region's scope (the 1 GiB of `va >> 30` under 4-level and PAE paging, the 4 MiB of
  `va >> 22` under 32-bit paging; the first 64 regions seen get scopes 1..64), every other
  answer of scope 0. A CR3 load (`mov` to CR3, a task switch) reads, for each region, the
  path above its tables under the old and the new root (4-level: the PML4 entry's P,
  R/W, U/S and XD and the whole PDPT entry; PAE: the PDPT entry; 32-bit: the page
  directory entry) and changes the regions whose path differs or is not present; the
  walk cache keeps the entries of the others. A load that changes every region held is a
  full change, as are the CR0, CR4 (and CR4.PCIDE cleared, on a kept hart) and EFER.NXE
  changes, A20M#, SMM entry and RSM, the SMRAM settings, INIT, reset and restore.
  MIPS keeps across an ASID change (an EntryHi write, TLBR), every model: an answer that
  reads no TLB entry (kseg0, kseg1, kuseg with ERL set, the fixed mapping) is of scope 1,
  a global entry's of scope 2, an ASID entry's of scope 0. The change drops scope 0 and
  makes a page change of each page of an entry of the new ASID that comes before a
  global entry over that page in the TLB's match order (a full change if that entry is
  of larger pages); TLB writes stay page changes, and ERL, reset and restore full
  changes. The TLB is registers, so a kept MIPS hart answers as a flushed one for every
  guest.

- **Executor stop marks (`UAM_IMARK_BREAK`).** The executor (never a lifter)
  may set this flag on an `IMARK` of a translated block so the block ends
  before that instruction; PC hooks and debugger breakpoints use it to run at a
  precise instruction boundary without per-instruction checks.

The ISA also declares its byte order (`byte_order`): fixed little or big, **chosen**
(a parameter of the hart, `uam_hart_set_big_endian` before sealing: MIPS and Xtensa
serve both orders from one module) or **switchable** (the guest changes it as it runs;
the module keeps the current order in `cpu->priv` and takes the hart's parameter as its
reset state: ARM's CPSR.E). The core turns it into the hart's order, `cpu->endian`, so
the executor reads instructions in the guest's order, and the fetch order
`cpu->fetch_endian`, which an ISA may fix with `fetch_endian` when code and data differ
(ARM BE8: little-endian instructions, big-endian data). A lifter puts the data order on
each memory op; a module of a chosen order reads `cpu->endian` at reset into its own
state, which its lifter reads once per block, never per instruction.

Later MIPS conventions (`isa/mips32`, for PIC32-class cores), again without new IR:

- **What the core has is read from its Config registers** (`uam_mips_config`): Config.MT
  (TLB or fixed mapping), Config1.CA (MIPS16e), Config3.ISA/ISAOnExc (microMIPS),
  Config1.FP, Config3.DSPP/DSP2P, Config3.MCU, Config3.VInt/VEIC, and `shadow_sets`.
- **ISA mode in pc bit 0**, as for ARM's Thumb bit (`pc_state_bits = 1`): EPC, ErrorEPC, jump
  targets and link addresses carry it; a handler enters in Config3.ISAOnExc's ISA.
- **Lift-time Status bits.** CU1, FR and MX change how instructions lift (the FPU's
  register layout, whether DSP instructions trap), so they are tagged in `cpu->priv` above the
  operating mode (`MIPS_PRIV_MODE`): code translated under one setting is not reused under
  another.
- **Shadow register sets** are swapped in and out of the register file on exception entry
  and ERET (only there does the current set change), so lifted code always reads the current
  set at fixed offsets; RDPGPR/WRPGPR reach the previous set through helpers.
- **MIPS16e** (`mips16.c`) recodes each instruction as the MIPS32 instruction that does the
  same (lifted by the MIPS32 lifter) where one exists; branches, jumps, ADDIUPC/LWPC and
  SAVE/RESTORE are lifted directly. JAL/JALX/JR/JALR's delay slot uses a continuation IMARK;
  the decoder is a pure function, checked against objdump by `tests/isa-mips`. **microMIPS**
  (`mips_umips.c`) works the same way; its delay slots are 16 or 32 bits (the `S` forms and
  JALRS need 16), and LWM/SWM/LWP/SWP, MOVEP, JRADDIUSP and LWXS are lifted directly.
- **FPU** (`mips_fpu.c`): loads, stores and moves are inline (register offsets from FR at
  lift time). Arithmetic, conversions and compares are F ops (§7.8, §10l) on the
  `uam_fp_mips` rules (legacy NaNs and the default NaN, tininess before rounding; FCSR.FS
  flushes subnormal results), each reporting Cause, the invalid conversions' 2^31-1 /
  2^63-1 by `INVCONST`. MOVF, MOVT, MOVZ, MOVN and the reserved C.cond encodings stay one
  helper on the register file, and so does every form while FCSR sets an Enable
  (`MIPS_KEY_FPTRAP` in the code key): the helper writes FCSR and, for an enabled
  exception, fails with the destination unchanged. Results are the same on every host.
- **DSP ASE** (`mips_dsp.c`): the encoding is checked at lift time (reserved, or DSP Disabled
  with Status.MX clear, tagged in `cpu->priv`); LWX/LHX/LBUX are inline loads; every other
  instruction is one helper on the register file, the accumulators (ac0 = HI/LO) and
  DSPControl. Its microMIPS encodings (all in POOL32A) are recoded to MIPS32 from a table,
  `umips_dsp.h`, generated from the GNU assembler by `tests/isa-mips/gen-umips-dsp.py` (each
  instruction assembled in both ISAs with one operand bit set at a time).
- **External interrupt controller.** The controller pushes its request (RIPL, vector,
  optional explicit offset, shadow set) through the hart's port `eic` (or
  `uam_mips_eic_input`), which requests an exit;
  `irq_take` compares RIPL with Status.IPL.

## 10b. Two instruction sets and IT blocks (ARMv7)

ARM needed no new IR; these are conventions of its lifter (`isa/arm`).

- **The instruction set is pc bit 0.** Thumb code runs at odd pcs (the address
  plus one, as ARM's interworking branches and ELF symbols already write it),
  ARM code at word-aligned pcs. Block and `IMARK` pcs carry the bit, so blocks
  of either set are cached and resumed apart, and a branch that may switch sets
  (`BX`, `LDR pc`, `POP {pc}`) is an ordinary computed `EXIT` to
  `SELECT (addr & 1), addr, addr & ~3`. Code is fetched at the even address.
- **Conditional execution is guards.** An instruction's condition becomes the
  guard of each of its side effects; a conditional branch is a guarded `EXIT`,
  followed by the block's unguarded `EXIT` to the next instruction. Flags live in the register file, one
  byte each, so a condition is one or two pure ops.
- **IT blocks are continuations.** The instructions an IT instruction covers are
  lifted with `UAM_IMARK_CONT` under their own conditions, so no interrupt is
  taken inside an IT block within one translated block, and a fault in one reports the IT instruction as
  `parent_pc` (from which the ISA recomputes the IT state for SPSR). When a block
  must stop inside an IT block (its length limit, a fetch that fails, a pc hook on a
  governed instruction), or an exception returns into one, the remaining
  IT state goes into `cpu->priv`, which tags translated code: the next block is
  lifted for it, one instruction at a time, until the IT block ends. An interrupt may be
  taken at such a boundary (the IT state goes to SPSR, as on the hardware). A pc set from
  outside the guest (`isa->pc_moved`) ends it.

## 10c. Condition register fields and lift-time privilege (PowerPC, 32- and 64-bit)

PowerPC needed no new IR either; these are conventions of its lifter (`isa/ppc32`).

- **Flags as bytes.** Each CR field is one byte of the register file (LT GT EQ SO in
  bits 3..0), and XER's SO, OV and CA one byte each, so a compare is one `PUT` of a
  `SELECT` ORed with SO, a conditional branch tests one byte, and `mfcr`/`mtcrf`/`mfxer` assemble
  or scatter the bytes. Carry and overflow of three-operand sums (`adde`, `subfe`,
  ...) are `CARRY` of each addition and the sign rule on the result.
- **The MSR bits code depends on are in `cpu->priv`.** Problem state, floating point
  available and the trace enables tag translated code, so a privileged instruction in
  problem state, or an FP instruction with MSR[FP] = 0, lifts to its exception
  directly, and with MSR[SE] or MSR[BE] (Book E: MSR[DE] with DBCR0's instruction-complete
  or branch-taken event) a block holds one instruction and arms the trace exception
  before it. Which privileged instructions exist (classic or Book E) is the CPU model's,
  fixed per hart.
- **Floating point on F ops where it can be** (§7.8, §10l). With Rc = 0 the arithmetic
  forms, the multiply-adds, `frsp`, `fcmpu`/`fcmpo` and `fctiw`/`fctiwz` are F ops on the
  `uam_fp_ppc` rules, whose reports give FR, FI, FPRF and FPCC. The record forms, `fres`,
  `frsqrte`, `fsel` and the FPSCR instructions call one `HELPER` with the instruction
  word, which reads and writes FPRs, the FPSCR and CR1 itself, and so does every form while
  the FPSCR enables an exception (`PPC_KEY_FPTRAP` in the code key). FP loads, stores and
  the sign moves stay IR (`lfs`/`stfs` convert between single and double through a pure
  helper).
- **No delay slots, no IT state**: every branch ends its block with guarded `EXIT`s;
  `bc` decrements CTR with a `PUT` before them.
- **Vector registers as pairs of doublewords** (`isa/ppc32/ppc_vec.c`). A
  vector register is a 128-bit little-endian integer in the register file, as an x86 XMM
  register is, so the architecture's byte element k lies at offset 15 - k. The loads and
  stores, the splats of immediates, `lvsl`/`lvsr` and the VSCR moves are 64-bit `GET`/`PUT`/`LD`/`ST` and pure ops on the two halves. An element
  load or store shifts by the address's place in its quadword: a shift of 64 or more gives
  0, so each half takes one shift and nothing is tested. MSR[VEC] is in `cpu->priv`, as
  MSR[FP] is. The descriptors differ in where the registers lie and in the width of an
  effective address, which in a 64-bit processor's 32-bit mode has a zero high half.
- **Vector integer arithmetic: one V op each** (§7.9; the table is in `isa/ppc32/ppc_vec.h`):
  the logical instructions and `vsel`, the sums and differences, modulo and saturating, the
  carries (`vaddcuw`, `vsubcuw`), averages, minimum, maximum, the compares, and the shifts and
  rotates by element, modulo the width. `vsl`, `vsr`, `vslo` and `vsro` are pure ops that shift
  the two halves as one 128-bit integer. A saturating op's summary is ORed into the VSCR, a recording compare's
  gives CR6. For `vsl` and `vsr` the architecture leaves the result undefined
  unless every byte of vB has the same three low bits; here the last byte's always count.
- **Vector permutes, packs and multiplies: the same.** One V op each: `vperm`, `vsldoi`,
  `vsplt*` of an element, the merges, the packs, the unpacks of signed elements, the even and
  odd multiplies, `vmladduhm` and the multiply-sums. One `HELPER` with the instruction word
  (`isa/ppc32/ppc_vec_ops.c`, plain integer C), which reads and writes the vector registers and
  the VSCR itself: what no V op is, the pixel packs and unpacks, the sums across and
  `vmhaddshs`, `vmhraddshs`. A sum is exact until it is whole; only then does it saturate or
  wrap.
- **Vector floating point: the helper, on the software floating-point core**
  (`isa/ppc32/ppc_vec_fp.c`), not F ops: an F op's flags end up in the FPSCR, which no vector
  instruction may touch. Four binary32 elements, rounded to nearest, nothing raised but
  VSCR[SAT] by the conversions to integers. `vmaddfp` and `vnmsubfp` round once. A NaN operand
  is the result, quieted, vA's before vB's before vC's (vB is the addend); an invalid operation
  gives 0x7FC00000. With VSCR[NJ] set a denormal operand is a zero of its sign, and so is a
  result below 2^-126 before rounding. The editions of the manual differ on whether `vrfip` and
  `vrfim` flush their operand; they do here, as its general rule has it. -2^31 converts to a
  signed word without SAT, being in range.
- **The estimates are ember's own definition**, one value on every host, where the architecture
  only bounds the error: `vrefp` is the correctly rounded 1/x; `vrsqrtefp` the correctly
  rounded reciprocal of the correctly rounded square root, within 1.5 units in the last place;
  `vexptefp` the correctly rounded 2^x and `vlogefp` the correctly rounded log2(x), from the
  core's 80-bit functions (every operand was checked: none lies near enough to a tie for their
  error to matter). NJ applies as to the arithmetic. A processor's own estimates are coarser
  and differ from these, so a guest that depends on their exact bits does too.
- **Unaligned vector loads and stores** (`UAM_PPC_EXTRA_VLX`). `lvlx` and `lvrx` load the
  aligned quadword and shift it as one 128-bit integer, `lvrx` of an aligned address under a
  false guard, since it accesses nothing. `stvlx` and `stvrx` are guarded `ST`s of 1, 2, 4 and 8
  bytes, one for each bit of the number of bytes, so that no byte beside them is written.

## 10d. Two address spaces and registers in memory (8-bit AVR)

The AVR needed no new IR either; these are conventions of its lifter (`isa/avr8`).

- **A Harvard machine on one bus.** Program memory and the data space are separate address
  spaces with overlapping addresses. The board puts program memory at bus address 0 and the
  data space at 0x800000, as the GNU tools do in ELF files; `isa->translate` adds the base to
  loads and stores and leaves fetches alone, so the IR addresses the data space with plain
  `LD`/`ST`, and LPM/ELPM read program memory with `PHYS` loads. The pc is a byte address
  (twice the AVR's word PC). A debugger or loader (`UAM_XLATE_DEBUG`) uses bus addresses.
- **Registers that are also memory.** On some cores data addresses 0-31 are the register
  file, and SREG, SP, RAMPx and EIND (and the AVRxm/AVRxt interrupt controllers' registers)
  are I/O registers in the data space. An access with a constant address (IN, OUT, SBI, CBI,
  LDS, STS) becomes a `GET`/`PUT` or a `SYSRD`/`SYSWR`. An access through a pointer computes
  whether its address is one of those registers, and does a guarded `HELPER` for them and a
  guarded `LD`/`ST` for the rest of the data space; a guard that is false leaves 0, so the
  two results are ORed.
- **Flags as bytes.** SREG is one byte per flag in the register file, as on ARM and PowerPC;
  the half-carry is bit 4 of `a ^ b ^ result` for additions and subtractions alike.
- **SEI's shadow.** SEI sets SREG.I with a `SYSWR` that requests an exit and lifts the next
  instruction as a continuation (`UAM_IMARK_CONT`), so that instruction runs before any
  interrupt, as the core promises (`sei; sleep` sleeps). A pc hook on that instruction is
  an error (section 10a).
- **Skips** (CPSE, SBRC/SBRS, SBIC/SBIS) end the block with a guarded `EXIT` past the next
  instruction, whose length (one or two words) the lifter reads.

## 10e. Two microarchitectures, one descriptor (AVR32)

AVR32 needed no new IR; these are conventions of its lifter (`isa/avr32`).

- **One descriptor, the model decides.** AVR32A and AVR32B share the instruction set; the CPU
  model (`uam_avr32_configure`) says which a hart is, and with it how events save state, the
  memory map, and whether SIMD exists. `cpu->priv` is 0 in application mode and 1 in the
  privileged modes, so a privileged instruction in application mode lifts to its exception.
- **Flags as bytes.** C, Z, N, V, Q, L and T are a byte each in the register file; the rest of
  SR (mode, masks, debug) is in the ISA's state, so a mode change goes through a system
  register write or a helper and requests an exit.
- **The PC is not a register.** R15 reads fold to the instruction's address; writes to it are
  computed `EXIT`s.
- **Interrupts from outside.** The handler of an interrupt is EVBA plus an autovector that the
  board's interrupt controller supplies when the CPU takes it (the hart's port `autovector`,
  an irq-ack asked with the level);
  COUNT==COMPARE is an output line of the CPU that the board routes back in, as on the
  hardware. COUNT counts scheduler ticks.
- **Translation without side effects.** AVR32B's TLB lookup is `isa->translate`; a miss or a
  protection fault becomes the event, and the TLB entries' Accessed bits are set by tlbw only.

## 10f. Banks, a hardware stack and four instruction sets (8-bit PIC)

The 8-bit PIC needed no new IR; these are conventions of its lifter (`isa/pic8`).

- **One descriptor, four instruction sets.** The baseline (12-bit), mid-range and enhanced
  mid-range (14-bit) and PIC18 (16-bit) families share a data-space model and differ in
  encodings; the CPU model (`uam_pic_configure`) picks the decoder.
- **Program memory as the tools lay it out.** Program memory is at bus address 0 as gpasm's
  hex files have it: a 12- or 14-bit word in two little-endian bytes (the pc is twice the word
  PC, the upper bits of each word ignored on fetch), PIC18 byte addressed. The data space is
  at 0x800000 through `isa->translate`, as on the AVR; program-memory reads (TBLRD, an enhanced
  FSR at 0x8000 and above) are `PHYS` loads.
- **Operands resolved at lift time where the hardware fixes them.** A file-register operand
  becomes a data address. The core's registers mirrored in every bank (INDF, PCL, STATUS,
  FSR, PCLATH, INTCON, and the enhanced core's 0x00-0x0B) and PIC18's access bank are
  constant addresses: GET/PUT, or SYSRD/SYSWR for INTCON, RCON, STKPTR and TOS (an INTCON
  write may enable an interrupt, so it requests an exit). A banked operand (RP bits, BSR,
  baseline FSR<7:5>) or an indirect one is computed at run time; where it can reach a core
  register, a guarded `HELPER` handles those and a guarded `LD`/`ST` the rest, the results
  ORed as on the AVR. A named INDF (PIC18: POSTINC, POSTDEC, PREINC, PLUSW) is an indirect
  access with its FSR update; through an FSR, INDF-class registers read 0. The enhanced FSR
  map (traditional, linear, program memory) is computed in IR, its unimplemented ranges by a
  false guard.
- **Register writes last, flags after the destination.** Every instruction queues its
  register writes and commits them after its loads, stores and helpers (the commit rule). The
  data sheets' rule that an instruction setting flags overrides its own write of STATUS
  follows: the flags are queued after the destination.
- **PCL writes and run-time redirects.** A constant write to PCL is a computed `EXIT` (with
  PCLATH, PCLATU, or baseline STATUS PA). A run-time core write returns `pc | 1` when it hit
  PCL, and the instruction ends with a guarded `EXIT` on that bit. GOTO/CALL targets that take
  page bits from PCLATH or PA exit directly when the page is the one the code is in (the
  common case, so the cache can chain) and indirectly otherwise.
- **A stack outside memory.** The hardware return stack is ISA state, pushed and popped by
  helpers whose result also says whether an overflow or underflow reset the core (STVREN);
  then the instruction leaves for the reset vector. Interrupt entry, the enhanced core's
  context save and PIC18's fast register stack are in `irq_take`.
- **Skips** end the block with a guarded `EXIT` one word on: a PIC18 skip over a two-word
  instruction lands on its second word, which executes as a NOP, as on the hardware.

## 10g. Four address spaces and banked registers (8051)

The 8051 needed no new IR; these are conventions of its lifter (`isa/mcs51`).

- **Spaces on one bus, RAM in the hart.** Code is at bus 0, external data (MOVX) at
  `UAM_MCS51_XDATA_BASE` and the SFRs at `UAM_MCS51_SFR_BASE` (plus page x 0x100 with SFR
  paging), so MOVX and peripheral SFR accesses are plain `LD`/`ST`. The 256 bytes of internal
  RAM are the first bytes of the register file: a direct address below 0x80 (and a bit in the
  bit-addressable area) is a `GET`/`PUT`, an indirect one (@R0, @R1, the stack) a `HELPER`.
  With SFR paging the page is a register-file byte the address adds in.
- **The bank as translation state.** R0-R7 are internal RAM 8 x PSW.RS + n. A block is lifted
  for the bank (and, on a core with two, the data pointer) in effect, which the ISA keeps in
  `cpu->priv`; a write to PSW or the data-pointer select is a `SYSWR` that updates it and
  ends the block, so the next block is looked up, and translated, for the new state.
- **The core's SFRs.** ACC, B, SP, DPL/DPH and the page register are register-file bytes
  (`GET`/`PUT` for a direct address); PSW is CY, AC and OV one byte each plus a byte of its
  other bits, P being computed from ACC when PSW is read; IE, IP, PCON and the model's
  extended interrupt registers are `SYSRD`/`SYSWR`. Bit instructions on any SFR are a
  read-modify-write of its byte.
- **IE's shadow.** A write to IE or IP requests an exit and lifts the next instruction as a
  continuation (`UAM_IMARK_CONT`), so it runs before the interrupt the write enabled. PCON's
  IDL (and PD) make the hart wait from the system register write.
- **Code banks through translation.** Above the model's `bank_from`, `isa->translate` maps
  fetches and MOVC loads onto the bank each selects; those translations are not fixed, and a
  bank change calls `uam_cpu_xlate_changed`.

## 10h. Decimal mode as translation state and the interrupt poll (6502)

The 6502 needed no new IR; these are conventions of its lifter (`isa/m6502`).

- **One space, 16-bit arithmetic.** Address a is bus address a. Effective addresses are
  computed in 16 bits and zero-extended, so indexing wraps at 64 KiB as on the chip; the
  zero-page modes add in 8 bits (zp,X wraps within the page, and a zero-page pointer at 0xFF
  takes its high byte from 0x00). The stack is `LD`/`ST` at 0x100 | S.
- **Flags one byte each.** C, Z, V and N are register-file bytes (0 or 1); I and D, whose
  changes have effects beyond the bit, are one byte only the system code writes (a `SYSWR`).
  P is assembled when PHP, BRK or an interrupt pushes it, with B and bit 5 set as each does.
- **D as translation state.** On a model with decimal mode, a block is lifted for the value
  of D in effect, which the ISA keeps in `cpu->priv`: ADC and SBC lift to binary IR, or to a
  pure `HELPER` that applies the model's decimal rules (the NMOS and 65C02 flags differ). SED,
  CLD and PLP are a `SYSWR` that updates D and ends the block; SED or CLD that leaves D as
  translated lifts to nothing. On the 2A03 D is a flag only and blocks run on.
- **The interrupt poll.** The chip polls IRQ before an instruction's last cycle, so after CLI
  (or a PLP clearing I) one more instruction runs before a pending IRQ, and after SEI (or a
  PLP setting I) a request already pending is still taken, with I set in the pushed P. The
  lifter ends the block after those instructions; the `SYSWR` records the old I, and at the
  boundary `irq_take` either lets the pending IRQ in as if I were still clear, or declines it
  and requests an exit, which the executor honours after the next instruction. RTI's `SYSWR`
  takes effect at once. On a bus-timed hart (6.2) the poll is also the sample point
  (`irq_sample` 2), and `irq_held` clears the CLI, SEI and PLP deferrals when a hold
  begins.
- **Read-modify-write on NMOS.** An NMOS INC, DEC, shift or combined instruction on memory is
  `LD`, `ST` of the byte read, `ST` of the result: a device register sees both stores.
- **WAI, STP, JAM.** WAI is `WAIT` (the ISA wakes on any request, masked or not); STP and the
  NMOS JAM opcodes are a `SYSWR` that stops the core and a `WAIT` it never wakes from.

## 10i. Prefixes, flags whole and a register that counts (Z80)

The Z80 needed no new IR; these are conventions of its lifter (`isa/z80`).

- **Two spaces on one bus.** Memory is at bus 0 and the I/O ports at `UAM_Z80_IO_BASE`, so
  IN/OUT are plain `LD`/`ST`. The port address is the 16 bits the Z80 puts out (A or B on the
  high byte), ANDed with the board's decoding at lift time. Memory addresses wrap at 64 KiB,
  so a 16-bit memory access is two byte accesses.
- **Prefixes are part of the instruction.** DD and FD select IX or IY for HL (and IXH/IXL for
  H and L, except in an instruction with an (IX+d) operand); an instruction is its prefixes
  and opcode, one `IMARK`. A prefix that another prefix follows does nothing and is an
  instruction of its own, lifted with the next as a continuation (`UAM_IMARK_CONT`), since the
  Z80 takes no interrupt between them.
- **Flags whole.** F is the byte the Z80 has (bits 3 and 5 included), computed whole by each
  instruction that sets flags: from the result, or MEMPTR for BIT n,(HL), or the address of a
  repeating block instruction while it repeats. MEMPTR is a register-file word that the
  instructions setting it write.
- **Q and R as register-file state.** Each instruction records in a byte whether it set the
  flags (SCF and CCF take bits 3 and 5 from `(Q ^ F) | A`, Q being F or 0); the lifter writes
  it only when it changes within the block. R is a counter byte each instruction adds its
  opcode fetches to (one per prefix and opcode), with bit 7 kept apart.
- **Register writes last.** Every instruction queues its register writes and commits them
  after its loads, stores and system register accesses (the commit rule); conditional
  CALL/RET use guarded stores, loads and writes.
- **EI's shadow.** EI is a `SYSWR` that requests an exit and lifts the next instruction as a
  continuation, so it runs before the interrupt. When the block ends at EI (also when the
  next instruction has a pc hook), the core's shadow
  flag (set by EI, cleared by the next instruction's `SYSWR`) makes `irq_take` let one more
  instruction run. RETN/RETI (IFF1 from IFF2), IM and LD A,I/R's IFF2 are system registers too.
- **Repeating block instructions** do one iteration and `EXIT` to themselves while they repeat,
  so each iteration is an instruction and an interrupt can come between them.
- **Bus timing** (6.2): the schedule (`schedule` in `z80_lift.c`) places each memory access
  at T3 of its machine cycle and each port access at the T3 after the automatic wait state;
  `irq_sample` 2 (the rising edge of the last T-state), `irq_held` clears EI's shadow flag,
  `steal_halts` every kind.

## 10j. A configurable core, register windows and zero-overhead loops (Xtensa)

Xtensa needed no new IR; these are conventions of its lifter (`isa/xtensa`).

- **The options are the model's.** One module for every configuration: the CPU model lists the
  options, and an instruction or special register of an option the model lacks is an illegal
  instruction, decided when the block is lifted. The decoder is a table of fixed bits over the
  little-endian instruction word (generated from `tests/isa-xtensa/opcodes.py`, checked against
  the GNU tools of each core); a big-endian core lays each format's fields out in the opposite
  order, and the decoder rearranges them to the little-endian word first.
- **The current window in the register file.** With the Windowed Register option the physical
  file holds every frame, and the 16 registers WindowBase selects are copied to fixed offsets
  while they are current; ENTRY, RETW, ROTW, a window exception and its return, and a write of
  WINDOWBASE put them back and load the new ones (in a helper or a system register write), so
  lifted code reads `a0`-`a15` at fixed offsets. The window-overflow check of an instruction
  that names `a4`-`a15` is a guarded `TRAP` on a register-file word the system code keeps
  (WindowStart rotated to WindowBase, zero while PS.WOE is clear or PS.EXCM set), tested once
  per window group per block; the exception picks the frame to spill and its vector.
- **Zero-overhead loops through a lift-time loop end.** The loop-back happens when an
  instruction falls through to LEND with LCOUNT not zero and PS.EXCM clear. A block is lifted
  with LEND's value at the time and ends there when LEND is one of its boundaries, followed by
  the loop-back: `[LENDA == LEND] PUT LCOUNT - 1; [..] PUT LENDA; [..] EXIT LBEG`. LENDA, a register-file word,
  is LEND while a loop-back can happen and all ones otherwise. On entry every block checks that
  LENDA is not at another of its boundaries; if it is (the loop end moved into code translated
  before), the hart runs one instruction per block (a bit of `cpu->priv`) with the loop-back
  tested after each, and the code's next translation sees the new LEND. LCOUNT therefore is not
  translation state, and a loop's iteration count never causes a new translation.
- **Exceptions as values, vectors at VECBASE.** EXCCAUSE values are `TRAP` causes; window
  overflow and underflow, BREAK (a debug exception, or nothing at or above DEBUGLEVEL), and the
  helpers' failures (ENTRY's overflow, RETW's underflow, MOVSP's Alloca) have causes of their
  own that `take_exception` turns into the vector and the state the ISA defines. Bus faults are
  LoadStoreError and InstructionFetchError, Region Protection's refusals (`isa->translate`)
  Load/StoreProhibited and InstFetchProhibited, misaligned accesses LoadStoreAlignment on a core
  with the Unaligned Exception option. There is no PrivilegedCause: the cores have one ring
  (their configuration's RING field has no bits, so PS.RING reads 0), and PS.UM only chooses
  the user or kernel vector.
- **Interrupt levels between blocks.** INTERRUPT is the level lines as they are plus the
  latched edge, software and timer bits; `irq_take` takes the highest level above PS.INTLEVEL
  (and above EXCMLEVEL while PS.EXCM is set; the NMI regardless): level 1 through the user or
  kernel vector with EXCCAUSE 4, higher levels through their own with EPCn and EPSn. Writes of
  PS, INTENABLE, INTSET, INTCLEAR and CCOMPARE, RSIL and the returns request an exit. CCOUNT
  counts ticks of virtual time; each CCOMPARE match is a scheduler timer.
- **Coprocessors by a dynamic check.** The FPU's instructions test CPENABLE once per block (a
  register-file copy), so changing CPENABLE, as an RTOS's lazy context switch does, never
  retranslates code. FP arithmetic, multiply-adds and conversions are F ops (§7.8, §10l) on
  the `uam_fp_xtensa` rules; the compares, MADDN.S and the division and square-root seeds
  and steps are one helper on the register file; RUR/WUR FSR fold through a helper; FP
  loads, stores and moves stay IR. MAC16's 40-bit accumulator is IR on 64-bit values.

## 10k. Privilege as translation state, and interrupt shadows (x86-64)

The module is `isa/x86`.

- **`cpu->priv` holds everything decoding and translation depend on**: CPL (bits 0-1), mode
  (bits 2-3: real, protected, IA-32e, virtual-8086), SMM (4), default code size (5-6), 32-bit
  stack (7), paging (8), A20M# (9), an interrupt shadow carried into the block (10) and the SMM
  code-fetch check (11). Translated code is never reused across a change of any of them.
- **`CONT` for the interrupt shadow.** The instruction after `STI` or `MOV SS` is a
  continuation, so no interrupt lands between them. Unlike a delay slot, its fault is its own:
  the parent has completed. When a block must end inside the shadow (a run of openers, or a
  pc hook on the shadowed instruction) the `X86_H_SHADOW` helper carries it in `cpu->priv`;
  a helper, because it follows the opener's own register writes (`MOV SS`).
- **An address that is not canonical misses, and only a miss looks.** In IA-32e mode bits 63 to
  48 of an address must be copies of bit 47. Both TLBs hold whole page numbers, so such an
  address hits no entry, and the walk refuses it in front of the first table: an access that
  hits pays nothing. The miss's `fault` is `UAM_X86_MISS_NOT_CANONICAL`, which
  `take_exception` makes #GP(0), CR2 untouched, or #SS(0) where it decodes the instruction
  again and finds an access to the stack segment. A branch to a fixed target is judged when it
  is translated; an indirect `JMP` or `CALL` and a `RET` test theirs with a guarded `TRAP`, since
  the fault is the branch's, with nothing pushed or popped. Far transfers, `IRET`, `SYSRET`, a
  gate's offset, `WRMSR` of an address, `LGDT`, `LIDT`, `LLDT` and `LTR` ask in C.
- **I/O ports are memory.** A port is the physical address `UAM_X86_PIO_BASE` + port. The string forms `INS` and `OUTS` are `PHYS` `LD`/`ST` there; plain `IN` and `OUT` are one helper, which makes the same bus access and also records the I/O state an SMI handler reads.
- **128-bit division is a helper**, as is everything that touches descriptors or system state.
- **SSE/SSE2 floating point is F ops on the software floating-point core** (§7.8, §10l;
  `uam/fp.h`, the `uam_fp_sse` rules: the first source's NaN, the negative default NaN,
  tininess after rounding, the denormal rule `UAM_FP_DEN_YIELD`), so results and MXCSR are
  the same on every host. Scalar and packed arithmetic, MIN, MAX, the compares and the
  conversions are F ops, packed binary32 one per lane; env comes from `x86_sse_check`, the
  helper each block's first float instruction calls. MXCSR.RC, DAZ and FTZ (with underflow
  masked) apply; DE follows the architecture's precedence (a NaN operand, an invalid
  operation or a division by zero in the element come first). RCP and RSQRT, the SSE2 and
  MMX integer forms and the x87 stay on the `x86_sse` and `x86_x87` helpers; RCP and RSQRT
  are the correctly rounded reciprocal and the reciprocal of the rounded square root, with
  the architecture's special cases (a subnormal operand reads as zero, a tiny reciprocal is
  zero) and no flag. While MXCSR unmasks an exception (`X86_KEY_SSE_TRAP` in the code key)
  every float form is the helper; an unmasked exception still raises no #XM: the result is
  written and the flag set as if it were masked. STMXCSR and LDMXCSR are helpers that fold.

## 10l. An FPU on F ops (x86-64 SSE, MIPS32, PowerPC, Xtensa)

An ISA module whose FPU computes IEEE binary32 and binary64 values adopts the F profile
(§7.8) form by form; a form it does not convert stays a helper, which keeps working as
before. What a module provides:

- **The declaration**, at the end of `uam_isa`: `.profiles = UAM_PROFILE_F`, `.fp_arch` the
  core's rule set for the architecture (`uam_fp_sse`, `uam_fp_mips`, `uam_fp_ppc`,
  `uam_fp_xtensa`, or a new `uam_fp_arch` in `src/fp/fp_arch.c` with its vectors), and
  `.fp_fold`. Every hart of the ISA then gets the profile; a pass placed on it must declare
  `UAM_PROFILE_F` in `uam_pass.profiles` or sealing refuses the hart.
- **The environment**: a 32-bit value `UAM_F_ENV(rm, ftz, daz, wrap)` computed from the
  control register, once per block where the optimiser can share it (MIPS FCSR.RM and FS,
  PowerPC FPSCR[RN], Xtensa FCR[1:0]), or the result of a helper the block calls anyway
  (x86's `x86_sse_check`). Compute it again after anything in the block that may write the
  control register.
- **Reports** for status fields that hold the last operation rather than sticky flags:
  `REPORT` for the flags (MIPS Cause), with `REPORT_OR` on the later steps of an
  instruction that rounds more than once; `RCLASS` for a result class (PowerPC FPRF);
  `RCMP` for a compare outcome (FPCC). An FPU whose flags are all sticky (SSE's MXCSR,
  Xtensa's FSR) reports nothing.
- **The fold** `fp_fold(cpu)`: merge `cpu->fp.acc`, `.last` and `.res` into the status
  register in the register file by the architecture's rules, then clear the three words.
  The core calls it (through `uam_cpu_fp_fold`, which skips it while the words are 0)
  wherever state is observed from outside; the module calls it where the guest reads the
  status register and before the guest writes its flag bits, in the helpers that do so
  (`x86_stmxcsr`, `x86_ldmxcsr`, FXSAVE and FXRSTOR; CFC1 and CTC1; the PowerPC FPU
  helper; Xtensa's `xt_fsr`) and in every float helper that reads or replaces the status
  register. A helper that only ORs flags into the register needs no fold before it.
- **Trap-enabled code.** F ops never trap. If an enabled exception must stop the
  instruction, keep a bit in the code key while any enable is set (`X86_KEY_SSE_TRAP`,
  `MIPS_KEY_FPTRAP`, `PPC_KEY_FPTRAP`), recompute it wherever the enables can change
  (the control register's writes, reset, restore, and `regs_written` for a write from
  outside the guest) with an exit when it changes, and lift every float form to its helper under the bit.
- **What stays a helper**: estimates (reciprocal and square-root seeds), forms whose status
  an F op cannot report as the architecture does (MIPS MOVF/MOVT/MOVZ/MOVN), forms whose
  result needs the register file's flags (PowerPC's record forms), the status register's
  own instructions, and any form where an F op and the IR around it measured slower than
  the helper (Xtensa's compares).

The proof for a converted form is its helper's pin run through lifted code
(`tests/unit/lifted_pin.h`, `--lifted interp|jit`): the same golden file, through the
lifter, the optimiser and each backend. A JIT needs nothing from the module: every F op is
a call of the core on both hosts, and the x86-64 JIT's host instructions apply only to ops
that report nothing (REDESIGN 20.4).

## 10m. Registers of 128 bits and nothing else (SPU)

These are conventions of its lifter (`isa/spu`), whose references
are to the SPU ISA document, Version 1.2.

- **A register is a slot of the V profile** (7.9), one 128-bit little-endian integer in the
  register file as PowerPC's vector registers are (10c), and an instruction on elements is a V op,
  or two or three. The counts of its shifts are `shl`, `shr` and `sar`'s modulo twice the element's
  width, for the right shifts ("rotate and mask") negated first, and `shufb` is `perm` with
  `UAM_V_CONSTANTS`. A V op's operand that is an immediate, and what `mpyh` has between its ops,
  is in a scratch slot behind the register file (`regfile_scratch`, 3.2).
- **The rest is lifted on the register's two 64-bit halves** (the `sv_` functions of `spu_lift.c`):
  loads and stores, constants, the insertion controls (`cbd` to `cdx`, shifts by the address), sums
  with a carry in (`addx`, `cgx`, `sfx`, `bgx`: a carry out is the majority of the top bits), `clz`,
  `cntb`, `sumb`, the masks and gathered bits (`fsm*`, `gb*`: a multiplication copies or collects
  the bits), and the shifts of the quadword by a register, where the IR's rule that a count of 64 or
  more gives 0 makes a 128-bit shift three shifts a half without a test. So are the compares of
  words: the left half of one is two `EQ`, `SLT` or `ULT` and a `SELECT` each, which the compare
  pass (7.6) sees.
- **Logic, and sums with an immediate, follow their operands**: V ops where one of the same block
  left an operand, else ops on the halves. They are a program's counters, addresses and tests as
  well as parts of a computation, and a value that changes sides goes through memory
  ([`jit-perf.md`](jit-perf.md), "The SPU").
- **Single precision is a helper** (`spu_fp.c`), not F ops: it is no IEEE arithmetic
  (exponent 255 is an ordinary one, denormal operands and results are 0, results are cut), and
  its flags are kept per element in the FPSCR, which one accumulator could not tell apart. The
  helper computes the four elements on `uam_fpxr_*` (`src/fp/fp_xr.c`, integers only) and ORs
  their flags into the FPSCR itself; `fscrrd` and `fscrwr` are IR, with a mask for the bits that
  exist. The compares and conversions, though they raise nothing, are the helper's too.
- **Double precision is another** (`spu.fp64`), on the shared core's binary64 (`uam/fp.h`) with
  a rounding mode of each doubleword's own. It is IEEE 754's but for denormal operands, which
  read as zeros with a flag, and NaN results, always the default NaN with one. The compares and
  `dftsv`, optional in the ISA, are in models with `UAM_SPU_OPT_DFCMP` and invalid without.
- **The estimates are ember's own definition** where the document leaves them open. It fixes
  the form of the result of `frest` and `frsqest` (a base of 13 bits, a step of 10), what `fi`
  computes from it, and the accuracy after one step of Newton-Raphson; it prints no table.
  Each of the 32 (for the root 64) entries is the line with the least largest error over its
  part of the range, but one that the document's text for zeros pins down. An estimate of a
  zero is 0x7FFFFFFF (`frest`, for either sign) or the table's entry with exponent 255
  (`frsqest`); a reciprocal below the format is 0.
- **Addresses and the pc are taken modulo the local store** by `AND` with a constant, so no
  access faults or crosses a page.
- **A channel instruction is a helper, an `EXIT` and a `WAIT`** (`spu_chan.c`). The helper does
  an `rdch` or a `wrch` whole, registers included, or finds the channel's count 0 and only
  notes the channel; a guarded `EXIT` goes on behind the instruction, and the `WAIT` that
  follows names the instruction itself. `irq_wakeup` then asks the count, so a change of it
  wakes the hart at the first point at which the run loop looks, the same in every run, and
  the instruction is lifted and counted as any other each time it is attempted. Where the
  channel map (CBEA Table 9-2) says that a channel never blocks, the block goes on; where it
  says that the channel goes the other way, the instruction is a `TRAP`. `rchcnt` is the
  helper alone.
- **Stopping is waiting.** `stop` is a `SYSWR` and a `WAIT`; `irq_wakeup` says no until the hart
  is started again. Halts and invalid instructions are `TRAP`s first.
- **The interrupt's condition is a count**, that of channel 0. `irq_take` looks at it and at the
  enable bit, `bisled` reads it with a `SYSRD`, and every change that can set it requests an
  exit. Interrupted while it waits for a channel, the hart keeps that instruction's address.
- **Single-step mode is a `code_key`**: its blocks are one instruction that begins with a
  `SYSWR`, after which `irq_take` stops the hart.

## 11. Opcode numbering and extension profiles

Opcode numbers are the order of the one table in `ir.h` (`UAM_OPCODES`); they appear in no
file format. New opcodes go at its end, so existing ones keep their numbers. A *profile* is a
set of opcodes beyond the base set, named by a bit, not by a range of numbers: its ops carry
the property `UAM_P_PROF_<name>` in `uam_opinfo_table`, an ISA module declares the profiles
its lifter may emit (`uam_isa.profiles`), and a pass the ones it knows (`uam_pass.profiles`).

| Profile | Bit | Opcodes | State |
|---|---|---|---|
| **Base** | | `IMARK` to `COST` (§5) | every ISA, every backend |
| **F**: scalar binary32 and binary64 floating point (§7.8) | `UAM_PROFILE_F`, ops `UAM_P_PROF_F` | `FADD` to `FENV`, appended after `COST` | declared by x86-64 (SSE), MIPS32 (CP1), PowerPC and Xtensa; the interpreter and both JITs run every op, the x86-64 JIT some as host instructions |
| **V**: integer lanes in 128-bit slots of the register file (§7.9) | `UAM_PROFILE_V`, op `UAM_P_PROF_V` | `VOP`, after `FENV` | declared by PowerPC with the vector facility (`uam_isa_ppc32v`, `uam_isa_ppc64`); the interpreter calls `vop.c`, and both JITs where they have no host instructions for the operation: the x86-64 one has them for nearly all, the AArch64 one for all |

The verifier rejects an opcode at or above `UAM_OP__COUNT`, and an op of a profile the
block's ISA did not declare. Sealing refuses a hart whose ISA declares a profile that a pass
placed on it does not know (a `fit:` line naming the hart and the pass), and placing such a
pass on a sealed world's hart is refused the same way. The interpreter knows every profile,
and both JIT emitters every F op and `VOP`; a JIT emitter that lacks an op declines the block, which
the interpreter then runs.

---

## 12. Text form

The canonical printed form is used for traces, tests and documentation. One op per line, with
attributes after the mnemonic, then the width, and auxiliary fields in braces (an `AMO`'s sub-op
is a dotted suffix). There is no parser: the form is output only.

```
imark   0x80000010 {len=4}
         t0:32  = get.32  {a0}
         t1:32  = add.32 t0, 0x10
         t2:32  = ld.le.32 t1
                  put.32 t2 {a1}
         t3:1   = eq.32 t2, 0
  [t3]            exit.32 0x80000100 {jump}
                  exit.32 0x80000014 {jump}
```

The guard, if any, comes first in its own column, then the result, then the op.

Each block starts with a `block 0x...: N guest insns, N ops, N temps` line. An `imark` shows
`,cont` or `,break`, and `,cost=N` where it carries a static cost; an access with an offset
ends with `{at=N}`. Further access attributes print as `.x`, `.al`, `.acq`, `.rel` (`.sc` for both), `.unpriv` and `.phys`. An absent operand that a later one follows prints as `_`. The instrumentation ops print like the rest (`cov.32 A, B`, `cmplog.W a, b`, `frame.W a, b, c {call|ret|eret}`), but not their flags or a `CMPLOG`'s site: a split or eret `COV` looks like a counting one. An F op prints its operands up to the last present one and its aux bits by name (`t3:32  = fadd.64 t1, t2, t0 {rf32,report}`, `fma.64 t1, t2, t3 {neg=2}`, `ffromi.32 t1, _, t0 {i64,scale=-3}`). A `VOP` prints its operation and its slots by their offsets, and an immediate that is not 0 (`t0:32  = vop.8 msum v[16] = v[32], v[48], v[64] {imm=5}`).
Immediates below 10 are decimal and the rest hex. A register offset prints by name when the
ISA's table has one of that width (`{reg+N}` otherwise), and a system register as `{sys 0xN}`.

---

## 13. Worked examples: RISC-V (RV32IMAC)

`pc` is the instruction's address. `#imm` is the decoded immediate. `{rs1}`, `{rd}` and `{csr}`
stand for the operand's name, and the listings leave out the `.W` width suffix a trace prints
on every op (`get.32`, `ld.le.8`), except where it matters.

**`add rd, rs1, rs2`**
```
t0:32 = get {rs1};  t1:32 = get {rs2}
t2:32 = add t0, t1
        put t2 {rd}
```

**`lb rd, #imm(rs1)`** — the load comes before the `PUT` (commit rule).
```
t0:32 = get {rs1}
t1:32 = add t0, #imm
t2:8  = ld.le t1
t3:32 = sext.32 t2
        put t3 {rd}
```

**`sll rd, rs1, rs2`** — RISC-V masks the shift amount explicitly.
```
t2:32 = and t1, 31
t3:32 = shl t0, t2
```

**`div rd, rs1, rs2`** — a single `sdiv`, since the IR's edge cases match RISC-V.

**`beq rs1, rs2, #off`** — ends the block.
```
t2:1 = eq t0, t1
[t2]   exit pc+#off {jump}
       exit pc+4    {jump}
```

**`jalr rd, #imm(rs1)`** — the target is computed before `rd` is written, so `rd == rs1` works.
```
t0:32 = get {rs1}
t1:32 = add t0, #imm
t2:32 = and t1, 0xFFFFFFFE
        put pc+4 {rd}
        exit t2 {ret if rd==x0 && rs1 is ra or t0, call if rd is ra or t0, else jump}
```

**`lr.w.aq rd, (rs1)` / `sc.w rd, rs2, (rs1)`**
```
t1:32 = ld.le.x.al.acq.32 t0    ;  put t1 {rd}
t2:1  = st.le.x.al.32 t0, t1    ;  t3:32 = zext.32 t2
t4:32 = xor t3, 1               ;  put t4 {rd}      # RISC-V: 0 = success
```

**`amoadd.w rd, rs2, (rs1)`** — `t2:32 = amo.le.al.add.32 t0, t1` then `put t2 {rd}`.

**`csrrw rd, csr, rs1`** — ends the block, because a CSR write can change interrupt enables or privilege.
```
t0:32 = get {rs1}
t1:32 = sysrd {sys csr}        # omitted when rd == x0 (no read side effects)
        syswr t0 {sys csr}
        put t1 {rd}
        exit pc+4 {jump}
```

**`ecall`** — `trap RV_EXC_ECALL_U, 0 {exception}`. The ISA module adds the privilege level to
get the cause; the modelled hart is M-mode only, so that is 11.

**`wfi`** — `wait pc+4`.

**`fence.i`** — `fence {insn}` then `exit pc+4`.

**`mret`** — a mode switch with many coupled CSR effects, so it is a helper:
```
t0:32 = helper {rv_mret}       # effect: READS_STATE|WRITES_STATE|MAY_FAULT; restores MIE/MPP, returns mepc
        exit t0 {exc_return}
```

**Compressed instructions** lift to exactly the same IR as their 32-bit expansions, with `{len=2}`.

---

## Appendix A. Reference C encoding (informative)

The in-memory representation is a fixed-size record. This encoding is not normative: backends
see only the semantics above.

```c
typedef uint32_t uam_ref;              /* UAM_REF_NONE, temp index, or UAM_IMM_BIT|pool index */
#define UAM_REF_NONE  0xFFFFFFFFu
#define UAM_IMM_BIT   0x80000000u

typedef struct {
    uint8_t  op;                       /* uam_opcode */
    uint8_t  width;                    /* 1, 8, 16, 32, 64 */
    uint16_t flags;                    /* memory attributes / modifiers */
    uint32_t aux;                      /* reg offset, sysreg id, helper id, subop, kind, len */
    uam_ref  guard, dst, a, b, c;
} uam_insn;                            /* 28 bytes */

typedef struct {
    uint64_t  guest_pc;
    uint8_t   addr_width;              /* guest address width (32 or 64) */
    uint32_t  n_insn, n_temp, n_imm;
    uint32_t  n_guest;                 /* guest instructions (IMARKs) */
    uam_insn *insn;
    uint8_t  *temp_width;              /* per-temporary width */
    uint64_t *imm;                     /* immediate pool */
    uint32_t  n_pages;                 /* code pages covered, at most 2 */
    uint64_t  page[2], page_gen[2];    /* for invalidation */
    void     *backend;                 /* owned by an execution backend (compiled code) */
    void    (*backend_free)(void *backend);
} uam_block;
```
