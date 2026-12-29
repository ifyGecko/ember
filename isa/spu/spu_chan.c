/*
 * spu_chan.c - The SPU's channels: rdch, wrch and rchcnt, the channels that belong to the
 * SPU itself (events, signals, decrementer, machine state, mailboxes) with their other
 * side, which a board or a device sees, and the ports to the others (uam/isa/spu_port.h).
 *
 * References are to the CBEA, Version 1.02, section 9 where nothing else is said.
 *
 * Waiting. An rdch or wrch on a channel whose count is 0 does nothing but note the channel
 * (stalled, stall_ch); a WAIT at the instruction itself follows. The run loop asks irq_wakeup
 * for a waiting hart whenever it looks at it, after every timer and in each of the hart's
 * turns, and that asks the count (spu_channel_stalled): once it is not 0, the instruction is
 * executed again. So a count that changes wakes the hart by itself, at the same tick in
 * every run, and nothing is kept outside the hart's state.
 *
 * Events. An event sets its bit in `pending` whatever the mask is, and an enabled one sets
 * the count of channel 0, which is a flag of its own: reading the channel clears it, and
 * neither an acknowledge nor a mask does (9.11.1 calls what then reads as 0 a phantom event).
 * That count is also the condition of bisled and of an interrupt (spu_system.c).
 *
 * The decrementer's event is set lazily (dec_sync), before anything looks at or changes the
 * events, and by a timer only while it would set the count of channel 0, which is all that
 * can be noticed without looking: while the hart runs, the event is enabled and the count
 * is 0.
 */
#include <string.h>

#include "spu.h"
#include "uam/machine.h"

const uam_port_type uam_spu_port_channel = { .name = "spu-channel" };
const uam_port_type uam_spu_port_events = { .name = "spu-events", .flags = UAM_PORT_MANY };

/* ---- the channel map (Table 9-2) ----------------------------------------------------- */

enum {
    CH_RdEventStat = 0, CH_WrEventMask = 1, CH_WrEventAck = 2, CH_RdSigNotify1 = 3, CH_RdSigNotify2 = 4,
    CH_WrDec = 7, CH_RdDec = 8, CH_RdEventMask = 11, CH_RdMachStat = 13, CH_WrSRR0 = 14, CH_RdSRR0 = 15,
    CH_WrOutMbox = 28, CH_RdInMbox = 29, CH_WrOutIntrMbox = 30,
};

enum { C_READ = 1, C_WRITE = 2, C_BLOCKS = 4, C_MFC = 8 };

static const uint8_t channel_map[] = {
    [CH_RdEventStat]   = C_READ | C_BLOCKS,
    [CH_WrEventMask]   = C_WRITE,
    [CH_WrEventAck]    = C_WRITE,
    [CH_RdSigNotify1]  = C_READ | C_BLOCKS,
    [CH_RdSigNotify2]  = C_READ | C_BLOCKS,
    [CH_WrDec]         = C_WRITE,
    [CH_RdDec]         = C_READ,
    [9]                = C_WRITE | C_BLOCKS | C_MFC,   /* MFC_WrMSSyncReq */
    [CH_RdEventMask]   = C_READ,
    [12]               = C_READ | C_MFC,               /* MFC_RdTagMask */
    [CH_RdMachStat]    = C_READ,
    [CH_WrSRR0]        = C_WRITE,
    [CH_RdSRR0]        = C_READ,
    [16]               = C_WRITE | C_MFC,              /* MFC_LSA */
    [17]               = C_WRITE | C_MFC,              /* MFC_EAH */
    [18]               = C_WRITE | C_MFC,              /* MFC_EAL */
    [19]               = C_WRITE | C_MFC,              /* MFC_Size */
    [20]               = C_WRITE | C_MFC,              /* MFC_TagID */
    [21]               = C_WRITE | C_BLOCKS | C_MFC,   /* MFC_Cmd, MFC_ClassID */
    [22]               = C_WRITE | C_MFC,              /* MFC_WrTagMask */
    [23]               = C_WRITE | C_BLOCKS | C_MFC,   /* MFC_WrTagUpdate */
    [24]               = C_READ | C_BLOCKS | C_MFC,    /* MFC_RdTagStat */
    [25]               = C_READ | C_BLOCKS | C_MFC,    /* MFC_RdListStallStat */
    [26]               = C_WRITE | C_MFC,              /* MFC_WrListStallAck */
    [27]               = C_READ | C_BLOCKS | C_MFC,    /* MFC_RdAtomicStat */
    [CH_WrOutMbox]     = C_WRITE | C_BLOCKS,
    [CH_RdInMbox]      = C_READ | C_BLOCKS,
    [CH_WrOutIntrMbox] = C_WRITE | C_BLOCKS,
};

