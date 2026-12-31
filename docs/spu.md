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
| 9, 12, 16 to 27 | the memory flow controller | a device at the port end `mfc`: `uam/dev/spu_mfc.h`, below |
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

There is no memory flow controller on it. There is no SPU compiler among ember's tools.
`tests/firmware-spu/spuasm.c` is a small assembler for its own tests, `selftest.s` beside it an
example of nearly everything.

## The memory flow controller

`uam_spu_mfc_create` (`uam/dev/spu_mfc.h`) makes the DMA engine of one SPU, a device between
its local store and a second space, main storage. Main storage is an ordinary space of the
machine: a main processor can execute in it. The SPUs, their controllers and that processor
are harts and devices of one machine, not machines of a world, since they share memory.

```c
uam_space *memory = uam_space_new(m, "memory");
uam_space_map_ram(memory, "ram", 0, 0x100000);
uam_spu_mfc_config c = { .local = ls, .main = memory, .local_size = 0x40000 };
uam_spu_mfc_create(m, "mfc0", &c);
uam_port_join_named(m, "hart0:mfc", "mfc0:mfc");
uam_port_join_named(m, "mfc0:events", "hart0:events");
```

It has every command of the CBEA's chapter 7 and the channels of 9.1 to 9.4 and 9.10. A
command completes inside the `wrch` that gives it, or with `.delay` that many ticks later, at
one tick, in the order given where the CBEA lets it. `getllar`, `putllc` and `putlluc` always
complete inside the `wrch`: other harts run before it or after it, which makes them atomic.
`tests/boards/spu_mfc_test.c` is a board with it, `tests/firmware-spu/mfctest.s`, `mfcsmp.s`
and `maptest.s` its programs.

**Translation.** An effective address is an address of main storage unless the port end `map`
is joined. Then the controller asks whoever offers `dma-map` (`uam/dma_map.h`: a board's device,
in one function) where each piece of a command lies, when it is done and before a byte of it
moves; a mapping changed before then counts. A 128-byte line lies in one page. A miss is an
error as below, `UAM_SPU_MFC_NO_TRANSLATION`, with the address, whether it was a write and the
answerer's code in `uam_spu_mfc_fault_of`: nothing of that piece has moved, a list keeps its
place, and `uam_spu_mfc_restart` goes on once the map is mended. `spu-mfc-test -o map=1` is an
example: a table of pages (`tests/boards/iomap.c`) that `maptest.s` mends from its interrupt. Where the
table is a main processor's own, that hart offers its translation (`uam_hart_offer_dma_map`). The port, both
sides of it, is in [`dma-map.md`](dma-map.md).

**Errors.** A command that Table 7-6 refuses stops both queues, and calls the port end
`error`; `uam_spu_mfc_fault_of` has the command, `uam_spu_mfc_restart` tries it again or drops
it. With nobody at `error` a warning is logged and the SPU waits for its tag for ever, which
ends a run as a deadlock (exit 125).

**Reservations.** A `getllar` reservation is lost when a hart stores to the line or another
device's DMA writes it, and raises the event. With `map` joined it is of the line where it lies
in main storage: a store there through any address loses it, and a `putllc` whose address lies
elsewhere by then fails. A main processor's load-reserved is broken by a
put (`uam_space_break_reservations`, `uam/space.h`, which any device that writes memory from a
timer may call).

**The problem-state registers** (CBEA 8) are the board's, one device a main processor's space
maps. They need nothing but calls:

| register | from |
|---|---|
| `MFC_LSA` to `MFC_Cmd` | kept by the board's device, with the sequence rule of 8.2 |
| `MFC_CMDStatus` | a read calls `uam_spu_mfc_proxy` with them: 0 when it says true, 2 when the queue is full. Not from the device's `peek`, which has no effects |
| `MFC_QStatus` | `uam_spu_mfc_proxy_free`, and bit 0 where that is the queue's whole depth |
| `Prxy_QueryMask`, `Prxy_QueryType` | kept by the board's device |
| `Prxy_TagStatus` | `~uam_spu_mfc_proxy_tags(mfc) & mask` |
| the tag-group interrupt | asked anew at each notice of the port end `proxy`, and when the type is written |
| the start modifier (`puts`, `gets`) | the port end `start`: `uam_spu_run` |
| `SPU_RunCntl`, `SPU_NPC`, `SPU_Status`, mailboxes, signals | `uam_spu_run`, `uam_spu_request_stop`, ... (`uam/isa/spu.h`) |

