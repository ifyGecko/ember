/*
 * uam/name.h - Names in the tools: one grammar for what a command line, a rule or a
 * command names, and one resolver for it.
 *
 *   [MACHINE/]BRICK[:END]        a brick, or a line end or port end of it (wire.h, port.h)
 *   /NAME                        a brick of the world: its runner, a backend (world.h)
 *   hart=NAME    space=NAME      selectors, on an option or a command that acts on one
 *
 * The machine part is optional where the name is read in one machine (a tool's own, a
 * rule set's) or the world has one; with several and none given, a bare name is
 * ambiguous. Given, it must name a machine of the world (and for a selector, the machine
 * the option or rule acts on). A selector's NAME is a brick name with the same optional
 * machine part ("hart=hart1", "space=main/bus").
 *
 * What a selector means, for the option or command that carries it:
 *   hart=NAME   what runs on harts (a breakpoint, a pc rule, a register name, a history,
 *               an executor trace) runs on that hart alone; without it, on every hart.
 *   space=NAME  what watches memory (a guard, an access rule, an MMIO rule, a memory dump,
 *               the MMIO and DMA traces) is on that space; without it, on the space the
 *               hart named by hart= executes in, else on the machine's first.
 * A virtual address of the space is translated through the hart named by hart=, else
 * through the first hart that executes in the space (uam_space_hart; none: physical
 * addresses only). With one hart or one space a selector is never needed.
 *
 * Every tool takes names through this header: the runner, the monitor, the fuzz harness,
 * rules, the wiring calls of a board (uam_wire_named, uam_port_join_named). A name is
 * resolved when the option, rule or command is parsed, never on a hot path.
 *
 * Errors say what was not found and list what there is, for a person to correct:
 *   no brick "uart9" in machine main (bricks: hart0 hart1 bus clock ram uart0 test)
 *   no machine "b" (machines: main)
 *   hart=uart0: uart0 of main is a device, not a hart (harts: hart0 hart1)
 *   "uart0": the world has several machines (a b): write MACHINE/uart0 (it is in a and b)
 *
 * Dependencies: machine.h, world.h.
 */
#ifndef UAM_NAME_H
#define UAM_NAME_H

#include "uam/machine.h"
#include "uam/world.h"

/* The longest name a selector holds, its machine part included. */
#define UAM_NAME_MAX 128

/* What a name may stand for (uam_name_resolve's `want`). */
enum uam_name_want {
    UAM_NAME_BRICK = 1u << 0,   /* a brick: no ":END" */
    UAM_NAME_LINE  = 1u << 1,   /* a line end, BRICK:END */
    UAM_NAME_PORT  = 1u << 2,   /* a port end, BRICK:END */
};

/* What a name resolved to: the brick, and, for BRICK:END, the end. */
typedef struct uam_name_ref {
    uam_machine *machine;   /* the brick's machine; NULL for a brick of the world */
    uam_brick   *brick;
    uam_line    *line;      /* the end, when it is a line end */
    uam_port    *port;      /* the end, when it is a port end */
} uam_name_ref;

/*
 * Resolve `path` in world w (NULL: in's): a brick of machine `in` where the path has no
 * machine part (in NULL: of the world's one machine), of the machine it names otherwise.
 * `want` (enum uam_name_want) says what the caller takes;
 * an END that is both a line and a port end of the brick, where both are wanted, is
 * ambiguous. UAM_OK with *out filled, or UAM_ERR_INVALID with the reason in err (which
 * may be NULL): nothing logged.
 */
uam_status uam_name_resolve(uam_world *w, uam_machine *in, const char *path, unsigned want,
                            uam_name_ref *out, char *err, size_t errlen);

/* A hart and a space of machine m by name (an optional machine part, which must be m's).
 * NULL with the reason in err, the harts or spaces of m listed. */
uam_hart  *uam_name_hart(uam_machine *m, const char *name, char *err, size_t errlen);
uam_space *uam_name_space(uam_machine *m, const char *name, char *err, size_t errlen);

/* ---- selectors ------------------------------------------------------------------------ */

/* Which selectors an option or command takes (uam_name_take's `allow`). */
enum uam_name_sel_kind {
    UAM_SEL_HART  = 1u << 0,
    UAM_SEL_SPACE = 1u << 1,
};

/* The selectors given: each "" when not. */
typedef struct uam_name_sel {
    char hart[UAM_NAME_MAX];
    char space[UAM_NAME_MAX];
} uam_name_sel;

/*
 * Take the selectors out of `list`, an option's or a command's comma-separated items,
 * edited in place: every item "hart=NAME" and "space=NAME" (blanks around the item and
 * its '=' allowed) is removed, and the others stay, in order, joined by single commas.
 * `allow` (enum uam_name_sel_kind) says which the option takes. false with the reason in
 * err: a selector it does not take, one given twice, an empty or too long NAME.
 */
bool uam_name_take(char *list, unsigned allow, uam_name_sel *sel, char *err, size_t errlen);

/* What an option acts on, its selectors resolved in a machine. */
typedef struct uam_name_where {
    uam_hart  *hart;    /* hart=: that hart; NULL: every hart */
    uam_space *space;   /* space=, else the space of hart=, else the machine's first */
    uam_hart  *xlate;   /* the hart a virtual address of `space` is translated through:
                         * hart=, else the first that executes in the space; NULL: none
                         * does (physical addresses only) */
} uam_name_where;

/*
 * Resolve sel in machine m (uam_name_hart, uam_name_space) into *out, with the defaults
 * above. false with the reason in err: a name not found, or a hart= and a space= that do
 * not go together (the hart executes in another space).
 */
bool uam_name_select(uam_machine *m, const uam_name_sel *sel, uam_name_where *out, char *err,
                     size_t errlen);

#endif /* UAM_NAME_H */
