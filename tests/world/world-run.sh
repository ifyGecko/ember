#!/bin/sh
# world-run.sh TEST_RUNNER A_ELF B_ELF MIPS_ELF|- - uam-run on a board of several machines
# (REDESIGN 21.6): the test boards pair-test and rv32-mips-pair-test
# (tests/boards/test_boards.c) with their firmware (tests/firmware/pairtest.c, pair.h, built
# as pairtest-a.elf and pairtest-b.elf; tests/firmware-mips/pairtest.c).
#
#   run        the exchange (messages both ways, cross-wire interrupts, the window read
#              and written, both consoles) ends at a's stop: exit 0, a's closing line last
#   variant    the same with an RV32 and a big-endian MIPS32 at another clock rate (not
#              without MIPS_ELF: -)
#   names      options naming a machine (machine=, MACHINE/NAME) act in it alone
#   refusals   an option that acts in a machine without naming one, a machine not there,
#              the options a world does not take: exit 2, the machines listed
#   one        on a board of one, machine= must name its machine; MACHINE/SPEC refused
#   monitor    --monitor stdio taken when no machine's console is on stdio (the plain
#              console, which a world does not use, is no reason), refused when one is
#   help       --help names --gdb MACHINE/PORT and the fuzz run's machine under test, and
#              no longer says a world refuses --gdb, --monitor and the fuzz options
#   stops      the first machine that stops ends the run, its exit status, its closing line
#              last: a breakpoint (127), a guard (129) and a rule (127) in the second machine
#   snapshot   a world snapshot saved at --max-time (124) and loaded goes on as the run did:
#              the same consoles and state digests
#   repeat     three runs, interpreter and JIT: the same lines, consoles and digests
set -eu
TRUN=$1
A=$2
B=$3
MIPS=$4
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "world-run: FAIL: $*" >&2; exit 1; }

# pair NAME [ARG...]: pair-test, consoles to $T/NAME.a and $T/NAME.b, stderr to
# $T/NAME.err; the exit status in $rc
pair() {
    n=$1
    shift
    rc=0
    timeout 60 "$TRUN" -b pair-test --image "a=$A" --image "b=$B" \
        --console "a/file:$T/$n.a" --console "b/file:$T/$n.b" "$@" >"$T/$n.out" 2>"$T/$n.err" \
        </dev/null || rc=$?
}
# expect NAME RC: the exit status
expect() { [ "$rc" -eq "$2" ] || fail "$1: exit $rc, not $2: $(cat "$T/$1.err")"; }
# has NAME PATTERN: a line of stderr (grep -E)
has() { grep -Eq "$2" "$T/$1.err" || fail "$1: no line /$2/: $(cat "$T/$1.err")"; }
# last NAME PATTERN: the last line of stderr
last() { tail -n 1 "$T/$1.err" | grep -Eq "$2" || fail "$1: last line not /$2/: $(cat "$T/$1.err")"; }

# run
pair run
expect run 0
last run '^uam-run: a: stop requested \(status 0\) at pc=0x[0-9a-f]+ after [0-9]+ instructions, world time [0-9]+$'
has run '^uam-run: b: waiting at pc='
grep -q '^pair a: 8 rounds, 8 bells, window ok' "$T/run.a" || fail "run: a's console: $(cat "$T/run.a")"
grep -q '^pair b: 8 rounds, window ok' "$T/run.b" || fail "run: b's console: $(cat "$T/run.b")"

# variant
if [ "$MIPS" != - ]; then
rc=0
timeout 60 "$TRUN" -b rv32-mips-pair-test --image "rv=$A" --image "mips=$MIPS" \
    --console "rv/file:$T/v.rv" --console "mips/file:$T/v.mips" >/dev/null 2>"$T/v.err" \
    </dev/null || rc=$?
