# Bus timing: device accesses at their cycle, wait states and DMA steals

ember's own guide is `docs/clock.md` "Bus timing" (in the ember repository): what the brick
does, its rules, its costs and its known limits. This page is the board developer's part:
when a board needs it, how to place it, how to write a device that stalls or takes the bus,
and a worked example that `skills/tests/run-tests.sh` (step 8) builds and runs.

## When a board needs it

On a cycle clock (`board-skeleton.md` "Time") every instruction costs its cycles, but a
device access is made at the end of its instruction. That is right for most firmware. Place
bus timing when the firmware depends on what a device sees *inside* an instruction:

- a loop counted in cycles against a timer, where the read that must see the timer expire
  is a cycle or two before the instruction's end;
- a read-modify-write on a device register (a 6502 `INC $D000`, a Z80 `RLC (HL)` on a
  device), whose read and writes the device must see at their own cycles, or a dummy access
  the device counts (an NMOS 6502's write-back, its read of the wrong page when indexing);
- a DMA or a display fetch that halts the processor while it holds the bus;
- wait states the firmware's timing counts;
- interrupt latency to the cycle (a line raised in an instruction's last cycle taken an
  instruction later).

What it needs: the 6502 (any model) or the Z80 (the only ISAs with schedules), a cycle
clock with the model's costs (not `uam_hart_set_unit_cost`), and one processor in the
machine. Sealing refuses anything else, naming the hart. If you are not sure, run without
it first: a board that places it changes only where the firmware looks inside an
instruction.

## Placing it

In the board's `build`, before sealing, after the processor's cycle clock:

```c
#include "uam/clock.h"
#include "uam/hart.h"

uam_clock *osc = uam_machine_clock(m);
uam_clock_set_hz(osc, OSC_HZ);                                  /* RECON: the crystal */
uam_clock *hc = uam_cycle_clock(m, "hart0.clock", osc, 1, 1);   /* 6502, Z80: DIV 1 */
if (!hc || (st = uam_hart_set_clock(h, hc)) != UAM_OK)
    return hc ? st : UAM_ERR_INVALID;
if ((st = uam_hart_set_bus_timing(h, true)) != UAM_OK)          /* each access at its cycle */
    return st;
```

Offer it as a board option while you find out whether the firmware needs it (`-o bus=1` in
the test board of step 8). The refusal, if the clock is wrong:

```
[error] fit: main/hart0 (m6502): it is bus-timed (uam_hart_set_bus_timing), and counts on the instruction clock: bus timing is of a cycle clock (uam_hart_set_clock)
```

Nothing changes in the devices: `uam_device_now` in an access op is the access's own cycle,
timers due inside an instruction fire before a device access that follows them, and a
line a device raises in an instruction's last cycle or two waits an instruction, as the
processor samples it. `--trace mmio` ends each line of a bus-timed hart's access with
` cycle=N`, the hart's cycle the access was made at (before any stall the device adds:
`uam_device_now` in the op is the same number on a device on the hart's clock); a hart
without bus timing prints no cycle.

## A device that stalls (wait states)

Inside its `read` or `write` op a device adds wait states to the processor that accesses it
with `uam_device_stall(dev, cycles)`. With bus timing they move the rest of the instruction;
without it they lengthen the instruction. **Declare the most one access adds**, at create,
so that a time limit (`--max-time`, a fuzz input's time budget, a world's grant) is never
passed:

```c
uam_device_max_stall(dev, wait_states);   /* device.h, before sealing; 0 withdraws it */
```

A stall is per call of the device's `read` or `write`: an access the bus serves in several
calls (in the device's register units, `impl_min`/`impl_max`, a partial unit written
without `write_masked` read first, or a byte at a time across regions) can stall in each.
ember adds the machine's declarations for every access of every instruction, and each
declaring device's again for every further call an access of that width can make into it,
when it decides whether an instruction fits before a limit, so declare the least true
bound: a large one makes runs stop earlier at a limit (never later), which costs nothing
else. A table walk's write (`UAM_ACC_WALK` in `uam_device_access(dev)->attrs`) stalls
nothing; arm no steal from one. A board's own accesses (`uam_space_read`/`_write`, a reset
hook's included) are a tool's: they stall no processor.

## A device that takes the bus (a steal)

A DMA that halts the processor takes cycles from it: `uam_hart_steal(h, when, cycles)`
(`hart.h`), `cycles` of the hart's clock from root tick `when` on. A device file may not
include `uam/hart.h` (`organization.md`, the layering rule `check-layering.sh` enforces), so
the device takes a hook and the board, which knows the hart, passes the steal on:

```c
/* device (soc_dma.h): */
typedef void (*soc_dma_steal_fn)(void *ctx, uint64_t when, uint64_t cycles);
/* board: */
static void dma_steal(void *ctx, uint64_t when, uint64_t cycles) { uam_hart_steal(ctx, when, cycles); }
uam_device *dma = soc_dma_create(m, "dma", uam_machine_space(m), 1, dma_steal, h);
```

Keep such a device on its machine's root clock (do not `uam_device_set_clock` it), so that
`uam_device_now` is in root ticks as `when` is. A steal armed from an access or from a timer
callback that runs at an access is part of what one access adds: declare it with the wait
states (`uam_device_max_stall(dev, wait_states + longest_steal)`). From a timer's callback,
name the time the timer was due, which the device keeps (in a callback `uam_device_now` is
the time it runs at). At most 8 steals pend on a hart. The processor halts on the kinds of
cycle its model halts on (the NMOS 6502 on reads, not writes; the Z80 on any); a hart without
bus timing takes the steal at its next instruction boundary. The cycles not yet taken are the
hart's state (the snapshot record `bus/hart0`), not the device's.

## The worked example

`examples/soc_dma.c`: a block-copy engine behind a slow peripheral bus. SRC (two bytes),
DST (two), LEN (1 to 16), CTRL (a write of bit 0 starts), STATUS (bit 0 busy). Every
register access costs one wait state; a transfer copies LEN bytes at once and holds the bus
two cycles a byte from the cycle after the CTRL write. Its board is
`skills/tests/fixture/bus/m6502_test_board.c` (in the ember repository): an NMOS 6502 on a
cycle clock at 1 MHz, RAM below 0x7F00, the engine at 0x7F00, ROM at 0x8000; `-o bus=1`
places bus timing, `-o ws=N` sets the wait states, `-o clock=insn` keeps the instruction
clock. The program (in ROM at 0x8000; the 8 bytes to copy at 0x8100):

```
        LDA #$00 / STA $7F00      ; SRC = $8100      (each pair: 2 + 4 cycles + the wait state)
        LDA #$81 / STA $7F01
        LDA #$00 / STA $7F02      ; DST = $0200
        LDA #$02 / STA $7F03
        LDA #$08 / STA $7F04      ; LEN = 8
        LDA #$01 / STA $7F05      ; go: the bus is the engine's for 16 cycles
poll:   LDA $7F06                 ; STATUS
        AND #$01
        BNE poll
        .byte $02                 ; JAM: the run ends (exit 125)
```

```sh
IMAGE=dma.bin ./run.sh -o bus=1 -t mmio --dump-mem 0x200+8     # stats: hart 0 cycles=69
```

Worked by hand, with one wait state: six pairs of 2 + 5 cycles are 42; the CTRL write, at
cycle 3 of its `STA` (cycle 40), steals 16 cycles from cycle 41, inside the write's wait
state, so the steal lands after it, at the instruction's end (42), and the next instruction
starts at 58; the `LDA` of STATUS reads at its cycle 3 (cycle 61), past the transfer's end
at 57, so STATUS reads 0 once; `AND`, `BNE` not taken and the JAM add 6: 69 cycles, the
eight bytes at 0x0200. Without bus timing it is 69 too: the stall lengthens the `STA` to the
cycle the steal starts at, which the boundary takes.

With no wait state (`-o ws=0`) the difference shows. With the brick (62 cycles) the steal
starts at the `STA`'s end, the processor is halted and the first STATUS read sees the copy
done. Without it (71 cycles) the CTRL write is made at the `STA`'s end, the steal starts a
cycle later, after that boundary, so the next instruction runs first and reads STATUS busy
(0x01) at the cycle the processor would have been halted; the loop goes round once more. A
firmware that counts its polls, or that fails on a busy it never expects, needs the brick.

The skills tests also check, on the same board: the JIT gives the same 69; a snapshot taken
after the CTRL write without the brick (`-n 12`) holds the steal not yet taken (`bus/hart0`)
and, restored on the JIT, ends as the whole run (71); `--max-ticks 80` stops at cycle 58,
never past 80 (the declared 33 cycles an access make every instruction stop early), and a
run from that snapshot ends at 69; `-o clock=insn` with `-o bus=1` is refused as above.

## Snapshots, fuzzing, replay

All of it stays exact with the brick: a snapshot is taken between instructions, and what a
hart holds (an interrupt held by the sample point, a steal not yet taken) is its record
`bus/HART`. `--fuzz-replay` and campaigns take a bus-timed hart (`ember-fuzz`); a recording
replays the same, an entry due inside an instruction entering at the device access. The
monitor's and gdb's step is an instruction. Two things a fuzz run notices: the declared
stalls make a time budget stop instructions earlier (an interrupt whose entry would not
fit is held at the boundary, pending, and taken by the next run; an instruction that may
raise an exception waits until its exception's entry fits too), and while a steal is
pending the hart runs on the interpreter, not the JIT.

## Known limits

`docs/clock.md` "Known limits": the 6502's stack read in the cycle S moves is not made and a
taken branch in its page does not delay an interrupt; a Z80 steal lands at its own T-state,
not at the end of the machine cycle, and the interrupt acknowledge's T-states are not
modelled. A board whose firmware depends on one of these says so in its journal.
