# Slots, I2C and SPI buses, disks whose medium changes

What to use when RECON shows a card or module that may be missing, an I2C or SPI controller with
parts behind it, or a disk, card reader or floppy. The full guide, with every refusal as it is
printed, is the ember checkout's `docs/slots-buses-media.md` (`build/subprojects/ember/docs/`
from a project). It needs a pin with ABI 105 or later.

| the hardware | use | example files (`examples/`) |
|---|---|---|
| an I2C controller, an EEPROM, a sensor, a clock chip | the I2C bus (`uam/i2c.h`): your controller and your targets, one file each, ember's bus between them | `soc_i2c.c`, `i2c_mem.c` |
| an SPI controller, a flash or converter behind it | the SPI bus (`uam/spi.h`), the same way; the chip selects are lines | `soc_spi.c`, `spi_mem.c` |
| a card, a module, a daughter board that comes and goes while the firmware runs | a slot (`uam/slot.h`) | `slot_card.c` |
| a disk, a card reader, a floppy | the media base (`uam/media.h`) in your controller | `soc_disk.c` |
| a part soldered down and always there | nothing of these: map it, wire it | |
| MDIO, or a bus of another kind | an interface of your own (`device-anatomy.md`, "Buses without MMIO") | |

All six are wired together on one board by the skills' fixture,
`skills/tests/fixture/testbrd_parts_board.c`, and driven by `fixture/fw/parts.c` there.

## An I2C bus

```c
#include "uam/i2c.h"
uam_device *ctl = soc_i2c_create(m, "i2cctl", 90);       /* 90 ticks a byte */
uam_i2c_bus_create(m, "i2c0", 2);                         /* positions t0 and t1 */
i2c_mem_create(m, "ident", 0x50, bytes, len);
uam_space_map_device(uam_machine_space(m), ctl, 0x18080000, SOC_I2C_SIZE, NULL);
uam_port_join_named(m, "i2cctl:bus", "i2c0:bus");         /* the controller, one a bus */
uam_port_join_named(m, "i2c0:t0", "ident:i2c");           /* the target; t1 stays empty */
```
(Check each result, as the generated board does.)

- **Transactions, not wires.** The controller calls `uam_i2c_start(&s->bus, addr, read)`,
  `_write`, `_read`, `_stop`; the target answers in the call. The 7-bit address is given without
  the read bit: a driver that writes 0xA0 talks to 0x50.
