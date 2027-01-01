/*
 * test_dma_view.c - A hart's own translation as the one who answers a device
 * (uam_hart_offer_dma_map, uam/dma_map.h, REDESIGN 26.4), on every ISA that offers it.
 *
 *   - the view against the hart's own accesses, page by page: random tables, TLBs and
 *     protection units (view/view_*.c), at every privilege; each answer, wherever in it, is
 *     where the hart's load or store at that privilege goes, and each miss is its exception,
 *     with its code; on the interpreter and the JIT
 *   - it is asked while the hart is somewhere else (another privilege, a handler), and
 *     changes nothing: the machine's digest, the count of table walks
 *   - tables edited without telling the hart are seen at once, and by a machine restored
 *     from a snapshot taken there
 *   - x86 addresses that are not canonical: a code of their own, the hart's
 *   - x86 in system-management mode; a transfer through uam_dma_move
 *   - what is refused: the ISAs without a view, a name, a privilege, a device of another
 *     machine, an offer after sealing
 *
 *   test_dma_view [ROUNDS [SEED]]
 *   test_dma_view bench [RUNS]     not a test: what a transfer and a question cost behind each view,
 *                                  beside a plain table of pages (on a quiet host)
 */
#include <inttypes.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "view/view.h"
#include "uam/isa/avr.h"
#include "uam/isa/m6502.h"
#include "uam/isa/mcs51.h"
#include "uam/isa/pic.h"
#include "uam/isa/ppc.h"
#include "uam/isa/riscv.h"
#include "uam/isa/spu.h"
#include "uam/isa/x86.h"
#include "uam/isa/xtensa.h"
#include "uam/isa/z80.h"
#include "uam/snapshot.h"
#include "uam/world.h"

#include "../../isa/x86/x86.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond) && n_failed++ < 40) {                                  \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

/* ---- the log --------------------------------------------------------------------------- */

static char  log_text[4096];
static FILE *log_file;
static int   saved_stderr = -1;

static void log_capture(void)
{
    fflush(stderr);
    log_file = tmpfile();
    saved_stderr = dup(2);
    dup2(fileno(log_file), 2);
}

static void log_release(void)
{
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    log_text[fread(log_text, 1, sizeof(log_text) - 1, log_file)] = 0;
    fclose(log_file);
}

/* ---- what the ISAs' files use ------------------------------------------------------------- */

static uint64_t seed;
uint32_t view_rnd(uint32_t n)
{
    seed ^= seed >> 12; seed ^= seed << 25; seed ^= seed >> 27;
    return n ? (uint32_t)((seed * 0x2545F4914F6CDD1DULL >> 32) % n) : 0;
}

void view_put(uam_cpu *cpu, uint64_t pa, unsigned size, uint64_t v)
{
    uint8_t b[8];
    const bool big = uam_hart_big_endian(uam_cpu_hart(cpu));
    for (unsigned i = 0; i < size; i++)
        b[i] = (uint8_t)(v >> 8 * (big ? size - 1 - i : i));
    if (uam_space_load_bytes(uam_hart_space(uam_cpu_hart(cpu)), pa, b, size) != UAM_OK)
        abort();
}

uint64_t view_get(uam_cpu *cpu, uint64_t pa, unsigned size)
{
    uint8_t b[8] = { 0 };
    const bool big = uam_hart_big_endian(uam_cpu_hart(cpu));
    uint64_t v = 0;
    if (uam_space_peek_bytes(uam_hart_space(uam_cpu_hart(cpu)), pa, b, size) != UAM_OK)
        abort();
    for (unsigned i = 0; i < size; i++)
        v |= (uint64_t)b[i] << 8 * (big ? size - 1 - i : i);
    return v;
}

/* ---- a hart, its views, and a device behind each ------------------------------------------- */

typedef struct mover {
    uam_device           dev;
    uam_port_dma_map_ref map;
} mover;

static const uam_device_ops mover_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-mover", .flags = UAM_BRICK_STATELESS },
};

