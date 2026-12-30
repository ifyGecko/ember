/*
 * uam/dev/spu_mfc.h - The memory flow controller (MFC) of an SPU: the DMA engine behind
 * channels 9, 12 and 16 to 27 of the Cell Broadband Engine Architecture (CBEA, Version 1.02,
 * chapters 7 and 9). It moves data between the SPU's local store and main storage, each a
 * space of the machine that the board names. One SPU, one of these; it has no registers.
 *
 *     uam_spu_mfc_config c = { .local = ls, .main = uam_machine_space(m) };
 *     uam_device *mfc = uam_spu_mfc_create(m, "mfc0", &c);
 *     uam_port_join_named(m, "hart1:mfc", "mfc0:mfc");
 *     uam_port_join_named(m, "mfc0:events", "hart1:events");
 *
 * Port ends:
 *   "mfc"     offers spu-channel (uam/isa/spu_port.h), for the hart's end of that name
 *   "events"  needs spu-events, the hart's: tag status (TG), list stall (SN), command queue
 *             (QV), lost reservation (LR), multisource synchronization (MS). Required
 *   "error"   needs notify (open: a warning is logged): a command was refused and both
 *             queues stand still. The argument is the uam_spu_mfc_error
 *   "proxy"   needs notify (may stay open): a proxy command completed. The argument is its tag
 *   "start"   needs notify (may stay open): a proxy command with the start modifier
 *             completed, and the SPU is to run
 *   "map"     needs dma-map (uam/dma_map.h; may stay open): who translates effective
 *             addresses. The stream is 0: both queues are one master
 *
 * Commands. Get and put with every modifier (lists, fence, barrier, result, start), sndsig,
 * getllar, putllc, putlluc, putqlluc, sdcrt, sdcrtst, sdcrz, sdcrst, sdcrf, barrier,
 * mfceieio and mfcsync. A command is done `delay` ticks of the device's clock after it was
 * given, all of it at that tick; with a delay of 0 inside the wrch that gives it. Those that
 * may, complete in the order given; one that must wait (behind a stalled list by a fence or a
 * barrier) lets others pass it. getllar, putllc and putlluc are always done inside the
 * wrch, which is what makes them atomic against the other harts. A list stalls after an
 * element with its stall bit, and goes on `delay` ticks after the acknowledge; its elements
 * are read when they are reached.
 *
 * Main storage. With "map" open an effective address is an address of `main`, all 64 bits of
 * it: nothing translates. RAM and ROM are read and RAM is written as by any DMA (space.h): code
 * translated from what is written is discarded, and a hart that holds a load-reserved there
 * loses it (uam_space_break_reservations). A transfer of 1, 2, 4 or 8 bytes also reaches a
 * device: one access of that size, big-endian. A larger one that meets a device or nothing
 * is an error.
 *
 * Translation. With "map" joined the controller asks there where an effective address lies:
 * for a whole transfer, an element of a list, a line, or the blocks sdcrz touches, when that
 * piece is done and before any byte of it moves. It keeps no answer: a mapping changed
 * between a command and its completion counts as it is then. A 128-byte line lies in one
 * answer and in place, as in a page of 128 bytes or more. A miss is the error
 * UAM_SPU_MFC_NO_TRANSLATION: nothing of the piece was moved, and when the map is mended
 * uam_spu_mfc_restart goes on with it (not without mending it from inside the "error" notice,
 * which would come again for ever). The storage control commands but sdcrz ask nothing.
 *
 * The reservation is of the 128-byte line getllar read, by its address in `main`: with "map"
 * joined by where the line lay, and a putllc asks again and fails when it lies elsewhere. It is
 * lost, with the LR event, when a hart stores to the line or another device's DMA writes it
 * (another MFC's included). The MFC's own transfers do not lose it, nor does what writes the
 * line at another address (an alias, a space the memory is shared with). The page of the
 * line reserved last is watched: harts reach it on the slow path.
 *
 * Errors (CBEA 7.2): a command is checked when its time comes, an element of a list when it
 * is reached. One that is refused stays at the head of its queue, and nothing more is done
 * for either queue, though both still take commands, until uam_spu_mfc_restart or _purge:
 * the main processor's part, so a program with none waits for ever for its tag. An element
 * is refused with those before it done.
 *
 * Proxy commands, the ones another processor gives, have a queue of their own and the calls
 * below. A board that gives a processor the problem-state registers keeps the parameter
 * registers and the proxy tag mask and query type itself, gives the command with
 * uam_spu_mfc_proxy and works out the tag status from uam_spu_mfc_proxy_tags when "proxy"
 * tells it of a completion (docs/spu.md).
 */
