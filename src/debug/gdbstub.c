/*
 * gdbstub.c - gdb remote serial protocol server (uam/gdbstub.h).
 *
 * A stub serves one client and the harts of one ISA of a machine. Each of those
 * processors is a thread (id = processor number + 1, named by its hart's name in
 * qThreadExtraInfo, which gdb's "info threads" shows) in all-stop mode: the whole
 * machine runs or stops together, a stop reply names the thread that caused it, and
 * registers, memory translation and single steps act on the thread gdb selected (Hg).
 * A machine of several ISAs has a stub per ISA, served together (uam_gdb_serve_all):
 * the machine runs while every client lets it, and a stop goes to the stub whose
 * processor caused it.
 * Packets supported: ? g G p P m M c s vCont vCont? Z0-Z4 z0-z4 k D
 * qSupported qXfer:features:read qAttached qC qfThreadInfo qsThreadInfo
 * qThreadExtraInfo H T. Anything else gets the empty reply, which gdb treats
 * as "not supported".
 */
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "uam/record.h"
#include "uam/debug.h"
#include "uam/gdbstub.h"
#include "uam/guard.h"
#include "uam/host.h"
#include "uam/world.h"

#define PKT_MAX   0x4000u
#define MAX_BP    64u
#define SLICE     100000u   /* instructions between checks for Ctrl-C */

typedef struct gdb_bp {
    uint64_t addr;
    bool     used;
} gdb_bp;

typedef struct gdb_wp {
    uint64_t   vaddr, paddr, len;
    int        type;     /* 2 write, 3 read, 4 access */
    int        id;
    bool       used;
    uam_space *space;    /* the space of the thread selected when it was set */
    struct uam_gdb *g;
} gdb_wp;

struct uam_gdb {
    uam_machine *m;
    const uam_isa *isa;          /* its threads are the harts of this ISA and order (big) */
    int          listen_fd, fd;
    uint8_t      rbuf[512];
    size_t       rpos, rlen;
    bool         big;            /* its harts' byte order, the registers' order for gdb */
    char         kind[48];       /* "mips32", "mips32 big-endian": what its harts are */
    uam_gdb_rcmd_fn rcmd;        /* "monitor CMD" */
    void        *rcmd_ctx;
    gdb_bp       bp[MAX_BP];
    gdb_wp       wp[MAX_BP];
    bool         watch_hit;
    uint64_t     watch_addr;
    int          watch_type;
    bool         bp_hit;
    bool         interrupted;
    uint64_t     end_icount;     /* overall instruction limit, all processors (UINT64_MAX: none) */
    unsigned     cur;            /* the selected thread's processor (Hg; a stop selects its own) */
    unsigned     stop_cpu;       /* the processor that hit a breakpoint or watchpoint */
    bool         resumed;        /* the client continued or stepped and waits for a stop */
    bool         step;           /* ... a step of processor cur, from icount step_from */
    uint64_t     step_from;
    unsigned     polls;          /* slices stepped since the last look for a Ctrl-C */
    bool         gone;           /* the client detached or went away: it holds nothing */
    uam_world   *world;          /* served with a world's other stubs (uam_gdb_serve_world) */
    char         pkt[PKT_MAX];
    char         out[PKT_MAX];
};

/* ---- transport ---------------------------------------------------------- */

static int rd_byte(uam_gdb *g)
{
    if (g->rpos == g->rlen) {
        ssize_t n;
        do {
            n = recv(g->fd, g->rbuf, sizeof(g->rbuf), 0);
        } while (n < 0 && errno == EINTR);
        if (n <= 0)
            return -1;
        g->rpos = 0;
        g->rlen = (size_t)n;
    }
    return g->rbuf[g->rpos++];
}

static void wr_all(uam_gdb *g, const void *buf, size_t len)
{
    const char *p = buf;
    while (len) {
        ssize_t n = send(g->fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return;
        p += n;
        len -= (size_t)n;
    }
}

static const char hexd[] = "0123456789abcdef";

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void put_packet(uam_gdb *g, const char *data)
{
    size_t len = strlen(data);
    uint8_t cs = 0;
    for (size_t i = 0; i < len; i++)
        cs += (uint8_t)data[i];
    char tail[3] = { '#', hexd[cs >> 4], hexd[cs & 15] };
    for (int tries = 0; tries < 3; tries++) {
        wr_all(g, "$", 1);
        wr_all(g, data, len);
        wr_all(g, tail, 3);
        int c = rd_byte(g);
        if (c != '-')
            return;  /* '+', or the connection went away */
    }
}

/* Read one packet into g->pkt. Returns its length, or -1 on disconnect. */
static int get_packet(uam_gdb *g)
{
    for (;;) {
        int c;
        do {
            c = rd_byte(g);
            if (c < 0)
                return -1;
        } while (c != '$');
        size_t n = 0;
        uint8_t cs = 0;
        while ((c = rd_byte(g)) >= 0 && c != '#') {
            if (n + 1 < sizeof(g->pkt))
                g->pkt[n++] = (char)c;
            cs += (uint8_t)c;
        }
        if (c < 0)
            return -1;
        int h = rd_byte(g), l = rd_byte(g);
        if (h < 0 || l < 0)
            return -1;
        g->pkt[n] = 0;
        if (((hexval(h) << 4) | hexval(l)) != cs) {
            wr_all(g, "-", 1);
            continue;
        }
        wr_all(g, "+", 1);
        return (int)n;
    }
}

/* A Ctrl-C (0x03) pending from the client while the guest runs? */
static bool ctrl_c_pending(uam_gdb *g)
{
    if (g->rpos < g->rlen) {
        if (g->rbuf[g->rpos] == 0x03) {
            g->rpos++;
            return true;
        }
        return false;
    }
    struct pollfd p = { .fd = g->fd, .events = POLLIN };
    if (poll(&p, 1, 0) <= 0)
        return false;
    int c = rd_byte(g);
    return c == 0x03 || c < 0;
}

/* ---- registers and memory ------------------------------------------------- */

static char *put_reg(uam_gdb *g, char *p, uint64_t v, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; i++) {
        unsigned sh = 8 * (g->big ? bytes - 1 - i : i);
        uint8_t b = (uint8_t)(v >> sh);
        *p++ = hexd[b >> 4];
        *p++ = hexd[b & 15];
    }
    return p;
}

