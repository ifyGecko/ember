/*
 * spu_mfc.c - The memory flow controller of an SPU (uam/dev/spu_mfc.h).
 *
 * Semantics from the CBEA, Version 1.02: 7 (commands), 9.1 to 9.4 and 9.10 (channels), 9.12
 * (events). Both queues are one array in the order given, each command with its due time.
 * run() does the first command that is due and that nothing before it holds back, again and
 * again; a timer brings it back for those not due yet. Whatever a transfer sets off (a
 * device's register, a notice) may give a proxy command, purge or restart: run() is not
 * entered twice, and looks at the queue anew after each command.
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "uam/clock.h"
#include "uam/dev/spu_mfc.h"
#include "uam/dma_map.h"

enum { MAX_TRANSFER = 0x4000, LINE = UAM_SPU_MFC_LINE,
       PIECES = MAX_TRANSFER / LINE + 1 };   /* the most a transfer has: every line its own */

/* channels */
enum { CH_MSSYNC = 9, CH_RD_TAG_MASK = 12, CH_LSA = 16, CH_EAH, CH_EAL, CH_SIZE, CH_TAG, CH_CMD,
       CH_WR_TAG_MASK, CH_TAG_UPDATE, CH_TAG_STAT, CH_STALL_STAT, CH_STALL_ACK, CH_ATOMIC_STAT };

/* opcodes; a get's or a put's modifiers are bits of it */
enum { OP_PUT = 0x20, OP_GET = 0x40, M_BARRIER = 0x01, M_FENCE = 0x02, M_LIST = 0x04, M_START = 0x08,
       M_RESULT = 0x10,
       OP_SDCRT = 0x80, OP_SDCRTST = 0x81, OP_SDCRZ = 0x89, OP_SDCRST = 0x8D, OP_SDCRF = 0x8F,
       OP_SNDSIG = 0xA0, OP_PUTLLUC = 0xB0, OP_PUTLLC = 0xB4, OP_PUTQLLUC = 0xB8,
       OP_BARRIER = 0xC0, OP_MFCEIEIO = 0xC8, OP_MFCSYNC = 0xCC, OP_GETLLAR = 0xD0 };

/* channel 27 */
enum { ATOMIC_PUTLLC_FAILED = 1, ATOMIC_PUTLLUC = 2, ATOMIC_GETLLAR = 4 };

typedef enum { TAGS_NONE, TAGS_ANY, TAGS_ALL } tag_wait;

/* What a command is. */
typedef enum { K_BAD, K_GET, K_PUT, K_SIGNAL, K_ZERO, K_HINT, K_ORDER, K_ATOMIC, K_PUTQ } cmd_kind;
enum { F_AFTER = 1,    /* waits for the earlier ones of its tag */
       F_BEFORE = 2,   /* and the later ones of its tag wait for it */
       F_LIST = 4, F_START = 8, F_GLOBAL = 16 /* both, for every tag */ };

typedef struct mfc_entry {
    uam_spu_mfc_command c;
    uint64_t due;
    bool     proxy;
    bool     stalled;
    bool     refused;    /* the one the queues stand still for */
} mfc_entry;

typedef struct spu_mfc {
    uam_device          dev;
    uam_spu_mfc_config  cfg;
    uam_clock          *clock;
    uam_timer           timer;
    uam_spu_port_events_ref events;
    uam_port_notify_ref on_error, on_proxy, on_start;
    uam_port_dma_map_ref map;

    /* the parameter channels: a command takes them */
    uint32_t lsa, eah, eal, size, tag;
    uint32_t tag_mask, tag_stat, stall_stat, atomic_stat;
    bool     tag_count, atomic_count;    /* channels 24 and 27; 25's count is stall_stat != 0 */
    tag_wait wait;

    mfc_entry q[2 * UAM_SPU_MFC_QUEUE_MAX];
    unsigned  n, n_spu;                  /* commands in q; of them the SPU's */
    uam_spu_mfc_error error;
    uam_dma_miss miss;                   /* where, while error is UAM_SPU_MFC_NO_TRANSLATION */

    bool     held;                       /* a reservation, of the line at `line` (of `main`) */
    uint64_t line;

    /* not state */
    bool     running;                    /* run() is on the stack */
    unsigned epoch;                      /* counts purges, for a command one happens in */
    int      watch;                      /* > 0: harts' stores to watch_line are watched */
    uint64_t watch_line;
    uint8_t  buf[MAX_TRANSFER + LINE];
} spu_mfc;

static spu_mfc *to_mfc(const uam_device *d) { return UAM_CONTAINER_OF(d, spu_mfc, dev); }
static spu_mfc *of_brick(uam_brick *b) { return to_mfc(uam_device_of(b)); }

static void raise(spu_mfc *k, uint32_t events) { uam_spu_call_events(&k->events, events); }

