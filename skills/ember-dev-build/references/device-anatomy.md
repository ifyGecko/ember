# Ember device anatomy (one component = one file)

Patterns, so iterations are spent on *semantics* rather than boilerplate. Every model named
here exists as a complete file under `examples/` (next to this page), and all of them are
compiled and run against ember by `skills/tests/run-tests.sh` (in the ember repository):

| example | shows |
|---|---|
| `soc_uart.c/.h` | a register table (`uam/regs.h`) with callbacks where an access does more than store: an RX FIFO pop with its side-effect-free `peek`, a TX write, read-only status, write-1-to-clear bits, a level IRQ after every access, logged unmodelled offsets; its own `save`/`restore` for the FIFO |
| `soc_timer.c/.h` | a table over a counter derived from virtual time (a computed register), a one-shot `uam_timer` for compare-match armed by a write callback; its own `save` for the time base and the armed timer |
| `soc_intc.c/.h` | an interrupt controller: published input ends into one sink function + one output end; a write-1-to-clear status; the library's generated `save` with a hidden field (the input levels) |
| `soc_reset.c/.h` | a reset/clock block in a table: lock bits never stored, self-clearing bits (`sc`), a non-zero reset value, a chip-reset line raised by a write callback; generated `save` |
| `reg_stride.c/.h` | putting a byte-register device for a word-spaced SoC bus behind an adapter (the stock 16550 has this built in, below); a device reaching another device of its machine |
| `nor_flash.c/.h` | flash as a ROMD region: XIP reads from the array, commands to the device; the array is memory, so snapshots cover it |
| `soc_dma.c/.h` | a DMA engine behind wait states: `uam_device_stall` in its own access ops around the table's, `uam_device_max_stall` declared at create, a steal of the processor's cycles through a hook the board gives (`bus-timing.md`, whose worked example runs it on a 6502) |
| `soc_i2c.c/.h`, `i2c_mem.c/.h` | an I2C controller (a command a byte, a timer for its length, NAK) and a memory on its bus (`slots-buses-media.md`, for these and the next four) |
| `soc_spi.c/.h`, `spi_mem.c/.h` | an SPI controller with chip-select outputs and a memory read by commands |
| `slot_card.c/.h` | a card for a slot: the `detach` op, a periodic timer, an interrupt |
| `soc_disk.c/.h` | a disk controller on the media base: a drive whose medium changes, requests that take time, DMA |

Copy one into `emulation/`, rename, and change it to the semantics the firmware shows.
The PC examples (`examples/pc/`, `pc-platform.md`) follow the same shapes: `i801_smbus.c` and
`pch_spi.c` are register tables over their owner's state, a PCI BAR each.

**Get register semantics from the firmware's own driver, not from a datasheet guess.**
Decompile the functions that touch the page (the RECON MMIO table lists them, or
`get_xrefs_to` on the address). Write down exactly what each one reads, writes and polls,
then implement that. Put those driver addresses in the device file's header comment.

## Registers: a table (`uam/regs.h`), the normal way

Write a device's registers as a table, not as a `switch` in a read and a write function.
The table says where each register is, where its value lives and what a write does;
ember's register library then serves every access (byte lanes, wider and narrower
accesses, byte stores into a wider register), the reset, the snapshot record, a debugger's
reads, and the names tools print: `--trace mmio` shows `reg=STATUS`, the mmio summary names
every register, and the monitor's `dev NAME` lists each one with its value and fields.
`examples/soc_reset.c` is the shortest complete one; `examples/soc_uart.c` has every kind of
callback. Step by step:

1. **The struct.** Its first member is `uam_reg_device rd` (a table device is a device);
   then the values of the registers that hold one, as plain integers:
   ```c
   typedef struct soc_reset {
       uam_reg_device rd;        /* FIRST member */
       uam_signal reset;
       uint32_t   pll_cfg, clk_ctrl, rst_ctrl;
   } soc_reset;
   static soc_reset *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, soc_reset, rd); }
   ```
2. **One entry per register** (`uam_reg`): `name`, `off`, `width` (bytes the guest sees),
   where the value lives (`UAM_REG_AT(soc_reset, clk_ctrl)`; none for a constant or a
   computed register), `reset` (its value after a reset, 0 by default), and what a write
   does to the stored bits: `wmask` (bits a write stores; 0 = read-only), `w1c`/`w1s`
   (bits a written 1 clears or sets), `rc` (bits a read clears), `sc` (bits cleared right
   after the write: self-clearing). `count` and `stride` make an array (`FPR[0]..FPR[4]`);
   `fields` name bit fields for the listing. Use the hardware manual's register names.
3. **A callback only where an access does more than that.** `read` gives a computed value
   (mark it `UAM_REG_PURE` when reading changes nothing, so a debugger may call it too; one
   with a side effect, a FIFO pop, gives a `peek` as well); `write` runs after the library
   stored the value (`val` is what was written, `mask` the bytes the access wrote): start a
   timer, raise a line, run a command. One offset with a read register and a write
   register: two entries, `.flags = UAM_REG_RD` and `UAM_REG_WR`.
