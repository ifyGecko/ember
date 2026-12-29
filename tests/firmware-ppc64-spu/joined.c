/*
 * joined.c - A 64-bit PowerPC program that has SPUs work for it, on ppc64-spu-test
 * (tests/boards/ppc64_spu_test.c, whose registers these are; "8.x" is the CBEA). One image
 * for each PROGRAM and number of processors (CPUS, SPUS), carrying the SPUs' program as
 * spuasm wrote it (SPU_ELF):
 *
 *   JOBS         every SPU, loaded in one of two ways, transforms blocks handed out as they
 *                finish; the blocks are checked against this processor's own
 *   MAILBOX      rounds of words over every mailbox and signal register, each side waiting
 *                for the other (this one asleep until an interrupt)
 *   ATOMIC       every processor (-o cpus=N) with ldarx, stdcx., lwarx and stwcx. and every
 *                SPU with getllar and putllc count in one line, and all store into it beside
 *                the count; no update and no store may be missed. Then tokens that SPUs put
 *                with ordinary puts are taken by an exchange: a put between the exchange's
 *                load and store has to fail it, or its token is lost
 *   INTERRUPTS   each reason an SPU and its MFC have to interrupt, one at a time
 *   RUNCONTROL   stop, go on, go elsewhere, single steps, code changed under a program
 *   FUZZING      a fuzz target (tests/fuzz/fuzz-check.sh): an input from the UART goes to an SPU,
 *                which parses it, with bugs planted on both sides
 *
 * Each but the last prints a line and ends the run, with status 1 where a check failed (its
 * number is printed).
 */
#include <stdint.h>

#define NOINLINE __attribute__((noinline))   /* a symbol to begin at */

enum { JOBS, MAILBOX, ATOMIC, INTERRUPTS, RUNCONTROL, FUZZING };

#define UART     0xf0000000ul
#define FINISHER 0xf0000100ul
#define SPU(n)   (0xe0000000ul + 0x100000ul * (n))   /* its local store */
#define REG(n, r) (SPU(n) + 0x40000ul + (r))

enum { MFC_LSA = 0x3004, MFC_EAH = 0x3008, MFC_EAL = 0x300C, MFC_SIZE_TAG = 0x3010, MFC_CLASS_CMD = 0x3014,
       MFC_QSTATUS = 0x3104, QUERY_TYPE = 0x3204, QUERY_MASK = 0x321C, TAG_STATUS = 0x322C,
       OUT_MBOX = 0x4004, IN_MBOX = 0x400C, MBOX_STAT = 0x4014, RUN_CNTL = 0x401C, STATUS = 0x4024,
       NPC = 0x4034, SIGNAL_1 = 0x1400C, SIGNAL_2 = 0x1C00C,
       INT_STATUS = 0x20000, INT_MASK = 0x20004, INT_MBOX = 0x20008, MODE = 0x2000C, MFC = 0x20010 };
enum { INT_M = 1, INT_S = 2, INT_H = 4, INT_T = 8, INT_B = 0x10, INT_A = 0x100, INT_C = 0x200, INT_SE = 0x400,
       INT_MF = 0x1000 };
enum { RUNNING = 1, STOPPED = 2, HALTED = 4, WAITING = 8, STEPPED = 0x10, INVALID = 0x20, CHANNEL = 0x40 };
enum { PUT = 0x20, GET = 0x40, GETS = 0x48 };

__asm__(".section .rodata\n.balign 128\nspu_elf: .incbin \"" SPU_ELF "\"\n.previous");
extern const uint8_t spu_elf[];

static uint32_t r32(uint64_t a)
{
    const uint32_t v = *(volatile uint32_t *)a;
    __asm__ volatile("eieio" ::: "memory");
    return v;
}
static void w32(uint64_t a, uint32_t v)
{
    *(volatile uint32_t *)a = v;
    __asm__ volatile("eieio" ::: "memory");
}
static uint64_t msr(void) { uint64_t v; __asm__ volatile("mfmsr %0" : "=r"(v)); return v; }
static void set_msr(uint64_t v) { __asm__ volatile("mtmsrd %0; isync" :: "r"(v) : "memory"); }