static cmd_kind kind_of(uint32_t op, unsigned *flags)
{
    const unsigned order = (op & M_BARRIER ? F_AFTER | F_BEFORE : 0) | (op & M_FENCE ? F_AFTER : 0);
    *flags = 0;
    if ((op & ~UINT32_C(0x1F)) == OP_PUT || (op & ~UINT32_C(0x0F)) == OP_GET) {
        if ((op & 3) == 3 || ((op & M_START) && (op & (M_LIST | M_RESULT))))
            return K_BAD;
        *flags = order | (op & M_LIST ? F_LIST : 0) | (op & M_START ? F_START : 0);
        return (op & OP_GET) ? K_GET : K_PUT;
    }
    switch (op) {
    case OP_SNDSIG: case OP_SNDSIG | M_BARRIER: case OP_SNDSIG | M_FENCE:
        *flags = order;
        return K_SIGNAL;
    case OP_SDCRZ:
        *flags = F_AFTER | F_BEFORE;
        return K_ZERO;
    case OP_SDCRT: case OP_SDCRTST: case OP_SDCRST: case OP_SDCRF:
        *flags = F_AFTER | F_BEFORE;
        return K_HINT;
    case OP_MFCEIEIO: case OP_MFCSYNC:   /* what was done is seen by everything already */
        *flags = F_AFTER | F_BEFORE;
        return K_ORDER;
    case OP_BARRIER:
        *flags = F_GLOBAL;
        return K_ORDER;
    case OP_GETLLAR: case OP_PUTLLC: case OP_PUTLLUC:
        return K_ATOMIC;
    case OP_PUTQLLUC:
        *flags = F_AFTER;
        return K_PUTQ;
    default:
        return K_BAD;
    }
}

/* ---- the tag status (9.3) --------------------------------------------------------------- */

static uint32_t tags_in(const spu_mfc *k, bool proxy)
{
    uint32_t t = 0;
    unsigned f;
    for (unsigned i = 0; i < k->n; i++)
        if (k->q[i].proxy == proxy && kind_of(k->q[i].c.opcode, &f) != K_ATOMIC)
            t |= UINT32_C(1) << (k->q[i].c.tag & 31);
    return t;
}

static void tag_post(spu_mfc *k, uint32_t v)
{
    const bool was = k->tag_count;
    k->wait = TAGS_NONE;
    k->tag_stat = v;
    k->tag_count = true;
    if (!was)
        raise(k, UAM_SPU_EVENT_TG);
}

/* A tag's last command may be done, or the mask or the condition is another. */
static void tag_check(spu_mfc *k)
{
    if (k->wait == TAGS_NONE)
        return;
    const uint32_t done = ~tags_in(k, false) & k->tag_mask;
    if (k->wait == TAGS_ANY ? done != 0 : done == k->tag_mask)
        tag_post(k, done);
}

static uam_spu_channel_result tag_update(spu_mfc *k, uint32_t v)
{
    switch (v & 3) {
    case 0:
        tag_post(k, ~tags_in(k, false) & k->tag_mask);
        return UAM_SPU_CHANNEL_DONE;
    case 1: case 2:
        k->tag_count = false;
        k->wait = (v & 3) == 1 ? TAGS_ANY : TAGS_ALL;
        tag_check(k);
        return UAM_SPU_CHANNEL_DONE;
    default:
        return UAM_SPU_CHANNEL_INVALID;   /* reserved */
    }
}

/* ---- the reservation (7.8, 9.12.10) ------------------------------------------------------- */

static void lose(spu_mfc *k)
{
    if (k->held) {
        k->held = false;
        raise(k, UAM_SPU_EVENT_LR);
    }
}

/* A hart stored to the line watched. */
static void on_store(void *ctx, uint64_t addr, unsigned size, bool is_write, uint64_t val)
{
    (void)addr; (void)size; (void)is_write; (void)val;
    spu_mfc *k = ctx;
    if (k->watch_line == k->line)
        lose(k);
}

/* A device wrote main storage; this one's own transfers count for nothing. */
static void on_dma(void *ctx, const uam_access *acc, const uam_region *r, uint64_t addr, size_t len,
                   bool is_write, uam_status st)
{
    (void)r; (void)st;   /* one that failed may have written a part */
    spu_mfc *k = ctx;
    if (is_write && len && k->held && acc->master != &k->dev.brick
        && (addr - k->line < LINE || k->line - addr < len))
        lose(k);
}

/* Watch the line of the reservation. The watch stays when the reservation goes, for the next
 * one: a lock is taken at the same line again and again, and placing one costs every hart its
 * translations' links. */
static void watch(spu_mfc *k)
{
    if (k->watch > 0 && k->watch_line == k->line)
        return;
    if (k->watch > 0)
        uam_space_remove_watch(k->cfg.main, k->watch);
    k->watch_line = k->line;
    k->watch = uam_space_add_watch(k->cfg.main, k->line, LINE, UAM_WATCH_WRITE, on_store, k);
    if (k->watch <= 0)
        uam_log(UAM_LOG_ERROR, "spu-mfc", "%s: no memory to watch the reservation's line",
                uam_brick_name(&k->dev.brick));
}

/* ---- transfers ----------------------------------------------------------------------------- */