4. **The table** (`uam_reg_table`): the entries; `reset`, a hook that runs after the
   reset values are set (lower a line, cancel a timer); `after`, once after every guest
   access (update an interrupt line); `unlisted`, what offsets no entry covers do (read 0
   and ignore writes by default; `UAM_REGS_OTHER` sends them to `other_read`/`other_write`,
   to log them or keep them as plain storage).
5. **The ops** are the library's: `.read = uam_regs_read, .write = uam_regs_write,
   .write_masked = uam_regs_write_masked, .peek = uam_regs_peek, .regs = uam_regs_view`,
   and in the brick type `.reset = uam_regs_reset, .describe = uam_regs_describe`.
6. **Snapshots.** `.save = uam_regs_save, .restore = uam_regs_restore` saves every register
   with storage, in table order. State that is not a register (a hidden level, a line)
   goes in an explicit layout (`.save`/`.nsave` in the table: `examples/soc_intc.c`); a
   FIFO or an armed timer keeps the device's own `save`/`restore` (`examples/soc_uart.c`,
   `soc_timer.c`), and the table serves the rest.
7. **Create** with `uam_reg_device_new(m, name, sizeof(*s), &ops, &table)` instead of
   `uam_device_new`. It checks the table first; a mistake (two registers overlapping, a
   field wider than its register) is logged with the register's name and the function
   returns NULL. A register view that is part of another device (a PCI BAR inside its
   function's struct) is readied with `uam_reg_device_init(&s->bar, &ops, name, &table, s)`
   (storage counts from `s`; the owner resets and saves it, its destroy calls
   `uam_reg_device_fini`): `examples/pc/i801_smbus.c`.

**Registers spaced 2^n bytes apart** (a byte-register block on a word-spaced SoC bus): put
`uam_reg_device_set_slots(&s->rd, 2)` in the create function and number the registers by
slot (`.off = 5` is the sixth register, at byte 0x14). The library then does what the
`reg_stride` adapter does: each register is its slot's least significant byte lane, a
whole-slot access or a byte access to that lane reaches it, the slot's other bytes read 0
and drop writes. `reg_stride` stays for a hand-written device you do not want to touch.

**A register the guest hits in a tight loop** (a status polled per byte, an interrupt
acknowledge on every interrupt) may be served before the table: the device keeps its own
`read` (or `write`) op, handles that offset itself and hands every other access to the
library, so the table still names, lists and saves all of them:
```c
static uam_status uart_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    if (off == 5)                                   /* LSR, polled per byte */
        return lsr_read(&to_uart(d)->rd, &uart_regs[R_LSR], 0, val);
    return uam_regs_read(d, off, size, val);        /* the rest: the table */
}
```
Do this only for a register a profile shows hot, and keep the entry in the table (its
name, its listing). Ember's 16550 (`devices/uart16550.c`) is the pattern. A device whose
accesses are written by hand anyway can still name its registers for tools: a table with
`.flags = UAM_REGS_DESCRIBE` (names, offsets and fields only, no storage) given by its own
`regs` op; the library never serves an access from it.

**A PCI function's own configuration registers** (a chipset's PAM, SMRAM, PMBASE ...) are
named the same way, but through the function's `uam_pci_func_ops`, not a `regs` op: the PCI
bus keeps the values in `cfg[]` and serves every configuration access, and it already names
the standard header and the capabilities. `examples/pc/q35_mch.c` is the pattern
(`mch_names`). Step by step:

1. **One entry per register** at its configuration offset, as the datasheet names it:
   `{ .name = "SMRAM", .off = 0x9D, .width = 1, .fields = smram_fields, .nfields = 5 }`.
   Width 1, 2 or 4 (a configuration access is at most a dword): a 64-bit register is two
   entries, `PCIEXBAR` and `PCIEXBAR_HI`. `count`/`stride` make an array (`PAM[3]`).
   Nothing else: no storage, no `wmask` (the function's `wmask[]` and `w1c[]` stay the
   rule), no flags, no callbacks. An active-low field takes `_N` (`ERROR_N`).
2. **The table**: `{ .name = "q35-mch", .regs = mch_names, .nregs = UAM_ARRAY_LEN(mch_names),
   .flags = UAM_REGS_DESCRIBE }`.
3. **Hook it in**: `.names = &mch_names_table` in the function's `uam_pci_func_ops`.
4. **Register as before.** `uam_pci_register` checks the table and returns
   `UAM_ERR_INVALID` with the reason logged (`pci: registering mch: names table q35-mch,
   register 9 (PAM1): ...`) for a register that overlaps another of the table, crosses a
   dword boundary, or lies at 0x100 or above in a function without a PCI Express
   capability (extended space reaches 0xFFF only with one).
5. **See it**: `--trace mmio` prints `reg=CONFIG_DATA:00:00.0:SMRAM` for a configuration
   write through 0xCFC (`reg=00:00.0:SMRAM` through the ECAM window); the monitor's
   `dev pci` lists the register CONFIG_ADDRESS selects now. A byte no name covers shows
   as its offset (`+0x91`). Where your entry shares a byte with a header or capability
   register, your name wins and the bus's register is left out.

## The device contract (`uam/device.h`)

What the table fills in, and what a device written by hand (`reg_stride.c`, `nor_flash.c`)
writes itself. The shape every device has:

```c
typedef struct soc_uart {
    uam_device   dev;          /* FIRST member: the bus hands the ops &dev */
    uam_chardev *cd;           /* host side, given by the board */
    uam_signal   irq;          /* an output line; the board connects it */
    ...                        /* register state */
} soc_uart;

