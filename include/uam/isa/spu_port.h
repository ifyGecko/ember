/*
 * uam/isa/spu_port.h - The port types of the SPU hart (uam/port.h), for the devices behind
 * its channels: a device file may include this header, not uam/isa/spu.h.
 *
 * "spu-channel": channels that something outside the SPU serves. The hart needs it twice, and
 * either may be left open:
 *   "mfc"      the memory flow controller's: 9, 12 and 16 to 27 (the CBEA's Table 9-2);
 *   "channel"  those the CBEA reserves: 5, 6, 10 and 31 to 127.
 * The hart has the others itself (uam/isa/spu.h). On a port left open there is no such
 * channel: its count reads 0, and rdch and wrch stop the hart as on an invalid channel.
 *
 * read and write are rdch and wrch: they do it and return UAM_SPU_CHANNEL_DONE, or do
 * nothing and return _BLOCK, for a channel whose count is 0, or _INVALID, for one the device
 * has not or not in this direction. The hart keeps to the CBEA's table for the "mfc" ones by
 * itself: it never reads one that is written nor writes one that is read, and takes _BLOCK
 * from one that does not block as _INVALID.
 *
 * On _BLOCK the hart waits (it runs nothing, and time passes as while a processor waits for
 * an interrupt) until the channel's count is not 0, and then executes the instruction again,
 * from the start: an instruction that waited counts once for each attempt.
 *
 * count is rchcnt, and what a waiting hart is asked: 0 where a read or a write would block
 * and for a channel the device has not, 1 for one that never blocks. It changes nothing: it
 * is called at any time and any number of times.
 *
 * "spu-events": what such a device tells the hart, which offers it as "events". raise(events)
 * says that these events (UAM_SPU_EVENT_*, 0 for none) happened, or a count of the device's
 * changed from 0. Call it whenever a count did, for a hart that may be waiting on it.
 */
#ifndef UAM_ISA_SPU_PORT_H
#define UAM_ISA_SPU_PORT_H

#include "uam/port.h"

/* The events of the CBEA's 9.11, as channels 0 to 2 and 11 have them. */
#define UAM_SPU_EVENT_MS UINT32_C(0x1000)   /* multisource synchronization */
#define UAM_SPU_EVENT_A  UINT32_C(0x0800)   /* privileged attention */
#define UAM_SPU_EVENT_LR UINT32_C(0x0400)   /* lock line reservation lost */
#define UAM_SPU_EVENT_S1 UINT32_C(0x0200)   /* signal notification 1 available */
#define UAM_SPU_EVENT_S2 UINT32_C(0x0100)   /* signal notification 2 available */
#define UAM_SPU_EVENT_LE UINT32_C(0x0080)   /* outbound mailbox available (no longer full) */
#define UAM_SPU_EVENT_ME UINT32_C(0x0040)   /* outbound interrupt mailbox available */
#define UAM_SPU_EVENT_TM UINT32_C(0x0020)   /* decrementer */
#define UAM_SPU_EVENT_MB UINT32_C(0x0010)   /* inbound mailbox available (no longer empty) */
#define UAM_SPU_EVENT_QV UINT32_C(0x0008)   /* the MFC's command queue available */
#define UAM_SPU_EVENT_SN UINT32_C(0x0002)   /* list command stall-and-notify */
#define UAM_SPU_EVENT_TG UINT32_C(0x0001)   /* tag-group status update */
#define UAM_SPU_EVENTS   UINT32_C(0x1FFB)

typedef enum uam_spu_channel_result {
    UAM_SPU_CHANNEL_DONE,
    UAM_SPU_CHANNEL_BLOCK,
    UAM_SPU_CHANNEL_INVALID,
} uam_spu_channel_result;

extern const uam_port_type uam_spu_port_channel;

typedef struct uam_spu_port_channel_ops {
    uint32_t               (*count)(void *ctx, unsigned channel);
    uam_spu_channel_result (*read)(void *ctx, unsigned channel, uint32_t *value);
    uam_spu_channel_result (*write)(void *ctx, unsigned channel, uint32_t value);
} uam_spu_port_channel_ops;

typedef struct uam_spu_port_channel_ref { uam_port_ref ref; } uam_spu_port_channel_ref;

static inline void uam_spu_offer_channel(uam_brick *b, const char *name,
                                         const uam_spu_port_channel_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_spu_port_channel, ops, ctx);
}
static inline void uam_spu_need_channel(uam_brick *b, const char *name, uam_spu_port_channel_ref *r,
                                        unsigned flags)
{
    uam_port_need(b, name, &uam_spu_port_channel, &r->ref, flags);
}
static inline const uam_spu_port_channel_ops *uam_spu_channel_ops(const uam_spu_port_channel_ref *r)
{
    return (const uam_spu_port_channel_ops *)r->ref.ops;   /* NULL: left open */
}

extern const uam_port_type uam_spu_port_events;

typedef struct uam_spu_port_events_ops {
    void (*raise)(void *ctx, uint32_t events);
} uam_spu_port_events_ops;

typedef struct uam_spu_port_events_ref { uam_port_ref ref; } uam_spu_port_events_ref;

static inline void uam_spu_offer_events(uam_brick *b, const char *name,
                                        const uam_spu_port_events_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_spu_port_events, ops, ctx);
}
static inline void uam_spu_need_events(uam_brick *b, const char *name, uam_spu_port_events_ref *r,
                                       unsigned flags)
{
    uam_port_need(b, name, &uam_spu_port_events, &r->ref, flags);
}
static inline void uam_spu_call_events(const uam_spu_port_events_ref *r, uint32_t events)
{
    ((const uam_spu_port_events_ops *)r->ref.ops)->raise(r->ref.ctx, events);
}

#endif /* UAM_ISA_SPU_PORT_H */