static bool get_reg(uam_gdb *g, const char **pp, unsigned bytes, uint64_t *v)
{
    const char *p = *pp;
    uint64_t r = 0;
    for (unsigned i = 0; i < bytes; i++) {
        int h = hexval(p[0]), l = hexval(p[1]);
        if (h < 0 || l < 0)
            return false;
        unsigned sh = 8 * (g->big ? bytes - 1 - i : i);
        r |= (uint64_t)((h << 4) | l) << sh;
        p += 2;
    }
    *pp = p;
    *v = r;
    return true;
}

static uam_cpu *cur_cpu(uam_gdb *g) { return uam_machine_cpu(g->m, g->cur); }

/* Is processor i one of the stub's threads (a hart of its ISA and byte order)? */
static bool own(const uam_gdb *g, unsigned i)
{
    const uam_hart *h = uam_machine_hart(g->m, i);
    return h && uam_hart_isa(h) == g->isa && uam_hart_big_endian(h) == g->big;
}

static unsigned reg_size(const uam_gdb_arch *a, unsigned r)
{
    return a->reg_sizes ? a->reg_sizes[r] : a->reg_bytes;
}

/* Register r as hex at p; NULL if the ISA cannot read it. */
static char *read_one(uam_gdb *g, uam_cpu *cpu, char *p, unsigned r)
{
    unsigned n = uam_debug_reg_size(cpu, r);
    uint8_t buf[UAM_DEBUG_REG_MAX];
    uint64_t v = 0;
    if (!uam_debug_reg_read(cpu, r, &v, buf))
        return NULL;
    if (n <= 8)
        return put_reg(g, p, v, n);
    for (unsigned i = 0; i < n; i++) {
        *p++ = hexd[buf[i] >> 4];
        *p++ = hexd[buf[i] & 15];
    }
    return p;
}

/* Register r from the hex at *pp (advanced); false if malformed or not writable. */
static bool write_one(uam_gdb *g, uam_cpu *cpu, const char **pp, unsigned r)
{
    unsigned n = uam_debug_reg_size(cpu, r);
    if (n > 8) {
        uint8_t buf[UAM_DEBUG_REG_MAX];
        if (n > UAM_DEBUG_REG_MAX)
            return false;
        for (unsigned i = 0; i < n; i++) {
            int h = hexval((*pp)[0]), l = hexval((*pp)[1]);
            if (h < 0 || l < 0)
                return false;
            buf[i] = (uint8_t)((h << 4) | l);
            *pp += 2;
        }
        return uam_debug_reg_write(cpu, r, 0, buf);
    }
    uint64_t v;
    return get_reg(g, pp, n, &v) && uam_debug_reg_write(cpu, r, v, NULL);
}

/* A write gdb asks for (`what`): refused while recording (a line naming the recorder), and
 * ending a replay as diverged (record.h). */
static bool may_write(uam_gdb *g, const char *what)
{
    char why[320];
    if (uam_record_tool_write(uam_machine_world(g->m), "gdb", what, why, sizeof(why)))
        return true;
    uam_log(UAM_LOG_WARN, "gdb", "%s", why);
    return false;
}

static void read_mem(uam_gdb *g, uint64_t addr, uint64_t len)
{
    uint8_t buf[(PKT_MAX - 4) / 2];
    if (len > sizeof(buf))
        len = sizeof(buf);
    uint64_t got = uam_debug_read(uam_machine_hart(g->m, g->cur), addr, false, buf, len, NULL, 0);
    if (!got) {
        put_packet(g, "E14");
        return;
    }
    char *p = g->out;
    for (uint64_t i = 0; i < got; i++) {
        *p++ = hexd[buf[i] >> 4];
        *p++ = hexd[buf[i] & 15];
    }
    *p = 0;
    put_packet(g, g->out);
}

static void write_mem(uam_gdb *g, uint64_t addr, uint64_t len, const char *hex)
{
    for (uint64_t i = 0; i < len; i++) {
        int h = hexval(hex[2 * i]), l = hexval(hex[2 * i + 1]);
        uint8_t b = (uint8_t)((h << 4) | l);
        if (h < 0 || l < 0 || uam_debug_write(uam_machine_hart(g->m, g->cur), addr + i, false, &b, 1, NULL, 0) != 1) {
            put_packet(g, "E14");
            return;
        }
    }
    put_packet(g, "OK");
}

/* ---- breakpoints and watchpoints ------------------------------------------ */

static uam_hook_action bp_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)pc;
    uam_gdb *g = ctx;
    if (!g->bp_hit)
        g->stop_cpu = cpu->index;
    g->bp_hit = true;
    return UAM_HOOK_STOP;
}

/* A watch of watchpoint ctx fired: the first watchpoint of its space that the access
 * matches is the one reported. */
static void watch_cb(void *ctx, uint64_t addr, unsigned size, bool is_write, uint64_t val)
{
    (void)size; (void)val;
    const gdb_wp *fired = ctx;
    uam_gdb *g = fired->g;
    for (unsigned i = 0; i < MAX_BP; i++) {
        gdb_wp *w = &g->wp[i];
        if (!w->used || w->space != fired->space || addr + size <= w->paddr
            || addr >= w->paddr + w->len)
            continue;
        if (w->type == 2 && !is_write)
            continue;
        if (w->type == 3 && is_write)
            continue;
        g->watch_hit = true;
        g->watch_type = w->type;
        g->watch_addr = w->vaddr + (addr > w->paddr ? addr - w->paddr : 0);
        /* the processor whose access this is (or the selected one, when a processor of
         * another stub's ISA made it) */
        const unsigned by = uam_machine_current_cpu(g->m);
        g->stop_cpu = own(g, by) ? by : g->cur;
        /* Stop after this instruction, without touching the guest's stop status. */
        uam_machine_request_stop(g->m);
        uam_cpu_request_exit(uam_machine_cpu(g->m, by));
        return;
    }
}

static uint64_t state_bits(const uam_gdb *g)
{
    return uam_isa_pc_state_bits(g->isa);
}

/* A breakpoint at addr in whichever instruction-set state the code there runs in, on
 * every processor of the stub's ISA. */
