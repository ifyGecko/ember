/*
 * runner.c - The stock command-line runner (uam/runner.h).
 *
 * Exit status:
 *   finisher/halt status when the firmware ends the simulation: 0 = pass, a status of
 *   1..123 (or 130) as it is, any other status 1,
 *   124 instruction or virtual-time limit (0 when --link-stop-at was reached),
 *   125 deadlock, 126 internal error, fault loop or any other stop, 127 debug trap,
 *   breakpoint or a rule's stop, 128 livelock (waiting while timers keep firing, and
 *   no console or network input that could wake the hart), 129 a --guard stopped the
 *   run, 130 interrupted (SIGINT/SIGTERM), 131 an unmapped access under
 *   --unknown-mmio stop, 132 the link hub went away, 133 a --replay whose digests do
 *   not agree or that diverged, 2 usage or setup error (a monitor that cannot be set up
 *   included).
 * With --fuzz-replay, the most severe verdict of any input instead (uam/fuzz.h):
 *   0 ok, 20 crash (fault), 21 crash (oracle), 22 hang, 23 timeout, 24 rejected (the
 *   input route refused it), 25 crash (guard), 26 an input whose run depended on memory
 *   nothing wrote (--fuzz-uninit; below a timeout, above a rejection), 27 another machine
 *   of a board of several stopped first (crash-peer); of several crashes, the first one's.
 * A fuzz run that stops on an error (an internal error of the core, a lost
 * frontend) exits 2; one interrupted, 130.
 */
#include <getopt.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "uam/audio.h"
#include "uam/video.h"
#include "uam/gfx_sink.h"
#include "uam/input.h"
#include "uam/boards.h"
#include "uam/coverage.h"
#include "uam/debug.h"
#include "uam/frames.h"
#include "uam/fuzz.h"
#include "uam/gdbstub.h"
#include "uam/guard.h"
#include "uam/host.h"
#include "uam/loader.h"
#include "uam/machine.h"
#include "uam/monitor.h"
#include "uam/name.h"
#include "uam/record.h"
#include "uam/rules.h"
#include "uam/runner.h"

#include "plug.h"
#include "prefix.h"
#include "trace.h"
#include "uam/snapshot.h"
#include "uam/uninit.h"
#include "uam/wait.h"
#include "uam/world.h"

#define MAX_LIST 64

/* A growable list of addresses (--log-pc, --break): no limit on how many are given. Each
 * has the hart its hart= named ("": every hart). */
typedef struct pc_list {
    uint64_t *pc;
    char    (*hart)[UAM_NAME_MAX];
    char    (*mach)[UAM_NAME_MAX];   /* the machine it names ("": none) */
    unsigned  n, cap;
} pc_list;

/* The machine an option names: by its item machine=NAME, else by the machine part of its
 * hart= or space= (MACHINE/NAME); "" when none. On a board of several machines an option
 * that acts in a machine must name one; on a board of one, machine= must name its one. */
typedef struct opt_mach {
    char name[UAM_NAME_MAX];
    bool item;   /* machine= was given */
} opt_mach;

/* Every machine an option named, for the check once the board is built. */
typedef struct mach_ref {
    const char *opt;
    opt_mach    m;
} mach_ref;

/*
 * A pc option's value: a number, or SYM[+OFF] (an ELF symbol of the image, resolved once
 * it is loaded; resolve_syms). The value goes to *dst, or to list->pc[idx] when the
 * option fills a growing list.
 */
typedef struct sym_ref {
    const char *opt, *text;
    uint64_t   *dst;
    struct pc_list *list;
    unsigned    idx;
    char        mach[UAM_NAME_MAX];   /* a world of several machines: whose image */
} sym_ref;

typedef struct sym_refs {
    sym_ref *r;
    unsigned n, cap;
} sym_refs;

/* A number (the whole of arg) in *out, or a symbol reference noted in refs. false: neither. */
static bool pc_arg(sym_refs *refs, const char *opt, const char *arg, uint64_t *out,
                   struct pc_list *list, unsigned idx, const char *mach)
{
    char *end;
    if (arg[0] >= '0' && arg[0] <= '9') {
        *out = strtoull(arg, &end, 0);
        return !*end;
    }
    if (!arg[0] || arg[0] == '+')
        return false;
    if (refs->n == refs->cap) {
        unsigned ncap = refs->cap ? 2 * refs->cap : 16;
        sym_ref *nr = realloc(refs->r, sizeof(*nr) * ncap);
        if (!nr)
            return false;
        refs->r = nr;
        refs->cap = ncap;
    }
    refs->r[refs->n] = (sym_ref){ .opt = opt, .text = arg, .dst = out, .list = list, .idx = idx };
    snprintf(refs->r[refs->n++].mach, sizeof(refs->r[0].mach), "%s", mach ? mach : "");
    *out = 0;
    return true;
}

/* Resolve the symbol references against the image (images != NULL, a world of several
 * machines: each against the image named after its machine, --image MACHINE=PATH). false:
 * reported. */
static bool resolve_syms(const sym_refs *refs, const char *image, const uam_board_config *images)
{
    for (unsigned i = 0; i < refs->n; i++) {
        const sym_ref *r = &refs->r[i];
        if (images)
            image = r->mach[0] ? uam_board_config_image(images, r->mach) : NULL;
        if (!image) {
            if (images)
                fprintf(stderr, "uam-run: --%s %s: a symbol needs the ELF image of its machine "
                        "(--image %s=PATH)\n", r->opt, r->text, r->mach[0] ? r->mach : "MACHINE");
            else
                fprintf(stderr, "uam-run: --%s %s: a symbol needs an ELF image\n", r->opt, r->text);
            return false;
        }
        char name[256];
        const char *plus = strrchr(r->text, '+');
        size_t nl = plus ? (size_t)(plus - r->text) : strlen(r->text);
        uint64_t off = 0;
        char *end = NULL;
        if (plus)
            off = strtoull(plus + 1, &end, 0);
        if (nl >= sizeof(name) || (plus && (!plus[1] || *end))) {
            fprintf(stderr, "uam-run: --%s %s: expected ADDR or SYMBOL[+OFFSET]\n", r->opt, r->text);
            return false;
        }
        memcpy(name, r->text, nl);
        name[nl] = '\0';
        uint64_t value, size;
        const char *why;
        if (uam_elf_symbol(image, name, &value, &size, &why) != UAM_OK) {
            fprintf(stderr, "uam-run: --%s %s: %s\n", r->opt, r->text, why ? why : "not found");
            return false;
        }
        uint64_t *dst = r->list ? &r->list->pc[r->idx] : r->dst;
        *dst = value + off;
        uam_log(UAM_LOG_INFO, "uam-run", "--%s %s = 0x%llx", r->opt, r->text,
                (unsigned long long)*dst);
    }
    return true;
}

/* ---- --fuzz-snapshot: what a begin snapshot was made from ------------------ */

static uint64_t fp_bytes(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * UINT64_C(0x100000001b3);
    return h;
}

static uint64_t fp_file(uint64_t h, const char *path)
{
    uint8_t *d;
    size_t len;
    if (!path || uam_load_file(path, &d, &len) != UAM_OK)
        return fp_bytes(h, "?", 1);
    h = fp_bytes(h, d, len);
    free(d);
    return h;
}

/*
 * A fingerprint of everything a begin snapshot depends on: the image files' contents,
 * this library's ABI and the command line, less the options that only say where one
 * run's inputs and outputs are. A snapshot saved under another fingerprint (the firmware
 * was rebuilt, an option changed) is not used.
 */
typedef struct rule_arg {
    const char *text;   /* --on: the rule; --on-file: the path */
    bool        file;
    opt_mach    m;      /* the machine whose rules it is */
} rule_arg;

static uint64_t fuzz_fingerprint(int argc, char **argv, const char *image,
                                 const uam_board_image *images, uint32_t n_images,
                                 const rule_arg *rules, unsigned n_rules)
{
    static const char *const skip[] = { "--fuzz-net", "--fuzz-net-timeout", "--fuzz-replay",
                                        "--fuzz-snapshot", "--cov-out", "--cov-shm",
                                        "--cov-shm-ring", "--trace-file" };
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    const uint32_t abi = UAM_ABI_VERSION;
    h = fp_bytes(h, &abi, sizeof(abi));
    for (int i = 1; i < argc; i++) {
        bool skipped = false;
        for (size_t k = 0; k < UAM_ARRAY_LEN(skip) && !skipped; k++) {
            size_t n = strlen(skip[k]);
            if (!strncmp(argv[i], skip[k], n) && (!argv[i][n] || argv[i][n] == '=')) {
                skipped = true;
                if (!argv[i][n])
                    i++;   /* its value is the next argument */
            }
        }
        if (!skipped && i < argc)
            h = fp_bytes(h, argv[i], strlen(argv[i]) + 1);
    }
    h = fp_file(h, image);
    for (uint32_t i = 0; i < n_images; i++)
        h = fp_file(h, images[i].path);
    for (unsigned i = 0; i < n_rules; i++)   /* rules shape the boot */
        if (rules[i].file)
            h = fp_file(h, rules[i].text);
    return h;
}

static uint64_t read_key(const char *path)
{
    char buf[32] = "";
    FILE *fp = fopen(path, "r");
    if (!fp)
        return 0;
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    return strtoull(buf, NULL, 16);
}

static bool write_key(const char *path, uint64_t key)
{
    char tmp[4200];
    snprintf(tmp, sizeof(tmp), "%s.tmp%ld", path, (long)getpid());
    FILE *fp = fopen(tmp, "w");
    if (!fp)
        return false;
    bool ok = fprintf(fp, "%016llx\n", (unsigned long long)key) > 0;
    ok = fclose(fp) == 0 && ok;
    return ok && rename(tmp, path) == 0;
}

static bool pc_list_add(pc_list *l, uint64_t pc, const char *hart, const char *mach)
{
    if (l->n == l->cap) {
        unsigned ncap = l->cap ? l->cap * 2 : 16;
        uint64_t *np = realloc(l->pc, sizeof(*np) * ncap);
        if (np)
            l->pc = np;
        char (*nh)[UAM_NAME_MAX] = np ? realloc(l->hart, sizeof(*nh) * ncap) : NULL;
        if (nh)
            l->hart = nh;
        char (*nm)[UAM_NAME_MAX] = nh ? realloc(l->mach, sizeof(*nm) * ncap) : NULL;
        if (!nm)
            return false;
        l->mach = nm;
        l->cap = ncap;
    }
    snprintf(l->hart[l->n], sizeof(l->hart[0]), "%s", hart);
    snprintf(l->mach[l->n], sizeof(l->mach[0]), "%s", mach);
    l->pc[l->n++] = pc;
    return true;
}

/* ---- hart= and space= on the options (uam/name.h) ---------------------------- */

/* The option texts with their selectors taken out, kept for the run (symbols and file
 * names point into them). */
static char **g_kept;
static unsigned g_nkept, g_capkept;

static void free_kept(void)
{
    for (unsigned i = 0; i < g_nkept; i++)
        free(g_kept[i]);
    free(g_kept);
    g_kept = NULL;
    g_nkept = g_capkept = 0;
}

static mach_ref *g_machs;
static unsigned g_nmachs, g_capmachs;

static void free_machs(void)
{
    free(g_machs);
    g_machs = NULL;
    g_nmachs = g_capmachs = 0;
}

/* ---- machine= and the machine part of a name (REDESIGN 21.5) --------------------------- */

static bool note_mach(const char *opt, const opt_mach *om)
{
    if (g_nmachs == g_capmachs) {
        const unsigned ncap = g_capmachs ? 2 * g_capmachs : 32;
        mach_ref *n = realloc(g_machs, sizeof(*n) * ncap);
        if (!n) {
            fprintf(stderr, "uam-run: out of memory\n");
            return false;
        }
        g_machs = n;
        g_capmachs = ncap;
    }
    g_machs[g_nmachs++] = (mach_ref){ .opt = opt, .m = *om };
    return true;
}

/* Take the items "machine=NAME" out of the comma list `list`, in place (the list is left
 * as it was, byte for byte, when it has none). false after saying why: two, or an empty or
 * too long NAME. */
static bool strip_machine(char *list, opt_mach *om, const char *opt, const char *arg)
{
    char *out = list, *p = list;
    bool found = false, first = true;
    while (true) {
        char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        const char *q = p;
        while (*q == ' ' || *q == '\t')
            q++;
        if (!strncmp(q, "machine=", 8)) {
            const char *v = q + 8;
            size_t vl = len - (size_t)(v - p);
            while (vl && (v[vl - 1] == ' ' || v[vl - 1] == '\t'))
                vl--;
            if (found || !vl || vl >= sizeof(om->name)) {
                fprintf(stderr, "uam-run: bad --%s '%s': %s\n", opt, arg,
                        found ? "machine= given twice" : "machine= wants a machine's name");
                return false;
            }
            memcpy(om->name, v, vl);
            om->name[vl] = 0;
            om->item = found = true;
        } else {
            if (!first)
                *out++ = ',';
            memmove(out, p, len);
            out += len;
            first = false;
        }
        if (!end)
            break;
        p = end + 1;
    }
    if (found)
        *out = 0;
    return true;
}

/* The machine part of a name ("a/hart0": a) into buf ("" none). */
static void name_machine(const char *name, char *buf, size_t n)
{
    const char *slash = strchr(name, '/');
    snprintf(buf, n, "%.*s", slash ? (int)(slash - name) : 0, name);
}

/* om->name from machine=, the hart= and the space= (selectors in sel, NULL: none), which
 * must agree; the result noted for the check. false after saying why. */
static bool mach_of(const char *opt, const char *arg, const uam_name_sel *sel, opt_mach *om)
{
    char h[UAM_NAME_MAX] = "", sp[UAM_NAME_MAX] = "";
    if (sel) {
        name_machine(sel->hart, h, sizeof(h));
        name_machine(sel->space, sp, sizeof(sp));
    }
    const char *c[3] = { om->name, h, sp };
    const char *pick = "";
    for (unsigned i = 0; i < 3; i++) {
        if (!c[i][0])
            continue;
        if (pick[0] && strcmp(pick, c[i])) {
            fprintf(stderr, "uam-run: bad --%s '%s': it names two machines, %s and %s\n", opt,
                    arg, pick, c[i]);
            return false;
        }
        pick = c[i];
    }
    if (pick != om->name)
        snprintf(om->name, sizeof(om->name), "%s", pick);
    return note_mach(opt, om);
}

/* `arg` without the hart= and space= items `allow` takes, which go to *sel: a copy kept
 * for the run. NULL after saying why. */
static char *take_sel_m(const char *opt, const char *arg, unsigned allow, uam_name_sel *sel,
                        opt_mach *om);
static char *take_sel(const char *opt, const char *arg, unsigned allow, uam_name_sel *sel)
{
    return take_sel_m(opt, arg, allow, sel, NULL);
}

/* A copy of arg kept for the run. NULL after saying why. */
static char *keep(const char *arg)
{
    char *copy = strdup(arg ? arg : "");
    if (copy && g_nkept == g_capkept) {
        const unsigned ncap = g_capkept ? 2 * g_capkept : 32;
        char **nk = realloc(g_kept, sizeof(*nk) * ncap);
        if (nk) {
            g_kept = nk;
            g_capkept = ncap;
        }
    }
    if (!copy || g_nkept == g_capkept) {
        free(copy);
        fprintf(stderr, "uam-run: out of memory\n");
        return NULL;
    }
    g_kept[g_nkept++] = copy;
    return copy;
}

/* take_sel, and with om the item machine= too, and the machine the option names (mach_of). */
static char *take_sel_m(const char *opt, const char *arg, unsigned allow, uam_name_sel *sel,
                        opt_mach *om)
{
    char err[300];
    uam_name_sel unused;
    if (!sel)
        sel = &unused;
    char *copy = keep(arg);
    if (!copy)
        return NULL;
    if (om) {
        *om = (opt_mach){ { 0 }, false };
        if (!strip_machine(copy, om, opt, arg))
            return NULL;
    }
    if (!uam_name_take(copy, allow, sel, err, sizeof(err))) {
        fprintf(stderr, "uam-run: bad --%s '%s': %s\n", opt, arg, err);
        return NULL;
    }
    if (om && !mach_of(opt, arg, sel, om))
        return NULL;
    return copy;
}

/* A fuzz pc option's text without its hart=. The options of a kind (the boundaries, the
 * crash pcs) are on one hart: the one any of them names (two names are refused), every
 * hart when none does. NULL after saying why. */
static const char *fuzz_pc_sel(const char *opt, const char *arg, uam_name_sel *kind)
{
    uam_name_sel sel;
    char *a = take_sel(opt, arg, UAM_SEL_HART, &sel);
    if (!a)
        return NULL;
    if (sel.hart[0] && kind->hart[0] && strcmp(sel.hart, kind->hart)) {
        fprintf(stderr, "uam-run: bad --%s '%s': the %s are on one hart, and another names "
                "hart=%s\n", opt, arg, !strcmp(opt, "fuzz-crash-pc") ? "crash pcs" : "boundaries",
                kind->hart);
        return NULL;
    }
    if (sel.hart[0])
        *kind = sel;
    return a;
}

/* Where an option's selectors point on machine m. false after saying why. */
static bool where_of(uam_machine *m, const char *opt, const uam_name_sel *sel, uam_name_where *w)
{
    char err[300];
    if (uam_name_select(m, sel, w, err, sizeof(err)))
        return true;
    fprintf(stderr, "uam-run: --%s: %s\n", opt, err);
    return false;
}

static bool where_hart(uam_machine *m, const char *opt, const char *hart, uam_name_where *w)
{
    uam_name_sel sel = { 0 };
    snprintf(sel.hart, sizeof(sel.hart), "%s", hart);
    return where_of(m, opt, &sel, w);
}

/* The target an instrument on the selected hart takes: its brick (NULL: every hart). */
static uam_brick *hart_target(const uam_name_where *w)
{
    return w->hart ? uam_hart_brick(w->hart) : NULL;
}

/* A pc hook on the selected hart, else on every hart. */
static bool add_pc_hook(uam_machine *m, const uam_name_where *w, uint64_t pc, uam_pc_hook_fn fn,
                        void *ctx)
{
    return (w->hart ? uam_hart_add_pc_hook(w->hart, pc, fn, ctx)
                    : uam_machine_add_pc_hook(m, pc, fn, ctx)) == UAM_OK;
}

/* --dump-mem: guest memory shown or saved when the run stops ([p:]ADDR+LEN[=FILE]). */
typedef uam_debug_range mem_dump;

static bool parse_mem_dump(char *s, mem_dump *d)
{
    return uam_debug_parse_range(s, d);
}

/* Read d's bytes the way a debugger does (no device side effects) in the space w selects,
 * a virtual address as its hart (hart=, else the first that executes there) sees it. */
static uint64_t read_mem_dump(const uam_name_where *w, const mem_dump *d, uint8_t *buf,
                              char *why, size_t why_len)
{
    if (w->xlate)
        return uam_debug_read(w->xlate, d->addr, d->phys, buf, d->len, why, why_len);
    if (!d->phys) {
        snprintf(why, why_len, "no hart executes in space %s to translate virtual 0x%llx "
                 "(p: gives a physical address)", uam_brick_name(uam_space_brick(w->space)),
                 (unsigned long long)d->addr);
        return 0;
    }
    return uam_debug_read_space(w->space, d->addr, buf, d->len, why, why_len);
}

static bool dump_memory(const uam_name_where *w, const mem_dump *d)
{
    uint8_t *buf = malloc(d->len);
    if (!buf) {
        fprintf(stderr, "uam-run: --dump-mem: out of memory\n");
        return false;
    }
    char why[256] = "";
    uint64_t got = read_mem_dump(w, d, buf, why, sizeof(why));
    const char *space = d->phys ? "physical" : "virtual";
    if (got < d->len)
        fprintf(stderr, "uam-run: --dump-mem: %s 0x%llx is not readable (%s); %llu of %llu bytes%s\n",
                space, (unsigned long long)(d->addr + got), why, (unsigned long long)got,
                (unsigned long long)d->len, got == 0 && d->file ? ", nothing written" : "");
    bool ok = got > 0;
    if (d->file && got) {
        FILE *f = fopen(d->file, "wb");
        ok = f && fwrite(buf, 1, got, f) == got;
        if (f && fclose(f) != 0)
            ok = false;
        if (ok)
            fprintf(stderr, "uam-run: %s memory 0x%llx+0x%llx written to %s\n", space,
                    (unsigned long long)d->addr, (unsigned long long)got, d->file);
        else
            fprintf(stderr, "uam-run: cannot write the memory dump to %s\n", d->file);
    } else if (got) {
        fprintf(stderr, "uam-run: %s memory 0x%llx+0x%llx:\n", space, (unsigned long long)d->addr,
                (unsigned long long)got);
        for (uint64_t i = 0; i < got; i += 16) {
            char hex[16 * 3 + 1] = "", asc[17] = "";
            for (unsigned k = 0; k < 16 && i + k < got; k++) {
                uint8_t c = buf[i + k];
                snprintf(hex + 3 * k, 4, "%02x ", c);
                asc[k] = c >= 0x20 && c < 0x7F ? (char)c : '.';
            }
            fprintf(stderr, "  %016llx  %-48s |%s|\n", (unsigned long long)(d->addr + i), hex, asc);
        }
    }
    free(buf);
    return ok;
}

/* Whole file into a new buffer. */
static bool read_file(const char *path, uint8_t **data, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    uint8_t *buf = NULL;
    size_t n = 0, cap = 0;
    for (;;) {
        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 4096;
            uint8_t *nb = realloc(buf, ncap);
            if (!nb) {
                free(buf);
                fclose(f);
                return false;
            }
            buf = nb;
            cap = ncap;
        }
        size_t got = fread(buf + n, 1, cap - n, f);
        n += got;
        if (got == 0)
            break;
    }
    bool ok = !ferror(f);
    fclose(f);
    if (!ok) {
        free(buf);
        return false;
    }
    *data = buf;
    *len = n;
    return true;
}

static void on_mmio_input_exhausted(void *ctx)
{
    fprintf(stderr, "uam-run: --mmio-input used up after %zu bytes; 'input' registers now read 0\n",
            uam_mmio_input_pos(ctx));
}

/* The extensions of the current run, for usage(). */
static const uam_runner_ext *const *g_exts;
static size_t g_n_exts;

