#!/bin/sh
# world-input.sh TEST_RUNNER ECHO_ELF CONSOLE_ELF - host input on a board of several machines
# (REDESIGN 21.16, W6): pair-test with tests/firmware/echotest.c (a machine asleep until
# console input comes) and consoletest.c (a machine that polls its UART, always running).
#
#   scripted   a scripted console (string:) is deterministic: three runs, interpreter and
#              JIT, the same consoles, closing lines and state digests
#   pipe       both machines asleep, b's console on a pipe: the world waits for host input,
#              b alone gets it and wakes, a hears nothing; b's 'q' ends the run (0)
#   busy       a runs all along, b asleep with its console on a pipe: b wakes and answers
#   eof        the pipe ends with both asleep: nothing can come, the run ends (125, deadlock)
#   one-stdin  two machines' consoles on stdio: refused (2), the process has one stdin
set -eu
TRUN=$1
ECHO=$2
CONS=$3
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "world-input: FAIL: $*" >&2; exit 1; }

# scripted
for j in "" --jit; do
    for i in 1 2 3; do
        rc=0
        timeout 60 "$TRUN" $j -b pair-test --image "a=$ECHO" --image "b=$CONS" \
            --console 'a/string:hello q' --console "b/file:$T/s.b" -d \
            >"$T/s$i.out" 2>"$T/s$i.err" </dev/null || rc=$?
        [ "$rc" -eq 0 ] || fail "scripted$j: exit $rc: $(cat "$T/s$i.err")"
        grep -q '^<h>1' "$T/s$i.out" && grep -q 'echo: 7 bytes' "$T/s$i.out" \
            || fail "scripted$j: a's console: $(cat "$T/s$i.out")"
        cat "$T/s$i.out" "$T/s$i.err" >"$T/s$i.all"
        [ "$i" -eq 1 ] || cmp -s "$T/s1.all" "$T/s$i.all" || fail "scripted$j: run $i differs"
    done
done

# pipe
rc=0
{ sleep 0.3; printf 'hi'; sleep 0.3; printf 'yo'; sleep 0.2; printf 'q'; } |
    timeout 60 "$TRUN" -b pair-test --image "a=$ECHO" --image "b=$ECHO" \
        --console "a/file:$T/p.a" --console b/stdio >"$T/p.b" 2>"$T/p.err" || rc=$?
[ "$rc" -eq 0 ] || fail "pipe: exit $rc: $(cat "$T/p.err")"
printf 'echo: ready\r\n<h>1\r\n<i>2\r\n<y>3\r\n<o>4\r\necho: 5 bytes\r\n' >"$T/p.want"
cmp -s "$T/p.b" "$T/p.want" || fail "pipe: b's console: $(cat "$T/p.b")"
printf 'echo: ready\r\n' >"$T/p.wa"
cmp -s "$T/p.a" "$T/p.wa" || fail "pipe: a's console: $(cat "$T/p.a")"
tail -n 1 "$T/p.err" | grep -q '^uam-run: b: stop requested (status 0)' \
    || fail "pipe: last line: $(cat "$T/p.err")"
grep -q '^uam-run: a: waiting' "$T/p.err" || fail "pipe: a not waiting: $(cat "$T/p.err")"

# busy
for j in "" --jit; do
    rc=0
    { sleep 0.3; printf 'ab'; sleep 0.3; printf 'q'; } |
        timeout 60 "$TRUN" $j -b pair-test --image "a=$CONS" --image "b=$ECHO" \
            --console a/null --console b/stdio >"$T/b.b" 2>"$T/b.err" || rc=$?
    [ "$rc" -eq 0 ] || fail "busy$j: exit $rc: $(cat "$T/b.err")"
    printf 'echo: ready\r\n<a>1\r\n<b>2\r\necho: 3 bytes\r\n' >"$T/b.want"
    cmp -s "$T/b.b" "$T/b.want" || fail "busy$j: b's console: $(cat "$T/b.b")"
    grep -q '^uam-run: a: running' "$T/b.err" || fail "busy$j: a: $(cat "$T/b.err")"
done

# eof
rc=0
printf 'ab' | timeout 60 "$TRUN" -b pair-test --image "a=$ECHO" --image "b=$ECHO" \
    --console a/null --console b/stdio >"$T/e.b" 2>"$T/e.err" || rc=$?
[ "$rc" -eq 125 ] || fail "eof: exit $rc, not 125: $(cat "$T/e.err")"
grep -q '<b>2' "$T/e.b" || fail "eof: b's console: $(cat "$T/e.b")"
grep -q 'deadlock' "$T/e.err" || fail "eof: $(cat "$T/e.err")"

# one-stdin
rc=0
timeout 60 "$TRUN" -b pair-test --image "a=$ECHO" --image "b=$ECHO" \
    --console a/stdio --console b/stdio-raw </dev/null >"$T/o.out" 2>"$T/o.err" || rc=$?
[ "$rc" -eq 2 ] || fail "one-stdin: exit $rc, not 2: $(cat "$T/o.err")"
grep -q 'one stdin' "$T/o.err" || fail "one-stdin: $(cat "$T/o.err")"

echo "world-input: PASS"