static unsigned bad, checks;

static void putch(char c) { *(volatile uint8_t *)UART = (uint8_t)c; }
static void print(const char *s) { while (*s) putch(*s++); }
static void hex(uint64_t v)
{
    int n = 60;
    while (n && !(v >> n))
        n -= 4;
    for (; n >= 0; n -= 4)
        putch("0123456789abcdef"[v >> n & 15]);
}
static void item(const char *name, uint64_t v) { putch(' '); print(name); putch('='); hex(v); }

static void check(const char *what, uint64_t got, uint64_t want)
{
    checks++;
    if (got == want)
        return;
    bad = 1;
    print("[FAIL] check ");
    hex(checks);
    putch(' ');
    print(what);
    item("got", got);
    item("want", want);
    putch('\n');
}

static void finish(void)
{
    item("checks", checks);
    print(bad ? " FAIL\n" : " ok\n");
    w32(FINISHER, bad ? 1u << 16 | 0x3333u : 0x5555u);
    for (;;)
        set_msr((msr() & ~0x8000ul) | 0x40000ul);
}

/* ---- SPUs ---------------------------------------------------------------------------------- */

/* Give a proxy command (8.2); what MFC_CMDStatus says. The address in one store of 64 bits
 * or two of 32, both allowed. */
static uint32_t try_proxy(unsigned n, unsigned cmd, uint32_t lsa, uint64_t ea, unsigned size, unsigned tag)
{
    w32(REG(n, MFC_LSA), lsa);
    if (tag & 1) {
        w32(REG(n, MFC_EAH), (uint32_t)(ea >> 32));
        w32(REG(n, MFC_EAL), (uint32_t)ea);
    } else {
        *(volatile uint64_t *)REG(n, MFC_EAH) = ea;
    }
    w32(REG(n, MFC_SIZE_TAG), size << 16 | tag);
    w32(REG(n, MFC_CLASS_CMD), cmd);
    return r32(REG(n, MFC_CLASS_CMD)) & 3;
}
static void proxy(unsigned n, unsigned cmd, uint32_t lsa, const void *at, unsigned size, unsigned tag)
{
    while (try_proxy(n, cmd, lsa, (uint64_t)at, size, tag)) {}
}
static void wait_tags(unsigned n, uint32_t tags)
{
    w32(REG(n, QUERY_MASK), tags);
    while (r32(REG(n, TAG_STATUS)) != tags) {}
}

static uint32_t be32(const uint8_t *p) { return *(const uint32_t *)p; }

/* The SPU's program into its local store, by this processor's stores or by proxy gets; its
 * entry point. */
static uint32_t load(unsigned n, int by_dma)
{
    static uint8_t staging[0x8000] __attribute__((aligned(128)));
    const uint8_t *ph = spu_elf + be32(spu_elf + 28);
    for (unsigned k = *(const uint16_t *)(spu_elf + 44); k--; ph += 32) {
        const uint32_t from = be32(ph + 4), to = be32(ph + 8), have = be32(ph + 16), size = be32(ph + 20);
        if (be32(ph) != 1)
            continue;
        if (!by_dma) {
            for (uint32_t i = 0; i < size; i += 4)
                w32(SPU(n) + to + i, i < have ? be32(spu_elf + from + i) : 0);
            continue;
        }
        const uint32_t whole = ((to & 127) + size + 127) & ~127u;
        for (uint32_t i = 0; i < whole; i++)
            staging[i] = i - (to & 127) < have ? spu_elf[from + i - (to & 127)] : 0;
        for (uint32_t i = 0; i < whole; i += 0x4000)
            proxy(n, GET, (to & ~127u) + i, staging + i, whole - i < 0x4000 ? whole - i : 0x4000, i >> 14);
        wait_tags(n, 3);
    }
    return be32(spu_elf + 24);
}

