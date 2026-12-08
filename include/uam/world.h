/*
 * uam/world.h - The world: the machines a board builds.
 *
 * A board fills a world (uam_board.build): it creates its machines in it, by name
 * (uam_machine_new; a board of one machine names it "main"), and places their bricks.
 * Whoever asked for the board makes the world, hands it to `build`, and frees it whatever
 * `build` returned:
 *
 *     uam_world   *w = uam_world_new();
 *     uam_status   st = board->build(w, &cfg);
 *     ...                                   (st == UAM_OK: run uam_world_machine(w, 0))
 *     uam_world_free(w);
 *
 * A program without a board (a unit test) is the same few lines:
 *
 *     uam_world   *w = uam_world_new();
 *     uam_machine *m = uam_machine_new(w, "main");
 *     uam_hart    *h = uam_machine_add_hart(m, "hart0", &uam_isa_rv32);
 *     uam_space_map_ram(uam_machine_space(m), "ram", 0x80000000, 1 << 20);
 *     uam_machine_reset(m, 0x80000000);
 *     uam_machine_run(m, 1000);
 *     uam_world_free(w);
 *
 * Names. A machine's name is unique in its world and follows the brick name rule
 * ([a-z0-9_.-]+). A brick's path is "machine/brick"; where the world has one machine,
 * "brick" alone names a brick of it.
 *
 * Dependencies: machine.h.
 */
#ifndef UAM_WORLD_H
#define UAM_WORLD_H

#include "uam/machine.h"

/* An empty world; NULL when out of memory. A macro: it passes the layout the caller was
 * compiled with (the ABI handshake, machine.h). */
uam_world   *uam_world_new_abi(const uam_abi_layout *abi);
#define uam_world_new() uam_world_new_abi(UAM_ABI_LAYOUT)
/* Free the world: its machines in the reverse order they were created, each with every
 * brick it holds, the last placed first. NULL: nothing. */
void         uam_world_free(uam_world *w);

/*
 * A machine of the world, called `name`, with no brick yet: the board places its harts
 * (uam_machine_add_hart), maps its address space and creates its devices. NULL, with
 * the reason logged: the name is not one, or the world has a machine of that name already
 * (the line names both). A macro, like uam_world_new.
 */
uam_machine *uam_machine_new_abi(uam_world *w, const char *name, const uam_abi_layout *abi);
#define uam_machine_new(w, name) uam_machine_new_abi((w), (name), UAM_ABI_LAYOUT)

/* The machines in the order created: how many, and machine i (NULL beyond the last). */
unsigned     uam_world_nmachines(const uam_world *w);
uam_machine *uam_world_machine(uam_world *w, unsigned i);
/* The world a machine is in. */
uam_world   *uam_machine_world(const uam_machine *m);

/* The brick at `path`: "machine/brick", or "brick" in a world of one machine. NULL: none. */
uam_brick   *uam_world_find(uam_world *w, const char *path);

#endif /* UAM_WORLD_H */
