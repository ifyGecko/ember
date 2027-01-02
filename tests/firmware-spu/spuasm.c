/*
 * spuasm.c - A small assembler for the SPU images of ember's own tests: a program for the
 * machine that builds them, since no other SPU assembler is assumed.
 *
 *     spuasm [-D NAME=VALUE]... [--raw] SOURCE OUTPUT
 *
 * OUTPUT is an ELF executable as the SPU ABI has them (32-bit, big-endian, machine 23) with
 * one segment, or with --raw that segment's bytes alone. The instructions are encoded by
 * tests/unit/spu_asm.h.
 *
 * The source is ember's own format, close to the documents' syntax. A line holds labels
 * (NAME:), then an instruction or a directive; # begins a comment. Operands:
 *   $0 .. $127, $lr, $sp   a register
 *   EXPR                   numbers (C's, and 'c'), names, unary - and ~, ( ), * / % + - <<
 *                          >> & ^ |, in C's order. `.` is this instruction's address
 *   EXPR($n)               lqd, stqd: the byte offset; cbd, chd, cwd, cdd
 * Instructions take the operands of the ISA's syntax in its order, a branch's, lqr's and
 * stqr's target and lqa's and stqa's address as such, the conversions' scale as the ISA has
 * it; bi, bisl, biz ... take a D or an E (bid, bie, bizd). heq and the
 * other halts have two operands, and nop none.
 *   .org EXPR  .align N  .space N         move on (over zeros); N in bytes
 *   .word EXPR,...  .half  .byte  .ascii "..."  .asciz "..."
 *   .equ NAME, EXPR                       names defined above it only
 *   .ifdef NAME  .else  .endif
 *   .func NAME ... .endfunc               a function symbol, its size from here to there
 *   .entry NAME                           the entry point (the first address without it)
 *   .check W0, W1, W2, W3                 `brsl $0, check`, and the four words as the next
 *                                         quadword of a table at the name checks, which the
 *                                         assembler puts behind the program
 * Labels that begin with .L stay out of the symbol table.
 */
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_asm.h"

/* ---- the instructions ------------------------------------------------------------------ */

typedef enum { RR, RR2, RT, NONE, RRR, RI7, RI8, RI10, RI16, RI16N, RI18, BI, BI1, HBR, HBI, STOP, SYNC } fmt;

typedef struct insn {
    const char *name;
    fmt         f;
    union {
        uint32_t (*RR)(int, int, int);
        uint32_t (*RR2)(int, int);
        uint32_t (*RT)(int);
        uint32_t (*NONE)(void);
        uint32_t (*RRR)(int, int, int, int);
        uint32_t (*RI7)(int, int, int);
        uint32_t (*RI8)(int, int, int);
        uint32_t (*RI10)(int, int, int);
        uint32_t (*RI16)(int, int);
        uint32_t (*RI16N)(int);
        uint32_t (*RI18)(int, int);
        uint32_t (*BI)(int, int, unsigned);
        uint32_t (*BI1)(int, unsigned);
        uint32_t (*HBR)(int, int, unsigned);
        uint32_t (*HBI)(int, int);
        uint32_t (*STOP)(int);
        uint32_t (*SYNC)(unsigned);
    } e;
} insn;

static const insn insns[] = {
#define X(n, format, op) { #n, format, { .format = spu_##n } },
    SPU_OPS(X)
#undef X
};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* ---- the program ------------------------------------------------------------------------- */

#define IMAGE_MAX (4u << 20)
#define NAMES_MAX 4096
#define NAME_LEN  64

typedef struct name { char s[NAME_LEN]; int64_t v; uint32_t size; bool label, func; } name;

static const char *source;
static unsigned    line, pass;
static uint8_t     image[IMAGE_MAX];
static uint32_t    at, lowest, highest, n_checks;
static name        names[NAMES_MAX];
static unsigned    n_names;
static uint8_t     checks[IMAGE_MAX / 4];
static char        entry[NAME_LEN];
static const char *p;   /* the rest of the line */

