/*
 * uam/host.h - The host side: chardev/netdev backends, links to hubs in other
 * processes (a node's transport, a hub's server), and the host loop.
 *
 * Every backend is a brick of a world (uam/backend.h): its constructor takes the
 * world and the backend's name first, places it in the world (NULL, logged, when
 * the name is not one or the world has a brick of it), and the world frees it
 * after its machines. Its type is named after the constructor ("chardev-stdio",
 * "netdev-udp", ...). Which are live (their input comes from the host as the
 * machine runs) is said with each.
 *
 * Nothing in the machine depends on this header. Devices see only the
 * chardev.h / netdev.h / link.h interfaces; a program (uam-run, a fuzzer, an
 * external runner) chooses backends here and attaches a host loop to the world,
 * whose runner holds it (world.h).
 *
 * Pacing:
 *   UAM_PACE_VIRTUAL  (default) virtual time never waits for the host. Idle
 *                     periods are skipped instantly (host input is looked at
 *                     every 64 skips); with no timer pending, or once the
 *                     run decides the timers cannot wake the hart
 *                     (max_stall), the hart blocks until host input arrives.
 *                     Runs without host input are deterministic.
 *   UAM_PACE_REALTIME virtual time is held to at most `max_ahead` ticks ahead of
 *                     the host clock at `ticks_per_sec`, and idle periods take
 *                     real time, so host input arrives at a plausible guest time
 *                     (interactive consoles, networking).
 */
#ifndef UAM_HOST_H
#define UAM_HOST_H

#include <stdio.h>

#include "uam/chardev.h"
#include "uam/hart.h"
#include "uam/input.h"
#include "uam/link.h"
#include "uam/netdev.h"

/* ---- chardev backends ---- */
/* "chardev-null": output discarded, no input. */
uam_chardev *uam_chardev_null_create(uam_world *w, const char *name);
/* "chardev-buffer": output to `out` (NULL: discard); fixed input bytes (copied),
 * delivered as the frontend accepts them. Deterministic: no host fd. */
uam_chardev *uam_chardev_buffer_create(uam_world *w, const char *name, FILE *out,
                                       const void *input, size_t len);
/* "chardev-script": fixed input as a script, run in order: a SEND step queues its bytes for the
 * guest; an EXPECT step holds every later step back until the guest's output,
 * from the moment the step is reached, contains its bytes. Input then goes in
 * when the guest has printed what it prints just before reading it (a shell
 * prompt, "login: "), so nothing earlier in boot can consume or flush it: a
 * firmware polling the console, an OS driver clearing the receive FIFO.
 * Deterministic: the guest's output is. The bytes a match releases are handed
 * to the frontend during the guest write that completed it. Steps are copied;
 * an EXPECT of zero bytes is satisfied at once. */
typedef enum { UAM_CHARDEV_SEND, UAM_CHARDEV_EXPECT } uam_chardev_step_kind;
typedef struct uam_chardev_step {
    uam_chardev_step_kind kind;
    const void           *data;
    size_t                len;
} uam_chardev_step;
uam_chardev *uam_chardev_script_create(uam_world *w, const char *name, FILE *out,
                                       const uam_chardev_step *steps, size_t n);
/* "chardev-stdio": stdin/stdout. UAM_STDIO_RAW: put a terminal in raw mode; Ctrl-A x
 * quits, Ctrl-A Ctrl-A sends Ctrl-A. Without it, EOF on stdin just ends input.
 * UAM_STDIO_OUTPUT: output only; stdin is left alone. Live while stdin is open (not
 * opened for output only, no EOF yet). What it holds is process-wide: stdin, stdout and
 * the terminal's mode. One raw terminal per process: while one stdio backend has it raw,
 * a second asking for UAM_STDIO_RAW on a terminal is refused (NULL, with a line), from
 * whichever thread (docs/threads.md). */