static void usage(FILE *out)
{
    fprintf(out,
        "usage: uam-run [options] [IMAGE]\n"
        "  -b, --board NAME        board to build (default: rv32-ref); --board list shows all\n"
        "      --raw-base ADDR     load address for raw (non-ELF) images (default: board reset pc)\n"
        "      --entry PC          start the hart at PC (default: the ELF entry, or the raw\n"
        "                          image's load address)\n"
        "      --image NAME=PATH   named image for the board to place (repeatable)\n"
        "  -o, --option KEY=VALUE  board-specific option (repeatable)\n"
        "  -n, --max-insns N       stop after N guest instructions, counted from where the run\n"
        "                          starts (after --load-snapshot: from the snapshot; 0 = unlimited)\n"
        "      --max-ticks N       stop after N ticks of virtual time from where the run starts,\n"
        "                          idle time included (0 = unlimited; exit 124 like --max-insns)\n"
        "      --max-time TIME     stop after TIME of virtual time (a number with ps, ns, us,\n"
        "                          ms or s) from where the run starts (exit 124); on a board of\n"
        "                          several machines, of world time\n"
        "      --max-stall N       after N consecutive timer events with no instruction\n"
        "                          retired (e.g. WAIT whose interrupt is not wired), wait\n"
        "                          for console/network input instead of skipping time; with\n"
        "                          no input source, stop (exit 128, livelock)\n"
        "                          (default 4194304; 0 = never)\n"
        "      --quantum N         with several processors, run each N instructions at a\n"
        "                          time before the next (default 4096); harts on cycle\n"
        "                          clocks (-o clock=unit) take turns in rounds of N ticks\n"
        "      --ram SIZE          RAM size in bytes (suffix K/M/G allowed)\n"
        "      --unknown-mmio P    unmapped accesses: fault (default), zero, echo, or stop: the\n"
        "                          first one does not happen and the run stops at its\n"
        "                          instruction (exit 131; -d, --dump-mem, --save-snapshot\n"
        "                          apply there)\n"
        "      --mmio-rule RULE    answer unmodelled registers (repeatable; later rules win):\n"
        "                          ADDR[+SIZE]=POLICY[,width=N][,set=MASK][,clear=MASK]\n"
        "                          [,space=NAME]\n"
        "                          POLICY: zero, echo, fixed:VALUE, fault, input\n"
        "      --mmio-input FILE   bytes read by 'input' rules, in order (0 once used up)\n"
        "      --console SPEC      console backend: stdio (default), stdio-raw, stdout (output\n"
        "                          only: stdin is left alone), null, pty,\n"
        "                          tcp:[HOST:]PORT, unix:PATH, file:OUT[,in=FILE], string:TEXT,\n"
        "                          script:FILE (expect/send lines), file:OUT,script=FILE,\n"
        "                          link:PORT (a --link port: the UART talks over the link);\n"
        "                          string: and in= take a last ,after=PATTERN: each input line\n"
        "                          waits until the guest prints PATTERN (a prompt)\n"
        "      --uart-input STR    shorthand for --console string:STR\n"
        "      --input FILE        the board's input (keys, buttons, pointer motion; a device\n"
        "                          such as a keyboard controller) from a scripted input file,\n"
        "                          one step a line: expect TEXT (the console prints it), wait\n"
        "                          TIME, at TIME (TIME: ticks, or N ns/us/ms/s), frame N, wait\n"
        "                          N frames (the board declares what a frame is), on\n"
        "                          WHERE[,if COND][,count=N] (an --on rule's place, reached N\n"
        "                          times), poll TIME COND (looked at every TIME), down/up/press\n"
        "                          KEY..., type TEXT, button N down|up, click N, move DX DY,\n"
        "                          wheel D, axis N VALUE, device N (uam/input.h). It begins\n"
        "                          when the run starts; deterministic: named, not recorded, by\n"
        "                          --record. The world's stream /input; a board with no device\n"
        "                          to take it is refused\n"
        "      --input tool        the board's input from tools: the monitor's event command\n"
        "                          (or a program's uam_input_enter), nothing until one enters\n"
        "                          something; recorded by --record, whose --replay takes\n"
        "                          --input tool too. A file of that name: ./tool\n"
        "      --audio SINK        the board's audio (a device that makes sound) to SINK: digest\n"
        "                          (at exit, one line: chunks, sample frames and a running\n"
        "                          digest of every chunk's time and samples, to compare runs),\n"
        "                          wav:PATH (16-bit PCM; a new rate or channel count begins\n"
        "                          PATH.1, PATH.2, ...), pipe:PATH (a FIFO or a file) or fd:N\n"
        "                          (raw chunks with a header, uam/audio.h; never blocks: a\n"
        "                          chunk a reader has no room for is dropped). The world's\n"
        "                          stream /audio; a board with no device to take it is\n"
        "                          refused. The guest's run is the same with any sink or none.\n"
        "                          Not with fuzzing\n"
        "      --video SINK        the board's display (a presenter, at the board's frame\n"
        "                          rate in virtual time) to SINK: digest (at exit, one line:\n"
        "                          frames and a running digest of every frame's time and\n"
        "                          pixels, to compare runs), file:PREFIX (a PPM a frame,\n"
        "                          PREFIX000000.ppm on), pipe:PATH (a FIFO or a file) or fd:N\n"
        "                          (raw frames with a header, uam/video.h; never blocks: a\n"
        "                          frame a reader has no room for is dropped). The world's\n"
        "                          stream /video; a board with no presenter to take it is\n"
        "                          refused. The guest's run is the same with any sink or none.\n"
        "                          Not with fuzzing\n"
        "      --gfx SINK          the calls of the board's 3D device as a stream for a program\n"
        "                          that draws (uam/gfx_stream.h, uam-gfx-replay) to SINK:\n"
        "                          digest (at exit, one line: bytes and their digest, to\n"
        "                          compare runs), file:PATH, or pipe:PATH[,timeout=SECONDS]\n"
        "                          (a FIFO; a slow reader is waited for, one that takes\n"
        "                          nothing for SECONDS, 10, is dropped with a warning). The\n"
        "                          world's stream /gfx; a board with no device to take it is\n"
        "                          refused. The guest's run is the same with any sink or none.\n"
        "                          Not with fuzzing\n"
        "      --nic PORT=SPEC     attach the board's network port PORT (repeatable; port names\n"
        "                          are the board's) to a backend: tap:[IFNAME], tun:[IFNAME],\n"
        "                          tap-fd:FD, tun-fd:FD, udp:LPORT:RHOST:RPORT, null,\n"
        "                          link:PORT (a --link port: frames keep their length);\n"
        "                          append ,pcap=FILE to capture. Ports left out are unplugged\n"
        "      --link PORT=HUB[,bus=BUS][,latency=TIME]\n"
        "                          a link port PORT (repeatable) connected to the hub at HUB\n"
        "                          (unix:PATH or tcp:HOST:PORT, see uam-link-hub; none: not\n"
        "                          connected, for --fuzz-input PORT or --replay) on bus BUS (default: the\n"
        "                          port's name). Its messages take TIME (a number with ps, ns,\n"
        "                          us, ms, s; default 0) to arrive; a hub that keeps time needs\n"
        "                          one. Use the port as --console link:PORT or --nic P=link:PORT,\n"
        "                          or the board takes it by name. The hub decides how time is\n"
        "                          kept; exit 132 when it goes away\n"
        "      --link-name NAME    this emulation's name on its hubs (default: the board's);\n"
        "                          each emulation on a hub needs its own\n"
        "      --link-tick-hz N    what a tick is worth on a link: ticks per emulated second\n"
        "                          (default: --realtime's TPS, else 100M)\n"
        "      --link-stop-at TIME stop when the links' time reaches TIME (exit 0), once every\n"
        "                          emulation on the hub stands there: with --save-snapshot on\n"
        "                          each, one consistent snapshot of them all (an exact hub)\n"
        "      --realtime[=TPS]    pace virtual time to the host clock (TPS ticks/s, default 100M);\n"
        "                          implied by a --nic with a host interface\n"
        "      --virtual-time      keep virtual pacing even with host network interfaces\n"
        "      --block-insns N     max guest instructions per block (default 32)\n"
        "  Where several harts or address spaces may be meant, an option takes hart=NAME\n"
        "  or space=NAME (or both) as a last ,item: the brick's name (hart0, bus, as --map\n"
        "  and -d print them), or MACHINE/NAME. Without one, a pc option means every hart,\n"
        "  an address the machine's first space (a virtual one as the first hart that\n"
        "  executes there maps it); space= without hart= translates through the space's\n"
        "  first hart. A name that is not there is an error that lists the names.\n"
        "  A board of several machines (a world) runs them in exact time and ends at the\n"
        "  first that stops (its exit status, its closing line last). An option that acts\n"
        "  in a machine names it: machine=NAME as a last ,item (or MACHINE/NAME in hart=\n"
        "  or space=); --image MACHINE=PATH, --console MACHINE/SPEC, --nic MACHINE/PORT=SPEC,\n"
        "  -o MACHINE/KEY=VALUE. --quantum, --caches and --map without one: every machine.\n"
        "  --gdb MACHINE/PORT gives a machine its stub; --monitor runs one monitor over the\n"
        "  world. A fuzz run takes one machine under test (the machine of --fuzz-begin's\n"
        "  hart=): the fuzz, coverage and extension options, -n, --mmio-input,\n"
        "  --guard-returns, --return-ok and --backtrace act on it. Not taken there: IMAGE,\n"
        "  --raw-base, --entry, --ram, --uart-input, --unknown-mmio, --snapshot-at, --link*,\n"
        "  --realtime, --max-ticks, --monitor-script, --monitor-log, --max-time with --gdb\n"
        "  or --monitor, and outside a fuzz run the options it takes (-n: --max-time\n"
        "  instead) (docs/world.md)\n"
        "      --threads[=K]       run a board of several machines on K host threads (the\n"
        "                          threaded runner; default: the least of its thread groups\n"
        "                          and the online processors), with the result of one thread:\n"
        "                          the same lines, digests, snapshots and exit status, but\n"
        "                          two machines' lines in the order the host wrote them. A\n"
        "                          remote window's two machines share a thread. A run ended\n"
        "                          by a machine's stop marks the machines ahead of it (where\n"
        "                          host timing left them): no -d of theirs, no state digest,\n"
        "                          no --save-snapshot there; take those at a time budget\n"
        "                          (--max-time), not at a stop. Not with --gdb, --monitor, a\n"
        "                          fuzz run, consoles or --nic reading the host, an arbitrated\n"
        "                          bus, a board of one; K at most the processors\n"
        "                          (docs/threads.md)\n"
        "      --threads-group TIME  with --threads, machines joined by a link bus or cross\n"
        "                          wire of a latency below TIME share a thread (default: only\n"
        "                          a remote window joins them)\n"
        "  -t, --trace LIST        comma list (all off by default; repeatable) of:\n"
        "                          blocks  every block executed (also with --jit, which does\n"
        "                                  not chain blocks while tracing)\n"
        "                          ir      the IR of each translated block\n"
        "                          exc     exceptions, interrupts taken, resets; at the stop,\n"
        "                                  the exceptions by kind, cause and pc, and the\n"
        "                                  interrupt handlers entered\n"
        "                          call    every call instruction (system call, software\n"
        "                                  interrupt, breakpoint, trap) with its number and\n"
        "                                  whether an instrument answered it (uam/calls.h);\n"
        "                                  not in all\n"
        "                          mmio    every access a device serves (MMIO, ROM devices,\n"
        "                                  unmapped; x86 ports), with value, pc and icount,\n"
        "                                  with reg=NAME when the device names its registers\n"
        "                                  (the register now at that offset); at the stop, a\n"
        "                                  summary per register (counts, the value reads\n"
        "                                  always or last returned, the last write);\n"
        "                                  mmio-summary: only that summary\n"
        "                          sysreg  the first read and write of each system register\n"
        "                                  (CSR, CP0, CP15, SPR, MSR, ...) and every one that\n"
        "                                  faults, with a summary at the stop; sysreg-all: all\n"
        "                          irq     interrupt input lines of the processors changing\n"
        "                                  level; at the stop, each line's counts and whether\n"
        "                                  an interrupt is pending and enabled\n"
        "                          console each line the guest prints, with its icount and pc\n"
        "                          dma     every DMA transfer a device makes (address,\n"
        "                                  length, direction)\n"
        "                          link    every message a --link port sends or hands to its\n"
        "                                  device (time, key, flags, length, first bytes)\n"
        "                          slot    every change of what is in a slot (what came out,\n"
        "                                  what went in, the tick)\n"
        "                          i2c     every start, byte and stop on an I2C bus, with the\n"
        "                                  positions that answered\n"
        "                          spi     every select and word on an SPI bus, with the\n"
        "                                  positions that answered\n"
        "                          all     exc, mmio, sysreg, irq, console, dma, link, slot,\n"
        "                                  i2c, spi\n"
        "                          hart=NAME: blocks, ir, call and exc's lines of that hart alone;\n"
        "                          space=NAME: mmio, mmio-summary and dma of that space alone\n"
        "      --trace-file FILE   write the traces (and --watch, --history, the log lines of\n"
        "                          --on rules) to FILE, not stderr\n"
        "      --trace-range LO:HI trace blocks only for pcs in [LO, HI)\n"
        "      --trace-mmio-range LO:HI  trace mmio only for physical addresses in [LO, HI);\n"
        "                          with mmio-summary, the summary of that range alone\n"
        "      --trace-after N     trace only once the instruction count reaches N (every\n"
        "                          trace but ir; the sysreg and irq summaries and sysreg's\n"
        "                          first accesses count from there). N is absolute, like every\n"
        "                          icount the runner prints (a snapshot keeps the count); +N:\n"
        "                          N instructions after the run starts\n"
        "      --log-stamp         start each log line made while the guest runs with\n"
        "                          @ICOUNT (@ICOUNT:HART, the hart's name, on other harts)\n"
        "      --log-pc PC[,REG...][,hart=NAME]  log each arrival at PC (ADDR or\n"
        "                          SYMBOL[+OFFSET]; repeatable), with the values of the\n"
        "                          registers named (as gdb names them: a0, r3, eax, ...; with\n"
        "                          hart=, that hart's ISA's)\n"
        "      --history N[,hart=NAME]  keep each processor's last N events (blocks entered,\n"
        "                          exceptions, interrupt entries) and print them at the stop\n"
        "                          (fuzzing: for each input that is not ok); --jit does not\n"
        "                          chain blocks while it is on\n"
        "      --backtrace[=hart=NAME]  track calls and returns, and print each processor's call\n"
        "                          stack at the stop (fuzzing: for each input that is not ok),\n"
        "                          innermost first, named from the ELF image's symbols\n"
        "      --break ADDR[,hart=NAME]  stop when ADDR is reached (repeatable)\n"
        "      --on RULE           at a pc or a data access, check a condition and act\n"
        "                          (repeatable): WHERE[,hart=NAME][,space=NAME][,if COND]\n"
        "                          [,count=N][,delay=N][,name=NAME],ACTION[,ACTION...]\n"
        "                          WHERE: pc=ADDR (before that instruction), or write=, read=\n"
        "                          or access=[p:]ADDR[,len=N]: after an instruction that stores\n"
        "                          to, loads from, or touches those N bytes (default 1;\n"
        "                          in space=, else the space of hart=, else the first; virtual\n"
        "                          as that hart, or the space's first, maps them at the start;\n"
        "                          p: physical).\n"
        "                          ACTION: set DST=EXPR (DST a register or [ADDR]), log [EXPR...]\n"
        "                          (operands separated by spaces), dump [p:]ADDR LEN (a hex\n"
        "                          dump), stop (exit 127, as --break).\n"
        "                          EXPR is C's, unsigned: numbers, registers (as gdb names them,\n"
        "                          and pc), ELF symbols, memory as [ADDR] or [ADDR]:1|2|4|8\n"
        "                          (virtual, as the processor maps it; x86: linear;\n"
        "                          [p:ADDR]: physical), in an access rule addr and value (the\n"
        "                          address touched, the value stored or loaded), and\n"
        "                          ( ) - ~ ! * + - << >> < <= > >= == != & ^ | && ||.\n"
        "                          if: fire only when COND is not 0; count=N: at most N times;\n"
        "                          hart=NAME: that hart only (cpu=N is refused); delay=N: the\n"
        "                          stores happen N ticks after the rule fires (worked out when\n"
        "                          it fires; it does not fire again before). A snapshot keeps\n"
        "                          counts and stores on their way: it loads only with the\n"
        "                          rules with a count or delay it was saved with. Stores\n"
        "                          reach RAM only; a rule never touches a device. E.g.\n"
        "                          --on 'pc=0x8000123c,set [[sp+8]]=[sp+12]' puts the value\n"
        "                          a firmware waits for where it looks, standing in for a\n"
        "                          coprocessor the machine does not model;\n"
        "                          --on 'write=p:0x7f000,len=4,delay=2000,set [p:0x7f010]:4=1'\n"
        "                          answers a doorbell after a while;\n"
        "                          --on 'pc=parse,if a1>0x400,log a0 a1,dump a0 a1,stop'\n"
        "      --on-file FILE      rules from FILE, one per line (# starts a comment line)\n"
        "      --plug [MACHINE/]SLOT=OCCUPANT@TICK\n"
        "                          put OCCUPANT into the board's slot SLOT at TICK of the\n"
        "                          machine's clock, taking out what is in (repeatable);\n"
        "                          SLOT=@TICK takes out what is in; TICK 0: the first tick.\n"
        "                          The changes are part of the run, as if a device made them:\n"
        "                          the same on every backend, with --threads and in a fuzz\n"
        "                          run. A replay (--replay) and a snapshot of such a run\n"
        "                          (--load-snapshot) want the same --plug options; on a\n"
        "                          snapshot taken without any, the ticks it is past are left\n"
        "                          out. --map lists a board's slots with their occupants'\n"
        "                          regions, --trace slot each change\n"
        "      --medium [MACHINE/]DEVICE.DRIVE=STORE@TICK\n"
        "                          put the medium STORE, a store by its name, into the drive\n"
        "                          DRIVE of the board's device DEVICE at TICK, taking out what\n"
        "                          is in; DEVICE.DRIVE=@TICK takes out what is in\n"
        "                          (repeatable; as --plug in all else)\n"
        "      --guard SPEC        guard guest memory (repeatable): a data access that\n"
        "                          touches it stops the run before it happens (exit 129).\n"
        "                          SPEC: [p:]ADDR[-BEFORE][+AFTER][:r|w|rw][,stop|,fault|,log]\n"
        "                          [,name=NAME][,space=NAME]: the range [ADDR-BEFORE,\n"
        "                          ADDR+AFTER) (bare ADDR: one byte), r/w/rw the accesses it\n"
        "                          catches (default rw); fault makes the access a bus fault\n"
        "                          for the guest instead, log only reports it. ADDR is\n"
        "                          virtual, translated as the space's first hart maps data\n"
        "                          when the run starts; p: physical\n"
        "      --watch SPEC        --guard SPEC,log: report each access to it on stderr\n"
        "      --guard-returns[=log][,hart=NAME]  stop (exit 129) when a return goes to an\n"
        "                          address that no call instruction returns to: a smashed\n"
        "                          return address. Returns into another task or out of a\n"
        "                          longjmp pass. =log: report each such address once and go\n"
        "                          on (to find the ones a firmware uses on purpose, for\n"
        "                          --return-ok)\n"
        "      --return-ok ADDR    with --guard-returns: ADDR (or SYMBOL[+OFFSET]) is a valid\n"
        "                          return target (repeatable): code that jumps through a\n"
        "                          return instruction on purpose, such as a scheduler starting\n"
        "                          a task by returning into its entry function\n"
        "      --dump-mem [p:]ADDR+LEN[=FILE][,hart=NAME][,space=NAME]  when the run stops\n"
        "                          (--break, -n, ...), hex-dump LEN bytes of guest memory at\n"
        "                          ADDR to stderr, or write them raw to FILE (repeatable).\n"
        "                          ADDR is virtual, translated as the hart sees it (as gdb\n"
        "                          does; x86: linear); p: physical\n"
        "      --gdb PORT          wait for a gdb connection on localhost:PORT (a machine of\n"
        "                          several ISAs or byte orders: one per ISA and order, on\n"
        "                          PORT, PORT+1, ..., named); on a board of several machines\n"
        "                          --gdb MACHINE/PORT, a stub per machine (repeatable)\n"
        "      --monitor SPEC      a live command channel into the run (repeatable): unix:PATH,\n"
        "                          tcp:PORT (127.0.0.1) or stdio (console elsewhere); connect\n"
        "                          with uam-mon. --console stdio-raw has it on Ctrl-A m anyway.\n"
        "                          docs/monitor.md lists the commands\n"
        "      --monitor-wait      stay stopped before the first instruction until \"cont\"\n"
        "      --monitor-hold      when the run ends, stay for inspection until \"quit\"\n"
        "      --monitor-script FILE  monitor commands to run before the first instruction;\n"
        "                          a line \"@N COMMAND\" runs when instruction N is reached\n"
        "      --monitor-log FILE  record the monitor commands that change the machine as\n"
        "                          \"@N COMMAND\": --monitor-script FILE plays the session again\n"
        "                          (with --gdb, gdb's \"monitor CMD\" runs monitor commands)\n"
        "      --load-snapshot FILE  start from a snapshot instead of the reset state (same\n"
        "                          board and options; IMAGE is not needed)\n"
        "      --save-snapshot FILE  save a snapshot when the run stops (-n, --max-ticks,\n"
        "                          --break, SIGINT, ...), unless --snapshot-at saved one\n"
        "      --snapshot-at ADDR[,hart=NAME]  save the --save-snapshot FILE when ADDR is first\n"
        "                          reached, then keep running (add --break ADDR to stop there)\n"
        "      --state-digest      when the run stops, print one number for the whole guest\n"
        "                          state (what a snapshot would hold), to compare two runs\n"
        "      --record FILE       record the run's live input (stdio, pty, socket and network\n"
        "                          backends) to FILE, each entry at the virtual time it enters,\n"
        "                          and every machine's state digest at the end; a scripted\n"
        "                          console (string:, script:) is named, not recorded. Tools that\n"
        "                          write to the machine (monitor, gdb) are refused meanwhile.\n"
        "                          Any board (several harts, several machines on the turn\n"
        "                          runner); not with --threads (record without it, replay\n"
        "                          with it) or fuzzing. What a --link hub sends is recorded\n"
        "                          too. A snapshot restore ends the log and\n"
        "                          begins FILE.1 (then FILE.2, ...) from the snapshot; SIGINT\n"
        "                          or SIGTERM stops the input, runs on to the next tick and\n"
        "                          closes the log there (exit 130)\n"
        "      --replay FILE       run again from a --record log: the same board, options, image\n"
        "                          (or --load-snapshot: the snapshot a log after a restore\n"
        "                          begins from, or one taken while recording or replaying it)\n"
        "                          and scripted console; the log's input enters at its times,\n"
        "                          live input is not read and no --link hub contacted (give\n"
        "                          the recording's --link with none for the hub and its\n"
        "                          --link-name), and the run stops where the\n"
        "                          recording ended (as --max-time does) and says whether every\n"
        "                          state digest agrees (exit 133: it does not, or a tool's\n"
        "                          write ended the replay as diverged; a stop of its own\n"
        "                          before the log's end, a bound, --break, a guard, a\n"
        "                          signal, keeps its exit status). With --threads: a run\n"
        "                          that ends by a machine's stop with others ahead of it gives\n"
        "                          no digests (keep its exit status); not with fuzzing\n"
        "      --replay-media      with --replay: also compare the digest sinks' (--video\n"
        "                          digest, --audio digest) running digests with the log's,\n"
        "                          which a recording with the same sinks wrote (exit 133:\n"
        "                          one differs; refused: the log or the run has none)\n"
        "      --map[=space=NAME]  print the maps of the address spaces the board built (or of\n"
        "                          that one)\n"
        "      --no-verify         skip IR verification of translated blocks\n"
        "      --no-opt            do not optimize translated blocks\n"
        "      --jit               compile blocks to native code (x86-64 and AArch64 hosts)\n"
        "      --no-chain          with --jit, return to the run loop after every block\n"
        "      --perf-map          with --jit, write /tmp/perf-PID.map so perf names compiled\n"
        "                          blocks by guest pc (env UAM_PERF_MAP=1)\n"
        "      --jit-opmap FILE    with --jit, append which IR instruction each piece of\n"
        "                          native code came from to FILE, for tools/jitprof.py (env\n"
        "                          UAM_JIT_OPMAP=FILE)\n"
        "      --jit-code FILE     with --jit, write each compiled block's native code to FILE\n"
        "                          (emptied first), keyed by hart, guest pc and privilege, host\n"
        "                          addresses written as names: two builds that emit the same\n"
        "                          code write the same file (env UAM_JIT_CODE=FILE)\n"
        "      --caches kept|flushed  how every hart's memory caches meet an address-space\n"
        "                          switch: flushed (the default) empties them; kept drops only\n"
        "                          what the ISA cannot prove unchanged, as the processor's TLB\n"
        "                          does (a guest that relies on a switch, not an invalidation,\n"
        "                          to see an edited mapping may see the old one). Refused on an\n"
        "                          ISA that cannot keep\n"
        "      --cov-blocks        coverage of ember's blocks, a split block counting once (the\n"
        "                          default when fuzzing without --cov-sites; for a plain run,\n"
        "                          ask for it); --cov-ngram, --cov-rotate, --cov-mode,\n"
        "                          --cov-range and --cov-irq apply\n"
        "      --cov-map-size N    coverage map bytes, a power of two (default 64K; with a\n"
        "                          site list, from the number of sites; blocks: 4x per N > 2)\n"
        "      --cov-out FILE      write the raw coverage map to FILE when the run stops\n"
        "                          (fuzzing: the last input's map)\n"
        "      --fuzz-begin PC[,hart=NAME]  fuzz: boot to PC, snapshot there, run each input\n"
        "                          from it (PC: an address or an ELF symbol, SYM[+OFF]; so\n"
        "                          for --fuzz-end, --fuzz-crash-pc, --break, --log-pc,\n"
        "                          --snapshot-at and --return-ok; every other address is a\n"
        "                          number) (repeatable: the snapshot is at the first one\n"
        "                          reached, and any of them begins an iteration). hart=: the\n"
        "                          boundaries are that hart's alone (one hart for every\n"
        "                          --fuzz-begin and --fuzz-end), and it is the fuzz target:\n"
        "                          the input is written through it, its ISA is the one\n"
        "                          reported; default: any hart's arrival, the first hart.\n"
        "                          A fuzz run takes no live input: its default console is\n"
        "                          output only; --console stdio, pty or a socket and --nic\n"
        "                          to the host are refused (scripted input is taken)\n"
        "      --fuzz-end PC[,hart=NAME]  an iteration ends at PC (repeatable: any of them;\n"
        "                          default: when a --fuzz-begin PC is reached again)\n"
        "      --fuzz-begin-skip N boot passes the begin PC N times and snapshots at the next\n"
        "                          arrival (firmware that runs its handler at start-up)\n"
        "      --fuzz-input ROUTE  how inputs reach the guest: mem:ADDR[,len=ADDR][,max=N]\n"
        "                          [,reject] (reject: refuse longer inputs, verdict rejected)\n"
        "                          [,before=N[:DIR]] [,after[=N][:DIR]] (redzones in front of\n"
        "                          the buffer and past the input in it: verdict crash-guard;\n"
        "                          DIR r, w or rw) [,extent=@OFF:SZ[:le|:be][+-D]] (the input's\n"
        "                          length field bounds it instead of its size)\n"
        "                          [,hart=NAME] [,space=NAME] (written through that hart,\n"
        "                          default the fuzz target, or in that space: words in the\n"
        "                          hart's byte order),\n"
        "                          mmio (--mmio-rule input registers), a board input\n"
        "                          (stock boards: uart0; x86_64-ref: com1), or a --link port\n"
        "                          (PORT=none; the input is records of a 16-bit little-endian\n"
        "                          length and that many bytes, one message each), or\n"
        "                          events:/STREAM[,every=TICKS] (key, pointer and axis events\n"
        "                          into the input stream --input tool opens, /input: a record\n"
        "                          of 8 bytes each, any bytes; all at the begin, or one every\n"
        "                          TICKS of the machine's clock)\n"
        "      --fuzz-crash-pc PC[,hart=NAME]  reaching PC is a crash (repeatable; hart=: that\n"
        "                          hart's arrivals alone, one hart for every crash pc)\n"
        "      --fuzz-crash-exc L  exceptions that are crashes: comma list of fetch, load,\n"
        "                          store, align, xlate, trap, sysreg, all, none\n"
        "                          (default fetch,load,store,align)\n"
        "      --fuzz-crash-irq N  an interrupt from line N (as the board wires it to the\n"
        "                          CPU) is a crash (repeatable)\n"
        "      --fuzz-iter-insns N instruction budget per input (default 10000000; timeout)\n"
        "      --fuzz-uninit[=PAT] opt in: find what depends on memory nothing wrote. An input that\n"
        "                          found new coverage (every input, with --fuzz-replay) runs\n"
        "                          again with the RAM pages the boot never wrote filled with PAT\n"
        "                          (a 32-bit value, default 0x1337c0d3, laid out so a word reads\n"
        "                          back as PAT) and the two runs are compared: verdict, length,\n"
        "                          path, what the devices were sent. A difference is reported\n"
        "                          (replay: exit 26). The boot runs on zeroed RAM as always.\n"
        "                          Misses partly written pages and reads that change nothing\n"
        "                          compared; a firmware that relies on RAM being zero outside\n"
        "                          its own writes reports on every input (see the exclude\n"
        "                          option). A snapshot made with it loads only with it\n"
        "      --fuzz-uninit-exclude R  leave physical range R (LO-HI, LO+LEN) out of that\n"
        "                          fill: RAM the hardware zeroes (repeatable)\n"
        "      --fuzz-snapshot F   start from the begin snapshot in F if it exists (no boot),\n"
        "                          else boot and save it to F: parallel workers boot once\n"
        "      --fuzz-replay PATH  run each input in FILE or DIR once and print the verdict;\n"
        "                          -n bounds the boot; exit 0 ok, 20 fault, 21 oracle,\n"
        "                          22 hang, 23 timeout, 24 rejected, 25 guard (the most severe of\n"
        "                          any input: a crash, a hang, a timeout, a rejection)\n"
        "  -s, --stats             print execution statistics at exit\n"
        "  -d, --dump-state        print hart state at exit (every processor's)\n"
        "  -v, --verbose           more logging (repeatable)\n"
        "  -h, --help\n");
    for (size_t i = 0; i < g_n_exts; i++)
        if (g_exts[i]->help)
            fputs(g_exts[i]->help, out);
}

static uint64_t parse_size(const char *s)
{
    char *end;
    uint64_t v = strtoull(s, &end, 0);
    switch (*end) {
    case 'k': case 'K': v <<= 10; break;
    case 'm': case 'M': v <<= 20; break;
    case 'g': case 'G': v <<= 30; break;
    default: break;
    }
    return v;
}

/* The executor's trace flags go to *t, the runner's own (trace.h, RT_*) to *rt. False
 * (after saying which) for a token that names no trace: a run that would trace nothing
 * of what was asked for is not worth starting. */
static bool parse_trace_err(const char *s, unsigned *t, unsigned *rt, char *err, size_t errlen)
{
    bool ok = true;
    char *copy = strdup(s);
    if (!copy)
        return false;
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (!strcmp(tok, "blocks"))     *t |= UAM_TRACE_BLOCKS;
        else if (!strcmp(tok, "ir"))    *t |= UAM_TRACE_IR;
        else if (!strcmp(tok, "exc"))   { *t |= UAM_TRACE_EXC; *rt |= RT_EXC_SUM; }
        else if (!strcmp(tok, "call"))  *t |= UAM_TRACE_CALL;
        /* TODO: a trace that detects device polling loops of any shape ("polls" was
         * removed: it only found single-block loops; see the TODO at the end of
         * src/exec/spin.c). */
        else if (!strcmp(tok, "all"))   { *t |= UAM_TRACE_EXC;
                                          *rt |= RT_EXC_SUM | RT_MMIO | RT_SYSREG | RT_IRQ
                                               | RT_CONSOLE | RT_DMA | RT_LINK | RT_SLOT
                                               | RT_I2C | RT_SPI; }
        else if (rtrace_flag(tok))      *rt |= rtrace_flag(tok);
        else if (ok) {
            snprintf(err, errlen, "unknown trace '%s' (traces: blocks, ir, exc, call, mmio, "
                     "mmio-summary, sysreg, sysreg-all, irq, console, dma, link, "
                     "slot, i2c, spi, all)", tok);
            ok = false;
        }
    }
    free(copy);
    return ok;
}

static bool parse_trace(const char *s, unsigned *t, unsigned *rt)
{
    char err[200];
    if (parse_trace_err(s, t, rt, err, sizeof(err)))
        return true;
    fprintf(stderr, "uam-run: %s\n", err);
    return false;
}

/* Split "KEY=VALUE" in place. */
/* --link's HUB[,bus=BUS][,latency=TIME]. */
static bool parse_link_spec(const char *spec, char *hub, size_t hublen, char *bus, size_t buslen,
                            uint64_t *latency_ps)
{
    char copy[256];
    if (strlen(spec) >= sizeof(copy))
        return false;
    strcpy(copy, spec);
    bus[0] = 0;
    char *save = NULL, *tok = strtok_r(copy, ",", &save);
    if (!tok || strlen(tok) >= hublen
        || (strcmp(tok, "none") && strncmp(tok, "unix:", 5) && strncmp(tok, "tcp:", 4)))
        return false;
    strcpy(hub, tok);
    while ((tok = strtok_r(NULL, ",", &save))) {
        if (!strncmp(tok, "bus=", 4) && tok[4] && strlen(tok + 4) < buslen)
            strcpy(bus, tok + 4);
        else if (!strncmp(tok, "latency=", 8) && uam_link_parse_time(tok + 8, latency_ps))
            ;
        else
            return false;
    }
    return true;
}

static uam_link_port *find_link(const uam_board_link *links, size_t n, const char *name)
{
    for (size_t i = 0; i < n; i++)
        if (!strcmp(links[i].name, name))
            return links[i].port;
    return NULL;
}

static uint64_t ps_to_units(uint64_t ps, uint64_t unit_hz)
{
    unsigned __int128 u = ((unsigned __int128)ps * unit_hz + UAM_LINK_UNIT_HZ - 1) / UAM_LINK_UNIT_HZ;
    return u > UINT64_MAX ? UINT64_MAX : (uint64_t)u;
}

static void on_link_lost(void *ctx)
{
    uam_machine *m = ctx;
    uam_machine_stop(m, 0);
}

static bool split_kv(char *s, const char **k, const char **v)
{
    char *eq = strchr(s, '=');
    if (!eq || eq == s)
        return false;
    *eq = 0;
    *k = s;
    *v = eq + 1;
    return true;
}

/* ---- signals and console quit -------------------------------------------- */

/* The machine (or the fuzz session) SIGINT and SIGTERM stop: one per process, as the
 * runner is (runner.h). The handler calls only uam_fuzz_abort and uam_machine_stop, which
 * are safe from a signal handler (machine.h). */
static uam_machine *volatile g_machine;
static uam_fuzz *volatile g_fuzz;
static uam_world *volatile g_world;   /* a world of several machines (run_world) */

static void on_signal(int sig)
{
    (void)sig;
    if (g_fuzz)
        uam_fuzz_abort(g_fuzz);
    else if (g_machine)
        uam_machine_stop(g_machine, 130);
    else if (g_world)
        uam_world_stop(g_world, 130);
}

static void on_console_quit(void *ctx)
{
    uam_machine_stop((uam_machine *)ctx, 0);
}

/* ---- PC hooks from the command line --------------------------------------- */

/* ", HART" (the hart's name) for harts other than the machine's first, as the trace marks
 * them. */
static const char *cpu_tag(const uam_cpu *cpu, char *buf, size_t n)
{
    if (cpu->index)
        snprintf(buf, n, ", %s", uam_brick_name(uam_cpu_brick(cpu)));
    else
        buf[0] = '\0';
    return buf;
}

/* Is `name` a register of ISA isa's debugger view (its number in *r)? */
static bool isa_reg(const uam_isa *isa, const char *name, unsigned *r)
{
    return isa->gdb && isa->gdb->read_reg && uam_isa_reg_by_name(isa, name, r);
}

/* --log-pc ADDR[,REG...]: the hit count and the registers to show, by name and, for a
 * processor of ISA isa, by number (UINT_MAX: isa has no such register). */
#define LOG_PC_REGS 16
typedef struct log_pc_ctx {
    const char    *mach;   /* a world of several machines: the machine's name (NULL: none) */
    uint64_t       hits;
    unsigned       n_regs;
    const uam_isa *isa;
    unsigned       regno[LOG_PC_REGS];
    char           name[LOG_PC_REGS][24];
} log_pc_ctx;

static uam_hook_action log_pc_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    log_pc_ctx *l = ctx;
    char tag[UAM_NAME_MAX + 4];
    l->hits++;
    flockfile(stderr);   /* the line whole beside another machine's thread (--threads) */
    if (l->mach)
        fprintf(stderr, "uam-run: %s: ", l->mach);
    fprintf(stderr, l->mach ? "pc 0x%llx reached (hit %llu, icount %llu%s)"
                            : "uam-run: pc 0x%llx reached (hit %llu, icount %llu%s)", (unsigned long long)pc,
            (unsigned long long)l->hits, (unsigned long long)cpu->icount, cpu_tag(cpu, tag, sizeof(tag)));
    if (l->n_regs)
        uam_cpu_fp_fold(cpu);   /* the float status as the guest reads it */
    for (unsigned i = 0; i < l->n_regs; i++) {
        uint64_t v;
        unsigned r = l->regno[i];
        const bool have = cpu->isa == l->isa ? r != UINT_MAX : isa_reg(cpu->isa, l->name[i], &r);
        if (have && cpu->isa->gdb->read_reg(cpu, r, &v))
            fprintf(stderr, " %s=0x%llx", l->name[i], (unsigned long long)v);
        else
            fprintf(stderr, " %s=?", l->name[i]);
    }
    fputc('\n', stderr);
    funlockfile(stderr);
    return UAM_HOOK_CONTINUE;
}

typedef struct name_list {
    FILE    *out;
    unsigned n;
} name_list;

static void put_reg_name(void *ctx, const char *name, unsigned regno)
{
    name_list *l = ctx;
    (void)regno;
    fprintf(l->out, "%s%s", l->n++ ? " " : "", name);
}

/* Resolve "REG,REG,..." (as the ISA's debugger view names them) into l, for the processors
 * of ISA isa; a name another ISA of machine m has is taken too (its processors resolve
 * it when they arrive). */
/* The registers of --log-pc's list: those of the hart's ISA (hart=; then only those), else
 * those of the first hart's or of any other hart's. */
static bool log_pc_regs(log_pc_ctx *l, uam_machine *m, uam_hart *hart, const char *list,
                        uint64_t pc)
{
    const uam_isa *isa = uam_hart_isa(hart ? hart : uam_machine_default_hart(m));
    char *copy = strdup(list);
    bool ok = copy != NULL;
    char *save = NULL;
    l->isa = isa;
    for (char *tok = ok ? strtok_r(copy, ",", &save) : NULL; ok && tok;
         tok = strtok_r(NULL, ",", &save)) {
        unsigned r = 0;
        bool other = false;
        for (unsigned i = 0; !hart && i < uam_machine_ncpus(m) && !other; i++) {
            unsigned ignored;
            other = uam_hart_isa(uam_machine_hart(m, i)) != isa
                    && isa_reg(uam_hart_isa(uam_machine_hart(m, i)), tok, &ignored);
        }
        if (l->n_regs == LOG_PC_REGS || strlen(tok) >= sizeof(l->name[0])) {
            fprintf(stderr, "uam-run: --log-pc 0x%llx: at most %d registers\n", (unsigned long long)pc,
                    LOG_PC_REGS);
            ok = false;
        } else if (!isa_reg(isa, tok, &r) && !other) {
            fprintf(stderr, "uam-run: --log-pc 0x%llx: no register '%s'", (unsigned long long)pc, tok);
            if (isa->gdb) {
                name_list nl = { .out = stderr };
                fprintf(stderr, " (registers: ");
                uam_isa_reg_names(isa, put_reg_name, &nl);
                fputc(')', stderr);
            }
            fputc('\n', stderr);
            ok = false;
        } else {
            l->regno[l->n_regs] = isa_reg(isa, tok, &r) ? r : UINT_MAX;
            strcpy(l->name[l->n_regs++], tok);
        }
    }
    free(copy);
    return ok;
}

/* ---- --gdb ------------------------------------------------------------------ */

/* Serve gdb: a stub on port for a machine of one ISA in one byte order, waiting for its
 * client; for a machine of several, a stub per ISA and order, in the order they first
 * appear among the harts, on port, port + 1, ..., each named as it opens, served
 * together. */
static char *gdb_monitor_cmd(void *ctx, const char *cmd);

static uam_stop_reason run_gdb(uam_machine *m, const char *port, uam_monitor *mon,
                               uint64_t max_insns)
{
    enum { MAX_STUBS = 16 };
    uam_hart *kinds[MAX_STUBS];   /* the first hart of each ISA and order */
    unsigned n = 0;
    for (unsigned i = 0; i < uam_machine_ncpus(m); i++) {
        uam_hart *h = uam_machine_hart(m, i);
        unsigned k = 0;
        while (k < n && (uam_hart_isa(kinds[k]) != uam_hart_isa(h)
                         || uam_hart_big_endian(kinds[k]) != uam_hart_big_endian(h)))
            k++;
        if (k == n && n < MAX_STUBS)
            kinds[n++] = h;
    }
    uam_gdb *g[MAX_STUBS] = { 0 };
    const unsigned long base = strtoul(port, NULL, 10);
    bool ok = n > 0;
    for (unsigned k = 0; ok && k < n; k++) {
        char p[16];
        snprintf(p, sizeof(p), "%lu", base + k);
        ok = (g[k] = uam_gdb_create(m, n == 1 ? NULL : kinds[k])) != NULL
             && (n == 1 ? uam_gdb_listen(g[k], p) : uam_gdb_open(g[k], p)) == UAM_OK;
        if (ok && mon)
            uam_gdb_set_rcmd(g[k], gdb_monitor_cmd, mon);
        if (!ok)
            fprintf(stderr, "uam-run: cannot start the gdb server on %s\n", p);
    }
    uam_stop_reason why = ok ? uam_gdb_serve_all(g, n, max_insns) : UAM_STOP_ERROR;
    for (unsigned k = 0; k < n; k++)
        uam_gdb_destroy(g[k]);
    return why;
}

/* ---- --unknown-mmio stop --------------------------------------------------- */

/* The bus's unmapped device for the stop policy: the first access to an address nothing
 * decodes does not happen, and the run stops at the instruction that made it. */
typedef struct stop_unmapped {
    uam_device   dev;
    uam_machine *m;
    bool         hit;
    uint64_t     addr, val;
    unsigned     size;
    bool         is_write;
    uam_origin   at;
    bool         at_ok;
} stop_unmapped;

static uam_status su_access(uam_device *d, uint64_t addr, unsigned size, bool is_write, uint64_t val)
{
    stop_unmapped *s = UAM_CONTAINER_OF(d, stop_unmapped, dev);
    if (!s->hit) {
        s->hit = true;
        s->addr = addr;
        s->size = size;
        s->is_write = is_write;
        s->val = val;
        s->at_ok = uam_origin_get(&s->at);
    }
    uam_machine_stop_at_fault(s->m, UAM_STOP_UNMAPPED);
    return UAM_ERR_FAULT;
}

static uam_status su_read(uam_device *d, uint64_t addr, unsigned size, uint64_t *val)
{
    *val = 0;
    return su_access(d, addr, size, false, 0);
}

static uam_status su_write(uam_device *d, uint64_t addr, unsigned size, uint64_t val)
{
    return su_access(d, addr, size, true, val);
}

static const uam_device_ops stop_unmapped_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam-run,stop-unmapped" },
    .read = su_read, .write = su_write,
};

/* ---- --history ---------------------------------------------------------------- */

/* The trace flags of any hart (the runner sets every hart's alike), and whether any keeps
 * a history. */
static unsigned harts_trace(uam_machine *m)
{
    unsigned t = 0;
    for (unsigned i = 0; i < uam_machine_ncpus(m); i++)
        t |= uam_hart_trace(uam_machine_hart(m, i));
    return t;
}

static bool any_history(uam_machine *m)
{
    bool on = false;
    for (unsigned i = 0; i < uam_machine_ncpus(m); i++)
        on |= uam_hart_history_on(uam_machine_hart(m, i));
    return on;
}

/* Empty the rings of every history the machine keeps (--history's, the monitor's). */
static void clear_history(uam_machine *m)
{
    for (unsigned k = 0; k < uam_machine_ninstruments(m); k++)
        uam_history_clear(uam_machine_instrument_at(m, k));   /* nothing for the others */
}

/* --stats: the HELPER ops executed, in all and by helper, most called first (the float and
 * vector units' helpers among them: REDESIGN 20.9). */
typedef struct helper_count { const char *name; uint64_t n; } helper_count;
typedef struct helper_counts { helper_count *v; size_t n, cap; bool oom; } helper_counts;

static void add_helper_count(void *ctx, const char *name, uint64_t n)
{
    helper_counts *c = ctx;
    if (c->n == c->cap) {
        size_t cap = c->cap ? 2 * c->cap : 64;
        helper_count *v = realloc(c->v, cap * sizeof *v);
        if (!v) {
            c->oom = true;
            return;
        }
        c->v = v;
        c->cap = cap;
    }
    c->v[c->n++] = (helper_count){ name, n };
}

static int by_calls(const void *a, const void *b)
{
    const helper_count *x = a, *y = b;
    return x->n != y->n ? (x->n < y->n ? 1 : -1) : strcmp(x->name, y->name);
}

static void print_helper_calls(uam_machine *m)
{
    helper_counts c = { 0 };
    uam_machine_helper_calls(m, add_helper_count, &c);
    uint64_t total = 0;
    for (size_t i = 0; i < c.n; i++)
        total += c.v[i].n;
    if (c.n)
        qsort(c.v, c.n, sizeof *c.v, by_calls);
    fprintf(stderr, "stats: helper calls=%llu", (unsigned long long)total);
    for (size_t i = 0; i < c.n; i++)
        fprintf(stderr, " %s=%llu", c.v[i].name, (unsigned long long)c.v[i].n);
    fprintf(stderr, "%s\n", c.oom ? " (out of memory: not all listed)" : "");
    free(c.v);
}

static void print_history(uam_machine *m, FILE *out)
{
    for (unsigned i = 0, n = uam_machine_ncpus(m); i < n; i++)
        uam_hart_history_print(uam_machine_hart(m, i), out, "history: ");
}

/* ---- --backtrace -------------------------------------------------------------- */

typedef struct bt_syms {
    bool        on;
    uam_symtab *tab;
    uint64_t    mask;   /* clears the ISA's pc state bits */
} bt_syms;

static bt_syms g_bt;   /* the image's symbols, loaded for --backtrace */

static bool bt_name(void *ctx, uint64_t pc, char *buf, size_t n)
{
    const bt_syms *b = ctx;
    const char *name;
    uint64_t off;
    if (!b->tab || !uam_symtab_find(b->tab, pc & b->mask, &name, &off))
        return false;
    if (off)
        snprintf(buf, n, "%s+0x%llx", name, (unsigned long long)off);
    else
        snprintf(buf, n, "%s", name);
    return true;
}

static void print_backtrace(uam_machine *m, FILE *out)
{
    for (unsigned i = 0, n = uam_machine_ncpus(m); i < n; i++) {
        char prefix[UAM_NAME_MAX + 16];
        if (n > 1)
            snprintf(prefix, sizeof(prefix), "backtrace: %s ",
                     uam_brick_name(uam_hart_brick(uam_machine_hart(m, i))));
        else
            snprintf(prefix, sizeof(prefix), "backtrace: ");
        bt_syms b = g_bt;   /* the pcs are processor i's, with its ISA's state bits */
        b.mask = ~uam_isa_pc_state_bits(uam_hart_isa(uam_machine_hart(m, i)));
        uam_frames_backtrace_print(uam_machine_find_instrument_type(m, "frames"), i, out, prefix,
                                   bt_name, &b);
    }
}

/* --on: a rule's symbols are the ELF image's. */
static bool rule_symbol(void *ctx, const char *name, uint64_t *value)
{
    uint64_t size;
    const char *why;
    return uam_elf_symbol(ctx, name, value, &size, &why) == UAM_OK;
}

/* --snapshot-at: save once, on the first arrival. */
typedef struct snap_at {
    uam_machine *m;
    const char  *path;
    bool         done;
} snap_at;

static uam_hook_action snapshot_at_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    snap_at *sa = ctx;
    if (sa->done)
        return UAM_HOOK_CONTINUE;
    sa->done = true;
    char tag[UAM_NAME_MAX + 4];
    if (uam_machine_save_snapshot(sa->m, sa->path) == UAM_OK)
        fprintf(stderr, "uam-run: snapshot saved to %s at pc 0x%llx (icount %llu%s)\n", sa->path,
                (unsigned long long)pc, (unsigned long long)cpu->icount,
                cpu_tag(cpu, tag, sizeof(tag)));
    else
        fprintf(stderr, "uam-run: saving a snapshot to %s failed\n", sa->path);
    return UAM_HOOK_CONTINUE;
}