static const uam_device_ops soc_uart_ops = {
    .brick = {                    /* what every brick owes the machine (uam/brick.h) */
        .kind = UAM_KIND_DEVICE,
        .type = "soc-uart",
        .reset = uart_reset,      /* machine reset: back to power-on values */
        .destroy = uart_destroy,  /* cancel timers; detach from chardev/netdev; free its own
                                   * arrays - never the device: the machine frees that */
        .save = uart_save,        /* snapshots: write the state (uam/state.h) ... */
        .restore = uart_restore,  /* ... and read it back in the same order */
        /* .flags = UAM_BRICK_STATELESS   instead of save/restore, only if it holds no state */
        /* .describe: optional, its state as text lines, for the monitor's "dev NAME" (below) */
    },
    .endian = UAM_ACC_BE,         /* the registers' byte order (uam/access.h) */
    .impl_min = 4, .impl_max = 4, /* the access sizes the model implements */
    .read = uart_read,            /* (dev, off, size, *val): off is relative to the mapped base */
    .write = uart_write,
    .write_masked = uart_write_masked, /* byte stores into a wider register (see below) */
    /* .peek: optional side-effect-free read, so --dump-mem and gdb can read the region */
};

/* The base ops take the brick: uam_device_of(brick) is the device. */
static void uart_reset(uam_brick *brick, uam_reset_kind kind);
static void uart_save(uam_brick *brick, uam_state_writer *w);

