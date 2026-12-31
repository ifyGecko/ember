/*
 * uam/dma_map.h - A device's addresses translated: the port type "dma-map", through which a
 * device that moves data asks where an address it was given lies, and the calls that ask and
 * move.
 *
 * A device given addresses that a table of the guest's stands behind (a processor's page
 * tables, an I/O translator's) declares an optional need; the brick that knows the table offers
 * the other end, and the board joins them:
 *
 *     uam_port_need_dma_map(&k->dev.brick, "map", &k->map, 0);           // the device
 *     uam_port_offer_dma_map(&t->dev.brick, "dma-map", &table_ops, t);   // who translates
 *     uam_port_join_named(m, "disk0:map", "iomap0:dma-map");
 *
 * Left open, an address is one of the space the device moves data in, and nothing is asked.
 *
 * map() answers for [ask->addr, ask->addr + ask->len): true with where the first byte lies and
 * how many bytes hold from there (1 to ask->len: to the end of its page, say; the device asks
 * again for the rest), or false, a miss, with a code of its own in `fault`. *out is zeros
 * before the call. It is a pure question: it changes no state the guest can see and arms
 * nothing, so asking twice is asking once. A length of 0 or above the ask's breaks the
 * contract: a line names both ends and the address, and the run stops with UAM_STOP_ERROR.
 *
 * A device keeps no answer: it asks at each piece of work, when the data moves. A mapping
 * changed between a command and its completion counts as it is at the completion, and there is
 * nothing to invalidate, to save or to restore.
 *
 * Who translates is the board's to say. A hart's own translation is offered by
 * uam_hart_offer_dma_map (below): a device behind it goes through the page tables the hart's
 * loads and stores go through.
 *
 * What a device does at a miss is its own: uam/dev/spu_mfc.h stops with an error the board
 * hears of, and goes on when it is told to.
 */
#ifndef UAM_DMA_MAP_H
#define UAM_DMA_MAP_H

#include "uam/device.h"
#include "uam/hart.h"
#include "uam/port.h"
#include "uam/space.h"

typedef struct uam_dma_ask {
    uint64_t addr;       /* as the device was given it; a range past 2^64 goes on at 0 */
    uint32_t len;        /* bytes wanted from there */
    uint32_t stream;     /* which of the device's masters asks: the device's own numbering, which
                          * its header gives (0 for a device with one) */
    bool     write;      /* the device will write there */
} uam_dma_ask;

typedef struct uam_dma_answer {
    uint64_t paddr;      /* in the space the device moves data in */
    uint32_t len;        /* bytes that hold from there, 1 to the ask's */
    uint32_t fault;      /* on a miss: the answerer's own code */
} uam_dma_answer;

/* An offering end answers any number of needing ends (UAM_PORT_MANY). */
extern const uam_port_type uam_port_dma_map;

typedef struct uam_port_dma_map_ops {
    bool (*map)(void *ctx, const uam_dma_ask *ask, uam_dma_answer *out);   /* false: a miss */
} uam_port_dma_map_ops;

typedef struct uam_port_dma_map_ref { uam_port_ref ref; } uam_port_dma_map_ref;

static inline void uam_port_offer_dma_map(uam_brick *b, const char *name,
                                          const uam_port_dma_map_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_port_dma_map, ops, ctx);
}
static inline void uam_port_need_dma_map(uam_brick *b, const char *name,
                                         uam_port_dma_map_ref *r, unsigned flags)
{
    uam_port_need(b, name, &uam_port_dma_map, &r->ref, flags);
}
static inline bool uam_port_call_dma_map(const uam_port_dma_map_ref *r, const uam_dma_ask *ask,
                                         uam_dma_answer *out)
{
    return ((const uam_port_dma_map_ops *)r->ref.ops)->map(r->ref.ctx, ask, out);
}

/* Where a range was not translated. */
typedef struct uam_dma_miss {
    uint64_t addr;       /* the first address without a translation */
    uint32_t fault;      /* the answerer's code; 0 where an answer was refused */
    bool     write;      /* the ask's */
} uam_dma_miss;