/* buf from or to the local store, whose addresses wrap. */
static uam_spu_mfc_error local_copy(spu_mfc *k, bool store, uint32_t lsa, uint32_t n)
{
    uint8_t *p = k->buf;
    while (n) {
        lsa &= k->cfg.local_size - 1;
        const uint32_t room = k->cfg.local_size - lsa, part = n < room ? n : room;
        const uam_status st = store ? uam_space_dma_write(k->cfg.local, &k->dev, lsa, p, part)
                                    : uam_space_dma_read(k->cfg.local, &k->dev, lsa, p, part);
        if (st != UAM_OK)
            return UAM_SPU_MFC_NO_STORAGE;
        lsa += part;
        p += part;
        n -= part;
    }
    return UAM_SPU_MFC_OK;
}

/* One access to the device at a, if one is there. */
static uam_status device_access(spu_mfc *k, bool store, uint64_t a, uint32_t n)
{
    uint64_t v = 0;
    if (store) {
        for (uint32_t i = 0; i < n; i++)
            v = v << 8 | k->buf[i];
        return uam_space_write(k->cfg.main, a, n, UAM_ACC_BE, v);
    }
    const uam_status st = uam_space_read(k->cfg.main, a, n, UAM_ACC_BE, &v);
    for (uint32_t i = 0; st == UAM_OK && i < n; i++)
        k->buf[i] = (uint8_t)(v >> 8 * (n - 1 - i));
    return st;
}

/* p, in buf, from or to main storage at a, an address of it. */
static inline uam_spu_mfc_error storage_copy(spu_mfc *k, bool store, uint64_t a, uint8_t *p, uint32_t n)
{
    const uam_region *r = n <= 8 ? uam_space_find(k->cfg.main, a) : NULL;
    const uam_region_kind at = r ? uam_region_info_of(r).kind : UAM_REGION_MMIO;
    uam_status st = UAM_ERR_FAULT;
    if (n > 8 || at != UAM_REGION_MMIO) {
        st = store ? uam_space_dma_write(k->cfg.main, &k->dev, a, p, n)
                   : uam_space_dma_read(k->cfg.main, &k->dev, a, p, n);
        if (store)
            uam_space_break_reservations(k->cfg.main, a, n);
    }
    if (st != UAM_OK && n <= 8 && at != UAM_REGION_RAM && at != UAM_REGION_ROM)
        st = device_access(k, store, a, n);
    return st == UAM_OK ? UAM_SPU_MFC_OK : UAM_SPU_MFC_NO_STORAGE;
}

/* Where [ea, ea + n) lies: all of it, before a byte of it moves. A line is in one piece. */
static uam_spu_mfc_error translate(spu_mfc *k, bool store, uint64_t ea, uint32_t n, uam_dma_piece *p,
                                   unsigned max, unsigned *np)
{
    const uam_dma_ask ask = { .addr = ea, .len = n, .write = store };
    return uam_dma_translate(&k->map, &k->dev, &ask, LINE, p, max, np, &k->miss) == UAM_OK
               ? UAM_SPU_MFC_OK : UAM_SPU_MFC_NO_TRANSLATION;
}

static __attribute__((noinline)) uam_spu_mfc_error mapped_copy(spu_mfc *k, bool store, uint64_t ea, uint32_t n)
{
    uam_dma_piece p[PIECES];
    unsigned np;
    uam_spu_mfc_error e = translate(k, store, ea, n, p, PIECES, &np);
    uint8_t *b = k->buf;
    for (unsigned i = 0; !e && i < np; b += p[i++].len)
        e = storage_copy(k, store, p[i].paddr, b, p[i].len);
    return e;
}

/* buf from or to effective addresses. */
static uam_spu_mfc_error main_copy(spu_mfc *k, bool store, uint64_t ea, uint32_t n)
{
    return uam_port_joined(&k->map.ref) ? mapped_copy(k, store, ea, n) : storage_copy(k, store, ea, k->buf, n);
}

static uam_spu_mfc_error check_size(uint32_t n)
{
    const bool right = n <= MAX_TRANSFER && (!(n & 15) || n == 1 || n == 2 || n == 4 || n == 8);
    return right ? UAM_SPU_MFC_OK : UAM_SPU_MFC_BAD_SIZE;
}

/* A get or a put of n bytes: the checks of Table 7-6, then the data. */
static uam_spu_mfc_error transfer(spu_mfc *k, bool put, uint32_t lsa, uint64_t ea, uint32_t n)
{
    uam_spu_mfc_error e = check_size(n);
    if (e)
        return e;
    if (!n)
        return UAM_SPU_MFC_OK;
    if (lsa & (n < 16 ? n - 1 : 15))
        return UAM_SPU_MFC_BAD_LSA;
    if ((lsa ^ ea) & 15)
        return UAM_SPU_MFC_BAD_EA;
    if (put) {
        e = local_copy(k, false, lsa, n);
        return e ? e : main_copy(k, true, ea, n);
    }
    e = main_copy(k, false, ea, n);
    return e ? e : local_copy(k, true, lsa, n);
}

/* The 128-byte line of the atomic commands; the addresses' low 7 bits do not count. */
static uam_spu_mfc_error line_at(spu_mfc *k, bool store, uint64_t ea, uint64_t *line)
{
    *line = ea & ~(uint64_t)(LINE - 1);
    if (!uam_port_joined(&k->map.ref))
        return UAM_SPU_MFC_OK;
    uam_dma_piece p = { .paddr = 0 };
    unsigned np;
    const uam_spu_mfc_error e = translate(k, store, *line, LINE, &p, 1, &np);
    *line = p.paddr;
    return e;
}