typedef struct rig {
    const view_isa *v;
    uam_machine    *m;
    uam_hart       *h;
    uam_cpu        *cpu;
    mover          *dev[4];     /* by the ISA's privileges */
} rig;

static mover *mover_new(uam_machine *m, const char *name)
{
    mover *d = uam_device_new(m, name, sizeof(*d), &mover_ops);
    if (!d)
        exit(1);
    uam_port_need_dma_map(&d->dev.brick, "map", &d->map, 0);
    return d;
}

static struct { unsigned n; uam_exception e; } raised;
static uam_hook_action on_exc(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    (void)ctx; (void)cpu;
    raised.n++;
    raised.e = *e;
    return UAM_HOOK_STOP;
}

static rig rig_new(const view_isa *v, bool jit)
{
    rig r = { .v = v, .m = tm_new(v->isa) };
    if (!r.m)
        exit(1);
    r.h = uam_machine_hart(r.m, 0);
    r.cpu = uam_machine_cpu(r.m, 0);
    CHECK(uam_space_map_ram(uam_machine_space(r.m), "ram", 0, VIEW_RAM) == UAM_OK, "%s: RAM", v->name);
    if (v->prepare)
        v->prepare(r.m);
    for (unsigned i = 0; i < v->n_privs; i++) {
        char dev[16], end[16];
        snprintf(dev, sizeof(dev), "disk%u", i);
        snprintf(end, sizeof(end), "view%u", i);
        r.dev[i] = mover_new(r.m, dev);
        CHECK(uam_hart_offer_dma_map(r.h, end, v->privs[i]) == UAM_OK, "%s: offer %u", v->name, i);
        CHECK(uam_port_join(uam_port_of(&r.dev[i]->dev.brick, "map"), uam_port_of(uam_hart_brick(r.h), end)) == UAM_OK,
              "%s: join %u", v->name, i);
    }
    if (v->kept)
        CHECK(uam_hart_set_caches(r.h, UAM_CACHES_KEPT) == UAM_OK, "%s: kept", v->name);
    tm_seal_at(r.m, VIEW_CODE);
    static uint32_t words[(VIEW_RAM - VIEW_DATA) / 4];
    for (uint32_t i = 0; i < UAM_ARRAY_LEN(words); i++) {
        const uint32_t w = view_word(VIEW_DATA + 4 * i);
        words[i] = uam_hart_big_endian(r.h) ? __builtin_bswap32(w) : w;
    }
    CHECK(uam_space_load_bytes(uam_machine_space(r.m), VIEW_DATA, words, sizeof(words)) == UAM_OK, "%s: fill", v->name);
    v->setup(r.cpu, v);
    CHECK(uam_machine_set_jit(r.m, jit) == jit, "%s: the JIT", v->name);
    CHECK(uam_hart_add_exc_hook(r.h, on_exc, NULL) >= 0, "%s: observe", v->name);
    return r;
}

static uint64_t digest(const rig *r)
{
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(r->m, &s) == UAM_OK, "%s: take", r->v->name);
    const uint64_t d = s ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    return d;
}

static bool ask(const rig *r, unsigned i, uint64_t va, uint32_t len, bool write, uam_dma_answer *a)
{
    *a = (uam_dma_answer){ 0 };
    return uam_port_call_dma_map(&r->dev[i]->map, &(uam_dma_ask){ .addr = va, .len = len, .write = write }, a);
}

static struct { unsigned found, missed, codes; } seen;

