/*
 * ppc64_spu_test.c - "ppc64-spu-test": 64-bit PowerPC harts and SPUs, each SPU with a memory
 * flow controller, in one machine. ember's tests only: only uam-test-run registers it.
 *
 * The PowerPC harts execute in the machine's first space, which is the SPUs' main storage.
 * All its addresses are this board's own choice:
 *
 *   0x0_00000000  RAM, 64 MiB (--ram)
 *   0x0_e0000000  the SPUs, 1 MiB each: SPU n is at 0xe0000000 + n * 0x100000
 *       + 0x00000   its local store (256 KiB), the memory it executes from
 *       + 0x40000   its problem-state registers, at the CBEA's offsets (Table 8-1)
 *       + 0x60000   registers of this board's own (below)
 *   0x0_f0000000  NS16550A UART                         external interrupt source 0
 *   0x0_f0000100  test finisher
 *
 * so that ppc64-ref's images have what they need where they expect it. Harts "hart0" on are
 * the PowerPC's (-o cpus=N, 1 to 8, told apart by PIR), all from the image's entry; "spu0" on
 * the SPUs (-o spus=N, 1 to 8, default 2), which wait to be started, with their number in r3
 * and N in r4. Interrupts of every SPU are external interrupt source 1 of hart0.
 *
 * The problem-state registers are words, big-endian; an access of another size is a bus error
 * but for 8 bytes, which are two words in order (MFC_EAH and MFC_EAL together, CBEA 8.1.6).
 * All of Table 8-1 is there.
 *
 * The CBEA has the rest in registers of privileged software, which are not modelled. What a
 * test needs of them is here in another form:
 *
 *   + 0x60000  STATUS   what happened since it was cleared; a write clears the bits that are 1
 *                       in it. A bit whose condition still holds is set again at once
 *                0x001  M   the outbound interrupt mailbox holds a word    (while it does)
 *                0x002  S   stop or stopd
 *                0x004  H   a halt instruction, or a single step is done
 *                0x008  T   the proxy tag-group query is met
 *                0x010  B   the inbound mailbox is empty                   (while it is)
 *                0x100  A   a command refused for its size or an address's alignment
 *                0x200  C   a command refused for its opcode or its tag
 *                0x400  SE  an invalid instruction or channel
 *                0x1000 MF  a command refused for want of storage at its address
 *   + 0x60004  MASK     the bits that interrupt, while they are set in STATUS
 *   + 0x60008  INTMBOX  a read takes a word from the outbound interrupt mailbox (0: none)
 *   + 0x6000c  MODE     1: single-step, from the next start on. 2, 4: signal notification
 *                       register 1, 2 collects with OR
 *   + 0x60010  MFC      after a refused command, a write of 1 tries it again, 2 drops it, 4
 *                       purges both queues; a read gives its opcode, 0 without one
 *
 * -o delay=N: ticks from an MFC command to its completion (default 0: at once).
 * -o clock=insn|unit as on the reference boards.
 * -o twice=1: two such machines, a and b, with nothing between them, each with the image
 * --image a=PATH, --image b=PATH and a console of its own.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/boards.h"
#include "uam/dev/spu_mfc.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/isa/ppc.h"
#include "uam/isa/spu.h"
#include "uam/loader.h"
#include "uam/world.h"

#include "test_boards.h"

#define RAM_SIZE    (UINT64_C(64) << 20)
#define SPU_BASE(n) (UINT64_C(0xe0000000) + (uint64_t)(n) * 0x100000)
#define REGS_OFFSET 0x40000u   /* in an SPU's megabyte, behind the local store */
#define REGS_SIZE   0x21000u
#define UART_BASE   UINT64_C(0xf0000000)
#define TEST_BASE   UINT64_C(0xf0000100)
#define ENTRY       0x3000u    /* the images' _start; an image's own entry overrides it */

/* ---- an SPU's registers in main storage ------------------------------------------------ */