static void fail(const char *fmt_, ...)
{
    va_list ap;
    va_start(ap, fmt_);
    fprintf(stderr, "%s:%u: ", source, line);
    vfprintf(stderr, fmt_, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static name *find(const char *s)
{
    for (unsigned i = 0; i < n_names; i++)
        if (!strcmp(names[i].s, s))
            return &names[i];
    return NULL;
}

/* Pass 1 defines a name once; pass 2 finds the labels where pass 1 put them. */
static name *define(const char *s, int64_t v, bool label)
{
    name *n = find(s);
    if (n && pass == 1)
        fail("%s is defined twice", s);
    if (n && label && n->v != v)
        fail("%s moved between the passes", s);
    if (!n) {
        if (n_names == NAMES_MAX)
            fail("too many names");
        n = &names[n_names++];
        snprintf(n->s, sizeof(n->s), "%s", s);
        n->label = label;
    }
    n->v = v;
    return n;
}

/* ---- reading ------------------------------------------------------------------------------ */

static void blanks(void) { while (*p == ' ' || *p == '\t') p++; }
static bool take(char c)
{
    blanks();
    if (*p != c)
        return false;
    p++;
    return true;
}
static void need(char c) { if (!take(c)) fail("'%c' expected at '%s'", c, p); }

static bool word(char out[NAME_LEN])
{
    blanks();
    size_t n = 0;
    if (isalpha((unsigned char)*p) || *p == '_' || *p == '.')
        while (isalnum((unsigned char)p[n]) || p[n] == '_' || p[n] == '.')
            n++;
    if (!n || n >= NAME_LEN)
        return false;
    memcpy(out, p, n);
    out[n] = 0;
    p += n;
    return true;
}

static int64_t expr(int level);

static int64_t primary(void)
{
    blanks();
    if (take('('))  { const int64_t v = expr(0); need(')'); return v; }
    if (take('-'))  return -primary();
    if (take('~'))  return ~primary();
    if (*p == '\'' && p[1] && p[2] == '\'') { p += 3; return (unsigned char)p[-2]; }
    if (isdigit((unsigned char)*p)) {
        char *end;
        errno = 0;
        const uint64_t v = strtoull(p, &end, 0);
        if (errno || isalnum((unsigned char)*end))
            fail("bad number at '%s'", p);
        p = end;
        return (int64_t)v;
    }
    char s[NAME_LEN];
    if (!word(s))
        fail("a value expected at '%s'", p);
    if (!strcmp(s, "."))
        return at;
    const name *n = find(s);
    if (!n && pass == 2)
        fail("%s is not defined", s);
    return n ? n->v : 0;   /* pass 1: a label further on */
}

static int64_t expr(int level)
{
    static const struct { const char *op; int level; } ops[] = {
        { "|", 0 }, { "^", 1 }, { "&", 2 }, { "<<", 3 }, { ">>", 3 },
        { "+", 4 }, { "-", 4 }, { "*", 5 }, { "/", 5 }, { "%", 5 },
    };
    int64_t v = primary();
    for (;;) {
        blanks();
        size_t i = 0;
        while (i < COUNT(ops) && (ops[i].level < level || strncmp(p, ops[i].op, strlen(ops[i].op))))
            i++;
        if (i == COUNT(ops))
            return v;
        p += strlen(ops[i].op);
        const int64_t w = expr(ops[i].level + 1);
        if ((*ops[i].op == '/' || *ops[i].op == '%') && !w) {
            if (pass == 2)
                fail("a division by zero");
            continue;
        }
        switch (*ops[i].op) {
        case '|': v |= w; break;
        case '^': v ^= w; break;
        case '&': v &= w; break;
        case '<': v = (int64_t)((uint64_t)v << (w & 63)); break;
        case '>': v >>= w & 63; break;
        case '+': v += w; break;
        case '-': v -= w; break;
        case '*': v *= w; break;
        case '/': v /= w; break;
        default:  v %= w; break;
        }
    }
}

static int reg(void)
{
    need('$');
    if (!strncmp(p, "lr", 2)) { p += 2; return 0; }
    if (!strncmp(p, "sp", 2)) { p += 2; return 1; }
    char *end = NULL;
    const long n = isdigit((unsigned char)*p) ? strtol(p, &end, 10) : -1;
    if (n < 0 || n > 127)
        fail("a register expected at '$%s'", p);
    p = end;
    return (int)n;
}
static int comma_reg(void) { need(','); return reg(); }

/* A value of `bits` bits, signed or unsigned: from -2^(bits-1) to 2^bits - 1. */
static int field(int64_t v, unsigned bits, const char *what)
{
    if (pass == 2 && (v < -(INT64_C(1) << (bits - 1)) || v >= INT64_C(1) << bits))
        fail("%s %lld does not fit %u bits", what, (long long)v, bits);
    return (int)v;
}
static int signed_field(int64_t v, unsigned bits, const char *what)
{
    if (pass == 2 && (v < -(INT64_C(1) << (bits - 1)) || v >= INT64_C(1) << (bits - 1)))
        fail("%s %lld does not fit %u bits with a sign", what, (long long)v, bits);
    return (int)v;
}
static int64_t aligned(int64_t v, int unit, const char *what)
{
    if (pass == 2 && v % unit)
        fail("%s 0x%llx is no multiple of %d", what, (unsigned long long)v, unit);
    return v / unit;
}
/* Words from here to an address; the local store wraps, so either way round would do. */
static int words_to(int64_t v, unsigned bits) { return signed_field(aligned(v - at, 4, "target"), bits, "distance"); }

/* ---- writing ------------------------------------------------------------------------------ */

static void byte(uint8_t v)
{
    if (at >= IMAGE_MAX)
        fail("the program is over %u bytes", IMAGE_MAX);
    image[at] = v;
    if (at < lowest)
        lowest = at;
    if (++at > highest)
        highest = at;
}
static void put(uint64_t v, unsigned size)
{
    while (size--)
        byte((uint8_t)(v >> 8 * size));
}
static void code(uint32_t w)
{
    if (at % 4)
        fail("an instruction at 0x%x", at);
    put(w, 4);
}

/* ---- an instruction ------------------------------------------------------------------------ */

static bool in(const char *s, const char *list)   /* " a b c " */
{
    char t[NAME_LEN + 2];
    snprintf(t, sizeof(t), " %s ", s);
    return strstr(list, t) != NULL;
}

static bool instruction(const char *m)
{
    unsigned feature = 0;
    const insn *i = NULL;
    for (size_t k = 0; k < COUNT(insns) && !i; k++)
        if (!strcmp(insns[k].name, m))
            i = &insns[k];
    const size_t len = strlen(m);
    for (size_t k = 0; k < COUNT(insns) && !i; k++) {   /* bid, bie, syncc */
        const insn *c = &insns[k];
        const char last = m[len - 1];
        if (strlen(c->name) != len - 1 || strncmp(c->name, m, len - 1))
            continue;
        if ((c->f == BI || c->f == BI1) && (last == 'd' || last == 'e')) {
            i = c;
            feature = last == 'd' ? SPU_F_D : SPU_F_E;
        } else if (c->f == SYNC && last == 'c') {
            i = c;
            feature = SPU_F_C;
        }
    }
    if (!i)
        return false;
    int rt, ra, rb;
    switch (i->f) {
    case NONE: code(i->e.NONE()); break;
    case SYNC: code(i->e.SYNC(feature)); break;
    case STOP: code(i->e.STOP(field(expr(0), 14, "type"))); break;
    case RT:   blanks(); code(i->e.RT(*p == '$' ? reg() : 0)); break;
    case RR:
        if (in(m, " heq hgt hlgt ")) {
            ra = reg(); rb = comma_reg();
            code(i->e.RR(0, ra, rb));
            break;
        }
        rt = reg(); ra = comma_reg(); rb = comma_reg();
        code(i->e.RR(rt, ra, rb));
        break;
    case RR2:
        if (in(m, " wrch mtspr ")) {   /* the number first */
            ra = field(expr(0), 7, "number"); rt = comma_reg();
        } else {
            rt = !strcmp(m, "fscrwr") ? 0 : reg();   /* its RT is a false target */
            if (in(m, " rdch rchcnt mfspr ")) {
                need(',');
                ra = field(expr(0), 7, "number");
            } else {
                ra = strcmp(m, "fscrwr") ? comma_reg() : reg();
            }
        }
        code(i->e.RR2(rt, ra));
        break;
    case RRR:
        rt = reg(); ra = comma_reg(); rb = comma_reg();
        { const int rc = comma_reg(); code(i->e.RRR(rt, ra, rb, rc)); }
        break;
    case RI7:
        rt = reg(); need(',');
        if (in(m, " cbd chd cwd cdd ")) {
            const int64_t v = expr(0);
            need('('); ra = reg(); need(')');
            code(i->e.RI7(rt, ra, field(v, 7, "offset")));
            break;
        }
        ra = reg(); need(',');
        code(i->e.RI7(rt, ra, field(expr(0), 7, "immediate")));
        break;
    case RI8:   /* the field holds 173 - scale to an integer, 155 - scale from one */
        rt = reg(); ra = comma_reg(); need(',');
        { const int64_t v = expr(0);
          code(i->e.RI8(rt, ra, field((!strncmp(m, "cflt", 4) ? 173 : 155) - v, 8, "scale"))); }
        break;
    case RI10:
        if (in(m, " lqd stqd ")) {
            rt = reg(); need(',');
            const int64_t v = expr(0);
            need('('); ra = reg(); need(')');
            code(i->e.RI10(rt, ra, signed_field(aligned(v, 16, "offset"), 10, "offset")));
            break;
        }
        {   /* a halt has no RT; the byte forms take the immediate's low 8 bits, the others its sign */
            const bool halt = in(m, " heqi hgti hlgti ");
            rt = halt ? 0 : reg();
            ra = halt ? reg() : comma_reg();
            need(',');
            const int64_t v = expr(0);
            code(i->e.RI10(rt, ra, in(m, " andbi orbi xorbi ceqbi cgtbi clgtbi ")
                                       ? field(v, 8, "immediate") : signed_field(v, 10, "immediate")));
        }
        break;
    case RI16:
        rt = reg(); need(',');
        { const int64_t v = expr(0);
          const int imm = in(m, " brsl brz brnz brhz brhnz lqr stqr ") ? words_to(v, 16)
                          : in(m, " brasl lqa stqa ") ? field(aligned(v, 4, "address"), 16, "address")
                          : !strcmp(m, "il")          ? signed_field(v, 16, "immediate")
                                                      : field(v, 16, "immediate");
          code(i->e.RI16(rt, imm)); }
        break;
    case RI16N:
        { const int64_t v = expr(0);
          code(i->e.RI16N(!strcmp(m, "bra") ? field(aligned(v, 4, "address"), 16, "address") : words_to(v, 16))); }
        break;
    case RI18:
        rt = reg(); need(',');
        code(i->e.RI18(rt, field(expr(0), 18, "immediate")));
        break;
    case BI:
        rt = reg(); ra = comma_reg();
        code(i->e.BI(rt, ra, feature));
        break;
    case BI1:   /* iret's register is no operand */
        ra = strncmp(m, "iret", 4) ? reg() : 0;
        code(i->e.BI1(ra, feature));
        break;
    case HBR:
        { const int64_t v = expr(0);
          ra = comma_reg();
          code(i->e.HBR(words_to(v, 9), ra, 0)); }
        break;
    case HBI:
        { const int ro = words_to(expr(0), 9);
          need(',');
          const int64_t v = expr(0);
          code(i->e.HBI(ro, !strcmp(m, "hbra") ? field(aligned(v, 4, "address"), 16, "address")
                                               : words_to(v, 16))); }
        break;
    }
    return true;
}

/* ---- a directive ---------------------------------------------------------------------------- */

static void move_to(int64_t to)
{
    if (to < at || to > IMAGE_MAX)
        fail("from 0x%x to 0x%llx", at, (unsigned long long)to);
    at = (uint32_t)to;
}

static void text(bool zero)
{
    need('"');
    while (*p != '"') {
        char c = *p++;
        if (!c)
            fail("a string without its end");
        if (c == '\\') {
            c = *p++;
            c = c == 'n' ? '\n' : c == '0' ? '\0' : c;
        }
        byte((uint8_t)c);
    }
    p++;
    if (zero)
        byte(0);
}

static name *open_func;

static void directive(const char *d)
{
    char s[NAME_LEN];
    if (!strcmp(d, ".org")) {
        move_to(expr(0));
    } else if (!strcmp(d, ".align")) {
        const int64_t n = expr(0);
        if (n < 1)
            fail(".align %lld", (long long)n);
        move_to((at + n - 1) / n * n);
    } else if (!strcmp(d, ".space")) {
        move_to(at + expr(0));
    } else if (!strcmp(d, ".word") || !strcmp(d, ".half") || !strcmp(d, ".byte")) {
        const unsigned size = d[1] == 'w' ? 4 : d[1] == 'h' ? 2 : 1;
        do
            put((uint64_t)expr(0), size);
        while (take(','));
    } else if (!strcmp(d, ".ascii") || !strcmp(d, ".asciz")) {
        text(d[5] == 'z');
    } else if (!strcmp(d, ".equ")) {
        if (!word(s))
            fail("a name expected");
        need(',');
        define(s, expr(0), false);
    } else if (!strcmp(d, ".func")) {
        if (!word(s) || open_func)
            fail("a name, and .endfunc before it, expected");
        open_func = define(s, at, true);
        open_func->func = true;
    } else if (!strcmp(d, ".endfunc")) {
        if (!open_func)
            fail("no .func");
        open_func->size = at - (uint32_t)open_func->v;
        open_func = NULL;
    } else if (!strcmp(d, ".entry")) {
        if (!word(entry))
            fail("a name expected");
    } else if (!strcmp(d, ".check")) {
        const name *c = find("check");
        code(spu_brsl(0, words_to(c ? c->v : at, 16)));
        for (unsigned k = 0; k < 4; k++) {
            if (k)
                need(',');
            const uint32_t v = (uint32_t)expr(0);
            if (16 * n_checks + 16 > sizeof(checks))
                fail("too many checks");
            for (unsigned b = 0; b < 4; b++)
                checks[16 * n_checks + 4 * k + b] = (uint8_t)(v >> (24 - 8 * b));
        }
        n_checks++;
    } else {
        fail("no such directive: %s", d);
    }
}

/* ---- the passes ------------------------------------------------------------------------------ */

static void assemble(FILE *f)
{
    char buf[1024];
    bool skip[16] = { false };
    unsigned depth = 0;
    at = highest = n_checks = 0;
    lowest = UINT32_MAX;
    line = 0;
    memset(image, 0, sizeof(image));
    rewind(f);
    while (fgets(buf, sizeof(buf), f)) {
        line++;
        bool quoted = false;
        for (char *c = buf; *c; c++) {   /* the comment, not a # in a string or '#' */
            if (*c == '"')
                quoted = !quoted;
            if ((*c == '#' && !quoted && !(c > buf && c[-1] == '\'')) || *c == '\n') {
                *c = 0;
                break;
            }
        }
        p = buf;
        char s[NAME_LEN];
        bool have = word(s);
        if (have && !strcmp(s, ".ifdef")) {
            if (++depth == COUNT(skip) || !word(s))
                fail(".ifdef");
            skip[depth] = skip[depth - 1] || !find(s);
            continue;
        }
        if (have && (!strcmp(s, ".else") || !strcmp(s, ".endif"))) {
            if (!depth)
                fail("%s without .ifdef", s);
            if (s[2] == 'l')
                skip[depth] = skip[depth - 1] || !skip[depth];
            else
                depth--;
            continue;
        }
        if (skip[depth])
            continue;
        while (have && take(':')) {
            define(s, at, true);
            have = word(s);
        }
        if (have) {
            if (*s == '.')
                directive(s);
            else if (!instruction(s))
                fail("no such instruction: %s", s);
        }
        blanks();
        if (*p)
            fail("'%s' is left over", p);
    }
    if (depth || open_func)
        fail("%s is open at the end", depth ? ".ifdef" : ".func");
    if (n_checks) {
        at = (highest + 15) & ~15u;
        define("checks", at, true);
        for (uint32_t i = 0; i < 16 * n_checks; i++)
            byte(checks[i]);
    }
}

/* ---- the output ------------------------------------------------------------------------------- */

static void be(FILE *f, uint32_t v, unsigned size)
{
    while (size--)
        fputc((int)(v >> 8 * size & 0xFF), f);
}

static void section(FILE *f, const uint32_t v[10])
{
    for (unsigned i = 0; i < 10; i++)
        be(f, v[i], 4);
}

static bool symbol(const name *n) { return n->label && strncmp(n->s, ".L", 2); }

static void write_elf(FILE *f, uint32_t start)
{
    static const char shnames[] = "\0.text\0.symtab\0.strtab\0.shstrtab";   /* 1, 7, 15, 23 */
    enum { HEADERS = 52 + 32, TEXT_AT = 128 };
    const uint32_t size = highest - lowest;
    uint32_t nsym = 1, strs = 1;
    for (unsigned i = 0; i < n_names; i++)
        if (symbol(&names[i])) {
            nsym++;
            strs += (uint32_t)strlen(names[i].s) + 1;
        }
    const uint32_t sym_at = (TEXT_AT + size + 3) & ~3u, str_at = sym_at + 16 * nsym, shstr_at = str_at + strs,
                   sh_at = (shstr_at + (uint32_t)sizeof(shnames) + 3) & ~3u;
    fwrite("\177ELF\1\2\1\0\0\0\0\0\0\0\0", 1, 16, f);
    be(f, 2, 2); be(f, 23, 2); be(f, 1, 4);   /* ET_EXEC, EM_SPU */
    be(f, start, 4); be(f, 52, 4); be(f, sh_at, 4); be(f, 0, 4);
    be(f, 52, 2); be(f, 32, 2); be(f, 1, 2); be(f, 40, 2); be(f, 5, 2); be(f, 4, 2);
    be(f, 1, 4); be(f, TEXT_AT, 4); be(f, lowest, 4); be(f, lowest, 4);   /* PT_LOAD, R W X */
    be(f, size, 4); be(f, size, 4); be(f, 7, 4); be(f, 16, 4);
    for (unsigned i = HEADERS; i < TEXT_AT; i++)
        fputc(0, f);
    fwrite(image + lowest, 1, size, f);
    for (uint32_t i = TEXT_AT + size; i < sym_at; i++)
        fputc(0, f);
    be(f, 0, 4); be(f, 0, 4); be(f, 0, 4); be(f, 0, 4);
    uint32_t s = 1;
    for (unsigned i = 0; i < n_names; i++) {
        if (!symbol(&names[i]))
            continue;
        be(f, s, 4); be(f, (uint32_t)names[i].v, 4); be(f, names[i].size, 4);
        fputc(1 << 4 | (names[i].func ? 2 : 0), f);   /* global; a function or no type */
        fputc(0, f);
        be(f, 1, 2);
        s += (uint32_t)strlen(names[i].s) + 1;
    }
    fputc(0, f);
    for (unsigned i = 0; i < n_names; i++)
        if (symbol(&names[i]))
            fwrite(names[i].s, 1, strlen(names[i].s) + 1, f);
    fwrite(shnames, 1, sizeof(shnames), f);
    for (uint32_t i = shstr_at + (uint32_t)sizeof(shnames); i < sh_at; i++)
        fputc(0, f);
    section(f, (const uint32_t[10]){ 0 });
    section(f, (const uint32_t[10]){ 1, 1, 7, lowest, TEXT_AT, size, 0, 0, 16, 0 });
    section(f, (const uint32_t[10]){ 7, 2, 0, 0, sym_at, 16 * nsym, 3, 1, 4, 16 });
    section(f, (const uint32_t[10]){ 15, 3, 0, 0, str_at, strs, 0, 0, 1, 0 });
    section(f, (const uint32_t[10]){ 23, 3, 0, 0, shstr_at, sizeof(shnames), 0, 0, 1, 0 });
}

int main(int argc, char **argv)
{
    bool raw = false;
    int a = 1;
    source = "spuasm";
    pass = 1;
    for (; a < argc && argv[a][0] == '-'; a++) {
        if (!strcmp(argv[a], "--raw")) {
            raw = true;
        } else if (!strcmp(argv[a], "-D") && a + 1 < argc) {
            char s[NAME_LEN];
            p = argv[++a];
            if (!word(s))
                fail("bad -D %s", argv[a]);
            define(s, take('=') ? expr(0) : 1, false);
        } else {
            break;
        }
    }
    if (argc - a != 2) {
        fprintf(stderr, "usage: spuasm [-D NAME=VALUE]... [--raw] SOURCE OUTPUT\n");
        return 2;
    }
    source = argv[a];
    FILE *f = fopen(source, "r");
    if (!f) {
        perror(source);
        return 1;
    }
    for (pass = 1; pass <= 2; pass++)
        assemble(f);
    fclose(f);
    if (highest <= lowest)
        fail("nothing assembled");
    const name *e = *entry ? find(entry) : NULL;
    if (*entry && !e)
        fail(".entry %s: not defined", entry);
    FILE *o = fopen(argv[a + 1], "wb");
    if (!o) {
        perror(argv[a + 1]);
        return 1;
    }
    if (raw)
        fwrite(image + lowest, 1, highest - lowest, o);
    else
        write_elf(o, e ? (uint32_t)e->v : lowest);
    if (fclose(o)) {
        perror(argv[a + 1]);
        return 1;
    }
    return 0;
}
