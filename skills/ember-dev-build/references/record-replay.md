# Recording a session, replaying it, and the media streams

A bring-up run is deterministic as long as its input is: a scripted console (`string:`,
`script:FILE`), an image, a snapshot. Live input is not: a login typed by hand, a menu walked
through at a terminal, a socket's bytes. `--record FILE` writes that input to a **log** at
the virtual time each piece entered; `--replay FILE` enters it again at the same times. The
replay is the recorded run, instruction for instruction, and ends by comparing every
machine's state digest with the log's. The full guide, with every refusal and its line, is
the ember checkout's `docs/record.md` (`build/subprojects/ember/docs/record.md` from a
project, or the pinned commit's tree).

Use it when:

- a blocker shows only after a session typed by hand (a command sequence at a shell, a
  menu): record it once, then replay it as often as needed, with traces the live run did
  not have;
- someone else has to see the same run: hand over the log, the board's commit and the
  `run.sh` line;
- the session is the way to a state worth keeping: replay it, cut it with a time bound and
  `--save-snapshot`, and start later runs (or a fuzz campaign) from there.

When the input is known in advance, a script is simpler and needs no log: `--console
string:'help\r'`, `--console "string:cli\n,after=> "`, or `script:FILE` with expect/send
steps (`run.sh`'s comments). A recording is for input you only know once you have typed it.

## Record and replay

```bash
# the console on stdio: type at the terminal (or pipe it in); the run ends as usual
./run.sh --record build/session.log 2> build/rec.log
# again, from the log; stdin is not read
./run.sh --replay build/session.log < /dev/null > build/replay.txt 2> build/replay.log
tail -3 build/replay.log
#   uam-run: replay of build/session.log: 3 entries entered, the log's end time reached, every machine's state digest agrees
```

A run without `--realtime` goes as fast as the host allows, so a guest that waits for input
with a timeout times out before a human types: add `--realtime` to the recording (the
replay does not need it; pacing only sleeps).

What the replay needs: the same board build, the same `run.sh` line (images, `-o`,
`--mmio-rule`, `--plug`, `--medium`, `UNKNOWN_MMIO`), the same scripted consoles and `--input` file. It does not
need the same console for output (`stdio`, `stdout`, `null`, `pty` all replay a recorded
console) or the same executor (`--jit` replays a log recorded on the interpreter). Anything
else is refused before the run (exit 2), naming the first difference: `the world's state
differs from the log's start` (another image, entry or option), `machine main's brick N is
... in the log, ... in the world` (another board shape). **A rebuilt board with a device
added or changed refuses old logs**: record again after each iteration that changes the
board; a log belongs to one commit of the project.

## Looking at a recorded run

These replay to the log's digests, so add them freely: `-t` traces, `--history N`,
`--watch`, a `--guard` that does not fire, `--stats`, `--jit`, `--console null`. Two change
the machine's state and are refused unless the recording had them: `--backtrace` and
`--guard-returns` (record with them if you will want them). An `--on` rule or a `--log-pc`
keeps hit counts in the machine, so a replay with one runs the same but ends in another
digest (exit 133).

A `--break` stops the replay before the log's end: the replay compares no digests (`stopped
short of the log's end (...): no digests compared`) and the run keeps exit 127, as every
stop of the replay's own keeps its status (a bound 124, an `--on` stop 127, a guard 129,
SIGINT 130). Take what you want there (`-d`, `--dump-mem`); the run itself was the
recording's. A monitor `break` continued from runs on to the log's end, which then
disagrees in its digest only (the pc-hook note below): compare the output instead.

The monitor (`references/monitor.md`) and gdb **read** freely under a recorder or a
replayer. **Writes** (memory, registers, `send`, `input`, `irq`, `reset`, `rule`,
`mmio-rule`) are refused while recording, and during a replay they end it as diverged (exit
133, `replay of ... diverged: write: ...`): from there on the run is no longer the
recording's. `slot` and `medium` with a change are input: a recording logs them and the replay
makes them again (`slots-buses-media.md`); one given during a replay ends it the same way.

## Cutting a replay into a snapshot