static void run(unsigned n, uint32_t pc)
{
    w32(REG(n, NPC), pc);
    w32(REG(n, RUN_CNTL), 1);
}
static uint32_t until_stopped(unsigned n)
{
    uint32_t s;
    while ((s = r32(REG(n, STATUS))) & RUNNING) {}
    return s;
}
static uint32_t receive(unsigned n)
{
    while (!(r32(REG(n, MBOX_STAT)) & 0xFF)) {}
    return r32(REG(n, OUT_MBOX));
}
static void send(unsigned n, uint32_t v)
{
    while (!(r32(REG(n, MBOX_STAT)) & 0xFF00)) {}
    w32(REG(n, IN_MBOX), v);
}

/* ---- interrupts ------------------------------------------------------------------------------ */

static volatile uint32_t got[8], word[8];   /* the bits that interrupted, the last word */

void smp_trap(unsigned vec);
void smp_trap(unsigned vec)
{
    if (vec != 0x500) {   /* the decrementer, not used: far out */
        __asm__ volatile("mtdec %0" :: "r"(0x7FFFFFFF));
        return;
    }
    for (unsigned n = 0; n < SPUS; n++) {
        const uint32_t s = r32(REG(n, INT_STATUS)) & r32(REG(n, INT_MASK));
        if (!s)
            continue;
        if (s & INT_M)
            word[n] = r32(REG(n, INT_MBOX));
        if (s & INT_B)   /* for as long as the mailbox is empty */
            w32(REG(n, INT_MASK), r32(REG(n, INT_MASK)) & ~(uint32_t)INT_B);
        w32(REG(n, INT_STATUS), s);
        got[n] |= s;
    }
}

/* Asleep until SPU n has interrupted; for what. */
static uint32_t interrupt(unsigned n)
{
    set_msr(msr() & ~0x8000ul);
    while (!got[n])
        set_msr(msr() | 0x48000ul);   /* EE and POW: an interrupt returns to the next line */
    set_msr(msr() & ~0x8000ul);
    const uint32_t s = got[n];
    got[n] = 0;
    set_msr(msr() | 0x8000ul);
    return s;
}

/* ---- the programs ------------------------------------------------------------------------------ */

enum { BLOCKS = 24, WORDS = 1024 };
static uint32_t block_in[BLOCKS][WORDS] __attribute__((aligned(4096)));
static uint32_t block_out[BLOCKS][WORDS] __attribute__((aligned(4096)));

static NOINLINE void jobs(void)
{
    unsigned given = 0, back = 0, per[SPUS], busy[SPUS];
    uint32_t x = 1, sum = 0;
    for (unsigned b = 0; b < BLOCKS; b++)
        for (unsigned i = 0; i < WORDS; i++)
            block_in[b][i] = x = x * 1664525u + 1013904223u;
    for (unsigned n = 0; n < SPUS; n++) {
        per[n] = busy[n] = 0;
        run(n, load(n, !(n & 1)));
    }
    while (back < BLOCKS)
        for (unsigned n = 0; n < SPUS; n++) {
            if (busy[n] && (r32(REG(n, MBOX_STAT)) & 0xFF)) {
                const unsigned b = (r32(REG(n, OUT_MBOX)) - (uint32_t)(uint64_t)block_out) / sizeof(block_out[0]);
                unsigned wrong = 0;
                for (unsigned i = 0; i < WORDS; i++) {
                    const uint32_t v = block_in[b][i], w = (v + (v << 7 | v >> 25)) ^ 0x15A5;
                    wrong += block_out[b][i] != w;
                    sum += block_out[b][i] * (i + 1);   /* in whatever order they come */
                }
                check("a block's words", wrong, 0);
                busy[n]--;
                back++;
                per[n]++;
            }
            if (busy[n] < 2 && given < BLOCKS) {
                send(n, (uint32_t)(uint64_t)block_in[given]);
                send(n, (uint32_t)(uint64_t)block_out[given++]);
                busy[n]++;
            }
        }
    print("jobs:");
    for (unsigned n = 0; n < SPUS; n++) {
        send(n, 0);
        check("stopped", until_stopped(n), 0x10u << 16 | STOPPED);
        check("a share", per[n] != 0, 1);
        item("spu", per[n]);
    }
    item("sum", sum);
}