enum { UAM_STDIO_RAW = 1u << 0, UAM_STDIO_OUTPUT = 1u << 1 };
uam_chardev *uam_chardev_stdio_create(uam_world *w, const char *name, unsigned flags);
/* A raw stdio console shared with an owner (the monitor): Ctrl-A KEY diverts the
 * terminal to the owner - typed bytes go to `input` instead of the guest, and guest
 * output is held (up to 1 MiB, the rest counted) - and Ctrl-A KEY again gives it back,
 * writing out what was held. `enter`/`leave` say which way it went. The owner writes
 * to stdout itself. False: `cd` is not a raw stdio console (or not a terminal). */
typedef struct uam_chardev_escape {
    uint8_t key;
    void  (*enter)(void *ctx);
    void  (*leave)(void *ctx);
    void  (*input)(void *ctx, const uint8_t *buf, size_t len);
    void   *ctx;
} uam_chardev_escape;
bool uam_chardev_stdio_set_escape(uam_chardev *cd, const uam_chardev_escape *e);
/* Divert (or give back) from the owner's side; no enter/leave call. */
void uam_chardev_stdio_divert(uam_chardev *cd, bool on);
bool uam_chardev_stdio_diverted(uam_chardev *cd);
/* "chardev-pty": a pseudo-terminal; its path is logged (connect with screen/picocom).
 * Live. */
uam_chardev *uam_chardev_pty_create(uam_world *w, const char *name);
/* "chardev-socket": server socket, one client at a time: "tcp:PORT", "tcp:HOST:PORT",
 * "unix:PATH". Live. */
uam_chardev *uam_chardev_socket_create(uam_world *w, const char *name, const char *spec);
/* Parse a backend spec (the backend is of the constructor the spec names):
 *   null | stdio | stdio-raw | pty | tcp:[HOST:]PORT | unix:PATH
 *   stdout                       stdio for output only
 *   file:OUT[,in=INPUT_FILE]     output file (- = stdout), input read from a file
 *   file:OUT,script=SCRIPT_FILE  output file, input from an expect/send script
 *   string:TEXT                  stdout + fixed input TEXT (\n, \r, \t, \\, \xHH escapes)
 *   script:SCRIPT_FILE           stdout + input from an expect/send script
 * string: and file:...,in= take a last option ,after=PATTERN (escapes as in
 * TEXT; the rest of the spec, commas included): each line of the input
 * (through its \n) waits for PATTERN in the output, typed at a prompt. Write
 * a comma just before "after=" in TEXT as \x2c. A script file has one step
 * per line, the text after the keyword's single space taken verbatim (with
 * the same escapes); blank lines and lines starting with # are skipped:
 *   expect TEXT                  wait for TEXT in the guest's output
 *   send TEXT                    queue TEXT (write \n for Enter) */
uam_chardev *uam_chardev_open(uam_world *w, const char *name, const char *spec);

/* ---- netdev backends ---- */
/* "netdev-null": frames sent are dropped, none arrive. */
uam_netdev *uam_netdev_null_create(uam_world *w, const char *name);
/* "netdev-tap" (live): Ethernet frames, the guest is a station on the host's interface.
 * Linux: a tap interface (bridge it, or give it an address). `ifname` NULL or
 * "" creates a new one (needs CAP_NET_ADMIN); an existing persistent interface
 * owned by the user (`ip tuntap add dev NAME mode tap user $USER`) needs no
 * privilege. macOS: a new vmnet host-mode segment (needs root); `ifname` is
 * the host's address on it, HOSTADDR[/PREFIX] (NULL or "": vmnet's choice). */
uam_netdev *uam_netdev_tap_create(uam_world *w, const char *name, const char *ifname);
/* "netdev-tun" (live): a tun interface (IP packets) behind an Ethernet adapter: the guest sees
 * one host-side station that answers ARP and IPv6 neighbour solicitations for
 * every address and exchanges IPv4/IPv6 with the host's routing; other
 * ethertypes are dropped. Use tap when the guest needs a real L2 segment. */
/* Linux: a tun interface, as for tap. macOS: a new utun interface (needs root),
 * `ifname` "utunN" or NULL/"" for the first free unit; it lasts as long as the
 * netdev, so it is addressed after it exists. */