enum { R_MSSYNC = 0x0, R_LSA = 0x3004, R_EAH = 0x3008, R_EAL = 0x300C, R_SIZE_TAG = 0x3010,
       R_CLASS_CMD = 0x3014, R_QSTATUS = 0x3104, R_QUERY_TYPE = 0x3204, R_QUERY_MASK = 0x321C,
       R_TAG_STATUS = 0x322C, R_OUT_MBOX = 0x4004, R_IN_MBOX = 0x400C, R_MBOX_STAT = 0x4014,
       R_RUN_CNTL = 0x401C, R_STATUS = 0x4024, R_NPC = 0x4034, R_SIGNAL_1 = 0x1400C,
       R_SIGNAL_2 = 0x1C00C,
       R_INT_STATUS = 0x20000, R_INT_MASK = 0x20004, R_INT_MBOX = 0x20008, R_MODE = 0x2000C,
       R_MFC = 0x20010 };

enum { INT_M = 0x1, INT_S = 0x2, INT_H = 0x4, INT_T = 0x8, INT_B = 0x10, INT_A = 0x100, INT_C = 0x200,
       INT_SE = 0x400, INT_MF = 0x1000 };

enum { PARAMS = (R_CLASS_CMD - R_LSA) / 4 + 1 };

typedef struct spu_regs {
    uam_device  dev;
    uam_signal  irq;
    uam_hart   *spu;
    uam_device *mfc;
    unsigned    proxy_room;       /* the proxy queue's depth */
    struct {
        uint32_t param[PARAMS];   /* MFC_LSA to MFC_ClassID and MFC_Cmd */
        uint32_t step;            /* how many of them were written, in order (CBEA 8.2) */
        uint32_t query_type, query_mask;
        uint32_t run_cntl;
        uint32_t npc, npc_set;    /* SPU_NPC as written since the SPU stopped */
        uint32_t status, mask, mode;
    } s;                          /* words: the snapshot's record */
} spu_regs;

static spu_regs *to_regs(const uam_device *d) { return UAM_CONTAINER_OF(d, spu_regs, dev); }

static void line_up(spu_regs *r) { uam_signal_set(&r->irq, (r->s.status & r->s.mask) != 0); }

/* The conditions that are levels. */
static uint32_t levels(const spu_regs *r)
{
    const uint32_t m = uam_spu_mailbox_status(r->spu);
    return ((m & 0xFF0000) ? INT_M : 0) | ((m >> 8 & 0xFF) == uam_spu_config_of(r->spu)->inbox ? INT_B : 0);
}

static void happened(spu_regs *r, uint32_t bits)
{
    r->s.status |= bits | levels(r);
    line_up(r);
}

/* Is the proxy tag-group query met (CBEA 8.4)? Then it is over. */
static void query(spu_regs *r)
{
    const uint32_t done = ~uam_spu_mfc_proxy_tags(r->mfc) & r->s.query_mask;
    if (r->s.query_type == 1 ? done != 0 : r->s.query_type == 2 && done == r->s.query_mask) {
        r->s.query_type = 0;
        happened(r, INT_T);
    }
}

static void start(spu_regs *r)
{
    if (uam_spu_status(r->spu) & UAM_SPU_STATUS_RUNNING)
        return;
    const uint32_t npc = r->s.npc_set ? r->s.npc : uam_spu_next_pc(r->spu);
    r->s.npc_set = 0;
    uam_spu_run(r->spu, npc);
}

/* MFC_CMDStatus: what a read answers, and what it does unless `look`. */
static uint32_t enqueue(spu_regs *r, bool look)
{
    if (look)
        return 0;
    const uint32_t why = (uam_spu_mfc_proxy_free(r->mfc) ? 0 : 2) | (r->s.step != PARAMS);
    r->s.step = 0;
    if (why)
        return why;
    const uint32_t *p = r->s.param;
    const uam_spu_mfc_command c = {
        .lsa = p[0], .ea = (uint64_t)p[1] << 32 | p[2], .size = p[3] >> 16, .tag = p[3] & 0xFFFF,
        .class_id = (uint16_t)(p[4] >> 16), .opcode = (uint16_t)p[4],
    };
    uam_spu_mfc_proxy(r->mfc, &c);
    return 0;
}

