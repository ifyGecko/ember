#!/bin/sh
# input-run.sh - uam-run --input FILE end to end (REDESIGN 23.9, stage B5), on rv32-test with
# -o kbd=1 (an 8042 at 0x10030000) and tests/firmware/kbdtest.c, which prints every byte the
# controller gives it: the guest reads the script's keys and pointer events, waited for by
# time and by the console's prompts, the same on the interpreter and the JIT; a recording
# names the script and has no entries, its replay agrees, a replay with another script is
# refused; a run cut by a snapshot mid-script and run on from it ends in the uncut run's
# state; fuzz replays from a boot snapshot taken mid-script; the refusals (a board offering no input stream, a script line no step reads, a
# missing file); --help names the option.
#
#   input-run.sh UAM_TEST_RUN KBDTEST_ELF
set -u
run=$1
elf=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
bad=0
fail() { echo "FAIL: $*"; bad=1; }
ok() { echo "ok: $*"; }

cat >"$tmp/keys.txt" <<'EOF'
# a key, a word with a capital, enter at the prompt, the mouse, escape
expect kbd: ready
wait 1ms
press a
type Hi
wait 100
press enter
expect prompt>\x20
button 0 down
move 10 -3
button 0 up
press escape
EOF
want='kbd: ready
a:fa
k:1e
k:9e
k:2a
k:23
k:a3
k:aa
k:17
k:97
k:1c
kbd: prompt> k:9c
a:09
a:00
a:00
a:09
a:0a
a:00
a:09
a:00
a:03
a:08
a:00
a:00
k:01
kbd: 24 bytes'

# go NAME ARGS...: the guest with --state-digest; $tmp/NAME.out its console (CR taken off),
# $tmp/NAME.err its stderr, $tmp/NAME.rc its exit status.
go() {
    name=$1
    shift
    "$run" -b rv32-test -o kbd=1 --console stdout -n 50000000 --state-digest "$@" \
        </dev/null >"$tmp/$name.raw" 2>"$tmp/$name.err"
    echo $? >"$tmp/$name.rc"
    tr -d '\r' <"$tmp/$name.raw" >"$tmp/$name.out"
}
state() { sed -n 's/^uam-run: state digest //p' "$tmp/$1.err"; }

go interp --input "$tmp/keys.txt" "$elf"
go jit --jit --input "$tmp/keys.txt" "$elf"
for n in interp jit; do
    if [ "$(cat "$tmp/$n.rc")" = 0 ] && [ "$(cat "$tmp/$n.out")" = "$want" ]; then
        ok "$n: the guest read the script's keys and mouse reports"
    else
        fail "$n: exit $(cat "$tmp/$n.rc"), console:"
        cat "$tmp/$n.out"
    fi
done
s=$(state interp)
[ -n "$s" ] && [ "$(state jit)" = "$s" ] && ok "interpreter and JIT: one state ($s)" \
    || fail "states: interpreter $s, JIT $(state jit)"

# A recording names the script (a scripted stream: no entries); its replay agrees; another
# script is refused.
go rec --input "$tmp/keys.txt" --record "$tmp/r.log" "$elf"
if grep -q "recorded 0 entries" "$tmp/rec.err" && [ "$(state rec)" = "$s" ] \
    && grep -q "keys.txt" "$tmp/r.log"; then
    ok "recorded: no entries, the log names the script"
else
    fail "recording: $(cat "$tmp/rec.err")"
fi
go rep --input "$tmp/keys.txt" --replay "$tmp/r.log" "$elf"
if [ "$(cat "$tmp/rep.rc")" = 0 ] && grep -q "every machine's state digest agrees" "$tmp/rep.err" \
    && [ "$(cat "$tmp/rep.out")" = "$want" ]; then
    ok "replayed: agrees"
else
    fail "replay: exit $(cat "$tmp/rep.rc"): $(cat "$tmp/rep.err")"
