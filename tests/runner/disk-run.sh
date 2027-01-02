#!/bin/sh
# disk-run.sh - A disk whose medium is changed, end to end (uam/media.h, REDESIGN 25.6) on
# rv32-test -o disk=1 and pair-test -o M/disk=1, whose guest checks every sector it reads and
# changes the medium between its requests and under them (tests/firmware/disktest.c).
#
#   disk-run.sh UAM_TEST_RUN DISKTEST.ELF SLOTTEST.ELF
#
# --medium beside the guest's changes: the same digest on both backends, split by snapshots with
# requests in flight and around the changes, recorded and replayed. Changes from outside (the
# monitor's `medium`) recorded and replayed. --plug and --medium in one run. A board of two
# machines, on one thread and on two, split by a world snapshot. A fuzz run from a kept begin
# snapshot taken with a request in flight. The refusals.
set -u
run=$1
elf=$2
slot=$3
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
    "$run" -b rv32-test -o disk=1 "$@" </dev/null >"$tmp/out" 2>"$tmp/err"
    rc=$?
}
digest() { sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$tmp/err"; }
same() {   # WANT WHAT
    if [ "$rc" = 0 ] && [ -n "$1" ] && [ "$(digest)" = "$1" ]; then ok "$2"
    else echo "    exit $rc, digest $(digest), want $1"; fail "$2"; fi
}

r --state-digest "$elf"
g=$(digest)
grep -q "disk: PASS" "$tmp/out" && ok "the guest's checks" || fail "the guest's checks"
r --jit --state-digest "$elf"
same "$g" "the JIT's digest"

set -- --medium disk0.a=blue@3000 --medium disk0.a=@9000 --medium disk0.a=red@20011 \
       --medium main/disk0.a=blue@61003
r "$@" --state-digest "$elf"
d=$(digest)
same "$d" "with changes of --medium"
grep -q "disk: PASS" "$tmp/out" && ok "the guest's checks with them" || fail "the guest's checks with them"
[ "$d" != "$g" ] && ok "another run than without" || fail "another run than without"
r "$@" --jit --state-digest "$elf"
same "$d" "the JIT's digest with them"
for n in 1 2890 2999 3000 3001 8999 9100 20010 30011 60000; do   # (requests in flight, most)
    r "$@" -n $n --save-snapshot "$tmp/s.snap" "$elf"
    r "$@" --jit --load-snapshot "$tmp/s.snap" --state-digest
    same "$d" "split at instruction $n"
done
r --load-snapshot "$tmp/s.snap"
want 2 "altering instrument uam-run,plugs" "a snapshot without the same changes"
r --medium disk0.a=red@5 --load-snapshot "$tmp/s.snap"
want 2 "taken with other --plug or --medium changes" "a snapshot with other changes"
for back in "" --jit; do
    # shellcheck disable=SC2086
    r "$@" $back --record "$tmp/r.log" --state-digest "$elf"
    same "$d" "recorded ${back:-interp}"
    grep -q "recorded 0 entries" "$tmp/err" && ok "the run's own are no entries" \
        || fail "the run's own are no entries"
    r "$@" --replay "$tmp/r.log" --state-digest "$elf"
    same "$d" "replayed"
    r "$@" --jit --replay "$tmp/r.log" --state-digest "$elf"
    same "$d" "replayed --jit"
done

# From outside: input, which the log holds.
cat >"$tmp/mon" <<'END'
@3000 medium
@3000 medium disk0.a blue
@3000 medium disk0.a
@9000 medium main/disk0.a -
@30500 medium disk0.a red
@30600 medium disk0.x red
@30600 medium disk0.a green
@30600 medium disk0.a red more
END
r --monitor-script "$tmp/mon" --record "$tmp/o.log" --state-digest "$elf"
o=$(digest)
want 0 ' disk0.a in=[a-z]* media=red,blue waiting=[0-9]*$' "the drives listed"
want 0 ' tick: 3001$' "a change from outside, at the next tick"
want 0 ' disk0.a in=[a-z]* media=red,blue waiting=[0-9]* asked=blue@3001$' "one not entered yet"
want 0 'medium: disk0.x is no drive of machine main (medium lists them)' "no such drive"
want 0 "medium: green is not one of disk0.a's media (medium disk0.a lists them)" "no such medium"
want 0 'medium \[\[MACHINE/\]DEVICE.DRIVE \[STORE|-\]\]' "the usage"
grep -q "recorded 3 entries" "$tmp/err" && ok "three entries" || fail "three entries"
[ "$o" != "$g" ] && ok "another run than without" || fail "another run than without"
for back in "" --jit; do
    # shellcheck disable=SC2086
    r $back --replay "$tmp/o.log" --state-digest "$elf"
    same "$o" "changes from outside replayed ${back:-interp}"
done
printf '@20000 medium disk0.a -\n' >"$tmp/mon2"
r --replay "$tmp/o.log" --monitor-script "$tmp/mon2" "$elf"
want 133 "diverged: medium by the monitor" "a change in a replay ends it"

"$run" -b rv32-test -o disk=1 -o slot=1 --medium disk0.a=blue@2000 --plug slot0=card2@2000 \
    --plug slot0=@5000 --state-digest "$slot" </dev/null >"$tmp/out" 2>"$tmp/err"
rc=$?
b=$(digest)
same "$b" "--plug and --medium in one run"
"$run" -b rv32-test -o disk=1 -o slot=1 --jit --medium disk0.a=blue@2000 --plug slot0=card2@2000 \
    --plug slot0=@5000 --state-digest "$slot" </dev/null >"$tmp/out" 2>"$tmp/err"
rc=$?
same "$b" "the same on the JIT"

# The board of two without a join between them: two thread groups, so two threads (with the
# joins b's window makes them one, and --threads runs them by turns).
w() {      # ARG...: a run on the board of two
    "$run" -b pair-test -s -o join=none -o a/disk=1 -o b/disk=1 --medium a/disk0.a=a.blue@8000 \
        --medium b/disk0.a=@8001 "$@" </dev/null >"$tmp/out" 2>"$tmp/err"
    rc=$?
}
w --image a="$elf" --image b="$elf" --max-time 600us --state-digest
t=$(digest)
want 124 'state digest' "a world"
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

r --medium disk0.b=red@1 "$elf"
want 2 "medium disk0.b=red@1: machine main has no drive disk0.b (disk0.a)" "no such drive"
r --medium disk0.a=pink@1 "$elf"
want 2 "pink is not one of disk0.a's media (red, blue)" "no such medium"
r --medium disk0.a "$elf"
want 2 "bad --medium 'disk0.a': DRIVE=STORE@TICK, or DRIVE=@TICK to take out what is in" "no tick"
r --medium =red@1 "$elf"
want 2 "a drive's name before '='" "no drive"
r --medium disk0.a=red@x "$elf"
want 2 "'x' is no tick of the machine's clock" "a bad tick"
"$run" -b rv32-test --medium disk0.a=red@1 "$elf" </dev/null >"$tmp/out" 2>"$tmp/err"
rc=$?
want 2 "machine main has no drive disk0.a (it has none)" "a board without drives"
w --medium c/disk0.a=@1 --image a="$elf" --image b="$elf"
want 2 "c" "no such machine"
"$run" -b rv32-test -o disk=2 "$elf" </dev/null >"$tmp/out" 2>"$tmp/err"
rc=$?
want 2 "bad -o disk=2: 1 or 0" "a bad option"
exit $bad
