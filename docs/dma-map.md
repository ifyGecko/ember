# Device addresses translated

A device that moves data is given addresses. Mostly they are addresses of the space it moves data in.
Sometimes a table of the guest's stands between: the page tables of a processor the device serves, or a
translator of its own for I/O. `uam/dma_map.h` is the port through which such a device asks where an
address lies. The device declares a **need**, the brick that knows the table offers the other end, and
the board joins them. A need left open is a device without translation: nothing is asked, nothing costs.

Contents: [an example](#an-example) · [the device's side](#the-devices-side) ·
[who translates](#who-translates) · [a hart's view](#a-harts-view) · [seeing it](#seeing-it) ·
[limits](#limits) · [API](#api-map)

## An example

Two devices of one kind, one plain and one behind a translator with a single page. The third write
begins on that page and ends past it: nothing of it is written.

```c
/* dma.c - A device whose addresses another brick translates. */
#include <stdio.h>
#include <stdlib.h>

#include "uam/device.h"
#include "uam/dma_map.h"
#include "uam/isa/riscv.h"
#include "uam/machine.h"
#include "uam/world.h"

#define TRY(call) do { \
        if ((call) != UAM_OK) { fprintf(stderr, "failed: %s\n", #call); exit(1); } \
    } while (0)

/* Writes the word 0x600D600D to the address put in its register. */
typedef struct writer {
    uam_device           dev;
    uam_port_dma_map_ref map;
} writer;

static uam_status writer_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)off, (void)size;
    writer *d = UAM_CONTAINER_OF(dev, writer, dev);
    uint8_t word[4] = { 0x0D, 0x60, 0x0D, 0x60 };
    uam_dma_ask ask = { .addr = val, .len = sizeof(word), .write = true };
    uam_dma_miss miss;
    uam_status st = uam_dma_move(&d->map, uam_machine_space(dev->brick.machine), dev, &ask, word, &miss);
    if (st == UAM_ERR_XLATE)
        printf("0x%x: no translation at 0x%x, code %u\n", (unsigned)val, (unsigned)miss.addr,
               (unsigned)miss.fault);
    else
        printf("0x%x: %s\n", (unsigned)val, st == UAM_OK ? "written" : "refused by the bus");
    return UAM_OK;
}

static uam_status writer_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)dev, (void)off, (void)size;
    *val = 0;
    return UAM_OK;
}

static const uam_device_ops writer_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "guide,writer" },
    .read = writer_read, .write = writer_write,
};

/* One page, 0x10000 to 0x10FFF, that lies at 0x80002000. No state: it never changes. */
static bool window_map(void *ctx, const uam_dma_ask *ask, uam_dma_answer *out)
{
    (void)ctx;
    if (ask->addr >> 12 != 0x10) {
        out->fault = 7;                                 /* this translator's own code */
        return false;
    }
    const uint32_t off = (uint32_t)ask->addr & 0xFFF, room = 0x1000 - off;
    out->paddr = 0x80002000 + off;
    out->len = ask->len < room ? ask->len : room;       /* the device asks for the rest */
    return true;
}
static const uam_port_dma_map_ops window_ops = { .map = window_map };
static const uam_device_ops window_dev_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "guide,window" },
};

int main(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = w ? uam_machine_new(w, "main") : NULL;
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32))
        return 1;
    uam_space *s = uam_machine_space(m);
    TRY(uam_space_map_ram(s, "ram", 0x80000000, 0x4000));
    for (unsigned k = 0; k < 2; k++) {
        writer *d = uam_device_new(m, k ? "mapped0" : "plain0", sizeof(*d), &writer_ops);
        if (!d)
            return 1;
        uam_port_need_dma_map(&d->dev.brick, "map", &d->map, 0);     /* may stay open */
        TRY(uam_space_map_device(s, &d->dev, 0x20000000 + 0x1000 * k, 0x100, NULL));
    }
    uam_device *t = uam_device_new(m, "iomap0", sizeof(*t), &window_dev_ops);
    if (!t)
        return 1;
    uam_port_offer_dma_map(&t->brick, "dma-map", &window_ops, NULL);
    TRY(uam_port_join_named(m, "mapped0:map", "iomap0:dma-map"));
    TRY(uam_world_seal(w));

    TRY(uam_space_write(s, 0x20000000, 4, 0, 0x80001000));    /* plain0: an address of the space */
    TRY(uam_space_write(s, 0x20001000, 4, 0, 0x10010));       /* mapped0: translated */
    TRY(uam_space_write(s, 0x20001000, 4, 0, 0x10FFE));       /* its last bytes are on no page */
    uint64_t v;
    TRY(uam_space_read(s, 0x80002010, 4, UAM_ACC_LE, &v));
    printf("at 0x80002010: 0x%x\n", (unsigned)v);
    TRY(uam_space_read(s, 0x80002FFC, 4, UAM_ACC_LE, &v));
    printf("at 0x80002ffc: 0x%x\n", (unsigned)v);
    uam_world_free(w);
    return 0;
}
```

```
$ ./dma
0x80001000: written
0x10010: written
0x10ffe: no translation at 0x11000, code 7
at 0x80002010: 0x600d600d
at 0x80002ffc: 0x0
```

It builds against the library alone (`tests/guide-check.sh` takes it out of this page, builds it,
runs it and compares what it prints):

```sh
cc -std=c11 -D_DEFAULT_SOURCE -Iinclude dma.c build/libuam.a -lm -lpthread -o dma
```

## The device's side

`uam_port_need_dma_map(&d->dev.brick, "map", &d->map, 0)` in the create function, then for each transfer
`uam_dma_move(&d->map, space, &d->dev, &ask, buf, &miss)`. It asks for the whole range first and moves
the bytes after. With the need open it is `uam_space_dma_read` or `_write`, and nothing else.

| Result | What happened |
|---|---|
| `UAM_OK` | moved. A joined write has also broken the reservations of harts at the places it went to |
| `UAM_ERR_XLATE` | a miss: `miss.addr` the first address without a translation, `miss.fault` the translator's code. Nothing moved |
| `UAM_ERR_INVALID` | an answer that breaks the contract (a length of 0 or above what was asked). Nothing moved, a line names both ends, the run stops |
| `UAM_ERR_FAULT` | the space takes no DMA there; a part may have moved, as without translation |
| `UAM_ERR_NOMEM` | no host memory for a range of very many pages. Nothing moved |

- **Keep no answer.** Ask at each piece of work, when the data moves: a mapping changed between the
  command and its completion counts as it is then, and there is nothing to invalidate or to save.
- **What a miss does is the device's**: an error bit, an interrupt, a queue that stands still. The SPU's
  memory flow controller stops with an error and goes on when told to ([`spu.md`](spu.md)).
- A device with several masters numbers them in `ask.stream`.
- A device that moves data in a way of its own asks alone, with `uam_dma_translate`: the pieces the range
  lies in, and a `unit` it takes only whole.

## Who translates

A brick offers `uam_port_dma_map_ops`, one function. `map(ctx, ask, out)` gives where the first byte lies
and how many bytes hold from there (to the end of its page, say), or returns false with a code in
`out->fault`. It is a pure question: it changes nothing a guest can see and arms nothing. A table the
guest changes is the brick's state, saved as any device's. One offer serves any number of needs.
`tests/boards/iomap.c` is a table of 64 pages with registers to fill it.

## A hart's view

A device that goes through a processor's own page tables needs no table: the hart offers its
translation.

```c
uam_hart_offer_dma_map(uam_machine_hart(m, 0), "dma-map", UAM_DMA_VIEW_USER);   /* before sealing */
uam_port_join_named(m, "copier0:map", "hart0:dma-map");
```

An address is answered as a load of the hart's (or a store) at that **privilege** would be:
`UAM_DMA_VIEW_SUPERVISOR` the most privileged mode, `UAM_DMA_VIEW_USER` the least; `uam/isa/ppc.h` adds
`UAM_PPC_VIEW_DS`. The code of a miss is the one the hart's exception would carry. A hart may offer several
views under names of their own.

- The privilege is the one named, whatever mode the hart is in when the transfer completes, a handler
  included. What software sets until it changes it counts as it is at that moment: the tables, their base,
  the address space number, a TLB software fills, translation switched off. So the view is of the address
  space the hart is in then; a device that works on another one needs a table of its own.
- It sets no referenced or changed bit, fills no TLB and raises nothing. A changed table is seen at once,
  by the hart perhaps only after the invalidation its architecture asks for.
- The answers are places in the space the hart executes in: the device has to move its data there.

| ISA | View |
|---|---|
| ARM, AVR32, PowerPC (32- and 64-bit, Book E) | both privileges |
| MIPS32, PIC32 | both; the supervisor view is the kernel's, the mode between cannot be named |
| x86-64 | both; none while the hart is in SMM: a device that asks then stops the run. With 4-level paging an address that is not canonical is a miss of code `UAM_X86_MISS_NOT_CANONICAL` (`uam/isa/x86.h`), not a page fault's |
| Xtensa | the supervisor's; sealing refuses the user's, which the models here do not have |
| RISC-V, SPU, 6502, Z80 | refused: they translate nothing here |
| 8-bit AVR, 8-bit PIC, 8051 | refused: they only tell their memories apart |

## Seeing it

The monitor's `ports` shows who asks whom. `arm-view-test` is `arm-ref` with two copiers, one behind each
view of its first hart:

```
$ build/uam-mon mon.sock -c ports
hart0:dma-map offer dma-map <- copier0:map
hart0:dma-map-user offer dma-map <- copier1:map
...
copier0:map need dma-map -> hart0:dma-map
copier1:map need dma-map -> hart0:dma-map-user
```

`--trace dma` shows the transfers where they went, at translated addresses. A miss is no transfer and has
no line there: the device says what became of it.

## Limits

- In the library, the SPU's memory flow controller alone has the need; the other DMA devices take addresses of
  their space.
- A device behind a view sets no referenced or changed bit, so a guest whose paging goes by them does not see
  the device's accesses.
- A device's miss is an error of its command. Waiting and going on by itself is not built into anything here.
- The asking costs some 17 ns a page beyond the first where the pages do not follow each other in memory.

## API map

| Header | What |
|---|---|
| `uam/dma_map.h` | `uam_port_need_dma_map`, `uam_port_offer_dma_map`, `uam_port_call_dma_map`; `uam_dma_ask`, `uam_dma_answer`, `uam_dma_miss`; `uam_dma_move`, `uam_dma_translate`; `uam_hart_offer_dma_map`, `uam_dma_view` |
| `uam/isa/ppc.h` | `UAM_PPC_VIEW_DS` |
| `uam/dev/spu_mfc.h` | the port end `map`, `UAM_SPU_MFC_NO_TRANSLATION` |

Sources: `src/machine/dma_map.c`; an ISA's part is in [`uam-isa.md`](uam-isa.md), section 10a. Tests:
`test_dma_map`, `test_dma_view`, `test_spu_mfc` in `tests/unit/`, the worlds `maps` and `views` of the
determinism tester. Boards: `spu-mfc-test -o map=1`, `arm-view-test`, `mips-view-test`.