/* The hart's own access at va, at the privilege of view i: it goes where the view says. */
static void compare(const rig *r, unsigned i, bool write, uint64_t va, bool found, uint64_t paddr, uint32_t fault,
                    const char *when)
{
    const view_isa *v = r->v;
    const uint32_t value = 0x5A000000u ^ view_rnd(1u << 24);
    v->enter(r->cpu, v->privs[i], write, va, value);
    uam_hart_set_pc(r->h, VIEW_CODE);
    uam_hart_flush(r->h);   /* (the code was written from outside for this access) */
    raised.n = 0;
    const uam_stop_reason why = uam_machine_run(r->m, 40);
    const uint32_t got = write ? 0 : v->loaded(r->cpu);
    if (!found) {
        CHECK(why == UAM_STOP_EXC_HOOK && raised.e.kind == (write ? UAM_EXC_STORE_XLATE : UAM_EXC_LOAD_XLATE)
              && raised.e.cause == fault && (uint32_t)raised.e.tval == (uint32_t)va,
              "%s, %s, view %u, %s 0x%" PRIx64 ": a miss of code 0x%x; the hart: %s, kind %d cause 0x%" PRIx64, v->name,
              when, i, write ? "store" : "load", va, fault, uam_stop_reason_str(why), (int)raised.e.kind, raised.e.cause);
        return;
    }
    uint8_t there[4];
    if (uam_space_peek_bytes(uam_machine_space(r->m), paddr, there, 4) != UAM_OK) {   /* no memory there */
        CHECK(why == UAM_STOP_EXC_HOOK && raised.e.kind == (write ? UAM_EXC_STORE_FAULT : UAM_EXC_LOAD_FAULT),
              "%s, %s, view %u, %s 0x%" PRIx64 ": 0x%" PRIx64 ", where nothing is; the hart: %s, kind %d", v->name, when, i,
              write ? "store" : "load", va, paddr, uam_stop_reason_str(why), (int)raised.e.kind);
        return;
    }
    CHECK(why == UAM_STOP_INSN_LIMIT && !raised.n, "%s, %s, view %u, %s 0x%" PRIx64 ": 0x%" PRIx64
          "; the hart: %s, kind %d cause 0x%" PRIx64, v->name, when, i, write ? "store" : "load", va, paddr,
          uam_stop_reason_str(why), (int)raised.e.kind, raised.e.cause);
    if (why != UAM_STOP_INSN_LIMIT)
        return;
    if (write) {
        CHECK((uint32_t)view_get(r->cpu, paddr, 4) == value, "%s, %s, view %u: a store to 0x%" PRIx64 " is not at 0x%"
              PRIx64, v->name, when, i, va, paddr);
        view_put(r->cpu, paddr, 4, view_word(paddr));
    } else {
        CHECK(got == view_word(paddr), "%s, %s, view %u: a load of 0x%" PRIx64 " came from 0x%x, not 0x%" PRIx64, v->name,
              when, i, va, got ^ 0xA5000000u, paddr);
    }
}

static void test_isa(const view_isa *v, bool jit, unsigned rounds)
{
    rig r = rig_new(v, jit);
    memset(&seen, 0, sizeof(seen));
    for (unsigned round = 0; round < rounds; round++) {
        v->shuffle(r.cpu);
        for (unsigned k = 0; k < 60; k++) {
            const unsigned i = view_rnd(v->n_privs);
            const uint64_t va = v->pick();
            const bool write = view_rnd(2);
            const uint32_t len = 4 + (view_chance(3) ? 0x1000000 : view_rnd(3) * 0x1800);
            uam_dma_answer a, b;
            if (view_chance(2))
                v->elsewhere(r.cpu, v->privs[i]);
            const uint64_t walks = r.cpu->isa_walks, was = k ? 0 : digest(&r);
            const bool found = ask(&r, i, va, len, write, &a);
            CHECK(ask(&r, i, va, len, write, &b) == found && !memcmp(&a, &b, sizeof(a)), "%s: asked twice", v->name);
            CHECK(r.cpu->isa_walks == walks && (k || digest(&r) == was), "%s: a question changed something", v->name);
            CHECK(!found || (a.len >= 4 && a.len <= len), "%s: %u bytes of %u", v->name, a.len, len);
            seen.found += found;
            seen.missed += !found;
            /* the last word it holds for, or one between */
            const uint32_t on = !found || view_chance(3) ? 0 : view_chance(2) ? (a.len - 4) & ~3u : view_rnd(a.len / 4) * 4;
            compare(&r, i, write, va + on, found, a.paddr + on, a.fault, jit ? "JIT" : "interpreter");
        }
    }
    CHECK(seen.found > rounds * 2 && seen.missed > (v == &view_mips_fixed || v == &view_xtensa ? rounds / 2 : rounds * 6),
          "%s: %u found, %u missed", v->name, seen.found, seen.missed);

    /* Tables edited, the hart not told: the view has them now, also on a machine a snapshot
     * is restored on, whose hart kept nothing. */
    for (unsigned round = 0; v->edit && round < 6; round++) {
        uint64_t va[24];
        bool found[24];
        uam_dma_answer a[24];
        v->shuffle(r.cpu);
        for (unsigned k = 0; k < 24; k++) {   /* the hart's caches are filled */
            va[k] = v->pick();
            const bool f = ask(&r, 0, va[k], 4, false, &a[k]);
            compare(&r, 0, false, va[k], f, a[k].paddr, a[k].fault, "before an edit");
        }
        v->edit(r.cpu);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(r.m, &s) == UAM_OK, "%s: take", v->name);
        for (unsigned k = 0; k < 24; k++)
            found[k] = ask(&r, 0, va[k], 4, false, &a[k]);
        rig q = rig_new(v, jit);
        CHECK(uam_snapshot_restore(q.m, s) == UAM_OK, "%s: restore: %s", v->name, uam_snapshot_error());
        for (unsigned k = 0; k < 24; k++) {
            uam_dma_answer b;
            CHECK(ask(&q, 0, va[k], 4, false, &b) == found[k] && !memcmp(&a[k], &b, sizeof(b)),
                  "%s: 0x%" PRIx64 " on the restored machine", v->name, va[k]);
            compare(&q, 0, false, va[k], found[k], a[k].paddr, a[k].fault, "restored after an edit");
        }
        uam_snapshot_free(s);
        tm_free(q.m);
    }
    tm_free(r.m);
}