fi
printf 'expect kbd: ready\npress escape\n' >"$tmp/other.txt"
go other --input "$tmp/other.txt" --replay "$tmp/r.log" "$elf"
if [ "$(cat "$tmp/other.rc")" = 2 ] && grep -q "the scripted stream /input differs from the log's" \
    "$tmp/other.err"; then
    ok "another script: refused by the replay"
else
    fail "another script: exit $(cat "$tmp/other.rc"): $(cat "$tmp/other.err")"
fi

# Cut by a snapshot mid-script (waiting for its time, for its second prompt), run on from it.
for n in 2000 60000 100300; do
    "$run" -b rv32-test -o kbd=1 --console null -n $n --input "$tmp/keys.txt" \
        --save-snapshot "$tmp/c$n.snap" "$elf" </dev/null >/dev/null 2>"$tmp/c$n.err"
    go "cut$n" --input "$tmp/keys.txt" --load-snapshot "$tmp/c$n.snap"
    if [ "$(state "cut$n")" = "$s" ]; then
        ok "cut at $n instructions: the uncut run's state"
    else
        fail "cut at $n: $(state "cut$n"), want $s: $(cat "$tmp/cut$n.err")"
    fi
done

# Fuzzing: the boot snapshot (at the first console write, the script waiting for its first
# prompt) keeps the script's place, so every input's run gets the script's events from there,
# the same each time; without the script the guest waits for keys until the budget ends.
mkdir "$tmp/inputs"
printf 'abcd' >"$tmp/inputs/a"
printf 'xyz' >"$tmp/inputs/b"
printf 'q' >"$tmp/inputs/c"
fz="-b rv32-test -o kbd=1 --console null --fuzz-begin 0x$(nm "$elf" | sed -n 's/ t puts_$//p')
    --fuzz-input mem:0x80100000,max=16 --fuzz-iter-insns 2000000 --fuzz-replay $tmp/inputs"
# shellcheck disable=SC2086
"$run" $fz --input "$tmp/keys.txt" "$elf" </dev/null >"$tmp/fz.err" 2>&1
# shellcheck disable=SC2086
"$run" $fz "$elf" </dev/null >"$tmp/fz0.err" 2>&1
if grep -q "3 inputs: 3 ok" "$tmp/fz.err" \
    && [ "$(sed -n 's/^replay: .*: ok \(insns=[0-9]*\) .*/\1/p' "$tmp/fz.err" | sort -u | wc -l)" = 1 ] \
    && grep -q "3 inputs: 0 ok.* 3 timeout" "$tmp/fz0.err"; then
    ok "fuzzing: each input's run takes the script from the snapshot's place, the same"
else
    fail "fuzzing: $(cat "$tmp/fz.err") / without the script: $(cat "$tmp/fz0.err")"
fi

# Refusals.
"$run" -b rv32-test --console null -n 1000 --input "$tmp/keys.txt" "$elf" </dev/null \
    >/dev/null 2>"$tmp/noinput.err"
echo $? >"$tmp/noinput.rc"
grep -q "board 'rv32-test' offers no input stream (no device of it takes /input)" "$tmp/noinput.err" \
    && [ "$(cat "$tmp/noinput.rc")" = 2 ] && ok "refused: a board with no input stream (no -o kbd=1)" \
    || fail "no input stream: $(cat "$tmp/noinput.err")"
printf 'press a\npush b\n' >"$tmp/bad.txt"
go badline --input "$tmp/bad.txt" "$elf"
grep -q "bad.txt:2: expected expect, wait, at, down" "$tmp/badline.err" \
    && [ "$(cat "$tmp/badline.rc")" = 2 ] && ok "refused: a line no step reads" \
    || fail "bad line: $(cat "$tmp/badline.err")"
go missing --input "$tmp/none.txt" "$elf"
grep -q "none.txt: cannot be read" "$tmp/missing.err" && [ "$(cat "$tmp/missing.rc")" = 2 ] \
    && ok "refused: a missing file" || fail "missing: $(cat "$tmp/missing.err")"
"$run" --help 2>&1 | grep -q -- "--input FILE" && ok "--help names --input" \
    || fail "--help does not name --input"
exit $bad
