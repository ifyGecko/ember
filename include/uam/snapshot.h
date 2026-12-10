/*
 * uam/snapshot.h - Machine snapshots: capture a running machine, return to it.
 *
 * A snapshot holds everything that decides what the machine does next:
 *
 *   - every RAM, ROM and ROMD backing store of every address space of the
 *     machine (and each ROMD region's mode); a store two regions map
 *     (uam_space_map_shared) once,
 *   - every hart (pc, registers, instruction count, WAIT, privilege,
 *     reservation) and the ISA module's private state (isa->save); with
 *     several processors (uam_machine_add_harts), also where their
 *     interleaving stands, so the restored machine interleaves exactly as
 *     the original would (it fits only a machine with as many processors),
 *   - virtual time and every armed timer,
 *   - each device's state (device ops save/restore, state.h),
 *   - extra state registered with uam_machine_add_state (board data, an
 *     instrument's own state, ...), each as the record "state/NAME",
 *   - what volatile disks hold in memory (blockdev.h), with their controller,
 *   - the input a console or network stream a device of the machine took holds
 *     undelivered, and the place of a script mid-way, as the record
 *     "backend/NAME", only when there is any (backend.h: Queued input),
 *   - the machine's pending reset request and stall count, and each hart's
 *     per-arrival hook latch.
 *
 * It does not hold host-side state (the backends themselves, pacing,
 * gdb, files a disk or a flash writes through to: the machine lists those,
 * uam_machine_note_unrestorable), configuration (PC hooks, watchpoints, trace flags, JIT
 * on/off; an instrument's own state only where the instrument keeps it,
 * uam_instrument_save_as) or
 * statistics: those belong to the program driving the machine. Nor does it
 * hold a pending stop request: restore clears it, so a machine whose
 * firmware stopped the run (or that was interrupted) runs again from the
 * snapshot.
 *
 * Typical uses:
 *
 *   Boot once, analyse many times, in one process:
 *       uam_snapshot *booted;
 *       uam_machine_run(m, boot_insns);                 // the slow part, once
 *       uam_snapshot_take(m, &booted);
 *       for (each test) {
 *           uam_snapshot_restore(m, booted);            // cheap: dirty pages only
 *           ... inject input, uam_machine_run(m, n), check ...
 *       }
 *
 *   Boot once, analyse in later processes:
 *       uam_snapshot_save(booted, "booted.snap");       // after booting
 *       ...
 *       uam_world *w = uam_world_new();
 *       board->build(w, &cfg);                          // same board, same config
 *       uam_world_seal(w);
 *       uam_snapshot_load("booted.snap", &s);
 *       uam_snapshot_restore(uam_world_machine(w, 0), s);
 *
 * Restore is incremental. Taking or restoring a snapshot makes it the
 * machine's baseline and turns on dirty-page tracking in its address spaces;
 * restoring the baseline again copies back only the pages written since,
 * while restoring any other snapshot compares every page. Either way,
 * translated (and JIT-compiled) code survives for pages whose contents end up
 * unchanged. Tracking costs each written page one slow write after every take
 * or restore; uam_snapshot_forget, when the baseline is no longer wanted,
 * turns it off again (the one-shot helpers below do so themselves).
 *
 * A snapshot is of one sealed machine and carries its brick list: every hart,
 * the address spaces, the clock and every device, in the order placed, each by
 * kind, type and name (a hart's type is its ISA), then the altering instruments
 * placed when it was taken (instrument.h), in the order placed, each by type and
 * name; observing instruments are never in it, and a machine with only those
 * placed saves what it saves without them. It is only restored into a machine
 * built the same way and altered the same way; before changing anything, restore
 * checks the board name, the sealed bricks (the first difference is refused,
 * naming the brick on both sides), the altering instruments (one the machine
 * lacks or one the snapshot was taken without is refused, naming it), the backed
 * regions (each by its space and name,
 * then base, size, kind and which earlier region's store it shares, if any;
 * a difference names the region on both sides), the
 * register file size, and that the device and extra-state records match one
 * to one. Devices are matched by name, in the order placed.
 *
 * Restore brings memory back first, then calls the restore callbacks, so a
 * device or extra-state callback sees the restored memory (e.g. to rewrite a
 * flash image file from the restored flash contents).
 *
 * Take and restore are called between uam_machine_run calls or from a PC hook
 * (a hook that restores a snapshot returns UAM_HOOK_CONTINUE; the run goes on
 * from the restored state). Every device must implement save/restore or be
 * UAM_BRICK_STATELESS (device.h); otherwise take fails and names it.
 *
 * Dependencies: machine.h, state.h.
 */
