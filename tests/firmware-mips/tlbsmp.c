/*
 * tlbsmp.c - Several processors, each with a TLB and address spaces of its own, for harts
 * whose caches are kept across an address-space switch (REDESIGN 18.4.5), on mips-ref with
 * -o cpus=4.
 *
 * Each processor has three address spaces (ASIDs 1..3) over the pages from 0x00400000 on:
 *
 *   slots 0..3  data pages of the space's own
 *   slots 4, 5  code pages of the space's own
 *   slots 6, 7  a data and a code page the three spaces share, global
 *   slot 8      one frame every processor and space maps, whose counter each adds to
 *
 * The TLB is filled by the refill vector (tlbstart.S). Each round switches the space, reads,
 * writes and runs every page, changes one mapping as the architecture asks (a page of this
 * space, a page of another space, a global page: the table, then the entry a probe finds
 * made invalid; a new pair written over it in place; or the code of a frame), and reads,
 * writes and runs every page again. Each access is held to the frame the processor notes
 * the page is mapped to, read through kseg0. Frames are a processor's own but for slot 8's. Processor 0
 * checks the counter and prints a hash of what every processor read of it, which depends on
 * how they were interleaved.
 */
#include <stdint.h>

#define NCPU   4u
#define NASID  3u
#define ROUNDS 60u
#define SLOTS  9u
#define PAIRS  8u

#define UART0    0xBFD003F8u
#define FINISHER 0xBFD00010u
#define VBASE    0x00400000u
#define PAGE     4096u

#define LO_G 1u
#define LO_V 2u
#define LO_D 4u
#define LO_C (3u << 3)