static uam_spu_mfc_error line_get(spu_mfc *k, uint64_t line, uint32_t lsa)
{
    const uam_spu_mfc_error e = storage_copy(k, false, line, k->buf, LINE);
    return e ? e : local_copy(k, true, lsa & ~(LINE - 1u), LINE);
}

static uam_spu_mfc_error line_put(spu_mfc *k, uint64_t line, uint32_t lsa)
{
    const uam_spu_mfc_error e = local_copy(k, false, lsa & ~(LINE - 1u), LINE);
    return e ? e : storage_copy(k, true, line, k->buf, LINE);
}

static uam_spu_mfc_error atomic(spu_mfc *k, const uam_spu_mfc_command *c)
{
    uint64_t line;
    uint32_t status = 0;
    uam_spu_mfc_error e = UAM_SPU_MFC_OK;
    switch (c->opcode) {
    case OP_GETLLAR:
        if ((e = line_at(k, false, c->ea, &line)) || (e = line_get(k, line, c->lsa)))
            return e;
        k->held = true;
        k->line = line;
        watch(k);
        status = ATOMIC_GETLLAR;
        break;
    case OP_PUTLLC:
        /* The reservation is the storage's: where the line lies now is what is compared. */
        if (k->held && (e = line_at(k, true, c->ea, &line)))
            return e;
        if (!k->held || k->line != line)
            status = ATOMIC_PUTLLC_FAILED;
        else if ((e = line_put(k, line, c->lsa)))
            return e;
        k->held = false;
        break;
    default:
        if ((e = line_at(k, true, c->ea, &line)) || (e = line_put(k, line, c->lsa)))
            return e;
        status = ATOMIC_PUTLLUC;
        break;
    }
    k->atomic_stat = status;
    k->atomic_count = true;
    raise(k, 0);
    return UAM_SPU_MFC_OK;
}

/* sdcrz: every data block the range touches. */
static uam_spu_mfc_error zero(spu_mfc *k, const uam_spu_mfc_command *c)
{
    if (c->size > MAX_TRANSFER)
        return UAM_SPU_MFC_BAD_SIZE;
    if (!c->size)
        return UAM_SPU_MFC_OK;
    const uint64_t first = c->ea & ~(uint64_t)(LINE - 1);
    const uint32_t n = ((uint32_t)(c->ea - first) + c->size + LINE - 1) & ~(LINE - 1u);
    memset(k->buf, 0, n);
    return main_copy(k, true, first, n);
}

/* ---- the queue ------------------------------------------------------------------------------ */

/* A list from where it is, until it ends, stalls or an element is refused. Each element moves
 * the command on: its size and addresses are what is left. */
static uam_spu_mfc_error list(spu_mfc *k, mfc_entry *e, bool put)
{
    uam_spu_mfc_command *c = &e->c;
    if (c->size > MAX_TRANSFER || (c->size & 7))
        return UAM_SPU_MFC_BAD_SIZE;
    if (c->list & 7)
        return UAM_SPU_MFC_BAD_LSA;
    const unsigned epoch = k->epoch;
    while (c->size) {
        uam_spu_mfc_error err = local_copy(k, false, c->list, 8);
        if (err)
            return err;
        uint32_t w[2] = { 0, 0 };
        for (unsigned i = 0; i < 8; i++)
            w[i / 4] = w[i / 4] << 8 | k->buf[i];
        const uint32_t n = w[0] & 0x7FFF;
        if (w[0] & 0x7FFF8000)
            return UAM_SPU_MFC_BAD_SIZE;
        if ((err = check_size(n)))
            return err;
        /* A small element's data has its address's place in the quadword. */
        const uint32_t lsa = n && n < 16 ? (c->lsa & ~15u) | (w[1] & 15) : c->lsa;
        if ((err = transfer(k, put, lsa, (c->ea & ~UINT64_C(0xFFFFFFFF)) | w[1], n)))
            return err;
        if (k->epoch != epoch)
            return UAM_SPU_MFC_OK;   /* purged by what the transfer reached */
        c->lsa = (lsa + n + 15) & ~15u;
        c->list += 8;
        c->size -= 8;
        if ((w[0] >> 31) && c->size) {   /* the last element's bit is ignored */
            const uint32_t was = k->stall_stat;
            e->stalled = true;
            k->stall_stat |= UINT32_C(1) << c->tag;
            if (!was)
                raise(k, UAM_SPU_EVENT_SN);
            return UAM_SPU_MFC_OK;
        }
    }
    return UAM_SPU_MFC_OK;
}