static NOINLINE void mailbox(void)
{
    enum { ROUNDS = 40 };
    uint32_t sum = 0;
    for (unsigned n = 0; n < SPUS; n++) {
        run(n, load(n, n & 1));
        w32(REG(n, INT_MASK), INT_M);
        send(n, (uint32_t)REG((n + 1) % SPUS, SIGNAL_2));
        w32(REG(n, MODE), 2);   /* signal 1 collects */
    }
    for (unsigned i = 1; i <= ROUNDS; i++) {
        for (unsigned n = 0; n < SPUS; n++)
            send(n, 256 * i + n);
        for (unsigned n = 0; n < SPUS; n++) {
            const uint32_t v = 256 * i + n;
            check("the first word", receive(n), 3 * v + n);
            check("the second word", receive(n), ~v);
            check("the interrupt", interrupt(n), INT_M);
            check("its word", word[n], v + 1);
            w32(REG(n, SIGNAL_1), i << 8);
            check("signal 1", receive(n), i << 8);
            sum = sum * 31 + word[n];
        }
        for (unsigned n = 0; n < SPUS; n++)
            check("the other's signal", receive(n), 256 * i + (n + SPUS - 1) % SPUS);
    }
    for (unsigned n = 0; n < SPUS; n++) {   /* it waits at its inbound mailbox again */
        while (!(r32(REG(n, STATUS)) & WAITING)) {}
        w32(REG(n, SIGNAL_1), 0x0F0);
        w32(REG(n, SIGNAL_1), 0xF00);
        check("signals collected", r32(REG(n, SIGNAL_1)), 0xFF0);
        send(n, 0);
        check("stopped", until_stopped(n), 0x20u << 16 | STOPPED);
        check("the mailboxes", r32(REG(n, MBOX_STAT)), 0x400);
    }
    print("mailbox:");
    item("sum", sum);
}

/* The line all count in: a doubleword, a word, and at 64 a word of each SPU's, at 96 of
 * each processor's. */
static struct {
    uint64_t count;
    uint32_t count32, pad[13];
    volatile uint32_t spu[8], cpu[8];
    uint64_t pad2[16];
    struct { uint64_t token, pad[15]; } box[8];
} line __attribute__((aligned(128)));
static volatile uint32_t cpus_done, go;
static uint32_t failed[8];

enum { COUNTS = 300 };

static NOINLINE void count(unsigned id)
{
    for (uint32_t i = 1; i <= COUNTS; i++) {
        uint64_t v, ok;
        do {
            __asm__ volatile("ldarx %0,0,%2; addi %0,%0,1; stdcx. %0,0,%2; mfcr %1" : "=&b"(v), "=r"(ok)
                             : "r"(&line.count) : "cc", "memory");
            ok = ok >> 29 & 1;
            failed[id] += !ok;
        } while (!ok);
        line.cpu[id] = i;   /* an SPU that has the line reserved has to lose it */
        do {
            __asm__ volatile("lwarx %0,0,%2; addi %0,%0,1; stwcx. %0,0,%2; mfcr %1" : "=&b"(v), "=r"(ok)
                             : "r"(&line.count32) : "cc", "memory");
            ok = ok >> 29 & 1;
            failed[id] += !ok;
        } while (!ok);
        if (line.cpu[id] != i)
            bad = 1;
    }
}

/* Take SPU n's token, with a doubleword's or a word's reservation. */
static uint32_t take(unsigned n)
{
    uint64_t v;
    if (n & 1)
        __asm__ volatile("1: lwarx %0,0,%1; nop; nop; nop; stwcx. %2,0,%1; bne- 1b" : "=&r"(v)
                         : "r"((uint64_t)&line.box[n].token + 4), "r"(0) : "cc", "memory");
    else
        __asm__ volatile("1: ldarx %0,0,%1; nop; nop; nop; stdcx. %2,0,%1; bne- 1b" : "=&r"(v)
                         : "r"(&line.box[n].token), "r"(0ul) : "cc", "memory");
    return (uint32_t)v;
}

