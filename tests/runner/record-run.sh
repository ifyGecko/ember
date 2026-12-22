#!/bin/sh
# record-run.sh - uam-run --record and --replay end to end (uam/record.h, REDESIGN 23.8, stage
# B1) on rv32-test with echotest.elf, which sleeps until console input wakes it, echoes each
# byte with its count and ends (status 0) on 'q'.
#
#   record-run.sh UAM_TEST_RUN ECHOTEST.ELF
#
# A run fed from a pipe is recorded; replayed with nothing on stdin, then with other bytes on
# it (not read), it prints the same, exits the same and ends with the same state digest, and
# says the digests agree. A scripted console is named, not recorded: a replay with another
# script is refused. Refused too: a truncated log, another image (another start), a board of
# several machines, a machine of several harts, --record --threads, --record with --replay.
set -u
run=$1
elf=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
bad=0

ok() { echo "ok: $1"; }
fail() { echo "FAIL: $1"; bad=1; }

# want RC PATTERN WHAT: the last run's exit status and a line of its stderr
want() {
    if [ "$rc" = "$1" ] && grep -q -- "$2" "$tmp/err"; then
        ok "$3"
    else
        fail "$3: exit $rc (want $1), stderr:"
        sed 's/^/    /' "$tmp/err" | head -5
    fi
}

printf 'abcq' | "$run" -b rv32-test --record "$tmp/rec.log" --state-digest "$elf" \
    >"$tmp/out0" 2>"$tmp/err"
rc=$?
want 0 "recorded 1 entries to" "a recording from a pipe"
d0=$(sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$tmp/err")
for input in none other; do
    if [ $input = none ]; then
        "$run" -b rv32-test --replay "$tmp/rec.log" --state-digest "$elf" </dev/null \
            >"$tmp/out1" 2>"$tmp/err"
    else
        printf 'zzzzx' | "$run" -b rv32-test --replay "$tmp/rec.log" --state-digest "$elf" \
            >"$tmp/out1" 2>"$tmp/err"
    fi
    rc=$?
    want 0 "every machine's state digest agrees" "replay, $input on stdin: agrees"
    d1=$(sed -n 's/^uam-run: state digest \([0-9a-f]*\)$/\1/p' "$tmp/err")
    if [ -n "$d0" ] && [ "$d0" = "$d1" ] && cmp -s "$tmp/out0" "$tmp/out1"; then
        ok "replay, $input on stdin: the same output and state digest ($d1)"
    else
        fail "replay, $input on stdin: digest $d1 (recorded $d0) or output differs"
        diff "$tmp/out0" "$tmp/out1" | head -5
    fi
done

"$run" -b rv32-test --console string:abq --record "$tmp/s.log" "$elf" >/dev/null 2>"$tmp/err"
rc=$?
want 0 "recorded 0 entries to" "a scripted console: nothing recorded"
"$run" -b rv32-test --console string:abq --replay "$tmp/s.log" "$elf" >/dev/null 2>"$tmp/err"
rc=$?
want 0 "agrees" "the same script: replayed"
"$run" -b rv32-test --console string:abx --replay "$tmp/s.log" "$elf" >/dev/null 2>"$tmp/err"
rc=$?
want 2 "scripted stream /console differs from the log's (string:abq)" "another script refused"

head -c 200 "$tmp/rec.log" >"$tmp/short.log"
"$run" -b rv32-test --replay "$tmp/short.log" "$elf" </dev/null >/dev/null 2>"$tmp/err"
rc=$?
want 2 "truncated" "a truncated log refused"
"$run" -b rv32-test --replay "$tmp/rec.log" --entry 0x80000004 "$elf" </dev/null >/dev/null \
    2>"$tmp/err"
rc=$?
want 2 "differs from the log's start" "another start refused"
"$run" -b pair-test --image "a=$elf" --image "b=$elf" --record "$tmp/x.log" </dev/null \
    >/dev/null 2>"$tmp/err"
rc=$?
want 2 "several machines comes with stage B2" "a board of several machines refused"
"$run" -b rv32-test -o cpus=2 --record "$tmp/x.log" "$elf" </dev/null >/dev/null 2>"$tmp/err"
rc=$?
want 2 "several harts comes with stage B2" "a machine of several harts refused"
"$run" -b rv32-test --threads --record "$tmp/x.log" "$elf" </dev/null >/dev/null 2>"$tmp/err"
rc=$?
want 2 "decision 9" "--record --threads refused"
"$run" -b rv32-test --record "$tmp/x.log" --replay "$tmp/rec.log" "$elf" </dev/null \
    >/dev/null 2>"$tmp/err"
rc=$?
want 2 "does not combine with --replay" "--record with --replay refused"
exit $bad