static uam_spu_mfc_error execute(spu_mfc *k, mfc_entry *e)
{
    unsigned f;
    const cmd_kind kind = kind_of(e->c.opcode, &f);
    if (kind == K_BAD || (e->proxy ? kind == K_ATOMIC || kind == K_PUTQ || (f & F_LIST) : (f & F_START) != 0))
        return UAM_SPU_MFC_BAD_OPCODE;
    if (kind == K_ATOMIC)
        return atomic(k, &e->c);
    if (e->c.tag > 31)
        return UAM_SPU_MFC_BAD_TAG;
    switch (kind) {
    case K_GET: case K_PUT:
        return f & F_LIST ? list(k, e, kind == K_PUT) : transfer(k, kind == K_PUT, e->c.lsa, e->c.ea, e->c.size);
    case K_SIGNAL:
        return e->c.size == 4 ? transfer(k, true, e->c.lsa, e->c.ea, 4) : UAM_SPU_MFC_BAD_SIZE;
    case K_ZERO: return zero(k, &e->c);
    case K_PUTQ: {
        uint64_t line;
        const uam_spu_mfc_error err = line_at(k, true, e->c.ea, &line);
        return err ? err : line_put(k, line, e->c.lsa);
    }
    default:     return UAM_SPU_MFC_OK;
    }
}

/* Does nothing before command i of its queue hold it back? */
static bool may_go(const spu_mfc *k, unsigned i)
{
    const mfc_entry *e = &k->q[i];
    unsigned f, g;
    if (e->stalled)
        return false;
    if (kind_of(e->c.opcode, &f) == K_ATOMIC)
        return true;
    for (unsigned j = 0; j < i; j++) {
        const mfc_entry *b = &k->q[j];
        if (b->proxy != e->proxy || kind_of(b->c.opcode, &g) == K_ATOMIC)
            continue;
        if (((f | g) & F_GLOBAL) || (b->c.tag == e->c.tag && ((f & F_AFTER) || (g & F_BEFORE))))
            return false;
    }
    return true;
}

/* Command i is done. */
static void complete(spu_mfc *k, unsigned i)
{
    const mfc_entry e = k->q[i];
    unsigned f;
    kind_of(e.c.opcode, &f);
    k->n--;
    memmove(&k->q[i], &k->q[i + 1], (k->n - i) * sizeof(k->q[0]));
    if (!e.proxy) {
        if (k->n_spu-- == k->cfg.queue)
            raise(k, UAM_SPU_EVENT_QV);
        tag_check(k);
        return;
    }
    if ((f & F_START) && uam_port_joined(&k->on_start.ref))
        uam_port_call_notify(&k->on_start, e.c.tag);
    if (uam_port_joined(&k->on_proxy.ref))
        uam_port_call_notify(&k->on_proxy, e.c.tag);
}

static void miss_text(const spu_mfc *k, char *t, size_t n)
{
    snprintf(t, n, " (%s at 0x%" PRIx64 ", code %" PRIu32 ")", k->miss.write ? "write" : "read", k->miss.addr,
             k->miss.fault);
}

static void refuse(spu_mfc *k, mfc_entry *e, uam_spu_mfc_error err)
{
    k->error = err;
    e->refused = true;
    if (uam_port_joined(&k->on_error.ref)) {
        uam_port_call_notify(&k->on_error, err);
        return;
    }
    char at[80] = "";
    if (err == UAM_SPU_MFC_NO_TRANSLATION)
        miss_text(k, at, sizeof(at));
    uam_log(UAM_LOG_WARN, "spu-mfc", "%s: command 0x%x (tag %" PRIu32 ", size 0x%" PRIx32 ", local 0x%" PRIx32
            ", effective 0x%" PRIx64 ") refused: %s%s; the queues stand still", uam_brick_name(&k->dev.brick),
            e->c.opcode, e->c.tag, e->c.size, e->c.lsa, e->c.ea, uam_spu_mfc_error_name(err), at);
}

static void run(spu_mfc *k)
{
    if (k->running || !k->clock)
        return;
    k->running = true;
    const uint64_t now = uam_clock_now(k->clock);
    unsigned i = 0;
    while (!k->error && i < k->n) {
        if (k->q[i].due > now || !may_go(k, i)) {
            i++;
            continue;
        }
        const unsigned epoch = k->epoch;
        const uam_spu_mfc_error err = execute(k, &k->q[i]);
        if (k->epoch == epoch) {   /* given commands go behind it: it is still command i */
            if (err)
                refuse(k, &k->q[i], err);
            else if (!k->q[i].stalled)
                complete(k, i);
        }
        i = 0;   /* one before it may have waited for it */
    }
    k->running = false;
    uint64_t next = UINT64_MAX;
    for (i = 0; !k->error && i < k->n; i++)
        if (k->q[i].due > now && k->q[i].due < next)
            next = k->q[i].due;
    if (next != UINT64_MAX)
        uam_clock_arm(k->clock, &k->timer, next);
    else
        uam_clock_cancel(k->clock, &k->timer);
}

static void fired(void *ctx) { run(ctx); }

static void give(spu_mfc *k, const uam_spu_mfc_command *c, bool proxy, uint32_t delay)
{
    k->q[k->n++] = (mfc_entry){ .c = *c, .proxy = proxy, .due = uam_clock_now(k->clock) + delay };
    k->n_spu += !proxy;
    run(k);
}

/* ---- the channels (9.1 to 9.4, 9.10) ---------------------------------------------------------- */

