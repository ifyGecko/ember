/*
 * mmio_rule.c - Per-register rules attached to an address space (uam/mmio_rule.h).
 *
 * An attached rule is a region of the space whose handler is a device of the rule's own,
 * never placed in the machine: the bus dispatches to it as to any device (byte order,
 * access sizes, partial writes, traces), and the machine keeps the rule in a list of its
 * own, resets it, saves it as a state part and frees it. Its log lines carry the tag
 * "mmio-stub", which the log readers (log_summary.py) know.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"
#include "uam/mmio_rule.h"

/* ---- rules -------------------------------------------------------------- */

static unsigned rule_width(const uam_mmio_rule *r) { return r->width ? r->width : 4; }

static void set_err(char *err, size_t errlen, const char *msg)
{
    if (err && errlen)
        snprintf(err, errlen, "%s", msg);
}

uam_status uam_mmio_rule_check(const uam_mmio_rule *r, char *err, size_t errlen)
{
    unsigned w = rule_width(r);
    if (w != 1 && w != 2 && w != 4 && w != 8) {
        set_err(err, errlen, "register width must be 1, 2, 4 or 8");
        return UAM_ERR_INVALID;
    }
    if (r->size == 0 || r->size % w) {
        set_err(err, errlen, "size must be a non-zero multiple of the register width");
        return UAM_ERR_INVALID;
    }
    if (r->addr % w) {
        set_err(err, errlen, "address must be aligned to the register width");
        return UAM_ERR_INVALID;
    }
    if (r->addr + r->size - 1 < r->addr) {
        set_err(err, errlen, "range wraps around the address space");
        return UAM_ERR_INVALID;
    }
    if (r->policy > UAM_MMIO_INPUT) {
        set_err(err, errlen, "unknown policy");
        return UAM_ERR_INVALID;
    }
    return UAM_OK;
}

/* Parse a C number filling the whole of [s, end). */
static bool parse_num(const char *s, const char *end, uint64_t *out)
{
    if (s == end)
        return false;
    char buf[32];
    size_t n = (size_t)(end - s);
    if (n >= sizeof(buf))
        return false;
    memcpy(buf, s, n);
    buf[n] = 0;
    char *e;
    unsigned long long v = strtoull(buf, &e, 0);
    if (*e || buf[0] == '-')
        return false;
    *out = v;
    return true;
}

static bool prefix(const char *s, const char *end, const char *word)
{
    size_t n = strlen(word);
    return (size_t)(end - s) >= n && !memcmp(s, word, n);
}

uam_status uam_mmio_rule_parse(const char *spec, uam_mmio_rule *out, char *err, size_t errlen)
{
    uam_mmio_rule r = { 0 };
    const char *eq = strchr(spec, '=');
    if (!eq) {
        set_err(err, errlen, "expected ADDR[+SIZE]=POLICY");
        return UAM_ERR_INVALID;
    }
    const char *plus = memchr(spec, '+', (size_t)(eq - spec));
    if (!parse_num(spec, plus ? plus : eq, &r.addr)) {
        set_err(err, errlen, "bad address");
        return UAM_ERR_INVALID;
    }
    bool have_size = plus != NULL;
    if (have_size && !parse_num(plus + 1, eq, &r.size)) {
        set_err(err, errlen, "bad size");
        return UAM_ERR_INVALID;
    }

    const char *p = eq + 1;
    const char *end = p + strcspn(p, ",");
    if (end - p == 4 && prefix(p, end, "zero"))
        r.policy = UAM_MMIO_ZERO;
    else if (end - p == 4 && prefix(p, end, "echo"))
        r.policy = UAM_MMIO_ECHO;
    else if (end - p == 5 && prefix(p, end, "fault"))
        r.policy = UAM_MMIO_FAULT;
    else if (end - p == 5 && prefix(p, end, "input"))
        r.policy = UAM_MMIO_INPUT;
    else if (prefix(p, end, "fixed:")) {
        r.policy = UAM_MMIO_FIXED;
        if (!parse_num(p + 6, end, &r.value)) {
            set_err(err, errlen, "bad fixed value (fixed:VALUE)");
            return UAM_ERR_INVALID;
        }
    } else {
        set_err(err, errlen, "policy must be zero, echo, fixed:VALUE, fault or input");
        return UAM_ERR_INVALID;
    }

    while (*end == ',') {
        p = end + 1;
        end = p + strcspn(p, ",");
        uint64_t v;
        const char *val = memchr(p, '=', (size_t)(end - p));
        if (!val || !parse_num(val + 1, end, &v)) {
            set_err(err, errlen, "bad modifier (width=N, set=MASK, clear=MASK)");
            return UAM_ERR_INVALID;
        }
        size_t klen = (size_t)(val - p);
        if (klen == 5 && !memcmp(p, "width", 5))
            r.width = (unsigned)v;
        else if (klen == 3 && !memcmp(p, "set", 3))
            r.set = v;
        else if (klen == 5 && !memcmp(p, "clear", 5))
            r.clear = v;
        else {
            set_err(err, errlen, "unknown modifier (width=N, set=MASK, clear=MASK)");
            return UAM_ERR_INVALID;
        }
    }
    if (r.width > 8) {
        set_err(err, errlen, "register width must be 1, 2, 4 or 8");
        return UAM_ERR_INVALID;
    }
    if (!have_size)
        r.size = rule_width(&r);
    uam_status st = uam_mmio_rule_check(&r, err, errlen);
    if (st == UAM_OK)
        *out = r;
    return st;
}

