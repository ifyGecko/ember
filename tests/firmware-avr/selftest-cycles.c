/*
 * selftest-cycles.c - The 8-bit AVR's instruction timing, measured with the board's own
 * timer, for each avr-ref model (built for the part meson.build names). Run on avr-ref
 * with -o clock=cycle: the hart counts clocks, and the timer counts those clocks.
 *
 *  1. A fixed sequence (seq, below), branches taken and not, skips over one and two words
 *     and not, calls and returns, loads and stores in SRAM and in the I/O space, timed
 *     by the timer: the store of LOAD's low byte starts a period of 0x10000 clocks at the
 *     end of that store, and the load of COUNT's low byte reads it at the end of that
 *     load, so it reads 0x100 - E, E the clocks of the instructions after the store up to
 *     and including the load. Each line's clocks are written beside it, per core column
 *     of the AVR Instruction Set Manual (e, e+ with its 22-bit PC, xm, xt, rc), and E is
 *     their sum.
 *  2. A counting loop of 5 clocks a pass (SUBI, SBCI, TST, BREQ taken) that ends once
 *     the timer's interrupt, one-shot after 2003 clocks, sets r19 (worked out at loop).
 *
 * Output goes to the UART; the result to the test finisher (0x55 passes, a byte at
 * offset 9 fails with the failing part's number).
 */
#include <stdint.h>
#include <avr/io.h>

#define DEV(o) (*(volatile uint8_t *)(DEV_BASE + (o)))
#define UART_THR DEV(0x00)
#define UART_LSR DEV(0x05)
#define FIN_PASS DEV(0x08)
#define FIN_FAIL DEV(0x09)
#define TIMER_A (DEV_BASE + 0x10)
#define TIMER(o) DEV(0x10 + (o))
#define STR_(x) #x
#define STR(x) STR_(x)

/* E per model: the sums of the columns in seq. */
#if defined(__AVR_ATmega328P__)
#define SEQ_E 102   /* e:   part A 64, part B 34, end 4 */
#elif defined(__AVR_ATmega2560__)
#define SEQ_E 108   /* e+:  part A 68, part B 36, end 4 */
#elif defined(__AVR_ATxmega128A1U__)
#define SEQ_E 105   /* xm:  part A 65, part B 37, end 3 */
#elif defined(__AVR_ATmega4809__)
#define SEQ_E 96    /* xt:  part A 58, part B 34, end 4 */
#elif defined(__AVR_ATtiny40__)
#define SEQ_E 71    /* rc:  part A 67, end 4 */
#else
#error "a part avr-ref models"
#endif

static void putc_(char c) { while (!(UART_LSR & 0x20)) {} UART_THR = (uint8_t)c; }
static void puts_(const char *s) { for (; *s; s++) { if (*s == '\n') putc_('\r'); putc_(*s); } }
static void puthex(uint16_t v)
{
    static const char d[] = "0123456789abcdef";
    for (int8_t i = 12; i >= 0; i -= 4)
        putc_(d[(v >> i) & 0xF]);
}

volatile uint8_t buf[24] = { 0x5A, 0x11, 0x22, 0x33 };
volatile uint8_t seq_count, loop_lo, loop_hi;
#if !defined(__AVR_TINY__)
const uint8_t tbl[2] __attribute__((used, section(".progmem.data"))) = { 0x77, 0x88 };   /* LPM's */
#endif

/*
 * seq: registers saved and restored around the timed part. Columns: e e+ xm xt rc.
 * X = buf (SRAM), Y = buf + 16 (SRAM), Z = the timer's LOAD; r18 = 0, r23 = 0.
 * I/O 0x1E is general-purpose storage, bit 0 clear.
 */
