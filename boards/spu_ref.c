/*
 * spu_ref.c - "spu-ref": the SPU reference board. SPUs (Synergistic Processor Units of the
 * Cell Broadband Engine Architecture) each with a local store of its own, and the least a
 * main processor would do for them: a console at the first one's mailboxes, a signal from
 * each to the next, and the end of the run when they stop.
 *
 * An SPU has no address space but its local store, so nothing here has an address: the
 * local store fills it (256 KiB; --ram sets the size, a power of two from 4 KiB), and all
 * that the board does it does at the channels' other side (uam/isa/spu.h):
 *
 *   channel 28, outbound mailbox   the low byte of each word goes to the console, at once:
 *                                  the mailbox never stays full
 *   channel 29, inbound mailbox    the first SPU's: the console's input and the board's input
 *                                  "uart0", a byte a word. The mailbox holds 4; the board
 *                                  keeps up to 4096 more bytes and moves one up at each read
 *   channel 30, outbound           each word is written to signal notification register 1
 *     interrupt mailbox            (channel 3) of the next SPU, the last one's to the first,
 *                                  one's alone to itself. A signal not read yet is replaced
 *   channels 9, 12, 16 to 27       the memory flow controller's: there is none, and an access
 *                                  stops the SPU as invalid
 *
 * A stop is how a program ends. `stop 0` ends that SPU's; the run ends with status 0 when
 * every SPU has stopped so. Any other stop ends the run at once: with a stop and signal type
 * of 1 to 0x3FFF, which is the status (stopd's is 0x3FFF; uam-run exits with 1 for one above
 * 123), with status 120 at a halt instruction, 121 at an invalid instruction, 122 at an
 * invalid channel, 119 where something else stopped the SPU.
 *
 * -o cpus=N (up to 8) gives N SPUs. The image is the first one's; --image spu=PATH is
 * loaded into every other at each reset. One with no program finds zeros, which are `stop
 * 0`, and is done at once. A program starts as the ABI has it (uam_spu_config.abi_start: the
 * stack pointer in r1) with the number of its SPU, from 0, in r3 and N in r4.
 *
 * -o dfcmp=1 gives them the optional double-precision compares (UAM_SPU_OPT_DFCMP).
 *
 * The board places and records; the caller seals the world, which joins the ports and
 * resets the machine (uam/world.h).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/boards.h"
#include "uam/chardev.h"
#include "uam/clock.h"
#include "uam/device.h"
#include "uam/isa/spu.h"
#include "uam/loader.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/world.h"

#define MAX_SPUS 8u
#define QUEUE    4096u

enum { STATUS_OTHER = 119, STATUS_HALT = 120, STATUS_INVALID = 121, STATUS_CHANNEL = 122 };

/* ---- the other side of the channels: one device for all SPUs --------------------------- */

typedef struct host_side host_side;
typedef struct spu_end { host_side *h; unsigned n; } spu_end;   /* a port's context */

struct host_side {
    uam_device          dev;
    uam_chardev        *cd;
    uam_clock          *clock;
    uam_timer           refill;       /* after a reset, which empties the mailbox */
    uam_port_notify_ref finish;       /* port "finish": the run's exit status */
    unsigned            nspu;
    uam_hart           *spu[MAX_SPUS];
    spu_end             end[MAX_SPUS];
    uint8_t             q[QUEUE];     /* input the first SPU's mailbox has no room for */
    uint32_t            q_head, q_count;
};

static host_side *to_host(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), host_side, dev); }

/* Fill the inbound mailbox from the queue. */
static void refill(void *ctx)
{
    host_side *h = ctx;
    while (h->q_count && uam_spu_inbox_put(h->spu[0], h->q[h->q_head])) {
        h->q_head = (h->q_head + 1) % QUEUE;
        h->q_count--;
    }
}

static size_t can_receive(void *ctx) { return QUEUE - ((host_side *)ctx)->q_count; }

static void receive(void *ctx, const uint8_t *buf, size_t len)
{
    host_side *h = ctx;
    for (size_t i = 0; i < len && h->q_count < QUEUE; i++)   /* the excess is dropped */
        h->q[(h->q_head + h->q_count++) % QUEUE] = buf[i];
    refill(h);
}

static uam_status host_input(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)m;
    receive(ctx, data, len);
    return UAM_OK;
}

static void inbox_read(void *ctx, uint64_t left)
{
    (void)left;
    host_side *h = ((spu_end *)ctx)->h;
    refill(h);
    uam_chardev_accept_input(h->cd);
}

static void outbox_written(void *ctx, uint64_t count)
{
    (void)count;
    const spu_end *e = ctx;
    uint32_t v;
    while (uam_spu_outbox_get(e->h->spu[e->n], &v))
        uam_chardev_write(e->h->cd, &(uint8_t){ (uint8_t)v }, 1);
}