static void bp_unhook(uam_gdb *g, uint64_t addr, unsigned upto)
{
    const uint64_t sb = state_bits(g);
    for (unsigned i = 0; i < upto; i++) {
        if (!own(g, i))
            continue;
        uam_hart_remove_pc_hook(uam_machine_hart(g->m, i), addr, bp_hook, g);
        if (sb)
            uam_hart_remove_pc_hook(uam_machine_hart(g->m, i), addr | sb, bp_hook, g);
    }
}

static bool bp_hooks(uam_gdb *g, uint64_t addr, bool insert)
{
    const uint64_t sb = state_bits(g);
    const unsigned n = uam_machine_ncpus(g->m);
    if (!insert) {
        bp_unhook(g, addr, n);
        return true;
    }
    for (unsigned i = 0; i < n; i++) {
        uam_hart *h = uam_machine_hart(g->m, i);
        if (!own(g, i))
            continue;
        if (uam_hart_add_pc_hook(h, addr, bp_hook, g) == UAM_OK
            && (!sb || uam_hart_add_pc_hook(h, addr | sb, bp_hook, g) == UAM_OK))
            continue;
        bp_unhook(g, addr, i + 1);
        return false;
    }
    return true;
}

static bool set_point(uam_gdb *g, int type, uint64_t addr, uint64_t len, bool insert)
{
    if (type == 0 || type == 1) {
        addr &= ~state_bits(g);
        for (unsigned i = 0; i < MAX_BP; i++) {
            gdb_bp *b = &g->bp[i];
            if (insert && !b->used) {
                if (!bp_hooks(g, addr, true))
                    return false;
                *b = (gdb_bp){ .addr = addr, .used = true };
                return true;
            }
            if (!insert && b->used && b->addr == addr) {
                bp_hooks(g, addr, false);
                b->used = false;
                return true;
            }
        }
        return !insert;
    }
    if (type < 2 || type > 4)
        return false;
    for (unsigned i = 0; i < MAX_BP; i++) {
        gdb_wp *w = &g->wp[i];
        if (insert && !w->used) {
            uint64_t pa;
            if (!uam_debug_vtop(cur_cpu(g), addr, &pa))
                return false;
            unsigned kinds = type == 2 ? UAM_WATCH_WRITE : type == 3 ? UAM_WATCH_READ
                                                                     : UAM_WATCH_READ | UAM_WATCH_WRITE;
            uam_space *sp = uam_hart_space(uam_machine_hart(g->m, g->cur));
            *w = (gdb_wp){ .vaddr = addr, .paddr = pa, .len = len ? len : 1, .type = type,
                           .space = sp, .g = g };
            int id = uam_space_add_watch(sp, pa, len ? len : 1, kinds, watch_cb, w);
            if (id < 0)
                return false;
            w->id = id;
            w->used = true;
            return true;
        }
        if (!insert && w->used && w->vaddr == addr && w->type == type) {
            uam_space_remove_watch(w->space, w->id);
            w->used = false;
            return true;
        }
    }
    return !insert;
}

static void clear_points(uam_gdb *g)
{
    for (unsigned i = 0; i < MAX_BP; i++) {
        if (g->bp[i].used)
            set_point(g, 0, g->bp[i].addr, 0, false);
        if (g->wp[i].used)
            set_point(g, g->wp[i].type, g->wp[i].vaddr, 0, false);
    }
}

/* ---- execution -------------------------------------------------------------- */

/* Instructions left before the overall limit (0 = unlimited for exec_run). */
static uint64_t remaining(const uam_gdb *g)
{
    return g->end_icount == UINT64_MAX ? 0 : g->end_icount - uam_machine_icount(g->m);
}

/* The stop reply's "thread:" field, with a trailing ';'. */
static const char *thread_field(uam_gdb *g, char *buf, size_t n)
{
    snprintf(buf, n, "thread:%x;", g->stop_cpu + 1);
    return buf;
}

static void report(uam_gdb *g, uam_stop_reason why, bool *done)
{
    *done = false;
    /* A stop that is not the stub's own (a debug trap, a fault loop, another tool's hook) is of
     * the hart that ended the run, not of the one last resumed. */
    const uam_hart *by = g->interrupted || g->watch_hit || g->bp_hit ? NULL
                                                                     : uam_machine_ended_by(g->m);
    if (by && own(g, uam_hart_index(by)))
        g->stop_cpu = uam_hart_index(by);
    switch (why) {
    case UAM_STOP_REQUEST:
    case UAM_STOP_HALT: {
        char buf[8];
        snprintf(buf, sizeof(buf), "W%02x", (unsigned)(uam_machine_stop_status(g->m) & 0xFF));
        put_packet(g, buf);
        *done = true;
        return;
    }
    case UAM_STOP_ERROR:
    case UAM_STOP_FAULT_LOOP: {
        /* SIGABRT: inspect the state (of the hart it names, where there are several) */
        char th[32], buf[64];
        g->cur = g->stop_cpu;
        snprintf(buf, sizeof(buf), "T06%s", uam_machine_nharts(g->m) > 1
                                                ? thread_field(g, th, sizeof(th)) : "");
        put_packet(g, buf);
        return;
    }
    case UAM_STOP_TIME_LIMIT:
        put_packet(g, "T0e");      /* SIGALRM: the virtual time budget is spent */
        return;
    case UAM_STOP_GUARD: {
        /* SIGSEGV at the guarded access, on the processor that made it */
        const uam_guard_hit *h = uam_machine_guard_last_hit(g->m);
        char th[32], buf[64];
        if (h)
            g->stop_cpu = h->cpu;
        g->cur = g->stop_cpu;
        snprintf(buf, sizeof(buf), "T0b%s", thread_field(g, th, sizeof(th)));
        put_packet(g, buf);
        return;
    }
    case UAM_STOP_INSN_LIMIT:
        if (uam_machine_icount(g->m) >= g->end_icount) {
            put_packet(g, "T0e");  /* SIGALRM: the instruction budget is spent */
            return;
        }
        break;
    default:
        break;
    }
    /* gdb switches to the thread a stop names; so do we */
    g->cur = g->stop_cpu;
    char th[32], buf[96];
    thread_field(g, th, sizeof(th));
    if (g->interrupted) {
        snprintf(buf, sizeof(buf), "T02%s", th);
    } else if (g->watch_hit) {
        static const char *const kind[] = { "", "", "watch", "rwatch", "awatch" };
        snprintf(buf, sizeof(buf), "T05%s:%llx;%s", kind[g->watch_type],
                 (unsigned long long)g->watch_addr, th);
    } else if (g->bp_hit) {
        snprintf(buf, sizeof(buf), "T05swbreak:;%s", th);
    } else {
        snprintf(buf, sizeof(buf), "T05%s", th);
    }
    put_packet(g, buf);
}

