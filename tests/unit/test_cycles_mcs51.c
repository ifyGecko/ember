/*
 * test_cycles_mcs51.c - The 8051's instruction timing on a cycle clock (REDESIGN 19.12, C5
 * and C6).
 *
 * Every opcode, on the 8051 and 8052 reference models, run alone (one instruction, -n 1)
 * on a one-hart machine whose hart counts machine cycles on a cycle clock at 1/12 of the
 * root (the oscillator), on the interpreter and on the JIT: its time in cycles is what the
 * table below says, the timeline moves twelve oscillator periods per cycle, and the
 * instruction count moves by one. Each opcode runs from two machine states that take
 * every conditional branch one way and then the other (JZ/JNZ, JC/JNC, JB/JNB/JBC, CJNE,
 * DJNZ), which an 8051 times alike. The same runs on the instruction clock and on a
 * unit-cost cycle clock cost one per instruction, as before the table. And mcs51-ref's
 * clock options build what its comment says: the root at osc, the hart's cycle clock at
 * 1/12 of it charging the model's column, the timer block on the hart's clock.
 *
 * The table is this test's own transcription of the MCS-51 family user's manual's
 * instruction set table (oscillator periods per instruction form: 12, 24 or 48), written
 * apart from the lifter's opcode map (isa/mcs51/mcs51_lift.c), one row per opcode in the
 * manual's order (arithmetic, logical, data transfer, boolean, branching). The undefined
 * opcode 0xA5 stops into the debugger (the core's TRAP DEBUG): it is charged one cycle.
 *
 * The CIP-51 model the same way on a cycle clock at the root's rate (its system clock),
 * against a second table, cycles_cip51_manual.inc, the test's own transcription of the
 * CIP-51 instruction set summary (clocks not taken / taken), from five states between
 * which every conditional branch goes both ways; whether it went is read from the pc it
 * left (every operand byte 5: a relative target five bytes on). And on clock=cycle
 * mcs51-ref puts its timers on a node at a twelfth of the system clock.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/boards.h"
#include "uam/isa/mcs51.h"
#include "uam/world.h"

static int n_checks, n_failed;
static bool jit_on;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__,       \
                    jit_on ? "jit" : "interpreter");                       \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

/* Oscillator periods per instruction, from the manual's instruction set table. */
typedef struct form { uint8_t op; uint8_t osc; const char *name; } form;
static const form manual[] = {
    { 0x28, 12, "ADD A,R0" },
    { 0x29, 12, "ADD A,R1" },
    { 0x2A, 12, "ADD A,R2" },
    { 0x2B, 12, "ADD A,R3" },
    { 0x2C, 12, "ADD A,R4" },
    { 0x2D, 12, "ADD A,R5" },
    { 0x2E, 12, "ADD A,R6" },
    { 0x2F, 12, "ADD A,R7" },
    { 0x25, 12, "ADD A,direct" },
    { 0x26, 12, "ADD A,@R0" },
    { 0x27, 12, "ADD A,@R1" },
    { 0x24, 12, "ADD A,#data" },
    { 0x38, 12, "ADDC A,R0" },
    { 0x39, 12, "ADDC A,R1" },
    { 0x3A, 12, "ADDC A,R2" },
    { 0x3B, 12, "ADDC A,R3" },
    { 0x3C, 12, "ADDC A,R4" },
    { 0x3D, 12, "ADDC A,R5" },
    { 0x3E, 12, "ADDC A,R6" },
    { 0x3F, 12, "ADDC A,R7" },
    { 0x35, 12, "ADDC A,direct" },
    { 0x36, 12, "ADDC A,@R0" },
    { 0x37, 12, "ADDC A,@R1" },
    { 0x34, 12, "ADDC A,#data" },
    { 0x98, 12, "SUBB A,R0" },
    { 0x99, 12, "SUBB A,R1" },
    { 0x9A, 12, "SUBB A,R2" },
    { 0x9B, 12, "SUBB A,R3" },
    { 0x9C, 12, "SUBB A,R4" },
    { 0x9D, 12, "SUBB A,R5" },
    { 0x9E, 12, "SUBB A,R6" },
    { 0x9F, 12, "SUBB A,R7" },
    { 0x95, 12, "SUBB A,direct" },
    { 0x96, 12, "SUBB A,@R0" },
    { 0x97, 12, "SUBB A,@R1" },
    { 0x94, 12, "SUBB A,#data" },
    { 0x04, 12, "INC A" },
    { 0x08, 12, "INC R0" },
    { 0x09, 12, "INC R1" },
    { 0x0A, 12, "INC R2" },
    { 0x0B, 12, "INC R3" },
    { 0x0C, 12, "INC R4" },
    { 0x0D, 12, "INC R5" },
    { 0x0E, 12, "INC R6" },
    { 0x0F, 12, "INC R7" },
    { 0x05, 12, "INC direct" },
    { 0x06, 12, "INC @R0" },
    { 0x07, 12, "INC @R1" },
    { 0x14, 12, "DEC A" },
    { 0x18, 12, "DEC R0" },
    { 0x19, 12, "DEC R1" },
    { 0x1A, 12, "DEC R2" },
    { 0x1B, 12, "DEC R3" },
    { 0x1C, 12, "DEC R4" },
    { 0x1D, 12, "DEC R5" },
    { 0x1E, 12, "DEC R6" },
    { 0x1F, 12, "DEC R7" },
    { 0x15, 12, "DEC direct" },
    { 0x16, 12, "DEC @R0" },
    { 0x17, 12, "DEC @R1" },
    { 0xA3, 24, "INC DPTR" },
    { 0xA4, 48, "MUL AB" },
    { 0x84, 48, "DIV AB" },
    { 0xD4, 12, "DA A" },
    { 0x58, 12, "ANL A,R0" },
    { 0x59, 12, "ANL A,R1" },
    { 0x5A, 12, "ANL A,R2" },
    { 0x5B, 12, "ANL A,R3" },
    { 0x5C, 12, "ANL A,R4" },
    { 0x5D, 12, "ANL A,R5" },
    { 0x5E, 12, "ANL A,R6" },
    { 0x5F, 12, "ANL A,R7" },
    { 0x55, 12, "ANL A,direct" },
    { 0x56, 12, "ANL A,@R0" },
    { 0x57, 12, "ANL A,@R1" },
    { 0x54, 12, "ANL A,#data" },
    { 0x52, 12, "ANL direct,A" },
    { 0x53, 24, "ANL direct,#data" },
    { 0x48, 12, "ORL A,R0" },
    { 0x49, 12, "ORL A,R1" },
    { 0x4A, 12, "ORL A,R2" },
    { 0x4B, 12, "ORL A,R3" },
    { 0x4C, 12, "ORL A,R4" },
    { 0x4D, 12, "ORL A,R5" },
    { 0x4E, 12, "ORL A,R6" },
    { 0x4F, 12, "ORL A,R7" },
    { 0x45, 12, "ORL A,direct" },
    { 0x46, 12, "ORL A,@R0" },
    { 0x47, 12, "ORL A,@R1" },
    { 0x44, 12, "ORL A,#data" },
    { 0x42, 12, "ORL direct,A" },
    { 0x43, 24, "ORL direct,#data" },
    { 0x68, 12, "XRL A,R0" },
    { 0x69, 12, "XRL A,R1" },
    { 0x6A, 12, "XRL A,R2" },
    { 0x6B, 12, "XRL A,R3" },
    { 0x6C, 12, "XRL A,R4" },
    { 0x6D, 12, "XRL A,R5" },
    { 0x6E, 12, "XRL A,R6" },
    { 0x6F, 12, "XRL A,R7" },
    { 0x65, 12, "XRL A,direct" },
    { 0x66, 12, "XRL A,@R0" },
    { 0x67, 12, "XRL A,@R1" },
    { 0x64, 12, "XRL A,#data" },
    { 0x62, 12, "XRL direct,A" },
    { 0x63, 24, "XRL direct,#data" },
    { 0xE4, 12, "CLR A" },
    { 0xF4, 12, "CPL A" },
    { 0x23, 12, "RL A" },
    { 0x33, 12, "RLC A" },
    { 0x03, 12, "RR A" },
    { 0x13, 12, "RRC A" },
    { 0xC4, 12, "SWAP A" },
    { 0xE8, 12, "MOV A,R0" },
    { 0xE9, 12, "MOV A,R1" },
    { 0xEA, 12, "MOV A,R2" },
    { 0xEB, 12, "MOV A,R3" },
    { 0xEC, 12, "MOV A,R4" },
    { 0xED, 12, "MOV A,R5" },
    { 0xEE, 12, "MOV A,R6" },
    { 0xEF, 12, "MOV A,R7" },
    { 0xE5, 12, "MOV A,direct" },
    { 0xE6, 12, "MOV A,@R0" },
    { 0xE7, 12, "MOV A,@R1" },
    { 0x74, 12, "MOV A,#data" },
    { 0xF8, 12, "MOV R0,A" },
    { 0xF9, 12, "MOV R1,A" },
    { 0xFA, 12, "MOV R2,A" },
    { 0xFB, 12, "MOV R3,A" },
    { 0xFC, 12, "MOV R4,A" },
    { 0xFD, 12, "MOV R5,A" },
    { 0xFE, 12, "MOV R6,A" },
    { 0xFF, 12, "MOV R7,A" },
    { 0xA8, 24, "MOV R0,direct" },
    { 0xA9, 24, "MOV R1,direct" },
    { 0xAA, 24, "MOV R2,direct" },
    { 0xAB, 24, "MOV R3,direct" },
    { 0xAC, 24, "MOV R4,direct" },
    { 0xAD, 24, "MOV R5,direct" },
    { 0xAE, 24, "MOV R6,direct" },
    { 0xAF, 24, "MOV R7,direct" },
    { 0x78, 12, "MOV R0,#data" },
    { 0x79, 12, "MOV R1,#data" },
    { 0x7A, 12, "MOV R2,#data" },
    { 0x7B, 12, "MOV R3,#data" },
    { 0x7C, 12, "MOV R4,#data" },
    { 0x7D, 12, "MOV R5,#data" },
    { 0x7E, 12, "MOV R6,#data" },
    { 0x7F, 12, "MOV R7,#data" },
    { 0xF5, 12, "MOV direct,A" },
    { 0x88, 24, "MOV direct,R0" },
    { 0x89, 24, "MOV direct,R1" },
    { 0x8A, 24, "MOV direct,R2" },
    { 0x8B, 24, "MOV direct,R3" },
    { 0x8C, 24, "MOV direct,R4" },
    { 0x8D, 24, "MOV direct,R5" },
    { 0x8E, 24, "MOV direct,R6" },
    { 0x8F, 24, "MOV direct,R7" },
    { 0x85, 24, "MOV direct,direct" },
    { 0x86, 24, "MOV direct,@R0" },
    { 0x87, 24, "MOV direct,@R1" },
    { 0x75, 24, "MOV direct,#data" },
    { 0xF6, 12, "MOV @R0,A" },
    { 0xF7, 12, "MOV @R1,A" },
    { 0xA6, 24, "MOV @R0,direct" },
    { 0xA7, 24, "MOV @R1,direct" },
    { 0x76, 12, "MOV @R0,#data" },
    { 0x77, 12, "MOV @R1,#data" },
    { 0x90, 24, "MOV DPTR,#data16" },
    { 0x93, 24, "MOVC A,@A+DPTR" },
    { 0x83, 24, "MOVC A,@A+PC" },
    { 0xE2, 24, "MOVX A,@R0" },
    { 0xE3, 24, "MOVX A,@R1" },
    { 0xE0, 24, "MOVX A,@DPTR" },
    { 0xF2, 24, "MOVX @R0,A" },
    { 0xF3, 24, "MOVX @R1,A" },
    { 0xF0, 24, "MOVX @DPTR,A" },
    { 0xC0, 24, "PUSH direct" },
    { 0xD0, 24, "POP direct" },
    { 0xC8, 12, "XCH A,R0" },
    { 0xC9, 12, "XCH A,R1" },
    { 0xCA, 12, "XCH A,R2" },
    { 0xCB, 12, "XCH A,R3" },
    { 0xCC, 12, "XCH A,R4" },
    { 0xCD, 12, "XCH A,R5" },
    { 0xCE, 12, "XCH A,R6" },
    { 0xCF, 12, "XCH A,R7" },
    { 0xC5, 12, "XCH A,direct" },
    { 0xC6, 12, "XCH A,@R0" },
    { 0xC7, 12, "XCH A,@R1" },
    { 0xD6, 12, "XCHD A,@R0" },
    { 0xD7, 12, "XCHD A,@R1" },
    { 0xC3, 12, "CLR C" },
    { 0xC2, 12, "CLR bit" },
    { 0xD3, 12, "SETB C" },
    { 0xD2, 12, "SETB bit" },
    { 0xB3, 12, "CPL C" },
    { 0xB2, 12, "CPL bit" },
    { 0x82, 24, "ANL C,bit" },
    { 0xB0, 24, "ANL C,/bit" },
    { 0x72, 24, "ORL C,bit" },
    { 0xA0, 24, "ORL C,/bit" },
    { 0xA2, 12, "MOV C,bit" },
    { 0x92, 24, "MOV bit,C" },
    { 0x40, 24, "JC rel" },
    { 0x50, 24, "JNC rel" },
    { 0x20, 24, "JB bit,rel" },
    { 0x30, 24, "JNB bit,rel" },
    { 0x10, 24, "JBC bit,rel" },
    { 0x11, 24, "ACALL addr11" },
    { 0x31, 24, "ACALL addr11" },
    { 0x51, 24, "ACALL addr11" },
    { 0x71, 24, "ACALL addr11" },
    { 0x91, 24, "ACALL addr11" },
    { 0xB1, 24, "ACALL addr11" },
    { 0xD1, 24, "ACALL addr11" },
    { 0xF1, 24, "ACALL addr11" },
    { 0x12, 24, "LCALL addr16" },
    { 0x22, 24, "RET" },
    { 0x32, 24, "RETI" },
    { 0x01, 24, "AJMP addr11" },
    { 0x21, 24, "AJMP addr11" },
    { 0x41, 24, "AJMP addr11" },
    { 0x61, 24, "AJMP addr11" },
    { 0x81, 24, "AJMP addr11" },
    { 0xA1, 24, "AJMP addr11" },
    { 0xC1, 24, "AJMP addr11" },
    { 0xE1, 24, "AJMP addr11" },
    { 0x02, 24, "LJMP addr16" },
    { 0x80, 24, "SJMP rel" },
    { 0x73, 24, "JMP @A+DPTR" },
    { 0x60, 24, "JZ rel" },
    { 0x70, 24, "JNZ rel" },
    { 0xB5, 24, "CJNE A,direct,rel" },
    { 0xB4, 24, "CJNE A,#data,rel" },
    { 0xB8, 24, "CJNE R0,#data,rel" },
    { 0xB9, 24, "CJNE R1,#data,rel" },
    { 0xBA, 24, "CJNE R2,#data,rel" },
    { 0xBB, 24, "CJNE R3,#data,rel" },
    { 0xBC, 24, "CJNE R4,#data,rel" },
    { 0xBD, 24, "CJNE R5,#data,rel" },
    { 0xBE, 24, "CJNE R6,#data,rel" },
    { 0xBF, 24, "CJNE R7,#data,rel" },
    { 0xB6, 24, "CJNE @R0,#data,rel" },
    { 0xB7, 24, "CJNE @R1,#data,rel" },
    { 0xD8, 24, "DJNZ R0,rel" },
    { 0xD9, 24, "DJNZ R1,rel" },
    { 0xDA, 24, "DJNZ R2,rel" },
    { 0xDB, 24, "DJNZ R3,rel" },
    { 0xDC, 24, "DJNZ R4,rel" },
    { 0xDD, 24, "DJNZ R5,rel" },
    { 0xDE, 24, "DJNZ R6,rel" },
    { 0xDF, 24, "DJNZ R7,rel" },
    { 0xD5, 24, "DJNZ direct,rel" },
    { 0x00, 12, "NOP" },
    /* 0xA5: reserved */
};

