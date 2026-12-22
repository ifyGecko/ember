/*
 * monitor_inspect.c - The monitor's commands that look at and change the machine:
 * regs, reg, x, write, load, dump, map, history, bt.
 *
 * Memory and registers are accessed as a debugger does (uam/debug.h), no device side
 * effects: the registers of the client's hart ("hart NAME"), or of the one hart= names;
 * memory in the space that hart executes in, or in the one space= names, a virtual address
 * translated as that hart (else the first that executes in the space) maps it. Everything
 * here but "map" needs the machine stopped.
 */
#define _POSIX_C_SOURCE 200809L   /* open_memstream */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/debug.h"
#include "monitor_int.h"

#define X_MAX    (64u << 10)    /* bytes "x" shows at most */
#define LOAD_MAX (64u << 20)    /* bytes "load" takes at most */

static bool big_endian(const uam_cpu *cpu)
{
    return (cpu->endian & UAM_ACC_BE) != 0;
}

/* Lines a FILE-writing function produced, as output lines of the call. */
typedef void (*to_file_fn)(void *ctx, FILE *out);

static bool print_from(uam_monitor_call *c, to_file_fn fn, void *ctx, const char *skip_prefix,
                       size_t last_n)
{
    char *text = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&text, &len);
    if (!f) {
        uam_monitor_fail(c, "%s: %s", uam_monitor_arg(c, 0), strerror(errno));
        return false;
    }
    fn(ctx, f);
    fclose(f);
    /* Count lines to keep only the last N (0: all). */
    size_t total = 0;
    for (size_t i = 0; i < len; i++)
        total += text[i] == '\n';
    size_t first = last_n && total > last_n ? total - last_n : 0, at = 0;
    for (char *p = text, *nl; p && *p; p = nl ? nl + 1 : NULL, at++) {
        nl = strchr(p, '\n');
        if (nl)
            *nl = 0;
        if (at < first)
            continue;
        size_t k = skip_prefix ? strlen(skip_prefix) : 0;
        uam_monitor_print(c, "%s", k && !strncmp(p, skip_prefix, k) ? p + k : p);
    }
    free(text);
    return true;
}

/* ---- registers --------------------------------------------------------------- */

static void reg_text(uam_cpu *cpu, unsigned r, char *buf, size_t n)
{
    unsigned size = uam_debug_reg_size(cpu, r);
    uint8_t wide[UAM_DEBUG_REG_MAX];
    uint64_t v = 0;
    if (!uam_debug_reg_read(cpu, r, &v, wide)) {
        snprintf(buf, n, "?");
        return;
    }
    if (size <= 8) {
        snprintf(buf, n, "0x%0*llx", (int)(2 * size), (unsigned long long)v);
        return;
    }
    /* Wider: most significant byte first. */
    size_t o = (size_t)snprintf(buf, n, "0x");
    for (unsigned i = 0; i < size && o + 3 <= n; i++) {
        unsigned b = big_endian(cpu) ? i : size - 1 - i;
        o += (size_t)snprintf(buf + o, n - o, "%02x", wide[b]);
    }
}

typedef struct reg_walk {
    uam_monitor_call *c;
    uam_cpu          *cpu;
} reg_walk;

static void put_reg(void *ctx, const char *name, unsigned regno)
{
    reg_walk *w = ctx;
    char text[2 * UAM_DEBUG_REG_MAX + 4];
    reg_text(w->cpu, regno, text, sizeof(text));
    uam_monitor_field(w->c, name, "%s", text);
}

static bool have_regs(uam_monitor_call *c, uam_cpu *cpu)
{
    if (!uam_debug_reg_count(cpu)) {
        uam_monitor_fail(c, "%s: this ISA has no register view", uam_monitor_arg(c, 0));
        return false;
    }
    return true;
}

/* The hart a register command acts on: hart=, else the client's. NULL: the call failed. */
static uam_cpu *hart_of(uam_monitor_call *c)
{
    uam_name_where w;
    return uam_monitor_where(c, UAM_SEL_HART | UAM_MONITOR_SEL_OWN, &w) ? uam_hart_cpu(w.hart)
                                                                         : NULL;
}

