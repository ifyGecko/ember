#!/bin/sh
# hub-trace.sh HUB TEST_RUNNER LINKTEST_ELF [--record] REF - what two emulations of
# tests/firmware/linktest.c on rv32-test, each its own process on an exact uam-link-hub,
# show of their exchange, against the record REF (tests/link/hub-trace.ref): the record a
# board of several machines in one process must equal (REDESIGN 21.11, "one process against
# several"). Two scenarios, as tests/link/link-check.sh runs them:
#
#   words    the board's message port msg0 on a link port (bus words, latency 20 us),
#            words polled (MAC mode 0x08), 100 messages: the test board's exchange
#   frames   virtio-net frames through link port p0 (bus wire, latency 50 us), sleeping
#            in WFI (mode 0x00), 100 messages: link-check's exact scenario
#
# For each: the exit status, `--trace link` (every message sent and received: time, key,
# payload, pc, icount), the console, the runner's last line and `-d` of a (role 1, which
# sends first) and b, on the interpreter; the JIT's must be the same, or the check fails
# before comparing. Not --state-digest: a node on a hub of another process saves where the
# hub's grants had brought it when its machine stopped, which the host's timing decides. --record rewrites REF instead (after a change meant to move
# what a guest observes, which REDESIGN 21.10 says no stage of step 8 makes).
#
# The commands, for a run of one process to be compared with (NODE a or b, ROLE 01 or 02):
#   words:  TEST_RUNNER -b rv32-test --link msg0=unix:SOCK,bus=words,latency=20us
#           --link-name NODE --nic net0=null -o net0.mac=02:00:00:64:08:ROLE
#   frames: TEST_RUNNER -b rv32-test --link p0=unix:SOCK,bus=wire,latency=50us
#           --link-name NODE --nic net0=link:p0 -o net0.mac=02:00:00:64:00:ROLE
# each with --console file:OUT --trace link --trace-file TRACE -d, on
# `uam-link-hub unix:SOCK --sync exact --nodes 2`.
set -eu
. "$(dirname "$0")/../portable.sh"
HUB=$1
TRUN=$2
FW=$3
shift 3
record=0
[ "${1-}" != --record ] || { record=1; shift; }
REF=$1
T=$(mktemp -d)
trap 'kill $(jobs -p) 2>/dev/null || true; rm -rf "$T"' EXIT
fail() { echo "hub-trace: FAIL: $*" >&2; exit 1; }

# run SCENARIO BACKEND: a hub and both nodes; leaves $T/SCENARIO.BACKEND (the record).
run() {
    sc=$1 be=$2
    case $sc in
    words)  link="msg0=unix:$T/hub.sock,bus=words,latency=20us" nic=net0=null mode=08;;
    frames) link="p0=unix:$T/hub.sock,bus=wire,latency=50us" nic=net0=link:p0 mode=00;;
    esac
    jit=
    [ "$be" = interp ] || jit=--jit
    rm -f "$T/hub.sock"
    "$HUB" "unix:$T/hub.sock" --sync exact --nodes 2 2>"$T/hub.err" &
    hubpid=$!
    i=0
    while [ ! -S "$T/hub.sock" ]; do
        i=$((i + 1))
        [ $i -lt 100 ] || fail "the hub did not start: $(cat "$T/hub.err")"
        sleep 0.05
    done
    for n in a b; do
        role=02
        [ $n = b ] || role=01
        rm -f "$T/$n.out" "$T/$n.trace"
        # shellcheck disable=SC2086
        timeout 120 "$TRUN" -b rv32-test --link "$link" --link-name $n --nic $nic \
            -o "net0.mac=02:00:00:64:$mode:$role" --console "file:$T/$n.out" \
            --trace link --trace-file "$T/$n.trace" -d $jit "$FW" \
            >"$T/$n.log" 2>&1 </dev/null &
        eval "pid_$n=\$!"
    done
    ra=0; rb=0
    wait $pid_a || ra=$?
    wait $pid_b || rb=$?
    wait $hubpid || true
    {
        for n in a b; do
            eval "rc=\$r$n"
            echo "== $sc $n exit $rc"
            echo "== $sc $n trace"
            cat "$T/$n.trace"
            echo "== $sc $n console"
            tr -d '\r' <"$T/$n.out"
            echo "== $sc $n runner"
            cat "$T/$n.log"
        done
    } >"$T/$sc.$be"
    [ $ra -eq 0 ] && [ $rb -eq 0 ] || fail "$sc ($be): exit $ra / $rb: $(cat "$T/a.log" "$T/b.log" "$T/hub.err")"
}

for sc in words frames; do
    run $sc interp
    run $sc jit
    cmp -s "$T/$sc.interp" "$T/$sc.jit" \
        || fail "$sc: the JIT's run differs from the interpreter's: $(diff "$T/$sc.interp" "$T/$sc.jit" | head -20)"
done
cat "$T/words.interp" "$T/frames.interp" >"$T/record"
if [ $record = 1 ]; then
    cp "$T/record" "$REF"
    echo "hub-trace: recorded $REF ($(wc -l <"$REF") lines)"
    exit 0
fi
cmp -s "$T/record" "$REF" \
    || fail "the exchange differs from $REF: $(diff "$REF" "$T/record" | head -40)"
echo "hub-trace: PASS"