static uam_hook_action break_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    char tag[UAM_NAME_MAX + 4];
    flockfile(stderr);   /* the line whole beside another machine's thread (--threads) */
    if (ctx)   /* a world of several machines: the machine's name */
        fprintf(stderr, "uam-run: %s: ", (const char *)ctx);
    fprintf(stderr, ctx ? "breakpoint at 0x%llx (icount %llu%s)\n"
                        : "uam-run: breakpoint at 0x%llx (icount %llu%s)\n", (unsigned long long)pc,
            (unsigned long long)cpu->icount, cpu_tag(cpu, tag, sizeof(tag)));
    funlockfile(stderr);
    return UAM_HOOK_STOP;
}

/* With --trace while fuzzing or replaying: a frontend around the real one that gives each
 * input its own trace section. The boot's traces end with its summaries (at the INIT
 * report); each input's begin with a "trace: input ID" line and end with its own. */
typedef struct trace_fe {
    const uam_fuzz_frontend *fe;
    void                    *ctx;
    rtrace                  *rt;
    uam_machine             *m;
    bool                     history;   /* --history: print it for each input that is not ok */
    bool                     backtrace; /* --backtrace: the same for the call stack */
} trace_fe;

static uam_status trace_fe_hello(void *ctx, const uam_fuzz_info *info)
{
    trace_fe *t = ctx;
    return t->fe->hello ? t->fe->hello(t->ctx, info) : UAM_OK;
}

static int trace_fe_next(void *ctx, uint8_t **data, size_t *len, uint64_t *id)
{
    trace_fe *t = ctx;
    int rc = t->fe->next_input(t->ctx, data, len, id);
    if (rc > 0) {
        rtrace_restart(t->rt);
        if (t->history)
            clear_history(t->m);
        fprintf(t->rt->out, "trace: input %llu\n", (unsigned long long)*id);
    }
    return rc;
}

static uam_status trace_fe_report(void *ctx, uint64_t id, uam_fuzz_verdict v, uint64_t detail,
                                  const uint8_t *map, size_t map_size, int kind)
{
    trace_fe *t = ctx;
    if (kind == UAM_FUZZ_KIND_INIT)
        fprintf(t->rt->out, "trace: the boot to the begin pc ends\n");
    else if (v != UAM_FUZZ_OK) {
        if (t->history)
            print_history(t->m, t->rt->out);
        if (t->backtrace)
            print_backtrace(t->m, t->rt->out);
    }
    rtrace_finish(t->rt);
    return t->fe->report(t->ctx, id, v, detail, map, map_size, kind);
}

static void trace_fe_bye(void *ctx)
{
    trace_fe *t = ctx;
    if (t->fe->bye)
        t->fe->bye(t->ctx);
}

static const uam_fuzz_frontend trace_frontend = {
    .hello = trace_fe_hello, .next_input = trace_fe_next, .report = trace_fe_report,
    .bye = trace_fe_bye,
};

/* A plain run's coverage counts by group, as the harness's does (uam_fuzz_config.group_by), so
 * that both make the same map of the same path. */
static bool group_coverage(uam_machine *m, uam_instrument *cov, const uam_runner_setup *xs)
{
    if (xs->cov_hart)
        return true;   /* one hart's coverage has nothing to tell apart */
    unsigned *group = malloc(sizeof(*group) * uam_machine_nharts(m));
    if (!group) {
        fprintf(stderr, "uam-run: out of memory\n");
        return false;
    }
    bool ok = uam_cov_groups(m, xs->group_by, xs->hart, group) < 2
              || uam_coverage_set_groups(cov, group) == UAM_OK;
    free(group);
    if (!ok)
        fprintf(stderr, "uam-run: cannot count coverage by group\n");
    return ok;
}

/* --fuzz-begin: the harness with the replay frontend. Returns the exit status. */
/* The extensions of a run and their states. */
typedef struct ext_set {
    const uam_runner_ext *const *ext;
    void                **st;
    size_t                n;
} ext_set;

static int run_fuzz(uam_machine *m, const uam_fuzz_config *fz, bool cov_blocks, const char *route,
                    uam_mmio_input *mmio_input, const char *replay, const char *cov_out,
                    uint64_t map_size, bool stats, const uam_runner_setup *xs, const ext_set *es,
                    rtrace *rt)
{
    char err[512];
    uam_fuzz_config cfg = *fz;
    cfg.map_size = (uint32_t)map_size;
    uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
    if (!f) {
        fprintf(stderr, "uam-run: cannot set up fuzzing: %s\n", err);
        return 2;
    }
    int rc = 2;
    uam_fuzz_replay *r = NULL;
    const uam_cov_block_opts bo = { .ranges = xs->ranges, .n_ranges = xs->n_ranges,
                                    .splits = true, .contexts = xs->contexts,
                                    .no_history = xs->no_history };
    if (cov_blocks && (xs->block_scheme ? uam_fuzz_set_block_coverage_ex(f, &bo, xs->scheme)
                                        : uam_fuzz_set_block_coverage(f)) != UAM_OK) {
        fprintf(stderr, "uam-run: cannot enable coverage\n");
        goto out;
    }
    if (xs->sites) {
        if (uam_fuzz_set_sites(f, xs->sites, xs->n_sites, xs->scheme, err, sizeof(err)) != UAM_OK) {
            fprintf(stderr, "uam-run: coverage sites: %s\n", err);
            goto out;
        }
        for (unsigned i = 0; xs->namer && i < uam_machine_ncpus(m); i++)
            if (uam_hart_cov_pass(uam_machine_hart(m, i)))
                uam_cov_pass_set_namer(uam_hart_cov_pass(uam_machine_hart(m, i)), xs->namer,
                                       xs->namer_ctx);
    }
    for (size_t i = 0; i < es->n; i++)
        if (es->ext[i]->attach && es->ext[i]->attach(es->st[i], m, f) != UAM_OK)
            goto out;
    if (mmio_input && uam_fuzz_add_route(f, "mmio", uam_fuzz_mmio_deliver, mmio_input) != UAM_OK)
        goto out;
    if (uam_fuzz_select_route(f, route, err, sizeof(err)) != UAM_OK) {
        fprintf(stderr, "uam-run: --fuzz-input: %s\n", err);
        goto out;
    }
    if (!xs->frontend && !(r = uam_fuzz_replay_create_ex(replay, f, stdout, xs->replay_sidecars,
                                                         xs->n_replay_sidecars)))
        goto out;
    if (replay)
        uam_fuzz_set_uninit_policy(f, UAM_FUZZ_UNINIT_ALL);   /* every input, not just new coverage */
    g_fuzz = f;
    trace_fe tfe = {
        .fe = xs->frontend ? xs->frontend : &uam_fuzz_replay_frontend,
        .ctx = xs->frontend ? xs->frontend_ctx : r,
        .rt = rt,
        .m = m,
        .history = any_history(m),
        .backtrace = g_bt.on,
    };
    const bool traced = rt->flags || harts_trace(m) || tfe.history || tfe.backtrace;
    uam_status st = traced ? uam_fuzz_run(f, &trace_frontend, &tfe)
                           : uam_fuzz_run(f, tfe.fe, tfe.ctx);
    g_fuzz = NULL;
    fflush(stdout);
    const uam_fuzz_stats *fs = uam_fuzz_get_stats(f);
    if (uam_fuzz_aborted(f)) {
        fprintf(stderr, "uam-run: fuzz: interrupted\n");
        rc = 130;
    } else if (st != UAM_OK) {
        fprintf(stderr, "uam-run: fuzz: stopped by an error after %llu inputs\n",
                (unsigned long long)fs->iterations);
    } else {
        rc = r ? uam_fuzz_replay_exit_status(r) : 0;
    }
    fprintf(stderr, "uam-run: fuzz: %llu inputs: %llu ok, %llu crash (fault), %llu crash (guard), "
            "%llu crash (oracle), %llu hang, %llu timeout, %llu rejected\n",
            (unsigned long long)fs->iterations,
            (unsigned long long)fs->by_verdict[UAM_FUZZ_OK],
            (unsigned long long)fs->by_verdict[UAM_FUZZ_CRASH_FAULT],
            (unsigned long long)fs->by_verdict[UAM_FUZZ_CRASH_GUARD],
            (unsigned long long)fs->by_verdict[UAM_FUZZ_CRASH_ORACLE],
            (unsigned long long)fs->by_verdict[UAM_FUZZ_HANG],
            (unsigned long long)fs->by_verdict[UAM_FUZZ_TIMEOUT],
            (unsigned long long)fs->by_verdict[UAM_FUZZ_REJECTED]);
    if (uam_world_nmachines(uam_machine_world(m)) > 1)
        fprintf(stderr, "uam-run: fuzz: %llu crash (peer); machines restored %llu, left as they "
                "stood %llu\n", (unsigned long long)fs->by_verdict[UAM_FUZZ_CRASH_PEER],
                (unsigned long long)fs->machines_restored, (unsigned long long)fs->machines_kept);
    if (uam_machine_find_instrument_type(m, "uninit"))
        fprintf(stderr, "uam-run: fuzz: uninit: %llu runs repeated with memory filled, %llu "
                "differed\n", (unsigned long long)fs->uninit_checked,
                (unsigned long long)fs->uninit_diverged);
    if (cov_out) {
        size_t n;
        const uint8_t *map = r ? uam_fuzz_replay_last_map(r, &n) : uam_fuzz_map(f, &n);
        FILE *fp = map ? fopen(cov_out, "wb") : NULL;
        bool ok = fp && fwrite(map, 1, n, fp) == n;
        if (fp && fclose(fp) != 0)
            ok = false;
        if (!ok) {
            fprintf(stderr, "uam-run: cannot write the coverage map to %s\n", cov_out);
            if (rc == 0)
                rc = 2;
        }
    }
    if (stats) {
        size_t n;
        const uint8_t *map = uam_fuzz_map(f, &n);
        size_t hit = 0;
        for (size_t i = 0; i < n; i++)
            hit += map[i] != 0;
        fprintf(stderr, "stats: coverage map=%zu bytes, buckets hit by the last input=%zu\n", n, hit);
    }
out:
    uam_fuzz_replay_destroy(r);
    uam_fuzz_destroy(f);
    return rc;
}

/* ---- the runner's own monitor commands: trace, mmio-rule -------------------------- */

typedef struct mon_run {
    uam_machine *m;
    rtrace      *rt;
    uam_chardev *console;
    uam_instrument *rules;  /* --on: their log follows the trace output */
    FILE        *own_fp;    /* "trace file": opened here, closed at the end */
    unsigned     n_mmio;    /* "mmio-rule" rules placed */
    uint64_t     trace_lo, trace_hi, trace_after;   /* the executor trace's range */
    uam_brick   *trace_target;   /* the executor trace's hart (-t ...,hart=; "trace on
                                  * LIST,hart="); NULL: every hart */
} mon_run;

static const struct { const char *name; unsigned exec, rt; } trace_names[] = {
    { "blocks", UAM_TRACE_BLOCKS, 0 }, { "ir", UAM_TRACE_IR, 0 },
    { "exc", UAM_TRACE_EXC, RT_EXC_SUM }, { "call", UAM_TRACE_CALL, 0 },
    { "mmio", 0, RT_MMIO },
    { "mmio-summary", 0, RT_MMIO_SUM }, { "sysreg", 0, RT_SYSREG },
    { "sysreg-all", 0, RT_SYSREG_ALL }, { "irq", 0, RT_IRQ }, { "console", 0, RT_CONSOLE },
    { "dma", 0, RT_DMA }, { "link", 0, RT_LINK },
    { "slot", 0, RT_SLOT }, { "i2c", 0, RT_I2C }, { "spi", 0, RT_SPI },
};

/* The traces placed again: the runner's ("run-trace") and the executors' ("trace", on
 * r->trace_target's hart, else on every hart), each only with flags. */
static bool mon_trace_apply(mon_run *r, unsigned exec_t, unsigned rt_t)
{
    rtrace_remove(r->rt);
    r->rt->flags = rt_t;
    bool ok = rtrace_place(r->rt, r->m, r->console, r->rt->out);
    bool retranslate = false;
    for (unsigned i = 0; i < uam_machine_ncpus(r->m); i++) {
        uam_hart *h = uam_machine_hart(r->m, i);
        const bool traced = !r->trace_target || uam_hart_brick(h) == r->trace_target;
        retranslate |= ((traced ? exec_t : 0) ^ uam_hart_trace(h))
                       & (UAM_TRACE_BLOCKS | UAM_TRACE_IR);
    }
    uam_instrument *et = uam_machine_find_instrument_type(r->m, "trace");
    if (et && uam_instrument_target(et) != r->trace_target) {   /* another hart now */
        uam_instrument_remove(et);
        et = NULL;
    }
    if (et && exec_t) {
        uam_trace_set_flags(et, exec_t);
    } else if (exec_t) {
        et = uam_trace_create(r->m, "trace", r->trace_target, exec_t);
        ok = ok && et;
        if (et)
            uam_trace_set_range(et, r->trace_lo, r->trace_hi, r->trace_after);
    } else {
        uam_instrument_remove(et);
    }
    for (unsigned i = 0; retranslate && i < uam_machine_ncpus(r->m); i++)
        uam_hart_flush(uam_machine_hart(r->m, i));   /* blocks are chained, and ir printed,
                                                      * as they are translated */
    return ok;
}

static void mon_cmd_trace(uam_monitor_call *c, void *ctx)
{
    mon_run *r = ctx;
    const char *sub = uam_monitor_arg(c, 1);
    unsigned cur_t = harts_trace(r->m), cur_rt = r->rt->flags;
    if (sub && (!strcmp(sub, "on") || !strcmp(sub, "off")) && uam_monitor_argc(c) == 3) {
        unsigned t = 0, rtf = 0;
        char err[400], list[256];
        uam_name_sel sel;
        uam_name_where wh;
        const bool on = !strcmp(sub, "on");
        snprintf(list, sizeof(list), "%s", uam_monitor_arg(c, 2));
        /* LIST[,hart=NAME][,space=NAME], as -t takes it: hart= the executor traces' hart,
         * space= the MMIO and DMA traces' space; what is not given stays as it is. */
        if (!uam_name_take(list, on ? UAM_SEL_HART | UAM_SEL_SPACE : 0, &sel, err, sizeof(err))
            || !uam_name_select(r->m, &sel, &wh, err, sizeof(err))
            || !parse_trace_err(list, &t, &rtf, err, sizeof(err))) {
            uam_monitor_fail(c, "trace: %s", err);
            return;
        }
        if (on && !strcmp(list, "all") && !(cur_rt & RT_LINK))
            rtf &= ~RT_LINK;   /* "all" but link, which only the start can set */
        if (on && (rtf & RT_LINK) && !(cur_rt & RT_LINK)) {
            uam_monitor_fail(c, "trace: link is set when the run starts (-t link)");
            return;
        }
        if (!on && !strcmp(list, "all")) {   /* every trace, blocks and ir included */
            t = ~0u;
            rtf = ~0u;
        }
        if (!on)
            rtf &= ~RT_LINK;   /* it stays: the taps belong to the link nodes */
        unsigned nt = on ? cur_t | t : cur_t & ~t, nrt = on ? cur_rt | rtf : cur_rt & ~rtf;
        uam_brick *target = sel.hart[0] ? uam_hart_brick(wh.hart) : r->trace_target;
        const unsigned xl = UAM_TRACE_BLOCKS | UAM_TRACE_IR;
        if ((((nt ^ cur_t) & xl) || (target != r->trace_target && ((nt | cur_t) & xl)))
            && uam_monitor_running(uam_monitor_of(c))) {
            uam_monitor_fail(c, "trace: blocks and ir change how code is translated: stop first");
            return;
        }
        r->trace_target = target;
        if (sel.space[0])
            r->rt->only_space = wh.space;
        if (!mon_trace_apply(r, nt, nrt)) {
            uam_monitor_fail(c, "trace: cannot place it (logged)");
            return;
        }
        cur_t = nt;
        cur_rt = nrt;
    } else if (sub && !strcmp(sub, "file") && uam_monitor_argc(c) == 3) {
        const char *path = uam_monitor_arg(c, 2);
        FILE *f = strcmp(path, "-") ? fopen(path, "w") : NULL;
        if (strcmp(path, "-") && !f) {
            uam_monitor_fail(c, "trace: %s: %s", path, strerror(errno));
            return;
        }
        FILE *out = f ? f : stderr;
        for (unsigned i = 0; i < uam_machine_ncpus(r->m); i++)
            uam_hart_set_trace_out(uam_machine_hart(r->m, i), out);
        uam_machine_set_guard_log(r->m, out);
        if (r->rules)
            uam_rules_set_log(r->rules, out);
        r->rt->out = out;
        if (r->own_fp)
            fclose(r->own_fp);
        r->own_fp = f;
        uam_monitor_field(c, "file", "%s", f ? path : "stderr");
    } else if (sub) {
        uam_monitor_fail(c, "trace [on LIST[,hart=NAME][,space=NAME] | off LIST | file PATH|-]");
        return;
    }
    char names[256] = "";
    for (size_t i = 0; i < UAM_ARRAY_LEN(trace_names); i++)
        if ((trace_names[i].exec && (cur_t & trace_names[i].exec))
            || (!trace_names[i].exec && (cur_rt & trace_names[i].rt)))
            snprintf(names + strlen(names), sizeof(names) - strlen(names), "%s%s",
                     names[0] ? "," : "", trace_names[i].name);
    uam_monitor_field(c, "traces", "%s", names[0] ? names : "none");
    if (r->trace_target)
        uam_monitor_field(c, "hart", "%s", uam_brick_name(r->trace_target));
    if (r->rt->only_space)
        uam_monitor_field(c, "space", "%s", uam_brick_name(uam_space_brick(r->rt->only_space)));
}

static void mon_cmd_mmio_rule(uam_monitor_call *c, void *ctx)
{
    mon_run *r = ctx;
    uam_mmio_rule rule;
    char err[400];
    char text[512];
    uam_name_sel sel;
    uam_name_where wh;
    if (!uam_monitor_rest(c, 1) || strlen(uam_monitor_rest(c, 1)) >= sizeof(text)) {
        uam_monitor_fail(c, "mmio-rule ADDR[+SIZE]=POLICY[,width=N][,set=MASK][,clear=MASK]"
                         "[,space=NAME]");
        return;
    }
    strcpy(text, uam_monitor_rest(c, 1));
    if (!uam_record_tool_write(uam_machine_world(r->m), "the monitor", "mmio-rule", err,
                               sizeof(err))) {
        uam_monitor_fail(c, "%s", err);
        return;
    }
    /* space=NAME, as --mmio-rule takes it; else the space of the client's hart, as the
     * memory commands use. */
    if (!uam_name_take(text, UAM_SEL_SPACE, &sel, err, sizeof(err))
        || !uam_name_select(r->m, &sel, &wh, err, sizeof(err))) {
        uam_monitor_fail(c, "mmio-rule: %s", err);
        return;
    }
    if (uam_mmio_rule_parse(text, &rule, err, sizeof(err)) != UAM_OK) {
        uam_monitor_fail(c, "mmio-rule: %s", err);
        return;
    }
    if (rule.policy == UAM_MMIO_INPUT) {
        uam_monitor_fail(c, "mmio-rule: input rules are set when the run starts (--mmio-rule)");
        return;
    }
    if (r->n_mmio >= 300) {
        uam_monitor_fail(c, "mmio-rule: at most 300 from the monitor");
        return;
    }
    char name[48];
    snprintf(name, sizeof(name), "mon-rule%u-0x%llx", r->n_mmio, (unsigned long long)rule.addr);
    /* Above every --mmio-rule (UAM_PRIO_STUB + 0..511), later ones above earlier ones,
     * still below every real device. A rule that cannot be placed still takes its
     * number. */
    const int prio = UAM_PRIO_STUB + (int)UAM_MAX_MMIO_RULES + (int)r->n_mmio;
    r->n_mmio++;
    uam_space *sp = sel.space[0] ? wh.space : uam_hart_space(uam_monitor_hart(c));
    if (!uam_mmio_rule_create(r->m, name, uam_space_brick(sp), &rule, prio, NULL)) {
        uam_monitor_fail(c, "mmio-rule: cannot place 0x%llx+0x%llx", (unsigned long long)rule.addr,
                         (unsigned long long)rule.size);
        return;
    }
    uam_monitor_field(c, "rule", "%s", name);
}

/* gdb's "monitor CMD": the monitor's commands, from the debugger's stop. */
static char *gdb_monitor_cmd(void *ctx, const char *cmd)
{
    char *out = NULL;
    uam_monitor_execute(ctx, cmd, &out);
    return out;
}

/* ---- a board of several machines ----------------------------------------------------- */

/* What the options give each machine of a world of several, as given (run_world). */
typedef struct mach_trace {
    unsigned     exec, rt;   /* the executor's and the runner's trace flags */
    uam_name_sel sel;
    opt_mach     m;
} mach_trace;
typedef struct mach_history {
    uint32_t     n;
    uam_name_sel sel;
    opt_mach     m;
} mach_history;
typedef struct mach_quantum {
    uint32_t quantum;
    opt_mach m;
} mach_quantum;
typedef struct mach_caches {
    uam_hart_caches caches;
    opt_mach        m;
} mach_caches;
typedef struct mach_console {
    const char  *spec;
    opt_mach     m;
    uam_chardev *cd;
} mach_console;

typedef struct world_opts {
    mach_trace   traces[MAX_LIST];
    mach_history hist[MAX_LIST];
    mach_quantum quant[MAX_LIST];
    mach_caches  caches[MAX_LIST];
    mach_console cons[MAX_LIST];
    unsigned     n_traces, n_hist, n_quant, n_caches, n_cons;
    opt_mach     guard_mach[MAX_LIST], mem_mach[MAX_LIST], mmio_mach[UAM_MAX_MMIO_RULES];
    const char  *uncarried[MAX_LIST];   /* options a world of several does not take */
    unsigned     n_uncarried;
    const char  *unc_fuzz[MAX_LIST];    /* ... nor a fuzz run of one (REDESIGN 21.8) */
    unsigned     n_unc_fuzz;
    bool         console_plain;          /* a --console SPEC with no machine part */
    bool         have_image;             /* the IMAGE operand */
    uint64_t     max_time_ps;            /* --max-time (0: none) */
    bool         threads;                /* --threads[=K]: the threaded runner (REDESIGN 22.9) */
    unsigned     threads_k;              /* its K (0: the runner's default) */
    bool         group_given;            /* --threads-group TIME */
    uint64_t     group_ps;               /* ... its TIME */
    const char  *gdb_specs[MAX_LIST];    /* --gdb MACHINE/PORT */
    unsigned     n_gdb;
    const char *const *monitor_specs;    /* --monitor SPEC */
    size_t       n_monitor;
    bool         monitor_wait, monitor_hold;

    /* The rest of the run's options, as run_main parsed them. */
    const char             *board_name;
    const uam_board_config *cfg;
    const rule_arg         *rule_args;
    unsigned                n_rule_args;
    const plug_arg         *plug_args;
    unsigned                n_plug_args;
    const sym_refs         *syms;
    const pc_list          *log_pcs, *break_pcs;
    char *const            *log_pc_regs_text;
    const char *const      *guard_texts;
    const uam_guard_action *guard_dflt;
    const uam_name_sel     *guard_sel;
    unsigned                n_guards;
    const mem_dump         *mem_dumps;
    const uam_name_sel     *mem_sel;
    unsigned                n_mem_dumps;
    const uam_mmio_rule    *mmio_rules;
    const uam_name_sel     *mmio_sel;
    size_t                  n_mmio_rules;
    uint64_t                trace_lo, trace_hi, trace_after, mmio_lo, mmio_hi;
    bool                    trace_after_rel;
    FILE                   *trace_fp;
    bool                    verify, optimize, chain, use_jit, stats, dump, state_digest;
    bool                    show_map;
    unsigned                block_insns;
    uint64_t                max_stall;
    const uam_name_sel     *map_sel;
    const opt_mach         *map_mach;
    const char             *load_snap, *save_snap;
    const char             *record_path, *replay_path;   /* --record, --replay (record.h) */
    uam_replayer           *replayer;            /* placed before the link nodes (run_main) */
    bool                    replay_media;                /* --replay-media */
    uam_input              *input;                     /* --input FILE (input.h; held) */
    const char             *input_path;

    /* What run_world made that outlives the world (world_done frees it after). */
    struct wmach           *wm;
    unsigned                nm;
    log_pc_ctx             *hits;
} world_opts;

/* "--input tool": the stream tools enter into, no script's file (one of that name: "./tool"). */
static bool input_is_tool(const char *path) { return !strcmp(path, "tool"); }

/* --input FILE, once the world is sealed: a device of the board took /input (else the board
 * offers no input stream), and the script's expect steps watch `cd`, the console of the
 * machine that took it (NULL, or another machine's: none). false after saying why. */
static bool input_taken(uam_input *in, const char *path, const char *board, uam_chardev *cd)
{
    if (!in)
        return true;
    const uam_brick *by = uam_backend_taker(&in->backend);
    if (!by || !by->machine) {
        fprintf(stderr, "uam-run: --input %s: board '%s' offers no input stream (no device of "
                "it takes /input)\n", path, board);
        return false;
    }
    if (input_is_tool(path))
        return true;
    const uam_brick *cby = cd ? uam_backend_taker(&cd->backend) : NULL;
    if (!cby || cby->machine != by->machine)
        cd = NULL;
    if (uam_input_script_watch(in, cd) != UAM_OK) {
        fprintf(stderr, "uam-run: --input %s: its expect steps wait for a console of machine "
                "%s, which has none\n", path, uam_machine_name(by->machine));
        return false;
    }
    return true;
}

/* The waits of --input FILE's script (`frame`, `on`, `poll`: uam/input.h) fit the machine that
 * took it, before anything runs and once a snapshot is loaded; false after saying why not. */
static bool input_fits(uam_input *in, const char *path)
{
    char why[700];
    if (!in || input_is_tool(path) || uam_input_script_check(in, why, sizeof(why)))
        return true;
    fprintf(stderr, "uam-run: --input %s: refused: %s\n", path, why);
    return false;
}

/* ---- run_world: a board of several machines (REDESIGN 21.6) -------------------------- */

/* Each machine's part of the run. */
typedef struct wmach {
    uam_machine    *m;
    const char     *name;
    uam_chardev    *console;   /* --console NAME/SPEC (NULL: none) */
    FILE           *log;       /* its traces and logs: "NAME: " before each line, to
                                * --trace-file, else stderr */
    FILE           *err;       /* its lines on stderr (-d, history): "NAME: " before each */
    rtrace         *rt;
    uam_instrument *rules;
    bool            history;
} wmach;

/* The machines of w as a list ("a, b"). */
static void machine_list(uam_world *w, char *buf, size_t n)
{
    size_t at = 0;
    buf[0] = 0;
    for (unsigned i = 0; i < uam_world_nmachines(w) && at < n; i++)
        at += (size_t)snprintf(buf + at, n - at, "%s%s", i ? ", " : "",
                               uam_machine_name(uam_world_machine(w, i)));
}

static uam_machine *machine_named(uam_world *w, const char *name)
{
    for (unsigned i = 0; i < uam_world_nmachines(w); i++)
        if (!strcmp(uam_machine_name(uam_world_machine(w, i)), name))
            return uam_world_machine(w, i);
    return NULL;
}

/* The options that may leave the machine out on a board of several: then every machine. */
static bool every_machine_opt(const char *opt)
{
    return !strcmp(opt, "quantum") || !strcmp(opt, "caches") || !strcmp(opt, "map");
}

/* The machines the options named against the board built: on a board of several, a
 * machine of it, named wherever an option acts in a machine; on a board of one, machine=
 * names its one (a MACHINE/NAME is the resolver's to check, as before). false after
 * saying why. */
static bool check_machines(uam_world *w, const char *board)
{
    char list[512];
    machine_list(w, list, sizeof(list));
    const bool several = uam_world_nmachines(w) > 1;
    for (unsigned i = 0; i < g_nmachs; i++) {
        const mach_ref *r = &g_machs[i];
        if (!several && !strcmp(r->opt, "console")) {
            fprintf(stderr, "uam-run: --console %s/SPEC: board '%s' has one machine (--console "
                    "SPEC)\n", r->m.name, board);
            return false;
        }
        if (r->m.name[0] && (several || r->m.item)
            && (several ? !machine_named(w, r->m.name)
                        : strcmp(r->m.name, uam_machine_name(uam_world_machine(w, 0))))) {
            fprintf(stderr, "uam-run: --%s: board '%s' has no machine '%s' (its machines: %s)\n",
                    r->opt, board, r->m.name, list);
            return false;
        }
        if (several && !r->m.name[0] && !every_machine_opt(r->opt)) {
            fprintf(stderr, "uam-run: --%s: board '%s' has several machines: name one "
                    "(machine=NAME, or MACHINE/NAME in hart= or space=; its machines: %s)\n",
                    r->opt, board, list);
            return false;
        }
    }
    return true;
}

/* An option given for machine `om` (none: every machine) applies to machine `name`. */
static bool for_machine(const opt_mach *om, const char *name)
{
    return !om->name[0] || !strcmp(om->name, name);
}

/* The exit status of a machine stopped for `why` with `status` (uam-run's, as for a board
 * of one). */
static int stop_rc(uam_stop_reason why, int64_t status)
{
    switch (why) {
    case UAM_STOP_REQUEST:
    case UAM_STOP_HALT:
        return status == 0 ? 0 : status == 130 ? 130 : status > 0 && status < 124 ? (int)status : 1;
    case UAM_STOP_INSN_LIMIT:
    case UAM_STOP_TIME_LIMIT: return 124;
    case UAM_STOP_DEADLOCK:   return 125;
    case UAM_STOP_LIVELOCK:   return 128;
    case UAM_STOP_DEBUG:
    case UAM_STOP_HOOK:       return 127;
    case UAM_STOP_GUARD:      return 129;
    case UAM_STOP_UNMAPPED:   return 131;
    default:                  return 126;
    }
}

/* Where a machine that stopped for `why` stands: the pc of the hart that stopped it, `tag`
 * naming it where it is not the first (" (hart1)", for the line's end); where no one hart did (a
 * limit, a deadlock), the first hart's. (A debugger or the monitor may find a limit reached
 * without a run: the last one's hart did not end this.) */
static uint64_t stop_pc(uam_machine *m, uam_stop_reason why, char *tag, size_t n)
{
    uam_hart *first = uam_machine_default_hart(m), *h = uam_machine_ended_by(m);
    tag[0] = 0;
    if (!h || h == first || why == UAM_STOP_INSN_LIMIT || why == UAM_STOP_TIME_LIMIT)
        return uam_hart_pc(first);
    snprintf(tag, n, " (%s)", uam_brick_name(uam_hart_brick(h)));
    return uam_hart_pc(h);
}

/* The world's unit in Hz: its hub's (a machine's node's), else the picosecond. */
static uint64_t world_unit_hz(uam_world *w)
{
    for (unsigned i = 0; i < uam_world_nmachines(w); i++) {
        const uam_link_node *n = uam_machine_link_node(uam_world_machine(w, i));
        if (n && uam_link_node_unit_hz(n))
            return uam_link_node_unit_hz(n);
    }
    return UAM_LINK_UNIT_HZ;
}

/* What run_world made that the world used: freed after the world. */
static void world_done(world_opts *o)
{
    for (unsigned i = 0; o->wm && i < o->nm; i++) {
        if (o->wm[i].log)
            fclose(o->wm[i].log);
        if (o->wm[i].err)
            fclose(o->wm[i].err);
        free(o->wm[i].rt);
    }
    free(o->wm);
    free(o->hits);
    o->wm = NULL;
    o->hits = NULL;
}

/*
 * Run the sealed-to-be world w of several machines (the board built, its options read): the
 * runner's options each in the machine it names, the world run by its runner in exact time
 * to the first machine that stops (UAM_WORLD_END_FIRST), or to --max-time. The exit status
 * is that machine's, as a board of one's; the closing lines name each machine.
 */
/* A console that takes nothing from the host: what a fuzz run of a board of several machines
 * keeps (what the host types would reach a machine outside the input and the snapshot; on
 * a world the runner reads it while the machines run). */
static bool console_output_only(const char *spec)
{
    return !strcmp(spec, "null") || !strcmp(spec, "stdout")
        || (!strncmp(spec, "file:", 5) && !strstr(spec, ",in="));
}

/*
 * A fuzz run of a board of several machines (REDESIGN 21.8): what it refuses, the machine
 * under test (*ti: the machine --fuzz-begin's hart= names, else --fuzz-input's MACHINE/),
 * and what the runner places in every other machine before sealing (its --mmio-rule,
 * --caches, --quantum). What is left in rules, *caches and *quantum is the machine under
 * test's, for the one-machine run that follows; every other option acts on it alone.
 * false after saying why.
 */