static void cmd_regs(uam_monitor_call *c, void *ctx)
{
    (void)ctx;
    uam_cpu *cpu = hart_of(c);
    if (!cpu)
        return;
    if (uam_monitor_argc(c) != 1) {
        uam_monitor_fail(c, "regs [hart=NAME]");
        return;
    }
    if (!have_regs(c, cpu))
        return;
    reg_walk w = { c, cpu };
    uam_isa_reg_names(cpu->isa, put_reg, &w);
}

typedef struct name_buf {
    char  *p;
    size_t n, cap;
} name_buf;

static void list_name(void *ctx, const char *name, unsigned regno)
{
    name_buf *b = ctx;
    (void)regno;
    size_t k = strlen(name);
    if (b->n + k + 2 > b->cap)
        return;
    if (b->n)
        b->p[b->n++] = ' ';
    memcpy(b->p + b->n, name, k + 1);
    b->n += k;
}

static void cmd_reg(uam_monitor_call *c, void *ctx)
{
    (void)ctx;
    uam_cpu *cpu = hart_of(c);
    if (!cpu || !have_regs(c, cpu))
        return;
    int argc = uam_monitor_argc(c);
    const char *name = uam_monitor_arg(c, 1);
    unsigned r;
    if (argc < 2 || argc > 3) {
        uam_monitor_fail(c, "reg: NAME [VALUE] [hart=NAME]");
        return;
    }
    if (!uam_isa_reg_by_name(cpu->isa, name, &r)) {
        char names[2048];
        name_buf b = { names, 0, sizeof(names) };
        names[0] = 0;
        uam_isa_reg_names(cpu->isa, list_name, &b);
        uam_monitor_fail(c, "reg: no register '%s' (registers: %s)", name, names);
        return;
    }
    if (argc == 3) {
        char *end;
        const char *t = uam_monitor_arg(c, 2);
        uint64_t v = strtoull(t, &end, 0);
        if (end == t || *end) {
            uam_monitor_fail(c, "reg: '%s' is not a number", t);
            return;
        }
        if (uam_debug_reg_size(cpu, r) > 8) {
            uam_monitor_fail(c, "reg: %s is wider than 64 bits; it cannot be set here", name);
            return;
        }
        if (!mon_may_write(c, "reg: a register write"))
            return;
        if (!uam_debug_reg_write(cpu, r, v, NULL)) {
            uam_monitor_fail(c, "reg: %s cannot be written", name);
            return;
        }
    }
    char text[2 * UAM_DEBUG_REG_MAX + 4];
    reg_text(cpu, r, text, sizeof(text));
    uam_monitor_field(c, name, "%s", text);
}

/* ---- memory -------------------------------------------------------------------- */

static unsigned parse_width(const char *s)
{
    if (!s)
        return 1;
    if (!strcmp(s, "w1")) return 1;
    if (!strcmp(s, "w2")) return 2;
    if (!strcmp(s, "w4")) return 4;
    if (!strcmp(s, "w8")) return 8;
    return 0;
}

static uint64_t word_at(const uint8_t *p, unsigned w, bool big)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < w; i++)
        v |= (uint64_t)p[i] << (8 * (big ? w - 1 - i : i));
    return v;
}

/* Lines of "ADDR: bytes |text|" (width 1) or "ADDR: words" (2, 4, 8 in target order). */
static void hex_lines(uam_monitor_call *c, uint64_t addr, const uint8_t *buf, uint64_t len,
                      unsigned w, bool big)
{
    const unsigned per = 16;
    for (uint64_t i = 0; i < len; i += per) {
        char line[200];
        size_t o = (size_t)snprintf(line, sizeof(line), "%016llx:", (unsigned long long)(addr + i));
        uint64_t n = len - i < per ? len - i : per;
        if (w == 1) {
            char asc[17] = "";
            for (unsigned k = 0; k < per; k++) {
                if (k < n) {
                    o += (size_t)snprintf(line + o, sizeof(line) - o, " %02x", buf[i + k]);
                    asc[k] = buf[i + k] >= 0x20 && buf[i + k] < 0x7f ? (char)buf[i + k] : '.';
                } else {
                    o += (size_t)snprintf(line + o, sizeof(line) - o, "   ");
                }
            }
            snprintf(line + o, sizeof(line) - o, "  |%s|", asc);
        } else {
            for (uint64_t k = 0; k + w <= n; k += w)
                o += (size_t)snprintf(line + o, sizeof(line) - o, " 0x%0*llx", (int)(2 * w),
                                      (unsigned long long)word_at(buf + i + k, w, big));
        }
        uam_monitor_print(c, "%s", line);
    }
}

