#!/bin/sh
# spi-run.sh - An SPI bus with a slot at one of its positions, end to end (uam/spi.h, REDESIGN
# 25.5) on rv32-test -o spi=1 and pair-test -o M/spi=1, whose guest checks every frame and
# changes the slot in the middle of some, the select up (tests/firmware/spitest.c).
#
#   spi-run.sh UAM_TEST_RUN SPITEST.ELF
#
# --trace spi: a line for each select and each word with the positions it reached: the slot's
# exactly while its select is up and something is in it; the same lines on either backend, none
# without it, the state the same. With --plug beside the guest's changes: the same digest on both
# backends, split by snapshots inside frames, recorded and replayed. Changes from outside (the
# monitor's `slot`) recorded and replayed. A board of two machines, on one thread and on two,
# split by a world snapshot. A fuzz run from a kept begin snapshot taken inside a frame. The
# refusals.
set -u
run=$1
elf=$2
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
    "$run" -b rv32-test -o spi=1 "$@" </dev/null >"$tmp/out" 2>"$tmp/err"
    rc=$?
}
digest() { sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$tmp/err"; }
same() {   # WANT WHAT
    if [ "$rc" = 0 ] && [ -n "$1" ] && [ "$(digest)" = "$1" ]; then ok "$2"
    else echo "    exit $rc, digest $(digest), want $1"; fail "$2"; fi
}

r --state-digest "$elf"
g=$(digest)
grep -q "spi: PASS" "$tmp/out" && ok "the guest's checks" || fail "the guest's checks"
grep -q "^spi: " "$tmp/err" && fail "quiet without --trace spi" || ok "quiet without --trace spi"
r --trace spi,slot --state-digest "$elf"
same "$g" "the state with --trace spi"
want 0 '^spi: spi0: select1 up: t1 at tick [0-9]* icount=' "a select, who was told"
want 0 '^spi: spi0: select1 up: nobody at ' "the select of an empty slot"
want 0 '^spi: spi0: 0x90[0-9a-f]* out, 0xffff in, 16 bits, mode 0: t0 t2 at ' "a word to two"
want 0 '^spi: spi0: 0x[0-9a-f]* out, 0xffffffff in, 32 bits, mode 0: nobody at ' "a word to nobody"
want 0 '^spi: spi0: 0x0 out, 0xfff in, 12 bits, mode 3: t0 t2 at ' "a word of 12 bits"
grep '^spi\|^slot' "$tmp/err" >"$tmp/trace"
# position 1 is reached exactly while its select is up and the slot holds something; a change under
# the select happens both ways
if awk 'BEGIN { full = 1 }
        /^slot: spislot/ { full = / in at /; if (up) { if (full) came++; else went++ } next }
        / select1 / { up = / up: / }
        / out, / { if (/ t1 / != (up && full)) bad = 1; if (up) n++ }
        END { exit bad || n < 100 || came < 3 || went < 3 }' "$tmp/trace"; then
    ok "the slot is reached while selected and full"
else fail "the slot is reached while selected and full"; fi
r --jit --trace spi,slot --state-digest "$elf"
same "$g" "the JIT's digest"
grep '^spi\|^slot' "$tmp/err" | sed 's/ (hart0.*//' >"$tmp/jit"
sed 's/ (hart0.*//' "$tmp/trace" | cmp -s - "$tmp/jit" && ok "the JIT's lines" || fail "the JIT's lines"

set -- --plug spislot=@6600 --plug spislot=smem2@9100 --plug spislot=smem1@9101 --plug spislot=@61003
r "$@" --state-digest "$elf"
d=$(digest)
same "$d" "with changes of --plug"
r "$@" --jit --state-digest "$elf"
same "$d" "the JIT's digest with them"
for n in 6350 6470 6599 6600 6601 9100 30011 60000; do   # (inside frames, most of them)
    r "$@" -n $n --save-snapshot "$tmp/s.snap" "$elf"
    r "$@" --jit --load-snapshot "$tmp/s.snap" --state-digest
    same "$d" "split at instruction $n"
done
for back in "" --jit; do
    # shellcheck disable=SC2086
    r "$@" $back --record "$tmp/r.log" --state-digest "$elf"
    same "$d" "recorded ${back:-interp}"
    r "$@" --replay "$tmp/r.log" --state-digest "$elf"
    same "$d" "replayed"
    r "$@" --jit --replay "$tmp/r.log" --state-digest "$elf"
    same "$d" "replayed --jit"
done

# From outside, inside frames: input, which the log holds.
printf '@6540 slot spislot smem2\n@7300 slot spislot -\n@30500 slot spislot smem1\n' >"$tmp/mon"
r --monitor-script "$tmp/mon" --record "$tmp/o.log" --trace slot --state-digest "$elf"
o=$(digest)
want 0 '^slot: spislot: smem1 out, smem2 in at tick 6541 ' "a change from outside"
grep -q "recorded 3 entries" "$tmp/err" && ok "three entries" || fail "three entries"
[ "$o" != "$g" ] && ok "another run than without" || fail "another run than without"
for back in "" --jit; do
    # shellcheck disable=SC2086
    r $back --replay "$tmp/o.log" --state-digest "$elf"
    same "$o" "changes from outside replayed ${back:-interp}"
done

# The board of two without a join between them: two thread groups, so two threads (with the
# joins b's window makes them one, and --threads runs them by turns).
w() {      # ARG...: a run on the board of two
    "$run" -b pair-test -s -o join=none -o a/spi=1 -o b/spi=1 --plug a/spislot=@8000 --plug b/spislot=smem2@8001 \
        "$@" </dev/null >"$tmp/out" 2>"$tmp/err"
    rc=$?
}
w --image a="$elf" --image b="$elf" --max-time 600us --trace spi,machine=a --trace spi,machine=b \
    --state-digest
t=$(digest)
want 124 '^a: spi: spi0: select1 up: t1 at ' "a world: a's bus"
want 124 '^b: spi: spi0: select1 up: t1 at ' "a world: b's bus"
for how in "--jit" "--threads=2" "--threads=2 --jit"; do
    # shellcheck disable=SC2086
    w $how --image a="$elf" --image b="$elf" --max-time 600us --state-digest
    [ "$(digest)" = "$t" ] && [ -n "$t" ] && ok "a world, $how" || fail "a world, $how"
    case $how in *threads*) want 124 "^stats: threads: workers=2 " "a world, $how: two threads" ;; esac
    # shellcheck disable=SC2086
    w $how --image a="$elf" --image b="$elf" --max-time 90us --save-snapshot "$tmp/w.snap"
    # shellcheck disable=SC2086
    w $how --image a="$elf" --image b="$elf" --load-snapshot "$tmp/w.snap" --max-time 510us --state-digest
    [ "$(digest)" = "$t" ] && [ -n "$t" ] && ok "a world split, $how" || fail "a world split, $how"