#include "cycles_cip51_manual.inc"

#define UNDEFINED 0xA5u
#define CODE      0x1000u   /* opcode i at CODE + 4 * i */

/* The register file (isa/mcs51/mcs51.h). */
#define REG_A  256u
#define REG_CY 258u

typedef enum { CLOCK_INSN, CLOCK_UNIT, CLOCK_CYCLE } clock_kind;

/* A bare machine of model cfg: code, external data and the SFR pages as RAM, every opcode
 * at its own address followed by its operand bytes `b`; the hart on the clock `k`. */
static uam_machine *rig(const uam_mcs51_config *cfg, clock_kind k, uint8_t b)
{
    uam_machine *m = tm_new(&uam_isa_mcs51);
    if (!m)
        exit(1);
    uam_hart *h = uam_machine_hart(m, 0);
    CHECK(uam_mcs51_configure(h, cfg) == UAM_OK, "%s: configure", cfg->name);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "code", 0, 0x10000) == UAM_OK, "map code");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "xram", UAM_MCS51_XDATA_BASE, 0x10000) == UAM_OK, "map xdata");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "sfr", UAM_MCS51_SFR_BASE, 0x100) == UAM_OK, "map SFRs");
    if (k != CLOCK_INSN) {
        uam_clock *root = uam_machine_clock(m);
        CHECK(uam_clock_set_hz(root, 11059200) == UAM_OK, "the oscillator");
        const unsigned div = k == CLOCK_CYCLE ? uam_mcs51_osc_per_cycle(cfg) : 1;
        CHECK(div == (k == CLOCK_CYCLE && cfg->timing == UAM_MCS51_TIMING_CLASSIC ? 12u : 1u),
              "the model's divider %u", div);
        uam_clock *mc = uam_cycle_clock(m, "hart0.clock", root, 1, div);
        CHECK(mc && uam_hart_set_clock(h, mc) == UAM_OK, "the hart on a cycle clock");
        CHECK(uam_hart_set_unit_cost(h, k == CLOCK_UNIT) == UAM_OK, "unit cost");
    }
    tm_seal_at(m, CODE);
    for (unsigned i = 0; i < 256; i++) {
        const uint8_t bytes[3] = { (uint8_t)i, b, b };
        CHECK(uam_bus_load_bytes(uam_machine_bus(m), CODE + 4 * i, bytes, 3) == UAM_OK, "load");
    }
    if (jit_on)
        CHECK(uam_machine_set_jit(m, true), "the JIT");
    return m;
}

