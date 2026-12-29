# The SPU

`uam_isa_spu` is the Synergistic Processor Unit of the Cell Broadband Engine Architecture: 128
registers of 128 bits, every instruction a SIMD one, big-endian, no address translation, no
privilege levels. It is written from two public documents, and "ISA" and "CBEA" below are
those:

- *Synergistic Processor Unit Instruction Set Architecture*, Version 1.2;
- *Cell Broadband Engine Architecture*, Version 1.02 (the channels, run control, and what other
  processors see).

*SPU Application Binary Interface Specification*, Version 1.9 ("the ABI") says how a program
starts and what its ELF file is.

`include/uam/isa/spu.h` is the reference of the interface. This is the guide: what a board
does with an SPU, what the documents leave open and how it is here, and what is not there.
The lifter's conventions are in [`uam-isa.md`](uam-isa.md) 10m.

## An SPU in a machine

An SPU runs from, loads from and stores to its *local store* alone. The board maps it as RAM at
0 of the hart's address space, which holds nothing else:

```c
uam_spu_config model = uam_spu_base;          /* 256 KiB, runs from reset */
model.start_stopped = true;                   /* or waits for uam_spu_run */
uam_spu_configure(hart, &model);
uam_space *ls = uam_space_new(m, "spu0.ls");  /* a space of its own beside other harts */
uam_hart_set_space(hart, ls);
uam_space_map_ram(ls, "ls0", 0, model.ls_size);
```

An address is taken modulo the size, so nothing an SPU does can fault. Everything it does to
the world goes through *channels*:

| channels | what | whose |
|---|---|---|
| 0, 1, 2, 11 | events: status, mask, acknowledge | the hart's |
| 3, 4 | signal notification 1 and 2 | the hart's; `uam_spu_signal` writes them |
| 7, 8 | the decrementer | the hart's |
| 13, 14, 15 | machine status, SRR0 | the hart's |
| 28, 29, 30 | mailboxes: outbound, inbound, outbound interrupt | the hart's; `uam_spu_inbox_put`, `uam_spu_outbox_get`, `uam_spu_outbox_intr_get` |
| 9, 12, 16 to 27 | the memory flow controller | a device at the port end `mfc` |
| 5, 6, 10, 31 to 127 | reserved | a device at the port end `channel` |

A channel whose device is not there does not exist: `rchcnt` gives 0, and `rdch` and `wrch`
stop the hart. A device behind the last two rows offers a port of type `spu-channel`
(`uam/isa/spu_port.h`) and tells the hart of events through the port `events`.

The port ends `inbox-read`, `outbox-written`, `outbox-intr-written` and `stopped` call the
board when the SPU does these things. `boards/spu_ref.c` uses all four.

**Running and stopping.** `stop`, a halt instruction whose condition holds, an invalid
instruction and `uam_spu_request_stop` stop the hart; `uam_spu_run` starts it again at an
address. `uam_spu_status` has the CBEA's status bits and the stop's 14-bit type. A machine
whose every hart is stopped, with no timer armed, ends its run as a deadlock (exit 125 of
`uam-run`), so a board gives the last stop a meaning.

**Programs.** `uam_load_image` and `uam_machine_add_image` take the ABI's ELF files (32-bit,
big-endian, machine 23) and raw images. With `abi_start` in the model a reset leaves the
stack pointer and the available stack in r1; `args` go to r3 and r4.

## `spu-ref`

`uam-run -b spu-ref prog.elf` runs a program on one SPU, `-o cpus=N` on up to eight, with
`--image spu=PATH` for the others. `boards/spu_ref.c` has the details.

- Outbound mailbox: the console's output, a byte a word. Inbound mailbox of the first SPU: the
  console's input and the board input `uart0`.
- Outbound interrupt mailbox: signal 1 of the next SPU.
- `stop 0` on every SPU ends the run with exit status 0; `stop N` ends it with N (1 from 124
  on); a halt gives 120, an invalid instruction 121, an invalid channel 122.
- `-o dfcmp=1` adds the optional double-precision compares, `-o clock=unit` a cycle clock.

There is no SPU compiler among ember's tools. `tests/firmware-spu/spuasm.c` is a small
assembler for its own tests, `selftest.s` beside it an example of nearly everything.

## Tools

- **gdb** knows no SPU. The stub serves a description of `r0` to `r127` (128 bits), `pc`, `srr0`,
  `fpscr`, and `s0` to `s127`, the preferred words; a gdb without the architecture refuses to use
  it, a client that speaks the protocol can. Channels are not in it. The **monitor** has
  everything (`regs`, `reg s3`, `cpustate`, `break add`, `step`).
- `--dump-state` prints the registers, the events, the mailboxes' counts, the signals and the
  decrementer.
- `--trace sysreg` names a channel access by the channel's number (`write 0x1c` is
  the outbound mailbox).
- `--trace exc` shows halts (cause 2), invalid instructions (1) and channels (3) as traps.
- Fuzzing: [`fuzzing.md`](fuzzing.md), "The SPU".

## What the documents leave open, and how it is here

| what | here |
|---|---|
| estimates of `frest`, `frsqest` | tables of ember's own: the documents give the format, `fi`'s formula and the accuracy after one step of Newton-Raphson, and these meet them for every operand. They are no processor's: **a program that depends on an estimate's exact bits gets others** |
| the estimate of a zero, of a number from 2^126 up | 0x7FFFFFFF (`frest`) or the table's entry with exponent 255 (`frsqest`); +0 |
| a denormal operand in double precision | read as a zero of its sign, with DENORM set; a denormal result is delivered |
| a NaN result in double precision | the default quiet NaN, never an operand's, with the NaN flag |
| double-precision compares of denormals | as the numbers they are, no flag |
| the optional compares and `dftsv` | in models with `UAM_SPU_OPT_DFCMP`; invalid otherwise |
| `mfspr`, `mtspr` | no special-purpose registers: 0, and nothing |
| mailbox depths | 4 in, 1 and 1 out; a model can have up to 16 |
| a write to a full inbound mailbox | refused (`uam_spu_inbox_put` says so), nothing overwritten |
| the decrementer's rate | one count a tick of the hart's clock, `dec_div` divides it |
| a channel that waits | the instruction is attempted again whenever the count may have changed, and each attempt counts as an instruction |
| instruction timing | none: a tick each, or a cycle each on a cycle clock |

## Not modelled

Isolation (CBEA 11), instruction timing and the pipelines, hints for branches and `sync` as more
than no operation (the hart is in order and coherent with itself).