/* A thread id from a packet: the processor, or -1 for "any"/"all" (0, -1), or
 * UINT32_MAX if there is no such thread. */
static long thread_of(uam_gdb *g, const char *s)
{
    if (!strcmp(s, "-1") || !strcmp(s, "0"))
        return -1;
    char *end;
    unsigned long t = strtoul(s, &end, 16);
    if (*end || t == 0 || t > uam_machine_ncpus(g->m) || !own(g, (unsigned)(t - 1)))
        return (long)UINT32_MAX;
    return (long)(t - 1);
}

static void thread_list(uam_gdb *g)
{
    char *o = g->out;
    *o++ = 'm';
    for (unsigned i = 0, n = uam_machine_ncpus(g->m), k = 0; i < n; i++)
        if (own(g, i))
            o += snprintf(o, 16, k++ ? ",%x" : "%x", i + 1);
    *o = 0;
    put_packet(g, g->out);
}

/* qThreadExtraInfo: the hart's name, and whether it waits. */
static void thread_info(uam_gdb *g, const char *id)
{
    long t = thread_of(g, id);
    if (t < 0 || t == (long)UINT32_MAX) {
        put_packet(g, "E01");
        return;
    }
    uam_hart *h = uam_machine_hart(g->m, (unsigned)t);
    char text[160];
    snprintf(text, sizeof(text), "%s%s", uam_brick_name(uam_hart_brick(h)),
             uam_hart_waiting(h) ? " (waiting)" : "");
    char *o = g->out;
    for (const char *c = text; *c; c++) {
        *o++ = hexd[(*c >> 4) & 15];
        *o++ = hexd[*c & 15];
    }
    *o = 0;
    put_packet(g, g->out);
}

/* ---- packet dispatch ------------------------------------------------------- */

static void handle_qxfer(uam_gdb *g, const char *args)
{
    const uam_gdb_arch *a = g->isa->gdb;
    const char *prefix = "target.xml:";
    if (strncmp(args, prefix, strlen(prefix)) != 0) {
        put_packet(g, "E00");
        return;
    }
    unsigned long off = 0, len = 0;
    sscanf(args + strlen(prefix), "%lx,%lx", &off, &len);
    size_t total = strlen(a->target_xml);
    if (off >= total) {
        put_packet(g, "l");
        return;
    }
    if (len > PKT_MAX - 2)
        len = PKT_MAX - 2;
    size_t n = total - off < len ? total - off : len;
    g->out[0] = off + n >= total ? 'l' : 'm';
    memcpy(g->out + 1, a->target_xml + off, n);
    g->out[1 + n] = 0;
    put_packet(g, g->out);
}

static void handle_rcmd(uam_gdb *g, const char *hex);

/* What a packet asks of the serving loop. */
typedef enum { ACT_NONE, ACT_RESUME, ACT_KILL, ACT_DETACH } gdb_act;

/* The client resumes the machine: a continue, or a step of processor g->cur. */
static gdb_act resume_as(uam_gdb *g, bool step)
{
    g->resumed = true;
    g->step = step;
    g->step_from = uam_hart_icount(uam_machine_hart(g->m, g->cur));
    g->polls = 0;
    g->bp_hit = g->watch_hit = g->interrupted = false;
    g->stop_cpu = g->cur;
    return ACT_RESUME;
}

/* Read one packet from g's client and answer it; ACT_DETACH also when the client went
 * away. */