/* 0: a reserved channel, which is the "channel" port's. */
static unsigned map_of(unsigned ch) { return ch < UAM_ARRAY_LEN(channel_map) ? channel_map[ch] : 0; }

/* The port that serves the channel, or NULL for one of the hart's own. */
static const uam_spu_port_channel_ref *port_of(const spu_state *s, unsigned ch)
{
    const unsigned map = map_of(ch);
    return !map ? &s->channel : map & C_MFC ? &s->mfc : NULL;
}

spu_access spu_channel_access(unsigned ch, bool write)
{
    const unsigned map = map_of(ch);
    if (!map)
        return SPU_ACCESS_ASK;
    if (!(map & (write ? C_WRITE : C_READ)))
        return SPU_ACCESS_INVALID;
    return map & (C_BLOCKS | C_MFC) ? SPU_ACCESS_ASK : SPU_ACCESS_DONE;
}

/* ---- events (9.11) and the decrementer (9.7) ------------------------------------------- */

static uint64_t ticks_now(uam_cpu *cpu)
{
    return cpu->clock ? uam_clock_now(cpu->clock) / spu_st(cpu)->cfg.dec_div : 0;
}

static uint32_t dec_now(uam_cpu *cpu)
{
    const spu_channels *c = &spu_st(cpu)->ch;
    return c->dec_running ? c->dec - (uint32_t)(ticks_now(cpu) - c->dec_base) : c->dec;
}

static void happen(spu_channels *c, uint32_t events)
{
    c->pending |= events;
    if (events & c->mask)
        c->event_count = true;
}

/* Set the decrementer event if its time has come: a value v goes from 0 to all ones, and its
 * most significant bit from 0 to 1, v + 1 ticks on, and again every 2^32. */
static void dec_sync(uam_cpu *cpu)
{
    spu_channels *c = &spu_st(cpu)->ch;
    const uint64_t now = ticks_now(cpu);
    if (c->dec_running && now >= c->dec_next) {
        c->dec_next += (((now - c->dec_next) >> 32) + 1) << 32;
        happen(c, UAM_SPU_EVENT_TM);
    }
}

/* After a change of the events, the decrementer or whether the hart runs. */
void spu_channels_update(uam_cpu *cpu)
{
    spu_state *s = spu_st(cpu);
    const spu_channels *c = &s->ch;
    if (cpu->clock)
        dec_sync(cpu);
    if (s->running && s->int_enable && c->event_count)
        uam_cpu_request_exit(cpu);   /* an interrupt, at the next instruction */
    if (!cpu->clock)
        return;
    if (s->running && c->dec_running && (c->mask & UAM_SPU_EVENT_TM) && !c->event_count
        && c->dec_next <= UAM_SCHED_TIME_MAX / s->cfg.dec_div)
        uam_clock_arm(cpu->clock, &s->dec_timer, c->dec_next * s->cfg.dec_div);
    else
        uam_clock_cancel(cpu->clock, &s->dec_timer);
}

static void dec_fire(void *ctx) { spu_channels_update(ctx); }

static void raise_events(uam_cpu *cpu, uint32_t events)
{
    dec_sync(cpu);
    happen(&spu_st(cpu)->ch, events & UAM_SPU_EVENTS);
    spu_channels_update(cpu);
}

/* Loading a value whose most significant bit is 1 where the decrementer's was 0 is an event
 * too (9.7.1). */
static void dec_write(uam_cpu *cpu, uint32_t v)
{
    spu_channels *c = &spu_st(cpu)->ch;
    dec_sync(cpu);
    if (~dec_now(cpu) & v & UINT32_C(0x80000000))
        happen(c, UAM_SPU_EVENT_TM);
    c->dec = v;
    c->dec_base = ticks_now(cpu);
    c->dec_next = c->dec_base + v + 1;
    c->dec_running = true;
    spu_channels_update(cpu);
}

