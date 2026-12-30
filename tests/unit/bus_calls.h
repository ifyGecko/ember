/*
 * bus_calls.h - A handler of calls (uam/calls.h) for the bus-timing tests of the 6502 and the
 * Z80 (test_bus_6502, test_bus_z80; REDESIGN 26.3, 26.16 S2): the tests' generated programs
 * with BRK and RST in them, an instrument answering most. What it does is decided by the call,
 * the accumulator and the state it keeps from call to call (saved in snapshots), so that two
 * runs agree only if every call before was made alike:
 *   - declines one call in five, having changed nothing;
 *   - writes a byte into a logging memory (its log: the hart's time inside the handler);
 *   - charges 0 to BUS_CALLS_MAX cycles;
 *   - and one of: raises the interrupt line, writes the accumulator, sends the hart elsewhere,
 *     arms a steal, nothing.
 * With `plain` it answers every call, writes the byte and charges `charge`; with `raise` too it
 * raises the line. With `decline` it declines every call.
 */
#ifndef BUS_CALLS_H
#define BUS_CALLS_H

#include <stdlib.h>

#include "uam/calls.h"
#include "uam/clock.h"
#include "uam/hart.h"
#include "uam/instrument.h"
#include "uam/machine.h"
#include "uam/space.h"
#include "uam/state.h"

#define BUS_CALLS_MAX 12u

typedef struct bus_calls {
    uam_machine *m;
    const char  *acc;       /* the register it reads and writes, and its bits */
    uint64_t     acc_mask;
    uint32_t     line_at;   /* a write of bit 0 there drives the interrupt line */
    uint32_t     mark;      /* 8 bytes of logging memory */
    uint64_t     elsewhere; /* a pc */
    bool         plain, raise, decline;
    uint32_t     charge;
    uint64_t     kept;      /* the state */
    uint64_t     answered, declined;   /* of this object: never restored */
} bus_calls;

static uam_call_verdict bus_calls_serve(void *ctx, uam_hart *h, uam_call *c)
{
    bus_calls *b = ctx;
    uam_space *sp = uam_machine_space(b->m);
    uint64_t a = 0;
    if (uam_hart_reg_read(h, b->acc, &a) != UAM_OK)
        abort();
    const uint64_t now = uam_clock_now(uam_machine_clock(b->m));
    if (b->decline) {
        b->declined++;
        return UAM_CALL_DECLINED;
    }
    if (b->plain) {
        uam_space_write(sp, b->mark, 1, UAM_ACC_LE, c->number & 0xFF);
        if (b->raise)
            uam_space_write(sp, b->line_at, 1, UAM_ACC_LE, 1);
        c->cycles = b->charge;
        b->answered++;
        return UAM_CALL_ANSWERED;
    }
    const uint64_t mix = (b->kept ^ (c->number + 1) * 0x9E37u ^ (a << 3) ^ c->pc) * UINT64_C(0x9e3779b97f4a7c15) >> 40;
    if (mix % 5 == 0) {
        b->declined++;
        return UAM_CALL_DECLINED;
    }
    b->answered++;
    b->kept = b->kept * 31 + now + a + c->number + c->pc;
    uam_space_write(sp, b->mark + (mix >> 4 & 7), 1, UAM_ACC_LE, b->kept & 0xFF);
    c->cycles = (uint32_t)(mix % 2 ? mix / 7 % (BUS_CALLS_MAX + 1) : 0);
    switch (mix / 91 % 8) {
    case 0: uam_space_write(sp, b->line_at, 1, UAM_ACC_LE, 1); break;
    case 1: case 2: uam_hart_reg_write(h, b->acc, b->kept >> 3 & b->acc_mask); break;
    case 3: c->next = b->elsewhere; break;
    case 4: uam_hart_steal(h, now + mix / 13 % 9, 1 + mix % 3); break;
    default: break;
    }
    return UAM_CALL_ANSWERED;
}
static void bus_calls_save(void *ctx, uam_state_writer *w) { uam_state_put_u64(w, ((bus_calls *)ctx)->kept); }
static void bus_calls_restore(void *ctx, uam_state_reader *r) { ((bus_calls *)ctx)->kept = uam_state_get_u64(r); }

static bool bus_calls_place(bus_calls *b)
{
    uam_instrument *i = uam_calls_create(b->m, "sys0", NULL, &(uam_calls_config){
        .fn = bus_calls_serve, .ctx = b, .max_cycles = BUS_CALLS_MAX, .save = bus_calls_save,
        .restore = bus_calls_restore });
    return i && uam_instrument_save_as(i, "sys0") == UAM_OK;
}

#endif /* BUS_CALLS_H */
