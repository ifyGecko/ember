/*
 * spu_mfc_test.c - "spu-mfc-test": spu-ref (boards/spu_ref.c) plus main storage, a second
 * space, and for each SPU a memory flow controller (uam/dev/spu_mfc.h) between it and the
 * SPU's local store. ember's tests only: only uam-test-run registers it.
 *
 * Main storage ("memory"), the same for every SPU:
 *   0x00000000  "main-ram", 1 MiB
 *   0xFFFF0000  "high-ram", 128 KiB: 64 KiB on either side of 4 GiB
 *
 * Options, beside spu-ref's (cpus, dfcmp, clock, --ram, --image spu=PATH):
 *   delay=N   ticks from a command to its completion (default 0: inside the wrch)
 *   queue=N   commands an SPU's queue holds (default 16)
 *   map=1     effective addresses are translated (uam/dma_map.h) by one table of pages for
 *             every SPU, "iomap0" (iomap.h), whose registers are at 0xE0000000 of main storage
 *
 * With map=1 each SPU also has a "keeper", which does for it what a main processor would: a
 * path to main storage beside the controller, whose addresses nothing translates, and the
 * controller's error. It has channels (32 bits, never blocking):
 *   64  write: an address of main storage
 *   65  write, read: the word there; the address goes on by 4
 *   66  read: the error the queues stand still for (uam_spu_mfc_error), 0 for none
 *   67  read: the effective address that missed, its low half; 68: its high half
 *   69  read: the miss's code, with bit 31 set for a write
 *   70  write: go on, 0 with the command refused, 1 without it
 * An error writes itself to the SPU's signal notification register 2 (channel 4), whose event
 * is an interrupt for a program that enables it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/boards.h"
#include "uam/dev/spu_mfc.h"
#include "uam/isa/spu.h"
#include "uam/world.h"

#include "iomap.h"
#include "test_boards.h"

#define IOMAP UINT64_C(0xE0000000)

/* ---- the keeper ----------------------------------------------------------------------------- */

enum { CH_ADDR = 64, CH_WORD, CH_ERROR, CH_MISS_LO, CH_MISS_HI, CH_MISS_CODE, CH_GO_ON };

typedef struct keeper {
    uam_device  dev;
    uam_hart   *spu;
    uam_device *mfc;
    uam_space  *main;
    uint32_t    addr;
} keeper;

static keeper *keeper_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), keeper, dev); }

static uint32_t keeper_count(void *ctx, unsigned ch)
{
    (void)ctx;
    return ch >= CH_ADDR && ch <= CH_GO_ON;
}

static uam_spu_channel_result keeper_read(void *ctx, unsigned ch, uint32_t *v)
{
    keeper *k = ctx;
    const uam_spu_mfc_fault f = uam_spu_mfc_fault_of(k->mfc);
    uint64_t word = 0;
    switch (ch) {
    case CH_WORD:
        uam_space_read(k->main, k->addr, 4, UAM_ACC_BE, &word);
        k->addr += 4;
        *v = (uint32_t)word;
        break;
    case CH_ERROR:     *v = f.error; break;
    case CH_MISS_LO:   *v = (uint32_t)f.addr; break;
    case CH_MISS_HI:   *v = (uint32_t)(f.addr >> 32); break;
    case CH_MISS_CODE: *v = f.code | (uint32_t)f.write << 31; break;
    default:           return UAM_SPU_CHANNEL_INVALID;
    }
    return UAM_SPU_CHANNEL_DONE;
}

static uam_spu_channel_result keeper_write(void *ctx, unsigned ch, uint32_t v)
{
    keeper *k = ctx;
    switch (ch) {
    case CH_ADDR: k->addr = v; break;
    case CH_WORD:
        uam_space_write(k->main, k->addr, 4, UAM_ACC_BE, v);
        k->addr += 4;
        break;
    case CH_GO_ON: uam_spu_mfc_restart(k->mfc, v & 1); break;
    default:       return UAM_SPU_CHANNEL_INVALID;
    }
    return UAM_SPU_CHANNEL_DONE;
}

static const uam_spu_port_channel_ops keeper_channels = {
    .count = keeper_count, .read = keeper_read, .write = keeper_write,
};

static void keeper_error(void *ctx, uint64_t error) { uam_spu_signal(((keeper *)ctx)->spu, 2, (uint32_t)error); }
static const uam_port_notify_ops keeper_error_ops = { .notify = keeper_error };

static void keeper_reset(uam_brick *b, uam_reset_kind kind) { (void)kind; keeper_of(b)->addr = 0; }
static void keeper_save(uam_brick *b, uam_state_writer *w) { uam_state_put_u32(w, keeper_of(b)->addr); }
static void keeper_restore(uam_brick *b, uam_state_reader *r) { keeper_of(b)->addr = uam_state_get_u32(r); }