/* uam_device_new(m, name, sizeof(soc_uart), &soc_uart_ops): allocated, named, placed in m */
/* Line end (uam/wire.h): output "irq", published at create. */
uam_device *soc_uart_create(uam_machine *m, const char *name, uam_chardev *cd);
```

The header exports only the create function, the names of its line and port ends (in a comment) and a
`SIZE` constant. (The example's `soc_uart_feed` is used by the ember-fuzz skill; ignore it
during bring-up.) Its create function takes the machine and the name first, allocates its
own arrays, then calls `uam_device_new`, which allocates the device (zeroed; `uam_device` is
its first member), copies the name and places it in the machine, so it is reset, saved and
destroyed with it (the last placed first): its `destroy`, if it has one, cancels its timers,
lets go of what it was given and frees what it allocated itself, then the machine frees the
device. A device with nothing of that kind has no `destroy`. The create function only
allocates and records its parameters: what needs the device's neighbours (its clock, the
console or network it was given) goes in its `seal` op, which sealing calls once every
mapping and line is in place, and its power-on state is set by its `reset` op (sealing
resets the machine; a create function never calls its own reset). It publishes the lines it drives and takes as named ends at create
(`uam_line_out(&dev->brick, "irq", &s->irq)` for an output signal, `uam_line_in`/`uam_line_ins`
for input sinks; `uam/wire.h`), and names them in its header. The board maps it
(`uam_space_map_device`) and wires its ends by name (`uam_wire_named`); both are recorded and
carried out at sealing. A device's name is unique in its machine and is `[a-z0-9_.-]+`:
`uam_device_new` refuses another (NULL, the clash logged), and the processors (`hart0` ..),
the address space (`bus`) and the clock (`clock`) hold names too. Once placed, a device stays:
a create function that fails after `uam_device_new` returns NULL and leaves it in the machine,
in a state its `destroy` copes with. Its snapshot record is `dev/` and its name. Read `examples/soc_uart.c` in full once:
every device follows that shape.

Write a device from what the firmware does to it, not from a guess: `--trace mmio
--trace-mmio-range BASE:BASE+SIZE` lists every access the guest makes to the window (order,
width, value, pc), first against the catch-all, then against your model to compare. Its
summary at the stop (also `-t mmio-summary` alone) is one line per register: reads and
writes, the value reads always (or last) returned, the last write, the first pc - which
registers to model at all, which are plain configuration storage, which are polled
(`diagnostics.md`, section 4). A device
that wants to say which code touched it (a first-access log) appends `uam_origin_format()`
(`uam/common.h`: " pc=0x... icount=N"); it never asks for the processor itself.

**Give it a `describe`.** A table device has one: `uam_regs_describe` lists its registers.
A device written by hand gives its own: `describe(brick, line, ctx)` calls `line(ctx, text)` once per line
of text saying what state the model is in (registers by name, FIFO fill, what is pending,
the mode it is in); it must change nothing. The monitor's `dev NAME` prints it
(`monitor.md`), so on a live run "what does the model think?" is one command instead of a
print and a rebuild. Ember's 16550 (`devices/uart16550.c`, `uart_describe`) is the pattern.
(It needs an ember pin with ABI 34 or later.)

`uam/device.h` includes `uam/access.h` (`UAM_ACC_BE`, `uam_device_access`).

### Byte order and access width are the bus's job
- `endian` is the register byte order. The bus converts, so `read`/`write` see register
  *values*. A big-endian CPU on a big-endian device gets the value; a byte load at offset 0
  gets its most significant byte. A mapping can override it per board
  (`uam_map_attrs.endian`), for a device that sits on a bus of the other byte order.
- `impl_min`/`impl_max` are the sizes the model implements (0 = any). A narrower read is
  served from the containing `impl_min` register; a wider access is split.
- A narrower **write** goes to `write_masked(dev, off, size, val, mask)` (the containing
  register, `mask` = 0xFF per enabled byte) if the device has one; otherwise the bus does
  read-merge-write, which **reads the register first**. Any register with read side effects
  (an RX FIFO pop, read-to-clear status) needs `write_masked`. A table device has it:
  `uam_regs_write_masked` writes only the bytes the access wrote, and reads nothing.
- Ember's `uam_uart16550` defaults to byte registers at consecutive offsets. Many MIPS SoCs
  space them 4 bytes apart ("reg-shift 2"): create it with `uam_uart16550_create_cfg(m, name, cd,
  &(uam_uart16550_cfg){ .reg_shift = 2, .endian = UAM_ACC_BE })` and map
  `UAM_UART16550_REGS << reg_shift` bytes (`UAM_UART16550_SIZE` holds shifts up to 5). A
  whole-slot access or a byte access to the register's low byte reaches it; the slot's other
  bytes read 0 and drop writes. A table device of your own gets the same layout from a slot
  shift (`uam_reg_device_set_slots`, above); `reg_stride` is the same layout as an adapter,
  for a byte-register device written by hand.

### Snapshots: every device saves its state
Ember snapshots a whole machine (`--save-snapshot`, `--snapshot-at`; ember's fuzz harness
is built on them), and taking one **fails, naming the device, if any device has neither
`save`/`restore` nor `UAM_BRICK_STATELESS`**. Write both when you create the device, not later: the same
iteration that adds a register adds it to the stream. A table device's generated record
(`uam_regs_save`) follows its table, so a register added to the table is saved with no
more code; `examples/soc_uart.c` and `examples/soc_timer.c` show a device's own
`save`/`restore` for what is not a register.

- **Save** everything the guest can observe or that decides future behavior: registers,
  FIFO contents (oldest first, so restore can lay them out from index 0), latched status,
  internal counters and state machines, the time base of a derived counter. **Don't save**
  wiring and configuration (sink pointers, the bus, the chardev, sizes, clock rates), host
  handles, or diagnostics. Configuration that must match between the two machines is saved
  as a value (`uam_state_put_u32(w, CAP)`) and checked on restore
  (`uam_state_expect_u32(r, CAP, "fifo depth")`), which fails the restore on a mismatch.
- **Timers**: `uam_state_put_timer` / `uam_state_get_timer` for every `uam_timer` the device
  owns, armed or not. Restore re-arms them in their original order, so ties fire as before.
  An armed timer nobody saves makes the snapshot fail.
- **Output lines**: `uam_state_put_signal` / `uam_state_get_signal`. Restore sets the level
  without calling the sink, because the consumer restores its own view: an interrupt
  controller therefore saves its *input* levels too (`examples/soc_intc.c`), and what it
  latched of their edges. A restore drives no line: `uam_signal_set` on a published output
  inside `restore` sets the level and no more, so an `update_irq()` there raises nothing and
  a line held high into `reset:system` resets nothing again. Never count on a restore to tell
  a receiver its level. Publish every output (`uam_line_out`): one wired by hand with
  `uam_signal_connect` is not covered.
- Same order on both sides, fixed widths (`put_u32`, `put_u64`, `put_bytes`). Errors are
  sticky, so no error handling is needed; validate counts read back
  (`if (n > CAP) uam_state_fail(r, ...)`) before using them as lengths.
- After restoring a receive buffer, call `uam_chardev_accept_input` / `uam_netdev_accept_input`:
  its free space changed.
- ROM/RAM/ROMD contents and the ROMD mode are memory, restored before `restore` is called.
  So are the places of regions a device moves or enables at run time
  (`uam_space_region_move`, `_enable`: a BAR, a window): the snapshot holds them, and
  `restore` need not place them again from the restored registers.
  A device that writes a backing store directly reports it (`uam_space_romd_dirty`,
  `uam_space_mark_dirty`) or an incremental restore keeps the change.
- A device that reaches another device of the machine (`reg_stride` forwards to the 16550
  in front of which it sits) saves nothing of it: the machine saves every device it holds.
  A register view inside a device's own allocation (`uam_device_init`, not placed) is part
  of that device: saved by it and freed with it.

Check a device with a split run (`snapshots.md`): the run must be identical
when cut by `--save-snapshot` / `--load-snapshot` at any point.

### What a device may use
Only the device-side interfaces: `uam/common.h access.h device.h regs.h signal.h wire.h port.h clock.h backend.h chardev.h
netdev.h link.h video.h audio.h input.h blockdev.h media.h i2c.h spi.h slot.h dma_map.h state.h space.h`, `uam/machine.h` for its create function
(`uam_device_new`, `uam_reg_device_new`), `uam_device_clock` (`uam/device.h`) in its seal op, the stock device headers `uam/dev/*.h`, an
ISA's port types (`uam/isa/*_port.h`: a flash controller serving AVR's SPM, say), and other
device headers of the project (`check-layering.sh` enforces this). Everything else comes from
the board as a parameter:

| need | parameter | use |
|---|---|---|
| time | its clock (`s->clock = uam_device_clock(&s->dev)` in its `seal` op; NULL before) | `uam_device_now(&s->dev)` while serving an access, `uam_clock_now` in a timer callback or `reset`; `uam_clock_hz`, `uam_timer_init`, `uam_clock_arm/cancel` |
| snapshot state | the `save`/`restore` ops | `uam_state_put_*` / `uam_state_get_*` (`uam/state.h`) |
| an interrupt / GPIO / reset output | a `uam_signal` it owns, published as an output end (`uam_line_out`) | `uam_signal_set(&s->irq, level)`; the board wires it |
| an input (interrupt controller, GPIO) | a static sink function, published as input ends (`uam_line_in`, `uam_line_ins`) | `static void x_input(void *ctx, unsigned n, int level)` |
| console | `uam_chardev *` | `uam_chardev_write`, `uam_chardev_set_frontend` (in `seal`), `uam_chardev_accept_input` |
| network | `uam_netdev *` | `uam_netdev_send`, `uam_netdev_set_frontend` (in `seal`), `uam_netdev_accept_input` |
| another emulation, over any channel | `uam_link_port *` | `uam_link_send`, `uam_link_port_set_frontend` (in `seal`), `uam_link_accept_input` (`links.md`) |
| guest memory (DMA) | `uam_space *` (the board passes `uam_machine_space(m)`) | `uam_space_dma_read/write(space, &s->dev, addr, buf, len)` (physical addresses; the device names itself as the transfer's master) |
| guest memory at addresses a page table stands behind (an accelerator given a process's pointers, a DMA engine behind an I/O translator) | a port end it declares at create: `uam_port_need_dma_map(&s->dev.brick, "map", &s->map, 0)` (`uam/dma_map.h`) | `uam_dma_move(&s->map, space, &s->dev, &ask, buf, &miss)`; `UAM_ERR_XLATE`: nothing moved, `miss` says where ("DMA engines" below) |
| keys and pointer events | `uam_input *` | `uam_input_set_frontend` (in `seal`), `uam_input_accept_input` (`record-replay.md`) |
| who made an access (rarely) | nothing | `uam_device_access(&s->dev)` while serving one: the master (the hart, NULL for a tool) and its flags |
| an I2C or SPI bus | a port end it declares at create (`uam_port_need_i2c_bus`, `uam_port_offer_i2c_target`; `uam/i2c.h`, `uam/spi.h`) | the controller calls the bus, the bus calls the target; the board joins them (`slots-buses-media.md`) |
| a disk whose medium may change | stores (`uam_blockdev *`), declared in its `uam_media` before sealing | `uam_media_read`, `_write`, `_cancel`, `_save`, `_restore` (`uam/media.h`) |
| a call to another brick (an acknowledge, a notice, a value it reads) | a port end it declares at create (`uam/port.h`): `uam_port_need_notify(&s->dev.brick, "finish", &s->finish, 0)` | `if (uam_port_joined(&s->finish.ref)) uam_port_call_notify(&s->finish, arg)`; the board joins it (`uam_port_join_named`) |
| a call another brick makes to it | a port offer at create: `uam_port_offer_notify(&s->dev.brick, "ack", &ops, s)` with a `static const` ops struct | the board joins the caller's end to it |
| end the run, reset the chip | a notify port end | the board joins it to the machine's `stop:status` (`uam_machine_stops`) or `reset:system` (`uam_machine_resets`) |
| a clock rate | a number | e.g. ticks per counter increment |

Log unmodelled offsets with `uam_log(UAM_LOG_WARN, "<type>", ...)`, so a half-modelled
device still tells you what it ignores.

## Register-semantics traps (each one cost a debugging round)

| Pattern in the driver | What the model must do |
|---|---|
| write a bit, then `while (reg & bit);` (reset, busy, "capture", "flush") | **self-clear** that bit on write. Operations complete instantly. |
| poll a status bit before continuing (TX ready, PLL lock, PHY link) | return the "ready" value |
| `reg = 0xffffffff` in an ISR | write-1-to-clear (W1C) |
| `reg = reg & ~bit` in an ISR | write-0-to-clear: `stat = (stat & val) \| still_asserted_levels` |
| ISR handles ONE item per interrupt (one RX byte, one packet) | level-triggered source: keep the line asserted while work remains |
| `assert(status ⊆ enable)` | the status register is the *masked* view (`raw & enable`) |
| a field used as a divisor (clock decode) | a non-zero reset value; 0 means a divide-by-zero trap (MIPS `break 7`) |
| a chip ID / revision compared to constants | the exact value the driver accepts (read the compare) |
| `sb`/`sh` to a 32-bit register with read side effects | `write_masked` |

**Test a hypothesis with a rule before writing the model.** `--mmio-rule ADDR=fixed:VALUE`
(or `echo`, `echo,set=MASK`, `zero`, `fault`) answers one register without touching the
board; rules sit over the catch-all windows and under every real device. If the guest gets
past the poll with the rule, put that semantics into the owning device; if not, the guess was
wrong and no C was written. `-v` logs each rule's first access per register.

**Replacing a catch-all changes behavior.** The `unimp` window reads 0 and ignores writes. A
storage-backed model returns what was written, so a write-busy-then-poll loop that used to
exit immediately can now hang. When you swap a window for a real device, either keep
unmodelled offsets read-as-zero/write-ignore (and log them), or audit the driver's polls.
Keep the window mapped under the device: it still logs offsets outside the device's size.

**Ghidra's decompiler drops MMIO stores inside delay or bit-bang loops** (it sees repeated
stores to "memory" as dead stores). For drivers built from loops (bit-banged SPI/I2C/MDIO,
LED blink), read the **disassembly**.

## Time: virtual ticks, never host time
- Ember's clock is **ticks = guest instructions issued + ticks skipped while idle**, and the
  clock has a rate, ticks per emulated second (`uam_clock_hz`; 100 M unless the **board** sets
  another with `uam_clock_set_hz(uam_machine_clock(m), hz)` before sealing). A device that
  counts at its own frequency converts through its clock: `uam_clock_cycles(clock, ticks,
  dev_hz)` and `uam_clock_ticks(clock, cycles, dev_hz)` (`uam/dev/clock.h`), or derives its
  `ticks_per_count` from `uam_clock_hz` in its `seal` op. The MIPS CP0 Count advances at
  ticks/2, the PowerPC time base and decrementer every `tb_div` ticks, Xtensa CCOUNT, the ARM
  generic timer's count, AVR32 COUNT, the CLINT's `mtime` and the 8051 timers one per tick (one
  per instruction on the instruction clock), the Z80 CTC one per 16 or 256 ticks. A tick is a
  count of the device's clock (`uam_device_clock`): on a hart's cycle clock that is a CPU cycle
  (an 8051 machine cycle, a Z80 T-state), and the same device code then counts cycles
  (`docs/clock.md`).
- Derive counters from the time of the access, `uam_device_now(&s->dev)`, in `read`,
  `write` and what they call (`examples/soc_timer.c`: `(now - base) / ticks_per_count`);
  never tick them in a loop. A device whose state moves with time may instead catch up
  lazily in an optional `sync(dev, time)` op, which the address space calls with the time
  of the access before every `read`, `write` and `write_masked` (not before `peek`, nor for
  a debugger's access); the scheduler does not call it, so its timer callback calls the
  same catch-up first. `uam_device_stall(dev, cycles)` in an access op states a wait state:
  on a cycle clock it adds that many cycles to the accessing hart's time, on the instruction
  clock it does nothing. A device that stalls declares the most it adds a call of its
  `read` or `write` (`uam_device_max_stall`; ember counts the calls a split access makes),
  so that time limits hold; a device that takes the bus from the
  processor (a DMA) steals its cycles through the board: `bus-timing.md`.
- `uam_timer_init` once at create; `uam_clock_arm(clock, &t, absolute_tick)` to (re)arm;
  `uam_clock_cancel` in `reset` and `destroy`; save it in `save`. Never re-initialise an
  armed timer.
- **Arm only what the guest asked for, one shot at a time.** An armed timer lets an idle hart
  skip ahead to it. With a one-shot timer, "line not wired" ends as a clean deadlock (exit
  125) right after the match. A self-re-arming timer whose interrupt never reaches the CPU
  keeps the hart skipping from event to event until `--max-stall` events (default 4194304)
  pass with no instruction retired; then the run ends as a livelock (exit 128), or, with
  console/network input attached, sleeps waiting for input. Re-arm when the driver
  re-programs the compare register. A genuinely periodic tick (hardware that reloads by
  itself) may re-arm itself, at its previous deadline plus the period (not `now` plus the
  period, which drifts); the sum cannot overflow, because virtual time stops at 2^62 ticks.
  With its interrupt unwired, such a tick ends in exit 128, never 125.
- Firmware delay loops calibrated against a timer stay consistent, because both are counted
  in the same instructions. A loop that is too slow is a `ticks_per_count` choice, not a bug.

## Interrupt controller (cascade) in its own device
`examples/soc_intc.c`: inputs arrive through a sink function, published as the ends
"in0" .. "in31"; the output is a `uam_signal`, published as "out".

```c
/* soc_intc_create: */
uam_line_out(&c->dev.brick, "out", &c->out);
uam_line_ins(&c->dev.brick, "in", intc_input, c, 0, 32);   /* in0 .. in31, input n */
/* board: */
uam_wire_named(m, "timer:irq", "intc:in3");
uam_wire_named(m, "intc:out", "hart0:hw0");
```

Sinks are called only when a level changes. `--trace irq` shows every change of a
processor's interrupt inputs (and, at the stop, whether one is pending and enabled), so an
interrupt that never arrives is either never raised there (follow the chain back with
`--trace mmio` on the controller) or masked in the CPU (`--trace sysreg`: the status/mask
register writes). `--trace exc` ends with the handlers entered and how often, so a working
chain shows up as a handler count. An output takes one wire and an input one: an output that
must reach two places goes through a fan-out (`uam_wire_fanout`), outputs that share an input
through a wired-OR (`uam_wire_or`). To find the routing (which CPU line, which status bit, which
vector), look for the RTOS's interrupt table. VxWorks/MIPS keeps an `intPrioTable` of
`{Cause IP bit, vector-or-demux function, SR mask, flag}`; Linux uses irq-domain setup in
the SoC IRQ driver. A demux function reads `status & mask`, picks a bit and returns
`base_vector + bit`. Reuse ember's stock controllers where the SoC has the standard one:
`uam_clint` / `uam_plic` (SiFive layouts), `uam_gic` (ARM GICv2), `uam_avr32_intc`,
`uam_pic32_intc` (presents its request on its port `eic`), the PC's 8259/APICs.

## Reset and clock blocks
`examples/soc_reset.c`: PLL lock bits read set, "apply" bits self-clear, divider fields reset
to non-zero, and a chip-reset bit raises a `uam_signal`, its output "reset", that the board wires to
the machine's `reset:system` (`uam_machine_resets`). The reset happens at the next instruction boundary; the device
lowers its line again in its own `reset` op. RAM survives, so firmware "magic in memory, then
reset" tricks work as on hardware.

## Flash
| hardware | ember |
|---|---|
| read-only/XIP window | `uam_space_map_rom` (+ `uam_space_map_alias` for mirrors); a guest write faults |
| NOR with a command interface | ROMD region + a flash device (`examples/nor_flash.c`) |
| SPI NOR behind a controller | a controller that hands words to the SPI bus and a flash target that decodes the commands the driver sends (`examples/soc_spi.c`, `spi_mem.c`; `slots-buses-media.md`); a controller that runs whole flash commands by itself, or also shows the flash in a memory-mapped window, keeps it as one device with a backing buffer and a ROMD/ROM region over it (`examples/pc/pch_spi.c`) |

ROMD essentials (`examples/nor_flash.c`, board side in `skills/tests/fixture/testbrd_board.c`):

```c
/* board */
uam_space *space = uam_machine_space(m);
uam_device *fl = nor_flash_create(m, "flash", space, 0x1f000000, size, 0x1000, 0x000122a8);
nor_flash_set_mirror(fl, 0x1f000000 + size);    /* the decode repeats the chip */
/* device, at create: a join, carried out at sealing (data copied now) */
uam_space_map_romd(space, &f->dev, base, size, data, len, NULL);
/* device, seal op: the region is there from sealing on; aliases of it now */
f->region = uam_space_region(space, uam_brick_name(&f->dev.brick));
uam_space_map_alias(space, "flash.mirror", mirror, size, f->region, 0, NULL);
/* device, at run time */
uam_space_romd_set_mode(space, region, false);  /* ID/status mode: reads come to the device */
uint8_t *mem = uam_space_romd_backing(region);   /* program/erase the array ... */
uam_space_romd_dirty(space, region, off, len);   /* ... then drop code translated from it (and
                                                  * mark the pages dirty for snapshot restore) */