static void add(volatile uint32_t *p)
{
    uint32_t v;
    __asm__ volatile("1: lwarx %0,0,%1; addi %0,%0,1; stwcx. %0,0,%1; bne- 1b" : "=&b"(v) : "r"(p) : "cc", "memory");
}

static NOINLINE void atomic(void)
{
    line.count = 0xFFFFFFF0ul;   /* a carry between its halves */
    for (unsigned n = 0; n < SPUS; n++) {
        run(n, load(n, 1));
        send(n, (uint32_t)(uint64_t)&line);
    }
    __asm__ volatile("sync" ::: "memory");
    go = 1;
    for (unsigned n = 0; n < SPUS; n++)
        send(n, COUNTS);
    count(0);
    add(&cpus_done);
    print("atomic:");
    uint32_t cpu_failed = 0, spu_failed = 0;
    for (unsigned n = 0; n < SPUS; n++)
        spu_failed += receive(n);
    uint32_t taken[SPUS] = { 0 }, all = 0;
    for (unsigned i = 0; i < 200000 && all < 5050 * SPUS; i++)
        for (unsigned n = 0; n < SPUS; n++) {
            const uint32_t t = take(n);
            taken[n] += t;
            all += t;
        }
    for (unsigned n = 0; n < SPUS; n++) {
        check("the tokens", taken[n], 5050);
        if (bad)   /* it waits for the lost one */
            finish();
        check("stopped", until_stopped(n), 0x30u << 16 | STOPPED);
        check("the last put", line.spu[n], COUNTS);
    }
    while (cpus_done != CPUS) {}
    for (unsigned n = 0; n < CPUS; n++) {
        cpu_failed += failed[n];
        check("the last store", line.cpu[n], COUNTS);
    }
    check("the doubleword", line.count, 0xFFFFFFF0ul + COUNTS * (SPUS + CPUS));
    check("the word", line.count32, COUNTS * (SPUS + CPUS));
    item("count", line.count);
    item("cpu-again", cpu_failed);
    item("spu-again", spu_failed);
}