static bool fuzz_world_setup(world_opts *o, uam_world *w, const char *board, const char *image,
                             bool console_plain, const mach_console *cons,
                             const uam_board_config *cfg, const uam_name_sel *bound,
                             const uam_name_sel *crash, const char *route, uam_mmio_rule *rules,
                             uam_name_sel *rsel, size_t *n_rules, uam_hart_caches *caches,
                             uint32_t *quantum, unsigned *ti)
{
    char list[512];
    machine_list(w, list, sizeof(list));
    const char *why = "a fuzz run of a board of several machines";
    if (o->n_unc_fuzz) {
        fprintf(stderr, "uam-run: --%s: not on %s (board '%s': %s)\n", o->unc_fuzz[0], why,
                board, list);
        return false;
    }
    if (image) {
        fprintf(stderr, "uam-run: an IMAGE operand: board '%s' has several machines (%s); "
                "--image MACHINE=PATH\n", board, list);
        return false;
    }
    if (console_plain) {
        fprintf(stderr, "uam-run: --console SPEC: not on %s (board '%s': %s); --console "
                "MACHINE/SPEC\n", why, board, list);
        return false;
    }
    for (unsigned i = 0; i < o->n_cons; i++)
        if (!console_output_only(cons[i].spec)) {
            fprintf(stderr, "uam-run: --console %s/%s: not on %s: a console that takes input "
                    "from the host (what the host sends would reach the machine outside the "
                    "input and the snapshot); null, stdout or file:PATH\n", cons[i].m.name,
                    cons[i].spec, why);
            return false;
        }
    if (cfg->n_netdevs) {
        fprintf(stderr, "uam-run: --nic %s: not on %s: a network port to the host (what the "
                "host sends would reach the machine outside the input and the snapshot)\n",
                cfg->netdevs[0].name, why);
        return false;
    }
    char tn[UAM_NAME_MAX] = "";
    name_machine(bound->hart, tn, sizeof(tn));
    const char *colon = route ? strchr(route, ':') : NULL, *slash = route ? strchr(route, '/') : NULL;
    if (!tn[0] && slash && (!colon || colon > slash))
        name_machine(route, tn, sizeof(tn));
    *ti = 0;
    while (*ti < uam_world_nmachines(w) && strcmp(uam_machine_name(uam_world_machine(w, *ti)), tn))
        ++*ti;
    if (!tn[0] || *ti == uam_world_nmachines(w)) {
        if (tn[0])
            fprintf(stderr, "uam-run: fuzz: board '%s' has no machine '%s' (its machines: %s)\n",
                    board, tn, list);
        else
            fprintf(stderr, "uam-run: fuzz: board '%s' has several machines (%s): name the one "
                    "under test, --fuzz-begin PC,hart=MACHINE/HART (or --fuzz-input "
                    "MACHINE/ROUTE)\n", board, list);
        return false;
    }
    char cn[UAM_NAME_MAX] = "";
    name_machine(crash->hart, cn, sizeof(cn));
    if (cn[0] && strcmp(cn, tn)) {
        fprintf(stderr, "uam-run: --fuzz-crash-pc ...,hart=%s: a crash pc of machine %s, not of "
                "the machine under test (%s): a machine beside it that stops ends an input "
                "with crash-peer\n", crash->hart, cn, tn);
        return false;
    }
    for (unsigned i = 0; i < g_nmachs; i++) {
        const mach_ref *r = &g_machs[i];
        if (r->m.name[0] && strcmp(r->m.name, tn) && !every_machine_opt(r->opt)
            && strcmp(r->opt, "mmio-rule") && strcmp(r->opt, "console")) {
            fprintf(stderr, "uam-run: --%s names machine %s: on %s the options act on the "
                    "machine under test (%s) alone, but --mmio-rule, --caches and --quantum\n",
                    r->opt, r->m.name, why, tn);
            return false;
        }
    }
    /* The other machines: their rules, caches and quantum, before sealing. */
    for (unsigned k = 0; k < uam_world_nmachines(w); k++) {
        uam_machine *m = uam_world_machine(w, k);
        const char *name = uam_machine_name(m);
        uam_space *spaces[UAM_MAX_MMIO_RULES];
        uam_mmio_rule mine[UAM_MAX_MMIO_RULES];
        size_t n = 0;
        for (size_t i = 0; k != *ti && i < *n_rules; i++) {
            uam_name_where wh;
            if (strcmp(o->mmio_mach[i].name, name))
                continue;
            if (!where_of(m, "mmio-rule", &rsel[i], &wh))
                return false;
            spaces[n] = wh.space == uam_machine_space(m) ? NULL : wh.space;
            mine[n++] = rules[i];
        }
        uam_status st;
        if (n && (st = uam_board_add_mmio_rules(m, spaces, mine, n, NULL)) != UAM_OK) {
            fprintf(stderr, "uam-run: --mmio-rule: %s\n", uam_status_str(st));
            return false;
        }
        uam_hart_caches c = UAM_CACHES_FLUSHED;
        uint32_t q = 0;
        for (unsigned i = 0; i < o->n_caches; i++)
            if (for_machine(&o->caches[i].m, name))
                c = o->caches[i].caches;
        for (unsigned i = 0; i < o->n_quant; i++)
            if (for_machine(&o->quant[i].m, name) && o->quant[i].quantum)
                q = o->quant[i].quantum;
        if (k == *ti) {
            *caches = c;
            *quantum = q;
            continue;
        }
        for (unsigned i = 0; c != UAM_CACHES_FLUSHED && i < uam_machine_nharts(m); i++)
            if ((st = uam_hart_set_caches(uam_machine_hart(m, i), c)) != UAM_OK) {
                fprintf(stderr, "uam-run: --caches: %s\n", uam_status_str(st));
                return false;
            }
        if (q)
            uam_machine_set_quantum(m, q);
    }
    size_t kept = 0;
    for (size_t i = 0; i < *n_rules; i++)
        if (!strcmp(o->mmio_mach[i].name, tn)) {
            rules[kept] = rules[i];
            rsel[kept] = rsel[i];
            o->mmio_mach[kept++] = o->mmio_mach[i];
        }
    *n_rules = kept;
    return true;
}

/* --threads beside an option the threaded runner does not take (REDESIGN 22.9, decision
 * 8): one line naming both, and that the turn runner takes it with the same result. */
static void threads_refused(const char *other, const char *why)
{
    fprintf(stderr, "uam-run: --threads: not with %s: %s; without --threads (the turn runner) "
            "the run is the same and takes it\n", other, why);
}

/* --stats on threads (REDESIGN 22.9): the workers and thread groups, what each worker
 * did, and the late events of every link port and cross-wire inbox (0, or a defect). */
static void threads_stats(uam_world *w)
{
    const unsigned nm = uam_world_nmachines(w), workers = uam_world_workers(w);
    const unsigned groups = uam_world_thread_groups(w);
    uint64_t late = 0;
    for (unsigned k = 0; k < nm; k++) {
        uam_machine *m = uam_world_machine(w, k);
        const uam_link_node *n = uam_machine_link_node(m);
        for (unsigned p = 0; n && p < uam_link_node_ports(n); p++)
            late += uam_link_port_stats(uam_link_node_port(n, p))->late;
        late += uam_machine_cross_late(m);
    }
    fprintf(stderr, "stats: threads: workers=%u thread groups=%u late events=%llu%s\n", workers,
            groups, (unsigned long long)late,
            workers < 2 ? " (one worker: the turn runner's code on this thread)" : "");
    for (unsigned g = 0; g < groups; g++) {
        char list[512];
        size_t at = 0;
        list[0] = 0;
        for (unsigned k = 0; k < nm && at < sizeof(list); k++)
            if (uam_world_thread_group(w, k) == (int)g)
                at += (size_t)snprintf(list + at, sizeof(list) - at, "%s%s", at ? ", " : "",
                                       uam_machine_name(uam_world_machine(w, k)));
        fprintf(stderr, "stats: thread group %u: %s (worker %u)\n", g, list,
                workers ? g % workers : 0);
    }
    for (unsigned k = 0; k < workers; k++) {
        uam_threaded_stats st;
        if (uam_world_worker_stats(w, k, &st))
            fprintf(stderr, "stats: worker %u: turns=%llu waits=%llu sleeps=%llu runs=%llu\n", k,
                    (unsigned long long)st.turns, (unsigned long long)st.waits,
                    (unsigned long long)st.sleeps, (unsigned long long)st.runs);
    }
}

/* The world's unit in Hz before sealing: its hub's (made by the first link port of a
 * machine), else the picosecond. */
static uint64_t world_unit_unsealed(uam_world *w)
{
    for (unsigned i = 0; i < uam_world_nmachines(w); i++)
        if (uam_machine_link_node(uam_world_machine(w, i))) {
            const uint64_t hz = uam_link_hub_get_config(uam_world_link_hub(w))->unit_hz;
            return hz ? hz : UAM_LINK_UNIT_HZ;
        }
    return UAM_LINK_UNIT_HZ;
}

/* A backend the host feeds as the machines run (a terminal, a pty, a socket, a host
 * network interface): what the threaded runner does not take (REDESIGN 22.9). Scripted
 * input (string:, script:, file:,in=) has no descriptor. */
static bool backend_reads_host(uam_backend *be, int fd)
{
    const uam_backend_ops *ops = (const uam_backend_ops *)(const void *)be->brick.type;
    if (be->world && uam_world_find(be->world, "/replayer") && !uam_backend_live(be))
        return false;   /* --replay: the log's input, not the host's (record.h) */
    return fd >= 0 || (ops->brick.flags & UAM_BRICK_NONDETERMINISTIC);
}

/* --threads: what the world would take into its run that the threaded runner does not
 * (host input), refused naming the option; then the threaded runner placed before
 * sealing, K its threads and --threads-group its group_below. false after saying why. */
static bool threads_place(world_opts *o, uam_world *w)
{
    for (unsigned k = 0; k < o->nm; k++) {
        uam_chardev *cd = o->wm[k].console;
        if (cd && backend_reads_host(&cd->backend, uam_chardev_fd(cd))) {
            const char *spec = "";
            for (unsigned i = 0; i < o->n_cons; i++)
                if (o->cons[i].cd == cd)
                    spec = o->cons[i].spec;
            char other[UAM_NAME_MAX + 300];
            snprintf(other, sizeof(other), "--console %s/%.256s", o->wm[k].name, spec);
            threads_refused(other, "a console that reads the host feeds its machine as the "
                            "machines run, which several host threads do not take (scripted "
                            "consoles do: string:, script:, file:OUT,in=FILE)");
            return false;
        }
    }
    for (size_t i = 0; i < o->cfg->n_netdevs; i++) {
        uam_netdev *nd = o->cfg->netdevs[i].nd;
        if (nd && backend_reads_host(&nd->backend, uam_netdev_fd(nd))) {
            char other[UAM_NAME_MAX * 2 + 16];
            snprintf(other, sizeof(other), "--nic %s", o->cfg->netdevs[i].name);
            threads_refused(other, "a network port that reads the host feeds its machine as "
                            "the machines run, which several host threads do not take");
            return false;
        }
    }
    uam_threaded_runner_config tc = { .threads = o->threads_k };
    if (o->group_given) {
        tc.group_below = ps_to_units(o->group_ps, world_unit_unsealed(w));
        if (!tc.group_below)
            tc.group_below = 1;
    }
    if (!uam_world_add_threaded_runner(w, "runner", &tc)) {
        fprintf(stderr, "uam-run: --threads: the threaded runner could not be placed (logged "
                "above)\n");
        return false;
    }
    return true;
}

/* --threads, once the world is sealed: a line when its workers are more than the host's
 * processors left idle by the load it has (an oversubscribed host runs a world on threads
 * many times slower than the turn runner, REDESIGN 22.9 and 22.11). Once, before the run; a host
 * with room says nothing. */
static void threads_warn(uam_world *w)
{
    const unsigned workers = uam_world_workers(w);
    const long procs = sysconf(_SC_NPROCESSORS_ONLN);
    double load = 0;
    if (workers < 2 || procs <= 0 || getloadavg(&load, 1) != 1)
        return;
    const double idle = (double)procs - load;
    if ((double)workers <= idle)
        return;
    fprintf(stderr, "uam-run: --threads: warning: %u threads where the host has %ld processors "
            "and a load of %.1f: threads that wait for a processor run a world many times "
            "slower (--threads=K fewer, or without --threads)\n", workers, procs, load);
}

/* --threads with --save-snapshot or --state-digest and no world-time bound, once the world is
 * sealed: a line before the run that such a run, ended by a machine's stop, may leave other
 * machines past the stop (they run side by side) and then gives neither (REDESIGN 22.6,
 * 22.17); a time budget (--max-time) or the turn runner gives them. Only where a machine can
 * be ahead: two workers or more (one worker, or one thread group, runs the turn runner's
 * code). With --max-time nothing here: the end of the run says it if the stop comes first. */
static void threads_warn_snapshot(const world_opts *o, uam_world *w)
{
    if (o->max_time_ps || (!o->save_snap && !o->state_digest) || uam_world_workers(w) < 2)
        return;
    const bool both = o->save_snap && o->state_digest;
    fprintf(stderr, "uam-run: --threads: warning: a run ended by a machine's stop gives %s when "
            "other machines have already run past that stop (on threads machines run side by "
            "side); to take %s at a time budget, bound the run with --max-time short of the "
            "stop, or run without --threads (docs/threads.md, \"Snapshots and digests on "
            "threads\")\n",
            both ? "no world snapshot (--save-snapshot) and no state digest (--state-digest)"
                 : o->save_snap ? "no world snapshot (--save-snapshot)"
                                : "no state digest (--state-digest)",
            both ? "them" : "it");
}

/* --record and --replay at the end of a run: the recording ended (its closing record), or
 * how the replay went (exit 133 when it diverged or a digest differs); rc otherwise. */
static int record_report(uam_recorder *recorder, uam_replayer *replayer, const char *record_path,
                         const char *replay_path, uam_world *w, int rc)
{
    if (recorder) {
        const uint64_t n_entries = uam_recorder_entries(recorder);
        const char *log = uam_recorder_log(recorder);
        if (uam_recorder_end(recorder) == UAM_OK) {
            if (uam_world_nmachines(w) == 1)
                fprintf(stderr, "uam-run: recorded %llu entries to %s, closed at time %llu\n",
                        (unsigned long long)n_entries, log,
                        (unsigned long long)uam_clock_now(uam_machine_clock(
                            uam_world_machine(w, 0))));
            else
                fprintf(stderr, "uam-run: recorded %llu entries to %s, closed at world time "
                        "%llu\n", (unsigned long long)n_entries, log,
                        (unsigned long long)uam_world_time(w));
            if (strcmp(log, record_path))
                fprintf(stderr, "uam-run: (a restore while recording ended %s and began the "
                        "log after it; the last is %s)\n", record_path, log);
        } else
            rc = 2;
    }
    if (replayer) {
        uam_replay_result res;
        uam_replayer_result(replayer, &res);
        if (res.agree)
            fprintf(stderr, "uam-run: replay of %s: %llu entries entered, the log's end %s "
                    "reached, every machine's state digest agrees%s\n", replay_path,
                    (unsigned long long)res.entered,
                    uam_world_nmachines(w) == 1 ? "time" : "on every machine",
                    res.media_compared ? ", and every media digest" : "");
        else if (res.ahead && !res.diverged)
            fprintf(stderr, "uam-run: replay of %s: %llu of %llu entries entered; %s\n",
                    replay_path, (unsigned long long)res.entered,
                    (unsigned long long)res.entries, res.why);
        else if (!res.diverged && !res.reached_end && strstr(res.why, "short of")
                 && (rc == 124 || rc == 127 || rc == 129 || rc == 130 || rc == 131))
            /* a stop of the replay's own came first: a time bound (--max-time, -n,
             * --max-ticks, 124), a hook or debug stop (--break, an --on stop, gdb, the
             * monitor: 127), a guard (129), a signal (130), an unmapped access stopping
             * (131): a part of the replay, its exit status kept (a --save-snapshot there
             * replays on). A stop by the guest (its status, a deadlock, a livelock) short of
             * the log's end is the run leaving the recording's: 133, below. */
            fprintf(stderr, "uam-run: replay of %s: %llu of %llu entries entered, stopped short "
                    "of the log's end (%s): no digests compared\n", replay_path,
                    (unsigned long long)res.entered, (unsigned long long)res.entries, res.why);
        else {
            fprintf(stderr, "uam-run: replay of %s %s: %s\n", replay_path,
                    res.diverged ? "diverged" : "disagrees", res.why);
            rc = 133;
        }
    }
    return rc;
}

/* -d: every hart of m as its ISA dumps it, each headed `cpu N: icount=N` (with ` cycles=N`
 * for a hart on a clock of its own, ` waiting`) on a machine of several harts; a world's
 * machine writes it behind its name (out, its error stream). */
static void dump_harts(uam_machine *m, FILE *out)
{
    for (unsigned i = 0, n = uam_machine_ncpus(m); i < n; i++) {
        uam_hart *h = uam_machine_hart(m, i);
        if (n > 1 && uam_hart_clock(h) != uam_machine_clock(m))   /* its own time too */
            fprintf(out, "cpu %u: icount=%llu cycles=%llu%s\n", i,
                    (unsigned long long)uam_hart_icount(h), (unsigned long long)uam_hart_cycles(h),
                    uam_hart_waiting(h) ? " waiting" : "");
        else if (n > 1)
            fprintf(out, "cpu %u: icount=%llu%s\n", i, (unsigned long long)uam_hart_icount(h),
                    uam_hart_waiting(h) ? " waiting" : "");
        uam_cpu_fp_fold(uam_hart_cpu(h));
        uam_hart_isa(h)->dump_state(uam_hart_cpu(h), out);
    }
}

static int run_world(world_opts *o, uam_world *w, uam_host *host)
{
    const char *board = o->board_name;
    char list[512];
    machine_list(w, list, sizeof(list));
    if (o->n_uncarried || o->console_plain || o->have_image) {
        const char *what = o->n_uncarried ? o->uncarried[0]
                         : o->console_plain ? "console SPEC" : NULL;
        if (what)
            fprintf(stderr, "uam-run: --%s: not on a board of several machines (board '%s': "
                    "%s)%s\n", what, board, list,
                    !strcmp(what, "console SPEC") ? "; --console MACHINE/SPEC"
                    : !strcmp(what, "max-insns") || !strcmp(what, "max-ticks") ? "; --max-time TIME"
                    : "");
        else
            fprintf(stderr, "uam-run: an IMAGE operand: board '%s' has several machines (%s); "
                    "--image MACHINE=PATH\n", board, list);
        return 2;
    }
    if (!check_machines(w, board))
        return 2;
    const unsigned nm = uam_world_nmachines(w);
    o->nm = nm;
    o->wm = calloc(nm, sizeof(*o->wm));
    o->hits = calloc(o->log_pcs->n ? o->log_pcs->n : 1, sizeof(*o->hits));
    if (!o->wm || !o->hits) {
        fprintf(stderr, "uam-run: out of memory\n");
        return 2;
    }
    uam_status st;
    for (unsigned k = 0; k < nm; k++) {
        wmach *x = &o->wm[k];
        x->m = uam_world_machine(w, k);
        x->name = uam_machine_name(x->m);
        char prefix[UAM_NAME_MAX + 4];
        snprintf(prefix, sizeof(prefix), "%s: ", x->name);
        x->log = prefix_open(o->trace_fp ? o->trace_fp : stderr, prefix);
        x->err = prefix_open(stderr, prefix);
        x->rt = calloc(1, sizeof(*x->rt));
        if (!x->log || !x->err || !x->rt) {
            fprintf(stderr, "uam-run: out of memory\n");
            return 2;
        }
        for (unsigned i = 0; i < MAX_LIST && i < o->n_cons; i++)
            if (!strcmp(o->cons[i].m.name, x->name))
                x->console = o->cons[i].cd;
        uam_machine *m = x->m;
        /* --mmio-rule, --caches, --quantum: before sealing, each in its machine */
        uam_space *spaces[UAM_MAX_MMIO_RULES];
        uam_mmio_rule rules[UAM_MAX_MMIO_RULES];
        size_t n = 0;
        for (size_t i = 0; i < o->n_mmio_rules; i++) {
            uam_name_where wh;
            if (strcmp(o->mmio_mach[i].name, x->name))
                continue;
            if (!where_of(m, "mmio-rule", &o->mmio_sel[i], &wh))
                return 2;
            spaces[n] = wh.space == uam_machine_space(m) ? NULL : wh.space;
            rules[n++] = o->mmio_rules[i];
        }
        if (n && (st = uam_board_add_mmio_rules(m, spaces, rules, n, NULL)) != UAM_OK) {
            fprintf(stderr, "uam-run: --mmio-rule: %s\n", uam_status_str(st));
            return 2;
        }
        uam_hart_caches caches = UAM_CACHES_FLUSHED;
        for (unsigned i = 0; i < o->n_caches; i++)
            if (for_machine(&o->caches[i].m, x->name))
                caches = o->caches[i].caches;
        for (unsigned i = 0; caches != UAM_CACHES_FLUSHED && i < uam_machine_nharts(m); i++)
            if ((st = uam_hart_set_caches(uam_machine_hart(m, i), caches)) != UAM_OK) {
                fprintf(stderr, "uam-run: --caches: %s\n", uam_status_str(st));
                return 2;
            }
        for (unsigned i = 0; i < o->n_quant; i++)
            if (for_machine(&o->quant[i].m, x->name) && o->quant[i].quantum)
                uam_machine_set_quantum(m, o->quant[i].quantum);
    }
    /* --record, --replay: placed before sealing (record.h); a replayed console or port is
     * no host input to --threads. */
    uam_recorder *recorder = NULL;
    uam_replayer *replayer = o->replayer;
    if (o->record_path && !(recorder = uam_world_add_recorder(w, "recorder", o->record_path))) {
        fprintf(stderr, "uam-run: --record %s: cannot place the recorder\n", o->record_path);
        return 2;
    }
    if (replayer && o->replay_media)
        uam_replayer_compare_media(replayer, true);
    if (o->threads && !threads_place(o, w))
        return 2;
    if ((st = uam_world_seal(w)) != UAM_OK) {
        fprintf(stderr, "uam-run: board '%s': sealing its world failed: %s\n", board,
                uam_status_str(st));
        return 2;
    }
    if (o->threads) {
        threads_warn(w);
        threads_warn_snapshot(o, w);
    }
    if (o->input) {
        const uam_brick *by = uam_backend_taker(&o->input->backend);
        uam_chardev *cd = o->cfg->console;
        for (unsigned k = 0; by && k < nm; k++)
            if (o->wm[k].m == by->machine && o->wm[k].console)
                cd = o->wm[k].console;
        if (!input_taken(o->input, o->input_path, board, cd))
            return 2;
    }
    for (size_t i = 0; i < o->cfg->n_netdevs; i++)
        if (!o->cfg->netdevs[i].nd->receive)
            fprintf(stderr, "uam-run: board '%s' has no network port '%s'; --nic %s=... is unused\n",
                    board, o->cfg->netdevs[i].name, o->cfg->netdevs[i].name);
    for (unsigned k = 0; o->show_map && k < nm; k++) {
        wmach *x = &o->wm[k];
        if (!for_machine(o->map_mach, x->name))
            continue;
        if (o->map_sel->space[0]) {
            uam_name_where wh;
            if (!where_of(x->m, "map", o->map_sel, &wh))
                return 2;
            fprintf(stderr, "bus map of '%s', machine %s, space %s:\n", board, x->name,
                    uam_brick_name(uam_space_brick(wh.space)));
            uam_space_dump_map(wh.space, stderr);
        } else {
            fprintf(stderr, "bus map of '%s', machine %s:\n", board, x->name);
            uam_machine_dump_map(x->m, stderr);
        }
    }
    if (!resolve_syms(o->syms, NULL, o->cfg))
        return 2;
    /* (before a snapshot is loaded: a script's place in it reads its waits) */
    for (unsigned k = 0; k < nm; k++) {
        const char *image = uam_board_config_image(o->cfg, o->wm[k].name);
        if (image)
            uam_machine_set_wait_symbols(o->wm[k].m, rule_symbol, (void *)image);
    }
    /* The --on rules, each machine's set before a snapshot is loaded (it may hold counts). */
    for (unsigned k = 0; k < nm; k++) {
        wmach *x = &o->wm[k];
        const char *image = uam_board_config_image(o->cfg, x->name);
        char rerr[768];
        for (unsigned i = 0; i < o->n_rule_args; i++) {
            const rule_arg *ra = &o->rule_args[i];
            if (strcmp(ra->m.name, x->name))
                continue;
            if (!x->rules) {
                if (!(x->rules = uam_rules_create(x->m, "run", NULL))) {
                    fprintf(stderr, "uam-run: out of memory\n");
                    return 2;
                }
                uam_rules_arm_later(x->rules);
                if (image)
                    uam_rules_set_symbols(x->rules, rule_symbol, (void *)image);
            }
            if (ra->file ? uam_rules_add_file(x->rules, ra->text, rerr, sizeof(rerr)) != UAM_OK
                         : uam_rules_add(x->rules, ra->text, rerr, sizeof(rerr)) < 0) {
                fprintf(stderr, ra->file ? "uam-run: --on-file: %s: %s\n"
                                         : "uam-run: bad --on '%s': %s\n",
                        ra->file ? x->name : ra->text, rerr);
                return 2;
            }
        }
    }
    if (!o->load_snap && !plugs_place(w, o->plug_args, o->n_plug_args, PLUG_FRESH, NULL, NULL))
        return 2;
    if (o->load_snap) {
        uam_world_snapshot *ws;
        if ((st = uam_world_snapshot_load(o->load_snap, &ws)) == UAM_OK) {
            bool placed = plugs_place(w, o->plug_args, o->n_plug_args, PLUG_BEFORE, ws, NULL);
            if (placed && (st = uam_world_snapshot_restore(w, ws)) == UAM_OK)
                placed = plugs_place(w, o->plug_args, o->n_plug_args, PLUG_AFTER, ws, NULL);
            uam_world_snapshot_forget(w, ws);
            uam_world_snapshot_free(ws);
            if (!placed)
                return 2;
        }
        if (st != UAM_OK) {
            fprintf(stderr, "uam-run: cannot resume the world from snapshot %s: %s\n",
                    o->load_snap, uam_status_str(st));
            return 2;
        }
        fprintf(stderr, "uam-run: resumed the world from %s at world time %llu\n", o->load_snap,
                (unsigned long long)uam_world_time(w));
    }
    unsigned hit = 0;
    for (unsigned k = 0; k < nm; k++) {
        wmach *x = &o->wm[k];
        uam_machine *m = x->m;
        for (unsigned i = 0; i < uam_machine_ncpus(m); i++)
            uam_hart_set_trace_out(uam_machine_hart(m, i), x->log);
        uam_machine_set_guard_log(m, x->log);
        if (x->rules)
            uam_rules_set_log(x->rules, x->log);
        for (unsigned i = 0; i < o->n_hist; i++) {
            const mach_history *h = &o->hist[i];
            uam_name_where at;
            if (strcmp(h->m.name, x->name))
                continue;
            if (!where_of(m, "history", &h->sel, &at))
                return 2;
            if (!uam_history_create(m, "history", hart_target(&at), h->n)) {
                fprintf(stderr, "uam-run: cannot keep --history %u\n", (unsigned)h->n);
                return 2;
            }
            x->history = true;
            break;   /* one per machine */
        }
        /* -t: the flags of every -t naming the machine, the selectors of the last */
        unsigned exec = 0;
        const uam_name_sel *sel = NULL;
        rtrace *rt = x->rt;
        for (unsigned i = 0; i < o->n_traces; i++)
            if (!strcmp(o->traces[i].m.name, x->name)) {
                exec |= o->traces[i].exec;
                rt->flags |= o->traces[i].rt;
                sel = &o->traces[i].sel;
            }
        rt->mmio_lo = o->mmio_lo;
        rt->mmio_hi = o->mmio_hi;
        if (rt->mmio_hi && !(rt->flags & (RT_MMIO | RT_MMIO_SUM)))
            rt->flags |= RT_MMIO;
        uint64_t after = o->trace_after;
        if (o->trace_after_rel)
            after += uam_hart_icount(uam_machine_default_hart(m));
        uam_name_where trace_at = { 0 };
        static const uam_name_sel none;
        if (!where_of(m, "trace", sel ? sel : &none, &trace_at))
            return 2;
        rt->only_space = sel && sel->space[0] ? trace_at.space : NULL;
        uam_instrument *et = exec ? uam_trace_create(m, "trace", hart_target(&trace_at), exec) : NULL;
        if (et)
            uam_trace_set_range(et, o->trace_lo, o->trace_hi, after);
        rt->after = (o->trace_after || o->trace_after_rel) ? after : 0;
        if ((exec && !et) || !rtrace_place(rt, m, x->console, x->log)) {
            fprintf(stderr, "uam-run: cannot place the --trace (logged above)\n");
            return 2;
        }
        if ((rt->flags & RT_LINK) && uam_machine_link_node(m))
            uam_link_node_set_tap(uam_machine_link_node(m), rtrace_link, rt);
        uam_machine_set_verify(m, o->verify);
        uam_machine_set_optimize(m, o->optimize);
        uam_machine_set_chain(m, o->chain);
        if (o->use_jit && !uam_machine_set_jit(m, true) && k == 0)
            fprintf(stderr, "uam-run: the JIT is unavailable on this host; using the interpreter\n");
        uam_machine_set_max_block(m, o->block_insns);
        if (o->stats && uam_machine_count_helpers(m, true) != UAM_OK) {
            fprintf(stderr, "uam-run: out of memory\n");
            return 2;
        }
        uam_machine_set_max_stall(m, o->max_stall);
        /* --log-pc and --break of this machine */
        for (unsigned i = 0; i < o->log_pcs->n; i++) {
            uam_name_where wh;
            if (strcmp(o->log_pcs->mach[i], x->name))
                continue;
            log_pc_ctx *l = &o->hits[hit++];
            l->mach = x->name;
            if (!where_hart(m, "log-pc", o->log_pcs->hart[i], &wh)
                || (o->log_pc_regs_text[i]
                    && !log_pc_regs(l, m, wh.hart, o->log_pc_regs_text[i], o->log_pcs->pc[i])))
                return 2;
            if (!add_pc_hook(m, &wh, o->log_pcs->pc[i], log_pc_hook, l)) {
                fprintf(stderr, "uam-run: cannot install the --log-pc hooks\n");
                return 2;
            }
        }
        for (unsigned i = 0; i < o->break_pcs->n; i++) {
            uam_name_where wh;
            if (strcmp(o->break_pcs->mach[i], x->name))
                continue;
            if (!where_hart(m, "break", o->break_pcs->hart[i], &wh))
                return 2;
            if (!add_pc_hook(m, &wh, o->break_pcs->pc[i], break_hook, (void *)x->name)) {
                fprintf(stderr, "uam-run: cannot install the --break hooks\n");
                return 2;
            }
        }
        if (x->rules) {
            char rerr[512];
            if (uam_rules_arm(x->rules, rerr, sizeof(rerr)) != UAM_OK) {
                fprintf(stderr, "uam-run: --on: %s: %s\n", x->name, rerr);
                return 2;
            }
        }
        /* --guard and --watch: a set per space, as on a board of one */
        uam_space *gspace[MAX_LIST];
        uam_instrument *gset[MAX_LIST];
        unsigned ng = 0;
        for (unsigned i = 0; i < o->n_guards; i++) {
            char gerr[256];
            uam_name_where wh;
            if (strcmp(o->guard_mach[i].name, x->name))
                continue;
            if (!where_of(m, o->guard_dflt[i] == UAM_GUARD_LOG ? "watch" : "guard", &o->guard_sel[i],
                          &wh))
                return 2;
            unsigned g = 0;
            while (g < ng && gspace[g] != wh.space)
                g++;
            if (g == ng) {
                const bool first = wh.space == uam_machine_space(m);
                char gname[UAM_NAME_MAX + 8];
                snprintf(gname, sizeof(gname), "guards%s%s", first ? "" : "-",
                         first ? "" : uam_brick_name(uam_space_brick(wh.space)));
                gspace[g] = wh.space;
                gset[g] = uam_guard_set_create(m, gname, first ? NULL : uam_space_brick(wh.space));
                ng++;
                if (!gset[g]) {
                    fprintf(stderr, "uam-run: cannot place the guard set of --guard and --watch\n");
                    return 2;
                }
            }
            if (uam_guard_add_text(gset[g], o->guard_texts[i], o->guard_dflt[i], gerr,
                                   sizeof(gerr)) < 0) {
                fprintf(stderr, "uam-run: cannot arm '%s': %s\n", o->guard_texts[i], gerr);
                return 2;
            }
        }
    }
    uam_name_where mem_where[MAX_LIST];
    for (unsigned i = 0; i < o->n_mem_dumps; i++)
        if (!where_of(machine_named(w, o->mem_mach[i].name), "dump-mem", &o->mem_sel[i],
                      &mem_where[i]))
            return 2;

    /* The host: each machine's console and network ports, virtual pacing (exact time). Host
     * input (stdio, pty, a socket, a host interface) reaches its machine from that machine's
     * own run or between turns, and the world waits for it only when every machine waits
     * (REDESIGN 21.6): never inside another machine's turn. The process has one stdin: one
     * machine's console on it. */
    for (unsigned k = 0, on_stdio = 0; k < nm; k++) {
        const char *spec = NULL;
        for (unsigned i = 0; i < o->n_cons; i++)
            if (!strcmp(o->cons[i].m.name, o->wm[k].name))
                spec = o->cons[i].spec;
        if (spec && !strncmp(spec, "stdio", 5) && on_stdio++) {
            fprintf(stderr, "uam-run: --console %s/%s: another machine's console is on stdio "
                    "already (the process has one stdin)\n", o->wm[k].name, spec);
            return 2;
        }
    }
    for (unsigned k = 0; k < nm; k++)
        if (o->wm[k].console)
            uam_host_add_chardev(host, o->wm[k].console);
    if (o->input && input_is_tool(o->input_path))   /* (a script needs no host loop) */
        uam_host_add_input(host, o->input);
    uam_host_set_pacing(host, UAM_PACE_VIRTUAL, 0, 0);
    /* On threads no host loop: what it polls (host input) is refused above, and what is
     * left (scripted input, output) needs none. */
    if (!o->threads && uam_host_attach(host, w) != UAM_OK)
        return 2;
    for (unsigned k = 0; k < nm; k++)
        if (o->wm[k].console)
            uam_chardev_set_quit_handler(o->wm[k].console, on_console_quit, o->wm[k].m);
    if (!input_fits(o->input, o->input_path))
        return 2;
    /* --record: every live stream a device took, each machine's scripted console named.
     * --replay: the log's input from here; the run bounded where the recording's was. */
    const uam_record_start rec_start = o->load_snap ? UAM_RECORD_RESTORED : UAM_RECORD_POWER_ON;
    if (recorder) {
        for (unsigned k = 0; k < nm; k++)
            for (unsigned i = 0; o->wm[k].console && i < o->n_cons; i++)
                if (!strcmp(o->cons[i].m.name, o->wm[k].name))
                    uam_recorder_script_spec(recorder, &o->wm[k].console->backend,
                                             o->cons[i].spec);
        if (o->input && !input_is_tool(o->input_path))
            uam_recorder_script_spec(recorder, &o->input->backend, o->input_path);
        uam_recorder_watch_all(recorder);
        if (uam_recorder_begin(recorder, rec_start) != UAM_OK) {
            fprintf(stderr, "uam-run: --record %s: cannot begin the recording\n",
                    o->record_path);
            return 2;
        }
    }
    if (replayer) {
        char rwhy[600];
        if (uam_replayer_begin(replayer, rec_start, rwhy, sizeof(rwhy)) != UAM_OK) {
            fprintf(stderr, "uam-run: --replay %s: refused: %s\n", o->replay_path, rwhy);
            return 2;
        }
    }

    g_world = w;
    struct sigaction sa, old_int, old_term;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, &old_int);
    sigaction(SIGTERM, &sa, &old_term);
    for (unsigned k = 0; k < nm; k++)
        if (o->wm[k].console)
            uam_chardev_hold(o->wm[k].console, false);   /* set up: input may flow */
    uam_input_hold(o->input, false);                      /* the script begins */

    uam_world_set_end(w, UAM_WORLD_END_FIRST);
    /* The tools (REDESIGN 21.6): one monitor over the world, or a gdb stub per machine on
     * its own port (--gdb MACHINE/PORT; a machine of harts of several kinds takes a stub per
     * kind, on PORT, PORT+1...), all-stop. */
    enum { MAX_STUBS = 16 };
    uam_gdb *stubs[MAX_STUBS] = { 0 };
    unsigned n_stubs = 0;
    uam_monitor *mon = NULL;
    const bool tool_asked = o->n_gdb || o->n_monitor || o->monitor_wait || o->monitor_hold;
    int tool_rc = 0;
    if (tool_asked && o->max_time_ps) {
        fprintf(stderr, "uam-run: --max-time does not combine with --%s on a board of several "
                "machines (the monitor's run-for runs for a time)\n", o->n_gdb ? "gdb" : "monitor");
        tool_rc = 2;
    }
    for (unsigned i = 0; !tool_rc && i < o->n_gdb; i++) {
        const char *spec = o->gdb_specs[i], *sl = strchr(spec, '/');
        uam_machine *gm = NULL;
        for (unsigned k = 0; sl && k < nm; k++)
            if (strlen(o->wm[k].name) == (size_t)(sl - spec)
                && !strncmp(o->wm[k].name, spec, (size_t)(sl - spec)))
                gm = o->wm[k].m;
        char *end = NULL;
        const unsigned long base = sl ? strtoul(sl + 1, &end, 10) : 0;
        if (!gm || !end || *end || !base || base > 65535) {
            fprintf(stderr, "uam-run: --gdb %s: MACHINE/PORT on a board of several machines "
                    "(board '%s': %s)\n", spec, board, list);
            tool_rc = 2;
            break;
        }
        for (unsigned j = 0; j < n_stubs; j++)
            if (uam_gdb_machine(stubs[j]) == gm) {
                fprintf(stderr, "uam-run: --gdb %s: machine %.*s has a stub already\n", spec,
                        (int)(sl - spec), spec);
                tool_rc = 2;
            }
        uam_hart *kinds[MAX_STUBS];
        unsigned nk = 0;
        for (unsigned c = 0; c < uam_machine_ncpus(gm); c++) {
            uam_hart *hh = uam_machine_hart(gm, c);
            unsigned k = 0;
            while (k < nk && (uam_hart_isa(kinds[k]) != uam_hart_isa(hh)
                              || uam_hart_big_endian(kinds[k]) != uam_hart_big_endian(hh)))
                k++;
            if (k == nk && nk < MAX_STUBS)
                kinds[nk++] = hh;
        }
        for (unsigned k = 0; !tool_rc && k < nk; k++) {
            char p[16];
            snprintf(p, sizeof(p), "%lu", base + k);
            if (n_stubs == MAX_STUBS
                || !(stubs[n_stubs] = uam_gdb_create(gm, nk == 1 ? NULL : kinds[k]))
                || uam_gdb_open(stubs[n_stubs++], p) != UAM_OK) {
                fprintf(stderr, "uam-run: cannot start the gdb server on %s\n", p);
                tool_rc = 2;
            }
        }
    }
    if (!tool_rc && !o->n_gdb && tool_asked) {
        mon = uam_monitor_create_world(w, host, &(uam_monitor_config){ .wait = o->monitor_wait,
                                                                        .hold = o->monitor_hold });
        if (!mon) {
            fprintf(stderr, "uam-run: cannot create the monitor\n");
            tool_rc = 2;
        } else {
            signal(SIGPIPE, SIG_IGN);   /* a client that goes away must not take the run */
            for (unsigned k = 0; k < nm; k++)
                if (o->wm[k].console)
                    uam_monitor_add_chardev(uam_monitor_machine_monitor(mon, k), "console",
                                            o->wm[k].console);
            for (size_t i = 0; !tool_rc && i < o->n_monitor; i++) {
                char err[200];
                if (uam_monitor_listen(mon, o->monitor_specs[i], err, sizeof(err)) != UAM_OK) {
                    fprintf(stderr, "uam-run: --monitor %s\n", err);
                    tool_rc = 2;
                }
            }
            if (!tool_rc && !o->n_monitor) {
                fprintf(stderr, "uam-run: --monitor-wait and --monitor-hold need a way in: "
                        "--monitor SPEC\n");
                tool_rc = 2;
            }
        }
    }
    if (tool_rc) {
        uam_monitor_destroy(mon);
        for (unsigned j = 0; j < n_stubs; j++)
            uam_gdb_destroy(stubs[j]);
        g_world = NULL;
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGTERM, &old_term, NULL);
        return tool_rc;
    }
    uint64_t until = UAM_LINK_NEVER;
    if (o->max_time_ps) {
        const uint64_t t = ps_to_units(o->max_time_ps, world_unit_hz(w));
        const uint64_t now = uam_world_time(w);
        until = t < UAM_LINK_NEVER - now ? now + t : UAM_LINK_NEVER;
    }
    if (replayer && uam_replayer_until(replayer) < until)
        until = uam_replayer_until(replayer);   /* where the recording's run ended */
    struct timespec t0, t1;
    uint64_t icount0[MAX_LIST] = { 0 };
    for (unsigned k = 0; k < nm && k < MAX_LIST; k++)
        icount0[k] = uam_machine_icount(o->wm[k].m);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    bool ended = true;
    if (n_stubs)
        uam_gdb_serve_world(w, host, stubs, n_stubs);
    else if (mon)
        uam_monitor_serve(mon, 0);
    else
        ended = uam_world_run(w, until);
    uam_monitor_destroy(mon);
    for (unsigned j = 0; j < n_stubs; j++)
        uam_gdb_destroy(stubs[j]);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    fflush(stdout);
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    g_world = NULL;
    /* A recording SIGINT or SIGTERM stopped where host timing left each machine: read no
     * more input and run on to a time bound just past the machine furthest on, where its
     * replay ends in the same state (record.h, uam_recorder_stop_input). */
    int64_t sig_status = 0;
    bool signalled = false;
    if (recorder && uam_world_stopped(w, &sig_status) && sig_status == 130
        && uam_recorder_stop_input(recorder) == UAM_OK) {
        uint64_t far = 0;
        for (unsigned k = 0; k < nm; k++)
            if (uam_machine_world_time(o->wm[k].m) > far)
                far = uam_machine_world_time(o->wm[k].m);
        signalled = true;
        uam_world_run(w, far + 1);
    }

    /* Why it ended, and the exit status: the first machine that stopped, as a board of one's;
     * the time bound 124; stopped from outside (SIGINT) 130; nothing left to run 125. */
    const int by = uam_world_ended_by(w);
    int64_t wstatus = 0;
    int rc;
    if (by >= 0)
        rc = stop_rc(uam_world_reason(w, (unsigned)by),
                     uam_machine_stop_status(uam_world_machine(w, (unsigned)by)));
    else if (!ended)
        rc = 124;
    else if (uam_world_stopped(w, &wstatus))
        rc = wstatus == 0 ? 0 : wstatus == 130 ? 130 : wstatus > 0 && wstatus < 124 ? (int)wstatus : 1;
    else
        rc = 125;
    if (signalled)
        rc = 130;   /* the run went on to the bound the recording closes at (above) */

    for (unsigned k = 0; k < nm; k++) {
        wmach *x = &o->wm[k];
        const uam_stop_reason why = uam_world_reason(w, k);
        if (why == UAM_STOP_GUARD && uam_machine_guard_last_hit(x->m)) {
            char line[320];
            uam_guard_hit_format(uam_machine_guard_last_hit(x->m), line, sizeof(line));
            fprintf(stderr, "uam-run: %s: %s\n", x->name, line);
        }
        uam_rule_stop rstop;
        if (why == UAM_STOP_HOOK && x->rules && uam_rules_last_stop(x->rules, &rstop))
            fprintf(stderr, "uam-run: %s: rule %s stopped the run at 0x%llx (icount %llu)\n",
                    x->name, rstop.name, (unsigned long long)rstop.pc,
                    (unsigned long long)rstop.icount);
        uam_rule_info ri;
        for (size_t i = 0; x->rules && uam_rules_get(x->rules, i, &ri); i++)
            if (ri.failed)
                fprintf(stderr, "uam-run: %s: rule %s: %llu of its conditions and actions could "
                        "not be carried out (-v names the first)\n", x->name, ri.name,
                        (unsigned long long)ri.failed);
    }
    /* On threads, a run ended by a machine's stop leaves the machines ahead of it where host
     * timing left them (REDESIGN 22.6, decision 5): marked in their closing lines, their -d
     * and --dump-mem left out, no state digest and no snapshot (a machine behind holds what
     * they sent it), each said in a line with the remedy (docs/threads.md). */
    bool ahead[MAX_LIST] = { false };
    char ahead_list[512] = "";
    unsigned n_ahead = 0;
    for (unsigned k = 0, at = 0; o->threads && k < nm && k < MAX_LIST; k++)
        if ((ahead[k] = uam_world_ahead(w, k)) && at < sizeof(ahead_list)) {
            at += (unsigned)snprintf(ahead_list + at, sizeof(ahead_list) - at, "%s%s",
                                     n_ahead ? ", " : "", o->wm[k].name);
            n_ahead++;
        }
    const char *ahead_mark = " (ahead of the stop: where host timing left it)";
    /* The closing lines: every other machine where it stands, then the one that ended the
     * run (last, as a board of one's closing line), each with its world time. */
    for (unsigned j = 0; j <= nm; j++) {
        const unsigned k = j < nm ? j : (unsigned)by;
        if ((j < nm && (int)k == by) || (j == nm && by < 0))
            continue;
        wmach *x = &o->wm[k];
        const uam_stop_reason why = uam_world_reason(w, k);
        char tag[UAM_NAME_MAX + 4];
        if (why == UAM_STOP_NONE)
            fprintf(stderr, "uam-run: %s: %s at pc=0x%llx after %llu instructions, world time "
                    "%llu%s\n", x->name, uam_hart_waiting(uam_machine_default_hart(x->m)) ? "waiting" : "running",
                    (unsigned long long)uam_hart_pc(uam_machine_default_hart(x->m)),
                    (unsigned long long)uam_machine_icount(x->m),
                    (unsigned long long)uam_machine_world_time(x->m),
                    k < MAX_LIST && ahead[k] ? ahead_mark : "");
        else
            fprintf(stderr, "uam-run: %s: %s (status %lld) at pc=0x%llx after %llu instructions, "
                    "world time %llu%s%s\n", x->name, uam_stop_reason_str(why),
                    (long long)uam_machine_stop_status(x->m),
                    (unsigned long long)stop_pc(x->m, why, tag, sizeof(tag)),
                    (unsigned long long)uam_machine_icount(x->m),
                    (unsigned long long)uam_machine_world_time(x->m), tag,
                    k < MAX_LIST && ahead[k] ? ahead_mark : "");
    }
    if (by < 0)
        fprintf(stderr, "uam-run: world: %s at world time %llu\n",
                !ended ? "time limit (--max-time)" : rc == 125 ? "no machine can go on (deadlock)"
                                                    : "stopped",
                (unsigned long long)(!ended ? until : uam_world_time(w)));
    for (unsigned k = 0; k < nm; k++) {
        wmach *x = &o->wm[k];
        if (x->history)
            print_history(x->m, x->log);
        rtrace_finish(x->rt);
    }
    if (o->stats) {
        const double secs = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
        uint64_t total = 0;
        for (unsigned k = 0; k < nm; k++) {
            wmach *x = &o->wm[k];
            uam_exec_stats s;
            uam_machine_get_stats(x->m, &s);
            const uint64_t ran = uam_machine_icount(x->m) - (k < MAX_LIST ? icount0[k] : 0);
            total += ran;
            fprintf(stderr, "stats: %s: blocks translated=%llu executed=%llu exceptions=%llu "
                    "interrupts=%llu resets=%llu idle ticks=%llu virtual time=%llu "
                    "instructions=%llu\n", x->name,
                    (unsigned long long)s.blocks_translated, (unsigned long long)s.blocks_executed,
                    (unsigned long long)s.exceptions, (unsigned long long)s.interrupts,
                    (unsigned long long)s.resets, (unsigned long long)s.idle_ticks,
                    (unsigned long long)uam_clock_now(uam_machine_clock(x->m)),
                    (unsigned long long)ran);
        }
        fprintf(stderr, "stats: time=%.3fs instructions=%llu MIPS=%.1f world time=%llu\n", secs,
                (unsigned long long)total, secs > 0 ? (double)total / secs / 1e6 : 0.0,
                (unsigned long long)uam_world_time(w));
        if (o->threads)
            threads_stats(w);
    }
    for (unsigned k = 0; o->dump && k < nm; k++) {
        wmach *x = &o->wm[k];
        fflush(stderr);
        if (k < MAX_LIST && ahead[k]) {
            fprintf(stderr, "uam-run: %s: no -d: it stands ahead of the stop that ended the run, "
                    "where host timing left it (--threads; docs/threads.md)\n", x->name);
            continue;
        }
        dump_harts(x->m, x->err);
    }
    for (unsigned i = 0; i < o->n_mem_dumps; i++) {
        unsigned k = 0;
        while (k < nm && strcmp(o->wm[k].name, o->mem_mach[i].name))
            k++;
        if (k < nm && k < MAX_LIST && ahead[k]) {
            fprintf(stderr, "uam-run: %s: no --dump-mem: it stands ahead of the stop that ended "
                    "the run, where host timing left it (--threads; docs/threads.md)\n",
                    o->wm[k].name);
            continue;
        }
        fprintf(stderr, "uam-run: %s: --dump-mem\n", o->mem_mach[i].name);
        if (!dump_memory(&mem_where[i], &o->mem_dumps[i]) && rc == 0)
            rc = 2;
    }
    /* The machine whose stop ended the run, and what to do instead: a bound short of the stop
     * ends the run at that time budget (exact on threads), the turn runner at the stop. */
    const char *stopper = by >= 0 ? o->wm[by].name : "a machine";
    char past[640] = "";
    if (n_ahead)
        snprintf(past, sizeof(past), "the run ended at %s's stop, and %s %s ahead of it (on "
                 "threads machines run side by side: %s had already run past the stop)",
                 stopper, ahead_list, n_ahead == 1 ? "stands" : "stand",
                 n_ahead == 1 ? "it" : "they");
    if (o->state_digest && n_ahead) {
        fprintf(stderr, "uam-run: no state digest: %s; rerun with --max-time short of the stop "
                "for a digest at that time budget, or without --threads for one at the stop "
                "(docs/threads.md)\n", past);
    } else if (o->state_digest) {
        uam_world_snapshot *ws = NULL;
        if (uam_world_snapshot_take(w, &ws) == UAM_OK) {
            for (unsigned k = 0; k < nm; k++)
                fprintf(stderr, "uam-run: %s: state digest %016llx\n", o->wm[k].name,
                        (unsigned long long)uam_snapshot_digest(uam_world_snapshot_machine(ws, k)));
            fprintf(stderr, "uam-run: state digest %016llx\n",
                    (unsigned long long)uam_world_snapshot_digest(ws));
            uam_world_snapshot_free(ws);
        } else {
            fprintf(stderr, "uam-run: no state digest: the world cannot be snapshotted\n");
            if (rc == 0)
                rc = 2;
        }
    }
    if (o->save_snap) {
        bool internal = false;
        for (unsigned k = 0; k < nm; k++)
            internal |= uam_world_reason(w, k) == UAM_STOP_ERROR
                        || uam_world_reason(w, k) == UAM_STOP_FAULT_LOOP;
        if (internal)
            fprintf(stderr, "uam-run: not saving a snapshot after an internal error\n");
        else if (n_ahead) {
            fprintf(stderr, "uam-run: not saving a world snapshot to %s: %s; rerun with "
                    "--max-time short of the stop for a snapshot at that time budget, or "
                    "without --threads for one at the stop (docs/threads.md)\n", o->save_snap,
                    past);
            if (rc == 0)
                rc = 2;
        }
        else if ((st = uam_world_save_snapshot(w, o->save_snap)) == UAM_OK)
            fprintf(stderr, "uam-run: world snapshot saved to %s\n", o->save_snap);
        else {
            fprintf(stderr, "uam-run: saving a world snapshot to %s failed: %s\n", o->save_snap,
                    uam_status_str(st));
            if (rc == 0)
                rc = 2;
        }
    }
    if (recorder || replayer)
        rc = record_report(recorder, replayer, o->record_path, o->replay_path, w, rc);
    return rc;
}