```bash
# replay to 50 ms of machine time and save the state there
./run.sh --replay build/session.log --max-time 50ms --save-snapshot build/s50.snap < /dev/null
#   uam-run: replay of build/session.log: N of M entries entered, stopped short of the log's end (...): no digests compared
# go on from it: the rest of the log, or a plain run with no log at all
./run.sh --load-snapshot build/s50.snap --replay build/session.log < /dev/null
./run.sh --load-snapshot build/s50.snap -t mmio-summary < /dev/null
```

Cut with a time bound (`--max-time`, `--max-ticks`, `-n`), which keeps exit 124 and the
replay's place in the snapshot. A cut at a breakpoint (`--break` with `--save-snapshot`)
replays on as well (that cut keeps exit 127). Not before the log's first entry has entered: that snapshot is
refused as a start of the log; cut after it, or replay from the start.

A restore while recording (the monitor's `snap load`) closes the log and begins the next,
`FILE.1`, which replays from the restored snapshot.

## Exit codes

| exit | meaning | what to do |
|---|---|---|
| the run's own | the replay agrees with the log | nothing |
| 124, 127, 129, 130, 131 | a stop of the replay's own (a bound, `--break`/`--on` stop/gdb/monitor, a guard, a signal, an unmapped stop) short of the log's end: no digests compared | `--save-snapshot` there replays on |
| 130 | SIGINT/SIGTERM while recording: the input stopped, the log closed a tick later | the log is whole and replays (the replay ends with the run's own status) |
| 133 | the replay diverged (a tool's write) or disagrees (a digest, or a stop by the guest short of the end) | the line names it; a replay run with something the recording did not have |
| 2 | refused before the run | the recording's board, options, image and scripts |

A disk image is volatile unless `-o KEY-mode=rw`, and the log names it by a digest: a replay on
another image is refused. A run that writes a host file (`-o KEY-mode=rw`, a flash under `-o
persist=1`) is refused by `--record` and `--replay` both: drop the option.

`--record --threads` is refused (live input on threads would not replay): record without
`--threads`, replay with it. With `--link` (`references/links.md`) what the hub sends is
recorded, for a console, a NIC or a device's own port, on a hub of any `--sync`. The replay needs
no hub: the same `--link` options with `none` in the hub's place, and the same `--link-name`. `--record` and `--replay` are refused with fuzzing (ember-fuzz's
`references/harness.md`, "Reaching the handler", has the session-to-snapshot route).

## Keys, pointer, sound and display: `--input`, `--audio` and `--video`

ember has three media streams; a board opts in by giving a device the world's stream.

**Scripted keys and pointer (`--input FILE`).** The world's input stream `/input`: typed
events (keys in ember's numbering, pointer buttons, motion) from a script, one step a line:

```
# boot.keys: at the guest's prompt, type a command; then escape
expect login:\x20
type admin\n
expect >\x20
press f2
type run 3\n
wait 5ms
press escape
```

Steps: `expect TEXT` (the console of the machine that took the stream), `wait TIME`, `at
TIME` (`ns`/`us`/`ms`/`s` or ticks), `press`/`down`/`up KEY...` (`a`..`z`, `0`..`9`,
`enter`, `escape`, `left-shift`, `f1`..`f12`, `up`, `kp-enter`, ...; `include/uam/input.h`
lists all 105), `type TEXT` (a US layout, shift added), `click N`, `button N down|up`,
`move DX DY`, `wheel D`, `axis N V`, `device N`; and the waits for what the guest does, below. Event lines in a row enter together. A bad
line is refused before the run with its file and line. The script is part of the run: it
needs no recording, it is taken with fuzzing, and a recording names it by digest (its
replay needs the same file).

The board decides which device takes it. The PC template's 8042 already does (key events as
scan codes, buttons and X/Y motion as mouse reports):

```c
uam_input *in = uam_brick_input(uam_world_find(w, "/input"));   /* NULL without --input */
if (in && (st = uam_i8042_take_input(kbc, in)) != UAM_OK)
    return st;
```

**Waiting for the guest, not for a time.** A time guessed from a trace moves with every change of the board; these do
not:

```
# game.keys: a at the third frame, b once the guest has printed two lines, c two frames on
frame 3
press a
on write=p:0x10000000,if value==10,count=2
press b
wait 2 frames
press c
poll 500 [main]:4!=0
press escape
```

- `on pc=SYM`, `on write=RANGE`, `on read=RANGE`, with `,if COND` and `,count=N`: a place the guest reaches. Best where
  firmware polls: wait on the read of the input register, then press.
- `poll TIME COND`: memory no access of a hart shows (a device's DMA). A condition reads a device only through its `peek`; what
  cannot be read is 0.
- `frame N`, `wait N frames`: the board must say what a frame is, before sealing: `uam_machine_set_frames(m, first, period)`
  in ticks, the presenter's period where it has one. Without it: `frame: machine main declares no frames`.

Rules' syntax and symbols, as `--on` has them. They pass at the same tick on every run, with `--jit`, across snapshots, on a board
of several machines (the machine whose device took `/input`) and with `--threads`.

**Playing by hand (`--input tool`).** To find out what to write in the script, enter the events from the monitor. Stop with
`until`, then act: the same commands then make the same run, and `--record` keeps it:

```bash
RUN --input tool --monitor unix:mon.sock --monitor-wait --record play.log &
uam-mon mon.sock -c 'until frame 3; event "press a" "move 10 -3"; until wait 2 frames'
uam-mon mon.sock -c 'event "press escape"; cont'
RUN --input tool --replay play.log          # --input tool again, or the replay is refused
```

`event` alone lists the input streams and what they have to come. A stream takes a script or a tool, not both while it is recorded. In a program:
`uam_input_enter` and `uam_machine_run_until` (`docs/record.md` in ember has a whole one).

A device of the project's own (a key matrix, a keypad, a touch controller) takes it in its
`seal` op with `uam_input_set_frontend(in, can_receive, receive, dev)`: `receive` gets
`uam_input_event`s (`device`, `kind`, `code`, `value`), passes over other `device` numbers,
and the device
calls `uam_input_accept_input(in)` when the guest frees room. Without a taker `--input` is
refused (`board '...' offers no input stream (no device of it takes /input)`).

**Sound (`--audio SINK`).** The world's audio stream `/audio`. A device that makes samples
presents them with their virtual time (`uam_audio_samples(a, time, rate, channels,
UAM_SAMPLE_S16 or U8, buf, frames)`) and says it takes the stream (`uam_backend_take`).
Sinks: `digest` (a line at exit: chunks, frames, a 64-bit digest; the same line in two runs
means the same samples at the same times), `wav:PATH`, `pipe:PATH`, `fd:N` (a 40-byte
header per chunk). Nothing returns to the guest, so a sink changes no run. Refused with
fuzzing.

**Display (`--video SINK`).** The world's video stream `/video`. A board with a VGA places
the VGA presenter where the stream is there; it renders the VGA at the board's frame rate
(a period in root ticks: the root's rate over the frames a second) and presents each
picture, stamped with its tick:

```c
uam_video *video = uam_brick_video(uam_world_find(w, "/video"));   /* NULL without --video */
if (video && !uam_vga_presenter_create(m, "vga-presenter", vga, video, hz / 60))
    return UAM_ERR_INVALID;
```

It runs on a passive timer, which the guest's run never sees: the state digest is the one
without `--video`, on every clock, cut anywhere, restored and on threads. On several harts
on cycle clocks a frame is the state at the first point between turns past its tick (up to
a `--quantum` late). Sinks: `digest` (a line at exit: `video: N frames, digest 0x...`; the
same line in two runs means the same pictures at the same times), `file:PREFIX` (a PPM a
frame), `pipe:PATH`, `fd:N` (a 32-byte header per frame). Without a presenter `--video` is
refused (`board '...' offers no video stream (no presenter of it takes /video)`); refused
with fuzzing. One presenter a stream. A device of the project's own may also present from
its own events (`uam_video_frame` at a register write).

**Comparing media across cuts and replays.** A `digest` sink's chain (its count and running
digest) is kept in snapshots, outside the state digest: a run cut by `--save-snapshot` and
run on with `--load-snapshot`, a `digest` sink in both parts, ends with the uncut run's
`video:`/`audio:` line. A recording with a `digest` sink writes the sink's chain in the log;
`--replay FILE --replay-media` (the same sinks given) compares it with the replay's at the
end: `... every machine's state digest agrees, and every media digest`, or exit 133 naming
the stream that differs. Without the switch the replay compares the machines alone.

All three are documented byte by byte in `docs/record.md` (input grammar, pipe headers,
the digests).
