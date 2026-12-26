#!/bin/sh
# map-names-check.sh RUNNER IMAGE - uam-run --map on pic-ref's enhanced model names every
# region as the board gave it: the common-RAM mirrors, whose names the board builds in a
# buffer of its own that is gone once the mapping returns, read common1, common2, ... in
# address order (one bank after another), each onto ram.
set -eu
RUN=$1
IMG=$2
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "map-names-check: FAIL: $*" >&2; exit 1; }
st=0
"$RUN" -b pic-ref -o model=enhanced --map -n 1 "$IMG" </dev/null >"$T/out" 2>"$T/map" || st=$?
[ "$st" = 124 ] || fail "exit $st, not 124 (the time limit)"
grep -a ' alias ' "$T/map" >"$T/alias" || fail "no alias in the map: $(cat "$T/map")"
n=0
while read -r range kind prio p name arrow target; do
    n=$((n + 1))
    [ "$name" = "common$n" ] || fail "alias $n at $range is named '$name', not common$n"
    [ "$target" = "ram+0x70" ] || fail "alias $name points at '$target', not ram+0x70"
done <"$T/alias"
[ "$n" -gt 1 ] || fail "$n common-RAM mirrors, expected several"
for r in flash ram uart0 test; do
    grep -aq " $r\$\| $r " "$T/map" || fail "region $r missing from the map: $(cat "$T/map")"
done
echo "map-names-check: $n mirrors named common1..common$n"