/* Where a memory command reads and writes: hart= and space=, else the client's hart. */
static bool mem_where(uam_monitor_call *c, uam_name_where *w)
{
    return uam_monitor_where(c, UAM_SEL_HART | UAM_SEL_SPACE | UAM_MONITOR_SEL_OWN, w);
}

/* Words in the translating hart's byte order; in a space no hart executes in, the
 * client's hart's (the hart a tool means, as the core takes it there). */
static bool mem_big(uam_monitor_call *c, const uam_name_where *w)
{
    return uam_hart_big_endian(w->xlate ? w->xlate : uam_monitor_hart(c));
}

static bool no_xlate(const uam_name_where *w, uint64_t addr, bool phys, char *why, size_t n)
{
    if (w->xlate || phys)
        return false;
    snprintf(why, n, "no hart executes in space %s to translate virtual 0x%llx (p: gives a "
             "physical address)", uam_brick_name(uam_space_brick(w->space)),
             (unsigned long long)addr);
    return true;
}

static uint64_t mem_read(const uam_name_where *w, uint64_t addr, bool phys, void *buf,
                         uint64_t len, char *why, size_t n)
{
    if (no_xlate(w, addr, phys, why, n))
        return 0;
    return w->xlate ? uam_debug_read(w->xlate, addr, phys, buf, len, why, n)
                    : uam_debug_read_space(w->space, addr, buf, len, why, n);
}

static uint64_t mem_write(const uam_name_where *w, uint64_t addr, bool phys, const void *buf,
                          uint64_t len, char *why, size_t n)
{
    if (no_xlate(w, addr, phys, why, n))
        return 0;
    return w->xlate ? uam_debug_write(w->xlate, addr, phys, buf, len, why, n)
                    : uam_debug_write_space(w->space, addr, buf, len, why, n);
}

static bool get_addr(uam_monitor_call *c, int i, uint64_t *addr, bool *phys)
{
    const char *t = uam_monitor_arg(c, i);
    if (!t || !uam_debug_parse_addr(t, addr, phys)) {
        uam_monitor_fail(c, "%s: '%s' is not an address ([p:]ADDR)", uam_monitor_arg(c, 0),
                         t ? t : "");
        return false;
    }
    return true;
}

static void cmd_x(uam_monitor_call *c, void *ctx)
{
    (void)ctx;
    uam_name_where wh;
    if (!mem_where(c, &wh))
        return;
    int argc = uam_monitor_argc(c);
    uint64_t addr, len = 64;
    bool phys;
    if (argc < 2 || argc > 4) {
        uam_monitor_fail(c, "x: [p:]ADDR [LEN] [w1|w2|w4|w8] [hart=NAME] [space=NAME]");
        return;
    }
    if (!get_addr(c, 1, &addr, &phys))
        return;
    unsigned w = 1;
    for (int i = 2; i < argc; i++) {
        const char *t = uam_monitor_arg(c, i);
        char *end;
        if (t[0] == 'w') {
            if (!(w = parse_width(t))) {
                uam_monitor_fail(c, "x: the width is w1, w2, w4 or w8");
                return;
            }
        } else {
            len = strtoull(t, &end, 0);
            if (end == t || *end || !len || len > X_MAX) {
                uam_monitor_fail(c, "x: LEN is 1 to %u bytes", X_MAX);
                return;
            }
        }
    }
    len -= len % w;
    if (!len) {
        uam_monitor_fail(c, "x: LEN is less than one word");
        return;
    }
    uint8_t *buf = malloc(len);
    if (!buf) {
        uam_monitor_fail(c, "x: out of memory");
        return;
    }
    char why[256] = "";
    uint64_t got = mem_read(&wh, addr, phys, buf, len, why, sizeof(why));
    got -= got % w;
    if (!got)
        uam_monitor_fail(c, "x: %s", why);
    else {
        hex_lines(c, addr, buf, got, w, mem_big(c, &wh));
        if (got < len)
            uam_monitor_field(c, "short", "%llu of %llu bytes: %s", (unsigned long long)got,
                              (unsigned long long)len, why);
    }
    free(buf);
}

