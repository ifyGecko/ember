/*
 * test_trace_bus.c - The runner's device trace on a bus-timed hart (src/runner/trace.c,
 * REDESIGN 23.5 and 23.18): `--trace mmio` gives each access's cycle (" cycle=N") on a hart
 * with bus timing, the cycle inside the instruction the access was made at, before any stall
 * the device added; on a hart without it (a cycle clock, the instruction clock) the lines are
 * as they were, with no cycle.
 *
 * The rig: a 6502 (NMOS) and a Z80, each one hart on a cycle clock, a code RAM and a logging
 * memory device (tests/boards/busram.h) that logs every access with its time (uam_device_now
 * on the hart's clock) and may stall each by some cycles. A loop of loads, stores and
 * read-modify-writes into the device (on the 6502 an indexed read across a page, its dummy
 * read; NMOS INC's dummy write), run on the interpreter and the JIT, with stalls of 0, 1 and
 * 3 cycles: every trace line matches the device's log entry for the same access (direction,
 * address, value) and its cycle is the time the device logged.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/bus.h"
#include "uam/clock.h"
#include "uam/isa/m6502.h"
#include "uam/isa/z80.h"

#include "busram.h"
#include "trace.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            if (n_failed < 40) {                                           \
                fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);       \
                fprintf(stderr, __VA_ARGS__);                              \
                fputc('\n', stderr);                                       \
            }                                                              \
        }                                                                  \
    } while (0)

typedef enum { ISA_6502, ISA_Z80 } isa_id;
typedef enum { CLK_INSN, CLK_CYCLE, CLK_BUS } clk_id;   /* the instruction clock, a cycle
                                                         * clock, a cycle clock with bus timing */

/* 6502 at 0x1000: LDA $10; STA $0200; INC $11; LDX #$90; LDA $0280,X; JMP $1000 */
static const uint8_t code_6502[] = {
    0xA5, 0x10, 0x8D, 0x00, 0x02, 0xE6, 0x11, 0xA2, 0x90, 0xBD, 0x80, 0x02, 0x4C, 0x00, 0x10,
};
/* Z80 at 0x0100: LD A,(8010); LD (8020),A; LD HL,(8030); LD (8040),HL; LD HL,8050; INC (HL);
 * JP 0100 */
static const uint8_t code_z80[] = {
    0x3A, 0x10, 0x80, 0x32, 0x20, 0x80, 0x2A, 0x30, 0x80, 0x22, 0x40, 0x80, 0x21, 0x50, 0x80,
    0x34, 0xC3, 0x00, 0x01,
};

static rtrace rt;

