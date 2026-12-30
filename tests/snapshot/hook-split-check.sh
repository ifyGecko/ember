#!/bin/sh
# Runs cut at a pc hook end with the uncut run's state digest (--state-digest), on the
# interpreter and the JIT: a --snapshot-at run that goes on past it; a run stopped there by
# --break and resumed from the snapshot saved at the stop (--load-snapshot); and that
# snapshot resumed with the same --break, which does not stop again at the arrival it was
# taken at. The note that lets a hart step past the hook it stopped at is state only while
# the hart stands there.
#
#   hook-split-check.sh RUNNER BOARD FIRMWARE PC[,hart=NAME] [-- EXTRA RUNNER ARGS]
set -eu
run=$1 board=$2 fw=$3 at=$4
shift 4
[ $# -gt 0 ] && [ "$1" = "--" ] && shift
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail=0

digest() { sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$1"; }
# (the line ends with the hart's name where it is not the first)
stop_at() { sed -n 's/^uam-run: stopped by a pc hook .* after \([0-9]*\) instructions\( ([^)]*)\)\{0,1\}$/\1/p' "$1"; }
same() {   # WHAT GOT
    if [ -n "$2" ] && [ "$2" = "$want" ]; then
        echo "[ ok ] $board $1: the uncut run's digest ($2)"
    else
        echo "[FAIL] $board $1: digest '$2', the uncut run's $want"
        fail=1
    fi
}

for jit in "" --jit; do
    mode=${jit:+jit}
    mode=${mode:-interp}
    "$run" -b "$board" $jit --state-digest "$@" "$fw" </dev/null >/dev/null 2>"$tmp/full.err" || true
    want=$(digest "$tmp/full.err")
    "$run" -b "$board" $jit --snapshot-at "$at" --save-snapshot "$tmp/a.snap" --state-digest \
        "$@" "$fw" </dev/null >/dev/null 2>"$tmp/a.err" || true
    same "$mode: --snapshot-at, run on" "$(digest "$tmp/a.err")"
    "$run" -b "$board" $jit --load-snapshot "$tmp/a.snap" --state-digest "$@" </dev/null \
        >/dev/null 2>"$tmp/b.err" || true
    same "$mode: resumed from the --snapshot-at snapshot" "$(digest "$tmp/b.err")"
    "$run" -b "$board" $jit --break "$at" --save-snapshot "$tmp/c.snap" "$@" "$fw" </dev/null \
        >/dev/null 2>"$tmp/c.err" || true
    first=$(stop_at "$tmp/c.err")
    "$run" -b "$board" $jit --load-snapshot "$tmp/c.snap" --state-digest "$@" </dev/null \
        >/dev/null 2>"$tmp/d.err" || true
    same "$mode: stopped by --break, resumed" "$(digest "$tmp/d.err")"
    "$run" -b "$board" $jit --load-snapshot "$tmp/c.snap" --break "$at" "$@" </dev/null \
        >/dev/null 2>"$tmp/e.err" || true
    next=$(stop_at "$tmp/e.err")
    if [ -n "$first" ] && [ "$next" != "$first" ]; then
        echo "[ ok ] $board $mode: resumed with the --break, it steps past the stop ($first, then ${next:-none})"
    else
        echo "[FAIL] $board $mode: resumed with the --break: stopped after '$next' (the stop: '$first')"
        fail=1
    fi
done
exit $fail