static void command(spu_mfc *k, uint32_t v)
{
    unsigned f;
    uam_spu_mfc_command c = { .opcode = (uint16_t)v, .class_id = (uint16_t)(v >> 16), .tag = k->tag,
                              .size = k->size, .lsa = k->lsa, .ea = (uint64_t)k->eah << 32 | k->eal };
    const cmd_kind kind = kind_of(c.opcode, &f);
    if (f & F_LIST) {
        c.list = k->eal;
        c.ea &= ~UINT64_C(0xFFFFFFFF);
    }
    k->lsa = k->eah = k->eal = k->size = k->tag = 0;   /* they do not persist */
    give(k, &c, false, kind == K_ATOMIC ? 0 : k->cfg.delay);
}

/* Every list of the tag that stands at a stall goes on. */
static void stall_ack(spu_mfc *k, uint32_t tag)
{
    for (unsigned i = 0; i < k->n; i++)
        if (k->q[i].stalled && k->q[i].c.tag == tag) {
            k->q[i].stalled = false;
            k->q[i].due = uam_clock_now(k->clock) + k->cfg.delay;
        }
    run(k);
}

static uint32_t ch_count(void *ctx, unsigned ch)
{
    const spu_mfc *k = ctx;
    switch (ch) {
    case CH_CMD:         return k->cfg.queue - k->n_spu;
    case CH_TAG_STAT:    return k->tag_count;
    case CH_STALL_STAT:  return k->stall_stat != 0;
    case CH_ATOMIC_STAT: return k->atomic_count;
    default:             return ch == CH_MSSYNC || ch == CH_RD_TAG_MASK || (ch >= CH_LSA && ch <= CH_ATOMIC_STAT);
    }
}

static uam_spu_channel_result ch_read(void *ctx, unsigned ch, uint32_t *v)
{
    spu_mfc *k = ctx;
    if (!ch_count(k, ch))
        return UAM_SPU_CHANNEL_BLOCK;
    switch (ch) {
    case CH_RD_TAG_MASK: *v = k->tag_mask; break;
    case CH_TAG_STAT:    *v = k->tag_stat; k->tag_count = false; break;
    case CH_STALL_STAT:  *v = k->stall_stat; k->stall_stat = 0; break;
    case CH_ATOMIC_STAT: *v = k->atomic_stat; k->atomic_stat = 0; k->atomic_count = false; break;
    default:             return UAM_SPU_CHANNEL_INVALID;
    }
    return UAM_SPU_CHANNEL_DONE;
}

static uam_spu_channel_result ch_write(void *ctx, unsigned ch, uint32_t v)
{
    spu_mfc *k = ctx;
    switch (ch) {
    case CH_MSSYNC: raise(k, UAM_SPU_EVENT_MS); break;   /* no transfer is ever half done */
    case CH_LSA:    k->lsa = v; break;
    case CH_EAH:    k->eah = v; break;
    case CH_EAL:    k->eal = v; break;
    case CH_SIZE:   k->size = v; break;
    case CH_TAG:    k->tag = v; break;
    case CH_CMD:
        if (k->n_spu >= k->cfg.queue)
            return UAM_SPU_CHANNEL_BLOCK;
        command(k, v);
        break;
    case CH_WR_TAG_MASK: k->tag_mask = v; tag_check(k); break;
    case CH_TAG_UPDATE:  return tag_update(k, v);
    case CH_STALL_ACK:   stall_ack(k, v & 31); break;
    default:             return UAM_SPU_CHANNEL_INVALID;
    }
    return UAM_SPU_CHANNEL_DONE;
}

static const uam_spu_port_channel_ops channel_ops = { .count = ch_count, .read = ch_read, .write = ch_write };

/* ---- the main processor's side ------------------------------------------------------------------ */

static unsigned proxies(const spu_mfc *k) { return k->n - k->n_spu; }

bool uam_spu_mfc_proxy(uam_device *dev, const uam_spu_mfc_command *cmd)
{
    spu_mfc *k = to_mfc(dev);
    if (!k->clock || proxies(k) >= k->cfg.proxy_queue)
        return false;
    uam_machine_note_changed(dev->brick.machine);
    give(k, cmd, true, k->cfg.delay);
    return true;
}

unsigned uam_spu_mfc_proxy_free(const uam_device *dev)
{
    const spu_mfc *k = to_mfc(dev);
    return k->cfg.proxy_queue - proxies(k);
}

uint32_t uam_spu_mfc_proxy_tags(const uam_device *dev) { return tags_in(to_mfc(dev), true); }

static unsigned refused_at(const spu_mfc *k)
{
    unsigned i = 0;
    while (i < k->n && !k->q[i].refused)
        i++;
    return i;
}

uam_spu_mfc_fault uam_spu_mfc_fault_of(const uam_device *dev)
{
    const spu_mfc *k = to_mfc(dev);
    const unsigned i = k->error ? refused_at(k) : k->n;
    if (i == k->n)
        return (uam_spu_mfc_fault){ 0 };
    uam_spu_mfc_fault f = { .error = k->error, .proxy = k->q[i].proxy, .command = k->q[i].c };
    if (k->error == UAM_SPU_MFC_NO_TRANSLATION) {
        f.addr = k->miss.addr;
        f.write = k->miss.write;
        f.code = k->miss.fault;
    }
    return f;
}