__asm__(
    "    .section .text.seq,\"ax\",@progbits\n"
    "    .global seq\n"
    "seq:\n"
#if !defined(__AVR_TINY__)
    "    push r0\n    push r1\n"
#endif
    "    push r16\n    push r17\n    push r18\n    push r19\n    push r20\n    push r21\n"
    "    push r22\n    push r23\n    push r24\n    push r25\n    push r26\n    push r27\n"
    "    push r28\n    push r29\n    push r30\n    push r31\n"
    "    ldi  r26, lo8(buf)\n    ldi  r27, hi8(buf)\n"
    "    ldi  r28, lo8(buf+16)\n  ldi  r29, hi8(buf+16)\n"
    "    ldi  r30, lo8(" STR(TIMER_A) "+8)\n    ldi  r31, hi8(" STR(TIMER_A) "+8)\n"
    "    ldi  r18, 0\n    ldi  r23, 0\n"
    "    cbi  0x1E, 0\n"
    "    ldi  r16, 1\n"
    /* LOAD = 0x10000: bytes 3, 2, 1 first (each starts a period, the last one counts) */
    "    ldi  r30, lo8(" STR(TIMER_A) "+0xB)\n    st   Z, r18\n"
    "    ldi  r30, lo8(" STR(TIMER_A) "+0xA)\n    st   Z, r16\n"
    "    ldi  r30, lo8(" STR(TIMER_A) "+0x9)\n    st   Z, r18\n"
    "    ldi  r30, lo8(" STR(TIMER_A) "+0x0)\n    st   Z, r16\n"   /* CTRL = EN */
    "    ldi  r30, lo8(" STR(TIMER_A) "+0x8)\n"
    "    st   Z, r18\n"                    /* start: the period begins at its end */
    /* part A, every model                                e  e+ xm xt rc */
    "    nop\n"                                       /*  1  1  1  1  1 */
    "    ldi  r20, 5\n"                               /*  1  1  1  1  1 */
    "1:  dec  r20\n"                                  /*  5  5  5  5  5 (5 passes) */
    "    brne 1b\n"                                   /*  9  9  9  9  9 (4 taken, 1 not) */
    "    ld   r21, X+\n"                              /*  2  2  2  2  3 (SRAM) */
    "    st   -Y, r21\n"                              /*  2  2  2  1  2 */
    "    push r21\n"                                  /*  2  2  1  1  1 */
    "    pop  r22\n"                                  /*  2  2  2  2  3 */
    "    cpse r21, r22\n"                             /*  2  2  2  2  2 (equal: skips a word) */
    "    nop\n"                                       /*  -  -  -  -  - (skipped) */
    "    cpse r21, r20\n"                             /*  1  1  1  1  1 (r20 = 0: no skip) */
    "    inc  r23\n"                                  /*  1  1  1  1  1 */
    "    sbrs r23, 7\n"                               /*  1  1  1  1  1 (clear: no skip) */
    "    rjmp 2f\n"                                   /*  2  2  2  2  2 */
    "    nop\n"
    "2:  rcall seq_sub\n"                             /*  3  4  3  2  3 */
    /*   seq_sub: ret                                     4  5  5  4  6 */
    "    ldi  r30, pm_lo8(seq_sub)\n"                 /*  1  1  1  1  1 */
    "    ldi  r31, pm_hi8(seq_sub)\n"                 /*  1  1  1  1  1 */
    "    icall\n"                                     /*  3  4  3  2  3 */
    /*   seq_sub: ret                                     4  5  5  4  6 */
    "    ldi  r30, pm_lo8(3f)\n"                      /*  1  1  1  1  1 */
    "    ldi  r31, pm_hi8(3f)\n"                      /*  1  1  1  1  1 */
    "    ijmp\n"                                      /*  2  2  2  2  2 */
    "    nop\n"
    "3:  tst  r18\n"                                  /*  1  1  1  1  1 */
    "    breq 4f\n"                                   /*  2  2  2  2  2 (taken) */
    "    nop\n"
    "4:  brne 5f\n"                                   /*  1  1  1  1  1 (not taken) */
    "    sbrc r23, 0\n"                               /*  1  1  1  1  1 (set: no skip) */
    "    nop\n"                                       /*  1  1  1  1  1 */
    "5:  sbi  0x1E, 0\n"                              /*  2  2  1  1  1 */
    "    sbic 0x1E, 0\n"                              /*  1  1  2  1  1 (set: no skip) */
    "    cbi  0x1E, 0\n"                              /*  2  2  1  1  1 */
    "    sbis 0x1E, 0\n"                              /*  1  1  2  1  1 (clear: no skip) */
    "    nop\n"                                       /*  1  1  1  1  1 */
    /*                                           part A: 64 68 65 58 67 */
#if !defined(__AVR_TINY__)
    /* part B, not on AVRrc                                e  e+ xm xt */
    "    mul  r21, r22\n"                             /*  2  2  2  2 */
    "    clr  r1\n"                                   /*  1  1  1  1 */
    "    adiw r26, 1\n"                               /*  2  2  2  2 */
    "    ldd  r21, Y+1\n"                             /*  2  2  3  2 (SRAM) */
    "    std  Y+2, r21\n"                             /*  2  2  2  1 */
    "    lds  r22, buf\n"                             /*  2  2  3  3 (SRAM) */
    "    lds  r22, " STR(TIMER_A) "+4\n"              /*  2  2  2  3 (xm: in the I/O space) */
    "    sts  buf+3, r22\n"                           /*  2  2  2  2 */
    "    cpse r21, r21\n"                             /*  3  3  3  3 (skips two words) */
    "    lds  r0, buf\n"                              /*  -  -  -  - */
    "    call seq_sub\n"                              /*  4  5  4  3 */
    /*   seq_sub: ret                                     4  5  5  4 */
    "    jmp  6f\n"                                   /*  3  3  3  3 */
    "    nop\n"
    "6:  ldi  r30, lo8(tbl)\n"                        /*  1  1  1  1 */
    "    ldi  r31, hi8(tbl)\n"                        /*  1  1  1  1 */
    "    lpm  r21, Z\n"                               /*  3  3  3  3 */
    /*                                           part B: 34 36 37 34 */
#endif
    /* the end                                             e  e+ xm xt rc */
    "    ldi  r30, lo8(" STR(TIMER_A) "+0xC)\n"       /*  1  1  1  1  1 */
    "    ldi  r31, hi8(" STR(TIMER_A) "+0xC)\n"       /*  1  1  1  1  1 */
    "    ld   r24, Z\n"                               /*  2  2  1  2  2 (xm: I/O; rc: past it) */
    "    sts  seq_count, r24\n"
    "    ldi  r30, lo8(" STR(TIMER_A) "+0x0)\n    st   Z, r18\n"   /* CTRL = 0 */
    "    pop  r31\n    pop  r30\n    pop  r29\n    pop  r28\n    pop  r27\n    pop  r26\n"
    "    pop  r25\n    pop  r24\n    pop  r23\n    pop  r22\n    pop  r21\n    pop  r20\n"
    "    pop  r19\n    pop  r18\n    pop  r17\n    pop  r16\n"
#if !defined(__AVR_TINY__)
    "    pop  r1\n    pop  r0\n"
#endif
    "    ret\n"
    "seq_sub:\n"
    "    ret\n"
    "    .text\n");