/* The state an opcode starts from: internal RAM, A and CY all `v` (0 or 1). With v = 0 and
 * operand bytes 0 the conditional branches go one way, with v = 1 and operands 5 the other
 * (bit address 0 is bit 0 of byte 0x20; direct address 0 and R0..R7 hold v). */
static void state_a(uam_machine *m, const uam_mcs51_config *cfg, uint8_t v, uint8_t a)
{
    uam_hart *h = uam_machine_hart(m, 0);
    for (unsigned i = 0; i < cfg->iram_size; i++)
        uam_mcs51_iram_write(h, i, v);
    uam_cpu *c = uam_machine_cpu(m, 0);
    c->regfile[REG_A] = a;
    c->regfile[REG_CY] = v & 1;
}
static void state(uam_machine *m, const uam_mcs51_config *cfg, uint8_t v) { state_a(m, cfg, v, v); }

/* Run each opcode alone, from both states, on a fresh machine whose hart is on clock k:
 * `want` gives each opcode's cycles (NULL: one per instruction). */
static void run_all(const uam_mcs51_config *cfg, clock_kind k, const uint8_t *want)
{
    static const char *const kind[] = { "instruction clock", "unit cost", "cycle clock" };
    for (unsigned way = 0; way < 2; way++) {
        uam_machine *m = rig(cfg, k, way ? 5 : 0);
        uam_hart *h = uam_machine_hart(m, 0);
        uam_clock *root = uam_machine_clock(m);
        for (unsigned op = 0; op < 256; op++) {
            state(m, cfg, (uint8_t)way);
            uam_hart_set_pc(h, CODE + 4 * op);
            const uint64_t c0 = uam_hart_cycles(h), i0 = uam_hart_icount(h), t0 = uam_clock_now(root);
            const uam_stop_reason why = uam_machine_run(m, 1);
            const uint64_t dc = uam_hart_cycles(h) - c0, di = uam_hart_icount(h) - i0;
            const uint64_t dt = uam_clock_now(root) - t0;
            const char *n = cfg->name;
            if (op == UNDEFINED)
                CHECK(why == UAM_STOP_DEBUG, "%s 0xA5: stops into the debugger (%s)", n,
                      uam_stop_reason_str(why));
            else
                CHECK(why == UAM_STOP_INSN_LIMIT, "%s 0x%02X: one instruction (%s)", n, op,
                      uam_stop_reason_str(why));
            CHECK(di == 1, "%s 0x%02X on the %s: %llu instructions", n, op, kind[k], ULL(di));
            if (k == CLOCK_INSN) {
                CHECK(dc == 0 && dt == 1, "%s 0x%02X on the instruction clock: %llu cycles, %llu ticks",
                      n, op, ULL(dc), ULL(dt));
                continue;
            }
            const uint64_t w = want ? want[op] : 1;
            CHECK(dc == w, "%s 0x%02X on the %s (state %u): %llu cycles, the manual %llu", n, op,
                  kind[k], way, ULL(dc), ULL(w));
            CHECK(dt == w * (k == CLOCK_CYCLE ? 12u : 1u), "%s 0x%02X: %llu root ticks for %llu cycles",
                  n, op, ULL(dt), ULL(w));
        }
        uam_exec_stats st;
        uam_hart_get_stats(h, &st);
        CHECK(jit_on ? st.blocks_native >= 255 && !st.blocks_interp : !st.blocks_native,
              "%s on the %s: %llu blocks native, %llu interpreted", cfg->name, kind[k],
              ULL(st.blocks_native), ULL(st.blocks_interp));
        tm_free(m);
    }
}