static inline void w32(uint32_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline uint32_t r32(uint32_t a) { return *(volatile uint32_t *)a; }

/* The frames, in kseg0 above the image (not in .bss, whose clearing would be most of the run):
 * 16 data and 4 code frames a processor, and the shared one. */
#define DATA(id, i) (0x80400000u + ((id) * 16u + (i)) * PAGE)
#define CODE(id, i) (0x80480000u + ((id) * 4u + (i)) * PAGE)
#define SHARED      0x804A0000u

static uint32_t table[NCPU][NASID][2 * PAIRS];        /* EntryLo of every page */
static uint32_t noted[NCPU][NASID][SLOTS];            /* the frame of every slot (kseg0) */
uint32_t        cur_table[NCPU];                      /* the refill vector's */
static uint32_t seed[NCPU], hash[NCPU];
static volatile uint32_t done;

void tlb_fail(unsigned why);
void tlb_main(unsigned id);

void tlb_fail(unsigned why)
{
    w32(FINISHER, why << 16 | 0x3333u);
    for (;;)
        ;
}

static uint32_t rnd(unsigned id)
{
    seed[id] = seed[id] * 1103515245u + 12345u;
    return seed[id] >> 16 & 0x7FFFu;
}

static void entryhi(uint32_t v) { __asm__ volatile("mtc0 %0, $10; ehb" :: "r"(v)); }

static uint32_t va_of(unsigned slot) { return VBASE + slot * PAGE; }

static int is_code(unsigned slot) { return slot == 4 || slot == 5 || slot == 7; }

/* Slot `slot` of space a to a frame of the processor's own (a global slot: of every space). */
static void map(unsigned id, unsigned a, unsigned slot)
{
    const uint32_t f = is_code(slot) ? CODE(id, rnd(id) % 4) : DATA(id, rnd(id) % 16);
    const uint32_t g = slot == 6 || slot == 7 ? LO_G : 0;
    for (unsigned k = 0; k < NASID; k++)
        if (g || k == a) {
            noted[id][k][slot] = f;
            table[id][k][slot] = (f & 0x1FFFFFFFu) >> 12 << 6 | LO_C | LO_D | LO_V | g;
        }
}

/* The entry of slot `slot` in space a, if the TLB holds one: made invalid, or (again) the
 * table's pair written over it in place. The space stays the one it was. */
static void changed(unsigned id, unsigned a, unsigned slot, unsigned now, int again)
{
    int32_t i;
    entryhi((va_of(slot) & ~(2 * PAGE - 1)) | (a + 1));
    __asm__ volatile("tlbp; ehb; mfc0 %0, $0" : "=r"(i));
    if (i >= 0) {
        uint32_t lo0 = 0, lo1 = 0;
        if (again) {
            lo0 = table[id][a][slot & ~1u];
            lo1 = table[id][a][slot | 1u];
        } else {
            entryhi(0x80000000u + ((uint32_t)i << 13));
        }
        __asm__ volatile("mtc0 %0, $2; mtc0 %1, $3; ehb; tlbwi; ehb" :: "r"(lo0), "r"(lo1));
    }
    entryhi(now + 1);
}

static void put_code(uint32_t f, uint32_t v)
{
    w32(f, 0x3C020000u | v >> 16);           /* lui   v0, v >> 16 */
    w32(f + 4, 0x34420000u | (v & 0xFFFFu)); /* ori   v0, v0, v   */
    w32(f + 8, 0x03E00008u);                 /* jr    ra          */
    w32(f + 12, 0);                          /* nop               */
    __asm__ volatile("synci 0(%0); sync; ehb" :: "r"(f));
}

static void check(unsigned id, unsigned a)
{
    for (unsigned s = 0; s < 8; s++) {
        const uint32_t va = va_of(s), f = noted[id][a][s];
        if (is_code(s)) {
            const uint32_t want = r32(f) << 16 | (r32(f + 4) & 0xFFFFu);
            if (((uint32_t (*)(void))va)() != want)
                tlb_fail(3);
        } else {
            if (r32(va) != r32(f))
                tlb_fail(1);
            const uint32_t n = r32(f + 8) + 1;
            w32(va + 8, n);
            if (r32(f + 8) != n)
                tlb_fail(2);
        }
    }
    const uint32_t old = __atomic_fetch_add((uint32_t *)va_of(8), 1, __ATOMIC_SEQ_CST);
    hash[id] = (hash[id] ^ old) * 16777619u;
}

/* Fuzz iterations begin here (restore-repeat-mips-tlbsmp): processor 0, once, near its end. */
void tlb_late(void);
__attribute__((noinline)) void tlb_late(void) { __asm__ volatile(""); }

static void uart_hex(uint32_t v)
{
    for (int i = 28; i >= 0; i -= 4)
        *(volatile uint8_t *)UART0 = (uint8_t)"0123456789abcdef"[v >> i & 15];
    *(volatile uint8_t *)UART0 = '\n';
}

void tlb_main(unsigned id)
{
    seed[id] = id + 1;
    hash[id] = 2166136261u;
    for (unsigned i = 0; i < 16; i++)
        w32(DATA(id, i), 0xD0000000u | id << 8 | i);
    for (unsigned i = 0; i < 4; i++)
        put_code(CODE(id, i), 0xC0DE0000u | id << 8 | i);
    for (unsigned a = 0; a < NASID; a++) {
        for (unsigned s = 0; s < 8; s++)
            map(id, a, s);
        table[id][a][8] = (SHARED & 0x1FFFFFFFu) >> 12 << 6 | LO_C | LO_D | LO_V;
    }
    for (unsigned n = 0; n < ROUNDS; n++) {
        const unsigned a = rnd(id) % NASID;
        if (id == 0 && n == ROUNDS - 12)
            tlb_late();
        cur_table[id] = (uint32_t)table[id][a];
        entryhi(a + 1);
        check(id, a);
        const unsigned what = rnd(id) % 6, s = rnd(id) % 6, b = (a + 1) % NASID;
        switch (what) {
        case 0:                             /* a page of this space */
            map(id, a, s);
            changed(id, a, s, a, 0);
            break;
        case 1:                             /* the same, the entry written in place */
            map(id, a, s);
            changed(id, a, s, a, 1);
            break;
        case 2:                             /* a page of another space */
            map(id, b, s);
            changed(id, b, s, a, 0);
            break;
        case 3:                             /* a global page */
        case 4:
            map(id, a, 6 + (s & 1));
            changed(id, a, 6, a, (int)what & 1);
            break;
        default:                            /* the code of a frame */
            put_code(CODE(id, s & 3), 0xC0DE0000u | rnd(id));
            break;
        }
        check(id, a);
    }
    __atomic_fetch_add((uint32_t *)&done, 1, __ATOMIC_SEQ_CST);
    if (id)
        return;
    while (done != NCPU)
        ;
    if (r32(SHARED) != NCPU * ROUNDS * 2)
        tlb_fail(4);
    for (unsigned i = 0; i < NCPU; i++)
        uart_hex(hash[i]);
    w32(FINISHER, 0x5555u);
    for (;;)
        ;
}