uam_netdev *uam_netdev_tun_create(uam_world *w, const char *name, const char *ifname);
/* "netdev-tap-fd" / "netdev-tun-fd" (live): an already attached tap (tun = false) or tun
 * fd, e.g. inherited from a privileged launcher (on macOS a tun fd is a utun control
 * socket). Ownership of the fd passes to the netdev. */
uam_netdev *uam_netdev_tap_fd_create(uam_world *w, const char *name, int fd, bool tun);
/* "netdev-udp" (live): frames as datagrams between a local port and a remote one. */
uam_netdev *uam_netdev_udp_create(uam_world *w, const char *name, uint16_t local_port,
                                  const char *remote_host, uint16_t remote_port);
/* "netdev-pair": two in-process endpoints wired back to back, named name_a and name_b
 * (deterministic). */
uam_status  uam_netdev_pair_create(uam_world *w, const char *name_a, const char *name_b,
                                   uam_netdev **a, uam_netdev **b);
/* Parse: null | tap:[IFNAME] | tun:[IFNAME] | tap-fd:FD | tun-fd:FD |
 * udp:LPORT:RHOST:RPORT, optionally followed by ",pcap=FILE". */
uam_netdev *uam_netdev_open(uam_world *w, const char *name, const char *spec);
/* Record every frame (both directions) to a pcap file. */
uam_status  uam_netdev_capture(uam_netdev *nd, const char *path);

/* ---- links (uam/link.h) ---- */

/*
 * A link port as a chardev or a netdev, for a device model that knows only
 * those interfaces. Chardev: the bytes of one write are one message, and a
 * message's bytes are input. Netdev: a frame is a message at its exact length
 * (no padding to an Ethernet minimum); the line is up while the port reaches a
 * hub. What the device has no room for waits in the port. The adapter takes
 * the port's frontend and saves the chardev's / netdev's queue with the port;
 * the node must outlive it (its world frees it after its machines, before the
 * nodes the world holds). Types "chardev-link" and "netdev-link": live while the
 * node is connected to a hub in another process that does not keep exact time
 * (free or loose: messages arrive when the host delivers them); not live on a
 * hub in this process (the world's runner runs its machines in a fixed order),
 * on an exact hub (every message takes effect at its time), or with no hub (its
 * input is injected). In a spec: --console link:PORT, --nic P=link:PORT.
 */
uam_chardev *uam_chardev_link_create(uam_world *w, const char *name, uam_link_port *port);
uam_netdev  *uam_netdev_link_create(uam_world *w, const char *name, uam_link_port *port);

/* A time as written on a command line - a number with ps, ns, us, ms or s -
 * in picoseconds. False: not a time. */
bool uam_link_parse_time(const char *text, uint64_t *ps);

/*
 * Between processes. A hub serves connections on "unix:PATH" or
 * "tcp:[HOST:]PORT" (uam_link_server; the uam-link-hub tool is this and a
 * command line), and a node connects to it: the hub tells it how time is kept,
 * the node declares its ports. The node's name identifies it on the hub and
 * must be unique there; ties between messages are broken by it, so a run does
 * not depend on the order the nodes connected in. Add the ports first.
 * The call waits, for as long as it takes, while the hub holds the node until
 * the others it was told to wait for have joined (start_members).
 * UAM_ERR_FAULT: no hub there, or one that does not speak this protocol
 * version; UAM_ERR_REJECTED: the hub refused the node - a port it will not
 * have, or a name already taken (the reason is in err).
 */
uam_status uam_link_node_connect(uam_link_node *n, const char *spec, char *err, size_t errlen);
/*
 * For a snapshot of every node at the same moment (exact mode): each node runs
 * to `time`, then calls this, which tells the hub and returns once every node
 * stands there and everything sent before has been handed over. A snapshot
 * taken then, on each node, is one consistent state of the whole; the hub holds
 * nothing and needs no file. False: the hub went away. A node that is not
 * connected to another process returns true at once.
 */