static void intr_written(void *ctx, uint64_t count)
{
    (void)count;
    const spu_end *e = ctx;
    uint32_t v;
    while (uam_spu_outbox_intr_get(e->h->spu[e->n], &v))
        uam_spu_signal(e->h->spu[(e->n + 1) % e->h->nspu], 1, v);
}

static bool done(uint32_t status) { return status == UAM_SPU_STATUS_STOPPED; }   /* type 0 */

static void stopped(void *ctx, uint64_t arg)
{
    host_side *h = ((spu_end *)ctx)->h;
    const uint32_t s = (uint32_t)arg;
    uint64_t status = 0;
    if (s & UAM_SPU_STATUS_STOPPED)
        status = s >> UAM_SPU_STATUS_CODE_SHIFT;
    else
        status = s & UAM_SPU_STATUS_HALTED    ? STATUS_HALT
                 : s & UAM_SPU_STATUS_INVALID ? STATUS_INVALID
                 : s & UAM_SPU_STATUS_CHANNEL ? STATUS_CHANNEL
                                              : STATUS_OTHER;
    for (unsigned i = 0; !status && i < h->nspu; i++)
        if (!done(uam_spu_status(h->spu[i])))
            return;
    uam_port_call_notify(&h->finish, status);
}

static const uam_port_notify_ops inbox_ops = { .notify = inbox_read };
static const uam_port_notify_ops outbox_ops = { .notify = outbox_written };
static const uam_port_notify_ops intr_ops = { .notify = intr_written };
static const uam_port_notify_ops stopped_ops = { .notify = stopped };

/* The input reaches the board from sealing on. */
static void host_seal(uam_brick *b)
{
    host_side *h = to_host(b);
    h->clock = uam_device_clock(&h->dev);
    uam_chardev_set_frontend(h->cd, can_receive, receive, h);
}

/* What the SPU has not been given stays, as on a line. The devices are reset before the
 * harts, so the mailbox is filled again when the machine runs. */
static void host_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    host_side *h = to_host(b);
    uam_clock_cancel(h->clock, &h->refill);
    if (h->q_count)
        uam_clock_arm(h->clock, &h->refill, uam_clock_now(h->clock));
}

static void host_destroy(uam_brick *b)
{
    host_side *h = to_host(b);
    if (h->clock) {   /* sealed */
        uam_clock_cancel(h->clock, &h->refill);
        uam_chardev_set_frontend(h->cd, NULL, NULL, NULL);
    }
}

static void host_save(uam_brick *b, uam_state_writer *w)
{
    host_side *h = to_host(b);
    uam_state_put_u32(w, h->q_count);
    for (uint32_t i = 0; i < h->q_count; i++)
        uam_state_put_u8(w, h->q[(h->q_head + i) % QUEUE]);
    uam_state_put_timer(w, &h->refill);
}

static void host_restore(uam_brick *b, uam_state_reader *r)
{
    host_side *h = to_host(b);
    const uint32_t n = uam_state_get_u32(r);
    if (n > QUEUE)
        uam_state_fail(r, "input queue holds %u bytes, more than its %u", n, QUEUE);
    if (!uam_state_ok(r))
        return;
    h->q_head = 0;
    h->q_count = n;
    for (uint32_t i = 0; i < n; i++)
        h->q[i] = uam_state_get_u8(r);
    uam_state_get_timer(r, &h->refill);
}

static void host_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    host_side *h = to_host(b);
    char t[96];
    snprintf(t, sizeof(t), "%u bytes of input wait for the first SPU's inbound mailbox", h->q_count);
    line(ctx, t);
    for (unsigned i = 0; i < h->nspu; i++) {
        snprintf(t, sizeof(t), "%s: status 0x%08x, mailboxes 0x%06x", uam_brick_name(uam_hart_brick(h->spu[i])),
                 uam_spu_status(h->spu[i]), uam_spu_mailbox_status(h->spu[i]));
        line(ctx, t);
    }
}

/* It is mapped nowhere: no access reaches it. */
static uam_status no_access(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_ERR_INVALID;
}
static uam_status no_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_ERR_INVALID;
}

static const uam_device_ops host_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,spu-ref-host", .seal = host_seal, .reset = host_reset,
               .save = host_save, .restore = host_restore, .describe = host_describe,
               .destroy = host_destroy },
    .read = no_access, .write = no_write,
};