static int run_main(int argc, char **argv, const ext_set *es)
{
    enum { OPT_RAW_BASE = 256, OPT_RAM, OPT_UNKNOWN, OPT_UART_IN, OPT_NO_VERIFY, OPT_NO_OPT, OPT_JIT, OPT_NO_CHAIN, OPT_BLOCK_INSNS,
           OPT_IMAGE, OPT_CONSOLE, OPT_REALTIME, OPT_TRACE_RANGE, OPT_TRACE_AFTER, OPT_LOG_PC,
           OPT_BREAK, OPT_GUARD, OPT_WATCH, OPT_GDB, OPT_MAP, OPT_NIC, OPT_LINK, OPT_LINK_NAME, OPT_LINK_TICK_HZ, OPT_LINK_STOP_AT, OPT_VIRTUAL_TIME, OPT_MAX_TICKS, OPT_MAX_STALL, OPT_QUANTUM,
           OPT_LOAD_SNAP, OPT_SAVE_SNAP, OPT_SNAP_AT, OPT_STATE_DIGEST, OPT_MMIO_RULE, OPT_MMIO_INPUT,
           OPT_COV_BLOCKS, OPT_COV_OUT, OPT_COV_MAP_SIZE,
           OPT_FUZZ_BEGIN, OPT_FUZZ_END, OPT_FUZZ_INPUT, OPT_FUZZ_CRASH_PC, OPT_FUZZ_CRASH_EXC,
           OPT_FUZZ_ITER_INSNS, OPT_FUZZ_REPLAY, OPT_FUZZ_CRASH_IRQ, OPT_ENTRY, OPT_FUZZ_BEGIN_SKIP,
           OPT_FUZZ_SNAPSHOT, OPT_FUZZ_UNINIT, OPT_FUZZ_UNINIT_EXCLUDE,
           OPT_DUMP_MEM, OPT_PERF_MAP, OPT_JIT_OPMAP, OPT_JIT_CODE, OPT_TRACE_MMIO_RANGE,
           OPT_LOG_STAMP, OPT_TRACE_FILE, OPT_HISTORY, OPT_GUARD_RETURNS, OPT_RETURN_OK,
           OPT_BACKTRACE, OPT_ON, OPT_ON_FILE, OPT_PLUG, OPT_MEDIUM, OPT_MONITOR, OPT_MONITOR_WAIT, OPT_MONITOR_HOLD,
           OPT_MONITOR_SCRIPT, OPT_MONITOR_LOG, OPT_CACHES, OPT_MAX_TIME, OPT_THREADS, OPT_THREADS_GROUP,
           OPT_RECORD, OPT_REPLAY, OPT_REPLAY_MEDIA, OPT_AUDIO, OPT_VIDEO, OPT_GFX, OPT_INPUT,
           OPT_EXT_BASE = 1000 };
    static const struct option opts[] = {
        { "board", required_argument, NULL, 'b' },
        { "raw-base", required_argument, NULL, OPT_RAW_BASE },
        { "entry", required_argument, NULL, OPT_ENTRY },
        { "image", required_argument, NULL, OPT_IMAGE },
        { "option", required_argument, NULL, 'o' },
        { "max-insns", required_argument, NULL, 'n' },
        { "max-ticks", required_argument, NULL, OPT_MAX_TICKS },
        { "max-time", required_argument, NULL, OPT_MAX_TIME },
        { "threads", optional_argument, NULL, OPT_THREADS },
        { "threads-group", required_argument, NULL, OPT_THREADS_GROUP },
        { "record", required_argument, NULL, OPT_RECORD },
        { "replay", required_argument, NULL, OPT_REPLAY },
        { "replay-media", no_argument, NULL, OPT_REPLAY_MEDIA },
        { "audio", required_argument, NULL, OPT_AUDIO },
        { "video", required_argument, NULL, OPT_VIDEO },
        { "gfx", required_argument, NULL, OPT_GFX },
        { "input", required_argument, NULL, OPT_INPUT },
        { "max-stall", required_argument, NULL, OPT_MAX_STALL },
        { "quantum", required_argument, NULL, OPT_QUANTUM },
        { "ram", required_argument, NULL, OPT_RAM },
        { "unknown-mmio", required_argument, NULL, OPT_UNKNOWN },
        { "mmio-rule", required_argument, NULL, OPT_MMIO_RULE },
        { "mmio-input", required_argument, NULL, OPT_MMIO_INPUT },
        { "console", required_argument, NULL, OPT_CONSOLE },
        { "uart-input", required_argument, NULL, OPT_UART_IN },
        { "realtime", optional_argument, NULL, OPT_REALTIME },
        { "nic", required_argument, NULL, OPT_NIC },
        { "link", required_argument, NULL, OPT_LINK },
        { "link-name", required_argument, NULL, OPT_LINK_NAME },
        { "link-tick-hz", required_argument, NULL, OPT_LINK_TICK_HZ },
        { "link-stop-at", required_argument, NULL, OPT_LINK_STOP_AT },
        { "virtual-time", no_argument, NULL, OPT_VIRTUAL_TIME },
        { "block-insns", required_argument, NULL, OPT_BLOCK_INSNS },
        { "trace", required_argument, NULL, 't' },
        { "trace-range", required_argument, NULL, OPT_TRACE_RANGE },
        { "trace-after", required_argument, NULL, OPT_TRACE_AFTER },
        { "trace-mmio-range", required_argument, NULL, OPT_TRACE_MMIO_RANGE },
        { "log-stamp", no_argument, NULL, OPT_LOG_STAMP },
        { "trace-file", required_argument, NULL, OPT_TRACE_FILE },
        { "history", required_argument, NULL, OPT_HISTORY },
        { "guard-returns", optional_argument, NULL, OPT_GUARD_RETURNS },
        { "return-ok", required_argument, NULL, OPT_RETURN_OK },
        { "backtrace", optional_argument, NULL, OPT_BACKTRACE },
        { "log-pc", required_argument, NULL, OPT_LOG_PC },
        { "break", required_argument, NULL, OPT_BREAK },
        { "on", required_argument, NULL, OPT_ON },
        { "on-file", required_argument, NULL, OPT_ON_FILE },
        { "plug", required_argument, NULL, OPT_PLUG },
        { "medium", required_argument, NULL, OPT_MEDIUM },
        { "guard", required_argument, NULL, OPT_GUARD },
        { "watch", required_argument, NULL, OPT_WATCH },
        { "gdb", required_argument, NULL, OPT_GDB },
        { "monitor", required_argument, NULL, OPT_MONITOR },
        { "monitor-wait", no_argument, NULL, OPT_MONITOR_WAIT },
        { "monitor-hold", no_argument, NULL, OPT_MONITOR_HOLD },
        { "monitor-script", required_argument, NULL, OPT_MONITOR_SCRIPT },
        { "monitor-log", required_argument, NULL, OPT_MONITOR_LOG },
        { "load-snapshot", required_argument, NULL, OPT_LOAD_SNAP },
        { "save-snapshot", required_argument, NULL, OPT_SAVE_SNAP },
        { "snapshot-at", required_argument, NULL, OPT_SNAP_AT },
        { "state-digest", no_argument, NULL, OPT_STATE_DIGEST },
        { "map", optional_argument, NULL, OPT_MAP },
        { "dump-mem", required_argument, NULL, OPT_DUMP_MEM },
        { "no-verify", no_argument, NULL, OPT_NO_VERIFY },
        { "no-opt", no_argument, NULL, OPT_NO_OPT },
        { "jit", no_argument, NULL, OPT_JIT },
        { "no-chain", no_argument, NULL, OPT_NO_CHAIN },
        { "perf-map", no_argument, NULL, OPT_PERF_MAP },
        { "jit-opmap", required_argument, NULL, OPT_JIT_OPMAP },
        { "jit-code", required_argument, NULL, OPT_JIT_CODE },
        { "caches", required_argument, NULL, OPT_CACHES },
        { "cov-blocks", no_argument, NULL, OPT_COV_BLOCKS },
        { "cov-out", required_argument, NULL, OPT_COV_OUT },
        { "cov-map-size", required_argument, NULL, OPT_COV_MAP_SIZE },
        { "fuzz-begin", required_argument, NULL, OPT_FUZZ_BEGIN },
        { "fuzz-end", required_argument, NULL, OPT_FUZZ_END },
        { "fuzz-input", required_argument, NULL, OPT_FUZZ_INPUT },
        { "fuzz-crash-pc", required_argument, NULL, OPT_FUZZ_CRASH_PC },
        { "fuzz-crash-exc", required_argument, NULL, OPT_FUZZ_CRASH_EXC },
        { "fuzz-crash-irq", required_argument, NULL, OPT_FUZZ_CRASH_IRQ },
        { "fuzz-iter-insns", required_argument, NULL, OPT_FUZZ_ITER_INSNS },
        { "fuzz-replay", required_argument, NULL, OPT_FUZZ_REPLAY },
        { "fuzz-snapshot", required_argument, NULL, OPT_FUZZ_SNAPSHOT },
        { "fuzz-uninit", optional_argument, NULL, OPT_FUZZ_UNINIT },
        { "fuzz-uninit-exclude", required_argument, NULL, OPT_FUZZ_UNINIT_EXCLUDE },
        { "fuzz-begin-skip", required_argument, NULL, OPT_FUZZ_BEGIN_SKIP },
        { "stats", no_argument, NULL, 's' },
        { "dump-state", no_argument, NULL, 'd' },
        { "verbose", no_argument, NULL, 'v' },
        { "help", no_argument, NULL, 'h' },
        { 0 },
    };

    const char *board_name = "rv32-ref", *console_spec = "stdio", *gdb_port = NULL;
    /* A board of several machines: what this run gives each (run_world), and the options
     * it does not carry to several machines (the first of each, refused there). */
    static world_opts wo;
    memset(&wo, 0, sizeof(wo));
    free_machs();   /* a run that returned early (a bad option) left its list */
    mach_trace *m_traces = wo.traces;
    mach_history *m_hist = wo.hist;
    mach_quantum *m_quant = wo.quant;
    mach_console *m_cons = wo.cons;
    opt_mach *guard_mach = wo.guard_mach, *mem_mach = wo.mem_mach, *mmio_mach = wo.mmio_mach;
    opt_mach map_mach = { { 0 }, false };
    bool console_plain = false;   /* a --console with no machine part was given */
    const char *monitor_specs[4], *monitor_script = NULL, *monitor_log = NULL;
    FILE *monitor_log_fp = NULL;
    size_t n_monitor = 0;
    bool monitor_wait = false, monitor_hold = false;
    const char *load_snap = NULL, *save_snap = NULL, *mmio_input_path = NULL;
    const char *record_path = NULL, *replay_path = NULL;   /* --record, --replay (record.h) */
    bool replay_media = false;                              /* --replay-media */
    const char *audio_spec = NULL;   /* --audio SINK (audio.h) */
    uam_audio *audio = NULL;
    const char *video_spec = NULL;   /* --video SINK (video.h) */
    uam_video *video = NULL;
    const char *gfx_spec = NULL;     /* --gfx SINK (gfx_sink.h) */
    uam_gfx_sink *gfx = NULL;
    const char *input_path = NULL;   /* --input FILE (input.h) */
    uam_input *input = NULL;
    uam_recorder *recorder = NULL;
    uam_replayer *replayer = NULL;
    static uam_mmio_rule mmio_rules[UAM_MAX_MMIO_RULES];
    static uam_name_sel mmio_sel[UAM_MAX_MMIO_RULES];   /* each one's space= */
    size_t n_mmio_rules = 0;
    bool mmio_input_rule = false;
    uint8_t *mmio_input_data = NULL;
    size_t mmio_input_len = 0;
    uam_mmio_input *mmio_input = NULL;
    uint64_t snap_at_pc = 0;
    /* pc options naming a symbol, resolved after loading; held by a static as the kept
     * copies are, so that a run that returns early (a bad option) leaves it reachable, freed
     * by the next run */
    static sym_refs syms;
    free(syms.r);
    syms = (sym_refs){ 0 };
    bool have_snap_at = false;
    char *uart_input_spec = NULL;
    uint64_t raw_base = 0, entry = 0, max_insns = 0, trace_lo = 0, trace_hi = 0, trace_after = 0;
    uint64_t max_ticks = 0, max_stall = UAM_DEFAULT_MAX_STALL;
    uint32_t quantum = 0;
    uint64_t realtime_tps = 0;
    log_pc_ctx *log_hits = NULL;
    pc_list log_pcs = { 0 }, break_pcs = { 0 };
    char **log_pc_regs_text = NULL;   /* per --log-pc: its ",REG..." (NULL: none) */
    rule_arg *rule_args = NULL;       /* --on and --on-file, in the order given */
    unsigned n_rule_args = 0, cap_rule_args = 0;
    plug_arg *plug_args = NULL;       /* --plug and --medium, in the order given */
    unsigned n_plug_args = 0;
    uam_instrument *rules = NULL;   /* the --on rule set "run", the machine's */
    const char *trace_file = NULL;
    FILE *trace_fp = NULL;
    mon_run mrun = { 0 };   /* the runner's monitor commands (trace, mmio-rule) */
    uint32_t history = 0;
    bool guard_returns = false, backtrace = false;
    uam_guard_action returns_action = UAM_GUARD_STOP;
    uint64_t return_ok[MAX_LIST];
    unsigned n_return_ok = 0;
    bool unknown_stop = false;
    stop_unmapped *su = NULL;
    const char *guard_texts[MAX_LIST];
    uam_guard_action guard_dflt[MAX_LIST];
    uam_name_sel guard_sel[MAX_LIST];   /* each --guard's and --watch's space= */
    unsigned n_guards = 0;
    mem_dump mem_dumps[MAX_LIST];
    uam_name_sel mem_sel[MAX_LIST];     /* each --dump-mem's hart= and space= */
    uam_name_where mem_where[MAX_LIST];
    unsigned n_mem_dumps = 0;
    /* the selectors of --snapshot-at, --history, --trace, --backtrace, --guard-returns,
     * --map */
    uam_name_sel snap_at_sel = { 0 }, history_sel = { 0 }, trace_sel = { 0 }, bt_sel = { 0 },
                 returns_sel = { 0 }, map_sel = { 0 };
    bool trace_after_rel = false;
    bool state_digest = false;
    uam_hart_caches caches = UAM_CACHES_FLUSHED;
    bool have_raw_base = false, have_entry = false, stats = false, dump = false, verify = true, optimize = true, use_jit = false, chain = true, realtime = false;
    bool show_map = false, virtual_time = false, cov_blocks = false;
    const char *cov_out = NULL;
    uint64_t cov_map_size = 1u << 16;
    uint8_t *cov_map = NULL;
    uam_cov_state cov_state = { 0 };
    uam_fuzz_config fz = { .crash_exc = UAM_FUZZ_EXC_DEFAULT };
    uint64_t fuzz_crash_pcs[MAX_LIST], fuzz_end_pcs[MAX_LIST], fuzz_more_begins[MAX_LIST];
    size_t n_fuzz_end = 0, n_more_begins = 0;
    bool have_begin = false, fuzz_opts = false;
    const char *fuzz_input = NULL, *fuzz_replay = NULL, *fuzz_snapshot = NULL;
    /* hart= of the boundary options (all the same) and of the crash pcs (likewise) */
    uam_name_sel fuzz_bound_sel = { { 0 }, { 0 } }, fuzz_crash_sel = { { 0 }, { 0 } };
    bool fuzz_uninit = false;
    uint32_t fuzz_uninit_pattern = UAM_UNINIT_DEFAULT_PATTERN;
    struct { uint64_t lo, len; } uninit_excl[MAX_LIST];
    unsigned n_uninit_excl = 0;
    unsigned trace = 0, block_insns = 0;
    static rtrace rt;   /* large (tables); static, one run per process */
    memset(&rt, 0, sizeof(rt));
    uam_board_option options[MAX_LIST];
    bool opt_read[MAX_LIST] = { false };
    uam_board_image images[MAX_LIST];
    uam_board_netdev nics[MAX_LIST];
    const char *nic_specs[MAX_LIST];
    uam_board_link links[MAX_LIST];
    const char *link_specs[MAX_LIST];
    uam_link_node *link_nodes[MAX_LIST] = { NULL };
    char link_hubs[MAX_LIST][160];
    unsigned n_link_nodes = 0;
    const char *link_name = NULL;
    uint64_t link_tick_hz = 0, link_stop_ps = 0, link_stop_tick = 0;
    bool have_link_stop = false;
    uam_board_config cfg = { .unknown_mmio = UAM_UNKNOWN_FAULT, .options = options, .images = images,
                             .netdevs = nics, .option_read = opt_read,
                             .links = links };

    /* The option table: ours, then each extension's. */
    enum { MAX_EXT_OPTS = 64 };
    struct option all[UAM_ARRAY_LEN(opts) + MAX_EXT_OPTS];
    size_t n_all = UAM_ARRAY_LEN(opts) - 1, n_ext_opts = 0;
    size_t ext_of[MAX_EXT_OPTS], opt_of[MAX_EXT_OPTS];
    memcpy(all, opts, sizeof(opts[0]) * n_all);
    for (size_t e = 0; e < es->n; e++) {
        for (size_t i = 0; i < es->ext[e]->n_opts; i++) {
            if (n_ext_opts == MAX_EXT_OPTS) {
                fprintf(stderr, "uam-run: too many extension options\n");
                return 2;
            }
            const uam_runner_opt *o = &es->ext[e]->opts[i];
            all[n_all++] = (struct option){ o->name, o->has_arg ? required_argument : no_argument,
                                            NULL, OPT_EXT_BASE + (int)n_ext_opts };
            ext_of[n_ext_opts] = e;
            opt_of[n_ext_opts++] = i;
        }
    }
    all[n_all] = (struct option){ 0 };
    bool cov_map_size_given = false;

    /* What a board of several machines does not take (yet): refused there (run_world). */
    static const int uncarried_opts[] = {
        'n', OPT_MAX_TICKS, OPT_RAW_BASE, OPT_ENTRY, OPT_RAM, OPT_UNKNOWN, OPT_MMIO_INPUT,
        OPT_UART_IN, OPT_LINK, OPT_LINK_NAME, OPT_LINK_TICK_HZ, OPT_LINK_STOP_AT, OPT_REALTIME,
        OPT_SNAP_AT, OPT_GUARD_RETURNS, OPT_RETURN_OK, OPT_BACKTRACE, OPT_MONITOR_SCRIPT,
        OPT_MONITOR_LOG, OPT_COV_BLOCKS,
        OPT_COV_OUT, OPT_COV_MAP_SIZE, OPT_FUZZ_BEGIN, OPT_FUZZ_END, OPT_FUZZ_INPUT,
        OPT_FUZZ_CRASH_PC, OPT_FUZZ_CRASH_EXC, OPT_FUZZ_CRASH_IRQ, OPT_FUZZ_ITER_INSNS,
        OPT_FUZZ_REPLAY, OPT_FUZZ_SNAPSHOT, OPT_FUZZ_UNINIT, OPT_FUZZ_UNINIT_EXCLUDE,
        OPT_FUZZ_BEGIN_SKIP,
    };
    /* Of those, what a fuzz run of a board of several machines takes: the fuzz harness's
     * options, which act on the machine under test (REDESIGN 21.8). */
    static const int fuzz_world_opts[] = {
        'n', OPT_MMIO_INPUT, OPT_GUARD_RETURNS, OPT_RETURN_OK, OPT_BACKTRACE, OPT_COV_BLOCKS,
        OPT_COV_OUT, OPT_COV_MAP_SIZE, OPT_FUZZ_BEGIN, OPT_FUZZ_END, OPT_FUZZ_INPUT,
        OPT_FUZZ_CRASH_PC, OPT_FUZZ_CRASH_EXC, OPT_FUZZ_CRASH_IRQ, OPT_FUZZ_ITER_INSNS,
        OPT_FUZZ_REPLAY, OPT_FUZZ_SNAPSHOT, OPT_FUZZ_UNINIT, OPT_FUZZ_UNINIT_EXCLUDE,
        OPT_FUZZ_BEGIN_SKIP,
    };

    optind = 1;
    int c;
    while ((c = getopt_long(argc, argv, "b:n:t:o:sdvh", all, NULL)) != -1) {
        bool unc = c >= OPT_EXT_BASE;
        for (size_t i = 0; !unc && i < UAM_ARRAY_LEN(uncarried_opts); i++)
            unc = c == uncarried_opts[i];
        if (unc && wo.n_uncarried < MAX_LIST) {
            const char *nm = c == 'n' ? "max-insns" : "?";
            for (size_t i = 0; c != 'n' && i < n_all; i++)
                if (all[i].val == c)
                    nm = all[i].name;
            wo.uncarried[wo.n_uncarried++] = nm;
            bool carried = c >= OPT_EXT_BASE;
            for (size_t i = 0; !carried && i < UAM_ARRAY_LEN(fuzz_world_opts); i++)
                carried = c == fuzz_world_opts[i];
            if (!carried)
                wo.unc_fuzz[wo.n_unc_fuzz++] = nm;
        }
        if (c >= OPT_EXT_BASE && (size_t)(c - OPT_EXT_BASE) < n_ext_opts) {
            size_t k = (size_t)(c - OPT_EXT_BASE), e = ext_of[k];
            char err[256] = "";
            if (!es->ext[e]->option(es->st[e], opt_of[k], optarg, err, sizeof(err))) {
                fprintf(stderr, "uam-run: --%s: %s\n", es->ext[e]->opts[opt_of[k]].name, err);
                return 2;
            }
            continue;
        }
        switch (c) {
        case 'b': board_name = optarg; break;
        case 'n': max_insns = strtoull(optarg, NULL, 0); break;
        case 't': {
            uam_name_sel sel;
            opt_mach om;
            const char *list = take_sel_m("trace", optarg, UAM_SEL_HART | UAM_SEL_SPACE, &sel, &om);
            if (!list || !parse_trace(list, &trace, &rt.flags))
                return 2;
            if (wo.n_traces < MAX_LIST) {
                mach_trace *mt = &m_traces[wo.n_traces++];
                *mt = (mach_trace){ .sel = sel, .m = om };
                parse_trace(list, &mt->exec, &mt->rt);
            }
            if (sel.hart[0])
                strcpy(trace_sel.hart, sel.hart);
            if (sel.space[0])
                strcpy(trace_sel.space, sel.space);
            break;
        }
        case OPT_TRACE_MMIO_RANGE: {
            char *end;
            rt.mmio_lo = strtoull(optarg, &end, 0);
            rt.mmio_hi = *end == ':' ? strtoull(end + 1, NULL, 0) : 0;
            if (rt.mmio_hi <= rt.mmio_lo) {
                fprintf(stderr, "uam-run: --trace-mmio-range wants LO:HI with LO < HI\n");
                return 2;
            }
            break;
        }
        case OPT_LOG_STAMP: uam_log_set_stamp(true); break;
        case 's': stats = true; break;
        case 'd': dump = true; break;
        case 'v':
            if (uam_log_get_threshold() < UAM_LOG_DEBUG)
                uam_log_set_threshold(uam_log_get_threshold() + 1);
            break;
        case 'h': usage(stdout); return 0;
        case 'o':
            if (cfg.n_options == MAX_LIST
                || !split_kv(optarg, &options[cfg.n_options].key, &options[cfg.n_options].value)) {
                fprintf(stderr, "uam-run: bad option '%s' (expected KEY=VALUE)\n", optarg);
                return 2;
            }
            cfg.n_options++;
            break;
        case OPT_IMAGE:
            if (cfg.n_images == MAX_LIST
                || !split_kv(optarg, &images[cfg.n_images].name, &images[cfg.n_images].path)) {
                fprintf(stderr, "uam-run: bad --image '%s' (expected NAME=PATH)\n", optarg);
                return 2;
            }
            cfg.n_images++;
            break;
        case OPT_NIC: {
            const char *spec;
            if (cfg.n_netdevs == MAX_LIST || !split_kv(optarg, &nics[cfg.n_netdevs].name, &spec)) {
                fprintf(stderr, "uam-run: bad --nic '%s' (expected PORT=SPEC)\n", optarg);
                return 2;
            }
            for (size_t i = 0; i < cfg.n_netdevs; i++) {
                if (!strcmp(nics[i].name, nics[cfg.n_netdevs].name)) {
                    fprintf(stderr, "uam-run: port '%s' given twice\n", nics[i].name);
                    return 2;
                }
            }
            nic_specs[cfg.n_netdevs] = spec;
            nics[cfg.n_netdevs++].nd = NULL;
            break;
        }
        case OPT_LINK: {
            const char *spec;
            if (cfg.n_links == MAX_LIST || !split_kv(optarg, &links[cfg.n_links].name, &spec)
                || strlen(links[cfg.n_links].name) >= UAM_LINK_NAME_MAX) {
                fprintf(stderr, "uam-run: bad --link '%s' (expected PORT=HUB[,bus=BUS]"
                        "[,latency=TIME], PORT up to %u characters)\n", optarg, UAM_LINK_NAME_MAX - 1);
                return 2;
            }
            for (size_t i = 0; i < cfg.n_links; i++) {
                if (!strcmp(links[i].name, links[cfg.n_links].name)) {
                    fprintf(stderr, "uam-run: link port '%s' given twice\n", links[i].name);
                    return 2;
                }
            }
            link_specs[cfg.n_links] = spec;
            links[cfg.n_links++].port = NULL;
            break;
        }
        case OPT_LINK_NAME:
            if (!*optarg || strlen(optarg) >= UAM_LINK_NAME_MAX) {
                fprintf(stderr, "uam-run: --link-name: 1 to %u characters\n", UAM_LINK_NAME_MAX - 1);
                return 2;
            }
            link_name = optarg;
            break;
        case OPT_LINK_TICK_HZ: link_tick_hz = parse_size(optarg); break;
        case OPT_LINK_STOP_AT:
            if (!uam_link_parse_time(optarg, &link_stop_ps)) {
                fprintf(stderr, "uam-run: bad --link-stop-at '%s' (a number with ps, ns, us, ms "
                        "or s)\n", optarg);
                return 2;
            }
            have_link_stop = true;
            break;
        case OPT_VIRTUAL_TIME: virtual_time = true; break;
        case OPT_MAX_TICKS: max_ticks = strtoull(optarg, NULL, 0); break;
        case OPT_MAX_TIME:
            if (!uam_link_parse_time(optarg, &wo.max_time_ps) || !wo.max_time_ps) {
                fprintf(stderr, "uam-run: bad --max-time '%s' (a number with ps, ns, us, ms or s)\n",
                        optarg);
                return 2;
            }
            break;
        case OPT_THREADS: {
            char *end = NULL;
            const unsigned long k = optarg ? strtoul(optarg, &end, 10) : 0;
            if (optarg && (!*optarg || *end || k == 0 || k > 1000000)) {
                fprintf(stderr, "uam-run: bad --threads=%s (a count of host threads from 1; "
                        "--threads alone: the default)\n", optarg);
                return 2;
            }
            wo.threads = true;
            wo.threads_k = (unsigned)k;
            break;
        }
        case OPT_THREADS_GROUP:
            if (!uam_link_parse_time(optarg, &wo.group_ps) || !wo.group_ps) {
                fprintf(stderr, "uam-run: bad --threads-group '%s' (a number with ps, ns, us, ms "
                        "or s)\n", optarg);
                return 2;
            }
            wo.group_given = true;
            break;
        case OPT_MAX_STALL: max_stall = strtoull(optarg, NULL, 0); break;
        case OPT_QUANTUM: {
            opt_mach om;
            char *a = take_sel_m("quantum", optarg, 0, NULL, &om);
            if (!a)
                return 2;
            quantum = (uint32_t)strtoul(a, NULL, 0);
            if (wo.n_quant < MAX_LIST)
                m_quant[wo.n_quant++] = (mach_quantum){ .quantum = quantum, .m = om };
            break;
        }
        case OPT_RAW_BASE: raw_base = strtoull(optarg, NULL, 0); have_raw_base = true; break;
        case OPT_ENTRY: entry = strtoull(optarg, NULL, 0); have_entry = true; break;
        case OPT_RAM: cfg.ram_size = parse_size(optarg); break;
        case OPT_CONSOLE: {
            /* MACHINE/SPEC: the console of that machine of a board of several */
            const size_t ml = strspn(optarg, "abcdefghijklmnopqrstuvwxyz0123456789_.-");
            if (ml && optarg[ml] == '/' && optarg[ml + 1]) {
                if (wo.n_cons == MAX_LIST || ml >= UAM_NAME_MAX) {
                    fprintf(stderr, "uam-run: bad --console '%s'\n", optarg);
                    return 2;
                }
                mach_console *mc = &m_cons[wo.n_cons++];
                snprintf(mc->m.name, sizeof(mc->m.name), "%.*s", (int)ml, optarg);
                mc->m.item = true;
                mc->spec = optarg + ml + 1;
                if (!note_mach("console", &mc->m))
                    return 2;
            } else {
                console_spec = optarg;
                console_plain = true;
            }
            break;
        }
        case OPT_UART_IN:
            free(uart_input_spec);
            uart_input_spec = malloc(strlen(optarg) + 8);
            if (uart_input_spec)
                sprintf(uart_input_spec, "string:%s", optarg);
            console_spec = uart_input_spec;
            break;
        case OPT_REALTIME:
            realtime = true;
            realtime_tps = optarg ? parse_size(optarg) : 0;
            break;
        case OPT_NO_VERIFY: verify = false; break;
        case OPT_NO_OPT: optimize = false; break;
        case OPT_JIT: use_jit = true; break;
        case OPT_NO_CHAIN: chain = false; break;
        case OPT_CACHES: {
            opt_mach om;
            char *a = take_sel_m("caches", optarg, 0, NULL, &om);
            if (!a)
                return 2;
            if (!strcmp(a, "kept"))
                caches = UAM_CACHES_KEPT;
            else if (!strcmp(a, "flushed"))
                caches = UAM_CACHES_FLUSHED;
            else {
                fprintf(stderr, "uam-run: --caches %s: kept or flushed\n", optarg);
                return 2;
            }
            if (wo.n_caches < MAX_LIST)
                wo.caches[wo.n_caches++] = (mach_caches){ .caches = caches, .m = om };
            break;
        }
        /* read by the JIT when it is created (docs/jit-perf.md) */
        case OPT_PERF_MAP: setenv("UAM_PERF_MAP", "1", 1); break;
        case OPT_JIT_OPMAP: setenv("UAM_JIT_OPMAP", optarg, 1); break;
        case OPT_JIT_CODE: {
            FILE *f = fopen(optarg, "w");   /* every JIT of the run appends to it */
            if (!f) {
                fprintf(stderr, "uam-run: --jit-code %s: %s\n", optarg, strerror(errno));
                return 2;
            }
            fclose(f);
            setenv("UAM_JIT_CODE", optarg, 1);
            break;
        }
        case OPT_BLOCK_INSNS: block_insns = (unsigned)strtoul(optarg, NULL, 0); break;
        case OPT_TRACE_RANGE: {
            char *end;
            trace_lo = strtoull(optarg, &end, 0);
            trace_hi = *end == ':' ? strtoull(end + 1, NULL, 0) : 0;
            break;
        }
        case OPT_TRACE_AFTER:
            trace_after_rel = optarg[0] == '+';
            trace_after = strtoull(optarg + trace_after_rel, NULL, 0);
            break;
        case OPT_BREAK: {
            uam_name_sel sel;
            opt_mach om;
            const char *a = take_sel_m("break", optarg, UAM_SEL_HART, &sel, &om);
            if (!a)
                return 2;
            if (!pc_list_add(&break_pcs, 0, sel.hart, om.name)
                || !pc_arg(&syms, "break", a, &break_pcs.pc[break_pcs.n - 1], &break_pcs,
                           break_pcs.n - 1, om.name)) {
                fprintf(stderr, "uam-run: bad --break '%s' (ADDR or SYMBOL[+OFFSET], "
                        "[,hart=NAME])\n", optarg);
                return 2;
            }
            break;
        }
        case OPT_LOG_PC: {
            uam_name_sel sel;
            opt_mach om;
            char *a = take_sel_m("log-pc", optarg, UAM_SEL_HART, &sel, &om);
            if (!a)
                return 2;
            char *regs = strchr(a, ',');   /* a (take_sel's copy) lives to the end */
            if (regs)
                *regs++ = '\0';
            if ((regs && !*regs) || !pc_list_add(&log_pcs, 0, sel.hart, om.name)
                || !pc_arg(&syms, "log-pc", a, &log_pcs.pc[log_pcs.n - 1], &log_pcs,
                           log_pcs.n - 1, om.name)) {
                fprintf(stderr, "uam-run: bad --log-pc '%s' (ADDR or SYMBOL[+OFFSET], "
                        "[,REG...][,hart=NAME])\n", optarg);
                return 2;
            }
            char **nt = realloc(log_pc_regs_text, sizeof(*nt) * log_pcs.cap);
            if (!nt) {
                fprintf(stderr, "uam-run: out of memory\n");
                return 2;
            }
            log_pc_regs_text = nt;
            log_pc_regs_text[log_pcs.n - 1] = regs;
            break;
        }
        case OPT_ON:
        case OPT_ON_FILE:
            if (n_rule_args == cap_rule_args) {
                const unsigned ncap = cap_rule_args ? 2 * cap_rule_args : 16;
                rule_arg *na = realloc(rule_args, sizeof(*na) * ncap);
                if (!na) {
                    fprintf(stderr, "uam-run: out of memory\n");
                    return 2;
                }
                rule_args = na;
                cap_rule_args = ncap;
            }
        {
            /* machine= (or the machine part of the rule's hart= or space=): the machine
             * whose rule set takes it */
            rule_arg *ra = &rule_args[n_rule_args];
            char *t = keep(optarg);
            if (!t)
                return 2;
            *ra = (rule_arg){ .text = t, .file = c == OPT_ON_FILE };
            if (!strip_machine(t, &ra->m, c == OPT_ON_FILE ? "on-file" : "on", optarg))
                return 2;
            uam_name_sel rsel = { { 0 }, { 0 } };
            for (const char *it = t; !ra->file && it; it = strchr(it, ',') ? strchr(it, ',') + 1 : NULL) {
                while (*it == ' ')
                    it++;
                if (!strncmp(it, "hart=", 5) || !strncmp(it, "space=", 6)) {
                    char *dst = it[0] == 'h' ? rsel.hart : rsel.space;
                    const char *v = strchr(it, '=') + 1;
                    size_t vl = strcspn(v, ", ");
                    snprintf(dst, UAM_NAME_MAX, "%.*s", (int)(vl < UAM_NAME_MAX ? vl : UAM_NAME_MAX - 1), v);
                }
            }
            if (!mach_of(c == OPT_ON_FILE ? "on-file" : "on", optarg, &rsel, &ra->m))
                return 2;
            n_rule_args++;
            break;
        }
        case OPT_PLUG:
        case OPT_MEDIUM: {
            const char *what = c == OPT_MEDIUM ? "medium" : "plug";
            char why[160];
            opt_mach om = { 0 };
            plug_arg pa, *na;
            if (!plug_parse(optarg, c == OPT_MEDIUM, &pa, why, sizeof(why))) {
                fprintf(stderr, "uam-run: bad --%s '%s': %s\n", what, optarg, why);
                return 2;
            }
            snprintf(om.name, sizeof(om.name), "%s", pa.mach);
            om.item = om.name[0] != 0;   /* checked on a board of one machine too */
            if (!note_mach(what, &om))
                return 2;
            if (!(na = realloc(plug_args, sizeof(*na) * (n_plug_args + 1)))) {
                fprintf(stderr, "uam-run: out of memory\n");
                return 2;
            }
            plug_args = na;
            plug_args[n_plug_args++] = pa;
            break;
        }
        case OPT_TRACE_FILE: trace_file = optarg; break;
        case OPT_HISTORY: {
            opt_mach om;
            const char *a = take_sel_m("history", optarg, UAM_SEL_HART, &history_sel, &om);
            if (!a)
                return 2;
            char *end;
            unsigned long n = strtoul(a, &end, 0);
            if (*end || !n || n > 1000000) {
                fprintf(stderr, "uam-run: bad --history '%s' (events to keep, 1..1000000, "
                        "[,hart=NAME])\n", optarg);
                return 2;
            }
            history = (uint32_t)n;
            if (wo.n_hist < MAX_LIST)
                m_hist[wo.n_hist++] = (mach_history){ .n = history, .sel = history_sel, .m = om };
            break;
        }
        case OPT_GUARD_RETURNS: {
            const char *a = take_sel("guard-returns", optarg, UAM_SEL_HART, &returns_sel);
            if (!a)
                return 2;
            guard_returns = true;
            if (strcmp(a, "log") == 0) {
                returns_action = UAM_GUARD_LOG;
            } else if (a[0] && strcmp(a, "stop") != 0) {
                fprintf(stderr, "uam-run: bad --guard-returns=%s (stop or log, [,hart=NAME])\n",
                        optarg);
                return 2;
            }
            break;
        }
        case OPT_BACKTRACE: {
            const char *a = take_sel("backtrace", optarg, UAM_SEL_HART, &bt_sel);
            if (!a)
                return 2;
            if (a[0]) {
                fprintf(stderr, "uam-run: bad --backtrace=%s (hart=NAME)\n", optarg);
                return 2;
            }
            backtrace = true;
            break;
        }
        case OPT_RETURN_OK:
            if (n_return_ok == MAX_LIST
                || !pc_arg(&syms, "return-ok", optarg, &return_ok[n_return_ok], NULL, 0, NULL)) {
                fprintf(stderr, "uam-run: bad --return-ok '%s' (ADDR or SYMBOL[+OFFSET], at most "
                        "64)\n", optarg);
                return 2;
            }
            n_return_ok++;
            break;
        case OPT_GUARD:
        case OPT_WATCH: {
            uam_guard_spec gs;
            char gname[128], gerr[256];
            uam_guard_action a = c == OPT_WATCH ? UAM_GUARD_LOG : UAM_GUARD_STOP;
            const char *opt = c == OPT_WATCH ? "watch" : "guard";
            const char *text = n_guards < MAX_LIST
                             ? take_sel_m(opt, optarg, UAM_SEL_SPACE, &guard_sel[n_guards],
                                          &guard_mach[n_guards]) : NULL;
            if (n_guards < MAX_LIST && !text)
                return 2;
            if (n_guards == MAX_LIST
                || !uam_guard_parse(text, a, &gs, gname, sizeof(gname), gerr, sizeof(gerr))) {
                fprintf(stderr, "uam-run: bad --%s: %s\n", opt,
                        n_guards == MAX_LIST ? "too many (at most 64)" : gerr);
                return 2;
            }
            guard_texts[n_guards] = text;
            guard_dflt[n_guards++] = a;
            break;
        }
        case OPT_GDB:
            gdb_port = optarg;
            if (wo.n_gdb < MAX_LIST)   /* a board of several machines: one per machine */
                wo.gdb_specs[wo.n_gdb++] = optarg;
            break;
        case OPT_MONITOR:
            if (n_monitor == UAM_ARRAY_LEN(monitor_specs)) {
                fprintf(stderr, "uam-run: at most %zu --monitor\n", UAM_ARRAY_LEN(monitor_specs));
                return 2;
            }
            monitor_specs[n_monitor++] = optarg;
            break;
        case OPT_MONITOR_WAIT: monitor_wait = true; break;
        case OPT_MONITOR_HOLD: monitor_hold = true; break;
        case OPT_MONITOR_SCRIPT: monitor_script = optarg; break;
        case OPT_MONITOR_LOG: monitor_log = optarg; break;
        case OPT_LOAD_SNAP: load_snap = optarg; break;
        case OPT_RECORD: record_path = optarg; break;
        case OPT_REPLAY: replay_path = optarg; break;
        case OPT_REPLAY_MEDIA: replay_media = true; break;
        case OPT_AUDIO: audio_spec = optarg; break;
        case OPT_VIDEO: video_spec = optarg; break;
        case OPT_GFX: gfx_spec = optarg; break;
        case OPT_INPUT: input_path = optarg; break;
        case OPT_SAVE_SNAP: save_snap = optarg; break;
        case OPT_STATE_DIGEST: state_digest = true; break;
        case OPT_SNAP_AT: {
            const char *a = take_sel("snapshot-at", optarg, UAM_SEL_HART, &snap_at_sel);
            if (!a)
                return 2;
            if (!pc_arg(&syms, "snapshot-at", a, &snap_at_pc, NULL, 0, NULL)) {
                fprintf(stderr, "uam-run: bad --snapshot-at '%s' (ADDR or SYMBOL[+OFFSET], "
                        "[,hart=NAME])\n", optarg);
                return 2;
            }
            have_snap_at = true;
            break;
        }
        case OPT_MAP: {
            const char *a = take_sel_m("map", optarg, UAM_SEL_SPACE, &map_sel, &map_mach);
            if (!a)
                return 2;
            if (a[0]) {
                fprintf(stderr, "uam-run: bad --map=%s (space=NAME, machine=NAME)\n", optarg);
                return 2;
            }
            show_map = true;
            break;
        }
        case OPT_DUMP_MEM: {
            char *a = n_mem_dumps < MAX_LIST
                    ? take_sel_m("dump-mem", optarg, UAM_SEL_HART | UAM_SEL_SPACE,
                                 &mem_sel[n_mem_dumps], &mem_mach[n_mem_dumps]) : NULL;
            if (n_mem_dumps < MAX_LIST && !a)
                return 2;
            if (n_mem_dumps == MAX_LIST || !parse_mem_dump(a, &mem_dumps[n_mem_dumps])) {
                fprintf(stderr, "uam-run: bad --dump-mem '%s' (at most %d; [p:]ADDR+LEN[=FILE]"
                        "[,hart=NAME][,space=NAME], LEN up to 1G)\n", optarg, MAX_LIST);
                return 2;
            }
            n_mem_dumps++;
            break;
        }
        case OPT_UNKNOWN:
            if (!strcmp(optarg, "fault"))     cfg.unknown_mmio = UAM_UNKNOWN_FAULT;
            else if (!strcmp(optarg, "zero")) cfg.unknown_mmio = UAM_UNKNOWN_ZERO;
            else if (!strcmp(optarg, "echo")) cfg.unknown_mmio = UAM_UNKNOWN_ECHO;
            else if (!strcmp(optarg, "stop")) cfg.unknown_mmio = UAM_UNKNOWN_FAULT;
            else { fprintf(stderr, "uam-run: bad --unknown-mmio '%s'\n", optarg); return 2; }
            unknown_stop = !strcmp(optarg, "stop");
            break;
        case OPT_MMIO_RULE: {
            char err[128];
            if (n_mmio_rules == UAM_MAX_MMIO_RULES) {
                fprintf(stderr, "uam-run: at most %u --mmio-rule options\n", UAM_MAX_MMIO_RULES);
                return 2;
            }
            const char *a = take_sel_m("mmio-rule", optarg, UAM_SEL_SPACE, &mmio_sel[n_mmio_rules],
                                       &mmio_mach[n_mmio_rules]);
            if (!a)
                return 2;
            if (uam_mmio_rule_parse(a, &mmio_rules[n_mmio_rules], err, sizeof(err)) != UAM_OK) {
                fprintf(stderr, "uam-run: bad --mmio-rule '%s': %s\n", optarg, err);
                return 2;
            }
            mmio_input_rule |= mmio_rules[n_mmio_rules].policy == UAM_MMIO_INPUT;
            n_mmio_rules++;
            break;
        }
        case OPT_MMIO_INPUT: mmio_input_path = optarg; break;
        case OPT_COV_BLOCKS: cov_blocks = true; break;
        case OPT_COV_OUT: cov_out = optarg; break;
        case OPT_COV_MAP_SIZE: cov_map_size = parse_size(optarg); cov_map_size_given = true; break;
        case OPT_FUZZ_BEGIN:
            /* Repeatable: the first is begin_pc, the others more begins. */
            if (have_begin && n_more_begins == MAX_LIST) {
                fprintf(stderr, "uam-run: at most %d --fuzz-begin options\n", MAX_LIST + 1);
                return 2;
            }
        {
            const char *a = fuzz_pc_sel("fuzz-begin", optarg, &fuzz_bound_sel);
            if (!a)
                return 2;
            if (!pc_arg(&syms, "fuzz-begin", a,
                        have_begin ? &fuzz_more_begins[n_more_begins++] : &fz.begin_pc, NULL, 0, NULL)) {
                fprintf(stderr, "uam-run: bad --fuzz-begin '%s' (ADDR or SYMBOL[+OFFSET], "
                        "[,hart=NAME])\n", optarg);
                return 2;
            }
            have_begin = true;
            break;
        }
        case OPT_FUZZ_END:
            if (n_fuzz_end == MAX_LIST) {
                fprintf(stderr, "uam-run: at most %d --fuzz-end options\n", MAX_LIST);
                return 2;
            }
        {
            const char *a = fuzz_pc_sel("fuzz-end", optarg, &fuzz_bound_sel);
            if (!a)
                return 2;
            if (!pc_arg(&syms, "fuzz-end", a, &fuzz_end_pcs[n_fuzz_end++], NULL, 0, NULL)) {
                fprintf(stderr, "uam-run: bad --fuzz-end '%s' (ADDR or SYMBOL[+OFFSET], "
                        "[,hart=NAME])\n", optarg);
                return 2;
            }
            fuzz_opts = true;
            break;
        }
        case OPT_FUZZ_INPUT: fuzz_input = optarg; fuzz_opts = true; break;
        case OPT_FUZZ_CRASH_PC:
            if (fz.n_crash_pcs == MAX_LIST) {
                fprintf(stderr, "uam-run: at most %d --fuzz-crash-pc options\n", MAX_LIST);
                return 2;
            }
        {
            const char *a = fuzz_pc_sel("fuzz-crash-pc", optarg, &fuzz_crash_sel);
            if (!a)
                return 2;
            if (!pc_arg(&syms, "fuzz-crash-pc", a, &fuzz_crash_pcs[fz.n_crash_pcs++], NULL, 0, NULL)) {
                fprintf(stderr, "uam-run: bad --fuzz-crash-pc '%s' (ADDR or SYMBOL[+OFFSET], "
                        "[,hart=NAME])\n", optarg);
                return 2;
            }
            fuzz_opts = true;
            break;
        }
        case OPT_FUZZ_CRASH_EXC:
            if (!uam_fuzz_parse_exc_classes(optarg, &fz.crash_exc)) {
                fprintf(stderr, "uam-run: bad --fuzz-crash-exc '%s' (classes: fetch, load, store, "
                        "align, xlate, trap, sysreg, all, default, none)\n", optarg);
                return 2;
            }
            fuzz_opts = true;
            break;
        case OPT_FUZZ_CRASH_IRQ: {
            char *end;
            unsigned long line = strtoul(optarg, &end, 0);
            if (*end || line > 63) {
                fprintf(stderr, "uam-run: bad --fuzz-crash-irq '%s' (an interrupt line, 0..63)\n", optarg);
                return 2;
            }
            fz.crash_irq_lines |= UINT64_C(1) << line;
            fuzz_opts = true;
            break;
        }
        case OPT_FUZZ_ITER_INSNS: fz.iter_insns = strtoull(optarg, NULL, 0); fuzz_opts = true; break;
        case OPT_FUZZ_REPLAY: fuzz_replay = optarg; fuzz_opts = true; break;
        case OPT_FUZZ_SNAPSHOT: fuzz_snapshot = optarg; fuzz_opts = true; break;
        case OPT_FUZZ_UNINIT:
            fuzz_uninit = true;
            fuzz_opts = true;
            if (optarg) {
                char *end;
                errno = 0;
                unsigned long long v = strtoull(optarg, &end, 0);
                if (!*optarg || *end || errno || v > UINT32_MAX) {
                    fprintf(stderr, "uam-run: bad --fuzz-uninit '%s' (a 32-bit pattern)\n", optarg);
                    return 2;
                }
                fuzz_uninit_pattern = (uint32_t)v;
            }
            break;
        case OPT_FUZZ_UNINIT_EXCLUDE: {
            char *end;
            errno = 0;
            const uint64_t lo = strtoull(optarg, &end, 0);
            uint64_t len = 0;
            if (!errno && end != optarg && (*end == '-' || *end == '+') && end[1]) {
                char *e2;
                const uint64_t v = strtoull(end + 1, &e2, 0);
                if (!*e2 && !errno && (*end == '+' ? v : v > lo ? v - lo : 0))
                    len = *end == '+' ? v : v - lo;
            }
            if (!len || n_uninit_excl == MAX_LIST) {
                fprintf(stderr, "uam-run: bad --fuzz-uninit-exclude '%s' (LO-HI or LO+LEN, "
                        "physical addresses; at most %d)\n", optarg, MAX_LIST);
                return 2;
            }
            uninit_excl[n_uninit_excl].lo = lo;
            uninit_excl[n_uninit_excl++].len = len;
            fuzz_opts = true;
            break;
        }
        case OPT_FUZZ_BEGIN_SKIP: {
            char *end;
            unsigned long n = strtoul(optarg, &end, 0);
            if (*end || !*optarg || n > UINT32_MAX) {
                fprintf(stderr, "uam-run: bad --fuzz-begin-skip '%s' (a count)\n", optarg);
                return 2;
            }
            fz.begin_skip = (uint32_t)n;
            fuzz_opts = true;
            break;
        }
        default: usage(stderr); return 2;
        }
    }

    if (!strcmp(board_name, "list")) {
        uam_board_list(stdout);
        return 0;
    }
    /* A range alone asks for the mmio trace; next to mmio-summary it only narrows the
     * summary. */
    if (rt.mmio_hi && !(rt.flags & (RT_MMIO | RT_MMIO_SUM)))
        rt.flags |= RT_MMIO;
    if (optind + 1 < argc) {
        usage(stderr);
        return 2;
    }
    const char *image = optind < argc ? argv[optind] : NULL;
    if (have_snap_at && !save_snap) {
        fprintf(stderr, "uam-run: --snapshot-at needs --save-snapshot FILE\n");
        return 2;
    }
    unsigned provides = 0;
    for (size_t e = 0; e < es->n; e++)
        if (es->ext[e]->provides)
            provides |= es->ext[e]->provides(es->st[e]);
    const bool fuzzing = have_begin || (provides & UAM_RUNNER_EXT_BEGIN);
    if (unknown_stop && fuzzing) {
        fprintf(stderr, "uam-run: --unknown-mmio stop is for bring-up runs; fuzzing takes fault, "
                "zero or echo\n");
        return 2;
    }
    if (trace_file && !(trace_fp = fopen(trace_file, "w"))) {
        fprintf(stderr, "uam-run: cannot write --trace-file %s\n", trace_file);
        return 2;
    }
    if ((have_begin || n_fuzz_end) && (provides & UAM_RUNNER_EXT_BEGIN)) {
        fprintf(stderr, "uam-run: --fuzz-begin/--fuzz-end and a boundary file both set the "
                "iteration boundaries\n");
        return 2;
    }
    if (n_uninit_excl && !fuzz_uninit) {
        fprintf(stderr, "uam-run: --fuzz-uninit-exclude needs --fuzz-uninit\n");
        return 2;
    }
    if (fuzz_opts && !fuzzing) {
        fprintf(stderr, "uam-run: the --fuzz-* options need --fuzz-begin PC (or a boundary file)\n");
        return 2;
    }
    if ((provides & UAM_RUNNER_EXT_FRONTEND) && !fuzzing) {
        fprintf(stderr, "uam-run: a fuzz frontend needs --fuzz-begin PC (or a boundary file)\n");
        return 2;
    }
    if ((provides & UAM_RUNNER_EXT_OBSERVER) && !fuzzing) {
        fprintf(stderr, "uam-run: a fuzz side channel needs --fuzz-begin PC (or a boundary file)\n");
        return 2;
    }
    if (fuzzing && !fuzz_replay && !(provides & UAM_RUNNER_EXT_FRONTEND)) {
        fprintf(stderr, "uam-run: fuzzing needs a frontend (--fuzz-replay FILE|DIR, ...)\n");
        return 2;
    }
    if (fuzz_replay && (provides & UAM_RUNNER_EXT_FRONTEND)) {
        fprintf(stderr, "uam-run: --fuzz-replay and another frontend are both given\n");
        return 2;
    }
    if (cov_blocks && (provides & UAM_RUNNER_EXT_SITES)) {
        fprintf(stderr, "uam-run: --cov-blocks and a coverage site list are both given\n");
        return 2;
    }
    if (fuzzing && !fuzz_input) {
        fprintf(stderr, "uam-run: --fuzz-begin needs an input route (--fuzz-input ROUTE)\n");
        return 2;
    }
    if (fuzzing && (gdb_port || save_snap)) {
        fprintf(stderr, "uam-run: --fuzz-begin does not combine with --gdb or --save-snapshot\n");
        return 2;
    }
    const bool monitor_asked = n_monitor || monitor_wait || monitor_hold || monitor_script;
    if (monitor_asked && (fuzzing || gdb_port)) {
        fprintf(stderr, "uam-run: the monitor does not combine with %s\n",
                fuzzing ? "fuzzing" : "--gdb");
        return 2;
    }
    /* --threads (REDESIGN 22.9): what the threaded runner does not take, refused before
     * anything is built, a line each naming the option; the turn runner takes each. */
    if (wo.group_given && !wo.threads) {
        fprintf(stderr, "uam-run: --threads-group: only with --threads (it groups the machines "
                "of the threaded runner's threads)\n");
        return 2;
    }
    if (wo.threads) {
        const char *other = fuzzing ? (have_begin ? "a fuzz run (--fuzz-begin)" : "a fuzz run")
                          : gdb_port ? "--gdb" : monitor_asked ? "--monitor" : NULL;
        const char *why = fuzzing ? "the fuzz harness runs its world on one host thread (an exec "
                                    "is one machine's work: threads gain it nothing)"
                        : gdb_port ? "the gdb stub stops the world all at once, between two turns "
                                     "of one thread"
                        : "the monitor stops and steps the world all at once, between two turns "
                          "of one thread";
        if (other) {
            threads_refused(other, why);
            return 2;
        }
        const long procs = sysconf(_SC_NPROCESSORS_ONLN);
        if (wo.threads_k > 64 || (procs > 0 && wo.threads_k > (unsigned long)procs)) {
            char why_k[160] = "at most 64 host threads";
            if (wo.threads_k <= 64)
                snprintf(why_k, sizeof(why_k), "more than the host's %ld online processors (a "
                         "thread each, never more: more threads than processors run many times "
                         "slower)", procs);
            fprintf(stderr, "uam-run: --threads=%u: %s; the threaded runner takes K from 1 to "
                    "the least of 64 and the processors (--threads alone: the default)\n",
                    wo.threads_k, why_k);
            return 2;
        }
    }
    /* --monitor stdio beside a console on stdio: refused. A plain --console is a board of
     * one's (refused on a board of several); the default one is decided once the board is
     * built, as a board of several machines does not use it (its machines' consoles are
     * --console MACHINE/SPEC). */
    bool monitor_stdio = false;
    for (size_t i = 0; i < n_monitor; i++)
        monitor_stdio |= !strcmp(monitor_specs[i], "stdio");
    if (monitor_stdio && console_plain && !strncmp(console_spec, "stdio", 5)) {
        fprintf(stderr, "uam-run: --monitor stdio: the console is on stdio already; with "
                "--console stdio-raw, Ctrl-A m switches the terminal to the monitor\n");
        return 2;
    }
    /* --audio: not a fuzz run (every input's run would present to the one sink, restores and
     * all, the digest sink keeping every chunk). */
    if (audio_spec && (fuzzing || fuzz_replay || fuzz_snapshot)) {
        fprintf(stderr, "uam-run: --audio does not combine with %s: every input's run would "
                "present to the one sink\n", fuzz_snapshot && !fuzzing && !fuzz_replay
                ? "--fuzz-snapshot" : "fuzzing");
        return 2;
    }
    /* --video: the same (a presenter renders on in every input's run). */
    if (video_spec && (fuzzing || fuzz_replay || fuzz_snapshot)) {
        fprintf(stderr, "uam-run: --video does not combine with %s: every input's run would "
                "present to the one sink\n", fuzz_snapshot && !fuzzing && !fuzz_replay
                ? "--fuzz-snapshot" : "fuzzing");
        return 2;
    }
    if (gfx_spec && (fuzzing || fuzz_replay || fuzz_snapshot)) {
        fprintf(stderr, "uam-run: --gfx does not combine with %s: every input's run would "
                "write to the one sink\n", fuzz_snapshot && !fuzzing && !fuzz_replay
                ? "--fuzz-snapshot" : "fuzzing");
        return 2;
    }
    if (replay_media && !replay_path) {
        fprintf(stderr, "uam-run: --replay-media: compares a replay's media digests; give "
                "--replay FILE\n");
        return 2;
    }
    /* --record, --replay: not a fuzz run (a fuzz input leaves the log's run: logs as fuzz
     * seeds are REDESIGN 23.17's); --record not on threads (REDESIGN 23.16, decision 9). */
    if (record_path || replay_path) {
        const char *other = record_path && replay_path ? "--replay"
                          : record_path && wo.threads ? "--threads"
                          : fuzzing || fuzz_replay ? "fuzzing" : fuzz_snapshot ? "--fuzz-snapshot"
                          : NULL;
        if (other) {
            fprintf(stderr, "uam-run: %s does not combine with %s%s\n",
                    record_path ? "--record" : "--replay", other,
                    !strcmp(other, "--threads")
                        ? ": recording on threads is refused, as live input is (decision 9); "
                          "record without --threads, replay with it"
                    : !strcmp(other, "fuzzing") || !strcmp(other, "--fuzz-snapshot")
                        ? ": a fuzz input changes the run, which then leaves the log's (logs as "
                          "fuzz seeds are not taken yet, REDESIGN 23.17)" : "");
            return 2;
        }
    }
    if (cov_out && !cov_blocks && !(provides & UAM_RUNNER_EXT_SITES) && !fuzzing) {
        fprintf(stderr, "uam-run: --cov-out needs a coverage source (--cov-blocks, a site list)\n");
        return 2;
    }
    /* --fuzz-snapshot: start from the begin snapshot another process saved, else boot and
     * save it there (written whole, then renamed: a reader never sees half of it). */
    if (fuzz_snapshot && load_snap) {
        fprintf(stderr, "uam-run: --fuzz-snapshot and --load-snapshot are both given\n");
        return 2;
    }
    if (fuzz_snapshot) {
        /* FILE.key holds the fingerprint FILE was made under, written before FILE is. */
        char keypath[4096];
        if (snprintf(keypath, sizeof(keypath), "%s.key", fuzz_snapshot) >= (int)sizeof(keypath)) {
            fprintf(stderr, "uam-run: --fuzz-snapshot: the path is too long\n");
            return 2;
        }
        const uint64_t fp = fuzz_fingerprint(argc, argv, image, images, cfg.n_images, rule_args,
                                             n_rule_args);
        const bool have = access(fuzz_snapshot, F_OK) == 0;
        if (have && read_key(keypath) == fp) {
            load_snap = fuzz_snapshot;
            fz.begin_skip = 0;   /* the snapshot was taken after the skipped passes */
            fprintf(stderr, "uam-run: fuzz: starting from the begin snapshot %s (no boot)\n",
                    fuzz_snapshot);
        } else {
            if (have) {
                fprintf(stderr, "uam-run: fuzz: %s was made from another firmware or command "
                        "line: booting and replacing it\n", fuzz_snapshot);
                unlink(fuzz_snapshot);
            }
            if (!write_key(keypath, fp)) {
                fprintf(stderr, "uam-run: --fuzz-snapshot: cannot write %s\n", keypath);
                return 2;
            }
            fz.save_snapshot = fuzz_snapshot;
        }
    }
    /* Fuzzing counts ember's blocks unless a site list is given: no list is needed. */
    if (fuzzing && !(provides & UAM_RUNNER_EXT_SITES))
        cov_blocks = true;
    fz.crash_pcs = fuzz_crash_pcs;
    fz.end_pcs = fuzz_end_pcs;
    fz.n_end_pcs = n_fuzz_end;
    fz.more_begin_pcs = fuzz_more_begins;
    fz.n_more_begin_pcs = n_more_begins;
    fz.boot_insns = max_insns;
    if (cov_map_size < 2 || cov_map_size > (UINT64_C(1) << 30) || (cov_map_size & (cov_map_size - 1))) {
        fprintf(stderr, "uam-run: --cov-map-size must be a power of two from 2 to 1G\n");
        return 2;
    }
    const uam_board *board = uam_board_find(board_name);
    if (!board) {
        fprintf(stderr, "uam-run: unknown board '%s'; available:\n", board_name);
        uam_board_list(stderr);
        return 2;
    }

    int rc = 2;
    uam_chardev *console = NULL;
    uam_host *host = uam_host_create();
    /* The world first: the console and the network ports are its backends, opened before
     * the board is built and freed by the world after its machine. */
    uam_world *w = uam_world_new();
    if (!w) {
        fprintf(stderr, "uam-run: out of memory\n");
        goto out_host;
    }
    /* --replay: before the link nodes, which it connects in their hubs' stead. */
    if (replay_path && !(replayer = uam_world_add_replayer(w, "replayer", replay_path))) {
        fprintf(stderr, "uam-run: --replay %s: cannot read the log\n", replay_path);
        goto out_world;
    }
    /* Link ports first: the console and the network ports may sit on them. Ports
     * that name the same hub share one connection (one node). */
    if (have_link_stop && !cfg.n_links) {
        fprintf(stderr, "uam-run: --link-stop-at needs a --link\n");
        goto out_world;
    }
    for (size_t i = 0; host && i < cfg.n_links; i++) {
        char hub[160], bus[UAM_LINK_NAME_MAX];
        uint64_t latency = 0;
        if (!parse_link_spec(link_specs[i], hub, sizeof(hub), bus, sizeof(bus), &latency)) {
            fprintf(stderr, "uam-run: bad --link %s=%s (expected HUB[,bus=BUS][,latency=TIME]; "
                    "HUB: unix:PATH, tcp:HOST:PORT or none)\n", links[i].name, link_specs[i]);
            goto out_world;
        }
        unsigned k = 0;
        while (k < n_link_nodes && strcmp(link_hubs[k], hub))
            k++;
        if (k == n_link_nodes) {
            link_nodes[k] = uam_link_node_create(link_name ? link_name : board_name);
            if (!link_nodes[k])
                goto out_world;
            strcpy(link_hubs[k], hub);
            n_link_nodes++;
        }
        links[i].port = uam_link_node_add_port(link_nodes[k], links[i].name, bus[0] ? bus : NULL,
                                               latency);
        if (!links[i].port)
            goto out_world;
    }
    for (unsigned k = 0; host && k < n_link_nodes; k++) {
        char err[200] = "";
        /* A replay needs no hub, whatever --link names: the log has what it sent, and says how
         * a node that is not the log's differs as it begins. (A log made before nodes were
         * recorded has none; its console's or network port's node goes on its hub.) */
        const bool logged = replayer
                            && uam_replayer_connect(replayer, link_nodes[k]) != UAM_ERR_REJECTED;
        if (!logged && strcmp(link_hubs[k], "none")
            && uam_link_node_connect(link_nodes[k], link_hubs[k], err, sizeof(err)) != UAM_OK) {
            fprintf(stderr, "uam-run: --link: %s\n", err);
            goto out_world;
        }
        uam_host_add_link(host, link_nodes[k]);
    }
    /* A fuzz run's default console writes and reads nothing: live input would reach the
     * machine outside the fuzz input and the snapshot (refused after sealing, below). */
    if ((fuzzing || fuzz_replay || fuzz_snapshot) && !console_plain && !uart_input_spec)
        console_spec = "stdout";
    if (host && !strncmp(console_spec, "link:", 5)) {
        uam_link_port *lp = find_link(links, cfg.n_links, console_spec + 5);
        if (!lp) {
            fprintf(stderr, "uam-run: --console %s: no --link port of that name\n", console_spec);
            goto out_world;
        }
        console = uam_chardev_link_create(w, "console", lp);
    } else {
        console = uam_chardev_open(w, "console", console_spec);
    }
    if (!console || !host) {
        fprintf(stderr, "uam-run: cannot open console '%s'\n", console_spec);
        goto out_world;
    }
    cfg.console = console;
    /* --console MACHINE/SPEC: the world's backend "/MACHINE.console", held as the console
     * is; a board of several machines gives each machine its own. */
    for (unsigned i = 0; i < wo.n_cons; i++) {
        char nm[UAM_NAME_MAX + 16];
        snprintf(nm, sizeof(nm), "%s.console", m_cons[i].m.name);
        if (!(m_cons[i].cd = uam_chardev_open(w, nm, m_cons[i].spec))) {
            fprintf(stderr, "uam-run: cannot open console '%s' of machine %s\n", m_cons[i].spec,
                    m_cons[i].m.name);
            goto out_world;
        }
        uam_chardev_hold(m_cons[i].cd, true);
    }
    /* No console input reaches the guest until the run starts: the board's
     * power-on reset, or a snapshot restore, would otherwise discard fixed
     * input (--console string:..., file:...,in=...) handed over while the
     * board attaches its UART. */
    uam_chardev_hold(console, true);
    /* --input FILE: the world's input stream "/input", a scripted input file, which a board's
     * input controller takes when it is sealed (input.h); held as the console is, so that
     * the script begins when the run starts. Opened after the consoles its expect steps
     * watch. */
    if (input_path) {
        char why[300] = "it cannot be opened";
        input = input_is_tool(input_path) ? uam_input_tool_open(w, "input")
              : uam_input_script_open(w, "input", input_path, why, sizeof(why));
        if (!input) {
            fprintf(stderr, "uam-run: --input %s: refused: %s\n", input_path, why);
            goto out_world;
        }
        uam_input_hold(input, true);
    }
    bool host_net = false;   /* a port is wired to a host interface */
    for (size_t i = 0; i < cfg.n_netdevs; i++) {
        if (!strncmp(nic_specs[i], "link:", 5)) {
            /* link:PORT[,pcap=FILE] */
            char port[UAM_LINK_NAME_MAX];
            const char *pcap = strstr(nic_specs[i] + 5, ",pcap=");
            size_t pl = pcap ? (size_t)(pcap - (nic_specs[i] + 5)) : strlen(nic_specs[i] + 5);
            uam_link_port *lp = NULL;
            if (pl < sizeof(port)) {
                memcpy(port, nic_specs[i] + 5, pl);
                port[pl] = 0;
                lp = find_link(links, cfg.n_links, port);
            }
            if (!lp)
                fprintf(stderr, "uam-run: --nic %s=%s: no --link port of that name\n",
                        nics[i].name, nic_specs[i]);
            nics[i].nd = lp ? uam_netdev_link_create(w, nics[i].name, lp) : NULL;
            if (nics[i].nd && pcap && uam_netdev_capture(nics[i].nd, pcap + 6) != UAM_OK) {
                uam_backend_close(&nics[i].nd->backend);
                nics[i].nd = NULL;
            }
        } else {
            /* MACHINE/PORT (a board of several machines): the backend "MACHINE.PORT" */
            char bn[UAM_NAME_MAX * 2];
            snprintf(bn, sizeof(bn), "%s", nics[i].name);
            for (char *sl = strchr(bn, '/'); sl; sl = strchr(sl, '/'))
                *sl = '.';
            nics[i].nd = uam_netdev_open(w, bn, nic_specs[i]);
        }
        if (!nics[i].nd) {
            fprintf(stderr, "uam-run: cannot open network backend '%s' for port '%s'\n",
                    nic_specs[i], nics[i].name);
            goto out_world;
        }
        uam_host_add_netdev(host, nics[i].nd);
        host_net |= uam_netdev_fd(nics[i].nd) >= 0;
    }
    /* --audio SINK: the world's stream "/audio", which a board's device that makes sound
     * takes when it is built (audio.h). */
    if (audio_spec && !(audio = uam_audio_open(w, "audio", audio_spec))) {
        fprintf(stderr, "uam-run: --audio %s: cannot open the sink\n", audio_spec);
        goto out_world;
    }
    /* --video SINK: the world's stream "/video", which a board's presenter takes when it is
     * built (video.h; the VGA presenter, dev/vga.h). */
    if (video_spec && !(video = uam_video_open(w, "video", video_spec))) {
        fprintf(stderr, "uam-run: --video %s: cannot open the sink\n", video_spec);
        goto out_world;
    }
    /* --gfx SINK: the world's stream "/gfx", which a board's 3D device takes (gfx_sink.h). */
    if (gfx_spec && !(gfx = uam_gfx_sink_open(w, "gfx", gfx_spec))) {
        fprintf(stderr, "uam-run: --gfx %s: cannot open the sink\n", gfx_spec);
        goto out_world;
    }

    uam_status st = board->build(w, &cfg);
    if (st != UAM_OK) {
        fprintf(stderr, "uam-run: building board '%s' failed: %s\n", board_name, uam_status_str(st));
        goto out_world;
    }
    if (audio && !uam_backend_taker(&audio->backend)) {
        fprintf(stderr, "uam-run: --audio %s: board '%s' offers no audio stream (no device of "
                "it takes /audio)\n", audio_spec, board_name);
        audio = NULL;   /* nothing to report: the world closes the sink */
        goto out_world;
    }
    if (video && !uam_backend_taker(&video->backend)) {
        fprintf(stderr, "uam-run: --video %s: board '%s' offers no video stream (no presenter "
                "of it takes /video)\n", video_spec, board_name);
        video = NULL;
        goto out_world;
    }
    if (gfx && !uam_backend_taker(&gfx->backend)) {
        fprintf(stderr, "uam-run: --gfx %s: board '%s' offers no 3D calls (no device of it "
                "takes /gfx)\n", gfx_spec, board_name);
        gfx = NULL;
        goto out_world;
    }
    /* An option the board never asked for is a mistake (a misspelt key, one of another
     * board's): refuse it, as a run that ignores it would be taken for one that honours it. */
    for (size_t i = 0; i < cfg.n_options; i++)
        if (!opt_read[i]) {
            fprintf(stderr, "uam-run: board '%s' has no option '%s' (-o %s=%s)%s\n", board_name,
                    options[i].key, options[i].key, options[i].value,
                    uam_world_nmachines(w) > 1 && !strchr(options[i].key, '/')
                        ? "; a board of several machines takes -o MACHINE/KEY=VALUE" : "");
            rc = 2;
            goto out_world;
        }
    /* --threads on a board of one: refused (REDESIGN 22.9); it runs on one thread, by
     * uam_machine_run, with no world runner. */
    if (wo.threads && uam_world_nmachines(w) == 1) {
        fprintf(stderr, "uam-run: --threads: board '%s' has one machine (%s): the threaded "
                "runner runs the machines of a board of several, each machine on one host "
                "thread; a board of one runs on one already (drop --threads)\n", board_name,
                uam_machine_name(uam_world_machine(w, 0)));
        rc = 2;
        goto out_world;
    }
    /* --monitor stdio with the default console: on a board of one it is on stdio; on a board
     * of several, refused only where a machine's console is. */
    if (monitor_stdio && !console_plain && uam_world_nmachines(w) == 1
        && !strncmp(console_spec, "stdio", 5)) {
        fprintf(stderr, "uam-run: --monitor stdio: the console is on stdio already; with "
                "--console stdio-raw, Ctrl-A m switches the terminal to the monitor\n");
        rc = 2;
        goto out_world;
    }
    for (unsigned i = 0; monitor_stdio && uam_world_nmachines(w) > 1 && i < wo.n_cons; i++)
        if (!strncmp(m_cons[i].spec, "stdio", 5)) {
            fprintf(stderr, "uam-run: --monitor stdio: the console of machine %s is on stdio "
                    "already (--console %s/%s; the process has one stdin)\n", m_cons[i].m.name,
                    m_cons[i].m.name, m_cons[i].spec);
            rc = 2;
            goto out_world;
        }
    /* A fuzz run of a board of several machines: the one-machine run below on the machine
     * under test, the others beside it (REDESIGN 21.8; fuzz_world). */
    const bool fuzz_world = fuzzing && uam_world_nmachines(w) > 1;
    unsigned fuzz_ti = 0;
    if (fuzz_world) {
        if (!check_machines(w, board_name)
            || !fuzz_world_setup(&wo, w, board_name, image, console_plain, m_cons, &cfg,
                                 &fuzz_bound_sel, &fuzz_crash_sel, fuzz_input, mmio_rules,
                                 mmio_sel, &n_mmio_rules, &caches, &quantum, &fuzz_ti)) {
            rc = 2;
            goto out_world;
        }
    } else if (uam_world_nmachines(w) > 1) {
        wo.console_plain = console_plain;
        wo.have_image = image != NULL;
        wo.board_name = board_name;
        wo.cfg = &cfg;
        wo.rule_args = rule_args;
        wo.n_rule_args = n_rule_args;
        wo.plug_args = plug_args;
        wo.n_plug_args = n_plug_args;
        wo.syms = &syms;
        wo.log_pcs = &log_pcs;
        wo.break_pcs = &break_pcs;
        wo.log_pc_regs_text = log_pc_regs_text;
        wo.guard_texts = guard_texts;
        wo.guard_dflt = guard_dflt;
        wo.guard_sel = guard_sel;
        wo.n_guards = n_guards;
        wo.mem_dumps = mem_dumps;
        wo.mem_sel = mem_sel;
        wo.n_mem_dumps = n_mem_dumps;
        wo.mmio_rules = mmio_rules;
        wo.mmio_sel = mmio_sel;
        wo.n_mmio_rules = n_mmio_rules;
        wo.trace_lo = trace_lo;
        wo.trace_hi = trace_hi;
        wo.trace_after = trace_after;
        wo.trace_after_rel = trace_after_rel;
        wo.mmio_lo = rt.mmio_lo;
        wo.mmio_hi = rt.mmio_hi;
        wo.trace_fp = trace_fp;
        wo.verify = verify;
        wo.optimize = optimize;
        wo.chain = chain;
        wo.use_jit = use_jit;
        wo.stats = stats;
        wo.dump = dump;
        wo.state_digest = state_digest;
        wo.show_map = show_map;
        wo.block_insns = block_insns;
        wo.max_stall = max_stall;
        wo.map_sel = &map_sel;
        wo.map_mach = &map_mach;
        wo.load_snap = load_snap;
        wo.save_snap = save_snap;
        wo.record_path = record_path;
        wo.replay_path = replay_path;
        wo.replayer = replayer;
        wo.replay_media = replay_media;
        wo.input = input;
        wo.input_path = input_path;
        wo.monitor_specs = monitor_specs;
        wo.n_monitor = n_monitor;
        wo.monitor_wait = monitor_wait;
        wo.monitor_hold = monitor_hold;
        rc = run_world(&wo, w, host);
        uam_host_destroy(host);   /* detach from the world before it goes away */
        host = NULL;
        goto out_world;
    }
    if (!check_machines(w, board_name)) {
        rc = 2;
        goto out_world;
    }
    uam_machine *m = uam_world_machine(w, fuzz_ti);
    /* The image symbols are looked up in: the machine under test's on a fuzz run of a board
     * of several machines (--image MACHINE=PATH). */
    const char *sym_image = fuzz_world ? uam_board_config_image(&cfg, uam_machine_name(m)) : image;
    if (unknown_stop) {
        /* Not one of the machine's devices: no snapshot state, and the runner frees it. */
        if (!(su = calloc(1, sizeof(*su)))) {
            goto out_world;
        }
        uam_device_init(&su->dev, &stop_unmapped_ops, "unmapped");
        su->m = m;
        /* Every space of memory; what a hart's register space does not map is its ISA
         * module's policy. */
        for (unsigned i = 0; i < uam_machine_nspaces(m); i++)
            if (!uam_space_reg_hart(uam_machine_space_at(m, i)))
                uam_space_set_unmapped(uam_machine_space_at(m, i), &su->dev);
    }
    if (mmio_input_path || mmio_input_rule) {
        if (mmio_input_path && !read_file(mmio_input_path, &mmio_input_data, &mmio_input_len)) {
            fprintf(stderr, "uam-run: cannot read --mmio-input %s\n", mmio_input_path);
            goto out_world;
        }
        if (!mmio_input_path && !fuzzing)
            fprintf(stderr, "uam-run: 'input' rules without --mmio-input read 0\n");
        else if (!mmio_input_rule)
            fprintf(stderr, "uam-run: --mmio-input is unused: no --mmio-rule has policy 'input'\n");
        mmio_input = uam_mmio_input_create();
        if (!mmio_input) {
            goto out_world;
        }
        uam_mmio_input_set(mmio_input, mmio_input_data, mmio_input_len);
        if (!fuzzing)   /* fuzz inputs run out all the time */
            uam_mmio_input_on_exhausted(mmio_input, on_mmio_input_exhausted, mmio_input);
    }
    if (n_mmio_rules || mmio_input) {
        uam_space *mmio_spaces[UAM_MAX_MMIO_RULES];
        for (size_t i = 0; i < n_mmio_rules; i++) {
            uam_name_where wh;
            if (!where_of(m, "mmio-rule", &mmio_sel[i], &wh))
                goto out_world;
            mmio_spaces[i] = wh.space == uam_machine_space(m) ? NULL : wh.space;
        }
        st = uam_board_add_mmio_rules(m, mmio_spaces, mmio_rules, n_mmio_rules, mmio_input);
        if (st != UAM_OK) {
            fprintf(stderr, "uam-run: --mmio-rule: %s\n", uam_status_str(st));
            goto out_world;
        }
    }
    /* --caches: every hart's; sealing refuses kept on an ISA that cannot keep. */
    for (unsigned i = 0; caches != UAM_CACHES_FLUSHED && i < uam_machine_nharts(m); i++)
        if ((st = uam_hart_set_caches(uam_machine_hart(m, i), caches)) != UAM_OK) {
            fprintf(stderr, "uam-run: --caches: %s\n", uam_status_str(st));
            goto out_world;
        }
    /* --record: placed before sealing, which refuses a threaded world with the reason. */
    if (record_path && !(recorder = uam_world_add_recorder(w, "recorder", record_path))) {
        fprintf(stderr, "uam-run: --record %s: cannot place the recorder\n", record_path);
        goto out_world;
    }
    if (replayer && replay_media)
        uam_replayer_compare_media(replayer, true);
    /* Sealing joins what the board and the runner placed (the board's link ports join the
     * world's hub) and performs the machine's first reset; the image is loaded after it. */
    if ((st = uam_world_seal(w)) != UAM_OK) {
        fprintf(stderr, "uam-run: board '%s': sealing its world failed: %s\n", board_name,
                uam_status_str(st));
        goto out_world;
    }
    if (!input_taken(input, input_path, board_name, console))
        goto out_world;
    /* The runner's own --link nodes get the machine's clock, and their state a place in
     * its snapshots, before anything runs or a snapshot is loaded. What a tick is worth on
     * them is --link-tick-hz, else --realtime's rate, else 100 M, whatever the board's
     * clock says. */
    const uint64_t node_hz = link_tick_hz ? link_tick_hz : realtime_tps ? realtime_tps
                                                                        : UINT64_C(100000000);
    for (unsigned k = 0; k < n_link_nodes; k++) {
        uam_status ls = uam_link_node_bind(link_nodes[k], m, node_hz);
        if (ls != UAM_OK) {
            fprintf(stderr, "uam-run: cannot set up link node %s: %s\n",
                    uam_link_node_name(link_nodes[k]), uam_status_str(ls));
            goto out_world;
        }
        uam_link_node_set_lost_handler(link_nodes[k], on_link_lost, m);
    }
    if (fuzz_uninit) {
        /* Before anything runs or a snapshot is loaded: the written-page record is part of a
         * snapshot made with it, and the first stores to each page have to be seen. */
        uam_instrument *ui = uam_uninit_create(m, "uninit", NULL, fuzz_uninit_pattern);
        if (!ui) {
            fprintf(stderr, "uam-run: cannot turn --fuzz-uninit on (logged above)\n");
            goto out_world;
        }
        for (unsigned i = 0; i < n_uninit_excl; i++)
            uam_uninit_exclude(ui, NULL, uninit_excl[i].lo, uninit_excl[i].len);
    }
    for (size_t i = 0; i < cfg.n_links; i++)
        if (!uam_link_port_attached(links[i].port))
            fprintf(stderr, "uam-run: nothing uses link port '%s' (board '%s' has no such port, "
                    "and no --console link:%s or --nic P=link:%s takes it)\n", links[i].name,
                    board_name, links[i].name, links[i].name);
    for (size_t i = 0; i < cfg.n_netdevs; i++)
        if (!nics[i].nd->receive)
            fprintf(stderr, "uam-run: board '%s' has no network port '%s'; --nic %s=... is unused\n",
                    board_name, nics[i].name, nics[i].name);
    if (show_map && map_sel.space[0]) {
        uam_name_where wh;
        if (!where_of(m, "map", &map_sel, &wh))
            goto out_world;
        fprintf(stderr, "bus map of '%s', space %s:\n", board_name,
                uam_brick_name(uam_space_brick(wh.space)));
        uam_space_dump_map(wh.space, stderr);
    } else if (show_map) {
        fprintf(stderr, "bus map of '%s':\n", board_name);
        uam_machine_dump_map(m, stderr);
    }

    uam_image_info info = { 0 };
    if (image) {
        uam_hart *ih = uam_machine_default_hart(m);   /* the image is the first hart's */
        st = uam_load_image(uam_hart_space(ih), ih, image,
                            have_raw_base ? raw_base : uam_machine_reset_pc(m), &info);
        if (st != UAM_OK) {
            fprintf(stderr, "uam-run: loading %s failed: %s\n", image, uam_status_str(st));
            goto out_world;
        }
        uam_machine_reset(m, have_entry ? entry : info.entry);
    } else if (have_entry) {
        uam_machine_reset(m, entry);
    }
    if (!resolve_syms(&syms, sym_image, NULL)) {
        goto out_world;
    }
    if (sym_image)   /* (before a snapshot is loaded: a script's place in it reads its waits) */
        uam_machine_set_wait_symbols(m, rule_symbol, (void *)sym_image);
    /* The --on rules, before a snapshot is loaded: it may hold their counts. */
    if (n_rule_args) {
        char rerr[768];
        bool ok = (rules = uam_rules_create(m, "run", NULL)) != NULL;
        if (!ok)
            fprintf(stderr, "uam-run: out of memory\n");
        else
            uam_rules_arm_later(rules);   /* access rules: as the machine maps memory then */
        if (ok && sym_image)
            uam_rules_set_symbols(rules, rule_symbol, (void *)sym_image);
        for (unsigned i = 0; ok && i < n_rule_args; i++) {
            if (rule_args[i].file) {
                ok = uam_rules_add_file(rules, rule_args[i].text, rerr, sizeof(rerr)) == UAM_OK;
                if (!ok)
                    fprintf(stderr, "uam-run: --on-file: %s\n", rerr);
            } else {
                ok = uam_rules_add(rules, rule_args[i].text, rerr, sizeof(rerr)) >= 0;
                if (!ok)
                    fprintf(stderr, "uam-run: bad --on '%s': %s\n", rule_args[i].text, rerr);
            }
        }
        if (!ok) {
            goto out_world;
        }
    }
    if (!load_snap && !plugs_place(w, plug_args, n_plug_args, PLUG_FRESH, NULL, NULL))
        goto out_world;
    /* Call tracking is machine state: it must be on before a snapshot is loaded or taken. */
    if (n_return_ok && !guard_returns)
        fprintf(stderr, "uam-run: --return-ok does nothing without --guard-returns\n");
    if (guard_returns || backtrace) {
        /* One call tracking serves both: on the hart they name, else on every hart. */
        uam_name_where frames_at;
        const uam_name_sel *fsel = returns_sel.hart[0] ? &returns_sel : &bt_sel;
        if (guard_returns && backtrace && strcmp(returns_sel.hart, bt_sel.hart)) {
            fprintf(stderr, "uam-run: --guard-returns and --backtrace share the call tracking: "
                    "give both the same hart= (or neither)\n");
            goto out_world;
        }
        if (!where_of(m, guard_returns ? "guard-returns" : "backtrace", fsel, &frames_at))
            goto out_world;
        uam_instrument *frames = uam_frames_create(m, "frames", hart_target(&frames_at));
        st = !frames ? UAM_ERR_INVALID
           : guard_returns ? uam_frames_guard(frames, true, returns_action) : UAM_OK;
        for (unsigned i = 0; st == UAM_OK && guard_returns && i < n_return_ok; i++)
            st = uam_frames_add_return_site(frames, return_ok[i]);
        if (st != UAM_OK) {
            fprintf(stderr, "uam-run: cannot turn call tracking on\n");
            goto out_world;
        }
        if (backtrace) {
            g_bt.on = true;
            g_bt.mask = ~uam_isa_pc_state_bits(uam_hart_isa(frames_at.hart ? frames_at.hart
                                                            : uam_machine_default_hart(m)));
            g_bt.tab = sym_image ? uam_elf_symtab(sym_image) : NULL;
        }
    }
    if (load_snap && fuzz_world) {
        /* --fuzz-snapshot of a board of several machines: the world's begin snapshot */
        uam_world_snapshot *ws = NULL;
        bool placed = true;
        st = uam_world_snapshot_load(load_snap, &ws);
        if (st == UAM_OK && (placed = plugs_place(w, plug_args, n_plug_args, PLUG_BEFORE, ws, NULL))
            && (st = uam_world_snapshot_restore(w, ws)) == UAM_OK)
            placed = plugs_place(w, plug_args, n_plug_args, PLUG_AFTER, ws, NULL);
        if (ws) {
            uam_world_snapshot_forget(w, ws);
            uam_world_snapshot_free(ws);
        }
        if (!placed)
            goto out_world;
        if (st != UAM_OK) {
            fprintf(stderr, "uam-run: cannot resume from snapshot %s: %s\n", load_snap,
                    uam_snapshot_error());
            goto out_world;
        }
        fprintf(stderr, "uam-run: resumed the world from %s\n", load_snap);
    } else if (load_snap) {
        uam_snapshot *snap;
        st = uam_snapshot_load(load_snap, &snap);
        if (st == UAM_OK) {
            uam_snapshot_info si;
            uam_snapshot_get_info(snap, &si);
            bool placed = plugs_place(w, plug_args, n_plug_args, PLUG_BEFORE, NULL, snap);
            if (placed && (st = uam_snapshot_restore(m, snap)) == UAM_OK)
                placed = plugs_place(w, plug_args, n_plug_args, PLUG_AFTER, NULL, snap);
            if (!placed) {
                uam_snapshot_free(snap);
                goto out_world;
            }
            if (st == UAM_OK)
                fprintf(stderr, "uam-run: resumed from %s at pc 0x%llx (icount %llu)\n", load_snap,
                        (unsigned long long)si.pc, (unsigned long long)si.icount);
            uam_snapshot_forget(m, snap);
            uam_snapshot_free(snap);
        }
        if (st != UAM_OK) {
            fprintf(stderr, "uam-run: cannot resume from snapshot %s\n", load_snap);
            uam_rule_info ri;
            for (size_t i = 0; rules && uam_rules_get(rules, i, &ri); i++)
                if (ri.limit || ri.delay) {
                    fprintf(stderr, "uam-run: (rules with count=N or delay=N keep state in "
                            "snapshots: one loads only with the rules of that kind it was saved "
                            "with)\n");
                    break;
                }
            goto out_world;
        }
    }

    if (trace_fp) {
        for (unsigned i = 0; i < uam_machine_ncpus(m); i++)
            uam_hart_set_trace_out(uam_machine_hart(m, i), trace_fp);
        uam_machine_set_guard_log(m, trace_fp);
        if (rules)
            uam_rules_set_log(rules, trace_fp);
    }
    uam_name_where history_at;
    if (history && !where_of(m, "history", &history_sel, &history_at))
        goto out_world;
    if (history && !uam_history_create(m, "history", hart_target(&history_at), history)) {
        fprintf(stderr, "uam-run: cannot keep --history %u\n", (unsigned)history);
        goto out_world;
    }
    /* --trace-after compares with the absolute instruction count, which a snapshot
     * restores; +N is relative to where this run starts. */
    uint64_t start_icount = uam_hart_icount(uam_machine_default_hart(m));
    if (trace_after_rel)
        trace_after += start_icount;
    else if (load_snap && (trace || rt.flags) && trace_after && trace_after <= start_icount)
        fprintf(stderr, "uam-run: --trace-after %llu is before the snapshot (icount %llu): tracing "
                "starts at once; --trace-after +N counts from the snapshot\n",
                (unsigned long long)trace_after, (unsigned long long)start_icount);
    uam_name_where trace_at;
    if (!where_of(m, "trace", &trace_sel, &trace_at))
        goto out_world;
    rt.only_space = trace_sel.space[0] ? trace_at.space : NULL;
    uam_instrument *exec_trace = trace ? uam_trace_create(m, "trace", hart_target(&trace_at), trace)
                                       : NULL;
    if (exec_trace)
        uam_trace_set_range(exec_trace, trace_lo, trace_hi, trace_after);
    rt.after = (trace_after || trace_after_rel) ? trace_after : 0;
    if ((trace && !exec_trace)
        || !rtrace_place(&rt, m, console, trace_fp ? trace_fp : stderr)) {
        fprintf(stderr, "uam-run: cannot place the --trace (logged above)\n");
        goto out_world;
    }
    if (rt.flags & RT_LINK)
        for (unsigned k = 0; k < n_link_nodes; k++)
            uam_link_node_set_tap(link_nodes[k], rtrace_link, &rt);
    /* Every machine's (a fuzz run of a board of several: the others run too). */
    for (unsigned k = 0; k < uam_world_nmachines(w); k++) {
        uam_machine *mk = uam_world_machine(w, k);
        if (mk != m && !fuzz_world)
            continue;
        uam_machine_set_verify(mk, verify);
        uam_machine_set_optimize(mk, optimize);
        uam_machine_set_chain(mk, chain);
        if (use_jit && !uam_machine_set_jit(mk, true) && mk == m)
            fprintf(stderr, "uam-run: the JIT is unavailable on this host; using the interpreter\n");
        uam_machine_set_max_block(mk, block_insns);   /* 0: the default */
        if (mk != m)
            uam_machine_set_max_stall(mk, max_stall);
    }
    if (stats && !fuzzing && uam_machine_count_helpers(m, true) != UAM_OK) {
        fprintf(stderr, "uam-run: out of memory\n");
        rc = 2;
        goto out_world;
    }
    log_hits = calloc(log_pcs.n ? log_pcs.n : 1, sizeof(*log_hits));
    bool hooks_ok = log_hits != NULL;
    for (unsigned i = 0; hooks_ok && i < log_pcs.n; i++) {
        uam_name_where wh;
        if (!where_hart(m, "log-pc", log_pcs.hart[i], &wh)) {
            rc = 2;
            goto out_world;
        }
        if (log_pc_regs_text[i]
            && !log_pc_regs(&log_hits[i], m, wh.hart, log_pc_regs_text[i], log_pcs.pc[i])) {
            rc = 2;
            goto out_world;
        }
        hooks_ok = add_pc_hook(m, &wh, log_pcs.pc[i], log_pc_hook, &log_hits[i]);
    }
    snap_at snap_hook = { .m = m, .path = save_snap };
    if (hooks_ok && have_snap_at) {
        uam_name_where wh;
        if (!where_of(m, "snapshot-at", &snap_at_sel, &wh))
            goto out_world;
        hooks_ok = add_pc_hook(m, &wh, snap_at_pc, snapshot_at_hook, &snap_hook);
    }
    for (unsigned i = 0; hooks_ok && i < break_pcs.n; i++) {
        uam_name_where wh;
        if (!where_hart(m, "break", break_pcs.hart[i], &wh))
            goto out_world;
        hooks_ok = add_pc_hook(m, &wh, break_pcs.pc[i], break_hook, NULL);
    }
    if (!hooks_ok) {
        fprintf(stderr, "uam-run: cannot install the --log-pc/--break/--snapshot-at hooks\n");
        goto out_world;
    }
    if (rules) {
        /* Like the guards: virtual ranges as the machine (a loaded snapshot's) maps them. */
        char rerr[512];
        if (uam_rules_arm(rules, rerr, sizeof(rerr)) != UAM_OK) {
            fprintf(stderr, "uam-run: --on: %s\n", rerr);
            goto out_world;
        }
    }
    /* A guard set per space the guards are in: "guards" on the machine's first, "guards-SPACE"
     * on another. */
    uam_space *guard_space[MAX_LIST];
    uam_instrument *guard_set[MAX_LIST];
    unsigned n_guard_sets = 0;
    for (unsigned i = 0; i < n_guards; i++) {
        char gerr[256];
        uam_name_where wh;
        if (!where_of(m, guard_dflt[i] == UAM_GUARD_LOG ? "watch" : "guard", &guard_sel[i], &wh))
            goto out_world;
        unsigned k = 0;
        while (k < n_guard_sets && guard_space[k] != wh.space)
            k++;
        if (k == n_guard_sets) {
            const bool first = wh.space == uam_machine_space(m);
            char gname[UAM_NAME_MAX + 8];
            snprintf(gname, sizeof(gname), "guards%s%s", first ? "" : "-",
                     first ? "" : uam_brick_name(uam_space_brick(wh.space)));
            guard_space[k] = wh.space;
            guard_set[k] = uam_guard_set_create(m, gname, first ? NULL : uam_space_brick(wh.space));
            n_guard_sets++;
            if (!guard_set[k]) {
                fprintf(stderr, "uam-run: cannot place the guard set of --guard and --watch\n");
                goto out_world;
            }
        }
        uam_instrument *guards = guard_set[k];
        if (uam_guard_add_text(guards, guard_texts[i], guard_dflt[i], gerr, sizeof(gerr)) < 0) {
            fprintf(stderr, "uam-run: cannot arm '%s': %s\n", guard_texts[i], gerr);
            goto out_world;
        }
    }
    for (unsigned i = 0; i < n_mem_dumps; i++)
        if (!where_of(m, "dump-mem", &mem_sel[i], &mem_where[i]))
            goto out_world;
    if (fuzz_bound_sel.hart[0]) {
        uam_name_where fw;
        if (!where_of(m, "fuzz-begin", &fuzz_bound_sel, &fw))
            goto out_world;
        fz.hart = fw.hart;
    }
    if (fuzz_crash_sel.hart[0]) {
        uam_name_where fw;
        if (!where_of(m, "fuzz-crash-pc", &fuzz_crash_sel, &fw))
            goto out_world;
        fz.crash_pc_hart = fw.hart;
    }
    uam_runner_setup xs = { .m = m, .have_image = image != NULL, .image = info,
                            .have_raw_base = have_raw_base, .raw_base = raw_base,
                            .image_path = sym_image, .cov_blocks = cov_blocks,
                            /* 16.9: no hart named, the first stands for the fuzz target */
                            .hart = fz.hart ? fz.hart : uam_machine_default_hart(m),
                            .map_size_option = cov_map_size_given ? (uint32_t)cov_map_size : 0 };
    for (size_t e = 0; e < es->n; e++) {
        if (!es->ext[e]->setup)
            continue;
        uam_runner_setup one = xs;
        char err[512] = "";
        if (es->ext[e]->setup(es->st[e], &one, err, sizeof(err)) != UAM_OK) {
            fprintf(stderr, "uam-run: %s: %s\n", es->ext[e]->name, err);
            goto out_world;
        }
        if (one.sites) {
            xs.sites = one.sites; xs.n_sites = one.n_sites; xs.scheme = one.scheme;
            xs.history = one.history; xs.skip_repeats = one.skip_repeats;
            xs.map_size = one.map_size; xs.namer = one.namer; xs.namer_ctx = one.namer_ctx;
        }
        if (one.block_scheme) {
            xs.block_scheme = true; xs.scheme = one.scheme; xs.history = one.history;
            xs.skip_repeats = one.skip_repeats; xs.map_size = one.map_size;
            xs.ranges = one.ranges; xs.n_ranges = one.n_ranges; xs.contexts = one.contexts;
            xs.no_history = one.no_history;
            xs.cov_hart = one.cov_hart;
        }
        if (one.group_given) {
            xs.group_given = true;
            xs.group_by = one.group_by;
        }
        if (one.have_begin) {
            xs.have_begin = true; xs.begin_pc = one.begin_pc; xs.end_pcs = one.end_pcs;
            xs.n_end_pcs = one.n_end_pcs; xs.nested = one.nested;
            xs.more_begin_pcs = one.more_begin_pcs; xs.n_more_begin_pcs = one.n_more_begin_pcs;
        }
        if (one.frontend) {
            xs.frontend = one.frontend;
            xs.frontend_ctx = one.frontend_ctx;
        }
        if (one.n_replay_sidecars) {
            xs.replay_sidecars = one.replay_sidecars;
            xs.n_replay_sidecars = one.n_replay_sidecars;
        }
    }
    if (xs.map_size)
        cov_map_size = xs.map_size;
    if (xs.sites || xs.block_scheme) {
        fz.history = xs.history;
        fz.skip_repeats = xs.skip_repeats;
    }
    fz.cov_hart = xs.cov_hart;
    fz.group_by = xs.group_by;
    if (xs.have_begin) {
        fz.begin_pc = xs.begin_pc;
        fz.more_begin_pcs = xs.more_begin_pcs;
        fz.n_more_begin_pcs = xs.n_more_begin_pcs;
        fz.end_pcs = xs.end_pcs;
        fz.n_end_pcs = xs.n_end_pcs;
        fz.nested = xs.nested;
    }
    if (xs.sites && !fuzzing) {
        char err[256];
        cov_map = calloc(1, cov_map_size);
        uam_cov_state_init(&cov_state, cov_map, (uint32_t)cov_map_size, &xs.history);
        cov_state.skip_repeat = xs.skip_repeats;
        uam_instrument *cov = !cov_map ? NULL
            : uam_coverage_create(m, "coverage", NULL, xs.sites, xs.n_sites, &cov_state, err,
                                  sizeof(err));
        if (!cov) {
            fprintf(stderr, "uam-run: cannot enable coverage: %s\n", err);
            goto out_world;
        }
        if (!group_coverage(m, cov, &xs))
            goto out_world;
        for (unsigned i = 0; xs.namer && i < uam_machine_ncpus(m); i++)
            uam_cov_pass_set_namer(uam_hart_cov_pass(uam_machine_hart(m, i)), xs.namer,
                                   xs.namer_ctx);
    }
    if (cov_blocks && !fuzzing) {
        cov_map = calloc(1, cov_map_size);
        uam_cov_state_init(&cov_state, cov_map, (uint32_t)cov_map_size,
                           xs.block_scheme ? &xs.history : NULL);
        cov_state.skip_repeat = xs.block_scheme && xs.skip_repeats;
        const uam_cov_block_opts bo = { .mask = (uint32_t)cov_map_size - 1, .ranges = xs.ranges,
                                        .n_ranges = xs.n_ranges, .splits = true,
                                        .contexts = xs.contexts,
                                        .no_history = xs.no_history };
        uam_instrument *cov = !cov_map ? NULL
            : uam_coverage_create_blocks(m, "coverage",
                                         xs.cov_hart ? uam_hart_brick(xs.cov_hart) : NULL,
                                         &cov_state, xs.block_scheme ? &bo : NULL);
        if (!cov) {
            fprintf(stderr, "uam-run: cannot enable coverage\n");
            goto out_world;
        }
        if (!group_coverage(m, cov, &xs))
            goto out_world;
    }

    uam_host_add_chardev(host, console);
    if (input && input_is_tool(input_path))   /* (a script needs no host loop) */
        uam_host_add_input(host, input);
    /* Guest network stacks time out in virtual time: with virtual pacing an idle
     * guest's retransmit/ARP timers would expire before any host reply arrived. */
    if (host_net && !realtime && !virtual_time) {
        uam_log(UAM_LOG_INFO, "uam-run", "host network attached: pacing virtual time to the host "
                "clock (--virtual-time to keep it deterministic)");
        realtime = true;
    }
    uam_host_set_pacing(host, realtime ? UAM_PACE_REALTIME : UAM_PACE_VIRTUAL, realtime_tps, 0);
    uam_machine_set_max_stall(m, max_stall);
    if (quantum)
        uam_machine_set_quantum(m, quantum);
    if (max_ticks) {
        uint64_t now = uam_clock_now(uam_machine_clock(m));
        uam_machine_set_max_time(m, max_ticks < UAM_SCHED_TIME_MAX - now ? now + max_ticks
                                                                         : UAM_SCHED_TIME_MAX);
    }
    if (wo.max_time_ps) {
        /* --max-time on a board of one: that much of the machine's clock, from now */
        const uint64_t now = uam_clock_now(uam_machine_clock(m));
        const unsigned __int128 t = ((unsigned __int128)wo.max_time_ps
                                     * uam_clock_hz(uam_machine_clock(m)) + UAM_LINK_UNIT_HZ - 1)
                                    / UAM_LINK_UNIT_HZ;
        const uint64_t lim = t < UAM_SCHED_TIME_MAX - now ? now + (uint64_t)t : UAM_SCHED_TIME_MAX;
        const uint64_t max_time = uam_machine_max_time(m);
        if (!max_time || lim < max_time)
            uam_machine_set_max_time(m, lim);
    }
    if (have_link_stop) {
        const uam_link_node *ln = link_nodes[0];
        link_stop_tick = uam_link_node_to_ticks(ln, ps_to_units(link_stop_ps, uam_link_node_unit_hz(ln)));
        const uint64_t max_time = uam_machine_max_time(m);
        if (link_stop_tick && (!max_time || link_stop_tick < max_time))
            uam_machine_set_max_time(m, link_stop_tick);
    }
    /* Each input starts from the snapshot, and what is at the other end of a hub does
     * not go back with it: a run that fuzzes has its link ports unconnected, and the
     * input comes in through one of them. */
    for (unsigned k = 0; fuzzing && k < n_link_nodes; k++)
        if (uam_link_node_connected(link_nodes[k])) {
            fprintf(stderr, "uam-run: a fuzz run cannot be connected to a link hub (%s): the other "
                    "end does not go back to the snapshot with each input. Leave the port "
                    "unconnected (--link PORT=none) and feed it with --fuzz-input PORT\n",
                    link_hubs[k]);
            uam_host_destroy(host);
            host = NULL;
            rc = 2;
            goto out_world;
        }
    if (uam_host_attach(host, w) != UAM_OK) {
        uam_host_destroy(host);
        host = NULL;
        rc = 2;
        goto out_world;
    }
    uam_chardev_set_quit_handler(console, on_console_quit, m);

    /* SIGINT/SIGTERM stop the guest at the next instruction boundary, so the
     * normal shutdown (device destroy hooks, statistics) always runs. No
     * SA_RESTART: a host poll() returns early. */
    g_machine = m;
    struct sigaction sa, old_int, old_term;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, &old_int);
    sigaction(SIGTERM, &sa, &old_term);

    uam_stop_reason why = UAM_STOP_NONE;
    const int64_t status_before = uam_machine_stop_status(m);   /* (a signal's carry-on) */
    /* The monitor: asked for, or on a raw stdio console (Ctrl-A m) of any run that is
     * not fuzzing or under gdb. Without one the run below is the plain uam_machine_run. */
    uam_monitor *mon = NULL;
    if (!fuzzing) {
        mon = uam_monitor_create(m, host, &(uam_monitor_config){ .wait = monitor_wait,
                                                                  .hold = monitor_hold });
        if (mon)   /* a client that goes away must not take the run with it (SIGPIPE) */
            signal(SIGPIPE, SIG_IGN);
        if (mon) {   /* before any client: each reads the console's output from its start */
            uam_monitor_add_chardev(mon, "console", console);
            for (unsigned k = 0; k < n_link_nodes; k++)
                uam_monitor_add_link(mon, link_nodes[k], !(rt.flags & RT_LINK));
        }
        bool reachable = gdb_port != NULL;   /* gdb's "monitor CMD" */
        if (mon && monitor_log) {
            if (!(monitor_log_fp = fopen(monitor_log, "w"))) {
                fprintf(stderr, "uam-run: --monitor-log %s: %s\n", monitor_log, strerror(errno));
                why = UAM_STOP_ERROR;
            } else {
                uam_monitor_set_log(mon, monitor_log_fp);
            }
        }
        for (size_t i = 0; mon && i < n_monitor; i++) {
            char err[200];
            if (uam_monitor_listen(mon, monitor_specs[i], err, sizeof(err)) != UAM_OK) {
                fprintf(stderr, "uam-run: --monitor %s\n", err);
                why = UAM_STOP_ERROR;
                break;
            }
            reachable = true;
        }
        if (mon && !gdb_port && uam_monitor_use_console(mon, console))
            reachable = true;
        if (mon) {
            uam_monitor_set_symbolizer(mon, bt_name, &g_bt);   /* "bt" names what --backtrace does */
            if (image)
                uam_monitor_set_rule_symbols(mon, rule_symbol, (void *)image);
            mrun = (mon_run){ .m = m, .rt = &rt, .console = console, .rules = rules,
                              .trace_lo = trace_lo, .trace_hi = trace_hi,
                              .trace_after = trace_after, .trace_target = hart_target(&trace_at) };
            uam_monitor_add_command(mon, "trace",
                                    "[on LIST[,hart=NAME][,space=NAME] | off LIST | file PATH|-]",
                                    "the -t traces on or off (LIST as -t takes it), and where "
                                    "they go", 0, mon_cmd_trace, &mrun);
            uam_monitor_add_command(mon, "mmio-rule", "RULE[,space=NAME]",
                                    "answer an unmodelled register (as --mmio-rule; not input)",
                                    UAM_MONITOR_STOPPED_ONLY | UAM_MONITOR_CHANGES,
                                    mon_cmd_mmio_rule, &mrun);
        }
        if (why == UAM_STOP_NONE && mon && (monitor_wait || monitor_hold) && !reachable) {
            fprintf(stderr, "uam-run: --monitor-wait and --monitor-hold need a way in: --monitor "
                    "SPEC, or --console stdio-raw on a terminal (Ctrl-A m)\n");
            why = UAM_STOP_ERROR;
        }
        if (why == UAM_STOP_NONE && mon && monitor_script) {
            char err[300];
            if (uam_monitor_run_script(mon, monitor_script, err, sizeof(err)) != UAM_OK) {
                fprintf(stderr, "uam-run: --monitor-script %s\n", err);
                why = UAM_STOP_ERROR;
            }
        }
        if (why == UAM_STOP_NONE && mon && !reachable && !gdb_port
            && uam_monitor_starts_stopped(mon)) {
            fprintf(stderr, "uam-run: --monitor-script leaves the machine stopped, and nothing can "
                    "reach the monitor to let it go on: add --monitor SPEC\n");
            why = UAM_STOP_ERROR;
        }
        if (why == UAM_STOP_NONE && mon && !monitor_asked && !monitor_log && !reachable) {
            uam_monitor_destroy(mon);   /* nothing can reach it */
            mon = NULL;
        }
        if (!mon && monitor_asked && why == UAM_STOP_NONE) {
            fprintf(stderr, "uam-run: cannot create the monitor\n");
            why = UAM_STOP_ERROR;
        }
    }
    bool monitor_failed = why == UAM_STOP_ERROR || !input_fits(input, input_path);
    /* --record: every live stream a device took is recorded from here; the console's spec
     * named if it is scripted. --replay: the log's input enters from here, at its times. */
    const uam_record_start rec_start = load_snap ? UAM_RECORD_RESTORED : UAM_RECORD_POWER_ON;
    if (recorder && !monitor_failed) {
        uam_recorder_script_spec(recorder, &console->backend, console_spec);   /* if scripted */
        if (input && !input_is_tool(input_path))
            uam_recorder_script_spec(recorder, &input->backend, input_path);
        uam_recorder_watch_all(recorder);
        if (uam_recorder_begin(recorder, rec_start) != UAM_OK) {
            fprintf(stderr, "uam-run: --record %s: cannot begin the recording\n", record_path);
            monitor_failed = true;
        }
    }
    if (replayer && !monitor_failed) {
        char rwhy[600];
        if (uam_replayer_begin(replayer, rec_start, rwhy, sizeof(rwhy)) != UAM_OK) {
            fprintf(stderr, "uam-run: --replay %s: refused: %s\n", replay_path, rwhy);
            monitor_failed = true;
        }
    }
    uam_chardev_hold(console, false);   /* the machine is set up: input may flow */
    /* Fuzzing takes no live input on one machine as on a board of several (fuzz_world_setup):
     * a stream a device took that the host feeds as the run goes (a console on stdio, a pty
     * or a socket, a --nic) would reach the machine outside the fuzz input and the snapshot.
     * Scripted input (string:, script:, file:,in=, --input FILE) is part of the run. Checked
     * once the console is no longer held (a held stream is not live). */
    if (!monitor_failed && (fuzzing || fuzz_replay || fuzz_snapshot)
        && uam_world_require(w, UAM_NEED_DETERMINISTIC, "fuzzing") != UAM_OK) {
        fprintf(stderr, "uam-run: %s: live input is refused, and whatever else does not "
                "repeat (the fit: line above names it): a fuzz run's input is the fuzz input and what is scripted (--console "
                "null, stdout, file:PATH, string:..., script:FILE; --input FILE)\n",
                fuzzing || fuzz_replay ? "fuzzing" : "--fuzz-snapshot");
        monitor_failed = true;
    }
    if (!monitor_failed)
        uam_input_hold(input, false);   /* the script begins */
    struct timespec run_t0, run_t1;
    const uint64_t run_icount0 = uam_machine_icount(m);
    clock_gettime(CLOCK_MONOTONIC, &run_t0);
    if (monitor_failed) {
        /* the monitor could not be set up: rc 2, below */
    } else if (fuzzing) {
        rc = run_fuzz(m, &fz, cov_blocks, fuzz_input, mmio_input, fuzz_replay, cov_out,
                      cov_map_size, stats, &xs, es, &rt);
    } else if (gdb_port) {
        why = run_gdb(m, gdb_port, mon, max_insns);
    } else if (mon) {
        why = uam_monitor_serve(mon, max_insns);
    } else {
        why = uam_machine_run(m, max_insns);
    }
    uam_monitor_destroy(mon);
    mon = NULL;
    clock_gettime(CLOCK_MONOTONIC, &run_t1);
    fflush(stdout);

    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    g_machine = NULL;
    /* A recording SIGINT or SIGTERM stopped where host timing left the machine: read no more
     * input and run on to the tick after the latest any hart showed, where its replay ends
     * in the same state (record.h, uam_recorder_stop_input). */
    bool signalled = false;
    if (recorder && !monitor_failed && why == UAM_STOP_REQUEST
        && uam_machine_stop_status(m) == 130 && uam_recorder_stop_input(recorder) == UAM_OK) {
        const uint64_t saved = uam_machine_max_time(m);
        signalled = true;
        uam_machine_cancel_stop(m);   /* the signal's stop and status taken back: they are */
        uam_machine_set_stop_status(m, status_before);   /* the state's, and the replay's */
        uam_machine_set_max_time(m, uam_clock_now(uam_machine_clock(m)) + 1);
        why = uam_machine_run(m, 0);
        uam_machine_set_max_time(m, saved);
    }

    /* --link-stop-at: wait until every emulation on the hub stands at that time; the
     * snapshot saved below is then one state of them all. */
    bool link_stopped = false;
    if (!fuzzing && have_link_stop && why == UAM_STOP_TIME_LIMIT
        && (uam_clock_now(uam_machine_clock(m)) >= link_stop_tick
            /* short of it, before an instruction that would end past it (a cost table) */
            || uam_machine_max_time(m) == link_stop_tick)) {
        link_stopped = true;
        for (unsigned k = 0; k < n_link_nodes; k++)
            link_stopped &= uam_link_node_barrier(link_nodes[k],
                ps_to_units(link_stop_ps, uam_link_node_unit_hz(link_nodes[k])));
    }
    bool link_lost = false;
    for (unsigned k = 0; k < n_link_nodes; k++)
        link_lost |= uam_link_node_lost(link_nodes[k]);

    switch (fuzzing ? UAM_STOP_NONE : link_lost ? UAM_STOP_ERROR : why) {
    case UAM_STOP_NONE:
        break;   /* fuzzing: rc is the harness's */
    case UAM_STOP_REQUEST:
    case UAM_STOP_HALT:
        /* Pass the firmware's status through when it fits the 1..123 range. */
        if (uam_machine_stop_status(m) == 0)
            rc = 0;
        else if (uam_machine_stop_status(m) == 130)
            rc = 130;
        else if (uam_machine_stop_status(m) > 0 && uam_machine_stop_status(m) < 124)
            rc = (int)uam_machine_stop_status(m);
        else
            rc = 1;
        break;
    case UAM_STOP_INSN_LIMIT:
    case UAM_STOP_TIME_LIMIT: rc = link_stopped ? 0 : 124; break;
    case UAM_STOP_DEADLOCK:   rc = 125; break;
    case UAM_STOP_LIVELOCK:   rc = 128; break;
    case UAM_STOP_DEBUG:
    case UAM_STOP_HOOK:       rc = 127; break;
    case UAM_STOP_GUARD:      rc = 129; break;
    case UAM_STOP_UNMAPPED:   rc = 131; break;
    default:                  rc = link_lost ? 132 : 126; break;
    }
    if (signalled)
        rc = 130;   /* the run went on to the tick the recording closes at (above) */
    if (link_lost)
        fprintf(stderr, "uam-run: the link hub went away\n");
    if ((recorder || replayer) && !monitor_failed)
        rc = record_report(recorder, replayer, record_path, replay_path, w, rc);
    if (monitor_failed)
        rc = 2;

    if (!fuzzing && why == UAM_STOP_GUARD && uam_machine_guard_last_hit(m)) {
        char line[320];
        uam_guard_hit_format(uam_machine_guard_last_hit(m), line, sizeof(line));
        fprintf(stderr, "uam-run: %s\n", line);
    }

    if (!fuzzing && why == UAM_STOP_UNMAPPED && su && su->hit) {
        fprintf(stderr, "uam-run: unmapped %s of %u bytes at 0x%llx", su->is_write ? "write" : "read",
                su->size, (unsigned long long)su->addr);
        if (su->is_write)
            fprintf(stderr, ": 0x%llx", (unsigned long long)su->val);
        if (su->at_ok)
            fprintf(stderr, " by %s pc 0x%llx (icount %llu)", su->at.hart ? su->at.hart : "?",
                    (unsigned long long)su->at.pc, (unsigned long long)su->at.icount);
        fprintf(stderr, ": nothing decodes it; the access did not happen\n");
    }
    uam_rule_stop rstop;
    if (!fuzzing && why == UAM_STOP_HOOK && rules && uam_rules_last_stop(rules, &rstop)) {
        char tag[UAM_NAME_MAX + 4] = "";
        if (rstop.cpu)
            snprintf(tag, sizeof(tag), ", %s",
                     uam_brick_name(uam_hart_brick(uam_machine_hart(m, rstop.cpu))));
        fprintf(stderr, "uam-run: rule %s stopped the run at 0x%llx (icount %llu%s)\n", rstop.name,
                (unsigned long long)rstop.pc, (unsigned long long)rstop.icount, tag);
    }
    uam_rule_info rinfo;
    for (size_t i = 0; rules && uam_rules_get(rules, i, &rinfo); i++)
        if (rinfo.failed)
            fprintf(stderr, "uam-run: rule %s: %llu of its conditions and actions could not be "
                    "carried out (-v names the first)\n", rinfo.name,
                    (unsigned long long)rinfo.failed);
    if (!fuzzing && !monitor_failed) {
        char tag[UAM_NAME_MAX + 4];
        const uint64_t at = stop_pc(m, why, tag, sizeof(tag));
        fprintf(stderr, "uam-run: %s (status %lld) at pc=0x%llx after %llu instructions%s\n",
                uam_stop_reason_str(why), (long long)uam_machine_stop_status(m),
                (unsigned long long)at, (unsigned long long)uam_machine_icount(m), tag);
    }
    if (!fuzzing && history)
        print_history(m, uam_hart_trace_out(uam_machine_default_hart(m)));
    if (!fuzzing && backtrace)
        print_backtrace(m, uam_hart_trace_out(uam_machine_default_hart(m)));
    if (!fuzzing)
        rtrace_finish(&rt);
    if (stats) {
        uam_exec_stats sum;
        uam_machine_get_stats(m, &sum);
        const uam_exec_stats *s = &sum;
        fprintf(stderr,
                "stats: blocks translated=%llu executed=%llu exceptions=%llu interrupts=%llu "
                "resets=%llu idle ticks=%llu virtual time=%llu\n",
                (unsigned long long)s->blocks_translated, (unsigned long long)s->blocks_executed,
                (unsigned long long)s->exceptions, (unsigned long long)s->interrupts,
                (unsigned long long)s->resets, (unsigned long long)s->idle_ticks,
                (unsigned long long)uam_clock_now(uam_machine_clock(m)));
        fprintf(stderr, "stats: blocks native=%llu (chained=%llu) interp=%llu  compiled=%llu "
                "interp-marked=%llu\n",
                (unsigned long long)s->blocks_native, (unsigned long long)s->blocks_chained,
                (unsigned long long)(s->blocks_executed - s->blocks_native),
                (unsigned long long)s->blocks_compiled, (unsigned long long)s->blocks_interp);
        const double secs = (double)(run_t1.tv_sec - run_t0.tv_sec)
                          + (double)(run_t1.tv_nsec - run_t0.tv_nsec) / 1e9;
        const uint64_t ran = uam_machine_icount(m) - run_icount0;
        fprintf(stderr, "stats: time=%.3fs instructions=%llu MIPS=%.1f translate=%.3fs "
                "ir ops lifted=%llu final=%llu code bytes=%llu\n",
                secs, (unsigned long long)ran, secs > 0 ? (double)ran / secs / 1e6 : 0.0,
                (double)s->translate_ns / 1e9, (unsigned long long)s->ir_ops_lifted,
                (unsigned long long)s->ir_ops_final, (unsigned long long)s->code_bytes);
        if (n_guards)
            fprintf(stderr, "stats: guard hits=%llu\n",
                    (unsigned long long)uam_machine_guard_hits(m));
        for (size_t i = 0; rules && uam_rules_get(rules, i, &rinfo); i++)
            fprintf(stderr, "stats: rule %s: arrivals=%llu fired=%llu failed=%llu\n", rinfo.name,
                    (unsigned long long)rinfo.arrivals, (unsigned long long)rinfo.fired,
                    (unsigned long long)rinfo.failed);
        if (s->blocks_compiled)
            fprintf(stderr, "stats: jit calls eval=%llu load=%llu store=%llu\n",
                    (unsigned long long)s->jit_eval_calls, (unsigned long long)s->jit_load_calls,
                    (unsigned long long)s->jit_store_calls);
        fprintf(stderr, "stats: translation changes=%llu blocks dropped=%llu data-tlb flushes=%llu "
                "fills=%llu link epochs=%llu\n",
                (unsigned long long)s->xlate_changes, (unsigned long long)s->blocks_dropped,
                (unsigned long long)s->dtlb_flushes, (unsigned long long)s->jit_dtlb_fills,
                (unsigned long long)s->jit_epochs);
        fprintf(stderr, "stats: xlate switches=%llu full=%llu pages=%llu pages-code=%llu "
                "pages-unbounded=%llu isa-walks=%llu dtlb-page-drops=%llu dtlb-kept=%llu\n",
                (unsigned long long)s->xlate_switches, (unsigned long long)s->xlate_full,
                (unsigned long long)s->xlate_page_calls, (unsigned long long)s->xlate_page_code,
                (unsigned long long)s->xlate_page_unbounded, (unsigned long long)s->isa_walks,
                (unsigned long long)s->dtlb_page_drops, (unsigned long long)s->dtlb_kept);
        fprintf(stderr, "stats: tcache remaps-held=%llu remaps-failed=%llu dropped-key=%llu "
                "dropped-code=%llu replaced=%llu flushes=%llu full-flushes=%llu max-blocks=%llu\n",
                (unsigned long long)s->remaps_held, (unsigned long long)s->remaps_failed,
                (unsigned long long)s->blocks_dropped_key, (unsigned long long)s->blocks_dropped_code,
                (unsigned long long)s->blocks_replaced, (unsigned long long)s->tcache_flushes,
                (unsigned long long)s->tcache_full_flushes, (unsigned long long)s->tcache_max_blocks);
        if (s->blocks_compiled)
            fprintf(stderr, "stats: links epochs-xlate=%llu epochs-tc=%llu epochs-key=%llu "
                    "unlinks=%llu links=%llu slot-links=%llu dtlb-handoffs=%llu "
                    "arena-flushes=%llu\n",
                    (unsigned long long)s->jit_epochs_xlate, (unsigned long long)s->jit_epochs_tc,
                    (unsigned long long)s->jit_epochs_key, (unsigned long long)s->jit_unlinks,
                    (unsigned long long)s->jit_links, (unsigned long long)s->jit_slot_links,
                    (unsigned long long)s->jit_dtlb_handoffs,
                    (unsigned long long)s->jit_arena_flushes);
        if (mmio_input)
            fprintf(stderr, "stats: mmio input used=%zu of %zu bytes\n",
                    uam_mmio_input_pos(mmio_input), mmio_input_len);
        if (cov_map) {
            uint64_t hit = 0;
            for (uint64_t i = 0; i < cov_map_size; i++)
                hit += cov_map[i] != 0;
            fprintf(stderr, "stats: coverage map=%llu bytes, buckets hit=%llu\n",
                    (unsigned long long)cov_map_size, (unsigned long long)hit);
        }
        /* A hart on a clock of its own (-o clock=unit, a board's cycle clock): its time. */
        for (unsigned i = 0, n = uam_machine_ncpus(m); i < n; i++) {
            uam_hart *h = uam_machine_hart(m, i);
            if (uam_hart_clock(h) != uam_machine_clock(m))
                fprintf(stderr, "stats: hart %u cycles=%llu idle cycles=%llu\n", i,
                        (unsigned long long)uam_hart_cycles(h),
                        (unsigned long long)uam_hart_idle_cycles(h));
        }
        if (!fuzzing)
            print_helper_calls(m);
    }
    if (cov_out && !fuzzing) {
        FILE *f = fopen(cov_out, "wb");
        bool ok = f && fwrite(cov_map, 1, cov_map_size, f) == cov_map_size;
        if (f && fclose(f) != 0)
            ok = false;
        if (!ok) {
            fprintf(stderr, "uam-run: cannot write the coverage map to %s\n", cov_out);
            if (rc == 0)
                rc = 2;
        }
    }
    if (dump)
        dump_harts(m, stderr);
    for (unsigned i = 0; i < n_mem_dumps && !fuzzing; i++)
        if (!dump_memory(&mem_where[i], &mem_dumps[i]) && rc == 0)
            rc = 2;
    if (state_digest && !fuzzing) {
        uam_snapshot *ds = NULL;
        if (uam_snapshot_take(m, &ds) == UAM_OK) {
            fprintf(stderr, "uam-run: state digest %016llx\n",
                    (unsigned long long)uam_snapshot_digest(ds));
            uam_snapshot_free(ds);
        } else {
            fprintf(stderr, "uam-run: no state digest: the machine cannot be snapshotted\n");
            if (rc == 0)
                rc = 2;
        }
    }
    if (save_snap && !have_snap_at && !monitor_failed) {
        if (why == UAM_STOP_ERROR || why == UAM_STOP_FAULT_LOOP)
            fprintf(stderr, "uam-run: not saving a snapshot after an internal error\n");
        else if (uam_machine_save_snapshot(m, save_snap) == UAM_OK)
            fprintf(stderr, "uam-run: snapshot saved to %s\n", save_snap);
        else {
            fprintf(stderr, "uam-run: saving a snapshot to %s failed\n", save_snap);
            if (rc == 0)
                rc = 2;
        }
    }
    if (have_snap_at && !snap_hook.done)
        fprintf(stderr, "uam-run: --snapshot-at 0x%llx was never reached; no snapshot saved\n",
                (unsigned long long)snap_at_pc);

    for (size_t e = 0; e < es->n; e++)
        if (es->ext[e]->finish)
            rc = es->ext[e]->finish(es->st[e], m, fuzzing, rc);

    uam_host_destroy(host);  /* detach from the executor before it goes away */
    host = NULL;