static NOINLINE void interrupts(void)
{
    static uint8_t data[128] __attribute__((aligned(128)));
    static const struct { uint32_t word, bits, status, npc; } own[] = {
        { 1, INT_S, 0x123u << 16 | STOPPED, 4 }, { 2, INT_H, HALTED, 4 }, { 3, INT_SE, INVALID, 0 },
        { 4, INT_SE, CHANNEL, 0 },
    };
    for (unsigned n = 0; n < SPUS; n++) {
        const uint32_t entry = load(n, 1);
        w32(REG(n, INT_STATUS), ~0u);
        check("only the empty mailbox", r32(REG(n, INT_STATUS)), INT_B);
        w32(REG(n, INT_MASK), ~(uint32_t)INT_B);
        /* the SPU's own, each of which stops it, behind the instruction or at it */
        for (unsigned k = 0; k < sizeof(own) / sizeof(own[0]); k++) {
            run(n, entry);
            send(n, own[k].word);
            check("an SPU's interrupt", interrupt(n), own[k].bits);
            check("its status", r32(REG(n, STATUS)), own[k].status);
            const uint32_t at = r32(REG(n, NPC)), code = r32(SPU(n) + (at & ~3u) - own[k].npc);
            check("where", code, own[k].word == 1 ? 0x123u : own[k].word == 2 ? 0x7B028500u
                                 : own[k].word == 3 ? 0x00800000u : 0x01A00E0Cu);
        }
        run(n, entry);
        send(n, 5);
        check("the mailbox's", interrupt(n), INT_M);
        check("its word", word[n], 0x2BEEF);
        /* B: its condition holds until a word is there */
        while (!(r32(REG(n, STATUS)) & WAITING)) {}
        w32(REG(n, INT_MASK), r32(REG(n, INT_MASK)) | INT_B);
        check("the empty mailbox's", interrupt(n), INT_B);

        /* a command of the SPU's refused: both queues stand still */
        send(n, 6);
        check("a bad size", interrupt(n), INT_A);
        check("of a get", r32(REG(n, MFC)), GET);
        w32(REG(n, QUERY_MASK), 1u << 4);
        check("a proxy command behind it", try_proxy(n, GET, 0x1000, (uint64_t)data, 128, 4), 0);
        check("waits", r32(REG(n, TAG_STATUS)), 0);
        w32(REG(n, QUERY_TYPE), 2);
        w32(REG(n, MFC), 2);
        check("dropped: the tag group", interrupt(n), INT_T);
        check("the query is over", r32(REG(n, QUERY_TYPE)), 0);

        /* proxy commands refused */
        check("given", try_proxy(n, 0x7F, 0, 0, 0, 1), 0);
        check("a bad opcode", interrupt(n), INT_C);
        w32(REG(n, MFC), 2);
        check("given", try_proxy(n, GET, 0, 0, 0, 33), 0);
        check("a bad tag", interrupt(n), INT_C);
        w32(REG(n, MFC), 2);
        check("given", try_proxy(n, GET, 0x1000, (uint64_t)data + 4, 16, 1), 0);
        check("a bad address", interrupt(n), INT_A);
        w32(REG(n, MFC), 2);
        check("given", try_proxy(n, GET, 0x1000, 0x123400000000ul, 16, 1), 0);
        check("no storage", interrupt(n), INT_MF);
        check("the queue", r32(REG(n, MFC_QSTATUS)), 7);
        w32(REG(n, MFC), 4);
        check("purged", r32(REG(n, MFC_QSTATUS)), 1u << 31 | 8);

        /* a query met at once, and one of any of two groups */
        w32(REG(n, QUERY_TYPE), 1);
        check("a tag group with nothing in it", interrupt(n), INT_T);
        w32(REG(n, QUERY_MASK), 3u << 5);
        check("given", try_proxy(n, PUT, 0, (uint64_t)data, 128, 5), 0);
        check("given", try_proxy(n, PUT, 0, (uint64_t)data, 128, 6), 0);
        w32(REG(n, QUERY_TYPE), 1);
        check("either", interrupt(n), INT_T);
        wait_tags(n, 3u << 5);
        /* the issue sequence broken (8.2), then the parameters used up */
        w32(REG(n, MFC_LSA), 0);
        w32(REG(n, MFC_SIZE_TAG), 0);
        w32(REG(n, MFC_CLASS_CMD), GET);
        check("out of order", r32(REG(n, MFC_CLASS_CMD)) & 3, 1);
        check("no second command", (try_proxy(n, GET, 0x1000, (uint64_t)data, 16, 1),
                                    r32(REG(n, MFC_CLASS_CMD)) & 3), 1);
        wait_tags(n, 2);
        w32(REG(n, RUN_CNTL), 0);
        check("no interrupt of a stop asked for", got[n], 0);
        check("stopped while it waited", r32(REG(n, STATUS)), WAITING);
    }
    print("interrupts:");
}