bool       uam_link_node_barrier(uam_link_node *n, uint64_t time);

typedef struct uam_link_server uam_link_server;
uam_link_server *uam_link_server_create(uam_link_hub *hub, const char *spec);
void             uam_link_server_destroy(uam_link_server *s);
/* Serve for up to timeout_ms (<0: until something happens). False once every
 * node that joined has left. */
bool             uam_link_server_step(uam_link_server *s, int timeout_ms);
/* Log joins, leaves and every message routed, one line each (NULL: nothing). */
void             uam_link_server_set_log(uam_link_server *s, FILE *log);
uint64_t         uam_link_server_messages(const uam_link_server *s);

/* ---- host loop ---- */
typedef enum uam_pacing { UAM_PACE_VIRTUAL, UAM_PACE_REALTIME } uam_pacing;

typedef struct uam_host uam_host;

uam_host  *uam_host_create(void);
/* Does not close the chardevs/netdevs/input streams added to it (their world does). */
void       uam_host_destroy(uam_host *h);
uam_status uam_host_add_chardev(uam_host *h, uam_chardev *cd);
uam_status uam_host_add_netdev(uam_host *h, uam_netdev *nd);
/* An input stream (input.h) polled as a chardev is (its descriptor, if it has one, waited
 * on; uam_input_poll between blocks): a live source a program writes (input.h, "Sources").
 * The scripted input file needs no host loop. A stream only a tool feeds (uam_input_tool_open) is
 * never read, but a machine asleep is waited for through it while an owner's descriptor
 * (uam_host_add_fd: the tool's) is served. */
uam_status uam_host_add_input(uam_host *h, uam_input *in);
/* Service a link node's connection to its hub: messages are taken as they
 * arrive and, where the hub keeps time, the machine waits for its grants here
 * (an idle machine without blocking the others). Add it before the run. */
uam_status uam_host_add_link(uam_host *h, uam_link_node *n);
void       uam_host_set_pacing(uam_host *h, uam_pacing pacing, uint64_t ticks_per_sec,
                               uint64_t max_ahead_ticks);
/* An owner's own file descriptor (a control channel such as the monitor's): polled
 * with the others, `fn` called when it is readable or hung up. It never counts as
 * input that could wake an idle hart, so a run that can only deadlock still ends.
 * The callback may add or remove fds. */
typedef void (*uam_host_fd_fn)(void *ctx, int fd);
uam_status uam_host_add_fd(uam_host *h, int fd, uam_host_fd_fn fn, void *ctx);
void       uam_host_remove_fd(uam_host *h, int fd);
/* Called at the end of every host poll (every few thousand blocks while the machine
 * runs, and each wait): an owner's periodic work, such as timeouts. Any number: a
 * subscriber list (common.h), called in the order added; add returns an id (>= 0; -1 when
 * out of memory or fn is NULL), remove takes that id off (inside a call round too: the one
 * removed is not called again). */
typedef void (*uam_host_tick_fn)(void *ctx);
int        uam_host_add_tick(uam_host *h, uam_host_tick_fn fn, void *ctx);
void       uam_host_remove_tick(uam_host *h, int id);
/* Real-time pacing: start again from the host clock now (after the machine was held
 * still, so the pause is not made up for). */
void       uam_host_resync(uam_host *h);
/* Attach the host loop to the sealed world w: its runner holds it, and every machine of w
 * looks for host input between blocks and waits for it while idle through it. One host
 * loop per world; attaching it elsewhere lets go of the world it was attached to.
 * UAM_ERR_INVALID: w is not sealed; UAM_ERR_EXISTS: w has another host loop (an error
 * line each). Either may go first: a world freed while the host loop is attached detaches
 * it, and the loop forgets the chardevs, netdevs and input streams added to it (the
 * world's own); it may be attached to another world after. */
uam_status uam_host_attach(uam_host *h, uam_world *w);
/* Service host I/O once, waiting up to timeout_ms (-1: until something happens). */
void       uam_host_poll(uam_host *h, int timeout_ms);

#endif /* UAM_HOST_H */