static void cmd_write(uam_monitor_call *c, void *ctx)
{
    (void)ctx;
    uam_name_where wh;
    if (!mem_where(c, &wh))
        return;
    int argc = uam_monitor_argc(c);
    uint64_t addr;
    bool phys;
    unsigned w;
    if (argc < 4 || !(w = parse_width(uam_monitor_arg(c, 2)))) {
        uam_monitor_fail(c, "write: [p:]ADDR w1|w2|w4|w8 VALUE... [hart=NAME] [space=NAME]");
        return;
    }
    if (!get_addr(c, 1, &addr, &phys))
        return;
    size_t n = (size_t)(argc - 3) * w;
    uint8_t *buf = malloc(n);
    if (!buf) {
        uam_monitor_fail(c, "write: out of memory");
        return;
    }
    const bool big = mem_big(c, &wh);
    for (int i = 3; i < argc; i++) {
        const char *t = uam_monitor_arg(c, i);
        char *end;
        uint64_t v = strtoull(t, &end, 0);
        if (end == t || *end || (w < 8 && v >> (8 * w))) {
            uam_monitor_fail(c, "write: '%s' is not a %u-byte value", t, w);
            free(buf);
            return;
        }
        uint8_t *p = buf + (size_t)(i - 3) * w;
        for (unsigned k = 0; k < w; k++)
            p[k] = (uint8_t)(v >> (8 * (big ? w - 1 - k : k)));
    }
    char why[256] = "";
    if (!mon_may_write(c, "write: a memory write")) {
        free(buf);
        return;
    }
    uint64_t done = mem_write(&wh, addr, phys, buf, n, why, sizeof(why));
    free(buf);
    if (done < n)
        uam_monitor_fail(c, "write: %llu of %zu bytes written: %s", (unsigned long long)done, n,
                         why);
    else
        uam_monitor_field(c, "written", "%zu", n);
}

static void cmd_load(uam_monitor_call *c, void *ctx)
{
    (void)ctx;
    uam_name_where wh;
    if (!mem_where(c, &wh))
        return;
    uint64_t addr;
    bool phys;
    if (uam_monitor_argc(c) != 3) {
        uam_monitor_fail(c, "load: [p:]ADDR FILE [hart=NAME] [space=NAME]");
        return;
    }
    if (!get_addr(c, 1, &addr, &phys) || !mon_may_write(c, "load: a memory write"))
        return;
    const char *path = uam_monitor_arg(c, 2);
    FILE *f = fopen(path, "rb");
    if (!f) {
        uam_monitor_fail(c, "load: %s: %s", path, strerror(errno));
        return;
    }
    uint8_t *buf = malloc(LOAD_MAX);
    size_t n = buf ? fread(buf, 1, LOAD_MAX, f) : 0;
    bool more = buf && fgetc(f) != EOF;
    fclose(f);
    if (!buf || more) {
        uam_monitor_fail(c, buf ? "load: %s is larger than 64 MiB" : "load: out of memory", path);
        free(buf);
        return;
    }
    char why[256] = "";
    uint64_t done = mem_write(&wh, addr, phys, buf, n, why, sizeof(why));
    free(buf);
    if (done < n)
        uam_monitor_fail(c, "load: %llu of %zu bytes written: %s", (unsigned long long)done, n, why);
    else
        uam_monitor_field(c, "written", "%zu", n);
}