- **The time is the controller's**: BUSY for as long as its timer runs, the call when it ends.
- Nobody there: a start and a write return false (the driver's NAK bit), a read 0xFF. That is
  what a driver probing for a part expects, so do not add a dummy target to silence it.
- A firmware that bit-bangs the bus on GPIO pins has no controller to model: the device behind the
  pins decodes start, stop, the bits and the acknowledge itself and calls the bus for each byte.
- `-t i2c` prints each call and who answered:
  `i2c: i2c0: start 0x50 write: ack t0 at tick 251 icount=251 (hart0 at pc=0x80000298)`. A
  `start 0x51 write: nack nobody` names the address the board still lacks.

## An SPI bus

```c
#include "uam/spi.h"
uam_device *ctl = soc_spi_create(m, "spictl", 16);
uam_spi_bus_create(m, "spi0", 1);
spi_mem_create(m, "params", bytes, len);
uam_port_join_named(m, "spictl:bus", "spi0:bus");
uam_port_join_named(m, "spi0:t0", "params:spi");
uam_wire_named(m, "spictl:cs0", "spi0:select0");           /* 1: selected */
```

- A transfer is one call, `uam_spi_transfer(&s->bus, out, bits, mode)`: 1 to 32 bits out and in at
  once. A target gets it only while its select is up, and is told when the select changes: that is
  where a command begins and ends.
- The select is a **line** into the bus: from the controller's output, or from a GPIO block's when
  the driver drives chip select by hand (many do). The bus takes 1 as selected; turn an active-low
  register bit round in the device that owns it.
- `-t spi`: `spi: spi0: select0 up: t0 at tick ...`, then a line a word with what went out and in.
  Words with no select up before them mean the select is not wired, or is driven elsewhere.

## A slot

```c
#include "uam/slot.h"
uam_slot *s = uam_slot_add(m, "slot0");
uam_device *card = slot_card_create(m, "card", 0xCA4D0001);
uam_slot_line_out(s, "irq", 0);                            /* the slot's end, 0 while empty */
uam_slot_occupant(s, card);
uam_slot_map(s, card, uam_machine_space(m), 0x180a0000, SLOT_CARD_SIZE, NULL);
uam_slot_line_to(s, "irq", card, "irq");
uam_slot_initial(s, card);                                 /* in at power-on; else empty */
uam_wire_named(m, "slot0:irq", "intc:in4");                /* the board wires the slot */
uam_wire_named(m, "slot0:present", "intc:in5");            /* the card-detect pin */
```

- **Every device that may ever sit in it is created and declared before sealing.** A change only
  switches. The board maps, wires and joins the *slot's* ends, never the occupant's own.
- An occupant's brick type has a `.detach` op: cancel its timers, forget what it was doing.
  Without it sealing refuses the board. Being put in is a reset; what a part keeps without
  power (a memory's bytes) its `reset` leaves alone.
- Keep the catch-all window under the slot's range: an empty slot then reads 0 there, instead of a
  bus error, if that is what the hardware does.
- A slot at a bus position (a module on I2C): `uam_slot_port(s, "i2c", &uam_port_i2c_target, true)`,
  `uam_slot_port_to(s, "i2c", module, "i2c")`, then join `i2c0:t1` to `slot1:i2c`.

Try the firmware's insertion and removal paths:

```bash
./run.sh --plug slot0=@9000 --plug slot0=card2@14000 -t slot     # out at tick 9000, card2 in at 14000
#   slot: slot0: card out at tick 9001 icount=9001 (hart0 at pc=0x800003a0)
```
A tick is the machine's clock (the icount, on the instruction clock, of a run that never idles); a
change is made between two blocks, so a tick or so later than asked for. By hand, on a live run: the
monitor's `slot`, `slot slot0 card2`, `slot slot0 -` (`monitor.md`).

## A drive

```c
#include "uam/blockdev.h"
uam_blockdev *bd = NULL;
uam_board_open_disk(m, cfg, "disk", SOC_DISK_SECTOR, &bd);  /* -o disk=PATH, -o disk-mode= */
uam_blockdev *spare = uam_blockdev_create_memory(uam_machine_world(m), "blue", 40, SOC_DISK_SECTOR);
uam_device *dev = soc_disk_create(m, "disk0", uam_machine_space(m), 500);
if (bd) soc_disk_add_medium(dev, bd, true);                 /* in at power-on */
soc_disk_add_medium(dev, spare, false);
```

- The controller embeds a `uam_media`, asks it to read or write (`uam_media_read`, `_write`), and is
  told by a callback when a request completed, after the latency it declared, or failed because the
  medium was taken out. `uam_media_cancel` in `reset` (and `detach`), `uam_media_save`/`_restore`
  last in its own.
- **What the guest writes stays in host memory; the image file is not changed.** That is what
  makes snapshots, fuzzing and recordings exact. `-o disk-mode=rw` writes through to the file: use
  it to prepare an image, not in a campaign (fuzzing, `--record` and `--replay` refuse the machine,
  exit 2). `=ro` refuses writes.
- `--medium disk0.a=blue@12000` changes the medium at a tick, `--medium disk0.a=@12000` empties the
  drive; the name is DEVICE.DRIVE, the medium its store's (`disk` for `-o disk=`). The monitor's
  `medium` does it by hand.
- Ember's own floppy controller has two such drives (`uam_fdc_declare`; `fdc.a`, `fdc.b`), and its
  CFI flash takes a store to write back to (`uam_cfi_flash_set_store`).

## In snapshots, recordings, campaigns

- What is in each slot and drive, a bus in the middle of a transaction, and what was written to a
  volatile store are all in a snapshot. Check with split runs as ever (`snapshots.md`), one cut
  while the slot is empty.
- `--plug` and `--medium` are part of the run: give a `--replay`, and a `--load-snapshot` of a run
  that had them, the same ones. A change by the monitor is input: `--record` logs it.
- In a campaign a change that falls after the begin pc is made again in every input
  (`ember-fuzz`).
