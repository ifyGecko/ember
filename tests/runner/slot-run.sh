#!/bin/sh
# slot-run.sh - uam-run --plug and --trace slot end to end (src/runner/plug.h, uam/slot.h,
# REDESIGN 25.3) on rv32-test -o slot=1 and pair-test -o M/slot=1, whose guest uses whatever is
# in the slot and changes it itself (tests/firmware/slottest.c).
#
#   slot-run.sh UAM_TEST_RUN SLOTTEST.ELF CONSOLETEST.ELF
#
# Changes at ticks 0, 1, one tick apart and later, given out of order: made at their ticks,
# traced, with the same digest on the interpreter and the JIT. A snapshot before, between and
# after them resumed with the same options ends alike; with others or none it is refused; one
# taken without --plug takes them, the ticks it is past left out. A run with --plug recorded
# (no entry is needed: the changes are the run's) and replayed on each backend, refused without
# the options; one whose guest alone changes the slot likewise. A board of two machines, on one
# thread and on two, split by a world snapshot. A fuzz run from a kept begin snapshot
# (--fuzz-snapshot). Without --trace slot nothing is printed. The refusals.
set -u
run=$1
elf=$2
cons=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
bad=0
ok() { echo "ok: $1"; }
fail() { echo "FAIL: $1"; sed 's/^/    /' "$tmp/err" | head -8; bad=1; }
want() {   # RC PATTERN WHAT: the last run's exit status and a line of its stderr
    if [ "$rc" = "$1" ] && grep -q -e "$2" "$tmp/err"; then ok "$3"
    else echo "    exit $rc (want $1: $2)"; fail "$3"; fi
}
r() {      # ARG...: a run on rv32-test
    "$run" -b rv32-test -o slot=1 "$@" </dev/null >"$tmp/out" 2>"$tmp/err"
    rc=$?
}
digest() { sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$tmp/err"; }
same() {   # WANT WHAT
    if [ "$rc" = 0 ] && [ -n "$1" ] && [ "$(digest)" = "$1" ]; then ok "$2"
    else echo "    exit $rc, digest $(digest), want $1"; fail "$2"; fi
}

set -- --plug slot0=card@30000 --plug slot0=@2000 --plug main/slot0=card2@2001 \
       --plug slot0=@0 --plug slot0=card2@1
r "$@" --trace slot --state-digest "$elf"
want 0 '^slot: slot0: card out, card2 in at tick 1 ' "the first tick's change"
want 0 '^slot: slot0: card2 out at tick 2000 ' "one taken out"
want 0 '^slot: slot0: card2 in at tick 2001 ' "one put in a tick later"
grep -q "slot: PASS" "$tmp/out" && ok "the guest's checks" || fail "the guest's checks"
d=$(digest)
r "$@" --jit --state-digest "$elf"
same "$d" "the JIT's digest"
grep -q "^slot: " "$tmp/err" && fail "quiet without --trace slot" || ok "quiet without --trace slot"

for n in 1 1732 1733 1734 40000; do
    r "$@" -n $n --save-snapshot "$tmp/s.snap" "$elf"
    r "$@" --jit --load-snapshot "$tmp/s.snap" --state-digest
    same "$d" "split at instruction $n"
done
r --plug slot0=@99 --load-snapshot "$tmp/s.snap"
want 2 "taken with other --plug or --medium changes" "a snapshot with other changes"
r --load-snapshot "$tmp/s.snap"
want 2 'altering instrument uam-run,plugs' "a snapshot with none"
r -n 5000 --save-snapshot "$tmp/p.snap" "$elf"
r --plug slot0=@4000 --plug slot0=@9000 --trace slot --load-snapshot "$tmp/p.snap"
want 0 'slot0=@4000: the snapshot is past it' "a tick the snapshot is past"
want 0 '^slot: slot0: card.* out at tick 9000 ' "one to come"

for back in "" --jit; do
    # shellcheck disable=SC2086
    r "$@" $back --record "$tmp/r.log" --state-digest "$elf"
    same "$d" "recorded ${back:-interp}"
    grep -q "recorded 0 entries" "$tmp/err" && ok "with no entry" || fail "with no entry"
    r "$@" --replay "$tmp/r.log" --state-digest "$elf"
    same "$d" "replayed"
    r "$@" --jit --replay "$tmp/r.log" --state-digest "$elf"
    same "$d" "replayed --jit"
done
r --replay "$tmp/r.log" "$elf"
want 2 "altering instruments differ" "a replay without the options"
r --record "$tmp/g.log" --state-digest "$elf"
g=$(digest)
r --jit --replay "$tmp/g.log" --state-digest "$elf"
same "$g" "the guest's changes alone, recorded and replayed"

# The board of two without a join between them: two thread groups, so two threads (with the
# joins b's window makes them one, and --threads runs them by turns).
w() {      # ARG...: a run on the board of two
    "$run" -b pair-test -s -o join=none -o a/slot=1 -o b/slot=1 --plug a/slot0=@1500 --plug a/slot0=card2@7000 \
        --plug b/slot0=card2@1501 --plug b/slot0=@30000 "$@" </dev/null >"$tmp/out" 2>"$tmp/err"
    rc=$?
}
w --image a="$elf" --image b="$cons" --max-time 600us --trace slot,machine=a --trace slot,machine=b \
    --state-digest
t=$(digest)
want 124 '^a: slot: slot0: card2 in at tick 7000 ' "a world: a's change"
want 124 '^b: slot: slot0: card2 out at tick 30000 ' "a world: b's change"
for how in "--jit" "--threads=2" "--threads=2 --jit"; do
    # shellcheck disable=SC2086
    w $how --image a="$elf" --image b="$cons" --max-time 600us --state-digest
    [ "$(digest)" = "$t" ] && [ -n "$t" ] && ok "a world, $how" || fail "a world, $how"
    case $how in *threads*) want 124 "^stats: threads: workers=2 " "a world, $how: two threads" ;; esac
    # shellcheck disable=SC2086
    w $how --image a="$elf" --image b="$cons" --max-time 45us --save-snapshot "$tmp/w.snap"
    # shellcheck disable=SC2086
    w $how --image a="$elf" --image b="$cons" --load-snapshot "$tmp/w.snap" --max-time 555us --state-digest
    [ "$(digest)" = "$t" ] && [ -n "$t" ] && ok "a world split, $how" || fail "a world split, $how"