static gdb_act handle_packet(uam_gdb *g)
{
    const uam_gdb_arch *a = g->isa->gdb;
    uam_cpu *cpu = cur_cpu(g);
    if (get_packet(g) < 0)
        return ACT_DETACH;   /* the client vanished: as a detach */
    char *p = g->pkt;
    switch (p[0]) {
    case '?': {
        char buf[32];
        snprintf(buf, sizeof(buf), "T05thread:%x;", g->cur + 1);
        put_packet(g, buf);
        break;
    }
    case 'g': {
        char *o = g->out;
        for (unsigned r = 0; r < a->n_regs; r++) {
            char *next = read_one(g, cpu, o, r);
            if (!next) {   /* unreadable: zeros */
                next = o;
                for (unsigned i = 0; i < 2 * reg_size(a, r); i++)
                    *next++ = '0';
            }
            o = next;
        }
        *o = 0;
        put_packet(g, g->out);
        break;
    }
    case 'G': {
        if (!may_write(g, "a register write")) {
            put_packet(g, "E01");
            break;
        }
        /* Registers that cannot be written (x86 selectors) keep their value. */
        const char *q = p + 1;
        for (unsigned r = 0; r < a->n_regs && strlen(q) >= 2 * reg_size(a, r); r++) {
            const char *at = q;
            if (!write_one(g, cpu, &q, r))
                q = at + 2 * reg_size(a, r);
        }
        put_packet(g, "OK");
        break;
    }
    case 'p': {
        unsigned r = (unsigned)strtoul(p + 1, NULL, 16);
        char *o = r < a->n_regs ? read_one(g, cpu, g->out, r) : NULL;
        if (!o) {
            put_packet(g, "E01");
            break;
        }
        *o = 0;
        put_packet(g, g->out);
        break;
    }
    case 'P': {
        char *eq = strchr(p, '=');
        unsigned r = (unsigned)strtoul(p + 1, NULL, 16);
        const char *q = eq ? eq + 1 : "";
        put_packet(g, eq && r < a->n_regs && may_write(g, "a register write")
                      && write_one(g, cpu, &q, r) ? "OK" : "E01");
        break;
    }
    case 'm': {
        unsigned long long addr = 0, len = 0;
        sscanf(p + 1, "%llx,%llx", &addr, &len);
        read_mem(g, addr, len);
        break;
    }
    case 'M': {
        unsigned long long addr = 0, len = 0;
        char *colon = strchr(p, ':');
        sscanf(p + 1, "%llx,%llx", &addr, &len);
        if (!colon || strlen(colon + 1) < 2 * len || !may_write(g, "a memory write"))
            put_packet(g, "E01");
        else
            write_mem(g, addr, len, colon + 1);
        break;
    }
    case 'c':
    case 's': {
        if (p[1] && !may_write(g, "a pc write (continue at an address)")) {
            put_packet(g, "E01");
            break;
        }
        if (p[1])   /* an address, in the current instruction-set state */
            uam_cpu_set_pc(cpu, (strtoull(p + 1, NULL, 16) & ~state_bits(g))
                                | (cpu->pc & state_bits(g)));
        return resume_as(g, p[0] == 's');
    }
    case 'v':
        if (!strcmp(p, "vCont?")) {
            put_packet(g, "vCont;c;C;s;S");
        } else if (!strncmp(p, "vCont;", 6)) {
            /* The first action: all-stop, so the machine runs as a whole; a
             * step steps the thread it names (or the selected one). */
            char act = p[6];
            if (act == 's' || act == 'S') {
                const char *colon = strchr(p + 6, ':');
                if (colon) {
                    char id[16];
                    snprintf(id, sizeof(id), "%.*s", (int)strcspn(colon + 1, ";"), colon + 1);
                    long t = thread_of(g, id);
                    if (t >= 0 && t != (long)UINT32_MAX)
                        g->cur = (unsigned)t;
                }
            }
            return resume_as(g, act == 's' || act == 'S');
        } else {
            put_packet(g, "");
        }
        break;
    case 'Z':
    case 'z': {
        int type = p[1] - '0';
        unsigned long long addr = 0, len = 0;
        sscanf(p + 3, "%llx,%llx", &addr, &len);
        put_packet(g, set_point(g, type, addr, len, p[0] == 'Z') ? "OK" : "E01");
        break;
    }
    case 'k':
        return ACT_KILL;
    case 'D':
        put_packet(g, "OK");
        return ACT_DETACH;
    case 'H': {   /* Hg selects the thread for registers and memory; Hc is all-stop */
        long t = thread_of(g, p + 2);
        if (t == (long)UINT32_MAX) {
            put_packet(g, "E01");
            break;
        }
        if (p[1] == 'g' && t >= 0)
            g->cur = (unsigned)t;
        put_packet(g, "OK");
        break;
    }
    case 'T': {
        long t = thread_of(g, p + 1);
        put_packet(g, t >= 0 && t != (long)UINT32_MAX ? "OK" : "E01");
        break;
    }
    case 'q':
        if (!strncmp(p, "qSupported", 10))
            put_packet(g, "PacketSize=3fff;qXfer:features:read+;swbreak+;hwbreak+");
        else if (!strncmp(p, "qXfer:features:read:", 20))
            handle_qxfer(g, p + 20);
        else if (!strcmp(p, "qAttached"))
            put_packet(g, "1");
        else if (!strcmp(p, "qC")) {
            char buf[16];
            snprintf(buf, sizeof(buf), "QC%x", g->cur + 1);
            put_packet(g, buf);
        } else if (!strcmp(p, "qfThreadInfo"))
            thread_list(g);
        else if (!strncmp(p, "qThreadExtraInfo,", 17))
            thread_info(g, p + 17);
        else if (!strncmp(p, "qRcmd,", 6) && g->rcmd)
            handle_rcmd(g, p + 6);
        else if (!strcmp(p, "qsThreadInfo"))
            put_packet(g, "l");
        else
            put_packet(g, "");
        break;
    default:
        put_packet(g, "");
        break;
    }
    return ACT_NONE;
}

/* The stub takes no part any more: its points go, its client is let go. */
static void let_go(uam_gdb *g)
{
    clear_points(g);
    if (g->fd >= 0)
        close(g->fd);
    g->fd = -1;
    g->gone = true;
    g->resumed = false;
}

/* g's client gets the stop: it is stopped, with its points kept. */
static bool tell(uam_gdb *g, uam_stop_reason why)
{
    bool done;
    report(g, why, &done);
    g->resumed = false;
    return done;
}

/* The stub of processor i (NULL: none serves it). */
static uam_gdb *stub_of(uam_gdb *const *gs, unsigned n, unsigned i)
{
    for (unsigned k = 0; k < n; k++)
        if (!gs[k]->gone && own(gs[k], i))
            return gs[k];
    return NULL;
}

/* Wait for what the clients send while one of them holds the machine stopped: a new
 * client, a packet, a Ctrl-C. Returns how the session ended (UAM_STOP_NONE: it goes on). */
static uam_stop_reason wait_clients(uam_gdb *const *gs, unsigned n)
{
    struct pollfd pf[16];
    unsigned k = 0, of[16];
    int timeout = -1;
    for (unsigned i = 0; i < n && k < 16; i++) {
        uam_gdb *g = gs[i];
        if (g->gone)
            continue;
        if (g->fd >= 0 && g->rpos < g->rlen)
            timeout = 0;   /* bytes already read wait in its buffer */
        pf[k] = (struct pollfd){ .fd = g->fd >= 0 ? g->fd : g->listen_fd, .events = POLLIN };
        of[k++] = i;
    }
    if (poll(pf, k, timeout) < 0) {
        if (errno != EINTR)
            return UAM_STOP_ERROR;
        if (uam_machine_stop_pending(gs[0]->m)
            || (gs[0]->world && uam_world_stop_pending(gs[0]->world, NULL)))
            return UAM_STOP_REQUEST;   /* a signal asked the run to end */
    }
    for (unsigned j = 0; j < k; j++) {
        uam_gdb *g = gs[of[j]];
        const bool ready = (pf[j].revents & (POLLIN | POLLHUP | POLLERR))
                           || (g->fd >= 0 && g->rpos < g->rlen);
        if (!ready)
            continue;
        if (g->fd < 0) {
            int c = accept(g->listen_fd, NULL, NULL);
            if (c >= 0) {
                int one = 1;
                setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                g->fd = c;
                uam_log(UAM_LOG_WARN, "gdb", "gdb connected (%s)", g->kind);
            }
            continue;
        }
        if (g->resumed) {   /* it waits for a stop another client holds back */
            if (ctrl_c_pending(g)) {
                g->interrupted = true;
                g->stop_cpu = g->cur;
                tell(g, UAM_STOP_DEBUG);
            }
            continue;
        }
        switch (handle_packet(g)) {
        case ACT_KILL:
            for (unsigned i = 0; i < n; i++) {
                if (gs[i] != g && gs[i]->resumed && gs[i]->fd >= 0)
                    put_packet(gs[i], "X09");
                clear_points(gs[i]);
            }
            uam_machine_set_stop_status(g->m, 130);
            if (g->world)
                uam_world_stop(g->world, 130);
            return UAM_STOP_REQUEST;
        case ACT_DETACH:
            let_go(g);
            break;
        default:
            break;
        }
    }
    return UAM_STOP_NONE;
}