static uint32_t event_status(uam_cpu *cpu)
{
    spu_channels *c = &spu_st(cpu)->ch;
    dec_sync(cpu);
    const uint32_t v = c->pending & c->mask;
    c->event_count = false;
    spu_channels_update(cpu);
    return v;
}

static void event_mask(uam_cpu *cpu, uint32_t mask)
{
    spu_channels *c = &spu_st(cpu)->ch;
    dec_sync(cpu);
    c->mask = mask;
    if (c->pending & mask)
        c->event_count = true;
    spu_channels_update(cpu);
}

/* Acknowledging the decrementer's event while it is masked stops the decrementer, whether it
 * was pending or not (9.11.4). */
static void event_ack(uam_cpu *cpu, uint32_t events)
{
    spu_channels *c = &spu_st(cpu)->ch;
    dec_sync(cpu);
    c->pending &= ~events;
    if (c->pending & c->mask)
        c->event_count = true;
    if (events & ~c->mask & UAM_SPU_EVENT_TM) {
        c->dec = dec_now(cpu);
        c->dec_running = false;
    }
    spu_channels_update(cpu);
}

/* ---- mailboxes (9.5) --------------------------------------------------------------------- */

static bool mailbox_put(spu_mailbox *m, uint32_t depth, uint32_t v)
{
    if (m->n >= depth)
        return false;
    m->slot[(m->first + m->n++) % UAM_SPU_MAILBOX_MAX] = v;
    return true;
}

static bool mailbox_get(spu_mailbox *m, uint32_t *v)
{
    if (!m->n)
        return false;
    *v = m->slot[m->first];
    m->first = (m->first + 1) % UAM_SPU_MAILBOX_MAX;
    m->n--;
    return true;
}

static void tell(const uam_port_notify_ref *r, uint64_t arg)
{
    if (uam_port_joined(&r->ref))
        uam_port_call_notify(r, arg);
}

/* ---- the instructions --------------------------------------------------------------------- */

static uint32_t channel_count(uam_cpu *cpu, unsigned ch)
{
    const spu_state *s = spu_st(cpu);
    const spu_channels *c = &s->ch;
    const uam_spu_port_channel_ref *p = port_of(s, ch);
    if (p)
        return uam_port_joined(&p->ref) ? uam_spu_channel_ops(p)->count(p->ref.ctx, ch) : 0;
    switch (ch) {
    case CH_RdEventStat:   return c->event_count;
    case CH_RdSigNotify1:  return c->sig[0].count;
    case CH_RdSigNotify2:  return c->sig[1].count;
    case CH_WrOutMbox:     return s->cfg.outbox - c->outbox.n;
    case CH_RdInMbox:      return c->inbox.n;
    case CH_WrOutIntrMbox: return s->cfg.outbox_intr - c->outbox_intr.n;
    default:               return 1;   /* one that never blocks */
    }
}

static uam_spu_channel_result channel_read(uam_cpu *cpu, unsigned ch, uint32_t *v)
{
    spu_state *s = spu_st(cpu);
    spu_channels *c = &s->ch;
    const uam_spu_port_channel_ref *p = port_of(s, ch);
    if (p)
        return uam_port_joined(&p->ref) ? uam_spu_channel_ops(p)->read(p->ref.ctx, ch, v)
                                        : UAM_SPU_CHANNEL_INVALID;
    if (!channel_count(cpu, ch))
        return UAM_SPU_CHANNEL_BLOCK;
    switch (ch) {
    case CH_RdEventStat: *v = event_status(cpu); break;
    case CH_RdSigNotify1:
    case CH_RdSigNotify2: {
        const unsigned k = ch - CH_RdSigNotify1;
        *v = c->sig[k].value;
        c->sig[k].value = 0;
        c->sig[k].count = false;
        break;
    }
    case CH_RdDec:       *v = dec_now(cpu); break;
    case CH_RdEventMask: *v = c->mask; break;
    case CH_RdMachStat:  *v = s->int_enable; break;   /* never isolated */
    case CH_RdSRR0:      *v = s->srr0; break;
    case CH_RdInMbox:
        mailbox_get(&c->inbox, v);
        tell(&s->inbox_read, c->inbox.n);
        break;
    default:
        return UAM_SPU_CHANNEL_INVALID;
    }
    return UAM_SPU_CHANNEL_DONE;
}

