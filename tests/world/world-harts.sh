#!/bin/sh
# world-harts.sh TEST_RUNNER RV_ELF MIPS_ELF - uam-run on a board of several machines of
# several harts: rv32-mips-test -o twice=1 (tests/boards/test_boards.c), machines a and b,
# each an RV32 and a big-endian MIPS32 hart running tests/mixed's images, nothing between
# them, against the board's one machine running the same images.
#
#   dump       -d on cycle clocks (-o clock=unit): each machine's harts headed as the one
#              machine's are (`cpu N: icount=N cycles=N`), behind the machine's name
set -eu
TRUN=$1
RV=$2
MIPS=$3
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "world-harts: FAIL: $*" >&2; exit 1; }

# one NAME [ARG...]: the board's one machine; twice NAME [ARG...]: the two. stderr to
# $T/NAME.err, the exit status in $rc.
one() {
    n=$1
    shift
    rc=0
    timeout 60 "$TRUN" -b rv32-mips-test --image "mips=$MIPS" "$@" "$RV" >/dev/null \
        2>"$T/$n.err" </dev/null || rc=$?
}
twice() {
    n=$1
    shift
    rc=0
    timeout 60 "$TRUN" -b rv32-mips-test -o twice=1 --image "a=$RV" --image "b=$RV" \
        --image "mips=$MIPS" --console a/null --console b/null "$@" >/dev/null \
        2>"$T/$n.err" </dev/null || rc=$?
}
expect() { [ "$rc" -eq "$2" ] || fail "$1: exit $rc, not $2: $(cat "$T/$1.err")"; }

# dump
one one -o clock=unit -d
expect one 0
grep '^cpu [0-9]*: ' "$T/one.err" >"$T/one.heads"
[ "$(wc -l <"$T/one.heads")" -eq 2 ] && grep -q ' cycles=[0-9]*$' "$T/one.heads" \
    || fail "dump: the one machine's heads: $(cat "$T/one.heads")"
twice two -o clock=unit -d
expect two 0
for mach in a b; do
    sed -n "s/^$mach: \(cpu [0-9]*: .*\)/\1/p" "$T/two.err" >"$T/two.$mach"
    cmp -s "$T/one.heads" "$T/two.$mach" \
        || fail "dump: machine $mach's heads: $(cat "$T/two.$mach"), not $(cat "$T/one.heads")"
done

echo "world-harts: ok"