uam_space_romd_set_mode(space, region, true);    /* back to array reads and XIP */
```

Small flashes are usually **mirrored** across a larger window: map aliases, never a second
copy. The flash contents come from a named image (`--image flash=build/flash.bin`) built by a
`tools/` script; to persist guest writes (opt-in with a board option), have the board open the
image as a store with `UAM_BLK_WRITE_THROUGH` (`uam/blockdev.h`) and the device take it
(`uam_backend_take`) and write the sectors it changed, as `uam_cfi_flash_set_store` does: a
restore does not undo the file, so the fuzz harness refuses the machine, and `--record` and
`--replay` refuse it too, without a word from the board. A snapshot already holds the array,
so a device's `save` stream carries only its command state.

## DMA engines and network interfaces
Ember's `devices/virtio_net.c` is the worked example of a NIC: descriptor rings and frames
through `uam_space_dma_read/write`, frames through a `uam_netdev`.

```c
/* create(name, space, nd, mac): the board passes uam_machine_space(m) and
 * uam_board_config_netdev(cfg, "lan"); create keeps nd */
/* seal: */ uam_netdev_set_frontend(s->nd, x_can_receive, x_receive, x_link_changed, s);
uam_netdev_send(nd, frame, len);          /* TX: a whole Ethernet frame, no preamble/FCS */
uam_netdev_accept_input(nd);              /* the driver returned RX buffers: deliver queued frames */
/* destroy: */ uam_netdev_set_frontend(s->nd, NULL, NULL, NULL, NULL);
```

- When the guest has no free RX buffer, `can_receive` returns false: ember queues (and the
  host loop stops reading the backend), so nothing is dropped. Call `accept_input` when the
  driver hands buffers back, and after `restore`.
- Snapshots: rings and buffers live in guest RAM (saved with it); the MAC saves its
  registers, ring indices and pending interrupt state. `devices/virtio_net.c` shows it.
- A NULL netdev (port not given with `--nic`) is an unplugged cable: create the MAC anyway
  and report link down. Link state comes from `link_changed`.
- **Addresses that a page table stands behind** (`uam/dma_map.h`). The device asks through a port and never walks a table
  itself; the board says who answers. Left open, the addresses are physical and nothing is asked:

  ```c
  /* create: */ uam_port_need_dma_map(&s->dev.brick, "map", &s->map, 0);
  /* a transfer: */
  uam_dma_ask ask = { .addr = s->src, .len = n, .write = false };
  uam_dma_miss miss;
  uam_status st = uam_dma_move(&s->map, s->space, &s->dev, &ask, buf, &miss);
  if (st == UAM_ERR_XLATE)
      /* nothing moved: latch miss.addr and miss.fault as the hardware does, raise its interrupt */;

  /* the board, before sealing: the processor's own page tables answer, as for its user code */
  uam_hart_offer_dma_map(uam_machine_hart(m, 0), "dma-map", UAM_DMA_VIEW_USER);
  uam_port_join_named(m, "copier0:map", "hart0:dma-map");
  ```

  Harts that offer it: MIPS, ARM, x86, PowerPC, AVR32 and Xtensa (no user view there). An I/O translator with tables of its own is a
  device of the project that offers the port (`uam_port_offer_dma_map`). ember's `docs/dma-map.md` has both, as programs, and
  `tests/boards/copier.c`, `iomap.c` and `view_test.c` are tested versions.
- Decode the descriptor layout from the driver's RX/TX reap loops: which bit means "owned by
  hardware", where the length lives, whether it includes the 4-byte FCS (drivers often
  subtract 4). `-t dma,mmio` shows the ring base the driver programs and every transfer your
  model then makes (`dma: r|w LEN 0xADDR region+0xOFF by DEVICE pc=.. icount=N`; `(fault)`: not RAM, a
  wrong address or layout); `--dump-mem` the ring at a `--break` to read it whole.
- Drivers often store **virtual** (kseg0/kseg1) pointers in descriptors; DMA takes physical
  addresses: mask with `& 0x1FFFFFFF` on MIPS. Bound every ring walk.
- An engine that writes memory from a timer, on a processor whose guest locks with
  load-reserved and store-conditional: call `uam_space_break_reservations(space, addr, len)`
  after the write, or a store-conditional may overwrite it.
- Several ports: the board names them (`"wan"`, `"lan1"`), one `uam_board_config_netdev`
  lookup each. A MAC behind an on-chip switch has no backend of its own: connect it to the
  switch model through a frame-port interface (below).

**Testing with real clients, rootless:** `--nic lan=tap:tap0` needs a tap device; create it in
a user + network namespace (`unshare -Urn`, then `ip tuntap add dev tap0 mode tap`), exactly
as ember's `tests/net/net-check.sh` does; run `ping`/`busybox udhcpc`/`wget` there as the
client. `,pcap=build/lan.pcap` records a port. `udp:LPORT:RHOST:RPORT` cables two emulators
together (frames under 60 bytes arrive padded, no time is kept); `--nic NAME=link:PORT`
puts the port on a link instead: exact frame lengths, any number of emulations, and
repeatable timing if the hub keeps it (`links.md`). A host interface makes the runner pace virtual time to the host clock
(`--virtual-time` keeps it deterministic).

## A device that talks to another emulation
When the far end of a channel is another emulated board (a second MCU on a serial line or
a field bus, a radio peer), the device model takes a **link port** from the board and
exchanges messages through it: `uam_link_send(port, key, flags, UAM_LINK_DATA, bytes, len)`
when the guest transmits, a `receive` callback for what arrives, `uam_link_accept_input`
when its FIFO has room again. Ember carries the bytes, a 64-bit key and flags and knows no
protocol; framing, addressing, acknowledges and error states are the model's. `links.md`
has the pattern, the hub, and how time is kept between the emulations.

## Buses without MMIO
This is about two devices **inside one board** (a MAC and its PHY, a controller and an
EEPROM); for a device on another emulated board, see the section above. **I2C and SPI are
ember's** (`uam/i2c.h`, `uam/spi.h`): `slots-buses-media.md`. For any other side bus (MDIO, a
vendor's own) define a tiny C interface in its own header (a device header, so both sides may
include it):

```c
/* mdio_bus.h */
typedef struct mdio_slave {
    uint16_t (*read)(struct mdio_slave *s, unsigned phy, unsigned reg);
    void     (*write)(struct mdio_slave *s, unsigned phy, unsigned reg, uint16_t v);
} mdio_slave;
/* the switch embeds a mdio_slave and exports  mdio_slave *sw_mdio(uam_device *);
 * the MAC's create function takes  mdio_slave *  - the board passes one to the other */
```

That keeps the MAC and the switch in separate files with no knowledge of each other's
internals. The same pattern carries frames between a MAC and a switch's CPU port
(`can_receive` / `receive` / `link_up` hooks). There is no ordering trap: the board creates
both devices first, then hands each the other's interface pointer.

## Device granularity (restating the rule)
- each peripheral block (UART, timer/reset block, interrupt controller, GPIO, flash
  controller, Ethernet MAC, switch, radio, FPGA) → its own `.c` / `.h`; a bus controller and each
  part on its bus likewise
- bus glue (an interface header, maybe a small `.c`) → its own file
- function replacements (PC hooks) → `<board>_hle.c`, never inside a device
- the board → `<board>_board.c` (wires only)

Each file gets its line in `emulation/meson.build` (`rebuild.sh` refuses one that is not
listed); there is nothing else to register.