static uam_spu_channel_result channel_write(uam_cpu *cpu, unsigned ch, uint32_t v)
{
    spu_state *s = spu_st(cpu);
    spu_channels *c = &s->ch;
    const uam_spu_port_channel_ref *p = port_of(s, ch);
    if (p)
        return uam_port_joined(&p->ref) ? uam_spu_channel_ops(p)->write(p->ref.ctx, ch, v)
                                        : UAM_SPU_CHANNEL_INVALID;
    if (!channel_count(cpu, ch))
        return UAM_SPU_CHANNEL_BLOCK;
    switch (ch) {
    case CH_WrEventMask: event_mask(cpu, v); break;
    case CH_WrEventAck:  event_ack(cpu, v); break;
    case CH_WrDec:       dec_write(cpu, v); break;
    case CH_WrSRR0:      s->srr0 = v; break;
    case CH_WrOutMbox:
        mailbox_put(&c->outbox, s->cfg.outbox, v);
        tell(&s->outbox_written, c->outbox.n);
        break;
    case CH_WrOutIntrMbox:
        mailbox_put(&c->outbox_intr, s->cfg.outbox_intr, v);
        tell(&s->outbox_intr_written, c->outbox_intr.n);
        break;
    default:
        return UAM_SPU_CHANNEL_INVALID;
    }
    return UAM_SPU_CHANNEL_DONE;
}

/* What a port answers, held to the channel map: one that never blocks does not. */
static uam_spu_channel_result held(unsigned ch, uam_spu_channel_result r)
{
    if (r == UAM_SPU_CHANNEL_DONE)
        return r;
    const unsigned map = map_of(ch);
    return r == UAM_SPU_CHANNEL_BLOCK && (!map || (map & C_BLOCKS)) ? r : UAM_SPU_CHANNEL_INVALID;
}

uint64_t spu_helper_channel(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st)
{
    (void)b, (void)c, (void)st;
    uam_cpu *cpu = env;
    spu_channels *cs = &spu_st(cpu)->ch;
    const spu_insn i = spu_unpack(insn);
    const unsigned ch = i.ra;
    const bool write = i.op == SPU_OP_wrch;
    uint32_t v = 0;
    uam_spu_channel_result r = UAM_SPU_CHANNEL_DONE;

    cs->stalled = false;
    if (ch == CH_RdEventStat)
        spu_channels_update(cpu);   /* the decrementer event as of this instruction */
    if (i.op == SPU_OP_rchcnt) {
        v = channel_count(cpu, ch);
    } else {
        if (write)
            v = (uint32_t)(uam_cpu_reg_read(cpu, SPU_R_HI(i.rt), 64) >> 32);
        r = held(ch, write ? channel_write(cpu, ch, v) : channel_read(cpu, ch, &v));
        if (r == UAM_SPU_CHANNEL_BLOCK) {
            cs->stalled = true;
            cs->stall_ch = (uint8_t)ch;
            spu_st(cpu)->stepped = false;   /* a single step is not over before it is done */
        } else {
            uam_cpu_observe_sysreg(cpu, ch, write, v, r == UAM_SPU_CHANNEL_DONE ? UAM_OK : UAM_ERR_ILLEGAL);
        }
    }
    if (r == UAM_SPU_CHANNEL_DONE && !write)
        spu_quad_put(cpu, i.rt, (spu_quad){ { (uint64_t)v << 32, 0 } });
    return r;
}

bool spu_channel_stalled(uam_cpu *cpu)
{
    const spu_channels *c = &spu_st(cpu)->ch;
    return c->stalled && !channel_count(cpu, c->stall_ch);
}

/* ---- the other side ------------------------------------------------------------------------ */

void uam_spu_raise_events(uam_hart *hart, uint32_t events)
{
    uam_cpu *cpu = spu_cpu(hart);
    if (!cpu)
        return;
    raise_events(cpu, events);
    spu_note_changed(hart);
}

static void events_raise(void *ctx, uint32_t events) { uam_spu_raise_events(uam_cpu_hart(ctx), events); }

static const uam_spu_port_events_ops events_ops = { .raise = events_raise };

bool uam_spu_inbox_put(uam_hart *hart, uint32_t v)
{
    uam_cpu *cpu = spu_cpu(hart);
    if (!cpu || !mailbox_put(&spu_st(cpu)->ch.inbox, spu_st(cpu)->cfg.inbox, v))
        return false;
    uam_spu_raise_events(hart, spu_st(cpu)->ch.inbox.n == 1 ? UAM_SPU_EVENT_MB : 0);
    return true;
}

