#!/bin/sh
# record-view.sh - a run whose devices go through a hart's translation (uam_hart_offer_dma_map),
# recorded and replayed: whole, and cut at time bounds that fall while copies wait, a snapshot
# saved there and the replay gone on with from it. Each ends with the recording's digest. (A
# console byte the guest does not read is the log's first entry: a cut before one is refused.)
#
#   record-view.sh UAM_TEST_RUN BOARD VIEWTEST.ELF
set -u
run=$1
board=$2
elf=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
bad=0
printf x >"$tmp/in"

digest() { sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$tmp/err"; }
go() {
    "$run" -b "$board" -o delay=5000 --state-digest "$@" "$elf" >"$tmp/out" 2>"$tmp/err" <"$tmp/in"
    rc=$?
}
for backend in "" --jit; do
    go $backend --record "$tmp/log"
    d=$(digest)
    { [ $rc = 0 ] && [ -n "$d" ]; } || { echo "FAIL: recording $backend: exit $rc"; cat "$tmp/err"; exit 1; }
    for other in "" --jit; do
        go $other --replay "$tmp/log"
        [ $rc = 0 ] && [ "$(digest)" = "$d" ] || { echo "FAIL: recorded '$backend', replayed '$other': $rc"; bad=1; }
    done
    for at in 180001 262144 500009; do
        go $backend --replay "$tmp/log" --max-ticks $at --save-snapshot "$tmp/snap"
        [ -s "$tmp/snap" ] || { echo "FAIL: no snapshot at $at"; cat "$tmp/err"; bad=1; }
        go $backend --replay "$tmp/log" --load-snapshot "$tmp/snap"
        [ $rc = 0 ] && [ "$(digest)" = "$d" ] || { echo "FAIL: cut at $at, '$backend': $rc"; cat "$tmp/err"; bad=1; }
        rm -f "$tmp/snap"
    done
done
[ $bad = 0 ] && echo "ok: $board"
exit $bad