uam_stop_reason uam_gdb_serve_all(uam_gdb *const *gs, unsigned n, uint64_t max_insns)
{
    if (!n || n > 16)
        return UAM_STOP_ERROR;
    uam_machine *m = gs[0]->m;
    const uint64_t end = max_insns ? uam_machine_icount(m) + max_insns : UINT64_MAX;
    for (unsigned i = 0; i < n; i++) {
        gs[i]->end_icount = end;
        gs[i]->resumed = gs[i]->gone = false;
    }
    for (;;) {
        /* The machine runs while every client still there has let it. */
        bool any = false, all = true, step = false;
        for (unsigned i = 0; i < n; i++) {
            if (gs[i]->gone)
                continue;
            any = true;
            all &= gs[i]->fd >= 0 && gs[i]->resumed;
            step |= gs[i]->step;
        }
        if (!any) {
            /* Every client let go: the run goes on to the budget's end, or, the budget
             * spent (a group may have carried it past), stops there (0 is no budget). */
            if (end != UINT64_MAX && uam_machine_icount(m) >= end)
                return UAM_STOP_INSN_LIMIT;
            return uam_machine_run(m, remaining(gs[0]));
        }
        if (!all) {
            uam_stop_reason why = wait_clients(gs, n);
            if (why != UAM_STOP_NONE)
                return why;
            continue;
        }
        const uint64_t done = uam_machine_icount(m);
        uam_stop_reason why = UAM_STOP_INSN_LIMIT;
        if (done < end) {
            uint64_t slice = step ? 1 : SLICE;
            if (slice > end - done)
                slice = end - done;
            why = uam_machine_run(m, slice);
        }
        uam_gdb *by = NULL;   /* the stub a breakpoint or watchpoint is of */
        for (unsigned i = 0; i < n && !by; i++)
            if (!gs[i]->gone && (gs[i]->bp_hit || gs[i]->watch_hit))
                by = gs[i];
        if (why == UAM_STOP_REQUEST && by && by->watch_hit) {
            uam_machine_cancel_stop(m);
            why = UAM_STOP_DEBUG;
        }
        if (why == UAM_STOP_INSN_LIMIT && uam_machine_icount(m) < end) {
            /* A slice ended: a step done, or a Ctrl-C, is told to its client alone. */
            for (unsigned i = 0; i < n; i++) {
                uam_gdb *g = gs[i];
                if (g->gone || !g->resumed)
                    continue;
                if (g->step && uam_hart_icount(uam_machine_hart(m, g->cur)) != g->step_from)
                    tell(g, why);
                else if ((!step || ++g->polls % 4096 == 0) && ctrl_c_pending(g)) {
                    g->interrupted = true;
                    tell(g, UAM_STOP_DEBUG);
                }
            }
            continue;
        }
        if (why == UAM_STOP_GUARD && uam_machine_guard_last_hit(m))
            by = stub_of(gs, n, uam_machine_guard_last_hit(m)->cpu);
        /* A stop of one stub's making goes to it; any other stop to every client. */
        bool ended = false;
        for (unsigned i = 0; i < n; i++)
            if (!gs[i]->gone && (!by || gs[i] == by))
                ended |= tell(gs[i], why);
        if (ended)
            return why;
    }
}


/* ---- a world of several machines (REDESIGN 21.6) --------------------------------- */

/* A Ctrl-C from a client while the world runs (the host loop saw its socket readable): the
 * world stops between two turns. */
static void world_client_readable(void *ctx, int fd)
{
    (void)fd;
    uam_gdb *g = ctx;
    if (g->resumed && !g->interrupted && ctrl_c_pending(g)) {
        g->interrupted = true;
        g->stop_cpu = g->cur;
        uam_world_stop(g->world, 0);
    }
}

static int machine_index(uam_world *w, const uam_machine *m)
{
    for (unsigned k = 0; k < uam_world_nmachines(w); k++)
        if (uam_world_machine(w, k) == m)
            return (int)k;
    return -1;
}

/* g's client hears that the world stopped for another machine's stop, or another client's
 * (all-stop): signal 0, its own thread. */
static void tell_other(uam_gdb *g)
{
    char th[32], buf[64];
    g->stop_cpu = g->cur;
    snprintf(buf, sizeof(buf), "T00%s", thread_field(g, th, sizeof(th)));
    put_packet(g, buf);
    g->resumed = false;
}

/* The world's run is over: every client hears how (the exit status of the run's end, or
 * the stop of the machine that ended it). */
static uam_stop_reason world_over(uam_gdb *const *gs, unsigned n, uam_stop_reason why,
                                  int64_t status)
{
    for (unsigned i = 0; i < n; i++) {
        uam_gdb *g = gs[i];
        if (g->gone || g->fd < 0)
            continue;
        char buf[8];
        snprintf(buf, sizeof(buf), "W%02x", (unsigned)(status & 0xFF));
        put_packet(g, buf);
        g->resumed = false;
    }
    return why;
}