/* ---- a transfer, and x86 in system-management mode ------------------------------------------------ */

static uam_status smm_status;
static uam_dma_miss smm_miss;
static void smm_timer(void *ctx)
{
    const rig *r = ctx;
    uint8_t b[16];
    smm_status = uam_dma_move(&r->dev[1]->map, uam_machine_space(r->m), &r->dev[1]->dev,
                              &(uam_dma_ask){ .addr = 0x40400000u, .len = 16 }, b, &smm_miss);
}

static void test_x86_smm(void)
{
    rig r = rig_new(&view_x86_64, false);
    x86_state *s = x86_st(r.cpu);
    uint8_t in[16], out[16];
    view_put(r.cpu, VIEW_TABLES + 0x1008, 8, 0x87);   /* 1 GiB at 0x40000000: the RAM */
    for (unsigned i = 0; i < 16; i++)
        in[i] = (uint8_t)(i * 7);
    const uam_dma_ask to = { .addr = 0x40400000u, .len = 16, .write = true };
    CHECK(uam_dma_move(&r.dev[1]->map, uam_machine_space(r.m), &r.dev[1]->dev, &to, in, NULL) == UAM_OK
          && uam_space_peek_bytes(uam_machine_space(r.m), 0x400000, out, 16) == UAM_OK && !memcmp(in, out, 16), "a transfer");
    view_x86_64.enter(r.cpu, 0, false, 0x40400000u, 0);
    uam_hart_set_pc(r.h, VIEW_CODE);
    s->in_smm = true;
    x86_update_priv(r.cpu);
    uam_timer timer;
    uam_timer_init(&timer, smm_timer, &r);
    uam_clock_arm(uam_machine_clock(r.m), &timer, 100);
    log_capture();
    const uam_stop_reason why = uam_machine_run(r.m, 1000);
    log_release();
    CHECK(why == UAM_STOP_ERROR && smm_status == UAM_ERR_XLATE && smm_miss.addr == 0x40400000u && !smm_miss.fault,
          "in SMM: %s, %s", uam_stop_reason_str(why), uam_status_str(smm_status));
    CHECK(!strcmp(log_text, "[error] machine: hart0:view1: asked for 0x40400000 while the hart (x86-64) is in a state "
                  "its translation cannot be told in\n"), "in SMM: the line: %s", log_text);
    s->in_smm = false;
    x86_update_priv(r.cpu);
    smm_timer(&r);
    CHECK(smm_status == UAM_OK, "out of it again");
    tm_free(r.m);
}

