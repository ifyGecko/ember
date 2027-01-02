#!/bin/sh
# i2c-run.sh - An I2C bus with a slot at one of its positions, end to end (uam/i2c.h, REDESIGN
# 25.4) on rv32-test -o i2c=1 and pair-test -o M/i2c=1, whose guest checks every transaction and
# changes the slot in the middle of some (tests/firmware/i2ctest.c).
#
#   i2c-run.sh UAM_TEST_RUN I2CTEST.ELF
#
# --trace i2c: a line for each call with the positions that answered, a target taken out in the middle
# answering no more; the same lines on either backend, none without it, the state the same. With
# --plug beside the guest's changes: the same digest on both backends, split by snapshots inside
# transactions, recorded and replayed. Changes from outside (the monitor's `slot`) recorded and
# replayed. A board of two machines, on one thread and on two, split by a world snapshot. A fuzz
# run from a kept begin snapshot taken inside a transaction. The refusals.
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
    "$run" -b rv32-test -o i2c=1 "$@" </dev/null >"$tmp/out" 2>"$tmp/err"
    rc=$?
}
digest() { sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$tmp/err"; }
same() {   # WANT WHAT
    if [ "$rc" = 0 ] && [ -n "$1" ] && [ "$(digest)" = "$1" ]; then ok "$2"
    else echo "    exit $rc, digest $(digest), want $1"; fail "$2"; fi
}

r --state-digest "$elf"
g=$(digest)
grep -q "i2c: PASS" "$tmp/out" && ok "the guest's checks" || fail "the guest's checks"
grep -q "^i2c: " "$tmp/err" && fail "quiet without --trace i2c" || ok "quiet without --trace i2c"
r --trace i2c,slot --state-digest "$elf"
same "$g" "the state with --trace i2c"
want 0 '^i2c: i2c0: start 0x51 write: ack t1 at tick [0-9]* icount=' "a start, who answered"
want 0 '^i2c: i2c0: start 0x50 read: ack t0 t2 at ' "two at one address"
want 0 '^i2c: i2c0: read 0x[0-9a-f]*, last: t0 t2 at ' "a byte of both"
want 0 '^i2c: i2c0: start 0x23 write: nack nobody at ' "an address nobody has"
want 0 '^i2c: i2c0: stop: t1 at ' "a stop"
grep '^i2c\|^slot' "$tmp/err" >"$tmp/trace"
# after a slot's change, up to the next start: position 1 is not among those that answer
if awk '/^slot: i2cslot/ { cut = 1; n++; next } / start 0x/ { cut = 0; next }
        cut { m++; if (/ t1 /) bad = 1 } END { exit bad || n < 20 || m < 5 }' "$tmp/trace"; then
    ok "a target taken out answers no more in that transaction"
else fail "a target taken out answers no more in that transaction"; fi
r --jit --trace i2c,slot --state-digest "$elf"
same "$g" "the JIT's digest"
grep '^i2c\|^slot' "$tmp/err" | sed 's/ (hart0.*//' >"$tmp/jit"
sed 's/ (hart0.*//' "$tmp/trace" | cmp -s - "$tmp/jit" && ok "the JIT's lines" || fail "the JIT's lines"

set -- --plug i2cslot=@5700 --plug i2cslot=mem2@8200 --plug i2cslot=mem1@8201 --plug i2cslot=@61003
r "$@" --state-digest "$elf"
d=$(digest)
same "$d" "with changes of --plug"
r "$@" --jit --state-digest "$elf"
same "$d" "the JIT's digest with them"
for n in 5330 5380 5699 5700 5701 8100 30011 60000; do   # (inside transactions, most of them)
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

# From outside, inside transactions: input, which the log holds.
printf '@5340 slot i2cslot mem2\n@8300 slot i2cslot -\n@30500 slot i2cslot mem1\n' >"$tmp/mon"
r --monitor-script "$tmp/mon" --record "$tmp/o.log" --trace slot --state-digest "$elf"
o=$(digest)
want 0 '^slot: i2cslot: mem1 out, mem2 in at tick 5341 ' "a change from outside"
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
    "$run" -b pair-test -s -o join=none -o a/i2c=1 -o b/i2c=1 --plug a/i2cslot=@9000 --plug b/i2cslot=mem2@9001 \
        "$@" </dev/null >"$tmp/out" 2>"$tmp/err"
    rc=$?
}
w --image a="$elf" --image b="$elf" --max-time 600us --trace i2c,machine=a --trace i2c,machine=b \
    --state-digest
t=$(digest)
want 124 '^a: i2c: i2c0: start 0x51 write: ack t1 at ' "a world: a's bus"
want 124 '^b: i2c: i2c0: start 0x51 write: ack t1 at ' "a world: b's bus"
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
"$run" -b rv32-test -o i2c=2 "$elf" </dev/null >"$tmp/out" 2>"$tmp/err"
rc=$?
want 2 "bad -o i2c=2: 1 or 0" "a bad option"
exit $bad