uam_stop_reason uam_gdb_serve_world(uam_world *w, uam_host *h, uam_gdb *const *gs, unsigned n)
{
    if (!n || n > 16 || !w || !h)
        return UAM_STOP_ERROR;
    if (uam_world_require(w, UAM_NEED_ONE_THREAD, "the gdb stub") != UAM_OK)
        return UAM_STOP_ERROR;   /* the threaded runner: refused, the line names it */
    for (unsigned i = 0; i < n; i++) {
        gs[i]->end_icount = UINT64_MAX;
        gs[i]->resumed = gs[i]->gone = false;
        gs[i]->world = w;
    }
    uam_world_set_end(w, UAM_WORLD_END_FIRST);
    bool over = false;   /* the run ended for good: the next resume ends the session */
    uam_stop_reason over_why = UAM_STOP_NONE;
    int64_t over_status = 0;
    for (;;) {
        bool any = false, all = true;
        uam_gdb *stepping = NULL;
        for (unsigned i = 0; i < n; i++) {
            if (gs[i]->gone)
                continue;
            any = true;
            all &= gs[i]->fd >= 0 && gs[i]->resumed;
            if (gs[i]->step && !stepping)
                stepping = gs[i];
        }
        if (!any && !over) {   /* every client let go: the world runs to its end */
            uam_world_run(w, UAM_LINK_NEVER);
            return UAM_STOP_NONE;
        }
        if (!any)
            return over_why;
        if (!all) {
            uam_stop_reason why = wait_clients(gs, n);
            if (why != UAM_STOP_NONE) {
                if (!uam_world_stop_pending(w, NULL))
                    uam_world_stop(w, 130);
                uam_world_run(w, UAM_LINK_NEVER);   /* returns at once, stopped */
                return why;
            }
            continue;
        }
        if (over)
            return world_over(gs, n, over_why, over_status);

        /* Every client let it go: the world runs (or steps), its clients' sockets watched
         * for a Ctrl-C between blocks and while every machine waits for host input. */
        for (unsigned i = 0; i < n; i++)
            if (!gs[i]->gone && gs[i]->fd >= 0)
                uam_host_add_fd(h, gs[i]->fd, world_client_readable, gs[i]);
        bool stepped = false;
        if (stepping) {
            const int k = machine_index(w, stepping->m);
            const uam_hart *sh = uam_machine_hart(stepping->m, stepping->cur);
            while (k >= 0 && uam_world_step(w, (unsigned)k, 1, &stepped)
                   && uam_hart_icount(sh) == stepping->step_from)
                ;
        } else {
            uam_world_run(w, UAM_LINK_NEVER);
        }
        for (unsigned i = 0; i < n; i++)
            if (!gs[i]->gone && gs[i]->fd >= 0)
                uam_host_remove_fd(h, gs[i]->fd);

        int64_t status = 0;
        if (uam_world_stopped(w, &status)) {
            uam_gdb *by = NULL;
            for (unsigned i = 0; i < n && !by; i++)
                if (!gs[i]->gone && gs[i]->interrupted)
                    by = gs[i];
            if (!by)   /* a signal, or the run's end asked for from outside */
                return world_over(gs, n, UAM_STOP_REQUEST, status);
            tell(by, UAM_STOP_DEBUG);   /* the client concerned first, then the others */
            for (unsigned i = 0; i < n; i++)
                if (!gs[i]->gone && gs[i]->resumed)
                    tell_other(gs[i]);
            continue;
        }
        if (stepped) {   /* the step is done: its client hears it, the others all-stop */
            tell(stepping, UAM_STOP_INSN_LIMIT);
            for (unsigned i = 0; i < n; i++)
                if (!gs[i]->gone && gs[i]->resumed)
                    tell_other(gs[i]);
            continue;
        }
        /* The first machine that stopped: a breakpoint, watchpoint or guard of a stub of it
         * stops the world (the machines behind it ran up to its time) and it takes part again
         * when the world goes on; any other stop ends the run. */
        const int first = uam_world_ended_by(w);
        const bool caught = uam_world_caught_stop(w) >= 0;
        uam_gdb *by = NULL;
        uam_stop_reason why = first >= 0 ? uam_world_reason(w, (unsigned)first)
                                         : UAM_STOP_DEADLOCK;
        if (first >= 0) {
            uam_machine *fm = uam_world_machine(w, (unsigned)first);
            for (unsigned i = 0; i < n && !by; i++)
                if (!gs[i]->gone && gs[i]->m == fm && (gs[i]->bp_hit || gs[i]->watch_hit))
                    by = gs[i];
            if (why == UAM_STOP_GUARD && uam_machine_guard_last_hit(fm))
                for (unsigned i = 0; i < n && !by; i++)
                    if (!gs[i]->gone && gs[i]->m == fm
                        && own(gs[i], uam_machine_guard_last_hit(fm)->cpu))
                        by = gs[i];
            if (why == UAM_STOP_REQUEST && by && by->watch_hit) {
                uam_machine_cancel_stop(fm);
                why = UAM_STOP_DEBUG;
            }
            if (by && caught) {
                /* inside a catch-up of a remote window's owner: the reader's access saw it
                 * short of the access's time; the stop is shown, the run is over */
                uam_log(UAM_LOG_WARN, "gdb", "%s stopped inside a catch-up (a remote window's "
                        "access of another machine): the world's run has ended, going on ends "
                        "the session", uam_machine_name(fm));
                over = true;
                over_why = why;
            } else if (by) {
                /* the other machines' debugger stops of this run go on with it */
                for (unsigned k = 0; k < uam_world_nmachines(w); k++) {
                    uam_machine *km = uam_world_machine(w, k);
                    uam_stop_reason kr = uam_world_reason(w, k);
                    bool claimed = (int)k == first;
                    for (unsigned i = 0; i < n && !claimed; i++)
                        claimed = !gs[i]->gone && gs[i]->m == km
                                  && (gs[i]->bp_hit || gs[i]->watch_hit
                                      || kr == UAM_STOP_GUARD);
                    if (!claimed || kr == UAM_STOP_NONE)
                        continue;
                    if (kr == UAM_STOP_REQUEST)
                        uam_machine_cancel_stop(km);
                    uam_world_resume(w, k);
                }
            }
        }
        if (!by && first >= 0 && (why == UAM_STOP_REQUEST || why == UAM_STOP_HALT))
            return world_over(gs, n, why,
                              uam_machine_stop_status(uam_world_machine(w, (unsigned)first)));
        if (!by && first >= 0) {   /* a fault, an error, a time limit: shown, the run is over */
            over = true;
            over_why = why;
            over_status = uam_machine_stop_status(uam_world_machine(w, (unsigned)first));
        }
        /* The client concerned first (the stub of the stop, else those of the machine that
         * stopped, else every one when none did), then the others. */
        uam_machine *fm = first >= 0 ? uam_world_machine(w, (unsigned)first) : NULL;
        for (unsigned i = 0; i < n; i++)
            if (!gs[i]->gone && gs[i]->resumed
                && (gs[i] == by || (!by && (!fm || gs[i]->m == fm))))
                tell(gs[i], why);
        for (unsigned i = 0; i < n; i++)
            if (!gs[i]->gone && gs[i]->resumed)
                tell_other(gs[i]);
    }
}

uam_stop_reason uam_gdb_serve(uam_gdb *g, uint64_t max_insns)
{
    return uam_gdb_serve_all(&g, 1, max_insns);
}