static void cmd_dump(uam_monitor_call *c, void *ctx)
{
    (void)ctx;
    uam_name_where wh;
    if (!mem_where(c, &wh))
        return;
    uam_debug_range r;
    if (uam_monitor_argc(c) != 2 || !uam_debug_parse_range(uam_monitor_arg(c, 1), &r)) {
        uam_monitor_fail(c, "dump: [p:]ADDR+LEN[=FILE] [hart=NAME] [space=NAME] (LEN with K/M/G, "
                         "at most 1G)");
        return;
    }
    if (!r.file && r.len > X_MAX) {
        uam_monitor_fail(c, "dump: more than %u bytes goes to a file (=FILE)", X_MAX);
        return;
    }
    uint8_t *buf = malloc(r.len);
    if (!buf) {
        uam_monitor_fail(c, "dump: out of memory");
        return;
    }
    char why[256] = "";
    uint64_t got = mem_read(&wh, r.addr, r.phys, buf, r.len, why, sizeof(why));
    if (!got) {
        uam_monitor_fail(c, "dump: %s", why);
    } else if (r.file) {
        FILE *f = fopen(r.file, "wb");
        bool ok = f && fwrite(buf, 1, got, f) == got;
        if (f && fclose(f) != 0)
            ok = false;
        if (!ok)
            uam_monitor_fail(c, "dump: cannot write %s", r.file);
        else
            uam_monitor_field(c, "written", "%llu", (unsigned long long)got);
    } else {
        hex_lines(c, r.addr, buf, got, 1, false);
    }
    if (got && got < r.len && !r.file)
        uam_monitor_field(c, "short", "%llu of %llu bytes: %s", (unsigned long long)got,
                          (unsigned long long)r.len, why);
    else if (got && got < r.len)
        uam_monitor_field(c, "short", "%s", why);
    free(buf);
}

/* ---- the bus, the history, the call chain -------------------------------------- */

static void map_to(void *ctx, FILE *out) { uam_machine_dump_map(ctx, out); }
static void space_map_to(void *ctx, FILE *out) { uam_space_dump_map(ctx, out); }

static void cmd_map(uam_monitor_call *c, void *ctx)
{
    (void)ctx;
    uam_name_where w;
    const bool one = uam_monitor_argc(c) > 1;   /* space=NAME: that space's map alone */
    if (!uam_monitor_where(c, UAM_SEL_SPACE, &w))
        return;
    if (uam_monitor_argc(c) != 1) {
        uam_monitor_fail(c, "map [space=NAME]");
        return;
    }
    if (one)
        print_from(c, space_map_to, w.space, "  ", 0);
    else
        print_from(c, map_to, uam_monitor_machine(uam_monitor_of(c)), "  ", 0);
}

static void history_to(void *ctx, FILE *out) { uam_hart_history_print(ctx, out, ""); }

/* The machine's histories (uam_history_create): cleared, or removed. */
static void histories(uam_machine *m, bool remove)
{
    for (unsigned k = uam_machine_ninstruments(m); k-- > 0;) {
        uam_instrument *i = uam_machine_instrument_at(m, k);
        if (strcmp(uam_brick_type_name(&i->brick), "history"))
            continue;
        if (remove)
            uam_instrument_remove(i);
        else
            uam_history_clear(i);
    }
}

static void cmd_history(uam_monitor_call *c, void *ctx)
{
    (void)ctx;
    uam_machine *m = uam_monitor_machine(uam_monitor_of(c));
    uam_name_where w;
    if (!uam_monitor_where(c, UAM_SEL_HART, &w))
        return;
    uam_hart *h = w.hart ? w.hart : uam_monitor_hart(c);   /* the one shown */
    uint64_t n = 0;
    const char *sub = uam_monitor_arg(c, 1);
    if (sub && (!strcmp(sub, "on") || !strcmp(sub, "off") || !strcmp(sub, "clear"))) {
        if (!strcmp(sub, "clear")) {
            histories(m, false);
            return;
        }
        uint64_t keep = 0;
        if (!strcmp(sub, "on")) {
            char *end;
            const char *t = uam_monitor_arg(c, 2);
            keep = t ? strtoull(t, &end, 0) : 64;
            if ((t && (end == t || *end)) || !keep || keep > (1u << 20)) {
                uam_monitor_fail(c, "history on [N] [hart=NAME]: N events kept per hart, 1 to %u",
                                 1u << 20);
                return;
            }
        }
        histories(m, true);   /* on every hart (or hart=), as many as asked for */
        if (keep && !uam_history_create(m, "history", w.hart ? uam_hart_brick(w.hart) : NULL,
                                        (uint32_t)keep))
            uam_monitor_fail(c, "history: cannot keep one (see the log)");
        else
            uam_monitor_field(c, "kept", "%llu", (unsigned long long)keep);
        return;
    }
    if (uam_monitor_argc(c) > 1) {
        char *end;
        const char *t = uam_monitor_arg(c, 1);
        n = strtoull(t, &end, 0);
        if (end == t || *end || !n) {
            uam_monitor_fail(c, "history: N, how many of the last events");
            return;
        }
    }
    if (!h || !uam_hart_history_on(h)) {
        uam_monitor_fail(c, "history: none is kept for %s (history on N, or --history N)",
                         h ? uam_brick_name(uam_hart_brick(h)) : "?");
        return;
    }
    print_from(c, history_to, h, "  ", (size_t)n);
}