/* The CIP-51: every opcode alone, operand bytes 5, from five states (internal RAM v, A a,
 * CY v & 1): JC/JNC, JZ/JNZ, JB/JNB/JBC (bit 5 of byte 0x20), CJNE (5 against A, R5,
 * Rn and @Ri) and DJNZ each go both ways between them. `want`/`taken`: the clocks. */
static void run_cip51(const uint8_t *want, const uint8_t *want_taken)
{
    static const uint8_t st[5][2] = { { 0, 0 }, { 1, 1 }, { 5, 5 }, { 0xFF, 0xFF }, { 0, 1 } };
    const uam_mcs51_config *cfg = &uam_mcs51_cip51_ref;
    uint8_t seen[256] = { 0 };
    for (unsigned way = 0; way < 5; way++) {
        uam_machine *m = rig(cfg, CLOCK_CYCLE, 5);
        uam_hart *h = uam_machine_hart(m, 0);
        uam_clock *root = uam_machine_clock(m);
        for (unsigned op = 0; op < 256; op++) {
            state_a(m, cfg, st[way][0], st[way][1]);
            const uint16_t at = (uint16_t)(CODE + 4 * op);
            uam_hart_set_pc(h, at);
            const uint64_t c0 = uam_hart_cycles(h), t0 = uam_clock_now(root);
            uam_machine_run(m, 1);
            const uint64_t dc = uam_hart_cycles(h) - c0, dt = uam_clock_now(root) - t0;
            /* a conditional branch: taken if it left for its target, five bytes on */
            const bool two = op == 0x40 || op == 0x50 || op == 0x60 || op == 0x70 || (op & 0xF8) == 0xD8;
            const bool three = op == 0x10 || op == 0x20 || op == 0x30 || (op >= 0xB4 && op <= 0xBF) || op == 0xD5;
            int tk = -1;
            if (two || three) {
                const uint16_t next = (uint16_t)(at + (two ? 2 : 3)), pc = (uint16_t)uam_hart_pc(h);
                CHECK(pc == next || pc == next + 5, "cip51 0x%02X: pc %04X", op, pc);
                tk = pc != next;
                seen[op] |= (uint8_t)(1u << tk);
            }
            const uint64_t w = tk == 1 ? want_taken[op] : want[op];
            CHECK(dc == w && dt == w, "cip51 0x%02X (state %u%s): %llu clocks, %llu root ticks, the summary %llu",
                  op, way, tk == 1 ? ", taken" : tk == 0 ? ", not taken" : "", ULL(dc), ULL(dt), ULL(w));
        }
        tm_free(m);
    }
    for (unsigned op = 0; op < 256; op++) {
        CHECK(!want_taken[op] || seen[op] == 3, "cip51 0x%02X: taken and not taken both run (%u)", op, seen[op]);
        CHECK(!seen[op] || want_taken[op], "cip51 0x%02X: a branch the summary gives no taken time", op);
    }
}