/* "monitor CMD": the hex-encoded command to the handler, its text back as O packets. */
static void handle_rcmd(uam_gdb *g, const char *hex)
{
    size_t n = strlen(hex) / 2;
    char *cmd = malloc(n + 1);
    if (!cmd) {
        put_packet(g, "E01");
        return;
    }
    for (size_t i = 0; i < n; i++) {
        int h = hexval(hex[2 * i]), l = hexval(hex[2 * i + 1]);
        cmd[i] = (char)(h < 0 || l < 0 ? '?' : (h << 4) | l);
    }
    cmd[n] = 0;
    char *text = g->rcmd(g->rcmd_ctx, cmd);
    free(cmd);
    const size_t chunk = (PKT_MAX - 8) / 2;
    for (size_t off = 0, len = text ? strlen(text) : 0; off < len; off += chunk) {
        char *o = g->out;
        *o++ = 'O';
        for (size_t i = off; i < len && i < off + chunk; i++) {
            *o++ = hexd[(unsigned char)text[i] >> 4];
            *o++ = hexd[(unsigned char)text[i] & 15];
        }
        *o = 0;
        put_packet(g, g->out);
    }
    free(text);
    put_packet(g, "OK");
}

void uam_gdb_set_rcmd(uam_gdb *g, uam_gdb_rcmd_fn fn, void *ctx)
{
    g->rcmd = fn;
    g->rcmd_ctx = ctx;
}

/* ---- lifecycle ------------------------------------------------------------- */

/* What a hart is to a stub: its ISA's name, and its byte order where the ISA has either. */
static const char *hart_kind(const uam_hart *h, char *buf, size_t n)
{
    const uam_isa *isa = uam_hart_isa(h);
    if (isa->byte_order == UAM_ORDER_CHOSEN || isa->byte_order == UAM_ORDER_SWITCHABLE)
        snprintf(buf, n, "%s %s-endian", isa->name, uam_hart_big_endian(h) ? "big" : "little");
    else
        snprintf(buf, n, "%s", isa->name);
    return buf;
}

uam_gdb *uam_gdb_create(uam_machine *m, uam_hart *of)
{
    const uam_hart *first = uam_machine_hart(m, 0);   /* without `of`, every hart is like it */
    if (!first) {
        uam_log(UAM_LOG_ERROR, "gdb", "machine %s has no hart", uam_machine_name(m));
        return NULL;
    }
    const uam_hart *like = of ? of : first;
    for (unsigned i = 0; !of && i < uam_machine_ncpus(m); i++) {
        const uam_hart *h = uam_machine_hart(m, i);
        if (uam_hart_isa(h) != uam_hart_isa(first) || uam_hart_big_endian(h) != uam_hart_big_endian(first)) {
            char a[48], b[48];
            uam_log(UAM_LOG_ERROR, "gdb", "machine %s has harts of %s and %s: a stub serves "
                    "one ISA in one byte order", uam_machine_name(m),
                    hart_kind(first, a, sizeof(a)), hart_kind(h, b, sizeof(b)));
            return NULL;
        }
    }
    bool found = !of;
    for (unsigned i = 0; !found && i < uam_machine_ncpus(m); i++)
        found = uam_machine_hart(m, i) == of;
    if (!found) {
        uam_log(UAM_LOG_ERROR, "gdb", "the hart is not of machine %s", uam_machine_name(m));
        return NULL;
    }
    const uam_isa *isa = uam_hart_isa(like);
    if (!isa->gdb) {
        uam_log(UAM_LOG_ERROR, "gdb", "ISA %s has no debugger description", isa->name);
        return NULL;
    }
    uam_gdb *g = calloc(1, sizeof(*g));
    if (!g)
        return NULL;
    g->m = m;
    g->isa = isa;
    g->listen_fd = g->fd = -1;
    g->big = uam_hart_big_endian(like);
    hart_kind(like, g->kind, sizeof(g->kind));
    while (!own(g, g->cur))   /* the first thread selected */
        g->cur++;
    return g;
}

/* "hart0, hart2" (the stub's harts) into buf. */
static const char *hart_list(const uam_gdb *g, char *buf, size_t n)
{
    size_t k = 0;
    buf[0] = 0;
    for (unsigned i = 0; i < uam_machine_ncpus(g->m) && k < n; i++)
        if (own(g, i))
            k += (size_t)snprintf(buf + k, n - k, "%s%s", k ? ", " : "",
                                  uam_brick_name(uam_hart_brick(uam_machine_hart(g->m, i))));
    return buf;
}

uam_status uam_gdb_open(uam_gdb *g, const char *port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)atoi(port)),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (fd < 0)
        return UAM_ERR_INVALID;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 1) != 0) {
        uam_log(UAM_LOG_ERROR, "gdb", "cannot listen on port %s: %s", port, strerror(errno));
        close(fd);
        return UAM_ERR_INVALID;
    }
    g->listen_fd = fd;
    bool alone = true;
    for (unsigned i = 0; i < uam_machine_ncpus(g->m); i++)
        alone &= own(g, i);
    char harts[256];
    if (alone)
        uam_log(UAM_LOG_WARN, "gdb", "waiting for gdb on localhost:%s", port);
    else
        uam_log(UAM_LOG_WARN, "gdb", "waiting for gdb on localhost:%s for the %s harts (%s)", port,
                g->kind, hart_list(g, harts, sizeof(harts)));
    return UAM_OK;
}

uam_status uam_gdb_listen(uam_gdb *g, const char *port)
{
    uam_status st = uam_gdb_open(g, port);
    if (st != UAM_OK)
        return st;
    int c, one = 1;
    do {
        c = accept(g->listen_fd, NULL, NULL);
    } while (c < 0 && errno == EINTR && !uam_machine_stop_pending(g->m));
    if (c < 0)
        return UAM_ERR_INVALID;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    g->fd = c;
    uam_log(UAM_LOG_WARN, "gdb", "gdb connected");
    return UAM_OK;
}

uam_machine *uam_gdb_machine(const uam_gdb *g)
{
    return g ? g->m : NULL;
}

void uam_gdb_destroy(uam_gdb *g)
{
    if (!g)
        return;
    clear_points(g);
    if (g->fd >= 0)
        close(g->fd);
    if (g->listen_fd >= 0)
        close(g->listen_fd);
    free(g);
}