expect v 0
last v '^uam-run: rv: stop requested \(status 0\)'
has v '^uam-run: mips: waiting at pc=0x8002'
grep -q '^pair mips: 8 rounds, window ok' "$T/v.mips" || fail "variant: mips's console: $(cat "$T/v.mips")"
grep -q '^pair a: 8 rounds, 8 bells, window ok' "$T/v.rv" || fail "variant: rv's console"
fi

# names: a trace of one machine names it; its lines carry its name, the other's none
pair names -t link,machine=b -t exc,hart=a/hart0 --log-pc main,machine=a --watch \
    0x80F00008+4:w,machine=a
expect names 0
has names '^b: link msg0 tx '
has names '^a: irq:   0x8000004c: 8 times'
has names '^uam-run: a: pc 0x[0-9a-f]+ reached \(hit 1, icount [0-9]+\)$'
has names '^a: guard 0x80F00008\+4:w \(log\): hart0 .* value 0x5afefefe'
! grep -q '^a: link\|^b: irq\|^b: guard' "$T/names.err" || fail "names: lines in the wrong machine"

# refusals
refuse() {
    n=$1 pat=$2
    shift 2
    pair "$n" "$@"
    expect "$n" 2
    has "$n" "$pat"
}
refuse r1 "^uam-run: --trace: board 'pair-test' has several machines: name one .*its machines: a, b\)" -t exc
refuse r2 "^uam-run: --break: board 'pair-test' has no machine 'c' \(its machines: a, b\)" --break main,machine=c
refuse r3 "^uam-run: bad --trace 'exc,hart=a/hart0,machine=b': it names two machines, b and a" -t exc,hart=a/hart0,machine=b
refuse r4 "^uam-run: --max-insns: not on a board of several machines .*--max-time TIME" -n 1000
refuse r5 "^uam-run: --gdb 1: MACHINE/PORT on a board of several machines \(board 'pair-test': a, b\)" --gdb 1
refuse r6 "^uam-run: --monitor-script: not on a board of several machines" --monitor-script "$T/none"
refuse r7 "^uam-run: --cov-blocks: not on a board of several machines" --cov-blocks
refuse r8 "^uam-run: --link: not on a board of several machines" --link p0=none
refuse r9 "^uam-run: --console SPEC: not on a board of several machines .*--console MACHINE/SPEC" --console null
refuse r10 "^uam-run: an IMAGE operand: board 'pair-test' has several machines \(a, b\)" "$A"
refuse r11 "^uam-run: board 'pair-test' has no option 'x' \(-o x=1\); a board of several machines takes -o MACHINE/KEY=VALUE" -o x=1
refuse r12 "^uam-run: --guard: board 'pair-test' has several machines" --guard 0x80F00000
refuse r13 "^uam-run: --on: board 'pair-test' has several machines" --on pc=main,stop
rc=0
timeout 60 "$TRUN" -b pair-test --image "a=$A" >/dev/null 2>"$T/r14.err" </dev/null || rc=$?
expect r14 2
has r14 "machine b's image: --image b=PATH"

# monitor: --monitor stdio beside consoles off stdio, then with b's console on stdio
rc=0
printf 'cont\nwait\nquit 0\n' | timeout 60 "$TRUN" -b pair-test --image "a=$A" --image "b=$B" \
    --console a/null --console b/null --monitor stdio --monitor-wait >"$T/m1.out" 2>"$T/m1.err" \
    || rc=$?
expect m1 0
grep -q '^state: ended' "$T/m1.out" || fail "m1: the monitor on stdio: $(cat "$T/m1.out")"
last m1 '^uam-run: a: stop requested \(status 0\)'
rc=0
timeout 60 "$TRUN" -b pair-test --image "a=$A" --image "b=$B" --console a/null \
    --console b/stdio --monitor stdio >/dev/null 2>"$T/m2.err" </dev/null || rc=$?
expect m2 2
has m2 '^uam-run: --monitor stdio: the console of machine b is on stdio already'