static uam_status add_host_side(uam_machine *m, uam_chardev *console, unsigned n)
{
    host_side *h = uam_device_new(m, "host", sizeof(*h), &host_ops);
    if (!h)
        return UAM_ERR_INVALID;
    h->cd = console;
    h->nspu = n;
    uam_timer_init(&h->refill, refill, h);
    uam_brick *b = &h->dev.brick;
    uam_port_need_notify(b, "finish", &h->finish, UAM_PORT_REQUIRED);
    uam_status st = uam_port_join(uam_port_of(b, "finish"), uam_port_of(uam_machine_stops(m), "status"));
    for (unsigned i = 0; st == UAM_OK && i < n; i++) {
        spu_end *e = &h->end[i];
        *e = (spu_end){ h, i };
        h->spu[i] = uam_machine_hart(m, i);
        const struct { const char *offer, *need; const uam_port_notify_ops *ops; } ends[] = {
            { "outbox%u", "outbox-written", &outbox_ops }, { "intr%u", "outbox-intr-written", &intr_ops },
            { "stopped%u", "stopped", &stopped_ops },      { "inbox%u", "inbox-read", &inbox_ops },
        };
        for (unsigned k = 0; st == UAM_OK && k < (i ? 3u : 4u); k++) {
            char name[24];
            snprintf(name, sizeof(name), ends[k].offer, i);
            uam_port_offer_notify(b, name, ends[k].ops, e);
            st = uam_port_join(uam_port_of(uam_hart_brick(h->spu[i]), ends[k].need), uam_port_of(b, name));
        }
    }
    return st != UAM_OK ? st : uam_machine_add_input(m, "uart0", host_input, h);
}

/* ---- the board -------------------------------------------------------------------------- */

static uam_status spu_ref_build(uam_world *w, const uam_board_config *cfg)
{
    const char *ncpu = uam_board_config_option(cfg, "cpus");
    const unsigned long n = ncpu ? strtoul(ncpu, NULL, 0) : 1;
    if (n < 1 || n > MAX_SPUS) {
        uam_log(UAM_LOG_ERROR, "spu-ref", "cpus=%s: 1..%u", ncpu, MAX_SPUS);
        return UAM_ERR_INVALID;
    }
    const char *dfcmp = uam_board_config_option(cfg, "dfcmp");
    if (dfcmp && strcmp(dfcmp, "0") && strcmp(dfcmp, "1")) {
        uam_log(UAM_LOG_ERROR, "spu-ref", "dfcmp=%s: 0 or 1", dfcmp);
        return UAM_ERR_INVALID;
    }
    const uint64_t ls = cfg->ram_size ? cfg->ram_size : uam_spu_base.ls_size;
    if (ls < 4096 || ls > UINT64_C(2) << 30 || (ls & (ls - 1))) {
        uam_log(UAM_LOG_ERROR, "spu-ref", "--ram: the local store, a power of two from 4 KiB to 2 GiB");
        return UAM_ERR_INVALID;
    }

    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_spu, (unsigned)n);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "spu-ref");
    uam_machine_set_reset_pc(m, 0);
    const char *others = uam_board_config_image(cfg, "spu");
    for (unsigned i = 0; i < n; i++) {
        uam_hart *hart = uam_machine_hart(m, i);
        uam_spu_config model = uam_spu_base;
        model.name = "spu-ref";
        model.ls_size = (uint32_t)ls;
        model.options = dfcmp && *dfcmp == '1' ? UAM_SPU_OPT_DFCMP : 0;
        model.abi_start = true;
        model.args[0] = i;
        model.args[1] = (uint32_t)n;
        if ((st = uam_spu_configure(hart, &model)) != UAM_OK)
            return st;
        char name[24];
        snprintf(name, sizeof(name), "ls%u", i);
        uam_space *space = uam_machine_space(m);
        if (i) {
            char sname[24];
            snprintf(sname, sizeof(sname), "hart%u.bus", i);
            if (!(space = uam_space_new(m, sname)))
                return UAM_ERR_INVALID;
            if ((st = uam_hart_set_space(hart, space)) != UAM_OK)
                return st;
        }
        if ((st = uam_space_map_ram(space, name, 0, ls)) != UAM_OK)
            return st;
        uam_image_info info;
        if (i && others) {
            if ((st = uam_machine_add_image(m, hart, others, 0, &info)) != UAM_OK)
                return st;
            uam_hart_set_reset_pc(hart, info.entry);
        }
    }
    if ((st = add_host_side(m, cfg->console, (unsigned)n)) != UAM_OK)
        return st;
    return uam_board_clock_option(m, cfg);   /* -o clock=insn|unit (boards.h) */
}

const uam_board uam_board_spu_ref = {
    .name = "spu-ref",
    .description = "SPU reference board (-o cpus=N, each with a local store of its own; mailboxes as the "
                   "console, --image spu=PATH for the others; -o dfcmp=1)",
    .build = spu_ref_build,
};