static bool outbound_get(uam_hart *hart, bool intr, uint32_t *v)
{
    uam_cpu *cpu = spu_cpu(hart);
    if (!cpu || !v)
        return false;
    spu_state *s = spu_st(cpu);
    spu_mailbox *m = intr ? &s->ch.outbox_intr : &s->ch.outbox;
    const bool full = m->n == (intr ? s->cfg.outbox_intr : s->cfg.outbox);
    if (!mailbox_get(m, v))
        return false;
    uam_spu_raise_events(hart, !full ? 0 : intr ? UAM_SPU_EVENT_ME : UAM_SPU_EVENT_LE);
    return true;
}

bool uam_spu_outbox_get(uam_hart *hart, uint32_t *v) { return outbound_get(hart, false, v); }
bool uam_spu_outbox_intr_get(uam_hart *hart, uint32_t *v) { return outbound_get(hart, true, v); }

uint32_t uam_spu_mailbox_status(uam_hart *hart)
{
    uam_cpu *cpu = spu_cpu(hart);
    if (!cpu)
        return 0;
    const spu_state *s = spu_st(cpu);
    return s->ch.outbox_intr.n << 16 | (s->cfg.inbox - s->ch.inbox.n) << 8 | s->ch.outbox.n;
}

void uam_spu_signal(uam_hart *hart, unsigned n, uint32_t v)
{
    uam_cpu *cpu = spu_cpu(hart);
    if (!cpu || n < 1 || n > 2)
        return;
    spu_channels *c = &spu_st(cpu)->ch;
    const bool first = !c->sig[n - 1].count;
    c->sig[n - 1].value = c->signal_or >> (n - 1) & 1 ? c->sig[n - 1].value | v : v;
    c->sig[n - 1].count = true;
    uam_spu_raise_events(hart, !first ? 0 : n == 1 ? UAM_SPU_EVENT_S1 : UAM_SPU_EVENT_S2);
}

uint32_t uam_spu_signal_value(uam_hart *hart, unsigned n)
{
    uam_cpu *cpu = spu_cpu(hart);
    return cpu && (n == 1 || n == 2) ? spu_st(cpu)->ch.sig[n - 1].value : 0;
}

void uam_spu_set_signal_modes(uam_hart *hart, uint32_t modes)
{
    uam_cpu *cpu = spu_cpu(hart);
    if (!cpu)
        return;
    spu_st(cpu)->ch.signal_or = modes & (UAM_SPU_SIGNAL_OR_1 | UAM_SPU_SIGNAL_OR_2);
    spu_note_changed(hart);
}

uint32_t uam_spu_signal_modes(uam_hart *hart)
{
    uam_cpu *cpu = spu_cpu(hart);
    return cpu ? spu_st(cpu)->ch.signal_or : 0;
}

/* ---- lifecycle ------------------------------------------------------------------------------ */

void spu_channels_init(uam_cpu *cpu)
{
    spu_state *s = spu_st(cpu);
    uam_brick *b = uam_cpu_brick(cpu);
    uam_timer_init(&s->dec_timer, dec_fire, cpu);
    uam_spu_need_channel(b, "mfc", &s->mfc, 0);
    uam_spu_need_channel(b, "channel", &s->channel, 0);
    uam_port_need_notify(b, "inbox-read", &s->inbox_read, 0);
    uam_port_need_notify(b, "outbox-written", &s->outbox_written, 0);
    uam_port_need_notify(b, "outbox-intr-written", &s->outbox_intr_written, 0);
    uam_port_need_notify(b, "stopped", &s->stopped, 0);
    uam_spu_offer_events(b, "events", &events_ops, cpu);
}

/* The counts that the channels' pages have software set: the mailboxes empty, no signal and
 * no event. The decrementer is stopped. */
void spu_channels_reset(uam_cpu *cpu)
{
    spu_state *s = spu_st(cpu);
    s->ch = (spu_channels){ .signal_or = s->cfg.signal_or };
    if (cpu->clock)
        uam_clock_cancel(cpu->clock, &s->dec_timer);
}