void uam_mmio_rule_describe(const uam_mmio_rule *r, char *buf, size_t len)
{
    static const char *const names[] = { "zero", "echo", "fixed", "fault", "input" };
    int n = r->policy == UAM_MMIO_FIXED
          ? snprintf(buf, len, "fixed 0x%llx", (unsigned long long)r->value)
          : snprintf(buf, len, "%s", r->policy <= UAM_MMIO_INPUT ? names[r->policy] : "?");
    if (n < 0 || (size_t)n >= len)
        return;
    if (r->set)
        n += snprintf(buf + n, len - (size_t)n, " set=0x%llx", (unsigned long long)r->set);
    if (n >= 0 && (size_t)n < len && r->clear)
        snprintf(buf + n, len - (size_t)n, " clear=0x%llx", (unsigned long long)r->clear);
}

/* ---- input stream ------------------------------------------------------- */

struct uam_mmio_input {
    const uint8_t *data;
    size_t         len, pos;
    bool           told;          /* on_exhausted already called for this input */
    void         (*on_exhausted)(void *ctx);
    void          *ctx;
};

uam_mmio_input *uam_mmio_input_create(void)
{
    return calloc(1, sizeof(uam_mmio_input));
}

void uam_mmio_input_free(uam_mmio_input *in)
{
    free(in);
}

void uam_mmio_input_set(uam_mmio_input *in, const void *data, size_t len)
{
    in->data = data;
    in->len = data ? len : 0;
    in->pos = 0;
    in->told = false;
}

size_t uam_mmio_input_pos(const uam_mmio_input *in) { return in->pos; }
bool   uam_mmio_input_exhausted(const uam_mmio_input *in) { return in->pos >= in->len; }

void uam_mmio_input_on_exhausted(uam_mmio_input *in, void (*fn)(void *ctx), void *ctx)
{
    in->on_exhausted = fn;
    in->ctx = ctx;
}

/* The next n bytes, first byte least significant; bytes past the end read 0. */
static uint64_t input_take(uam_mmio_input *in, unsigned n)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++) {
        if (in->pos < in->len) {
            v |= (uint64_t)in->data[in->pos++] << (8 * i);
        } else if (!in->told) {
            in->told = true;
            if (in->on_exhausted)
                in->on_exhausted(in->ctx);
        }
    }
    return v;
}

void uam_mmio_input_save(void *ctx, uam_state_writer *w)
{
    const uam_mmio_input *in = ctx;
    uam_state_put_u64(w, in->pos);
    uam_state_put_bool(w, in->told);
}

void uam_mmio_input_restore(void *ctx, uam_state_reader *r)
{
    uam_mmio_input *in = ctx;
    uint64_t pos = uam_state_get_u64(r);
    bool told = uam_state_get_bool(r);
    if (!uam_state_ok(r))
        return;
    /* The data is the caller's: a position past its end just means exhausted. */
    in->pos = pos < in->len ? (size_t)pos : in->len;
    in->told = told;
}

