/*
 * plug.h - The runner's --plug and --medium: changes of a machine's slots (uam/slot.h) and
 * drives (uam/media.h) at ticks given on the command line (internal to src/runner).
 *
 * The changes of one machine are one instrument, "plugs" (type "uam-run,plugs", altering).
 * One timer of the machine's clock, a tick ahead of each change, makes the request for the
 * tick itself (uam_slot_request, uam_media_request: the call a device makes), so a change is
 * part of the run: it happens at its tick on every backend and runner. Where a hart's clock counts cycles
 * and an instruction ends at neither, the timer fires at the end of the instruction that
 * reaches the tick before, and the change is made at the end of the next: one instruction
 * late where one spans both ticks, the same in every run (tests/unit/test_plug.c). A snapshot
 * lists the instrument and holds how far it has come: it is resumed with the same options, and
 * the changes still to come are made; a snapshot taken without any is resumed with whatever is
 * given, the ticks it is past left out.
 */
#ifndef UAM_RUNNER_PLUG_H
#define UAM_RUNNER_PLUG_H

#include "uam/machine.h"
#include "uam/name.h"
#include "uam/snapshot.h"
#include "uam/world.h"

typedef struct plug_arg {
    const char *text;                /* as given */
    bool        medium;              /* --medium: of a drive */
    char        mach[UAM_NAME_MAX];  /* "" : the board's one machine */
    char        place[UAM_NAME_MAX]; /* the slot; the drive, DEVICE.DRIVE */
    char        item[UAM_NAME_MAX];  /* the occupant; the store. "": take out what is in */
    uint64_t    tick;
} plug_arg;

/* [MACHINE/]SLOT=[OCCUPANT]@TICK, or with `medium` [MACHINE/]DRIVE=[STORE]@TICK. false, with why
 * in err. */
bool plug_parse(const char *text, bool medium, plug_arg *a, char *err, size_t errlen);

/* When the changes are placed: with no snapshot to load; before one is restored, on the
 * machines whose part of it holds them; after it, on the others. */
typedef enum plug_when { PLUG_FRESH, PLUG_BEFORE, PLUG_AFTER } plug_when;

/* The changes of every machine of the sealed world w, given in order (a later one of the same
 * slot or drive and tick replaces the earlier), against the snapshot ws, or `one` of a world of one
 * machine (PLUG_FRESH: neither). false after saying why on stderr: a slot, a drive, an
 * occupant or a medium the machine has not. */
bool plugs_place(uam_world *w, const plug_arg *args, unsigned n, plug_when when,
                 const uam_world_snapshot *ws, const uam_snapshot *one);

#endif /* UAM_RUNNER_PLUG_H */
