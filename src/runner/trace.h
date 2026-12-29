/*
 * trace.h - The runner's bring-up traces (internal to src/runner): what the guest does
 * to devices, system registers, interrupt lines and the console, on top of the
 * observers the core offers (space.h uam_space_add_dev_observer, cpu.h uam_cpu_observer,
 * chardev.h uam_chardev_add_tap, slot.h uam_machine_add_slot_observer, i2c.h
 * uam_machine_add_i2c_observer, spi.h uam_machine_add_spi_observer). Everything here is off unless a --trace kind asks for it.
 */
#ifndef UAM_RUNNER_TRACE_H
#define UAM_RUNNER_TRACE_H

#include <stdio.h>

#include "uam/chardev.h"
#include "uam/instrument.h"
#include "uam/machine.h"

enum {
    RT_MMIO       = 1u << 0,   /* every access a device serves */
    RT_SYSREG     = 1u << 1,   /* the first read and write of each system register, and failures */
    RT_SYSREG_ALL = 1u << 2,   /* every system register access */
    RT_IRQ        = 1u << 3,   /* the harts' interrupt inputs, and every wire's changes */
    RT_CONSOLE    = 1u << 4,   /* console output lines, stamped */
    RT_MMIO_SUM   = 1u << 5,   /* a per-register summary of device accesses at the stop */
    RT_EXC_SUM    = 1u << 6,   /* exceptions and interrupt entries counted, summed at the stop */
    RT_DMA        = 1u << 7,   /* every DMA transfer a device makes */
    RT_LINK       = 1u << 8,   /* every message a link port sends or hands to its device */
    RT_SLOT       = 1u << 9,   /* every change of what is in a slot */
    RT_I2C        = 1u << 10,  /* every call of an I2C bus, and who answered */
    RT_SPI        = 1u << 11,  /* every select and word of an SPI bus, and who answered */
};

#define RT_SYSREG_SLOTS 1024u

typedef struct rt_sysreg {
    bool     used;
    uint32_t id;
    uint64_t reads, writes, fails;
    uint64_t first_pc;
} rt_sysreg;

#define RT_MMIO_SLOTS 8192u

typedef struct rt_reg {
    bool        used;
    bool        read_const;   /* every read returned first_read */
    bool        faulted;
    unsigned    space;        /* the index of its space in the machine */
    uint64_t    addr;
    const char *region;       /* NULL: unmapped */
    uint64_t    off;
    const struct uam_device *dev;   /* the region's device (names its registers) */
    uint64_t    reads, writes;
    uint64_t    first_read, last_read, last_write;
    uint64_t    first_pc;
} rt_reg;

#define RT_EXC_SLOTS 256u

typedef struct rt_exc {
    unsigned kind;            /* uam_exc_kind; RT_EXC_IRQ: an interrupt entry */
    unsigned cpu;
    uint64_t cause, pc;       /* IRQ: cause = 0, pc = the handler */
    uint64_t count, last_tval, first_icount;
} rt_exc;
#define RT_EXC_IRQ 0xffu

/* An input whose level changed: a hart's (in NULL: an input number its ISA publishes no end
 * for), or the input end a wire runs to. */
typedef struct rt_irq_line {
    const struct uam_line *in;
    unsigned cpu, line;
    uint64_t rises, falls;
    int      level;
} rt_irq_line;

/* The subscriptions on one address space of the machine (every space is observed). */
typedef struct rt_space {
    struct rtrace *t;
    uam_space     *space;
    unsigned       index;
    int            dev_id, dma_id;
} rt_space;

typedef struct rtrace {
    unsigned          flags;          /* RT_* */
    FILE             *out;
    uam_machine      *m;
    uam_chardev      *console;
    int               console_tap;        /* RT_CONSOLE: its tap on the console */
    uint64_t          mmio_lo, mmio_hi;   /* RT_MMIO: physical addresses in [lo, hi) (hi = 0: all) */
    uint64_t          after;              /* only events once the icount reaches this */
    uam_cpu_observer  obs;
    rt_space         *spaces;             /* one per space of the machine, in its order */
    uam_space        *only_space;         /* RT_MMIO, RT_MMIO_SUM, RT_DMA: this space's
                                           * accesses alone (NULL: every space's) */
    unsigned          n_spaces;
    int               obs_id;             /* the subscriptions rtrace_place made */
    int               line_obs_id;        /* RT_IRQ: the wires' observer (-1: none) */
    int               slot_obs_id;        /* RT_SLOT: the slots' observer (-1: none) */
    int               i2c_obs_id;         /* RT_I2C: the I2C buses' observer (-1: none) */
    int               spi_obs_id;         /* RT_SPI: the SPI buses' observer (-1: none) */
    const struct uam_line *wired_in;      /* a hart input a wire is changing (printed by
                                           * the wire's observer, counted by the hart's) */
    rt_sysreg         sr[RT_SYSREG_SLOTS];
    uint32_t          n_sr;
    uint64_t          sr_dropped;         /* accesses to registers the table had no room for */
    rt_reg            reg[RT_MMIO_SLOTS];
    uint32_t          n_reg;
    uint64_t          reg_dropped;        /* accesses to registers the table had no room for */
    rt_exc            exc[RT_EXC_SLOTS];
    uint32_t          n_exc;
    uint64_t          exc_dropped;
    rt_irq_line       irq[128];
    uint32_t          n_irq;
    uint64_t          irq_dropped;        /* changes on lines the table had no room for */
    char              line[200];          /* RT_CONSOLE: the line being printed */
    size_t            len;
    bool              line_origin_ok;
    uam_origin        line_origin;
    uam_instrument   *inst;               /* "run-trace" while placed (NULL: not) */
    /* RT_MMIO on a bus-timed hart (uam_hart_set_bus_timing): its accesses are made at a
     * cycle inside the instruction, which each line gives (" cycle=N"); NULL: no hart of the
     * machine is (the lines as on any hart). The stalls counted when the last device access
     * was seen (uam_hart_stalled_cycles): an access's own stall is taken off its time. */
    uam_hart         *timed;
    uint64_t          timed_stalled;
} rtrace;

/* A --trace token this module owns: its RT_* bit, or 0. */
unsigned rtrace_flag(const char *tok);
/* Place the trace as the instrument "run-trace" (type "uam-run,trace", observing) on the
 * whole machine, its observers the ones the flags ask for; with no flags nothing is
 * placed. Either way t->out is `out` (NULL: stderr) from then on. false: it cannot be placed (logged). Removing it (rtrace_remove, or freeing the
 * machine) takes the observers off; the summaries stay for rtrace_finish only while it
 * is placed. */
bool     rtrace_place(rtrace *t, uam_machine *m, uam_chardev *console, FILE *out);
void     rtrace_remove(rtrace *t);
/* The run stopped: a partial console line, the summaries (device registers, system
 * registers, exceptions and interrupt entries, interrupt lines). TODO: a summary of the device polling loops a run waited in, once a trace
 * can detect polling loops of any shape (the removed --trace polls could not). */
void     rtrace_finish(rtrace *t);
/* Start over: a fuzz input begins (the machine is back at the snapshot). Flushes a
 * partial console line and forgets the first accesses and the counts, so that what
 * follows, and the next rtrace_finish, is this input's alone. */
void     rtrace_restart(rtrace *t);
/* A uam_link_tap_fn (uam/link.h; ctx is the rtrace): one line per message. */
struct uam_link_port;
struct uam_link_msg;
void     rtrace_link(void *ctx, const struct uam_link_port *p, const struct uam_link_msg *m, bool out);

#endif /* UAM_RUNNER_TRACE_H */