/* ---- an attached rule -------------------------------------------------- */

#define REGS_MAX (1u << 20)   /* registers tracked per rule (echo values, access log) */

typedef struct reg {
    uint64_t off;      /* register offset in the rule's range */
    uint64_t value;    /* ECHO: last value written */
    bool     used;
} reg;

/* A rule as attached (the machine's list, in the order attached). It stays allocated
 * until its machine is freed, detached or not: a trace may still name its region. */
typedef struct uam_mmio_attached {
    uam_device      dev;           /* the region's handler; never placed */
    char           *name;          /* the rule's and its region's */
    char           *state_name;    /* "mmio:NAME" */
    uam_mmio_rule   rule;
    unsigned        width;
    uam_mmio_input *in;
    uam_space      *space;
    uam_region     *region;        /* NULL once detached */
    reg            *regs;          /* open addressing, power-of-two size */
    uint32_t        cap, n_regs;
    bool            full_warned;
    uint64_t        reads, writes;
    struct uam_mmio_attached *next;
} attached;

static attached *to_attached(uam_device *d) { return UAM_CONTAINER_OF(d, attached, dev); }

static uint32_t reg_hash(uint64_t off, uint32_t cap)
{
    return (uint32_t)((off * UINT64_C(0x9E3779B97F4A7C15)) >> 40) & (cap - 1);
}

static reg *reg_slot(reg *regs, uint32_t cap, uint64_t off)
{
    for (uint32_t i = reg_hash(off, cap);; i = (i + 1) & (cap - 1))
        if (!regs[i].used || regs[i].off == off)
            return &regs[i];
}

static bool regs_grow(attached *s)
{
    uint32_t ncap = s->cap ? s->cap * 2 : 64;
    reg *nr = calloc(ncap, sizeof(*nr));
    if (!nr)
        return false;
    for (uint32_t i = 0; i < s->cap; i++)
        if (s->regs[i].used)
            *reg_slot(nr, ncap, s->regs[i].off) = s->regs[i];
    free(s->regs);
    s->regs = nr;
    s->cap = ncap;
    return true;
}

/* The register at off, created (and its first access logged) if new; NULL when the
 * table is full (the rule then behaves as if the register was never written). */
static reg *reg_get(attached *s, uint64_t off, bool is_write, unsigned size)
{
    if (s->cap) {
        reg *r = reg_slot(s->regs, s->cap, off);
        if (r->used)
            return r;
    }
    if (s->n_regs >= REGS_MAX) {
        if (!s->full_warned) {
            s->full_warned = true;
            uam_log(UAM_LOG_WARN, "mmio-stub", "%s: more than %u registers used; no longer "
                    "tracking new ones", s->name, REGS_MAX);
        }
        return NULL;
    }
    if ((s->n_regs + 1) * 4 > s->cap * 3 && !regs_grow(s))
        return NULL;
    reg *r = reg_slot(s->regs, s->cap, off);
    r->used = true;
    r->off = off;
    r->value = 0;
    s->n_regs++;
    char how[96];
    uam_mmio_rule_describe(&s->rule, how, sizeof(how));
    char at[80];
    uam_origin_format(at, sizeof(at));   /* the accessing instruction */
    uam_log(UAM_LOG_INFO, "mmio-stub", "%s (%s): first %s of %u bytes at 0x%llx%s",
            s->name, how, is_write ? "write" : "read", size,
            (unsigned long long)(s->rule.addr + off), at);
    return r;
}

static uam_status rule_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    attached *s = to_attached(d);
    s->reads++;
    reg *r = reg_get(s, off, false, size);
    uint64_t v = 0;
    switch (s->rule.policy) {
    case UAM_MMIO_ZERO:  v = 0; break;
    case UAM_MMIO_ECHO:  v = r ? r->value : 0; break;
    case UAM_MMIO_FIXED: v = s->rule.value; break;
    case UAM_MMIO_FAULT: return UAM_ERR_FAULT;
    case UAM_MMIO_INPUT: v = s->in ? input_take(s->in, size) : 0; break;
    }
    *val = ((v & ~s->rule.clear) | s->rule.set) & uam_mask(size * 8);
    return UAM_OK;
}