An SPU reaches another's mailboxes and signals with a transfer of 4 bytes to such a device
(`sndsig`, or a put). A proxy command may be given from inside a transfer. Local stores appear
in main storage with `uam_space_map_shared`.

## A main processor and its SPUs

`tests/boards/ppc64_spu_test.c` (`ppc64-spu-test`, of ember's tests) is a machine of 64-bit
PowerPC harts and up to eight SPUs, with all of the table above in one device, and
`tests/firmware-ppc64-spu/joined.c` a program for it: SPUs loaded by proxy commands or through
the mapping, parallel work, mailboxes and signals, one line counted in by both kinds of
processor, every interrupt, stop, restart and single steps. What to know for such a board:

- **One machine.** The harts share memory, so they belong to one machine, and the threaded runner
  gives a machine one host thread: `uam-run --threads` refuses a board of one machine. It runs
  two such machines on two threads.
- **Atomic updates** work between `getllar`/`putllc` and a main processor's reservation at the
  addresses of main storage. A local store's mapping there is no place for them: the CBEA has
  software map it caching-inhibited and not coherent with the SPU's own accesses (3.2.1.1), and
  leaves the atomic commands undefined on such storage (7.8). A main processor's reservation
  ends with its turn, so `--quantum 1` lets none succeed, here as on `ppc64-ref`.
- **Names.** pcs of different harts are in different programs: give `--break`, `--log-pc`,
  `--fuzz-begin`, `--fuzz-crash-pc` and `--cov-range` their `hart=`. A fuzz verdict names the hart
  that crashed (`crash-fault pc=0xf0 ... hart=spu0 (spu)`). Block coverage keeps the pcs of the two
  ISAs apart; SPUs that run programs of their own are kept apart by `--cov-by hart`
  ([`fuzzing.md`](fuzzing.md), "Whose pcs are one code").
- **gdb** gets a stub per architecture, at PORT and PORT+1; the machine runs while both clients
  let it.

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
| the MFC's queues | 16 commands of the SPU's, 8 proxy ones; a board can choose others, up to 64 |
| when a command is checked | at its completion, an element of a list when it is reached |
| a refused command | both queues stand still until the board acts; both still take commands |
| the parameter channels after a command | all zeros (they "do not persist"), the size and the tag too |
| MFC tag status, condition 1 with an empty mask | never met; condition 2 is, at once, with 0. Condition 3 is an invalid channel |
| a tag status asked for while the last one is unread | takes its place; an immediate one raises no event then |
| the atomic commands' addresses | their low 7 bits do not count |
| a `getllar` while another line is reserved | takes the reservation over, without an event |
| the MFC's own transfer to the line it has reserved | does not lose the reservation |
| `putllc` | gives the reservation up, successful or not, without an event |
| `sdcrz` of a size 0 | nothing; the other storage control commands check neither size nor address |
| `mfceieio`, `mfcsync` | an order within their tag, as a barrier: what has completed is visible to everything |
| multisource synchronization (channel 9) | complete at once, with its event: no transfer is ever half done |
| instruction timing | none: a tick each, or a cycle each on a cycle clock |

## Not modelled

The CBEA's own translation for the MFC, segments and page tables (what it has is a port end that
asks, above), the registers of CBEA 8 and of its privileged chapters, transfers that overtake each other or take
time by their size, class identifiers, isolation (CBEA 11), instruction timing and the
pipelines, hints for branches and `sync` as more than no operation (the hart is in order and
coherent with itself).