static NOINLINE void runcontrol(void)
{
    enum { ENTRY = 0x80, PATCH = 0x84, OTHER = 0xC0, STEP = 0x100, COUNT = 0x140 };
    static uint32_t code[32] __attribute__((aligned(128)));
    print("runcontrol:");
    for (unsigned n = 0; n < SPUS; n++) {
        const uint64_t at = SPU(n) + COUNT;
        const uint32_t entry = load(n, n & 1);
        check("the entry", entry, ENTRY);
        check("stopped at first", r32(REG(n, STATUS)), 0);
        run(n, entry);
        while (r32(at) < 100) {}
        check("runs", r32(REG(n, STATUS)), RUNNING);
        w32(REG(n, NPC), OTHER);   /* no effect while it runs (8.5.3) */
        w32(REG(n, RUN_CNTL), 0);
        check("stopped", r32(REG(n, STATUS)), 0);
        const uint32_t pc = r32(REG(n, NPC)), was = r32(at);
        check("inside its loop", pc >= ENTRY && pc < ENTRY + 16, 1);
        for (volatile unsigned i = 0; i < 2000; i++) {}
        check("still", r32(at), was);
        w32(REG(n, RUN_CNTL), 1);   /* goes on from there */
        while (r32(at) < was + 100) {}

        /* the code changed under it: from now on it adds 0x100 */
        w32(SPU(n) + PATCH, 0x1C000285u | 0x100u << 14);
        while (r32(at) < 0x4000) {}
        w32(REG(n, RUN_CNTL), 0);
        check("counts faster", r32(at) > 0x4000, 1);
        item("count", r32(at));

        /* elsewhere, to a wait; stopped there and started again */
        run(n, OTHER);
        while (r32(REG(n, STATUS)) != (RUNNING | WAITING)) {}
        w32(REG(n, RUN_CNTL), 0);
        check("stopped at a wait", r32(REG(n, STATUS)), WAITING);
        check("there", r32(REG(n, NPC)), OTHER);
        w32(REG(n, RUN_CNTL), 1);
        send(n, 77);
        check("the word came", receive(n), 77);
        check("its stop", until_stopped(n), 0x55u << 16 | STOPPED);
        check("behind the stop", r32(REG(n, NPC)), OTHER + 12);

        /* single steps */
        w32(REG(n, MODE), 1);
        w32(REG(n, NPC), STEP);
        static const uint32_t next[] = { STEP + 4, STEP + 8, STEP + 12, STEP + 20, STEP + 24, STEP + 28 };
        for (unsigned k = 0; k < 6; k++) {
            w32(REG(n, RUN_CNTL), 1);
            const uint32_t s = until_stopped(n);
            check("a step", s, k < 5 ? STEPPED : 0x56u << 16 | STOPPED | STEPPED);
            check("one instruction on", r32(REG(n, NPC)), next[k]);
        }
        check("what they did", r32(at), 7);
        w32(REG(n, MODE), 0);

        /* a new program and its start in one proxy command */
        code[0] = 0x40800000u | 5 << 7 | 3;            /* il $3, 5 */
        code[1] = 0x20800000u | COUNT / 4 << 7 | 3;    /* stqa $3, count */
        code[2] = 0x99;                                /* stop 0x99 */
        w32(REG(n, NPC), 0x200);
        proxy(n, GETS, 0x200, code, 128, 3);
        while (r32(REG(n, STATUS)) >> 16 == 0x56) {}
        check("the new one's stop", until_stopped(n), 0x99u << 16 | STOPPED);
        check("what it did", r32(at), 5);
        check("started by it", r32(REG(n, RUN_CNTL)), 1);
    }
}

/* The fatal error, a crash pc of the harness. */
void fuzz_panic(void);
NOINLINE void fuzz_panic(void) { for (;;) add(&go); }

void fuzz_iteration(void);
NOINLINE void fuzz_iteration(void)
{
    static uint8_t input[256] __attribute__((aligned(128)));
    unsigned len = 0;
    while (len < sizeof(input) && (*(volatile uint8_t *)(UART + 5) & 1))
        input[len++] = *(volatile uint8_t *)UART;
    __asm__ volatile("sync" ::: "memory");
    const unsigned n = len % SPUS;
    send(n, (uint32_t)(uint64_t)input);
    send(n, len);
    if (receive(n))
        fuzz_panic();
}

static void fuzzing(void)
{
    for (unsigned n = 0; n < SPUS; n++)
        run(n, load(n, n & 1));
    print("ready\n");
    for (;;)
        fuzz_iteration();
}

void smp_main(unsigned id);
void smp_main(unsigned id)
{
    if (id) {
        while (!go) {}
        if (PROGRAM == ATOMIC && id < CPUS)
            count(id);
        add(&cpus_done);
        for (;;)
            set_msr(msr() | 0x40000ul);
    }
    set_msr(msr() | 0x8000ul);
    switch (PROGRAM) {
    case JOBS:       jobs(); break;
    case MAILBOX:    mailbox(); break;
    case ATOMIC:     atomic(); break;
    case INTERRUPTS: interrupts(); break;
    case RUNCONTROL: runcontrol(); break;
    default:         fuzzing(); break;
    }
    finish();
}