/* An address that is not canonical is a miss of its own code, whatever its low 48 bits are
 * mapped to; the code is the one the hart raises (compare, whose handler hook sees it). A
 * transfer from the lower half's end stops at the hole. */
static void test_x86_canonical(bool jit)
{
    static const uint64_t at[] = { UINT64_C(0x0000800000000000), UINT64_C(0xFFFF7FFFFFFFF000), UINT64_C(0x0001000040400000),
                                   UINT64_C(0x8000000040400000), UINT64_C(0xFFFE800000000000) };
    rig r = rig_new(&view_x86_64, jit);
    uam_dma_answer a;
    view_put(r.cpu, VIEW_TABLES + 0x1008, 8, 0x87);   /* 1 GiB at 0x40000000: the RAM */
    /* 1 GiB at either end of the hole, the RAM's start above it and its end below */
    view_put(r.cpu, VIEW_TABLES + 8 * 255, 8, (VIEW_TABLES + 0x1000) | 7);
    view_put(r.cpu, VIEW_TABLES + 8 * 256, 8, (VIEW_TABLES + 0x1000) | 7);
    view_put(r.cpu, VIEW_TABLES + 0x1000 + 8 * 511, 8, 0x87);
    for (unsigned i = 0; i < 2; i++)
        for (unsigned w = 0; w < 2; w++) {
            CHECK(ask(&r, i, 0x40400000u, 4, w, &a) && a.paddr == 0x400000, "view %u: what lies below the hole", i);
            compare(&r, i, w, 0x40400000u, true, 0x400000, 0, "canonical");
            for (unsigned k = 0; k < UAM_ARRAY_LEN(at); k++) {
                CHECK(!ask(&r, i, at[k], 4, w, &a) && a.fault == UAM_X86_MISS_NOT_CANONICAL, "view %u: 0x%" PRIx64
                      " is not canonical: code 0x%x", i, at[k], a.fault);
                compare(&r, i, w, at[k], false, 0, UAM_X86_MISS_NOT_CANONICAL, "not canonical");
            }
            CHECK(ask(&r, i, UINT64_C(0x00007FFFFFFFF800), 0x1000, w, &a) && a.len == 0x800 && a.paddr == 0x3FFFF800,
                  "view %u: the last bytes below the hole: %u at 0x%" PRIx64, i, a.len, a.paddr);
        }
    tm_free(r.m);
}

/* ---- refusals ---------------------------------------------------------------------------------------- */

static void refused_isa(const uam_isa *isa)
{
    uam_machine *m = tm_new(isa);
    char want[160];
    uam_hart *h = uam_machine_hart(m, 0);
    log_capture();
    const uam_status st = uam_hart_offer_dma_map(h, "dma-map", UAM_DMA_VIEW_SUPERVISOR);
    log_release();
    snprintf(want, sizeof(want), "[error] machine: hart0 (%s): offers no dma-map: its ISA translates no address\n", isa->name);
    CHECK(st == UAM_ERR_INVALID && !strcmp(log_text, want), "%s: %s: %s", isa->name, uam_status_str(st), log_text);
    for (unsigned i = 0; i < uam_brick_nports(uam_hart_brick(h)); i++)
        CHECK(strcmp(uam_port_name(uam_brick_port_at(uam_hart_brick(h), i)), "dma-map"), "%s: a port", isa->name);
    tm_free(m);
}

static void refused_priv(const uam_isa *isa, unsigned priv, const char *line)
{
    uam_machine *m = tm_new(isa);
    CHECK(uam_hart_offer_dma_map(uam_machine_hart(m, 0), "dma-map", priv) == UAM_OK, "%s: offered", isa->name);
    log_capture();
    const uam_status st = uam_world_seal(uam_machine_world(m));
    log_release();
    CHECK(st != UAM_OK && strstr(log_text, line), "%s: privilege 0x%x: %s: %s", isa->name, priv, uam_status_str(st), log_text);
    tm_free(m);
}

