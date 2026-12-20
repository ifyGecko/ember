#!/bin/sh
# world-hub.sh TEST_RUNNER LINKTEST_ELF REF - the equivalence of REDESIGN 21.11: the two
# machines of tests/link/hub-trace.sh (tests/firmware/linktest.c) as one process, a board of
# several machines (pair-test, tests/boards/test_boards.c) run by uam-run, give each machine
# the record two processes on an exact hub give: the same messages sent and received at the
# same times, pcs and icounts, the same console, closing line and -d. REF is
# tests/link/hub-trace.ref; both its scenarios are compared:
#
#   words    msg0 on the world's bus words (20 us), words polled (MAC mode 0x08)
#   frames   each machine's virtio-net slot net0 on a link port of the world, bus wire
#            (-o M/net0.bus=wire, -o M/net0.latency=50us), sleeping in WFI (mode 0x00);
#            the board names the port net0 where the process names it p0 (--link p0=...):
#            the one word of the record that differs, put back before comparing
#
# uam-run ends a world at the first machine that stops: a (role 1) stops before b, which
# then stands short of its end. So the world's snapshot is saved there and a second run
# goes on from it (--load-snapshot) to b's stop: b's record is the first run's part and the
# second's, its closing line and -d the second's. That a world goes on from its snapshot as
# it would have run is part of what is checked.
#
# Each machine's lines carry "NAME: " and its closing line ", world time T": taken off to
# compare. Interpreter and JIT give the same record, or the check fails first.
set -eu
TRUN=$1
FW=$2
REF=$3
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "world-hub: FAIL: $*" >&2; exit 1; }

# run SCENARIO BACKEND: leaves $T/SCENARIO.BACKEND, the record as hub-trace.sh writes it
run() {
    sc=$1 be=$2
    jit=
    [ "$be" = interp ] || jit=--jit
    case $sc in
    words)  set -- --nic a/net0=null --nic b/net0=null -o a/net0.mac=02:00:00:64:08:01 \
                -o b/net0.mac=02:00:00:64:08:02;;
    frames) set -- -o a/net0.bus=wire -o a/net0.latency=50us -o b/net0.bus=wire \
                -o b/net0.latency=50us -o a/net0.mac=02:00:00:64:00:01 \
                -o b/net0.mac=02:00:00:64:00:02;;
    esac
    set -- -b pair-test --image "a=$FW" --image "b=$FW" "$@" -t link,machine=a \
        -t link,machine=b -d
    rm -f "$T"/*.out "$T"/*.trace "$T/w.snap"
    r1=0 r2=0
    # shellcheck disable=SC2086
    timeout 120 "$TRUN" "$@" $jit --console "a/file:$T/a1.out" --console "b/file:$T/b1.out" \
        --trace-file "$T/1.trace" --save-snapshot "$T/w.snap" >"$T/1.log" 2>&1 </dev/null || r1=$?
    [ $r1 -eq 0 ] || fail "$sc $be: the first run exits $r1: $(cat "$T/1.log")"
    tail -n 2 "$T/1.log" | grep -q "^uam-run: world snapshot saved" \
        || fail "$sc $be: no world snapshot: $(cat "$T/1.log")"
    grep -q "^uam-run: a: stop requested (status 0)" "$T/1.log" \
        || fail "$sc $be: the first run did not end at a's stop: $(cat "$T/1.log")"
    # shellcheck disable=SC2086
    timeout 120 "$TRUN" "$@" $jit --console "a/file:$T/a2.out" --console "b/file:$T/b2.out" \
        --trace-file "$T/2.trace" --load-snapshot "$T/w.snap" >"$T/2.log" 2>&1 </dev/null || r2=$?
    [ $r2 -eq 0 ] || fail "$sc $be: the run from the snapshot exits $r2: $(cat "$T/2.log")"
    grep -q "^uam-run: b: stop requested (status 0)" "$T/2.log" \
        || fail "$sc $be: the second run did not end at b's stop: $(cat "$T/2.log")"
    # mine NAME FILE: NAME's lines of FILE, its name taken off (and the port's: above)
    mine() { sed -n "s/^$1: //p" "$2" | sed 's/^link net0 /link p0 /'; }
    # closing NAME FILE: NAME's closing line, as a board of one prints it
    closing() { sed -n "s/^uam-run: $1: \(.*\), world time [0-9]*\$/uam-run: \1/p" "$2"; }
    {
        echo "== $sc a exit $r1"
        echo "== $sc a trace"
        mine a "$T/1.trace"
        echo "== $sc a console"
        tr -d '\r' <"$T/a1.out"
        echo "== $sc a runner"
        closing a "$T/1.log"
        mine a "$T/1.log"
        echo "== $sc b exit $r2"
        echo "== $sc b trace"
        mine b "$T/1.trace"
        mine b "$T/2.trace"
        echo "== $sc b console"
        tr -d '\r' <"$T/b1.out"
        tr -d '\r' <"$T/b2.out"
        echo "== $sc b runner"
        closing b "$T/2.log"
        mine b "$T/2.log"
    } >"$T/$sc.$be"
}

for sc in words frames; do
    run $sc interp
    run $sc jit
    cmp -s "$T/$sc.interp" "$T/$sc.jit" \
        || fail "$sc: the JIT's run differs from the interpreter's: $(diff "$T/$sc.interp" "$T/$sc.jit" | head -20)"
done
cat "$T/words.interp" "$T/frames.interp" >"$T/record"
cmp -s "$T/record" "$REF" \
    || fail "one process differs from two on a hub ($REF): $(diff "$REF" "$T/record" | head -40)"
echo "world-hub: PASS ($(grep -c ' tx ' "$T/record") messages sent, $(grep -c ' rx ' "$T/record") received)"