typedef struct bt_args {
    uam_machine     *m;
    unsigned         cpu;
    uam_symbolize_fn sym;
    void            *sym_ctx;
} bt_args;

static void bt_to(void *ctx, FILE *out)
{
    bt_args *a = ctx;
    uam_frames_backtrace_print(uam_machine_find_instrument_type(a->m, "frames"), a->cpu, out, "",
                               a->sym, a->sym_ctx);
}

static void cmd_bt(uam_monitor_call *c, void *ctx)
{
    (void)ctx;
    uam_monitor *mon = uam_monitor_of(c);
    uam_name_where w;
    if (!uam_monitor_where(c, UAM_SEL_HART | UAM_MONITOR_SEL_OWN, &w))
        return;
    if (uam_monitor_argc(c) != 1) {
        uam_monitor_fail(c, "bt [hart=NAME]");
        return;
    }
    bt_args a = { uam_monitor_machine(mon), uam_hart_index(w.hart), NULL, NULL };
    a.sym = mon_symbolizer(mon, &a.sym_ctx);
    if (!uam_frames_state(uam_machine_find_instrument_type(a.m, "frames"), a.cpu)) {
        uam_monitor_fail(c, "bt: calls are not tracked (start the run with --backtrace)");
        return;
    }
    size_t before = uam_monitor_lines(c);
    print_from(c, bt_to, &a, NULL, 0);
    if (uam_monitor_lines(c) == before)
        uam_monitor_print(c, "(no calls)");
}

uam_status mon_add_inspect_commands(uam_monitor *mon)
{
    static const struct {
        const char *name, *usage, *help;
        unsigned    flags;
        uam_monitor_fn fn;
    } cmds[] = {
        { "regs", "[hart=NAME]", "the hart's registers, as the debugger view names them",
          UAM_MONITOR_STOPPED_ONLY, cmd_regs },
        { "reg", "NAME [VALUE] [hart=NAME]", "one register; with VALUE, set it first",
          UAM_MONITOR_STOPPED_ONLY | UAM_MONITOR_CHANGES, cmd_reg },
        { "x", "[p:]ADDR [LEN] [w1|w2|w4|w8] [hart=NAME] [space=NAME]",
          "show memory (64 bytes; p: physical)", UAM_MONITOR_STOPPED_ONLY, cmd_x },
        { "write", "[p:]ADDR w1|w2|w4|w8 VALUE... [hart=NAME] [space=NAME]",
          "write values to memory, in target order",
          UAM_MONITOR_STOPPED_ONLY | UAM_MONITOR_CHANGES, cmd_write },
        { "load", "[p:]ADDR FILE [hart=NAME] [space=NAME]", "write a file's bytes to memory",
          UAM_MONITOR_STOPPED_ONLY | UAM_MONITOR_CHANGES, cmd_load },
        { "dump", "[p:]ADDR+LEN[=FILE] [hart=NAME] [space=NAME]",
          "memory as --dump-mem: shown, or raw to FILE", UAM_MONITOR_STOPPED_ONLY, cmd_dump },
        { "map", "[space=NAME]", "the address spaces (or one): every region, its kind, priority "
          "and name", 0, cmd_map },
        { "history", "[N] | on [N] | off | clear [hart=NAME]",
          "the last N blocks, exceptions and interrupts; keep them (on), or not",
          UAM_MONITOR_STOPPED_ONLY, cmd_history },
        { "bt", "[hart=NAME]", "the call chain (--backtrace)", UAM_MONITOR_STOPPED_ONLY, cmd_bt },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        uam_status st = uam_monitor_add_command(mon, cmds[i].name, cmds[i].usage, cmds[i].help,
                                                cmds[i].flags, cmds[i].fn, mon);
        if (st != UAM_OK)
            return st;
    }
    return UAM_OK;
}