/* mcs51-ref built with options; NULL if the board refuses them. */
static uam_world *board(const char *model, const char *clock, const char *osc)
{
    uam_board_option o[3] = { { "model", model } };
    size_t n = 1;
    if (clock)
        o[n++] = (uam_board_option){ "clock", clock };
    if (osc)
        o[n++] = (uam_board_option){ "osc", osc };
    uam_world *w = uam_world_new();
    const uam_board_config cfg = { .options = o, .n_options = n };
    if (uam_board_mcs51_ref.build(w, &cfg) != UAM_OK || uam_world_seal(w) != UAM_OK) {
        uam_world_free(w);
        return NULL;
    }
    return w;
}

static void test_board(void)
{
    static const struct { const char *clock, *osc; uint64_t hz; bool cyc; } cases[] = {
        { NULL, NULL, UAM_CLOCK_DEFAULT_HZ, false },
        { "insn", NULL, UAM_CLOCK_DEFAULT_HZ, false },
        { "cycle", NULL, 11059200, true },
        { "cycle", "24000000", 24000000, true },
        { "insn", "12000000", 12000000, false },
        { "unit", "12000000", 12000000, false },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(cases); i++) {
        uam_world *w = board("8052", cases[i].clock, cases[i].osc);
        CHECK(w, "mcs51-ref clock=%s osc=%s builds", cases[i].clock, cases[i].osc);
        if (!w)
            continue;
        uam_machine *m = uam_world_machine(w, 0);
        uam_clock *root = uam_machine_clock(m), *hc = uam_hart_clock(uam_machine_hart(m, 0));
        CHECK(uam_clock_hz(root) == cases[i].hz, "clock=%s osc=%s: the root at %llu Hz", cases[i].clock,
              cases[i].osc, ULL(uam_clock_hz(root)));
        uam_clock *tc = uam_device_clock(uam_device_of(uam_machine_find(m, "timer")));
        if (cases[i].cyc) {
            uint64_t num, den;
            uam_clock_rate(hc, &num, &den);
            CHECK(hc != root && num * 12 == cases[i].hz * den, "the hart's clock at osc / 12: %llu / %llu",
                  ULL(num), ULL(den));
            CHECK(tc == hc, "the timers count on the hart's clock");
        } else {
            CHECK(tc == root, "clock=%s: the timers on the root", cases[i].clock);
        }
        uam_world_free(w);
    }
    uam_world *w = board("cip51", "cycle", NULL);
    CHECK(w, "cip51 on clock=cycle builds");
    if (w) {
        uam_machine *m = uam_world_machine(w, 0);
        uam_clock *root = uam_machine_clock(m), *hc = uam_hart_clock(uam_machine_hart(m, 0));
        uam_clock *tc = uam_device_clock(uam_device_of(uam_machine_find(m, "timer")));
        uint64_t num, den;
        uam_clock_rate(hc, &num, &den);
        CHECK(uam_clock_hz(root) == 11059200 && hc != root && num == 11059200 * den,
              "cip51: the hart's clock at the system clock, %llu / %llu", ULL(num), ULL(den));
        uam_clock_rate(tc, &num, &den);
        CHECK(tc != hc && tc != root && uam_clock_parent(tc) == root && num * 12 == 11059200 * den,
              "cip51: the timers on a node at a twelfth of it, %llu / %llu", ULL(num), ULL(den));
        uam_world_free(w);
    }
    CHECK(!board("8052", "cycle", "0"), "osc=0 refused");
    CHECK(!board("8052", "cycle", "12MHz"), "osc=12MHz refused");
    CHECK(!board("8052", "cycles", NULL), "clock=cycles refused");
}