#ifndef UAM_DEV_SPU_MFC_H
#define UAM_DEV_SPU_MFC_H

#include "uam/device.h"
#include "uam/isa/spu_port.h"
#include "uam/machine.h"
#include "uam/space.h"

#define UAM_SPU_MFC_LINE      128u   /* the reservation granule and data block */
#define UAM_SPU_MFC_QUEUE_MAX 64u    /* the most commands a queue can be given room for */

typedef struct uam_spu_mfc_config {
    uam_space *local;        /* the SPU's local store, from address 0 */
    uam_space *main;         /* main storage: what an effective address is an address of */
    uint32_t   local_size;   /* bytes, a power of two: local store addresses are taken modulo
                              * it. 0: 256 KiB */
    uint32_t   delay;        /* ticks from a command to its completion */
    uint32_t   queue;        /* room for the SPU's commands; 0: 16 */
    uint32_t   proxy_queue;  /* room for proxy commands; 0: 8 */
} uam_spu_mfc_config;

/* What was wrong with a command (CBEA Table 7-6). */
typedef enum uam_spu_mfc_error {
    UAM_SPU_MFC_OK,
    UAM_SPU_MFC_BAD_OPCODE,    /* no such command, or not one for this queue */
    UAM_SPU_MFC_BAD_TAG,       /* a tag above 31 */
    UAM_SPU_MFC_BAD_SIZE,      /* the size, or a list's or one of its elements' */
    UAM_SPU_MFC_BAD_LSA,       /* the local store address for the size, or a list's address */
    UAM_SPU_MFC_BAD_EA,        /* the effective address's low 4 bits are not the local one's */
    UAM_SPU_MFC_NO_STORAGE,    /* nothing at the effective address that takes the transfer */
    UAM_SPU_MFC_NO_TRANSLATION,   /* a miss at the port end "map" */
} uam_spu_mfc_error;

/* A command. For a list, ea's high half and, once it is under way, where it has got to:
 * lsa, list and size are the next element's. */
typedef struct uam_spu_mfc_command {
    uint16_t opcode;         /* CBEA Tables 7-2 to 7-5 */
    uint16_t class_id;       /* kept, without effect */
    uint32_t tag;
    uint32_t size;           /* bytes; of the list itself for a list */
    uint32_t lsa;
    uint32_t list;           /* a list's address in the local store */
    uint64_t ea;
} uam_spu_mfc_command;

typedef struct uam_spu_mfc_fault {
    uam_spu_mfc_error   error;     /* UAM_SPU_MFC_OK: none, and the rest is zeros */
    bool                proxy;     /* the queue the command is in */
    uam_spu_mfc_command command;
    /* of UAM_SPU_MFC_NO_TRANSLATION, else zeros */
    uint64_t            addr;      /* the effective address that missed */
    bool                write;     /* the command would have written there */
    uint32_t            code;      /* the answerer's (0: its answer divided a line) */
} uam_spu_mfc_fault;

/* The controller, placed in m; NULL with an error line (also for a config that is not one). */
uam_device *uam_spu_mfc_create(uam_machine *m, const char *name, const uam_spu_mfc_config *cfg);

/* Give a proxy command: false when that queue is full. A list or an atomic command is not
 * one (UAM_SPU_MFC_BAD_OPCODE when its time comes). May be called from a device's access op,
 * a timer or a port's notice, this device's own included. */
bool     uam_spu_mfc_proxy(uam_device *dev, const uam_spu_mfc_command *cmd);
unsigned uam_spu_mfc_proxy_free(const uam_device *dev);   /* room left in that queue */
uint32_t uam_spu_mfc_proxy_tags(const uam_device *dev);   /* bit n: tag n has a command there */

/* The error the queues stand still for. */
uam_spu_mfc_fault uam_spu_mfc_fault_of(const uam_device *dev);
/* After an error: try the refused command again (the board has mapped what was missing), or
 * with `drop` take it for completed, and go on. Without an error, nothing. */
void uam_spu_mfc_restart(uam_device *dev, bool drop);
/* Forget every command of both queues, a stalled list's stall and an error. */
void uam_spu_mfc_purge(uam_device *dev);
/* Lose the reservation, if one is held, with its event (the CBEA's MFC_Atomic_Flush). */
void uam_spu_mfc_break_reservation(uam_device *dev);
/* A short name of an error ("size"). */
const char *uam_spu_mfc_error_name(uam_spu_mfc_error e);

#endif /* UAM_DEV_SPU_MFC_H */