static void run_one(isa_id isa, clk_id clk, bool jit, uint64_t stall)
{
    const char *what = isa == ISA_6502 ? "6502" : "z80";
    const uint32_t code_at = isa == ISA_6502 ? 0x1000 : 0x0100;
    const uint32_t dev_at = isa == ISA_6502 ? 0x0000 : 0x8000;
    uam_machine *m = tm_new(isa == ISA_6502 ? &uam_isa_m6502 : &uam_isa_z80);
    if (!m)
        exit(1);
    uam_hart *h = uam_machine_hart(m, 0);
    if (isa == ISA_6502)
        CHECK(uam_m6502_configure(h, &uam_m6502_nmos) == UAM_OK, "configure");
    uam_clock *root = uam_machine_clock(m);
    CHECK(uam_clock_set_hz(root, 1000000) == UAM_OK, "the clock");
    uam_clock *hc = root;
    if (clk != CLK_INSN) {
        hc = uam_cycle_clock(m, "hart0.clock", root, 1, 1);
        CHECK(hc && uam_hart_set_clock(h, hc) == UAM_OK && uam_hart_set_unit_cost(h, false) == UAM_OK
              && uam_hart_set_bus_timing(h, clk == CLK_BUS) == UAM_OK, "%s: the hart's clock", what);
    }
    uam_space *sp = uam_machine_space(m);
    CHECK(uam_space_map_ram(sp, "code", code_at, 0x1000) == UAM_OK, "code RAM");
    uam_device *d = test_busram_create(m, "mem", dev_at, 0x1000);
    CHECK(d && uam_space_map_device(sp, d, dev_at, 0x1000, NULL) == UAM_OK
          && (hc == root || uam_device_set_clock(d, hc) == UAM_OK), "%s: the device", what);
    if (stall)
        CHECK(test_busram_set_stall(d, stall) == UAM_OK, "the stall");
    for (unsigned i = 0; i < 0x1000; i++)
        test_busram_bytes(d)[i] = (uint8_t)(i * 7 + 3);
    tm_seal_at(m, code_at);
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "the JIT");
    uam_bus_load_bytes(uam_machine_bus(m), code_at, isa == ISA_6502 ? code_6502 : code_z80,
                       isa == ISA_6502 ? sizeof(code_6502) : sizeof(code_z80));
    uam_hart_flush(h);

    FILE *out = tmpfile();
    memset(&rt, 0, sizeof(rt));
    rt.flags = RT_MMIO;
    CHECK(out && rtrace_place(&rt, m, NULL, out), "the trace placed");
    uam_machine_run(m, 400);
    rtrace_finish(&rt);
    rtrace_remove(&rt);
    fflush(out);
    rewind(out);

    size_t n;
    const test_busram_entry *log = test_busram_log(d, &n, NULL);
    char line[512];
    size_t k = 0, with_cycle = 0;
    bool bad = false;
    while (fgets(line, sizeof(line), out)) {
        char dir;
        unsigned size;
        unsigned long long addr, val;
        if (sscanf(line, "mmio: %c %u 0x%llx", &dir, &size, &addr) != 3)
            continue;
        const char *eq = strstr(line, " = 0x");
        val = eq ? strtoull(eq + 5, NULL, 16) : ~0ull;
        const char *cy = strstr(line, " cycle=");
        if (cy)
            with_cycle++;
        if (k >= n) {
            CHECK(false, "%s %s%s stall %" PRIu64 ": a trace line past the device's log: %s", what,
                  clk == CLK_BUS ? "bus" : "plain", jit ? " jit" : "", stall, line);
            bad = true;
            break;
        }
        const test_busram_entry *e = &log[k++];
        const bool same = (dir == 'w') == e->write && size == 1 && addr == e->addr && val == e->value;
        CHECK(same, "%s stall %" PRIu64 ": line %zu (%s) is not the device's access (%c 0x%x = 0x%02x)",
              what, stall, k, line, e->write ? 'w' : 'r', e->addr, e->value);
        if (clk == CLK_BUS && cy) {
            const uint64_t c = strtoull(cy + 7, NULL, 10);
            CHECK(c == e->time, "%s%s stall %" PRIu64 ": access %zu (%c 0x%x) at cycle %" PRIu64
                  " in the trace, %" PRIu64 " in the device's log", what, jit ? " jit" : "", stall,
                  k, e->write ? 'w' : 'r', e->addr, c, e->time);
        }
        if (!same)
            bad = true;
    }
    fclose(out);
    CHECK(bad || k == n, "%s: %zu lines for %zu accesses", what, k, n);
    CHECK(n > 40, "%s: the loop made its accesses (%zu)", what, n);
    if (clk == CLK_BUS)
        CHECK(with_cycle == k, "%s%s: every line on a bus-timed hart has its cycle (%zu of %zu)",
              what, jit ? " jit" : "", with_cycle, k);
    else
        CHECK(with_cycle == 0, "%s: no line on a hart without bus timing has a cycle (%zu)", what,
              with_cycle);
    tm_free(m);
}

int main(void)
{
    static const uint64_t stalls[] = { 0, 1, 3 };
    for (int isa = ISA_6502; isa <= ISA_Z80; isa++)
        for (int jit = 0; jit < 2; jit++) {
            for (size_t s = 0; s < sizeof(stalls) / sizeof(stalls[0]); s++)
                run_one((isa_id)isa, CLK_BUS, jit, stalls[s]);
            run_one((isa_id)isa, CLK_CYCLE, jit, 2);
            run_one((isa_id)isa, CLK_INSN, jit, 0);
        }
    printf("trace_bus: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
