/*
 * uam/uninit.h - Finding what a run reads before anything wrote it.
 *
 * A firmware that reads a RAM byte nobody wrote since the machine was built gets zero
 * here, and on hardware gets whatever the RAM powered up with. A run that does so can
 * hide a bug in plain sight. This asks the question another way: run the same input
 * twice, once as usual and once with the memory nothing wrote filled with a pattern, and
 * compare. Everything that differs between the two is a behaviour that depends on a byte
 * the firmware never wrote (the fuzz harness does the comparison: uam_fuzz_check_uninit,
 * fuzz.h).
 *
 * What "nothing wrote" means: the pages of RAM, in every address space of the machine,
 * that no write has reached between the machine being built and the begin snapshot (the
 * boot's), leaving out what was excluded. A store two spaces share (uam_space_map_shared)
 * is one set of pages; a hart's register spaces hold no RAM and take no part.
 * The boot runs on ordinary zeroed RAM, so a firmware that relies on zeros during its own
 * start-up is not disturbed. In the filled run each such page fills itself with the
 * pattern when it is first touched, so nothing is paid for RAM
 * the run never reaches, and a restore of the snapshot puts the zeros back.
 *
 * What it does not see: a page the boot wrote even once (its other bytes stay zero in both
 * runs), a read that changes nothing the comparison looks at, and memory hardware zeroes
 * that the firmware relies on (name it with uam_uninit_exclude). A guarded heap
 * (heap.h) fills each fresh allocation with the pattern in the filled run, which also
 * covers allocations from memory the boot had already written.
 *
 * Placing it is the caller's choice and costs nothing while it is not there. When placed,
 * the machine keeps a bitmap per RAM region of the pages written (saved in snapshots: a
 * snapshot made with it loads only with it) and each hart's first store to each page
 * takes the slow path of memory access, once.
 *
 * Dependencies: instrument.h, machine.h.
 */
#ifndef UAM_UNINIT_H
#define UAM_UNINIT_H

#include "uam/instrument.h"
#include "uam/machine.h"

/* The default fill: a 32-bit value, laid down from the start of each page in the byte
 * order of the first hart that executes in the space covered (the machine's first space
 * when the check covers every space; uam_machine_default_hart where no hart executes
 * there), so that an aligned word of it reads back as this number. */
#define UAM_UNINIT_DEFAULT_PATTERN 0x1337c0d3u

/* The pages a filled run touched by reading before any write, in order: where the firmware
 * read memory nothing had written. At most UAM_UNINIT_TOUCHES are kept. */
#define UAM_UNINIT_TOUCHES 16u
typedef struct uam_uninit_touch {
    uint64_t pc;       /* the instruction that read (for a device's DMA: the last one its
                        * processor ran) */
    uint64_t paddr;    /* the first byte read in the page: a physical address */
    unsigned cpu;
} uam_uninit_touch;

/*
 * The check, as the instrument `name` on machine m (instrument.h, type "uninit"): target
 * a space of memory (uam_space_brick) to cover that space alone, or NULL for every space
 * of memory. One per machine. Place it before the machine runs (and before a snapshot is
 * loaded into it): its written pages are the record "state/uninit". It observes while disarmed
 * and alters the guest while armed (memory reads the fill), so a snapshot taken armed
 * names it and loads only into a machine with it armed; the fuzz harness takes and
 * restores its snapshots disarmed. NULL with an error line: a target that is no space of
 * memory, a second one, a name taken, out of memory. uam_instrument_remove takes it off.
 * The calls below take it (anything else: nothing done, false, 0, UAM_ERR_INVALID).
 */
uam_instrument *uam_uninit_create(uam_machine *m, const char *name, uam_brick *target,
                                  uint32_t pattern);
uint32_t        uam_uninit_pattern(const uam_instrument *u);

/* Leave [addr, addr + len) (physical, in space s; NULL: its target, or the machine's
 * first) out: memory the hardware zeroes, or that the firmware reads on purpose before
 * writing. */
void            uam_uninit_exclude(uam_instrument *u, uam_space *s, uint64_t addr, uint64_t len);

/* Call once the boot is over, before the begin snapshot is taken: every page written so
 * far counts as written. */
void            uam_uninit_boot_done(uam_instrument *u);

/* A filled run: arm after restoring the snapshot, disarm before restoring it again. */
uam_status      uam_uninit_arm(uam_instrument *u);
void            uam_uninit_disarm(uam_instrument *u);
bool            uam_uninit_armed(const uam_instrument *u);

/* The reads-before-writes of the armed run so far; *total counts all of them, the array
 * keeps the first UAM_UNINIT_TOUCHES. */
const uam_uninit_touch *uam_uninit_touches(const uam_instrument *u, size_t *n, uint64_t *total);

/* The fill's bytes for [addr, addr + len): what an allocator puts in fresh memory while
 * the run is armed. */
void            uam_uninit_bytes(const uam_instrument *u, uint64_t addr, uint8_t *buf, size_t len);

#endif /* UAM_UNINIT_H */