out_world:
    /* --audio digest: what the board presented, one line. */
    {
        uint64_t chunks, frames, running;
        if (audio && uam_audio_digest_get(audio, &chunks, &frames, &running))
            fprintf(stderr, "uam-run: audio: %llu chunks, %llu sample frames, digest "
                    "0x%016llx\n", (unsigned long long)chunks, (unsigned long long)frames,
                    (unsigned long long)running);
    }
    /* --video digest: what the board presented, one line. */
    {
        uint64_t frames, running;
        if (video && uam_video_digest_get(video, &frames, &running))
            fprintf(stderr, "uam-run: video: %llu frames, digest 0x%016llx\n",
                    (unsigned long long)frames, (unsigned long long)running);
    }
    /* --gfx digest: the calls written, without the stream's closing record, one line. */
    {
        uint64_t bytes, digest;
        if (gfx && uam_gfx_sink_digest_get(gfx, &bytes, &digest))
            fprintf(stderr, "uam-run: gfx: %llu bytes, digest 0x%016llx\n",
                    (unsigned long long)bytes, (unsigned long long)digest);
    }
    /* The --link nodes outlive the world (its backends sit on them), but their timers are
     * on the machine's clock, which goes with it: off the clock first. */
    for (unsigned k = 0; k < n_link_nodes; k++)
        uam_link_node_clear_clock(link_nodes[k]);
    uam_world_free(w);   /* the traces with it, then the console and the network ports */
    world_done(&wo);     /* a world of several machines: what its traces wrote to */