/*
 * Ask for all of [what->addr, what->addr + what->len), then move it between buf and s, as
 * uam_space_dma_read or, with what->write, _dma_write: dev is the device mastering the transfer,
 * whose need `map` is. With the need open (or map NULL) it is that call and nothing else. Joined,
 * a write also breaks the reservations of harts at the addresses it went to, which the device
 * does not know (uam_space_break_reservations).
 *
 *   UAM_ERR_XLATE    a miss: *miss says where (miss may be NULL). Nothing was moved
 *   UAM_ERR_INVALID  an answer that breaks the contract: *miss likewise, nothing was moved, and
 *                    the run stops
 *   UAM_ERR_FAULT    the space takes no DMA somewhere: a part may have been moved, as ever
 *   UAM_ERR_NOMEM    no host memory for the answers (a range of many pages). Nothing was moved
 */
uam_status uam_dma_move(const uam_port_dma_map_ref *map, uam_space *s, uam_device *dev,
                        const uam_dma_ask *what, void *buf, uam_dma_miss *miss);

/* A part of a range that lies in one piece. */
typedef struct uam_dma_piece {
    uint64_t paddr;
    uint32_t len;
} uam_dma_piece;

/*
 * The asking alone, for a device that moves its data in a way of its own: the pieces of the
 * range, in order, into p[0..*n), answers that follow each other put together. map is joined and
 * dev its device. `unit`, a power of two, is what the device takes only whole and in place: a
 * unit of the range must lie in one answer and keep its address's low bits, or it is a miss (its
 * code 0) at the byte where the answer ended, or began. 1: any answer will do. UAM_OK, or
 * UAM_ERR_XLATE and _INVALID as above; UAM_ERR_NOMEM: more than `max` pieces.
 */
uam_status uam_dma_translate(const uam_port_dma_map_ref *map, uam_device *dev,
                             const uam_dma_ask *what, uint32_t unit, uam_dma_piece *p,
                             unsigned max, unsigned *n, uam_dma_miss *miss);

/*
 * A hart's view: hart h offers its translation as the port `name` ("dma-map", say), at the
 * privilege `priv`:
 *
 *     uam_hart_offer_dma_map(hart, "dma-map", UAM_DMA_VIEW_USER);
 *     uam_port_join_named(m, "disk0:map", "hart0:dma-map");
 *
 * An address is answered as a load of the hart's (for an ask with `write` a store) at that
 * privilege would be: the same place, or a miss whose code is the one the ISA's exception
 * would carry (uam_xlate.fault, isa.h; 0 is a code like any other here).
 *
 * The privilege is the one named, not the one the hart is at when a transfer completes, and
 * so with whatever else an exception's entry or return changes: a hart whose loads are
 * untranslated for the length of a handler (PowerPC's MSR[DR], MIPS's Status.ERL) is asked as
 * if it were not in one. What holds until software changes it counts as it is at the ask: the
 * tables, their base, the address space number, a TLB software fills, translation switched
 * off by a control register. So the view is of the address space the hart is in then; a
 * device that works on another one needs a table of its own.
 *
 * It is a pure question, as every answer here: no referenced or changed bit is set, nothing
 * enters a TLB, no exception is raised. Nor does it look into what ember keeps of the hart's
 * translations: where the architecture has the guest invalidate after a change to its tables,
 * the view sees the change at once, the hart perhaps only then.
 *
 * Addresses are the hart's: one wider than its registers is cut as the hart cuts it. Answers
 * are places in the space the hart executes in (uam_hart_space), which is the one the device
 * must move its data in; the board sees to that.
 *
 * A hart may offer several views, under names of their own. Before sealing: UAM_ERR_SEALED
 * after it, UAM_ERR_INVALID (logged) for a hart whose ISA has none to offer: RISC-V, the
 * SPU, the 6502 and the Z80 translate no address here, and AVR8, 8-bit PIC and the 8051 only
 * tell their memories apart; UAM_ERR_EXISTS for a port name the hart has. Sealing refuses a
 * privilege the hart's model does not have, and, as for any port, a device of another machine.
 */
enum uam_dma_view {
    UAM_DMA_VIEW_SUPERVISOR = 0,   /* the most privileged mode */
    UAM_DMA_VIEW_USER       = 1,   /* the least privileged one */
    /* Bits from 0x100 on are an ISA's own, in its header (uam/isa/ppc.h, UAM_PPC_VIEW_DS). */
};
uam_status uam_hart_offer_dma_map(uam_hart *h, const char *name, unsigned priv);

#endif /* UAM_DMA_MAP_H */
