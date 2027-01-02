#!/bin/sh
# record-run.sh - uam-run --record and --replay end to end (uam/record.h, REDESIGN 23.8, stages
# B1 and B2) on rv32-test with echotest.elf, which sleeps until console input wakes it, echoes
# each byte with its count and ends (status 0) on 'q', and on pair-test with consoletest.elf
# (always running) beside it.
#
#   record-run.sh UAM_TEST_RUN ECHOTEST.ELF CONSOLETEST.ELF [SMPTEST.ELF]
#
# A run fed from a pipe is recorded; replayed with nothing on stdin, then with other bytes on
# it (not read), it prints the same, exits the same and ends with the same state digest, and
# says the digests agree. A scripted console is named, not recorded: a replay with another
# script is refused. Two harts (-o cpus=2); a board of two machines on the turn runner,
# replayed on it and on threads (--threads); a replay cut short by a time bound saved to a
# snapshot and replayed on from it (--load-snapshot), a recording begun from that snapshot
# (which holds places) replayed from it, and a replay cut at a --break replayed on (a stop
# of the replay's own keeps its exit status: --break, --on stop, --guard, SIGINT); media
# digests compared by the replay (--replay-media), also cut and replayed on; a
# recording stopped by SIGINT, on one machine and on two (closed where the run went on to,
# exit 130), replaying to the same digests. With SMPTEST.ELF, harts in rounds on cycle clocks
# (-o cpus=N -o clock=unit, busy harts): a recording stopped by SIGINT replays to its digests,
# and replays cut at time bounds (snapshots) and replayed on from each end with the
# recording's digest (a time limit pauses the running hart inside its turn, REDESIGN 19.9).
# Refused: a truncated log, another image (another start), --record --threads, --record with
# --replay, --replay with fuzzing.
set -u
run=$1
elf=$2
cons=$3
smp=${4:-}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
bad=0

ok() { echo "ok: $1"; }
fail() { echo "FAIL: $1"; bad=1; }

# want RC PATTERN WHAT: the last run's exit status and a line of its stderr
want() {
    if [ "$rc" = "$1" ] && grep -q -- "$2" "$tmp/err"; then
        ok "$3"
    else
        fail "$3: exit $rc (want $1), stderr:"
        sed 's/^/    /' "$tmp/err" | head -5
    fi
}

printf 'abcq' | "$run" -b rv32-test --record "$tmp/rec.log" --state-digest "$elf" \
    >"$tmp/out0" 2>"$tmp/err"