out_host:
    uam_symtab_free(g_bt.tab);
    g_bt = (bt_syms){ 0 };
    uam_host_destroy(host);
    for (unsigned k = 0; k < n_link_nodes; k++)
        uam_link_node_destroy(link_nodes[k]);   /* after the world: its backends sit on them */
    uam_mmio_input_free(mmio_input);   /* after the machine: its rules read it */
    free(mmio_input_data);
    free(cov_map);   /* after the machine: the hart pointed at it */
    free(uart_input_spec);
    free(log_pcs.pc);
    free(log_pcs.hart);
    free(log_pc_regs_text);
    free(break_pcs.pc);
    free(break_pcs.hart);
    free(log_pcs.mach);
    free(break_pcs.mach);
    free_kept();
    free_machs();
    free(syms.r);
    syms = (sym_refs){ 0 };
    free(log_hits);   /* after the machine: the log hooks counted into it */
    free(rule_args);
    free(plug_args);
    free(su);         /* after the machine: it was the bus's unmapped device */
    if (mrun.own_fp)
        fclose(mrun.own_fp);   /* a monitor's "trace file" */
    if (monitor_log_fp && fclose(monitor_log_fp) != 0 && rc == 0) {
        fprintf(stderr, "uam-run: writing --monitor-log %s failed\n", monitor_log);
        rc = 2;
    }
    if (trace_fp && fclose(trace_fp) != 0 && rc == 0) {
        fprintf(stderr, "uam-run: writing --trace-file %s failed\n", trace_file);
        rc = 2;
    }
    return rc;
}