static uam_status reg_read(spu_regs *r, uint64_t off, uint32_t *v, bool look)
{
    const bool running = uam_spu_status(r->spu) & UAM_SPU_STATUS_RUNNING;
    *v = 0;
    switch (off) {
    case R_MSSYNC:       return UAM_OK;   /* no transfer is ever half done */
    case R_LSA: case R_EAH: case R_EAL: case R_SIZE_TAG: *v = r->s.param[(off - R_LSA) / 4]; return UAM_OK;
    case R_CLASS_CMD:    *v = enqueue(r, look); return UAM_OK;
    case R_QSTATUS: {
        const unsigned room = uam_spu_mfc_proxy_free(r->mfc);
        *v = room | (room == r->proxy_room ? UINT32_C(1) << 31 : 0);
        return UAM_OK;
    }
    case R_QUERY_TYPE:   *v = r->s.query_type; return UAM_OK;
    case R_QUERY_MASK:   *v = r->s.query_mask; return UAM_OK;
    case R_TAG_STATUS:   *v = ~uam_spu_mfc_proxy_tags(r->mfc) & r->s.query_mask; return UAM_OK;
    case R_OUT_MBOX:     if (look) return UAM_ERR_INVALID; uam_spu_outbox_get(r->spu, v); return UAM_OK;
    case R_IN_MBOX:      return UAM_OK;
    case R_MBOX_STAT:    *v = uam_spu_mailbox_status(r->spu); return UAM_OK;
    case R_RUN_CNTL:     *v = r->s.run_cntl; return UAM_OK;
    case R_STATUS:       *v = uam_spu_status(r->spu); return UAM_OK;
    case R_NPC:          *v = running ? 0 : r->s.npc_set ? r->s.npc : uam_spu_next_pc(r->spu); return UAM_OK;
    case R_SIGNAL_1:     *v = uam_spu_signal_value(r->spu, 1); return UAM_OK;
    case R_SIGNAL_2:     *v = uam_spu_signal_value(r->spu, 2); return UAM_OK;
    case R_INT_STATUS:   *v = r->s.status; return UAM_OK;
    case R_INT_MASK:     *v = r->s.mask; return UAM_OK;
    case R_INT_MBOX:     if (look) return UAM_ERR_INVALID; uam_spu_outbox_intr_get(r->spu, v); return UAM_OK;
    case R_MODE:         *v = r->s.mode; return UAM_OK;
    case R_MFC:          *v = uam_spu_mfc_fault_of(r->mfc).command.opcode; return UAM_OK;
    default:             return UAM_ERR_FAULT;
    }
}

static uam_status regs_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    uint32_t v;
    const uam_status st = size == 4 ? reg_read(to_regs(d), off, &v, false) : UAM_ERR_FAULT;
    *val = st == UAM_OK ? v : 0;
    return st;
}

static uam_status regs_peek(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    uint32_t v;
    const uam_status st = size == 4 ? reg_read(to_regs(d), off, &v, true) : UAM_ERR_INVALID;
    *val = st == UAM_OK ? v : 0;
    return st;
}

