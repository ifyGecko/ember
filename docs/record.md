# Recording and replaying, and the media streams

A run of ember is a function of its machine, its image and its input. Most input is already
part of the run: a scripted console (`string:`, `script:FILE`, `file:OUT,in=FILE`), a fuzz
input, the scripted input file. **Live input** is not: what a person types on a terminal, a
socket's bytes, a host network interface's frames arrive at host timing, and a second run
does not get them at the same virtual times. The **recorder** writes them to a file, the
**log**, at the virtual time each enters; the **replayer** enters them again from the log, at
those times, by the same path. A replay is the recorded run, instruction for instruction,
and it ends by comparing every machine's state digest with the log's.

Beside it are three **media streams**: video and audio leave a machine as frames and chunks
of samples with their virtual times, to sinks on the host; input enters it as typed events
(keys, pointer buttons and motion) from a scripted input file. None of them changes what a
guest does: nothing returns from a video or audio sink, and scripted input is part of the
run as a console script is.

All of it is opt-in. A board that places no recorder, replayer or media stream runs as it did
before, and pays nothing. The design, the measurements and what is open are
`REDESIGN.md` section 23 (23.8, 23.9, 23.19 "As landed", 23.17 and 23.18).

Contents: [quick start](#quick-start) · [what a recording is](#what-a-recording-is) ·
[uam-run](#recording-and-replaying-with-uam-run) · [several harts and worlds](#several-harts-several-machines-threads) ·
[disks](#disks-and-flash-files) · [snapshots](#snapshots-during-a-recording-and-a-replay) · [signals](#stopping-a-recording-sigint) ·
[the log](#what-a-log-holds) · [refusals and exit codes](#refusals-and-exit-codes) ·
[tools](#the-monitor-gdb-and-the-other-tools) · [fuzzing](#fuzzing-and-recording) ·
[in a program](#in-a-program) · [video](#video) · [audio](#audio) ·
[input](#input-the-scripted-input-file) ([waits](#waiting-for-the-guest), [from a tool](#input-from-a-tool)) · [comparing runs](#comparing-two-runs) ·
[not there](#what-is-not-there) · [API](#api-map)

## Quick start

```sh
# record a session typed on the console, then replay it
build/uam-run -b rv32-ref --record session.log fw.elf
build/uam-run -b rv32-ref --replay session.log fw.elf

# keys from a script, to a board with a keyboard controller
build/tests/uam-test-run -b rv32-test -o kbd=1 --input keys.txt kbd.elf

# keys entered by hand from the monitor
build/tests/uam-test-run -b rv32-test -o kbd=1 --input tool --monitor unix:mon.sock kbd.elf

# a board's sound: a digest line at exit, or a WAV file
build/tests/uam-test-run -b rv32-test -o tone=1 --max-time 100ms --audio digest tone.bin
build/tests/uam-test-run -b rv32-test -o tone=1 --max-time 100ms --audio wav:out.wav tone.bin

# a board's display: a digest line at exit, or a PPM a frame
build/tests/uam-test-run -b rv32-test -o vga=1 --max-time 100ms --video digest fw.bin
build/tests/uam-test-run -b rv32-test -o vga=1 --max-time 100ms --video file:frame- fw.bin
```

`--record` and `--replay` work on every board. `--input`, `--audio` and `--video` need a
board with a device (or a presenter) that takes the stream; no reference board has one, and
ember's test board `rv32-test` (in `build/tests/uam-test-run`, the test boards' runner) has an
8042 keyboard controller (`-o kbd=1`), a tone generator (`-o tone=1`) and a VGA (`-o vga=1`,
presented with `--video`; so does `x86_64-test -o vga=1`). The examples below use ember's
own test firmware (`build/tests/firmware/`); every output shown is a real run's.

## What a recording is

- **What it holds.** Every entry of every live stream the recorder watches: a console read
  from stdio, a pty or a socket, a network port on a host interface, an input stream a
  program feeds from the host or a tool enters events into (`--input tool`). An entry is the stream, the virtual time it entered (the
  taking machine's ticks) and its bytes. Scripted streams are not recorded: the log names
  each by its spec and a digest of its steps, and the replay runs them as themselves.
  A change of what is in a slot (`uam/slot.h`) asked for from outside the run, by a person
  at the monitor (`slot`), a tool or the host program (`uam_slot_change`), is input too: its
  entry is the slot, the tick it was made at and what was put in. Every slot of the board
  is recorded, nothing has to be asked for. A change the run makes itself (a device's
  request, a hook, `--plug`) is in no log: the replay's run makes it again. A change of
  the medium in a drive (`uam/media.h`) is treated alike: from outside (the monitor's
  `medium`, `uam_media_change`) it is an entry of the drive, by the run (`--medium`) none.
  The guide to both is [`slots-buses-media.md`](slots-buses-media.md).
- **How live input enters under a recorder.** Not at the host poll that read it, as without
  one, but from a timer of the taking machine one tick later, after every other timer of
  that tick, as much as the stream has room for (a console's ring, a network queue, an
  input queue); the rest is kept and the host is read no more until it has entered, by the
  first poll that finds room for some of it. So live
  input under a recorder enters a tick later than without one, which only a live run can
  see. (A change from outside of what is in a slot or a drive enters a tick after it was asked
  for with a recorder and without one alike.) The replay enters each entry from the same kind of timer at the same time, so the
  machine meets the same input at the same point of its run on one hart, on several harts
  in rounds and on a world of several machines. On a bus-timed hart (`docs/clock.md`, "Bus
  timing") that timer, like every other, fires at the first device access at or past its
  time, so an entry due inside an instruction enters there, in the recording and in the
  replay alike.
- **What it guarantees.** A replay of the log, on the same board with the same options and
  image (or the same snapshot), ends in the state the recording ended in: the log's closing
  record has every machine's state digest (and the world's), and the replay compares them.
  The replay may run on the interpreter or the JIT, whatever the recording ran on; a world
  records on the turn runner and replays on it or on the threaded runner.
- **What it does not.** Output is not in the log: a console's output, frames and samples
  are what the replayed run makes (the same, since the run is). A tool's write (the monitor,
  gdb) is not in the log: refused while recording, and it ends a replay. (The monitor's `slot`,
  `medium` and `event` are no writes but input: above.) A recording made
  with one set of options replays only with options that build the same machine.

## Recording and replaying with uam-run

`--record FILE` records the run's live input; `--replay FILE` runs it again. Here
`echotest.elf` sleeps until a console byte wakes it, echoes each byte with its count and
ends on `q`; three entries typed at host times:

```
$ { sleep 0.2; printf 'ab'; sleep 0.3; printf 'cd'; sleep 0.3; printf 'q'; } |
    build/uam-run -b rv32-ref --record session.log --state-digest build/tests/firmware/echotest.elf
echo: ready
<a>1
<b>2
<c>3
<d>4
echo: 5 bytes
uam-run: recorded 3 entries to session.log, closed at time 902
uam-run: stop requested (status 0) at pc=0x80000416 after 899 instructions
uam-run: state digest 368cb64ed90a177f

$ build/uam-run -b rv32-ref --replay session.log --state-digest build/tests/firmware/echotest.elf </dev/null
echo: ready
<a>1
<b>2
<c>3
<d>4
echo: 5 bytes
uam-run: replay of session.log: 3 entries entered, the log's end time reached, every machine's state digest agrees
uam-run: stop requested (status 0) at pc=0x80000416 after 899 instructions
uam-run: state digest 368cb64ed90a177f
```

The replay reads nothing from stdin (whatever is there is left), stops where the recording
ended (as `--max-time` stops a run) and keeps the run's exit status when every digest
agrees. Typed by hand at a terminal, the session is recorded the same way: `--record`
with the default console (stdio).

**What the replay needs.** The board, the options that build the machine (`-o`, `--ram`,
`--entry`, `--mmio-rule`, `--plug`, `--medium`), the image (or `--load-snapshot` of the snapshot the log
begins from), and the same scripted consoles and input scripts. It does not need the same
console for output: a recorded console replays on `stdio`, `stdout`, `null` or `pty`, since
only its output goes there (`file:OUT` is a scripted console, with or without `in=`, and is
refused where the log recorded a live one). It does not need the same executor: a recording made on
the interpreter replays on `--jit`. Anything else is refused before the run, naming the
first difference (below).

**Scripted input** is named, not recorded:

```
$ build/uam-run -b rv32-ref --console string:abq --record s.log build/tests/firmware/echotest.elf
...
uam-run: recorded 0 entries to s.log, closed at time 511
```

and its replay needs the same script (`--console string:abq --replay s.log`); another one is
refused (`the scripted stream /console differs from the log's (string:abq)`). A console
given as a script in the replay where the log recorded a live one is refused (`/console is
recorded in the log, scripted in the world`), and so is the reverse (`the log's scripted
stream /console (string:abq) is not scripted in the world`).

## Several harts, several machines, threads

Any board records. Two harts (`-o cpus=2`):

```
$ { sleep 0.2; printf 'ab'; sleep 0.3; printf 'q'; } |
    build/uam-run -b rv32-ref -o cpus=2 --record h2.log build/tests/firmware/echotest.elf
...
uam-run: recorded 2 entries to h2.log, closed at time 773
$ build/uam-run -b rv32-ref -o cpus=2 --replay h2.log build/tests/firmware/echotest.elf </dev/null
...
uam-run: replay of h2.log: 2 entries entered, the log's end time reached, every machine's state digest agrees
```

A board of several machines (a world, [`world.md`](world.md)) records on the turn runner;
each machine's entries are timers of its own clock, and the closing record has each
machine's digest, the world's digest, its time and the bound of its last run. The test
board `pair-test`, machine `b` taking the console:

```
$ pair="-b pair-test --image a=build/tests/firmware/consoletest.elf
        --image b=build/tests/firmware/echotest.elf --console a/null --console b/stdio"
$ { sleep 0.2; printf 'ab'; sleep 0.3; printf 'q'; } |
    build/tests/uam-test-run $pair --record pair.log --state-digest
...
uam-run: a: state digest 8f5c1bcfcdb17673
uam-run: b: state digest 307b4a5f2034ce24
uam-run: state digest 2a5e5fe1ecc352e8
uam-run: recorded 2 entries to pair.log, closed at world time 312945220000
$ build/tests/uam-test-run $pair --replay pair.log --state-digest --threads </dev/null
...
uam-run: replay of pair.log: 2 entries entered, the log's end on every machine reached, every machine's state digest agrees
```

**Recording on threads is refused** (`--record --threads`: `recording on threads is refused,
as live input is (decision 9); record without --threads, replay with it`). A replay on
threads is exact; when it ends at one machine's stop while others have run ahead of it
(on threads machines run side by side), it compares no digests and keeps the run's exit
status: bound such a run in world time (`--max-time`) to compare them ([`threads.md`](threads.md#running-it-uam-run---threads)).

**Links and host networks** (`tests/runner/record-link.sh`):

- *Machines on the world's own bus:* nothing of the bus is in the log. Every machine runs in
  the replay and sends its messages again, on the turn runner and on threads.
- *A host network port* (`--nic net0=udp:...`, `tap:`): each frame that came is an entry. The
  replay needs the port, not the socket: `--nic net0=null`.
- *A `--link` port of an outside hub*, whatever sits on it (a console, a network port, a device's
  own port such as `msg0` of `rv32-test`) and however the hub keeps time (`free`, `loose`,
  `exact`): what the hub sends is recorded at the machine's link node, each message whole with
  the tick it came and the tick it is due, and so is the hub's loss. A console or network port
  there is fed by the node and has no entries of its own. **The replay needs no hub**: name the
  port with the recording's bus and latency and `none` for the hub, and give the recording's
  `--link-name`:

  ```sh
  uam-run -b rv32-test --link net0=unix:/tmp/hub,bus=lan,latency=50us --nic net0=link:net0 \
      --link-name q --record session.log fw.elf
  uam-run -b rv32-test --link net0=none,bus=lan,latency=50us --nic net0=link:net0 \
      --link-name q --replay session.log fw.elf
  ```

  A hub named in a replay is not contacted. What the guest sends goes nowhere. A recording that
  ended as its hub went away (exit 132) replays to the same end and the same status; one that
  ended at `--link-stop-at` (exit 0) replays to a time limit there (124).
- *A log an older ember made* of a console or network port on a `free` hub has those streams'
  bytes, not the node's messages: its replay needs a hub to connect to, with nobody else on it.
- *What a recording does to a message that has no tick of its own to wait for* (a `free` hub's,
  or a late one on a `loose` hub): it reaches the port at the tick after the one it came in, as
  a console's bytes do under a recorder. A message for a later tick keeps its tick.
- *Refused, as the recording begins* (exit 2, no log made): a node on a hub that keeps time
  whose machine has several harts on cycle clocks, or is one of several machines of a world
  (a program's own; `uam-run` has no such run). A hub that keeps no time is taken there.
- *A snapshot while recording* holds the messages that had come, due or not. One read after a
  snapshot at the same tick counts as come a little later, when the clock has moved: only a
  second snapshot taken in between is without it. A replay from that one is right; do not resume
  a live run on a hub from it.

## Disks and flash files

A disk image is opened volatile unless the board is told otherwise (`-o KEY-mode=rw`): what the
guest writes stays in host memory and in snapshots, and the file is as it was. So a recording
and its replay start from the same disk, and the log names the image by a digest: a replay on
another is refused. Working the digest out reads the whole image once, when the recording or the
replay begins: seconds for a large one.

A boot flash's image is such a store too (`x86_64-ref --image flash=`), named in the log; what
the guest programs is the machine's memory, in every snapshot. A floppy changed under the guest
is a change of medium (above): with `--medium fdc.a=STORE@TICK` the run's own, given to the replay
again; with the monitor's `medium` an entry of the log.

A run that writes its host file as it goes, a disk with `-o KEY-mode=rw` or a flash with `-o
persist=1`, is not recorded and not replayed: the replay would start from what the recording
left in the file, and leave another behind it. Record on the volatile disk.

## Snapshots during a recording and a replay

The replay's place (the entries each stream has taken, and a hash chained over them) is
state of the machine that took the stream, saved in its snapshots as `replay/NAME` by the
recorder and the replayer alike (`replay/slot:NAME`, `replay/media:DEVICE.DRIVE` and
`replay/node:NAME` for a slot, a drive and a link node). So a snapshot taken while recording or replaying replays
from the middle of the log, and a replay can be cut, saved and run on:

```
$ build/uam-run -b rv32-ref --replay session.log --max-ticks 500 --save-snapshot cut.snap \
    build/tests/firmware/echotest.elf </dev/null
echo: ready
<a>1
<b>2
<cuam-run: replay of session.log: 2 of 3 entries entered, stopped short of the log's end (machine main stands at time 500, short of the log's end at 902): no digests compared
uam-run: virtual time limit reached (status 0) at pc=0x80000346 after 498 instructions
uam-run: snapshot saved to cut.snap
$ build/uam-run -b rv32-ref --load-snapshot cut.snap --replay session.log --state-digest </dev/null
uam-run: resumed from cut.snap at pc 0x80000346 (icount 498)
>3
<d>4
echo: 5 bytes
uam-run: replay of session.log: 3 entries entered, the log's end time reached, every machine's state digest agrees
uam-run: stop requested (status 0) at pc=0x80000416 after 899 instructions
uam-run: state digest 368cb64ed90a177f
```

A replay cut short by a bound of its own (`--max-time`, `--max-ticks`, `-n`) says so and
keeps exit 124, so that its `--save-snapshot` can be replayed on. Not a cut before the
log's first entry has entered: the replayer takes a snapshot whose streams have entered
nothing for the start of a run, and refuses it (`the log's run began from power-on, this
one from a restored snapshot`; kept so, decided 2026-12-25: a place before the first
entry would need a record in every snapshot of a recorded run). Cut after the first entry, or replay
from the start. On several harts in rounds on cycle clocks the cut may fall inside a hart's
turn: the time limit pauses the running hart there and the next run goes on in that turn
(`docs/clock.md`, "Several harts"), so a replay cut anywhere and replayed on agrees as on
one hart.

**A cut at a breakpoint replays on too.** A hart stopped at a pc hook (`--break`,
`--snapshot-at`, the monitor's `break`) keeps a note that the hooks there have run, so that
it steps past them when it goes on, also from a snapshot taken at the stop. The note is
state only while the hart stands there: once the hart has moved on it is saved as none, and
a run that stopped at a hook and went on, or was resumed from a snapshot taken there, ends
with the uncut run's state digest. A replay stopped by `--break` stands short of the log's end and
compares no digests (exit 127, below); the snapshot it saves there replays on and agrees.

**A restore while recording** (the monitor's `snap load`) ends the log, its closing record
the state before the restore, and begins the next, `FILE.1` (then `FILE.2`, ...), whose start
is the restored state. A session on `echotest.elf` with a monitor, `ab` typed between the
two commands and `cdq` after them:

```
$ build/uam-run -b rv32-ref --monitor unix:mon.sock --record ml.log --state-digest build/tests/firmware/echotest.elf
$ build/uam-mon unix:mon.sock -c "stop; snap save s0 $PWD/s0.snap; cont"
$ build/uam-mon unix:mon.sock -c "stop; snap load s0; cont"
...
uam-run: recorded 2 entries to ml.log.1, closed at time 632
uam-run: (a restore while recording ended ml.log and began the log after it; the last is ml.log.1)
```

`ml.log` replays from power-on; `ml.log.1` from the snapshot that was restored
(`--load-snapshot s0.snap --replay ml.log.1`, the snapshot saved to a file with
`snap save NAME FILE`). A restore during a replay puts the replay at the snapshot's place.
`--record` with `--load-snapshot` records a run that begins at the snapshot; its replay
begins there too, also for a snapshot that holds places (one taken during another recording
or replay): the new log starts at the places the snapshot restored, and replays from it.

## Stopping a recording: SIGINT

SIGINT or SIGTERM while recording stops the input (what was read and not yet entered is
dropped), runs on to the tick after the machine furthest on, closes the log there and exits
130. Here `ab` is written to the console through a FIFO held open, and the run is sent
SIGINT a little later, while the guest sleeps:

```
$ mkfifo in
$ build/uam-run -b rv32-ref --record int.log --state-digest build/tests/firmware/echotest.elf <in &
$ exec 3>in; sleep 0.2; printf 'ab' >&3; sleep 0.8; kill -INT $!; wait $!; echo "exit $?"
echo: ready
<a>1
<b>2
uam-run: recorded 1 entries to int.log, closed at time 410
uam-run: deadlock (waiting with no interrupt source) (status 0) at pc=0x8000049a after 409 instructions
uam-run: state digest 11beb36f58f563ec
exit 130
```

The replay ends in the same state, with the run's own exit status (125, the deadlock):

```
$ build/uam-run -b rv32-ref --replay int.log --state-digest build/tests/firmware/echotest.elf </dev/null
echo: ready
<a>1
<b>2
uam-run: replay of int.log: 1 entries entered, the log's end time reached, every machine's state digest agrees
uam-run: deadlock (waiting with no interrupt source) (status 0) at pc=0x8000049a after 409 instructions
uam-run: state digest 11beb36f58f563ec
```

## What a log holds

The format is written out in `uam/record.h`; in short, integers little-endian:

- a header: the magic `UAMRLOG\0`, the format (4), ember's version (`ABI N`, shown, not
  compared), every machine's brick list as a snapshot writes it, how the run began
  (power-on or a restored snapshot) with the world's state digest then, the sources (the
  streams: class, name, taking machine, their place at the log's start), the scripted streams
  (name, spec, digest), the stores a device took (a disk image: name, mode, sector size,
  sectors, and a digest of the image as it was opened, whatever the guest wrote since);
- the entries: time, source, length, bytes (a console's bytes, a network frame, an input
  stream's encoded events);
- a closing record: the end time, every machine's time and state digest, the world's
  digest, time and last bound, what was armed and not yet entered, and every digest sink's
  chain (its name, class, count and running digest; none without a digest sink), and every
  source's count of entries and hash over them, which reading the log checks.

A slot is a source of a class of its own, after the streams, and a change of one an entry of
its own kind: time, source, the occupant's number in the order the board declares them (0:
taken out) and its name. A drive is one too, by the name `DEVICE.DRIVE` (`disk0.a`), its entries
of the same form: the medium's number in the order declared, and its store's name. The format
has one more class of source, a link node on an outside hub (its ports with their buses and
latencies, how the hub keeps time), and entries of two kinds for it: a message (the tick it came,
the tick it is due, the port, its header and bytes) and a line event (the hub's loss, or a
restore under a connected node).

```
$ xxd session.log | head -3
00000000: 5541 4d52 4c4f 4700 0400 0000 0000 0000  UAMRLOG.........
00000010: 0700 4142 4920 3130 3501 0000 0004 006d  ..ABI 105......m
00000020: 6169 6e08 0000 0001 0800 7276 3332 696d  ain.......rv32im
```

A log is tied to a board: a changed board, image or option refuses an old log (the
redesign owes logs no compatibility). Logs of formats 1 to 3 are still read and replay as
before. They name no store: the replay says so once under `-v` and compares no disk
image. Those of formats 1 and 2 hold no digest sink's chain, so `--replay-media` refuses them
(`the log (format 2) holds none`). A log of format 1 with entries enters them all, reaches its
end and disagrees there (exit 133): its digests are of a time when a stream's place was not
part of the state.

## Refusals and exit codes

| What | When | Line (abridged) | What to do |
|---|---|---|---|
| a log cut short or not a log | `--replay`, before the run (exit 2) | `the log short.log: truncated or corrupt (its header)` | the recording did not close it (a crash, a kill -9): record again |
| another image, reset entry or option | before the run (exit 2) | `the world's state differs from the log's start (digest 0x..., the log's 0x...: another image, another reset entry, or options that change the machine)` | the recording's command line |
| another board shape | before the run (exit 2) | `machine main's brick 3 is device uam,test-finisher "test" in the log, hart rv32imac "hart1" in the world` | the recording's `-o` |
| other `--plug` or `--medium` options, or none | before the run (exit 2) | `machine main's altering instruments differ from the log's` | the recording's |
| another script | before the run (exit 2) | `the scripted stream /input differs from the log's (keys.txt): digest 0x..., the log's 0x...` | the recording's script |
| `--record` or `--replay` with a disk or a flash that writes its host file | before the run (exit 2) | `the store /disk (blockdev-file), taken by main/ahci, writes through to its host file: a replay would start from what the recording left there; open it volatile (the default)`; `the store /flash (blockdev-file), taken by main/flash, ...` | drop `-o KEY-mode=rw`, `-o persist=1` |
| another disk image, or the disk in another mode | before the run (exit 2) | `the store /disk's image differs from the log's (digest 0x..., the log's 0x...)`; `the store /disk is volatile in the log, read-only in the world`; `the store /disk has 128 sectors of 512 bytes in the log, 129 of 512 in the world` | the recording's image and `-o KEY-mode` |
| a stream recorded but scripted now, or the reverse | before the run (exit 2) | `/console is recorded in the log, scripted in the world` | a live console spec (`stdio`, `stdout`, `null`, `pty`) |
| a slot whose occupants the board declares otherwise | before the run (exit 2) | `the slot slot0's occupant 2 is card2 in the log, card3 in the world` (or the board's shape, above, where the bricks differ) | the recording's board and `-o` |
| a drive whose media the board declares otherwise | before the run (exit 2) | `the drive disk0.a's medium 2 is blue in the log, green in the world`; `the log's drive disk0.a is no drive of machine main` | the recording's board and `-o` |
| `--record --threads` | before the run (exit 2) | `recording on threads is refused, as live input is (decision 9)` | record without `--threads`, replay with it |
| `--replay` with a `--link` port that is not the log's | before the run (exit 2) | `the link node q's port net0 has latency 50 us in the log, 20 us in the world`; `the log's link node q is no node of machine main`; `the link node q of machine main, on a hub, is not in the log` | the recording's `--link` options with `none` for the hub, and its `--link-name`; see [links](#several-harts-several-machines-threads) |
| `--record` with a node on a hub that keeps time, of several harts on cycle clocks or in a world of several machines | before the run (exit 2) | `the link node q is on a hub that keeps time, and machine main has several harts on cycle clocks: such a run is not recorded (a hub that keeps no time is)` | a hub that keeps no time (`free`) |
| `--record` or `--replay` with a call handler that consults the host | before the run (exit 2) | `fit: /recorder (recorder): main/calls0 (calls-host) is nondeterministic, and determinism is needed` | a handler that uses backends and the machine's clock alone ([`calls.md`](calls.md)) |
| `--record` or `--replay` with fuzzing | before the run (exit 2) | `a fuzz input changes the run, which then leaves the log's` | see [fuzzing](#fuzzing-and-recording) |
| a tool's write during a replay | at the write; **exit 133** | `replay of session.log diverged: write: a memory write by the monitor` | none: the run is not the recording's from there on |
| a digest that differs, or a stop by the guest short of the log's end (its status, a deadlock, a livelock) | at the end; **exit 133** | `replay of x.log disagrees: machine main's state digest 0x... differs from the log's 0x...`; `... stands at time 234, short of the log's end at 902` | the replay ran with something the recording did not have: an `--on` rule or a `--log-pc` (their counts are state), another option |
| a stop of the replay's own short of the log's end: a bound (`--max-time`, `-n`, `--max-ticks`), a `--break`, an `--on` stop, gdb or the monitor stopping it, a `--guard`, an `--unknown-mmio stop`, SIGINT or SIGTERM | at the stop; **its exit status kept** (124; 127; 129; 131; 130) | `stopped short of the log's end (...): no digests compared` | none: `--save-snapshot` there replays on |
| `--replay-media` and a media digest that differs | at the end; **exit 133** | `replay of x.log disagrees: the video stream /video's digest 0x... (49 frames) differs from the log's 0x... (99)` | the replay presented other frames or samples than the recording (another `-o vga-hz`, another device) |
| `--replay-media` with a log or a run without the other's digest sinks | before the run (exit 2) | `media digests: the log holds the digest of the video stream /video; this run has no digest sink /video of that class` | the recording's `--video digest` / `--audio digest`; a log of format 1 or 2 holds none |
| SIGINT or SIGTERM while recording | **exit 130** | `recorded N entries to FILE, closed at time T` | none: the log is whole and replays |

A replay that agrees keeps the run's own exit status (0, 3 for a guest that ended with status
3, 125 for a deadlock, ...). `--threads` replays that end at a stop with machines ahead keep
it too, with no digests compared.

## The monitor, gdb and the other tools

**Reads are free** under a recorder and a replayer: the monitor's `regs`, `x`, `dev` and
gdb's reads. **Writes** (memory, a register, gdb's continue at an
address, the monitor's `write`, `load`, `reg` with a value, `send`, `input`, `link inject`,
`irq`, `reset`, `rule`, `mmio-rule`) are refused while recording, naming the recorder, since
the log holds no tool's writes:

```
error: write: a memory write refused: the recorder /recorder records this run, and its log holds no tool's writes (REDESIGN 23.16, decision 8); reads are free
```

and during a replay they go ahead and end it as diverged (the replayer enters nothing more,
and the streams take host input again):

```
[warn] record: replay /replayer: diverged at machine main's time 0: write: a memory write by the monitor; the replay ends there (0 of its 3 entries entered)
uam-run: replay of session.log diverged: write: a memory write by the monitor
```

The monitor's `snap save` and `snap load` are taken (above). So is its `slot`, which changes what
is in a slot: that is input, which a log holds. While recording it is made and logged; during
a replay it ends the replay as diverged, as a write does, and is made (`replay of session.log
diverged: slot by the monitor`). Its `medium`, which changes what is in a drive, is taken the same
way, and so is its `event`, which enters events into an input stream; but not into one a script feeds,
while recording: the log names the script and holds none of its stream's entries (`/input: a script feeds
it, which the log names and does not record; record with --input tool`). A program's own
`uam_slot_change`, `uam_media_change` or `uam_input_enter` is refused while a replay follows its log.

**Observing tools** change nothing a replay compares: traces (`-t`), `--history`, `--watch`,
a `--guard` that does not fire, `--stats` and `--jit` all replay to the log's digests. Not
`--backtrace` or `--guard-returns`: they keep state of their own (the frames), so the
machine's state differs from the log's start and the replay is refused before the run;
record with them if a replay will want them. So a replay is the place to look at a recorded
session with tools the recording did not have
(`x.log` a recording of `ab`, then `x`, on which the guest ends with status 3):

```
$ build/uam-run -b rv32-ref --replay x.log --history 4 -t exc build/tests/firmware/echotest.elf </dev/null
echo: ready
irq: entered handler at 0x8000004c from pc=0x80000496 lines=0x800 icount=141
<a>1
<b>2
irq: entered handler at 0x8000004c from pc=0x8000049a lines=0x800 icount=409
uam-run: replay of x.log: 2 entries entered, the log's end time reached, every machine's state digest agrees
uam-run: stop requested (status 3) at pc=0x800003aa after 488 instructions
history: hart0: the last 4 events before the stop (oldest first):
...
```

An `--on` rule and a `--log-pc` keep their hit counts in the machine's state (decided
2026-12-25: an instrument a run adds is part of that run), so a replay with one runs the
same and ends with another digest (exit 133); replay with the recording's instruments for
an agreement. A `--break` that stops the
replay stops it short of the log's end; the replay compares no digests there and the run
keeps the breakpoint's exit 127, as every stop of the replay's own keeps its status (a
bound 124, an `--on` stop 127, a guard 129, an unmapped access stopping 131, a signal 130):

```
$ build/uam-run -b rv32-ref --break putdec --replay session.log build/tests/firmware/echotest.elf </dev/null
...
uam-run: breakpoint at 0x80000240 (icount 233)
uam-run: replay of session.log: 1 of 3 entries entered, stopped short of the log's end (machine main stands at time 234, short of the log's end at 902): no digests compared
uam-run: stopped by a pc hook (status 0) at pc=0x80000240 after 233 instructions
$ echo $?
127
```

Take what is wanted there (`-d`, `--dump-mem`); a `--save-snapshot` at that stop replays on,
as one at a time bound does (above). A stop by the guest short of the log's end (its own
status, a deadlock, a livelock) is the run leaving the recording's: the replay disagrees,
exit 133. The monitor's `break` on a
replay, continued from, lets the replay run to the log's end, which then disagrees in its
digest only (the note above): compare the console output, `-d` or `--dump-mem` with the
recording's instead.

## Fuzzing and recording

`--record` and `--replay` are refused with fuzzing (`--fuzz-*`, `--fuzz-replay`,
`--fuzz-snapshot`): a fuzz input leaves the log's run. Logs as fuzz seeds are not built
(`REDESIGN.md` 23.17). What works:

- **A session as the start of a campaign.** Replay the session to the point the campaign
  should start from, save a snapshot there, and fuzz from it:

  ```
  $ printf 'hi' | build/uam-run -b rv32-ref --record fz.log --max-time 1ms fuzztarget.elf
  fuzztarget: ready
  uam-run: recorded 1 entries to fz.log, closed at time 100000
  uam-run: virtual time limit reached (status 0) at pc=0x800003ca after 100000 instructions
  $ build/uam-run -b rv32-ref --replay fz.log --max-time 1ms --save-snapshot fz.snap fuzztarget.elf </dev/null
  fuzztarget: ready
  uam-run: replay of fz.log: 1 entries entered, the log's end time reached, every machine's state digest agrees
  uam-run: virtual time limit reached (status 0) at pc=0x800003ca after 100000 instructions
  uam-run: snapshot saved to fz.snap
  $ build/uam-run -b rv32-ref --load-snapshot fz.snap --fuzz-begin fuzz_iteration \
      --fuzz-crash-pc fuzz_panic --fuzz-input uart0 --fuzz-replay in1 fuzztarget.elf </dev/null
  uam-run: resumed from fz.snap at pc 0x800003ca (icount 100000)
  replay: in1: crash-fault pc=0x800003a6 (store-fault cause 0x0 tval 0x40000000) insns=98 buckets=16
  ```

  (`in1` holds `FUZ!`, one of the target's planted bugs; the image is given for its
  symbols). The snapshot's places are passed over by a run
  without a replayer.
- **Scripted input is taken by fuzzing**: a console script, and `--input FILE` (keys for a
  board that needs them to reach the code under test). Each input starts from the
  snapshot at the begin pc, the script's place with it. Live input is refused by fuzzing,
  on a board of one machine as on one of several (a console on `stdio`, a pty or a socket,
  a `--nic` to the host: exit 2, `fuzzing: live input is refused`); a fuzz run's default
  console is output only ([`fuzzing.md`](fuzzing.md), *No live input*).
- **Pacing is no concern of the fuzz harness**: `--realtime` only sleeps, and a run
  without live input paced in real time is the run paced virtually (`REDESIGN.md` 23.9,
  decision 11).
- A stream of 3D calls (`--gfx`, [`gfx.md`](gfx.md#the-capture-stream)) is not in a log: it only leaves.
  A log made with one replays without, and the other way round.
- `--audio` and `--video` are refused with fuzzing (every input's run would present to the
  one sink).

## In a program

The recorder and the replayer are bricks of the world (`uam/record.h`), one per world, of no
machine and in no snapshot's brick list. A program that runs a stock board with a console on
stdio and records it, or replays it:

```c
uam_boards_register_stock();
uam_world *w = uam_world_new();
uam_chardev *con = uam_chardev_open(w, "console", "stdio");
uam_board_config cfg = { .console = con };
uam_board_find("rv32-ref")->build(w, &cfg);
uam_recorder *r = replay ? NULL : uam_world_add_recorder(w, "recorder", log);
uam_replayer *p = replay ? uam_world_add_replayer(w, "replayer", log) : NULL;
uam_world_seal(w);
uam_machine *m = uam_world_machine(w, 0);
uam_hart *h = uam_machine_hart(m, 0);
uam_image_info info;
uam_load_image(uam_hart_space(h), h, image, uam_machine_reset_pc(m), &info);
uam_machine_reset(m, info.entry);
uam_host *host = uam_host_create();      /* the host loop reads stdin */
uam_host_add_chardev(host, con);
uam_host_attach(host, w);
char why[256];
if (r) {
    uam_recorder_watch_all(r);           /* every live stream a device took */
    uam_recorder_begin(r, UAM_RECORD_POWER_ON);
} else if (uam_replayer_begin(p, UAM_RECORD_POWER_ON, why, sizeof(why)) != UAM_OK) {
    fprintf(stderr, "refused: %s\n", why);
}
uam_machine_run(m, 0);                   /* a replay stops at the log's end */
if (r) {
    uam_recorder_end(r);                 /* the closing record */
} else {
    uam_replay_result res;
    uam_replayer_result(p, &res);        /* res.agree, res.why */
}
uam_world_free(w);
uam_host_destroy(host);
```

(compiled against `libuam.a` and `libuam-boards.a`; a log it writes replays under `uam-run
-b rv32-ref --replay` and the reverse). The points to keep:

- **Begin where the run starts:** sealed, the image loaded or a snapshot restored, the
  streams' frontends set. `UAM_RECORD_RESTORED` for a run that begins at a restored
  snapshot; the replay begins the same way, or at a snapshot taken during the recording or a
  replay (its places put it in the middle of the log).
- **What is watched:** `uam_recorder_watch_all` takes every stream a device took that is not
  scripted nor on a link port, and every link node on an outside hub (`uam_recorder_watch_node`
  one; begin takes those left out); `uam_recorder_watch` one stream;
  `uam_recorder_script_spec` writes a scripted stream's spec beside its digest.
- **A replay's link nodes:** `uam_replayer_connect(p, node)` in the place where the recording's
  program connected the node to its hub, before the consoles, network ports and devices on its
  ports are made. So the replayer is placed before them.
- **The end:** a world of one machine stops at the log's end by itself (begin sets its time
  limit unless it has an earlier one; where the recording stopped as its last entry entered, a
  lost hub's handler asking for it, the replay stops there with `UAM_STOP_REQUEST`). A world of several machines is run by the caller to
  `uam_replayer_until(p)`, the recording's last bound, or unbounded when it ended at a stop.
- **The result** (`uam_replay_result`): `agree`, `diverged`, `reached_end`, `ahead` (on
  threads, ended at a stop with machines ahead), `world_differs`, `differs` (the first
  machine whose digest differs), `media_compared` and `media_differs` (with
  `uam_replayer_compare_media(p, true)` before begin), `entries`, `entered`, `why`.
- **A signal:** `uam_recorder_stop_input`, run on to a bound of the caller's choosing, then
  `uam_recorder_end`.
- **Tools of a program's own** that write to a machine call `uam_record_tool_write` first; one
  that changes what is in a slot or a drive (`uam_slot_change`, `uam_media_change`) or enters events
  (`uam_input_enter`) calls `uam_record_tool_input`, which ends a replay so that it is taken.
- **A live source of a program's own** (a window's keys, a controller): an input stream type
  (`uam_input_new` with its ops, flagged `UAM_BRICK_NONDETERMINISTIC` or with a `live` op)
  whose poll passes events with `uam_input_push`, placed on the host loop with
  `uam_host_add_input`; a recorder records it as it records a console.

Refused, a `fit:` line at sealing: a recorder with the threaded runner; by
`uam_recorder_begin`: a node on an outside hub that keeps time, of several harts on cycle
clocks or in a world of several machines ([links](#several-harts-several-machines-threads)). `UAM_NEED_RESTORABLE`
and the snapshot code take a world with either placed.

## Video

A video stream (`uam/video.h`, class `UAM_BACKEND_VIDEO`) takes frames from a device or a
board's code: `uam_video_frame(v, time, w, h, format, pixels, stride)`, the time on the
presenting machine's clock, the pixels `UAM_PIXEL_XRGB8888` (a host `uint32_t` 0x00RRGGBB,
what `uam_vga_render` gives) or `UAM_PIXEL_RGB888`. It returns whether the frame was well
formed, never whether a sink wrote it. The sinks, by `uam_video_open`'s spec:

| Spec | What it writes |
|---|---|
| `digest` | each frame's time and digest (`uam_video_digest_marks`), a running digest of them all and the count (`uam_video_digest_get`) |
| `file:PREFIX` | one binary PPM a frame (`P6`, maxval 255), `PREFIX000000.ppm`, `PREFIX000001.ppm`, ... |
| `pipe:PATH` | raw frames to a FIFO (dropped while no reader has it open, opened again at a later frame) or a file |
| `fd:N` | raw frames to an open descriptor (made non-blocking, never closed by the sink) |

A raw frame is a 32-byte header and the pixels, every integer little-endian:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `UAMV` |
| 4 | 4 | version, 1 |
| 8 | 8 | the frame's time |
| 16 | 8 | its index in the stream, from 0 (a gap: frames dropped) |
| 24 | 4 | width |
| 28 | 4 | height |
| 32 | w × h × 3 | RGB888, rows top to bottom, no padding |

```c
uam_video *v = uam_video_open(w, "video", "pipe:frames.raw");
uam_video_frame(v, time, 4, 2, UAM_PIXEL_XRGB8888, px, 4 * 4);
```

A reader of it, in Python:

```python
import struct
f = open('frames.raw', 'rb')
while (h := f.read(32)) and len(h) == 32:
    magic, version, time, index, w, h_ = struct.unpack('<4sIQQII', h)
    rgb = f.read(w * h_ * 3)
```

A reader that is slow or gone never blocks the run: a frame the descriptor has no room for is
dropped whole (none is written in part), SIGPIPE is kept from the process, and a FIFO is
opened again for the next reader, who starts at a header. `uam_video_dropped` counts them.

### The VGA presenter and `uam-run --video`

A board presents a display at a rate of its own with the **VGA presenter**
(`uam_vga_presenter_create(m, name, vga, video, period)`, `uam/dev/vga.h`): an observing
instrument that renders the VGA (`uam_vga_render`) every `period` ticks of the machine's
root clock and presents the picture, stamped with its tick, to the stream it takes. It runs
on a **passive timer** (`uam_clock_arm_passive`, [`clock.md`](clock.md#passive-timers)): a
timer the guest's run never sees, so the guest computes exactly what it computes without a
presenter, on every clock, cut anywhere, restored and on threads, and the frames are a
function of the run. Frame k shows tick k × period complete (every instruction that starts
before the next tick run, every guest timer due by then fired); on several harts on cycle
clocks, the state at the first point between turns past that tick: **up to a round
(`--quantum`) late**, never at a pause inside a turn, so a run of several harts that stops
inside its first round shows none. A mode it does not render presents nothing. It is in no
snapshot; after a restore it goes on from the restored settled tick, so a run restored
anywhere presents the frames after the cut exactly, and a digest sink, whose chain the
snapshot holds, ends with the uncut run's digest. One presenter a stream: a second is
refused (frames of two machines on threads would interleave in the host's order).

A display that is a surface in guest memory (a frame buffer, what a 3D device draws) is shown by
the **scan-out presenter** (`uam_scanout_presenter_create`, `uam/dev/scanout.h`,
[`gfx.md`](gfx.md#showing-a-surface)), with the same timer and the same promises: the board gives
it a function that says which surface is shown now.

`uam-run --video SINK` opens the world's stream `/video` (`digest`, `file:PREFIX`,
`pipe:PATH`, `fd:N`) before the board is built; a board whose presenter takes it presents,
one without is refused. With `digest` it prints a line at exit:

```
$ build/tests/uam-test-run -b rv32-test --console null -o vga=1 -o vga-hz=100000 --max-time 2ms --state-digest --video digest dac.bin
uam-run: virtual time limit reached (status 0) at pc=0x80000020 after 200000 instructions
uam-run: state digest a06350f6587c0230
uam-run: video: 199 frames, digest 0x92bd70bb6e98d73d
```

(`dac.bin`: a loop that writes colour 0 of the palette from a count, `tests/runner/video-run.sh`;
the frame of tick 2 ms shows that tick complete, so a run to it has 199.) The state digest
is the one without `--video`. On the test boards the presenter's rate is `-o vga-hz=N`
frames a second of virtual time (default 60; `x86_64-test`, `rv32-test`, and `pair-test`'s
`-o M/vga=1`, `-o M/vga-hz=N`). A board of a program's own may also present from a device
(at a register write, a retrace) or from its code.

## Audio

An audio stream (`uam/audio.h`, class `UAM_BACKEND_AUDIO`) takes chunks of samples from a
device at the device's rate: `uam_audio_samples(a, time, rate, channels, format, data, n)`, n
frames of `channels` interleaved samples, the time the first frame's, the format
`UAM_SAMPLE_S16` (`int16_t`, host order) or `UAM_SAMPLE_U8` (128 silence; its value is
(u - 128) × 256). No sink resamples, paces or plays. The sinks:

| Spec | What it writes |
|---|---|
| `digest` | each chunk's time, digest and frame count (`uam_audio_digest_marks`), a running digest, the counts (`uam_audio_digest_get`); `uam-run` prints a line at exit |
| `wav:PATH` | a 16-bit PCM WAV file, whatever the device's format; the header rewritten after every chunk, so a killed run leaves a right file; a new rate or channel count begins `PATH.1`, `PATH.2`, ... |
| `pipe:PATH`, `fd:N` | raw chunks, the video pipe's rules |

A raw chunk is a 40-byte header and the samples, little-endian:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `UAMA` |
| 4 | 4 | version, 1 |
| 8 | 8 | the chunk's time (its first frame's) |
| 16 | 8 | its index, from 0 |
| 24 | 4 | rate, frames per emulated second |
| 28 | 4 | channels |
| 32 | 4 | frames n |
| 36 | 4 | bytes of samples that follow: n × channels × 2 |
| 40 | | S16 little-endian samples, interleaved |

`uam-run --audio SINK` opens the world's stream `/audio` before the board is built; a board
whose device makes sound takes it, any other is refused (`board 'rv32-test' offers no audio
stream (no device of it takes /audio)`). The test board's tone device, with a guest that
starts it and waits (`tone.bin`, the 20 bytes `tests/runner/audio-run.sh` writes):

```
$ build/tests/uam-test-run -b rv32-test --console null -o tone=1 --max-time 100ms --state-digest --audio digest tone.bin
uam-run: virtual time limit reached (status 0) at pc=0x80000010 after 4 instructions
uam-run: state digest ac74fa1a6d19d73f
uam-run: audio: 18 chunks, 4608 sample frames, digest 0x83048729cbea3208
$ build/tests/uam-test-run -b rv32-test --console null -o tone=1 --max-time 100ms --state-digest --audio pipe:tone.raw tone.bin
uam-run: virtual time limit reached (status 0) at pc=0x80000010 after 4 instructions
uam-run: state digest ac74fa1a6d19d73f
$ xxd tone.raw | head -3
00000000: 5541 4d41 0100 0000 0300 0000 0000 0000  UAMA............
00000010: 0000 0000 0000 0000 44ac 0000 0100 0000  ........D.......
00000020: 0001 0000 0002 0000 00e0 00e0 00e0 00e0  ................
```

(the first chunk at tick 3, index 0, 44100 Hz, one channel, 256 frames, 512 bytes). The state
digest is the same with any sink or none: the guest cannot tell.

## Input: the scripted input file

An input stream (`uam/input.h`, class `UAM_BACKEND_INPUT`) enters typed events into a
machine: `{device, kind, code, value}`, the kinds a key (`code` a key in ember's own
numbering, `value` 1 pressed, 0 released), a pointer button, relative motion (X right, Y
down, the wheel away from the user) and an absolute axis. What a key becomes is the
device's: an 8042 turns it into its scan codes, a board's matrix into a row and a column.
Events are 8 bytes each in a fixed encoding (`uam_input_encode`), so the recorder takes an
input stream as it takes a console's bytes.

A program or a tool enters events with `uam_input_enter` (the monitor's `event`), as one entry a tick
later; `uam-run --input tool` (`uam_input_tool_open`) opens a stream nothing else feeds. A recording
holds such entries, and its replay takes `--input tool` too.

ember's own source of events is the **scripted input file** (`uam-run --input FILE`,
`uam_input_script_open`). One step a line, written as a console's `script:FILE` is: the
keyword, a space, its text; blank lines and lines starting with `#` skipped; the escapes
`\n \r \t \\ \xHH`.

| Step | What it does |
|---|---|
| `expect TEXT` | waits until the console's output, from the moment the step is reached, contains TEXT |
| `wait TIME` | waits TIME from the moment the step is reached |
| `at TIME` | waits until the machine's clock reads TIME (from power-on); a time past: at once |
| `frame N` | waits until frame N begins ([frames](#frames)); one that has begun: at once |
| `wait N frames` | waits until the N-th frame to begin after the step is reached |
| `on WHERE[,hart=NAME][,space=NAME][,len=N][,if COND]...[,count=N]` | waits until a tick after a place was reached (the N-th time): `pc=ADDR`, `read=`, `write=` or `access=RANGE`, as a rule of `--on` with no action |
| `poll TIME [hart=NAME] COND` | looks at a condition every TIME, and waits until it is not 0: for what no access of a hart shows, memory a device writes |
| `down KEY...`, `up KEY...` | presses, releases the keys in turn |
| `press KEY...` | presses and releases each key in turn |
| `type TEXT` | each character's key pressed and released, left-shift held where a US layout types it shifted; `\n` is enter, `\t` tab, `\x08` backspace, `\x1b` escape |
| `button N down`, `button N up`, `click N...` | pointer buttons (0 the primary, 1 the secondary, 2 the middle) |
| `move DX DY`, `wheel D`, `axis N VALUE` | relative motion, wheel motion, an absolute axis |
| `device N` | the event lines after it are the board's input device N's (0 at the start) |

TIME is a number of the machine's ticks, or a number with `ns`, `us`, `ms` or `s` (with or
without a space), converted with the clock's rate, rounded up. Key names are
`uam_key_name`'s: `a`..`z`, `0`..`9`, `space`, `enter`, `tab`, `backspace`, `escape`,
`left-shift`, `right-ctrl`, `left-alt`, `caps-lock`, `f1`..`f12`, `up`, `down`, `left`,
`right`, `home`, `page-up`, `kp-0`..`kp-9`, `kp-enter`, ... (`include/uam/input.h` lists
all 105). **Event lines in a row are one entry**: entered together, at the time the first is
reached; an entry the device has no room for waits, and so do the steps after it.

The script begins when the run starts (after the power-on reset and any `--load-snapshot`),
so `wait` counts from there. Its waits are timers of the machine and its place is the
machine's state: a run cut by a snapshot and run on enters every event at the uncut run's
time, on the turn runner and on threads (`--threads`). A snapshot taken after its last step
holds no place of it: a run resumed there with the same `--input` begins the script again.
A recorder names it by its digest; the replay needs the same script.

**Worked example.** `kbdtest.elf` prints every byte the test board's 8042 gives it (`k:XX`
the keyboard's, set 1; `a:XX` the mouse's), and `kbd: prompt> ` after the enter key:

```
# press a, type "Hi", enter at the guest's prompt, then the mouse, then escape
expect kbd: ready
wait 1ms
press a
type Hi
press enter
expect prompt>\x20
click 0
move 10 -3
press escape
```

```
$ build/tests/uam-test-run -b rv32-test -o kbd=1 --console stdout --input keys.txt build/tests/firmware/kbdtest.elf
kbd: ready
a:fa
k:1e
k:9e
k:2a
k:23
k:a3
k:aa
k:17
k:97
k:1c
kbd: prompt> k:9c
a:09
a:00
a:00
a:08
a:00
a:00
a:08
a:0a
a:00
a:08
a:00
a:03
k:01
kbd: 24 bytes
```

`a:fa` is the mouse's acknowledgement of the guest's command; `1e 9e` is `a` pressed and
released; `2a 23 a3 aa` is left-shift around `h`, `17 97` is `i`; enter is `1c`, after which
the guest prints its prompt, and its release `9c` (the three lines from `press a` to `press
enter` are one entry, queued together). Then three-byte mouse reports: button 0 down, up,
X +10, Y +3 (the mouse counts Y up). Escape (`01`) ends the guest. The time steps, shifted keys by hand:

```
at 2ms
down left-shift
press a
up left-shift
wait 500us
type a\n
```

gives `k:2a k:1e k:9e k:aa` (a capital A) at 2 ms of machine time, then `k:1e k:9e k:1c` half
a millisecond after it. A line no step reads is refused before the run with its file and
line (`bad1.txt:2: no key is called 'enterr'`; `bad3.txt:1: no key of a US layout types the
character 0xe9`), and so is a board with no device to take the stream (`board 'rv32-ref'
offers no input stream (no device of it takes /input)`).

**`--input` and the rest.** It records (named in the log, nothing recorded: `recorded 0
entries`) and replays; it is taken with fuzzing, as a console script is; it is the world's
stream `/input`, so on a board of several machines the board's code decides which device
takes it, and the `expect` steps watch the console of the machine that took it. Frames, places and
conditions are that machine's too.

**On a board of one's own:** a device takes the stream in its seal op
(`uam_input_set_frontend(in, can_receive, receive, dev)`), passes over events of other
`device` numbers, and calls `uam_input_accept_input` when the guest frees room. An 8042
takes it with `uam_i8042_take_input` (device 0's keys as scan codes, buttons and X/Y motion as
mouse reports while the mouse reports; the wheel and axes left).

### Frames

What a frame is, the board says: `uam_machine_set_frames(m, first, period)` before sealing, in ticks of the
machine's clock. Frame k begins at `first + k * period`. It is arithmetic alone, the same whether a
presenter shows pictures or not; a board with one declares the presenter's period. A script with `frame` or
`frames` on a board that declares none is refused. ember's test boards declare the VGA's and the scan-out's
period, and `rv32-test -o frame=TICKS` one with no picture. For a guest that makes its own frames, `on` with
`count=` counts them where it makes them.

### Waiting for the guest

`frame`, `on` and `poll` let a script follow what the guest does, not the console alone. Conditions are
the expressions of `--on` rules (`include/uam/rules.h`), with the image's symbols:

```
# a at the third frame, b once the guest has printed two lines, c two frames on
frame 3
press a
on write=p:0x10000000,if value==10,count=2
press b
wait 2 frames
press c
poll 500 [main]:4!=0
press escape
```

```
$ build/tests/uam-test-run -b rv32-test -o kbd=1 -o frame=4000 --console stdout --input waits.txt \
    build/tests/firmware/kbdtest.elf
kbd: ready
a:fa
k:1e
k:9e
k:30
k:b0
k:2e
k:ae
k:01
kbd: 8 bytes
uam-run: stop requested (status 0) at pc=0x800003e4 after 20703 instructions
```

- **Every wait passes at a tick the guest's run decides**, the same on the interpreter and the JIT, however the
  run is cut by snapshots, on a world and on threads. A pc counts on arrival, an access as its instruction completes.
- An `on` counts from when its step is reached. Its hook is in the machine from the script's beginning until the last
  wait has passed, so one at a busy pc costs a little on every arrival of the whole script.
- A virtual range is watched where the hart mapped it when the script began; write `p:` for a physical one.
- What a condition cannot read counts as 0: an unmapped address, a device without a `peek` handler, memory behind a
  window to another machine. A line at the level of information says so once.
- `on` and `poll` in a script take no action, no `delay=` and no `name=`; that is a rule's (`--on`).

Refused before the run, with the file and the line: `waits.txt:2: frame: machine main declares no frames
(uam_machine_set_frames)`, `bad.txt:2: on: a wait takes no action (set)`, `bad2.txt:2: poll: a time of 0 between
its looks`, a name that is neither a register nor a symbol.

### Input from a tool

`--input tool` opens `/input` with no script: what enters it is what the monitor's `event` ([`monitor.md`](monitor.md))
or a program enters. An entry comes in a tick after it was given, the last thing of that tick. Together with the
monitor's `until`, which takes the waits above, that is a way to play a guest by hand and keep the session:

```
$ build/tests/uam-test-run -b rv32-test -o kbd=1 -o frame=4000 --input tool --monitor unix:mon.sock \
    --monitor-wait --record play.log build/tests/firmware/kbdtest.elf &
$ build/uam-mon mon.sock -c 'until frame 3; event "press a" "move 10 -3"; until wait 2 frames'
! running
state: stopped
reason: until
pc: 0x800002d8
icount: 12000
! stopped reason=until pc=0x800002d8 icount=12000
tick: 12001
! running
...
$ build/uam-mon mon.sock -c 'event "press escape"; cont'
```

**Stop, then act.** An event given to a machine that runs comes in wherever the host had got to: repeatable through the
log only. Given to one stopped by a wait, the same commands make the same run every time.

The recording holds each entry (`recorded 2 entries to play.log`), and its replay takes the same options, `--input tool`
among them; without it the replay is refused (`the log's input stream /input is not in the world`). While
recording, a tool's event into a stream a script feeds is refused; without a recorder it is taken.

**In a program:** `uam_input_tool_open` opens the stream, `uam_input_parse` reads an event line,
`uam_input_enter` enters events, and `uam_machine_run_until` (`uam/wait.h`) runs the machine until a wait passes. A whole one,
with a device that counts keys:

```c
/* turns.c - A program that plays a guest: runs until a wait passes, acts, runs on. */
#include <stdio.h>
#include <stdlib.h>

#include "uam/device.h"
#include "uam/input.h"
#include "uam/isa/riscv.h"
#include "uam/wait.h"
#include "uam/world.h"

#define TRY(call) do { \
        if ((call) != UAM_OK) { fprintf(stderr, "failed: %s\n", #call); exit(1); } \
    } while (0)

/* A keypad: its register reads how many keys were pressed. */
typedef struct pad {
    uam_device dev;
    uam_input *in;
    uint32_t   pressed;
} pad;

static pad *pad_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), pad, dev); }

static void pad_receive(void *ctx, const uam_input_event *ev, size_t n)
{
    pad *p = ctx;
    for (size_t i = 0; i < n; i++)
        p->pressed += ev[i].kind == UAM_INPUT_KEY && ev[i].value;
}
static void pad_seal(uam_brick *b) { uam_input_set_frontend(pad_of(b)->in, NULL, pad_receive, pad_of(b)); }
static void pad_reset(uam_brick *b, uam_reset_kind kind) { (void)kind; pad_of(b)->pressed = 0; }
static void pad_save(uam_brick *b, uam_state_writer *w) { uam_state_put_u32(w, pad_of(b)->pressed); }
static void pad_restore(uam_brick *b, uam_state_reader *r) { pad_of(b)->pressed = uam_state_get_u32(r); }

static uam_status pad_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off, (void)size;
    *val = UAM_CONTAINER_OF(dev, pad, dev)->pressed;
    return UAM_OK;
}
static uam_status pad_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)dev, (void)off, (void)size, (void)val;
    return UAM_OK;
}
static const uam_device_ops pad_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "guide,pad", .seal = pad_seal, .reset = pad_reset,
               .save = pad_save, .restore = pad_restore },
    .impl_min = 4, .impl_max = 4,                             /* a condition reads by the byte */
    .read = pad_read, .peek = pad_read, .write = pad_write,
};

static void until(uam_machine *m, const char *wait)
{
    char why[200];
    uam_stop_reason r = uam_machine_run_until(m, wait, 100000, why, sizeof(why));
    if (r == UAM_STOP_NONE)
        printf("tick %5u: %s\n", (unsigned)uam_clock_now(uam_machine_clock(m)), wait);
    else
        printf("            %s: %s\n", wait, r == UAM_STOP_ERROR ? why : "did not pass");
}

static void enter(uam_input *in, const char *line)
{
    uam_input_event ev[16];
    size_t n;
    char why[200];
    uint64_t tick;
    if (uam_input_parse(line, NULL, ev, 16, &n, why, sizeof(why)) != UAM_OK)
        printf("%s: %s\n", line, why);
    else if (uam_input_enter(in, ev, n, &tick) == UAM_OK)
        printf("            %s, in at tick %u\n", line, (unsigned)tick);
}

int main(void)
{
    /* Counts in a1, stores the count at 0x80000100, reads the pad into a2. */
    static const uint32_t guest[] = { 0x800002b7, 0x20000337, 0x00158593, 0x10b2a023,
                                      0x00032603, 0xff5ff06f };
    uam_world *w = uam_world_new();
    uam_input *in = w ? uam_input_tool_open(w, "input") : NULL;
    uam_machine *m = in ? uam_machine_new(w, "main") : NULL;
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32))
        return 1;
    pad *p = uam_device_new(m, "pad0", sizeof(*p), &pad_ops);
    if (!p)
        return 1;
    p->in = in;
    TRY(uam_space_map_ram(uam_machine_space(m), "ram", 0x80000000, 0x1000));
    TRY(uam_space_map_device(uam_machine_space(m), &p->dev, 0x20000000, 0x100, NULL));
    uam_machine_set_reset_pc(m, 0x80000000);
    TRY(uam_machine_set_frames(m, 0, 5000));                  /* a frame every 5000 ticks */
    TRY(uam_world_seal(w));
    for (unsigned k = 0; k < sizeof(guest) / 4; k++)
        TRY(uam_space_write(uam_machine_space(m), 0x80000000 + 4 * k, 4, UAM_ACC_LE, guest[k]));

    until(m, "frame 2");
    enter(in, "press a");
    until(m, "on read=0x20000000,if value==1");               /* the guest has seen it */
    until(m, "wait 2 frames");
    enter(in, "type Hi");
    until(m, "poll 100 [0x20000000]==4");                     /* a look every 100 ticks */
    until(m, "on write=0x80000100,if value==6000");
    until(m, "frame 2");                                      /* begun long ago: at once */
    until(m, "on pc=main");
    uam_world_free(w);
    return 0;
}
```

```
$ ./turns
tick 10000: frame 2
            press a, in at tick 10001
tick 10006: on read=0x20000000,if value==1
tick 20000: wait 2 frames
            type Hi, in at tick 20001
tick 20100: poll 100 [0x20000000]==4
tick 24001: on write=0x80000100,if value==6000
tick 24001: frame 2
            on pc=main: on: 'main' is neither a register of rv32imac nor a symbol
```

`uam_machine_run_until` returns `UAM_STOP_NONE` when the wait passed, `UAM_STOP_TIME_LIMIT` at its limit, `UAM_STOP_ERROR`
with the reason in words where it is refused, else what ended the run. The guest cannot see a run that stopped
for a wait: going on, it is the run that never stopped. An `on` with no limit on a machine that sleeps for good
ends as a deadlock; a `poll` over one does as a livelock. Names in conditions need `uam_machine_set_wait_symbols`
(`uam-run` gives the image's). It runs a machine that is alone in its world, on no threads; scripts wait on those too.

(The program is built, run and compared with this page by `tests/guide-check.sh`:
`cc -std=c11 -D_DEFAULT_SOURCE -Iinclude turns.c build/libuam.a -lm -lpthread -o turns`.)

## Comparing two runs

- **The machine:** `--state-digest` in both runs; a replay compares every machine's digest
  with the log's itself.
- **Sound:** `--audio digest` in both; the line (`audio: N chunks, M sample frames, digest
  0x...`) is the same when the same samples were presented at the same times. A replay
  compares it itself with `--replay-media` (below). `wav:` files compare byte for byte.
- **Frames:** `--video digest` in both (the line `video: N frames, digest 0x...`); in a
  program a digest sink (`uam_video_digest_get` for the running digest,
  `uam_video_digest_marks` for each frame's time and digest); `file:` PPMs compare byte for
  byte.
- **Input:** a scripted file's digest is in the log, and a replay refuses another.
- **In a replay, `--replay-media`:** a recording with a digest sink (`--video digest`,
  `--audio digest`) writes each sink's chain in the log's closing record (always, at no cost
  to the run); a replay given `--replay-media` with the same sinks compares them once every
  machine's state digest agrees, and says so (`every machine's state digest agrees, and every
  media digest`); one that differs is a disagreement, exit 133, naming the stream. Without
  the switch the log's chains are passed over. A replay cut by a snapshot and replayed on
  compares too: the snapshot holds the sink's chain (above).

  ```
  $ { sleep 0.2; printf 'ab'; sleep 0.3; printf 'q'; } | build/tests/uam-test-run -b rv32-test \
      -o vga=1 -o vga-hz=10000000 --video digest --record media.log build/tests/firmware/echotest.elf
  ...
  uam-run: recorded 2 entries to media.log, closed at time 632
  uam-run: video: 63 frames, digest 0xd8ef998c0e65221e
  $ build/tests/uam-test-run -b rv32-test -o vga=1 -o vga-hz=10000000 --video digest \
      --replay media.log --replay-media build/tests/firmware/echotest.elf </dev/null
  ...
  uam-run: replay of media.log: 2 entries entered, the log's end time reached, every machine's state digest agrees, and every media digest
  $ build/tests/uam-test-run -b rv32-test -o vga=1 -o vga-hz=5000000 --video digest \
      --replay media.log --replay-media build/tests/firmware/echotest.elf </dev/null
  ...
  uam-run: replay of media.log disagrees: the video stream /video's digest 0x... (31 frames) differs from the log's 0xd8ef998c0e65221e (63) (every machine's state digest agrees)
  ```

**A digest sink's chain is state** of the machine whose presenter or device took the stream:
a snapshot holds its count and running digest (the record `backend/NAME`, once a frame or a
chunk was presented), its state digest leaves it out (a run with `--video digest` has the
state digest of a run without), and a restore puts the sink back at the snapshot's chain. So
a run cut by a snapshot and run on from it, in the same process or with `--load-snapshot` in
another, ends with the uncut run's digest line, when both parts present to a digest sink:

```
$ build/tests/uam-test-run -b rv32-test --console null -o vga=1 -o vga-hz=100000 --max-time 1ms \
    --video digest --save-snapshot cut.snap dac.bin
uam-run: virtual time limit reached (status 0) at pc=0x80000020 after 100000 instructions
uam-run: snapshot saved to cut.snap
uam-run: video: 99 frames, digest 0x0807ca81d1f68c04
$ build/tests/uam-test-run -b rv32-test --console null -o vga=1 -o vga-hz=100000 --max-time 1ms \
    --video digest --load-snapshot cut.snap --state-digest
uam-run: resumed from cut.snap at pc 0x80000020 (icount 100000)
uam-run: virtual time limit reached (status 0) at pc=0x80000020 after 200000 instructions
uam-run: state digest a06350f6587c0230
uam-run: video: 199 frames, digest 0x92bd70bb6e98d73d
```

(the uncut run's line, above). A snapshot taken with no digest sink, or before the first
frame, holds no chain: the sink restored from it starts from none. The marks follow the
chain: a restore to an earlier snapshot of the same run keeps the marks up to it, one of
another run or from a file keeps none, and the marks begin there. Every other sink keeps
what it wrote (a file sink's PPMs, a WAV file, a pipe's bytes), and frames or chunks after
the restore follow it.

## What is not there

- **A live window, host audio, a host's keyboard or controller** in the library: none, by
  decision (`REDESIGN.md` 23.16, decision 10). The pipe sinks are for a program outside
  libuam; a live input source is a program's own input stream type.
- **Frames at their exact tick on several harts on cycle clocks:** a presenter's frame is
  the state at the first point between turns past its tick, up to a round late (lower
  `--quantum`, at a speed cost, or present from a guest event). This is the design
  (decided 2026-12-25), not a gap to be filled.
- **Per-machine `--audio`, `--video` and `--input`** (`--audio MACHINE/SINK`): one stream
  each, the world's (one presenter on `/video`): of several machines the board's options say whose
  (`pair-test -o a/kbd=1`, `-o a/vga=1`).
- **Recording on threads, tool writes in a log, logs as fuzz seeds:** deferred
  (`REDESIGN.md` 23.17).
- **A script and a tool on one recorded stream**, and a tool's waits on a board of several machines or on
  threads: refused (`REDESIGN.md` 26.14, 26.16).
- **The answers of a handler that consults the host** ([`calls.md`](calls.md), `calls-host`): not logged, so such a
  machine is neither recorded nor replayed.
- **Input devices beyond the 8042** (a USB keyboard, a matrix keypad): a board's, through
  the same frontend; none in the tree. The test board's 8042 is polled, its interrupts not
  wired.

## API map

| Header | What |
|---|---|
| `uam/record.h` | `uam_world_add_recorder`, `uam_recorder_watch`, `_watch_all`, `_watch_node`, `_script_spec`, `_begin`, `_end`, `_entries`, `_log`, `_stop_input`; `uam_world_add_replayer`, `uam_replayer_connect`, `_begin`, `_until`, `_compare_media`, `_result`, `uam_replay_result`; `uam_record_tool_write`, `uam_record_tool_input`; the log's format |
| `uam/video.h` | `uam_video_frame`, `uam_video_frames`, `_dropped`, `uam_video_frame_digest`, `uam_video_open` and the sinks' constructors, `uam_video_digest_get`, `_marks`, `uam_video_new` for a sink of one's own |
| `uam/dev/vga.h` | `uam_vga_presenter_create`, `uam_vga_presenter_skipped`: the VGA presenter |
| `uam/dev/scanout.h` | `uam_scanout_presenter_create`, `uam_scanout_presenter_skipped`: a presenter of any surface in memory |
| `uam/clock.h` | `uam_clock_arm_passive`, `uam_clock_cancel_passive`, `uam_machine_settled`: a presenter's timer |
| `uam/audio.h` | `uam_audio_samples`, `uam_audio_chunks`, `_dropped`, `_frames`, `uam_audio_chunk_digest`, `uam_audio_open` and the sinks, `uam_audio_digest_get`, `_marks`, `uam_audio_wav_files`, `uam_audio_new` |
| `uam/input.h` | the event and its kinds, `uam_key` and `uam_key_name`, `_from_name`, `uam_input_encode`, `_decode`, `uam_input_set_frontend`, `_accept_input`, `_push`, `_room`, `_hold`, `uam_input_new`; from a tool: `uam_input_tool_open`, `uam_input_enter`, `_asked`, `_refuses`, `_parse`; the scripted input file: `uam_input_script_open`, `_create`, `_watch`, `_check`, `_left` |
| `uam/wait.h` | `uam_machine_run_until`, `uam_machine_set_wait_symbols`: the waits, for a program |
| `uam/machine.h` | `uam_machine_set_frames`, `uam_machine_frame_at`: what a frame is |
| `uam/dev/i8042.h` | `uam_i8042_take_input` |
| `uam/host.h` | `uam_host_add_input`, the host loop that polls live streams |
| `uam/clock.h` | `UAM_TIMER_ORDER_INPUT`, the order class of a recorded or replayed entry's timer |
| `uam/slot.h`, `uam/media.h` | `uam_slot_change`, `uam_media_change`: the changes a log holds |