static uam_status rule_write_masked(uam_device *d, uint64_t off, unsigned size, uint64_t v,
                                    uint64_t mask)
{
    attached *s = to_attached(d);
    s->writes++;
    if (s->rule.policy == UAM_MMIO_FAULT)
        return UAM_ERR_FAULT;
    reg *r = reg_get(s, off, true, size);
    if (r && s->rule.policy == UAM_MMIO_ECHO)
        r->value = ((r->value & ~mask) | (v & mask)) & uam_mask(size * 8);
    return UAM_OK;
}

static uam_status rule_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    return rule_write_masked(d, off, size, v, uam_mask(size * 8));
}

static void rule_summary(const attached *s)
{
    if (s->reads || s->writes)
        uam_log(UAM_LOG_INFO, "mmio-stub", "%s: %llu reads, %llu writes, %u registers",
                s->name, (unsigned long long)s->reads, (unsigned long long)s->writes,
                (unsigned)s->n_regs);
}

static void rule_save(void *ctx, uam_state_writer *w)
{
    const attached *s = ctx;
    uam_state_put_u64(w, s->reads);
    uam_state_put_u64(w, s->writes);
    uam_state_put_u32(w, s->n_regs);
    for (uint32_t i = 0; i < s->cap; i++) {
        if (!s->regs[i].used)
            continue;
        uam_state_put_u64(w, s->regs[i].off);
        uam_state_put_u64(w, s->regs[i].value);
    }
}

static void rule_restore(void *ctx, uam_state_reader *r)
{
    attached *s = ctx;
    uint64_t reads = uam_state_get_u64(r), writes = uam_state_get_u64(r);
    uint32_t n = uam_state_get_u32(r);
    if (uam_state_ok(r) && n > REGS_MAX)
        uam_state_fail(r, "%u registers saved, at most %u are tracked", (unsigned)n, REGS_MAX);
    if (!uam_state_ok(r))
        return;
    free(s->regs);
    s->regs = NULL;
    s->cap = s->n_regs = 0;
    s->full_warned = false;
    s->reads = reads;
    s->writes = writes;
    while (s->cap * 3 < n * 4)
        if (!regs_grow(s)) {
            uam_state_fail(r, "out of memory");
            return;
        }
    for (uint32_t k = 0; k < n && uam_state_ok(r); k++) {
        uint64_t off = uam_state_get_u64(r), value = uam_state_get_u64(r);
        if (!uam_state_ok(r))
            return;
        if (off >= s->rule.size) {
            uam_state_fail(r, "register offset 0x%llx is outside the rule",
                           (unsigned long long)off);
            return;
        }
        reg *e = reg_slot(s->regs, s->cap, off);
        if (!e->used)
            s->n_regs++;
        *e = (reg){ .off = off, .value = value, .used = true };
    }
}

#define RULE_OPS(w) {                                                           \
        .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,mmio-rule" },          \
        .impl_min = (w), .impl_max = (w),                                       \
        .read = rule_read, .write = rule_write, .write_masked = rule_write_masked, \
    }

static const uam_device_ops rule_ops[4] = { RULE_OPS(1), RULE_OPS(2), RULE_OPS(4), RULE_OPS(8) };

static attached *find(uam_space *s, const char *name)
{
    uam_machine *m = s ? s->brick.machine : NULL;
    for (attached *r = m ? m->mmio_rules : NULL; r; r = r->next)
        if (r->region && r->space == s && !strcmp(r->name, name))
            return r;
    return NULL;
}

static void rule_free(attached *s)
{
    free(s->regs);
    free(s->name);
    free(s->state_name);
    free(s);
}