void uam_spu_mfc_restart(uam_device *dev, bool drop)
{
    spu_mfc *k = to_mfc(dev);
    if (!k->error)
        return;
    uam_machine_note_changed(dev->brick.machine);
    const unsigned i = refused_at(k);
    k->error = UAM_SPU_MFC_OK;
    if (i < k->n) {
        k->q[i].refused = false;
        if (drop)
            complete(k, i);
    }
    run(k);
}

static void forget(spu_mfc *k)
{
    k->n = k->n_spu = 0;
    k->error = UAM_SPU_MFC_OK;
    k->stall_stat = 0;
    k->epoch++;
    if (k->clock)
        uam_clock_cancel(k->clock, &k->timer);
}

void uam_spu_mfc_purge(uam_device *dev)
{
    spu_mfc *k = to_mfc(dev);
    const bool full = k->n_spu == k->cfg.queue;
    uam_machine_note_changed(dev->brick.machine);
    forget(k);
    if (full)
        raise(k, UAM_SPU_EVENT_QV);
    tag_check(k);
}

void uam_spu_mfc_break_reservation(uam_device *dev)
{
    uam_machine_note_changed(dev->brick.machine);
    lose(to_mfc(dev));
}

const char *uam_spu_mfc_error_name(uam_spu_mfc_error e)
{
    static const char *const names[] = { "none", "opcode", "tag", "size", "local store address",
                                         "effective address alignment", "no storage there",
                                         "no translation" };
    return (unsigned)e < UAM_ARRAY_LEN(names) ? names[e] : "?";
}

/* ---- the brick ------------------------------------------------------------------------------------ */

static void mfc_seal(uam_brick *b)
{
    spu_mfc *k = of_brick(b);
    k->clock = uam_device_clock(&k->dev);
    if (uam_space_add_dma_observer(k->cfg.main, on_dma, k) < 0)
        uam_log(UAM_LOG_ERROR, "spu-mfc", "%s: no memory to observe DMA", uam_brick_name(b));
}

static void mfc_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    spu_mfc *k = of_brick(b);
    forget(k);
    k->lsa = k->eah = k->eal = k->size = k->tag = 0;
    k->tag_mask = k->tag_stat = k->atomic_stat = 0;
    k->tag_count = k->atomic_count = k->held = false;
    k->wait = TAGS_NONE;
    k->line = 0;
}

static void mfc_destroy(uam_brick *b)
{
    spu_mfc *k = of_brick(b);
    if (k->clock)
        uam_clock_cancel(k->clock, &k->timer);
}

static void mfc_save(uam_brick *b, uam_state_writer *w)
{
    const spu_mfc *k = of_brick(b);
    const uint32_t v[] = { k->lsa, k->eah, k->eal, k->size, k->tag, k->tag_mask, k->tag_stat, k->stall_stat,
                           k->atomic_stat, k->tag_count, k->atomic_count, k->wait, k->error, k->held, k->n };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(v); i++)
        uam_state_put_u32(w, v[i]);
    uam_state_put_u64(w, k->line);
    for (unsigned i = 0; i < k->n; i++) {
        const mfc_entry *e = &k->q[i];
        uam_state_put_u16(w, e->c.opcode);
        uam_state_put_u16(w, e->c.class_id);
        uam_state_put_u32(w, e->c.tag);
        uam_state_put_u32(w, e->c.size);
        uam_state_put_u32(w, e->c.lsa);
        uam_state_put_u32(w, e->c.list);
        uam_state_put_u64(w, e->c.ea);
        uam_state_put_u64(w, e->due);
        uam_state_put_u8(w, (uint8_t)(e->proxy | e->stalled << 1 | e->refused << 2));
    }
    uam_state_put_timer(w, &k->timer);
    if (k->error == UAM_SPU_MFC_NO_TRANSLATION) {   /* no other record has them */
        uam_state_put_u64(w, k->miss.addr);
        uam_state_put_bool(w, k->miss.write);
        uam_state_put_u32(w, k->miss.fault);
    }
}