int main(void)
{
    test_board();
    /* the manual's table, by opcode: every opcode once but the undefined one */
    uint8_t cycles[256] = { 0 };
    for (size_t i = 0; i < UAM_ARRAY_LEN(manual); i++) {
        const form *f = &manual[i];
        CHECK(f->osc == 12 || f->osc == 24 || f->osc == 48, "%s: %u periods", f->name, f->osc);
        CHECK(!cycles[f->op] && f->op != UNDEFINED, "%s: 0x%02X twice", f->name, f->op);
        cycles[f->op] = (uint8_t)(f->osc / 12);
    }
    for (unsigned op = 0; op < 256; op++)
        CHECK(op == UNDEFINED || cycles[op], "0x%02X: not in the table", op);
    cycles[UNDEFINED] = 1;

    static const uam_mcs51_config *const models[] = { &uam_mcs51_8051_ref, &uam_mcs51_8052_ref };
    for (int j = 0; j < 2; j++) {
        jit_on = j;
        for (size_t mi = 0; mi < UAM_ARRAY_LEN(models); mi++) {
            CHECK(models[mi]->timing == UAM_MCS51_TIMING_CLASSIC, "%s: the classic column", models[mi]->name);
            run_all(models[mi], CLOCK_CYCLE, cycles);
            run_all(models[mi], CLOCK_UNIT, NULL);
            run_all(models[mi], CLOCK_INSN, NULL);
        }
    }
    /* the CIP-51's summary, by opcode, the same way */
    uint8_t clocks[256] = { 0 }, taken[256] = { 0 };
    for (size_t i = 0; i < UAM_ARRAY_LEN(cip51_manual); i++) {
        const cip_form *f = &cip51_manual[i];
        CHECK(f->clocks >= 1 && f->clocks <= 8 && (!f->taken || f->taken == f->clocks + 1), "%s: %u/%u",
              f->name, f->clocks, f->taken);
        CHECK(!clocks[f->op] && f->op != UNDEFINED, "%s: 0x%02X twice", f->name, f->op);
        clocks[f->op] = f->clocks;
        taken[f->op] = f->taken;
    }
    for (unsigned op = 0; op < 256; op++)
        CHECK(op == UNDEFINED || clocks[op], "cip51 0x%02X: not in the table", op);
    clocks[UNDEFINED] = 1;
    CHECK(uam_mcs51_cip51_ref.timing == UAM_MCS51_TIMING_CIP51, "cip51: the CIP-51 column");
    for (int j = 0; j < 2; j++) {
        jit_on = j;
        run_cip51(clocks, taken);
        run_all(&uam_mcs51_cip51_ref, CLOCK_UNIT, NULL);
        run_all(&uam_mcs51_cip51_ref, CLOCK_INSN, NULL);
    }
    printf("test_cycles_mcs51: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