int uam_run_main_ext(int argc, char **argv, const uam_runner_ext *const *exts, size_t n_exts)
{
    enum { MAX_EXTS = 16 };
    void *st[MAX_EXTS] = { 0 };
    if (n_exts > MAX_EXTS) {
        fprintf(stderr, "uam-run: at most %d runner extensions\n", MAX_EXTS);
        return 2;
    }
    for (size_t i = 0; i < n_exts; i++) {
        if (exts[i]->create && !(st[i] = exts[i]->create())) {
            fprintf(stderr, "uam-run: cannot set up extension %s\n", exts[i]->name);
            while (i--)
                if (exts[i]->destroy)
                    exts[i]->destroy(st[i]);
            return 2;
        }
    }
    g_exts = exts;
    g_n_exts = n_exts;
    ext_set es = { .ext = exts, .st = st, .n = n_exts };
    int rc = run_main(argc, argv, &es);
    for (size_t i = 0; i < n_exts; i++)
        if (exts[i]->destroy)
            exts[i]->destroy(st[i]);
    g_exts = NULL;
    g_n_exts = 0;
    return rc;
}

int uam_run_main(int argc, char **argv)
{
    return uam_run_main_ext(argc, argv, uam_runner_stock_exts, uam_runner_n_stock_exts);
}