static void test_refusals(void)
{
    static const uam_isa *const none[] = { &uam_isa_rv32, &uam_isa_spu, &uam_isa_m6502, &uam_isa_z80, &uam_isa_avr,
                                           &uam_isa_pic, &uam_isa_mcs51 };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(none); i++)
        refused_isa(none[i]);
    refused_priv(&uam_isa_xtensa, UAM_DMA_VIEW_USER, "it offers its translation as dma-map at privilege 0x1 "
                 "(uam_hart_offer_dma_map), and xtensa has no 0x1 on this model");
    refused_priv(&uam_isa_ppc32, UAM_PPC_VIEW_DS | UAM_DMA_VIEW_USER, "privilege 0x101 (uam_hart_offer_dma_map), and "
                 "ppc32 has no 0x100 on this model");
    refused_priv(&uam_isa_x86_64, 4, "x86-64 has no 0x4 on this model");

    uam_machine *m = tm_new(view_arm.isa);
    uam_hart *h = uam_machine_hart(m, 0);
    log_capture();
    const uam_status bad = uam_hart_offer_dma_map(h, "no name", 0), null = uam_hart_offer_dma_map(h, NULL, 0),
                     first = uam_hart_offer_dma_map(h, "dma-map", 0), again = uam_hart_offer_dma_map(h, "dma-map", 1);
    log_release();
    CHECK(bad == UAM_ERR_INVALID && null == UAM_ERR_INVALID && first == UAM_OK && again == UAM_ERR_EXISTS, "names");
    CHECK(strstr(log_text, "hart0 (armv7): offering its translation as \"no name\": no port name\n")
          && strstr(log_text, "hart0 (armv7): offering dma-map: it has a port of that name\n"), "the lines: %s", log_text);
    tm_seal_at(m, 0);
    log_capture();
    const uam_status late = uam_hart_offer_dma_map(h, "later", 0);
    log_release();
    CHECK(late == UAM_ERR_SEALED && strstr(log_text, "hart0 (armv7): offering later: the world is sealed"), "late: %s", log_text);
    tm_free(m);

    /* a device of another machine: on threads or not, the two would be at different times */
    uam_world *w = uam_world_new();
    uam_machine *a = uam_machine_new(w, "a"), *b = uam_machine_new(w, "b");
    CHECK(uam_machine_add_harts(a, view_arm.isa, 1) == UAM_OK && uam_machine_add_harts(b, view_arm.isa, 1) == UAM_OK, "harts");
    mover_new(a, "disk0");
    CHECK(uam_hart_offer_dma_map(uam_machine_hart(b, 0), "dma-map", 0) == UAM_OK, "offered in b");
    log_capture();
    const uam_status joined = uam_port_join_named(a, "a/disk0:map", "b/hart0:dma-map"), sealed = uam_world_seal(w);
    log_release();
    CHECK(joined == UAM_OK && sealed != UAM_OK && strstr(log_text, "b/hart0:dma-map") && strstr(log_text, "a/disk0:map"),
          "across machines: %s, %s: %s", uam_status_str(joined), uam_status_str(sealed), log_text);
    uam_world_free(w);
}

/* ---- the costs ------------------------------------------------------------------------------------------ */

/* Pages of 4 KiB, no two of which follow each other. */
static bool table_map(void *ctx, const uam_dma_ask *what, uam_dma_answer *out)
{
    const uint8_t *frame = ctx;
    const uint32_t room = 0x1000 - (uint32_t)(what->addr & 0xFFF);
    out->paddr = VIEW_DATA + ((uint64_t)frame[what->addr >> 12 & 63] << 12) + (what->addr & 0xFFF);
    out->len = what->len < room ? what->len : room;
    return true;
}
static const uam_port_dma_map_ops table_ops = { table_map };