done

begin=0x$("${READELF:-readelf}" -sW "$elf" | awk '$NF == "midway" { print $2; exit }')
mkdir "$tmp/in"
printf 'x' >"$tmp/in/1"
printf 'y' >"$tmp/in/2"
for pass in saved kept; do
    r "$@" --fuzz-begin "$begin" --fuzz-input mem:0x80f00000,max=4 --fuzz-replay "$tmp/in" \
        --fuzz-snapshot "$tmp/f.snap" "$elf"
    grep '^replay: ' "$tmp/out" | sed 's/^replay: [^:]*: //' >"$tmp/$pass"
done
if [ "$(sort -u "$tmp/saved" | wc -l)" = 1 ] && [ "$(grep -c '^ok' "$tmp/saved")" = 2 ] \
        && cmp -s "$tmp/saved" "$tmp/kept"; then ok "a fuzz run from a kept begin snapshot"
else cat "$tmp/saved" "$tmp/kept"; fail "a fuzz run from a kept begin snapshot"; fi

r --trace nix "$elf"
want 2 "slot, i2c, spi, all)" "the trace kinds listed"
"$run" -b rv32-test -o spi=2 "$elf" </dev/null >"$tmp/out" 2>"$tmp/err"
rc=$?
want 2 "bad -o spi=2: 1 or 0" "a bad option"
exit $bad