/* It is mapped nowhere: no access reaches it. */
static uam_status no_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_ERR_INVALID;
}
static uam_status no_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_ERR_INVALID;
}

static const uam_device_ops keeper_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,spu-keeper", .reset = keeper_reset,
               .save = keeper_save, .restore = keeper_restore },
    .read = no_read, .write = no_write,
};

static uam_status add_keeper(uam_machine *m, uam_space *main, unsigned i, uam_device *mfc, uam_device *iomap)
{
    char name[24];
    snprintf(name, sizeof(name), "keeper%u", i);
    keeper *k = uam_device_new(m, name, sizeof(*k), &keeper_ops);
    if (!k)
        return UAM_ERR_INVALID;
    k->spu = uam_machine_hart(m, i);
    k->mfc = mfc;
    k->main = main;
    uam_brick *b = &k->dev.brick;
    uam_spu_offer_channel(b, "channel", &keeper_channels, k);
    uam_port_offer_notify(b, "error", &keeper_error_ops, k);
    uam_status st = uam_port_join(uam_port_of(uam_hart_brick(k->spu), "channel"), uam_port_of(b, "channel"));
    if (st == UAM_OK)
        st = uam_port_join(uam_port_of(&mfc->brick, "error"), uam_port_of(b, "error"));
    return st != UAM_OK ? st : uam_port_join(uam_port_of(&mfc->brick, "map"), uam_port_of(&iomap->brick, "dma-map"));
}

/* ---- the board ------------------------------------------------------------------------------- */

static uam_status add_mfc(uam_machine *m, uam_space *main, unsigned i, const uam_spu_mfc_config *base,
                          uam_device *iomap)
{
    uam_hart *h = uam_machine_hart(m, i);
    char name[16], ls[16], joint[2][2][32];
    snprintf(name, sizeof(name), "mfc%u", i);
    snprintf(ls, sizeof(ls), "ls%u", i);
    uam_spu_mfc_config c = *base;
    c.local = uam_hart_space(h);
    c.main = main;
    c.local_size = (uint32_t)uam_region_info_of(uam_space_region(c.local, ls)).size;
    uam_device *mfc = uam_spu_mfc_create(m, name, &c);
    if (!mfc)
        return UAM_ERR_INVALID;
    snprintf(joint[0][0], sizeof(joint[0][0]), "hart%u:mfc", i);
    snprintf(joint[0][1], sizeof(joint[0][1]), "mfc%u:mfc", i);
    snprintf(joint[1][0], sizeof(joint[1][0]), "mfc%u:events", i);
    snprintf(joint[1][1], sizeof(joint[1][1]), "hart%u:events", i);
    uam_status st = uam_port_join_named(m, joint[0][0], joint[0][1]);
    if (st == UAM_OK)
        st = uam_port_join_named(m, joint[1][0], joint[1][1]);
    return st != UAM_OK || !iomap ? st : add_keeper(m, main, i, mfc, iomap);
}

static uam_status spu_mfc_test_build(uam_world *w, const uam_board_config *cfg)
{
    uam_status st = uam_board_spu_ref.build(w, cfg);
    if (st != UAM_OK)
        return st;
    uam_machine *m = uam_world_machine(w, 0);
    uam_machine_set_board_name(m, "spu-mfc-test");
    uam_space *main = uam_space_new(m, "memory");
    if (!main || (st = uam_space_map_ram(main, "main-ram", 0, 0x100000)) != UAM_OK
        || (st = uam_space_map_ram(main, "high-ram", 0xFFFF0000, 0x20000)) != UAM_OK)
        return main ? st : UAM_ERR_INVALID;
    const char *delay = uam_board_config_option(cfg, "delay"), *queue = uam_board_config_option(cfg, "queue");
    const uam_spu_mfc_config c = { .delay = delay ? (uint32_t)strtoul(delay, NULL, 0) : 0,
                                   .queue = queue ? (uint32_t)strtoul(queue, NULL, 0) : 0 };
    const char *map = uam_board_config_option(cfg, "map");
    uam_device *iomap = NULL;
    if (map && strcmp(map, "0")) {
        if (!(iomap = test_iomap_create(m, "iomap0")))
            return UAM_ERR_INVALID;
        st = uam_space_map_device(main, iomap, IOMAP, TEST_IOMAP_SIZE, NULL);
    }
    for (unsigned i = 0; st == UAM_OK && i < uam_machine_nharts(m); i++)
        st = add_mfc(m, main, i, &c, iomap);
    return st;
}

const uam_board test_board_spu_mfc = {
    .name = "spu-mfc-test",
    .description = "spu-ref plus main storage and a memory flow controller for each SPU "
                   "(-o delay=N, -o queue=N, -o map=1; tests only)",
    .build = spu_mfc_test_build,
};