uam_status uam_space_attach_mmio_rule(uam_space *s, const char *name, const uam_mmio_rule *rule,
                                      int prio, uam_mmio_input *in)
{
    char err[128];
    uam_machine *m = s ? s->brick.machine : NULL;
    if (!m || !name || !*name) {
        uam_log(UAM_LOG_ERROR, "mmio-stub", "%s: no address space or no name", name ? name : "rule");
        return UAM_ERR_INVALID;
    }
    if (uam_mmio_rule_check(rule, err, sizeof(err)) != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "mmio-stub", "%s: %s", name, err);
        return UAM_ERR_INVALID;
    }
    if (rule->policy == UAM_MMIO_INPUT && !in) {
        uam_log(UAM_LOG_ERROR, "mmio-stub", "%s: an input rule needs an input stream", name);
        return UAM_ERR_INVALID;
    }
    if (find(s, name) || uam_space_region(s, name)) {
        uam_log(UAM_LOG_ERROR, "mmio-stub", "%s: the address space has a %s of that name already",
                name, find(s, name) ? "rule" : "region");
        return UAM_ERR_INVALID;
    }
    attached *st = calloc(1, sizeof(*st));
    if (!st || !(st->name = strdup(name))
        || !(st->state_name = malloc(strlen(name) + sizeof("mmio:")))) {
        if (st)
            free(st->name);
        free(st);
        return UAM_ERR_NOMEM;
    }
    sprintf(st->state_name, "mmio:%s", name);
    const unsigned width = rule_width(rule);
    st->rule = *rule;
    st->rule.width = st->width = width;
    st->in = in;
    st->space = s;
    uam_device_init(&st->dev, &rule_ops[width == 1 ? 0 : width == 2 ? 1 : width == 4 ? 2 : 3],
                    st->name);
    /* The rule's values in the byte order of the hart a tool means. */
    const uam_hart *h = uam_machine_default_hart(m);
    const uam_map_attrs attrs = { .prio = prio, .endian = h && uam_hart_big_endian(h) ? UAM_ACC_BE : UAM_ACC_LE };
    uam_bus *bus = uam_space_bus(s);
    uam_status ret = uam_bus_map_mmio_ex(bus, st->name, rule->addr, rule->size, &st->dev, &attrs);
    if (ret == UAM_OK && (ret = uam_machine_add_state(m, st->state_name, rule_save, rule_restore, st))
                         != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "mmio-stub", "%s: the machine has state %s already", name,
                st->state_name);
        uam_bus_unmap_mmio(bus, uam_bus_region(bus, st->name));
    }
    if (ret != UAM_OK) {
        rule_free(st);
        return ret;
    }
    st->region = uam_bus_region(bus, st->name);
    attached **pp = &m->mmio_rules;
    while (*pp)
        pp = &(*pp)->next;
    *pp = st;
    return UAM_OK;
}

uam_status uam_space_detach_mmio_rule(uam_space *s, const char *name)
{
    attached *st = name ? find(s, name) : NULL;
    if (!st) {
        uam_log(UAM_LOG_ERROR, "mmio-stub", "%s: no rule of that name is attached",
                name ? name : "(null)");
        return UAM_ERR_INVALID;
    }
    uam_bus_unmap_mmio(uam_space_bus(s), st->region);
    st->region = NULL;
    uam_machine_remove_state(s->brick.machine, st->state_name);
    rule_summary(st);
    return UAM_OK;
}

bool uam_space_mmio_rule_info(uam_space *s, const char *name, uam_mmio_rule *rule,
                              uint64_t *reads, uint64_t *writes)
{
    const attached *st = name ? find(s, name) : NULL;
    if (!st)
        return false;
    if (rule)
        *rule = st->rule;
    if (reads)
        *reads = st->reads;
    if (writes)
        *writes = st->writes;
    return true;
}

void uam_machine_mmio_rules_reset(uam_machine *m)
{
    /* Power-on: registers forget what was written (the access log is kept). */
    for (attached *s = m->mmio_rules; s; s = s->next)
        for (uint32_t i = 0; i < s->cap; i++)
            s->regs[i].value = 0;
}

void uam_machine_mmio_rules_fini(uam_machine *m)
{
    /* The summaries of the rules still attached, the last attached first. */
    attached *rev = NULL;
    for (attached *s = m->mmio_rules, *n; s; s = n) {
        n = s->next;
        s->next = rev;
        rev = s;
    }
    for (attached *s = rev, *n; s; s = n) {
        n = s->next;
        if (s->region)
            rule_summary(s);
        rule_free(s);
    }
    m->mmio_rules = NULL;
}