#ifndef UAM_SNAPSHOT_H
#define UAM_SNAPSHOT_H

#include "uam/machine.h"
#include "uam/state.h"

typedef struct uam_snapshot uam_snapshot;

typedef struct uam_snapshot_info {
    const char *board;        /* board name ("" if the board set none) */
    const char *machine;      /* the name of the machine it was taken of */
    uint32_t    nbricks;      /* its brick list: uam_snapshot_brick_at(s, 0 .. nbricks-1) */
    uint32_t    ninstruments; /* of them, the last: the altering instruments */
    uint64_t    pc, icount;   /* processor 0 at the snapshot */
    uint64_t    now;          /* virtual time */
    uint64_t    mem_bytes;    /* backed memory covered (RAM, ROM, ROMD; a shared store once) */
    uint64_t    mem_pages;    /* pages stored (all-zero pages are not) */
    size_t      state_bytes;  /* size of the hart, device and extra state */
} uam_snapshot_info;

/* Capture the machine. On failure (a device without save/restore, an armed
 * timer nobody saves, no memory) logs why and leaves the machine untouched. */
uam_status uam_snapshot_take(uam_machine *m, uam_snapshot **out);

/*
 * Return the machine to the snapshot. Incompatible snapshots are rejected
 * (UAM_ERR_INVALID) before anything changes. If a component then rejects its
 * own state (a configuration mismatch detected by its restore), the error is
 * logged, UAM_ERR_INVALID is returned and the machine is left inconsistent:
 * restore another snapshot or discard the machine.
 */
uam_status uam_snapshot_restore(uam_machine *m, const uam_snapshot *s);

void       uam_snapshot_free(uam_snapshot *s);
/* m will not restore s again (s is about to be freed): if s is m's baseline, m forgets
 * it, the next restore of any snapshot compares every page, and dirty-page
 * tracking stops unless the uninitialised-read check (uninit.h) still needs it. With s
 * NULL, m forgets whatever baseline it has. Only a matter of speed: a machine that
 * keeps a baseline it never restores stays correct. */
void       uam_snapshot_forget(uam_machine *m, const uam_snapshot *s);
void       uam_snapshot_get_info(const uam_snapshot *s, uam_snapshot_info *info);

/* One brick of a snapshot's list, as the machine held it when the snapshot was taken.
 * The strings are the snapshot's; type is "" for a device whose ops name no type. */
typedef struct uam_snapshot_brick {
    uam_kind    kind;
    const char *type;         /* "mips32", "bus", "instruction-clock", "uart16550" */
    const char *name;         /* "hart0", "bus", "clock", "uart0" */
} uam_snapshot_brick;

/* Brick i of the list (the sealed bricks in the order placed, then the altering
 * instruments in the order placed, of kind UAM_KIND_INSTRUMENT) into *b; false if there
 * is no brick i. */
bool       uam_snapshot_brick_at(const uam_snapshot *s, uint32_t i, uam_snapshot_brick *b);

/* What the last refusal of take, restore, save or load in this thread logged (the
 * text after "snapshot: "), for a program that shows it elsewhere than the log (the
 * monitor's reply); "" if the last of those calls in this thread succeeded or failed
 * for want of memory. */
const char *uam_snapshot_error(void);
/* One number for everything a snapshot holds of the guest: the component state, and every
 * region's name, place, kind and non-zero pages (a region that shares a store, which
 * earlier region it shares; the space's name where the regions are of more than one
 * space, so that a machine of one space has the number it had). Not the board's or the
 * ISA's name, nor
 * anything of the file format: two machines in the same guest-visible state give the
 * same digest, on any host. For comparing runs (tools/identity.sh); not a checksum of a
 * file and not cryptographic. */
uint64_t   uam_snapshot_digest(const uam_snapshot *s);

/* Files. The format is host-independent and carries a checksum; save writes
 * a temporary file next to `path` and renames it into place. Load refuses a file
 * from an older ember (another format version), a corrupt one (checksum, a count
 * or length beyond the bytes the file holds) and a truncated one, with one line. */
uam_status uam_snapshot_save(const uam_snapshot *s, const char *path);
uam_status uam_snapshot_load(const char *path, uam_snapshot **out);

/* take + save, and load + restore, for the common one-shot case. */
uam_status uam_machine_save_snapshot(uam_machine *m, const char *path);
uam_status uam_machine_load_snapshot(uam_machine *m, const char *path);

#endif /* UAM_SNAPSHOT_H */