# help: true to what a world takes
"$TRUN" --help >"$T/help" 2>&1 || true
grep -q -- '--gdb MACHINE/PORT, a stub per machine' "$T/help" || fail "help: no --gdb MACHINE/PORT"
grep -q -- '--gdb MACHINE/PORT gives a machine its stub; --monitor runs one monitor over the' \
    "$T/help" || fail "help: no world tools"
grep -q 'A fuzz run takes one machine under test' "$T/help" || fail "help: no machine under test"
! grep -q 'fuzz and coverage options, --gdb and --monitor\* are not taken' "$T/help" \
    || fail "help: still refuses the tools on a world"

# one: rv32-ref's machine is "main"
rc=0
timeout 60 "$TRUN" -b rv32-ref -t exc,machine=main --max-ticks 50 "$A" >/dev/null 2>"$T/o1.err" </dev/null || rc=$?
expect o1 124
rc=0
timeout 60 "$TRUN" -b rv32-ref -t exc,machine=a "$A" >/dev/null 2>"$T/o2.err" </dev/null || rc=$?
expect o2 2
has o2 "^uam-run: --trace: board 'rv32-ref' has no machine 'a' \(its machines: main\)"
rc=0
timeout 60 "$TRUN" -b rv32-ref --console a/null "$A" >/dev/null 2>"$T/o3.err" </dev/null || rc=$?
expect o3 2
has o3 "^uam-run: --console a/SPEC: board 'rv32-ref' has one machine"

# stops in the second machine (b): the run ends there, b's closing line last
pair s1 --break main,machine=b
expect s1 127
has s1 '^uam-run: b: breakpoint at 0x[0-9a-f]+ \(icount [0-9]+\)$'
last s1 '^uam-run: b: stopped by a pc hook \(status 0\)'
pair s2 --guard 0x40000008+4:w,machine=b
expect s2 129
has s2 '^uam-run: b: guard 0x40000008\+4:w \(stop\): hart0 .* write 4 at 0x40000008'
last s2 '^uam-run: b: guarded memory access'
pair s3 --on pc=main,machine=b,stop
expect s3 127
has s3 '^uam-run: b: rule pc=main stopped the run at 0x'
last s3 '^uam-run: b: stopped by a pc hook'

# snapshot: cut at 150 us, saved, loaded, run to the end: as one run
pair whole --state-digest
expect whole 0
pair cut --state-digest --max-time 150us --save-snapshot "$T/w.snap"
expect cut 124
has cut '^uam-run: world: time limit \(--max-time\) at world time 150000000$'
has cut '^uam-run: world snapshot saved to '
pair rest --state-digest --load-snapshot "$T/w.snap"
expect rest 0
has rest '^uam-run: resumed the world from .* at world time [0-9]+$'
grep '^uam-run: .*state digest' "$T/whole.err" >"$T/d.whole"
grep '^uam-run: .*state digest' "$T/rest.err" >"$T/d.rest"
[ "$(wc -l <"$T/d.whole")" -eq 3 ] || fail "snapshot: not three digests: $(cat "$T/whole.err")"
cmp -s "$T/d.whole" "$T/d.rest" || fail "snapshot: the digests differ: $(diff "$T/d.whole" "$T/d.rest")"
for m in a b; do
    cat "$T/cut.$m" "$T/rest.$m" | cmp -s - "$T/whole.$m" || fail "snapshot: $m's console differs"
done

# repeat
for i in 1 2 3; do
    pair "i$i" --state-digest -t link,machine=a -t link,machine=b -d
    expect "i$i" 0
    pair "j$i" --state-digest -t link,machine=a -t link,machine=b -d --jit
    expect "j$i" 0
done
for i in 1 2 3; do
    for x in i j; do
        for f in err a b; do
            cmp -s "$T/i1.$f" "$T/$x$i.$f" || fail "repeat: $x$i.$f differs from i1's: $(diff "$T/i1.$f" "$T/$x$i.$f" | head)"
        done
    done
done
echo "world-run: PASS"