static void mfc_restore(uam_brick *b, uam_state_reader *r)
{
    spu_mfc *k = of_brick(b);
    uint32_t v[15];
    for (unsigned i = 0; i < UAM_ARRAY_LEN(v); i++)
        v[i] = uam_state_get_u32(r);
    const uint64_t line = uam_state_get_u64(r);
    if (v[14] > UAM_ARRAY_LEN(k->q) || v[11] > TAGS_ALL || v[12] > UAM_SPU_MFC_NO_TRANSLATION || (line & (LINE - 1)))
        uam_state_fail(r, "not a memory flow controller's state");
    if (!uam_state_ok(r))
        return;
    k->lsa = v[0]; k->eah = v[1]; k->eal = v[2]; k->size = v[3]; k->tag = v[4];
    k->tag_mask = v[5]; k->tag_stat = v[6]; k->stall_stat = v[7]; k->atomic_stat = v[8];
    k->tag_count = v[9] != 0; k->atomic_count = v[10] != 0;
    k->wait = (tag_wait)v[11];
    k->error = (uam_spu_mfc_error)v[12];
    k->held = v[13] != 0;
    k->line = line;
    k->n = v[14];
    k->n_spu = 0;
    for (unsigned i = 0; i < k->n; i++) {
        mfc_entry *e = &k->q[i];
        e->c.opcode = uam_state_get_u16(r);
        e->c.class_id = uam_state_get_u16(r);
        e->c.tag = uam_state_get_u32(r);
        e->c.size = uam_state_get_u32(r);
        e->c.lsa = uam_state_get_u32(r);
        e->c.list = uam_state_get_u32(r);
        e->c.ea = uam_state_get_u64(r);
        e->due = uam_state_get_u64(r);
        const uint8_t f = uam_state_get_u8(r);
        e->proxy = f & 1; e->stalled = (f >> 1) & 1; e->refused = (f >> 2) & 1;
        k->n_spu += !e->proxy;
    }
    if (k->n_spu > k->cfg.queue || proxies(k) > k->cfg.proxy_queue)
        uam_state_fail(r, "%u and %u commands queued, more than there is room for", k->n_spu, proxies(k));
    uam_state_get_timer(r, &k->timer);
    if (k->error == UAM_SPU_MFC_NO_TRANSLATION) {
        k->miss.addr = uam_state_get_u64(r);
        k->miss.write = uam_state_get_bool(r);
        k->miss.fault = uam_state_get_u32(r);
    }
    if (k->held)
        watch(k);
}

static void mfc_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const spu_mfc *k = of_brick(b);
    char t[240];
    snprintf(t, sizeof(t), "queued: %u of %u, proxy %u of %u; tag mask 0x%08" PRIx32 ", stalled lists 0x%08" PRIx32,
             k->n_spu, k->cfg.queue, proxies(k), k->cfg.proxy_queue, k->tag_mask, k->stall_stat);
    line(ctx, t);
    if (k->held) {
        snprintf(t, sizeof(t), "reservation: 0x%" PRIx64, k->line);
        line(ctx, t);
    }
    for (unsigned i = 0; i < k->n; i++) {
        const mfc_entry *e = &k->q[i];
        snprintf(t, sizeof(t), "%scommand 0x%02x tag %" PRIu32 " size 0x%" PRIx32 " local 0x%" PRIx32
                 " effective 0x%" PRIx64 " due %" PRIu64 "%s%s", e->proxy ? "proxy " : "", e->c.opcode, e->c.tag,
                 e->c.size, e->c.lsa, e->c.ea, e->due, e->stalled ? " stalled" : "", e->refused ? " refused: " : "");
        if (e->refused) {
            strncat(t, uam_spu_mfc_error_name(k->error), sizeof(t) - strlen(t) - 1);
            if (k->error == UAM_SPU_MFC_NO_TRANSLATION)
                miss_text(k, t + strlen(t), sizeof(t) - strlen(t));
        }
        line(ctx, t);
    }
}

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

static const uam_device_ops mfc_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,spu-mfc", .seal = mfc_seal, .reset = mfc_reset,
               .save = mfc_save, .restore = mfc_restore, .describe = mfc_describe, .destroy = mfc_destroy },
    .read = no_read, .write = no_write,
};

uam_device *uam_spu_mfc_create(uam_machine *m, const char *name, const uam_spu_mfc_config *cfg)
{
    uam_spu_mfc_config c = *cfg;
    c.local_size = c.local_size ? c.local_size : 0x40000;
    c.queue = c.queue ? c.queue : 16;
    c.proxy_queue = c.proxy_queue ? c.proxy_queue : 8;
    const char *wrong = !c.local || !c.main ? "no local store or main storage"
        : uam_brick_machine(uam_space_brick(c.local)) != m || uam_brick_machine(uam_space_brick(c.main)) != m
            ? "a space of another machine"
        : c.local_size < LINE || (c.local_size & (c.local_size - 1)) ? "the local store's size is no power of two"
        : c.queue > UAM_SPU_MFC_QUEUE_MAX || c.proxy_queue > UAM_SPU_MFC_QUEUE_MAX ? "a queue too long" : NULL;
    if (wrong) {
        uam_log(UAM_LOG_ERROR, "spu-mfc", "%s: %s", name, wrong);
        return NULL;
    }
    spu_mfc *k = uam_device_new(m, name, sizeof(*k), &mfc_ops);
    if (!k)
        return NULL;
    k->cfg = c;
    uam_timer_init(&k->timer, fired, k);
    uam_brick *b = &k->dev.brick;
    uam_spu_offer_channel(b, "mfc", &channel_ops, k);
    uam_spu_need_events(b, "events", &k->events, UAM_PORT_REQUIRED);
    uam_port_need_notify(b, "error", &k->on_error, 0);
    uam_port_need_notify(b, "proxy", &k->on_proxy, 0);
    uam_port_need_notify(b, "start", &k->on_start, 0);
    uam_port_need_dma_map(b, "map", &k->map, 0);
    return &k->dev;
}