static double cost_ns(const rig *r, const uam_port_dma_map_ref *map, uint64_t va, uint32_t len, bool move)
{
    static uint8_t buf[128];
    struct timespec a, b;
    const unsigned n = 20000;
    const uam_dma_ask what = { .addr = va, .len = len };
    uam_dma_piece p[16];
    unsigned np;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (unsigned i = 0; i < n; i++)
        if ((move ? uam_dma_move(map, uam_machine_space(r->m), &r->dev[0]->dev, &what, buf, NULL)
                  : uam_dma_translate(map, &r->dev[0]->dev, &what, 1, p, 16, &np, NULL)) != UAM_OK)
            abort();
    clock_gettime(CLOCK_MONOTONIC, &b);
    return ((double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec)) / n;
}

static int by_value(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void bench(const view_isa *v, unsigned runs)
{
    static double ns[7][101];
    rig r = rig_new(v, false);
    uint64_t va;
    uint8_t frame[64];
    for (unsigned i = 0; i < 64; i++)
        frame[i] = (uint8_t)(i ^ 1);
    for (unsigned tries = 0;; tries++) {   /* four pages in a row that can be read */
        uam_dma_piece p[16];
        unsigned n;
        if (tries % 4096 == 0)
            v->shuffle(r.cpu);
        va = v->pick() & ~UINT64_C(0xFFF);
        if (uam_dma_translate(&r.dev[0]->map, &r.dev[0]->dev, &(uam_dma_ask){ .addr = va, .len = 0x4000 }, 1, p, 16, &n,
                              NULL) == UAM_OK && p[0].paddr + 0x4000 <= VIEW_RAM)
            break;
    }
    const uam_port_dma_map_ref open = { { 0 } }, table = { { .ops = &table_ops, .ctx = frame } };
    const uam_port_dma_map_ref *const map[2] = { &table, &r.dev[0]->map };
    for (unsigned k = 0; k < runs; k++) {
        ns[0][k] = cost_ns(&r, &open, VIEW_DATA, 128, true);
        for (unsigned w = 0; w < 2; w++) {
            ns[1 + w][k] = cost_ns(&r, map[w], va, 128, true);
            ns[3 + w][k] = cost_ns(&r, map[w], va, 0x1000, false);
            ns[5 + w][k] = cost_ns(&r, map[w], va, 0x4000, false);
        }
    }
    double m[7];
    for (unsigned w = 0; w < 7; w++) {
        qsort(ns[w], runs, sizeof(double), by_value);
        m[w] = ns[w][runs / 2];
    }
    printf("%-22s 128 bytes moved: open %5.1f, table %+5.1f, view %+6.1f ns;  each further page asked for: table %5.1f, "
           "view %6.1f ns\n", v->name, m[0], m[1] - m[0], m[2] - m[0], (m[5] - m[3]) / 3, (m[6] - m[4]) / 3);
    tm_free(r.m);
}

int main(int argc, char **argv)
{
    static const view_isa *const isas[] = {
        &view_arm, &view_mips, &view_mips_kept, &view_mips_fixed, &view_ppc, &view_ppc_kept, &view_ppc_booke, &view_ppc64,
        &view_x86_32, &view_x86_pae, &view_x86_64, &view_x86_64_kept, &view_avr32a, &view_avr32b, &view_xtensa,
    };
    seed = UINT64_C(0x9E3779B97F4A7C15);
    if (argc > 1 && !strcmp(argv[1], "bench")) {
        const unsigned runs = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 21;
        for (unsigned i = 0; i < UAM_ARRAY_LEN(isas); i++)
            bench(isas[i], runs < 1 ? 1 : runs > 101 ? 101 : runs);
        return 0;
    }
    const unsigned rounds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 6;
    if (argc > 2)
        seed = strtoull(argv[2], NULL, 0) | 1;
    for (unsigned i = 0; i < UAM_ARRAY_LEN(isas); i++)
        for (unsigned jit = 0; jit < 2; jit++) {
            const int before = n_failed;
            test_isa(isas[i], jit, rounds);
            if (n_failed != before)
                fprintf(stderr, "%s, %s: %d failed\n", isas[i]->name, jit ? "JIT" : "interpreter", n_failed - before);
        }
    test_x86_smm();
    test_x86_canonical(false);
    test_x86_canonical(true);
    test_refusals();
    printf("test_dma_view: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed != 0;
}