static uam_status regs_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    spu_regs *r = to_regs(d);
    const uint32_t v = (uint32_t)val;
    if (size != 4)
        return UAM_ERR_FAULT;
    switch (off) {
    case R_LSA: case R_EAH: case R_EAL: case R_SIZE_TAG: case R_CLASS_CMD: {
        const uint32_t i = (uint32_t)(off - R_LSA) / 4;
        r->s.param[i] = v;
        r->s.step = !i || r->s.step == i ? i + 1 : 0;
        return UAM_OK;
    }
    case R_QUERY_TYPE:   r->s.query_type = (v & 3) == 3 ? 0 : v & 3; query(r); return UAM_OK;
    case R_QUERY_MASK:   r->s.query_mask = v; query(r); return UAM_OK;
    case R_IN_MBOX:      uam_spu_inbox_put(r->spu, v); return UAM_OK;   /* a full one: dropped */
    case R_RUN_CNTL:
        if (v & 2)
            return UAM_OK;   /* isolation: not present, ignored (8.5.1) */
        r->s.run_cntl = v & 1;
        if (v & 1)
            start(r);
        else
            uam_spu_request_stop(r->spu);
        return UAM_OK;
    case R_NPC:
        if (!(uam_spu_status(r->spu) & UAM_SPU_STATUS_RUNNING)) {
            r->s.npc = v & (uam_spu_config_of(r->spu)->ls_size - 1) & ~UINT32_C(2);
            r->s.npc_set = 1;
        }
        return UAM_OK;
    case R_SIGNAL_1:     uam_spu_signal(r->spu, 1, v); return UAM_OK;
    case R_SIGNAL_2:     uam_spu_signal(r->spu, 2, v); return UAM_OK;
    case R_INT_STATUS:   r->s.status &= ~v; happened(r, 0); return UAM_OK;
    case R_INT_MASK:     r->s.mask = v; line_up(r); return UAM_OK;
    case R_MODE:
        r->s.mode = v & 7;
        uam_spu_set_single_step(r->spu, v & 1);
        uam_spu_set_signal_modes(r->spu, (v & 2 ? UAM_SPU_SIGNAL_OR_1 : 0) | (v & 4 ? UAM_SPU_SIGNAL_OR_2 : 0));
        return UAM_OK;
    case R_MFC:
        if (v & 4)
            uam_spu_mfc_purge(r->mfc);
        else if (v & 3)
            uam_spu_mfc_restart(r->mfc, v & 2);
        query(r);
        return UAM_OK;
    case R_MSSYNC: case R_QSTATUS: case R_TAG_STATUS: case R_OUT_MBOX: case R_MBOX_STAT: case R_STATUS:
    case R_INT_MBOX:
        return UAM_OK;
    default:
        return UAM_ERR_FAULT;
    }
}

/* ---- what the SPU and its MFC tell ---- */

static void on_stopped(void *ctx, uint64_t status)
{
    happened(ctx, (status & UAM_SPU_STATUS_STOPPED ? INT_S : 0)
                  | (status & (UAM_SPU_STATUS_HALTED | UAM_SPU_STATUS_STEPPED) ? INT_H : 0)
                  | (status & (UAM_SPU_STATUS_INVALID | UAM_SPU_STATUS_CHANNEL) ? INT_SE : 0));
}
static void on_mailbox(void *ctx, uint64_t count) { (void)count; happened(ctx, 0); }
static void on_proxy(void *ctx, uint64_t tag) { (void)tag; query(ctx); }
static void on_start(void *ctx, uint64_t tag) { (void)tag; spu_regs *r = ctx; r->s.run_cntl = 1; start(r); }
static void on_error(void *ctx, uint64_t error)
{
    happened(ctx, error == UAM_SPU_MFC_BAD_OPCODE || error == UAM_SPU_MFC_BAD_TAG ? INT_C
                  : error == UAM_SPU_MFC_NO_STORAGE ? INT_MF : INT_A);
}

static const uam_port_notify_ops stopped_ops = { .notify = on_stopped }, mailbox_ops = { .notify = on_mailbox },
    proxy_ops = { .notify = on_proxy }, start_ops = { .notify = on_start }, error_ops = { .notify = on_error };

/* ---- the device ---- */

static void regs_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    spu_regs *r = to_regs(uam_device_of(b));
    memset(&r->s, 0, sizeof(r->s));
    r->s.status = INT_B;   /* the mailboxes are empty after a reset */
    line_up(r);
}

static void regs_save(uam_brick *b, uam_state_writer *w)
{
    const spu_regs *r = to_regs(uam_device_of(b));
    const uint32_t *v = (const uint32_t *)&r->s;
    for (unsigned i = 0; i < sizeof(r->s) / 4; i++)
        uam_state_put_u32(w, v[i]);
    uam_state_put_signal(w, &r->irq);
}

static void regs_restore(uam_brick *b, uam_state_reader *rd)
{
    spu_regs *r = to_regs(uam_device_of(b));
    uint32_t *v = (uint32_t *)&r->s;
    for (unsigned i = 0; i < sizeof(r->s) / 4; i++)
        v[i] = uam_state_get_u32(rd);
    uam_state_get_signal(rd, &r->irq);
}