static void save_mailbox(uam_state_writer *w, const spu_mailbox *m)
{
    uam_state_put_u32(w, m->n);
    for (uint32_t k = 0; k < m->n; k++)
        uam_state_put_u32(w, m->slot[(m->first + k) % UAM_SPU_MAILBOX_MAX]);
}

static void restore_mailbox(uam_state_reader *r, spu_mailbox *m, uint32_t depth)
{
    const uint32_t n = uam_state_get_u32(r);
    *m = (spu_mailbox){ .n = 0 };
    if (n > depth) {
        uam_state_fail(r, "SPU mailbox of %u entries in a queue of %u", n, depth);
        return;
    }
    for (uint32_t k = 0; k < n; k++)
        m->slot[k] = uam_state_get_u32(r);
    m->n = n;
}

void spu_channels_save(uam_cpu *cpu, uam_state_writer *w)
{
    const spu_state *s = spu_st(cpu);
    const spu_channels *c = &s->ch;
    uam_state_put_u32(w, s->cfg.dec_div);
    uam_state_put_u32(w, s->cfg.inbox);
    uam_state_put_u32(w, s->cfg.outbox);
    uam_state_put_u32(w, s->cfg.outbox_intr);
    uam_state_put_u32(w, c->pending);
    uam_state_put_u32(w, c->mask);
    uam_state_put_bool(w, c->event_count);
    for (unsigned k = 0; k < 2; k++) {
        uam_state_put_u32(w, c->sig[k].value);
        uam_state_put_bool(w, c->sig[k].count);
    }
    uam_state_put_u32(w, c->signal_or);
    uam_state_put_u32(w, c->dec);
    uam_state_put_bool(w, c->dec_running);
    uam_state_put_u64(w, c->dec_base);
    uam_state_put_u64(w, c->dec_next);
    uam_state_put_timer(w, &s->dec_timer);
    save_mailbox(w, &c->inbox);
    save_mailbox(w, &c->outbox);
    save_mailbox(w, &c->outbox_intr);
    uam_state_put_bool(w, c->stalled);
    uam_state_put_u8(w, c->stall_ch);
}

void spu_channels_restore(uam_cpu *cpu, uam_state_reader *r)
{
    spu_state *s = spu_st(cpu);
    spu_channels *c = &s->ch;
    uam_state_expect_u32(r, s->cfg.dec_div, "SPU decrementer divider");
    uam_state_expect_u32(r, s->cfg.inbox, "SPU inbound mailbox depth");
    uam_state_expect_u32(r, s->cfg.outbox, "SPU outbound mailbox depth");
    uam_state_expect_u32(r, s->cfg.outbox_intr, "SPU outbound interrupt mailbox depth");
    c->pending = uam_state_get_u32(r) & UAM_SPU_EVENTS;
    c->mask = uam_state_get_u32(r);
    c->event_count = uam_state_get_bool(r);
    for (unsigned k = 0; k < 2; k++) {
        c->sig[k].value = uam_state_get_u32(r);
        c->sig[k].count = uam_state_get_bool(r);
    }
    c->signal_or = uam_state_get_u32(r);
    c->dec = uam_state_get_u32(r);
    c->dec_running = uam_state_get_bool(r);
    c->dec_base = uam_state_get_u64(r);
    c->dec_next = uam_state_get_u64(r);
    uam_state_get_timer(r, &s->dec_timer);
    restore_mailbox(r, &c->inbox, s->cfg.inbox);
    restore_mailbox(r, &c->outbox, s->cfg.outbox);
    restore_mailbox(r, &c->outbox_intr, s->cfg.outbox_intr);
    c->stalled = uam_state_get_bool(r);
    c->stall_ch = uam_state_get_u8(r) & 127;
}

void spu_channels_dump(uam_cpu *cpu, FILE *out)
{
    const spu_state *s = spu_st(cpu);
    const spu_channels *c = &s->ch;
    fprintf(out, "\nevents=%04x mask=%08x count=%d sig1=%08x/%d sig2=%08x/%d dec=%08x/%s mbox=%08x", c->pending,
            c->mask, c->event_count, c->sig[0].value, c->sig[0].count, c->sig[1].value, c->sig[1].count,
            dec_now(cpu), c->dec_running ? "runs" : "stopped", uam_spu_mailbox_status(uam_cpu_hart(cpu)));
    if (c->stalled)
        fprintf(out, " waits for channel %u", c->stall_ch);
}