done
w --plug slot0=@5 --image a="$elf" --image b="$cons"
want 2 "has several machines: name one" "a world's slot without its machine"

begin=0x$("${READELF:-readelf}" -sW "$elf" | awk '$NF == "work" { print $2; exit }')
mkdir "$tmp/in"
printf 'x' >"$tmp/in/1"
printf 'y' >"$tmp/in/2"
for pass in saved kept; do
    r "$@" --fuzz-begin "$begin" --fuzz-crash-exc fetch,align \
        --fuzz-input mem:0x80f00000,max=4 --fuzz-replay "$tmp/in" \
        --fuzz-snapshot "$tmp/f.snap" "$elf"
    grep '^replay: ' "$tmp/out" | sed 's/^replay: [^:]*: //' >"$tmp/$pass"
done
if [ "$(sort -u "$tmp/saved" | wc -l)" = 1 ] && [ "$(grep -c '^ok' "$tmp/saved")" = 2 ] \
        && cmp -s "$tmp/saved" "$tmp/kept"; then ok "a fuzz run from a kept begin snapshot"
else cat "$tmp/saved" "$tmp/kept"; fail "a fuzz run from a kept begin snapshot"; fi

r --plug slot0=nix@1 "$elf";    want 2 "nix is not one of slot0's occupants (card, card2)" "no such occupant"
r --plug nix=@1 "$elf";         want 2 "nix names nothing in machine main" "no such slot"
r --plug plic=@1 "$elf";        want 2 "plic is not a slot" "a device that is no slot"
r --plug slot0=card "$elf";     want 2 "SLOT=OCCUPANT@TICK" "no tick"
r --plug slot0=card@1x "$elf";  want 2 "is no tick" "a bad tick"
r --plug b/slot0=@1 "$elf";     want 2 "has no machine 'b'" "no such machine"
exit $bad