rc=$?
want 0 "recorded 1 entries to" "a recording from a pipe"
d0=$(sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$tmp/err")
for input in none other; do
    if [ $input = none ]; then
        "$run" -b rv32-test --replay "$tmp/rec.log" --state-digest "$elf" </dev/null \
            >"$tmp/out1" 2>"$tmp/err"
    else
        printf 'zzzzx' | "$run" -b rv32-test --replay "$tmp/rec.log" --state-digest "$elf" \
            >"$tmp/out1" 2>"$tmp/err"
    fi
    rc=$?
    want 0 "every machine's state digest agrees" "replay, $input on stdin: agrees"
    d1=$(sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$tmp/err")
    if [ -n "$d0" ] && [ "$d0" = "$d1" ] && cmp -s "$tmp/out0" "$tmp/out1"; then
        ok "replay, $input on stdin: the same output and state digest ($d1)"
    else
        fail "replay, $input on stdin: digest $d1 (recorded $d0) or output differs"
        diff "$tmp/out0" "$tmp/out1" | head -5
    fi
done

"$run" -b rv32-test --console string:abq --record "$tmp/s.log" "$elf" >/dev/null 2>"$tmp/err"
rc=$?
want 0 "recorded 0 entries to" "a scripted console: nothing recorded"
"$run" -b rv32-test --console string:abq --replay "$tmp/s.log" "$elf" >/dev/null 2>"$tmp/err"
rc=$?
want 0 "agrees" "the same script: replayed"
"$run" -b rv32-test --console string:abx --replay "$tmp/s.log" "$elf" >/dev/null 2>"$tmp/err"
rc=$?
want 2 "scripted stream /console differs from the log's (string:abq)" "another script refused"

head -c 200 "$tmp/rec.log" >"$tmp/short.log"
"$run" -b rv32-test --replay "$tmp/short.log" "$elf" </dev/null >/dev/null 2>"$tmp/err"
rc=$?
want 2 "truncated" "a truncated log refused"
"$run" -b rv32-test --replay "$tmp/rec.log" --entry 0x80000004 "$elf" </dev/null >/dev/null \
    2>"$tmp/err"
rc=$?
want 2 "differs from the log's start" "another start refused"
# rec NAME RC ARGS...: record ARGS (stdin from the caller) to $tmp/NAME.log; then replay it
# with and without --threads when the board has several machines (THREADS=1)
rec() {
    name=$1
    want_rc=$2
    shift 2
    "$run" "$@" --record "$tmp/$name.log" --state-digest >"$tmp/$name.r.out" 2>"$tmp/$name.r.err"
    rc=$?
    cp "$tmp/$name.r.err" "$tmp/err"
    want "$want_rc" "recorded" "$name: recorded (exit $want_rc)"
}
# rep NAME ARGS...: replay $tmp/NAME.log: it agrees, the same state digest lines
rep() {
    name=$1
    shift
    "$run" "$@" --replay "$tmp/$name.log" --state-digest </dev/null >"$tmp/$name.p.out" \
        2>"$tmp/err"
    rc=$?
    if grep -q "state digest agrees" "$tmp/err" \
        && [ "$(grep 'state digest [0-9a-f]*$' "$tmp/$name.r.err")" = \
             "$(grep 'state digest [0-9a-f]*$' "$tmp/err")" ]; then
        ok "$name: replayed ($*), the same digests"
    else
        fail "$name: replay ($*): exit $rc, stderr:"
        sed 's/^/    /' "$tmp/err" | head -8
    fi
}

{ sleep 0.2; printf 'ab'; sleep 0.3; printf 'q'; } | rec harts 0 -b rv32-test -o cpus=2 "$elf"
rep harts -b rv32-test -o cpus=2 "$elf"

pair="-b pair-test --image a=$cons --image b=$elf --console a/null --console b/stdio"
{ sleep 0.2; printf 'ab'; sleep 0.3; printf 'q'; } | rec pair 0 $pair
rep pair $pair
rep pair $pair --threads
if cmp -s "$tmp/pair.r.out" "$tmp/pair.p.out"; then ok "pair: b's console the same"; else
    fail "pair: b's console differs"; fi

# a replay cut short by a time bound, saved; replayed on from the snapshot
{ sleep 0.2; printf 'ab'; sleep 0.3; printf 'cd'; sleep 0.3; printf 'q'; } |
    rec cut 0 -b rv32-test "$elf"
"$run" -b rv32-test --replay "$tmp/cut.log" --max-ticks 500 --save-snapshot "$tmp/cut.snap" \
    "$elf" </dev/null >"$tmp/cut1.out" 2>"$tmp/err"
rc=$?
want 124 "stopped short of the log's end" "cut: a replay cut short keeps its exit status"
rep cut -b rv32-test --load-snapshot "$tmp/cut.snap"
cat "$tmp/cut1.out" "$tmp/cut.p.out" >"$tmp/cut.both"
if cmp -s "$tmp/cut.both" "$tmp/cut.r.out"; then ok "cut: the two parts print the recording's"
else fail "cut: the two parts' console differs"; fi

# a recording begun from that snapshot (which holds the replay's places) starts at them: its
# replay from the snapshot agrees
{ sleep 0.2; printf 'ef'; sleep 0.3; printf 'q'; } |
    rec again 0 -b rv32-test --load-snapshot "$tmp/cut.snap"
rep again -b rv32-test --load-snapshot "$tmp/cut.snap"
if cmp -s "$tmp/again.r.out" "$tmp/again.p.out"; then ok "again: the same console"; else
    fail "again: the console differs"; fi

# a replay cut at a --break (stopped short of the log's end: no digests compared, the stop's
# exit 127 kept), saved at the stop; replayed on from that snapshot it agrees, with the
# recording's digest
"$run" -b rv32-test --replay "$tmp/cut.log" --break putdec --save-snapshot "$tmp/brk.snap" \
    "$elf" </dev/null >"$tmp/brk1.out" 2>"$tmp/err"
rc=$?
want 127 "short of the log's end (.*): no digests compared" "break: a replay cut at a --break"
# the other stops of the replay's own keep their exit status too: an --on stop (127), a guard
# (129, on echotest's count, its address from nm)
"$run" -b rv32-test --replay "$tmp/cut.log" --on 'pc=putdec,stop' "$elf" </dev/null \
    >/dev/null 2>"$tmp/err"
rc=$?
want 127 "short of the log's end (.*): no digests compared" "break: an --on stop in a replay"
count=$(nm "$elf" 2>/dev/null | sed -n 's/^\([0-9a-f]*\) b count$/\1/p')
if [ -n "$count" ]; then
    "$run" -b rv32-test --replay "$tmp/cut.log" --guard "p:0x$count:w" "$elf" </dev/null \
        >/dev/null 2>"$tmp/err"
    rc=$?
    want 129 "short of the log's end (.*): no digests compared" "break: a guard in a replay"
else
    echo "skip: break: a guard in a replay (no nm)"
fi
rep cut -b rv32-test --load-snapshot "$tmp/brk.snap"
cat "$tmp/brk1.out" "$tmp/cut.p.out" >"$tmp/brk.both"
if cmp -s "$tmp/brk.both" "$tmp/cut.r.out"; then ok "break: the two parts print the recording's"
else fail "break: the two parts' console differs"; fi

# --replay-media: a recording with a digest sink (rv32-test's VGA, presented every 10 ticks),
# replayed comparing the sink's digest with the log's: agrees; with another frame rate (the
# guest the same) disagrees, naming the stream (exit 133); cut by a time bound and replayed on
# from the snapshot, the chain in the snapshot: agrees; without a sink: refused (exit 2).
media="-b rv32-test -o vga=1 --video digest"
{ sleep 0.2; printf 'ab'; sleep 0.3; printf 'q'; } |
    "$run" $media -o vga-hz=10000000 --record "$tmp/media.log" "$elf" >/dev/null 2>"$tmp/err"
rc=$?
want 0 "recorded 2 entries" "media: a recording with a digest sink"
mline=$(grep '^uam-run: video: ' "$tmp/err")
"$run" $media -o vga-hz=10000000 --replay "$tmp/media.log" --replay-media "$elf" </dev/null \
    >/dev/null 2>"$tmp/err"
rc=$?
want 0 "state digest agrees, and every media digest" "media: --replay-media agrees"
"$run" $media -o vga-hz=5000000 --replay "$tmp/media.log" --replay-media "$elf" </dev/null \
    >/dev/null 2>"$tmp/err"
rc=$?
want 133 "disagrees: the video stream /video's digest" "media: other frames disagree (133)"
"$run" $media -o vga-hz=10000000 --replay "$tmp/media.log" --replay-media --max-ticks 400 \
    --save-snapshot "$tmp/media.snap" "$elf" </dev/null >/dev/null 2>"$tmp/err"
rc=$?
want 124 "stopped short of the log's end" "media: a replay cut short"
"$run" $media -o vga-hz=10000000 --replay "$tmp/media.log" --replay-media \
    --load-snapshot "$tmp/media.snap" "$elf" </dev/null >/dev/null 2>"$tmp/err"
rc=$?
want 0 "and every media digest" "media: replayed on from the cut, agrees"
if [ "$(grep '^uam-run: video: ' "$tmp/err")" = "$mline" ]; then
    ok "media: the run on from the cut ends with the recording's line ($mline)"
else
    fail "media: the run on from the cut: '$(grep '^uam-run: video: ' "$tmp/err")', want '$mline'"
fi
"$run" -b rv32-test -o vga=1 --replay "$tmp/media.log" --replay-media "$elf" </dev/null \
    >/dev/null 2>"$tmp/err"
rc=$?
want 2 "this run has no digest sink /video" "media: --replay-media without the sink: refused"

# SIGINT while recording (the pipe stays open): the input stops, the run goes on to a bound and
# the log closes there; exit 130; the replay agrees
sigint() {
    name=$1
    shift
    mkfifo "$tmp/$name.fifo"
    "$run" "$@" --record "$tmp/$name.log" --state-digest <"$tmp/$name.fifo" \
        >"$tmp/$name.r.out" 2>"$tmp/$name.r.err" &
    pid=$!
    exec 3>"$tmp/$name.fifo"   # (held open: no end of input)
    sleep 0.2
    printf 'ab' >&3
    sleep 0.8
    kill -INT $pid
    wait $pid
    rc=$?
    exec 3>&-
    cp "$tmp/$name.r.err" "$tmp/err"
    want 130 "recorded 1 entries" "$name: SIGINT ends the recording, the log closed"
}
sigint sig -b rv32-test "$elf"
rep sig -b rv32-test "$elf"
sigint sigpair $pair
rep sigpair $pair
rep sigpair $pair --threads
# the same with no window between the machines, which makes the two one thread group, but a bus:
# two threads. (The bus ends a's turns: with no join at all a, always busy, never has b's input
# asked for.) The log bounds the run, so every machine ends where it was recorded
apart="$pair -o join=none -o a/net0.bus=wire -o a/net0.latency=50us -o b/net0.bus=wire -o b/net0.latency=50us"
sigint sigapart $apart
rep sigapart $apart
rep sigapart $apart --threads=2 -s
want 124 '^stats: threads: workers=2 ' "sigapart: two threads"

if [ -n "$smp" ]; then
    # two busy harts in rounds on unit-cost cycle clocks, paced so that the signal comes
    # mid-run (pacing changes nothing the guest sees): the log closes where the run went on
    # to after the signal, and the replay, one run to that end, agrees
    harts="-b rv32-test -o cpus=2 -o clock=unit --realtime=20000000 $smp"
    sigint sigharts $harts
    rep sigharts $harts
    # SIGINT during the (paced) replay: stopped short of the log's end, exit 130 kept
    "$run" $harts --replay "$tmp/sigharts.log" </dev/null >/dev/null 2>"$tmp/err" &
    pid=$!
    sleep 0.3
    kill -INT $pid
    wait $pid
    rc=$?
    want 130 "short of the log's end (.*): no digests compared" "sigharts: SIGINT in a replay"
    # four harts in rounds of 97 ticks, the recording fed from a pipe; replays cut at time
    # bounds where no turn ends, each saved and replayed on from its snapshot: the
    # recording's digest every time (before the time limit paused the running hart inside
    # its turn, a cut ended every hart's turn there, and each replay so cut disagreed)
    four="-b rv32-test -o cpus=4 --quantum 97 -o clock=unit"
    printf 'ab' | "$run" $four --record "$tmp/four.log" --state-digest "$smp" \
        >/dev/null 2>"$tmp/four.r.err"
    rd=$(sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$tmp/four.r.err")
    for t1 in 5011 20011 40009 60013; do
        "$run" $four --replay "$tmp/four.log" --max-ticks $t1 --save-snapshot "$tmp/four.snap" \
            "$smp" </dev/null >/dev/null 2>"$tmp/err"
        "$run" $four --load-snapshot "$tmp/four.snap" --replay "$tmp/four.log" --state-digest \
            "$smp" </dev/null >/dev/null 2>"$tmp/err"
        rc=$?
        pd=$(sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$tmp/err")
        if [ -n "$rd" ] && [ "$pd" = "$rd" ] && grep -q "state digest agrees" "$tmp/err"; then
            ok "four harts: a replay cut at $t1 and replayed on agrees ($pd)"
        else
            fail "four harts: a replay cut at $t1 and replayed on: exit $rc, digest $pd (recorded $rd)"
            sed 's/^/    /' "$tmp/err" | head -4
        fi
    done
fi

"$run" -b rv32-test --threads --record "$tmp/x.log" "$elf" </dev/null >/dev/null 2>"$tmp/err"
rc=$?
want 2 "decision 9" "--record --threads refused"
"$run" -b rv32-test --record "$tmp/x.log" --replay "$tmp/rec.log" "$elf" </dev/null \
    >/dev/null 2>"$tmp/err"
rc=$?
want 2 "does not combine with --replay" "--record with --replay refused"
"$run" -b rv32-test --replay "$tmp/rec.log" --fuzz-begin 0x80000000 \
    --fuzz-input mem:0x80001000,len=0x80001100 --fuzz-replay "$tmp/rec.log" \
    "$elf" </dev/null \
    >/dev/null 2>"$tmp/err"
rc=$?
want 2 "leaves the log's" "--replay with fuzzing refused"
exit $bad