/*
 * loop: the timer one-shot after N = 2003 clocks with its interrupt, from the end of the
 * store that sets EN. A pass is SUBI 1, SBCI 1, TST 1, BREQ 2 (taken), so pass k's
 * instructions end at 5(k-1) + 1, + 2, + 3 and 5k. The interrupt is taken at the first
 * of those at or past N (taking it costs no clocks here): 2003 = 5 * 400 + 3, after the
 * TST of pass 401, which saw r19 clear, so its BREQ is taken; pass 402's TST sees r19
 * set and the loop ends: 402 passes (taken one boundary sooner, 401).
 */
#define LOOP_N 2003
#define LOOP_PASSES 402
__asm__(
    "    .section .text.loop,\"ax\",@progbits\n"
    "    .global loop\n"
    "loop:\n"
    "    push r16\n    push r18\n    push r19\n    push r24\n    push r25\n"
    "    push r30\n    push r31\n"
    "    ldi  r18, 0\n    ldi  r19, 0\n    ldi  r24, 0\n    ldi  r25, 0\n"
    "    ldi  r30, lo8(" STR(TIMER_A) "+0xB)\n    ldi  r31, hi8(" STR(TIMER_A) ")\n"
    "    st   Z, r18\n"
    "    ldi  r30, lo8(" STR(TIMER_A) "+0xA)\n    st   Z, r18\n"
    "    ldi  r16, hi8(" STR(LOOP_N) ")\n    ldi  r30, lo8(" STR(TIMER_A) "+0x9)\n    st   Z, r16\n"
    "    ldi  r16, lo8(" STR(LOOP_N) ")\n    ldi  r30, lo8(" STR(TIMER_A) "+0x8)\n    st   Z, r16\n"
    "    ldi  r30, lo8(" STR(TIMER_A) "+0x0)\n"
    "    ldi  r16, 0x05\n"                 /* EN | IE, one-shot */
    "    sei\n"
    "    st   Z, r16\n"                    /* the period begins at its end */
    "1:  subi r24, 0xFF\n"
    "    sbci r25, 0xFF\n"
    "    tst  r19\n"
    "    breq 1b\n"
    "    cli\n"
    "    st   Z, r18\n"                    /* CTRL = 0 */
    "    sts  loop_lo, r24\n    sts  loop_hi, r25\n"
    "    pop  r31\n    pop  r30\n    pop  r25\n    pop  r24\n    pop  r19\n    pop  r18\n"
    "    pop  r16\n"
    "    ret\n"
    "    .global __vector_2\n"
    "__vector_2:\n"
    "    ldi  r19, 1\n"
    "    reti\n"
    "    .text\n");

void seq(void);
void loop(void);

int main(void)
{
    uint8_t fail = 0;
    puts_("AVR cycle self-test, model " MODEL_NAME "\n");
#if defined(__AVR_ATxmega128A1U__)
    *(volatile uint8_t *)0xA2 = 0x01;   /* PMIC.CTRL: LOLVLEN */
#endif
    seq();
    const uint8_t want = (uint8_t)(0x100 - SEQ_E);
    puts_("1. sequence: ");
    puthex(seq_count);
    puts_(seq_count == want ? " ok\n" : " FAIL\n");
    fail |= seq_count != want;
    if (buf[15] != 0x5A) {   /* ST -Y's store */
        puts_("1. store FAIL\n");
        fail |= 1;
    }
    loop();
    const uint16_t passes = (uint16_t)(loop_hi << 8 | loop_lo);
    puts_("2. loop: ");
    puthex(passes);
    puts_(passes == LOOP_PASSES ? " ok\n" : " FAIL\n");
    fail |= (passes != LOOP_PASSES) << 1;
    if (fail) {
        FIN_FAIL = fail;
    } else {
        puts_("SELFTEST PASS\n");
        FIN_PASS = 0x55;
    }
    for (;;)
        __asm__ volatile("sleep");
}