static void regs_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const spu_regs *r = to_regs(uam_device_of(b));
    char t[128];
    snprintf(t, sizeof(t), "status 0x%08" PRIx32 " mailboxes 0x%06" PRIx32 "; interrupts 0x%04" PRIx32
             " of 0x%04" PRIx32 "; query %" PRIu32 " of 0x%08" PRIx32, uam_spu_status(r->spu),
             uam_spu_mailbox_status(r->spu), r->s.status, r->s.mask, r->s.query_type, r->s.query_mask);
    line(ctx, t);
}

static const uam_device_ops regs_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,spu-test-regs", .reset = regs_reset, .save = regs_save,
               .restore = regs_restore, .describe = regs_describe },
    .endian = UAM_ACC_BE, .impl_max = 4, .read = regs_read, .write = regs_write, .peek = regs_peek,
};

/* ---- the board ------------------------------------------------------------------------------ */

static uam_status join(uam_brick *need, const char *need_end, uam_brick *offer, const char *offer_end)
{
    return uam_port_join(uam_port_of(need, need_end), uam_port_of(offer, offer_end));
}

static uam_status add_spu(uam_machine *m, unsigned i, unsigned n, uint32_t delay, uam_brick *irq)
{
    char name[4][16];
    snprintf(name[0], sizeof(name[0]), "spu%u", i);
    snprintf(name[1], sizeof(name[1]), "ls%u", i);
    snprintf(name[2], sizeof(name[2]), "mfc%u", i);
    snprintf(name[3], sizeof(name[3]), "regs%u", i);
    uam_space *main = uam_machine_space(m);
    uam_hart *spu = uam_machine_add_hart(m, name[0], &uam_isa_spu);
    uam_space *ls = spu ? uam_space_new(m, name[1]) : NULL;
    if (!ls)
        return UAM_ERR_INVALID;
    uam_spu_config model = uam_spu_base;
    model.name = "ppc64-spu-test";
    model.start_stopped = model.abi_start = true;
    model.args[0] = i;
    model.args[1] = n;
    uam_hart_set_reset_pc(spu, 0);
    const uam_spu_mfc_config c = { .local = ls, .main = main, .local_size = model.ls_size, .delay = delay };
    uam_status st;
    if ((st = uam_spu_configure(spu, &model)) != UAM_OK || (st = uam_hart_set_space(spu, ls)) != UAM_OK
        || (st = uam_space_map_ram(ls, name[1], 0, model.ls_size)) != UAM_OK
        || (st = uam_space_map_shared(main, name[1], SPU_BASE(i), model.ls_size, ls, name[1], NULL)) != UAM_OK)
        return st;
    uam_device *mfc = uam_spu_mfc_create(m, name[2], &c);
    spu_regs *r = mfc ? uam_device_new(m, name[3], sizeof(*r), &regs_ops) : NULL;
    if (!r)
        return UAM_ERR_INVALID;
    r->spu = spu;
    r->mfc = mfc;
    r->proxy_room = uam_spu_mfc_proxy_free(mfc);
    uam_signal_init(&r->irq);
    uam_brick *b = &r->dev.brick, *h = uam_hart_brick(spu), *k = &mfc->brick;
    uam_line_out(b, "irq", &r->irq);
    uam_port_offer_notify(b, "stopped", &stopped_ops, r);
    uam_port_offer_notify(b, "inbox", &mailbox_ops, r);
    uam_port_offer_notify(b, "outbox-intr", &mailbox_ops, r);
    uam_port_offer_notify(b, "error", &error_ops, r);
    uam_port_offer_notify(b, "proxy", &proxy_ops, r);
    uam_port_offer_notify(b, "start", &start_ops, r);
    if ((st = join(h, "mfc", k, "mfc")) != UAM_OK || (st = join(k, "events", h, "events")) != UAM_OK
        || (st = join(h, "stopped", b, "stopped")) != UAM_OK || (st = join(h, "inbox-read", b, "inbox")) != UAM_OK
        || (st = join(h, "outbox-intr-written", b, "outbox-intr")) != UAM_OK
        || (st = join(k, "error", b, "error")) != UAM_OK || (st = join(k, "proxy", b, "proxy")) != UAM_OK
        || (st = join(k, "start", b, "start")) != UAM_OK)
        return st;
    st = uam_space_map_device(main, &r->dev, SPU_BASE(i) + REGS_OFFSET, REGS_SIZE, NULL);
    return st != UAM_OK ? st : uam_wire(uam_line_of(b, "irq"), uam_line_of(irq, "in"));
}

static bool number_option(const uam_board_config *cfg, const char *key, unsigned lo, unsigned hi, unsigned preset,
                          unsigned *n)
{
    const char *v = uam_board_config_option(cfg, key);
    char *end = NULL;
    const unsigned long k = v ? strtoul(v, &end, 0) : preset;
    if (v && (*end || end == v || k < lo || k > hi)) {
        uam_log(UAM_LOG_ERROR, "ppc64-spu-test", "%s=%s: %u..%u", key, v, lo, hi);
        return false;
    }
    *n = (unsigned)k;
    return true;
}

/* The machine `name`; `twin`: one of -o twice=1's. */
static uam_status one_machine(uam_world *w, const uam_board_config *cfg, const char *name, bool twin)
{
    unsigned cpus, spus, delay;
    if (!number_option(cfg, "cpus", 1, 8, 1, &cpus) || !number_option(cfg, "spus", 1, 8, 2, &spus)
        || !number_option(cfg, "delay", 0, 1000000000, 0, &delay))
        return UAM_ERR_INVALID;
    uam_machine *m = uam_machine_new(w, name);
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_ppc64, cpus);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "ppc64-spu-test");
    uam_machine_set_reset_pc(m, ENTRY);
    char path[64];
    snprintf(path, sizeof(path), "/%s.console", name);
    uam_space *space = uam_machine_space(m);
    uam_device *uart = uam_uart16550_create(m, "uart0", twin ? uam_brick_chardev(uam_world_find(w, path)) : cfg->console);
    uam_device *test = uam_test_finisher_create(m, "test");
    uam_brick *irq = uam_wire_or(m, "spu-irq");
    if (!uart || !test || !irq)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_ram(space, "ram", 0, cfg->ram_size ? cfg->ram_size : RAM_SIZE)) != UAM_OK
        || (st = uam_space_map_device(space, uart, UART_BASE, 8, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, test, TEST_BASE, 0x10, NULL)) != UAM_OK
        || (st = join(&test->brick, "finish", uam_machine_stops(m), "status")) != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", "hart0:int0")) != UAM_OK
        || (st = uam_wire_named(m, "spu-irq:out", "hart0:int1")) != UAM_OK
        || (st = uam_board_add_uart_input(m, "uart0", uart)) != UAM_OK)
        return st;
    for (unsigned i = 0; st == UAM_OK && i < spus; i++)
        st = add_spu(m, i, spus, delay, irq);
    if (st == UAM_OK && twin) {
        const char *image = uam_board_config_image(cfg, name);
        uam_image_info info;
        if (!image) {
            uam_log(UAM_LOG_ERROR, "ppc64-spu-test", "machine %s's image: --image %s=PATH", name, name);
            return UAM_ERR_INVALID;
        }
        if ((st = uam_machine_add_image(m, uam_machine_hart(m, 0), image, 0, &info)) == UAM_OK)
            for (unsigned i = 0; i < cpus; i++)
                uam_hart_set_reset_pc(uam_machine_hart(m, i), info.entry);
    }
    return st != UAM_OK ? st : uam_board_clock_option(m, cfg);
}

static uam_status ppc64_spu_test_build(uam_world *w, const uam_board_config *cfg)
{
    unsigned twice;
    if (!number_option(cfg, "twice", 0, 1, 0, &twice))
        return UAM_ERR_INVALID;
    if (!twice)
        return one_machine(w, cfg, "main", false);
    const uam_status st = one_machine(w, cfg, "a", true);
    return st != UAM_OK ? st : one_machine(w, cfg, "b", true);
}

const uam_board test_board_ppc64_spu = {
    .name = "ppc64-spu-test",
    .description = "64-bit PowerPC harts and SPUs with memory flow controllers in one machine (-o cpus=N, "
                   "-o spus=N, -o delay=N, -o clock=insn|unit; -o twice=1: two such machines a and b, --image "
                   "a=PATH and b=PATH; tests only)",
    .build = ppc64_spu_test_build,
};
