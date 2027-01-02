#!/bin/sh
# world-threads.sh TEST_RUNNER A_ELF B_ELF MIPS_ELF|- LINK_ELF KBD_ELF - uam-run --threads (REDESIGN
# 22.9, step 9's T5): a board of several machines on the threaded runner prints what the
# turn runner prints, with its exit status, but for the order of two machines' lines.
#
# The boards (tests/boards/test_boards.c): pair-test with tests/firmware/pairtest.c (a and
# b in one thread group: b's window onto a joins them), rv32-mips-pair-test likewise, and
# pair-test -o join=none with linktest.elf on both, net0 of each on the world's bus "wire"
# at 50 us ("frames": two thread groups that exchange frames, so two host threads).
#
#   pair       pair-test whole (to a's stop) and to --max-time, with --threads, --threads=2
#              and --threads-group: one thread group, so every byte as the turn runner's
#              (but --stats' threads lines), the consoles, the digests and the snapshot
#   variant    the same on rv32-mips-pair-test (not without MIPS_ELF: -)
#   frames     two thread groups to --max-time, interpreter and JIT, --threads, --threads=2,
#              --threads-group below and above the bus's latency: each machine's lines the
#              turn runner's in their order, every line there (sorted), and from the first
#              closing line on every line in place; -d, the digests and the saved snapshot
#              the same; a snapshot of the turn runner's run loaded and run on threads
#              --jit-code and --jit-opmap: the two machines' blocks whole in the one file
#   input      --input FILE: a scripted input file into a's 8042 (-o a/kbd=1, kbdtest.elf
#              polling it), waits by time and on a's console among its steps, beside b
#              (linktest.elf, always running) on one bus with a: with --threads, five times on
#              each backend, the turn runner's console, digests and snapshot; a run cut in the
#              middle of the script by a snapshot (the turn runner's there), both parts on threads, the uncut run's state; one
#              after its end, resumed with an empty script
#   stats      --stats' threads lines: workers, thread groups, late events 0, a line a
#              worker; none without --stats or without --threads
#   first      frames to the first stop (a's, status 0), and to a breakpoint in b (127):
#              the exit status; the machine that stopped and every one not ahead of it the
#              turn runner's; a machine ahead marked so, its -d left out, no state digest
#              and no snapshot (exit 2), each said in a line with the remedy (--max-time
#              short of the stop, or without --threads); one machine's lines in the two
#              runs one a prefix of the other
#   warning    --threads with --save-snapshot and/or --state-digest and no --max-time, on
#              two workers: one warning line before the run, naming what was asked and the
#              remedy; none with --max-time, without --threads, with --threads alone or on
#              one thread group (not on a host of one processor)
#   refusals   each a line naming --threads and the other option, exit 2, nothing run:
#              --gdb, --monitor, a fuzz run, consoles and --nic reading the host, an
#              arbitrated bus on two threads, a board of one, K out of range,
#              --threads-group alone
#   help       --help names --threads[=K] and --threads-group TIME
#
# What a threaded run may print besides: one warning line (uam-run: --threads: warning:)
# when the host's load leaves fewer idle processors than threads, and one before a run with
# --save-snapshot or --state-digest and no --max-time; taken out before comparing.
# --stats' blocks translated and executed count translations and entries, which follow where
# turns are cut (a block stopped at a turn's end is translated again from there), on the
# turn runner as on threads: taken out of the comparison as the host's time is.
set -eu
TRUN=$1
A=$2
B=$3
MIPS=$4
LINK=$5
KBD=$6
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "world-threads: FAIL: $*" >&2; exit 1; }

# pair NAME [ARG...]: pair-test with pairtest-a/b, consoles to $T/NAME.a and $T/NAME.b,
# stderr to $T/NAME.err; the exit status in $rc
pair() {
    n=$1
    shift
    rc=0
    timeout 120 "$TRUN" -b pair-test --image "a=$A" --image "b=$B" \
        --console "a/file:$T/$n.a" --console "b/file:$T/$n.b" "$@" >"$T/$n.out" 2>"$T/$n.err" \
        </dev/null || rc=$?
}
# frames NAME [ARG...]: two thread groups exchanging frames (linktest.elf, mode 0: in WFI)
frames() {
    n=$1
    shift
    rc=0
    timeout 120 "$TRUN" -b pair-test -o join=none --image "a=$LINK" --image "b=$LINK" \
        -o a/net0.bus=wire -o a/net0.latency=50us -o b/net0.bus=wire -o b/net0.latency=50us \
        -o a/net0.mac=02:00:00:64:00:01 -o b/net0.mac=02:00:00:64:00:02 \
        --console "a/file:$T/$n.a" --console "b/file:$T/$n.b" "$@" >"$T/$n.out" 2>"$T/$n.err" \
        </dev/null || rc=$?
}
expect() { [ "$rc" -eq "$2" ] || fail "$1: exit $rc, not $2: $(cat "$T/$1.err")"; }
has() { grep -Eq "$2" "$T/$1.err" || fail "$1: no line /$2/: $(cat "$T/$1.err")"; }
hasnt() { ! grep -Eq "$2" "$T/$1.err" || fail "$1: a line /$2/: $(cat "$T/$1.err")"; }

# norm NAME: $T/NAME.n, stderr without what is the host's: the time and rate line, the
# threads lines of --stats, the warning, and the block counts of --stats
norm() {
    grep -Ev '^stats: time=|^stats: threads: |^stats: thread group |^stats: worker |^uam-run: --threads: warning: ' \
        "$T/$1.err" | sed -E 's/^(stats: [a-z0-9]+: )blocks translated=[0-9]+ executed=[0-9]+ /\1/' \
        >"$T/$1.n" || true
}
# split NAME: $T/NAME.head (the lines of the run), $T/NAME.tail (from the first closing line)
split() {
    : >"$T/$1.head"
    : >"$T/$1.tail"
    awk -v h="$T/$1.head" -v t="$T/$1.tail" '
        !x && /^uam-run: [a-z0-9]+: ((waiting|running) at pc=|.*\(status -?[0-9]+\) at pc=)/ { x = 1 }
        { print > (x ? t : h) }' "$T/$1.n"
}
# mlines FILE M: machine M's lines of FILE (its stream's, headed "M: ", and the runner's
# about it, "uam-run: M: ")
mlines() { grep -E "^($2|uam-run: $2): " "$1" || true; }

# same REF RUN MACHINE...: RUN prints what REF prints, but for the order of two machines'
# lines during the run: each machine's lines in order, all of them, the closing part whole
same() {
    norm "$1"
    norm "$2"
    split "$1"
    split "$2"
    r=$1 x=$2
    shift 2
    for m in "$@"; do
        mlines "$T/$r.head" "$m" >"$T/m1"
        mlines "$T/$x.head" "$m" >"$T/m2"
        cmp -s "$T/m1" "$T/m2" || fail "$x: machine $m's lines differ from $r's: $(diff "$T/m1" "$T/m2" | head)"
    done
    sort "$T/$r.head" >"$T/s1"
    sort "$T/$x.head" >"$T/s2"
    cmp -s "$T/s1" "$T/s2" || fail "$x: the run's lines differ from $r's: $(diff "$T/s1" "$T/s2" | head)"
    cmp -s "$T/$r.tail" "$T/$x.tail" || fail "$x: the closing part differs from $r's: $(diff "$T/$r.tail" "$T/$x.tail" | head)"
}
# bytes REF RUN: every byte the same (after norm), and the consoles
bytes() {
    norm "$1"
    norm "$2"
    cmp -s "$T/$1.n" "$T/$2.n" || fail "$2: differs from $1: $(diff "$T/$1.n" "$T/$2.n" | head)"
    for c in a b; do
        if [ -f "$T/$1.$c" ]; then
            cmp -s "$T/$1.$c" "$T/$2.$c" || fail "$2: console $c differs from $1's"
        fi
    done
}

# ---- pair: one thread group --------------------------------------------------------------
O="-s -d --state-digest -t link,machine=a -t link,machine=b"
# shellcheck disable=SC2086
pair p0 $O
expect p0 0
for v in "1 --threads" "2 --threads=2" "3 --threads --threads-group 30us"; do
    # shellcheck disable=SC2086
    set -- $v
    k=$1
    shift
    # shellcheck disable=SC2086
    pair "p$k" $O "$@"
    expect "p$k" 0
    bytes p0 "p$k"
    has "p$k" '^stats: threads: workers=1 thread groups=1 late events=0 \(one worker'
done
# shellcheck disable=SC2086
pair pc0 $O --max-time 150us --save-snapshot "$T/pc0.snap"
expect pc0 124
# shellcheck disable=SC2086
pair pc1 $O --max-time 150us --save-snapshot "$T/pc1.snap" --threads
expect pc1 124
sed "s|$T/pc1.snap|$T/pc0.snap|" "$T/pc1.err" >"$T/pc1.e2" && mv "$T/pc1.e2" "$T/pc1.err"
bytes pc0 pc1
cmp -s "$T/pc0.snap" "$T/pc1.snap" || fail "pair: the snapshots at --max-time differ"

# ---- variant -----------------------------------------------------------------------------
if [ "$MIPS" != - ]; then
    for k in 0 1; do
        t=
        [ "$k" -eq 0 ] || t=--threads
        rc=0
        # shellcheck disable=SC2086
        timeout 120 "$TRUN" -b rv32-mips-pair-test --image "rv=$A" --image "mips=$MIPS" \
            --console "rv/file:$T/v$k.a" --console "mips/file:$T/v$k.b" -s -d --state-digest \
            $t >/dev/null 2>"$T/v$k.err" </dev/null || rc=$?
        expect "v$k" 0
    done
    bytes v0 v1
fi

# ---- frames: two thread groups -----------------------------------------------------------
O="-s -d --state-digest -t link,machine=a -t link,machine=b -t exc,machine=a -t irq,machine=b"
for j in "" --jit; do
    # shellcheck disable=SC2086
    frames f0 $O $j --max-time 3ms --save-snapshot "$T/f0.snap"
    expect f0 124
    has f0 '^uam-run: world: time limit \(--max-time\) at world time 3000000000$'
    grep -q '^a: link net0 tx ' "$T/f0.err" && grep -q '^b: link net0 rx ' "$T/f0.err" \
        || fail "frames: no frames: $(cat "$T/f0.err")"
    for v in "1 --threads" "2 --threads=2" "3 --threads --threads-group 40us" \
             "4 --threads=2 --threads-group 60us"; do
        # shellcheck disable=SC2086
        set -- $v
        k=$1
        shift
        # shellcheck disable=SC2086
        frames "f$k" $O $j --max-time 3ms --save-snapshot "$T/f$k.snap" "$@"
        expect "f$k" 124
        sed "s|$T/f$k.snap|$T/f0.snap|" "$T/f$k.err" >"$T/f.e2" && mv "$T/f.e2" "$T/f$k.err"
        same f0 "f$k" a b
        cmp -s "$T/f0.snap" "$T/f$k.snap" || fail "frames$j $v: the snapshots differ"
        for c in a b; do
            cmp -s "$T/f0.$c" "$T/f$k.$c" || fail "frames$j $v: console $c differs"
        done
    done
    bytes f0 f4   # one thread group: the turn runner's code, every line in place
done
# a snapshot of the turn runner's run, loaded and run on: the same on threads
frames l0 -d --state-digest --load-snapshot "$T/f0.snap" --max-time 1500us
expect l0 124
frames l1 -d --state-digest --load-snapshot "$T/f0.snap" --max-time 1500us --threads
expect l1 124
same l0 l1 a b
# what the two machines' JITs write to one file: every block's record whole
frames jc --jit --jit-code "$T/jc" --jit-opmap "$T/jo" --max-time 3ms --threads=2
expect jc 124
if [ -s "$T/jc" ]; then   # (empty where the host has no JIT)
    ! grep -q '.block ' "$T/jc" || fail "jit-code: two machines' blocks mixed"
    ! grep -qv '^[BMR]' "$T/jo" || fail "jit-opmap: two machines' blocks mixed"
fi

# ---- input: a scripted input file on threads ---------------------------------------------
cat >"$T/keys" <<'EOF'
expect kbd: ready
wait 100us
press a
type Hi
wait 777
press enter
expect prompt>\x20
button 0 down
move 10 -3
wait 50us
button 0 up
press b
wait 1ms
type xyz
EOF
input() {
    n=$1
    shift
    rc=0
    # shellcheck disable=SC2086
    timeout 120 "$TRUN" -b pair-test -o join=none --image "a=$KBD" --image "b=$LINK" \
        -o a/kbd=1 -o a/net0.bus=wire -o a/net0.latency=20us -o b/net0.bus=wire \
        -o b/net0.latency=20us -o b/net0.mac=02:00:00:64:02:01 $keys \
        --console "a/file:$T/$n.a" --console "b/file:$T/$n.b" --state-digest "$@" \
        >"$T/$n.out" 2>"$T/$n.err" </dev/null || rc=$?
    grep 'state digest' "$T/$n.err" >"$T/$n.d" || true
}
echo "wait 0" >"$T/none"
keys="--input $T/keys"
input i0 --max-time 3ms --save-snapshot "$T/i0.snap"
expect i0 124
[ "$(grep -c '^k:' "$T/i0.a")" -eq 17 ] && [ "$(grep -c '^a:' "$T/i0.a")" -ge 10 ] \
    || fail "input: the script did not reach a: $(cat "$T/i0.a")"
[ "$(wc -l <"$T/i0.d")" -eq 3 ] || fail "input: no digests: $(cat "$T/i0.err")"
for j in "" --jit; do
    for k in 1 2 3 4 5; do
        # shellcheck disable=SC2086
        input ix --max-time 3ms --save-snapshot "$T/ix.snap" -s --threads=2 $j
        expect ix 124
        has ix '^stats: threads: workers=2 thread groups=2 late events=0$'
        cmp -s "$T/i0.a" "$T/ix.a" || fail "input$j, run $k: a's console: $(diff "$T/i0.a" "$T/ix.a" | head)"
        cmp -s "$T/i0.d" "$T/ix.d" || fail "input$j, run $k: $(diff "$T/i0.d" "$T/ix.d")"
        cmp -s "$T/i0.snap" "$T/ix.snap" || fail "input$j, run $k: the snapshots differ"
    done
done
# (cut in a wait by time, in the last wait; and past the script's end, where the snapshot holds
# no place of it: resumed with a script that does nothing, for the same one
# would begin again)
for v in "150us 2850us" "1100us 1900us" "2000us 1000us"; do
    at=${v% *}
    input ic --max-time "$at" --save-snapshot "$T/ic.snap" --threads=2
    expect ic 124
    input it --max-time "$at" --save-snapshot "$T/it.snap"   # (the turn runner there)
    cmp -s "$T/it.d" "$T/ic.d" || fail "input at $at: $(diff "$T/it.d" "$T/ic.d")"
    cmp -s "$T/it.snap" "$T/ic.snap" || fail "input at $at: the snapshots differ"
    grep -q 'never entered' "$T/ic.err" || keys="--input $T/none"
    input id --load-snapshot "$T/ic.snap" --max-time "${v#* }" --threads=2
    expect id 124
    cmp -s "$T/i0.d" "$T/id.d" || fail "input cut at $at: $(diff "$T/i0.d" "$T/id.d")"
    cat "$T/ic.a" "$T/id.a" | cmp -s - "$T/i0.a" || fail "input cut at $at: a's console"
done

# ---- stats -------------------------------------------------------------------------------
has f2 '^stats: threads: workers=2 thread groups=2 late events=0$'
has f2 '^stats: thread group 0: a \(worker 0\)$'
has f2 '^stats: thread group 1: b \(worker 1\)$'
has f2 '^stats: worker 0: turns=[1-9][0-9]* waits=[0-9]+ sleeps=[0-9]+ runs=1$'
has f2 '^stats: worker 1: turns=[1-9][0-9]* waits=[0-9]+ sleeps=[0-9]+ runs=1$'
[ "$(grep -c '^stats: worker ' "$T/f2.err")" -eq 2 ] || fail "stats: not two worker lines"
has f4 '^stats: threads: workers=1 thread groups=1 late events=0 \(one worker'
has f4 '^stats: thread group 0: a, b \(worker 0\)$'
hasnt f4 '^stats: worker '
frames n1 --max-time 1ms --threads
expect n1 124
hasnt n1 '^stats: '
frames n0 --max-time 1ms -s
expect n0 124
hasnt n0 '^stats: (threads|thread group|worker)'

# ---- first: runs ended by a machine's stop -----------------------------------------------
# checkfirst REF RUN STOPPER OTHER: the exit status, the stopping machine's lines, the other's
checkfirst() {
    r=$1 x=$2 s=$3 o=$4
    norm "$r"
    norm "$x"
    mlines "$T/$r.n" "$s" | grep -v 'state digest' >"$T/m1"
    mlines "$T/$x.n" "$s" | grep -v 'state digest' >"$T/m2"
    cmp -s "$T/m1" "$T/m2" || fail "$x: machine $s's lines differ: $(diff "$T/m1" "$T/m2" | head)"
    for f in "$r" "$x"; do   # the stopping machine's closing line the last one
        grep -E '^uam-run: [a-z0-9]+: ((waiting|running) at pc=|.*\(status -?[0-9]+\) at pc=)' \
            "$T/$f.err" | tail -n 1 | grep -q "^uam-run: $s: " || fail "$f: $s's line not last"
    done
    # the other machine's trace: one run's lines a prefix of the other's
    grep -E "^$o: link " "$T/$r.n" >"$T/o1" || true
    grep -E "^$o: link " "$T/$x.n" >"$T/o2" || true
    n1=$(wc -l <"$T/o1")
    n2=$(wc -l <"$T/o2")
    if [ "$n1" -le "$n2" ]; then
        head -n "$n1" "$T/o2" | cmp -s - "$T/o1" || fail "$x: $o's lines are not the turn runner's"
    else
        head -n "$n2" "$T/o1" | cmp -s - "$T/o2" || fail "$x: $o's lines are not the turn runner's"
    fi
    if grep -q "^uam-run: $o: .*(ahead of the stop: where host timing left it)$" "$T/$x.err"; then
        has "$x" "^uam-run: $o: no -d: it stands ahead of the stop that ended the run"
        R="the run ended at $s's stop, and $o stands ahead of it \\(on threads machines run side by side: it had already run past the stop\\); rerun with --max-time short of the stop"
        has "$x" "^uam-run: no state digest: $R for a digest at that time budget, or without --threads for one at the stop \\(docs/threads.md\\)$"
        has "$x" "^uam-run: not saving a world snapshot to [^ ]+: $R for a snapshot at that time budget, or without --threads for one at the stop \\(docs/threads.md\\)$"
        hasnt "$x" 'state digest [0-9a-f]{16}$'
        [ ! -e "$T/$x.snap" ] || fail "$x: a snapshot saved with $o ahead"
        expect "$x" "$5"
    else
        mlines "$T/$r.n" "$o" | grep -v 'state digest' >"$T/m1"
        mlines "$T/$x.n" "$o" | grep -v 'state digest' >"$T/m2"
        cmp -s "$T/m1" "$T/m2" || fail "$x: $o not ahead, its lines differ: $(diff "$T/m1" "$T/m2" | head)"
        has "$x" '^uam-run: state digest [0-9a-f]{16}$'
        expect "$x" "$6"
    fi
}
O="-d --state-digest -t link,machine=a -t link,machine=b"
# shellcheck disable=SC2086
frames e0 $O --save-snapshot "$T/e0.snap"
expect e0 0
has e0 '^uam-run: a: stop requested \(status 0\)'
for k in 1 2 3; do
    # shellcheck disable=SC2086
    frames "e$k" $O --save-snapshot "$T/e$k.snap" --threads
    checkfirst e0 "e$k" a b 2 0
done
# a breakpoint in b ends the run (127): b's closing line last
# shellcheck disable=SC2086
frames k0 $O --break 0x800003ca,machine=b --save-snapshot "$T/k0.snap"
expect k0 127
has k0 '^uam-run: b: breakpoint at 0x800003ca'
for k in 1 2 3; do
    # shellcheck disable=SC2086
    frames "k$k" $O --break 0x800003ca,machine=b --save-snapshot "$T/k$k.snap" --threads
    checkfirst k0 "k$k" b a 127 127
done

# ---- the warning before the run --------------------------------------------------------
# --threads with --save-snapshot and/or --state-digest and no --max-time, where a machine can
# end up ahead (two workers or more): one line before the run, the run goes on. Not with
# --max-time, not without --threads, not with --threads alone, not on one thread group.
WN='^uam-run: --threads: warning: a run ended by a machine.s stop gives '
WT=' when other machines have already run past that stop \(on threads machines run side by side\); to take (it|them) at a time budget, bound the run with --max-time short of the stop, or run without --threads \(docs/threads.md, "Snapshots and digests on threads"\)$'
hasnt e0 '^uam-run: --threads: warning: a run ended'
hasnt p1 '^uam-run: --threads: warning: a run ended'   # one thread group: the turn runner's code
P=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 0)
if [ "$P" -ge 2 ]; then
    for x in e1 e2 e3 k1 k2 k3; do
        has "$x" "${WN}no world snapshot \(--save-snapshot\) and no state digest \(--state-digest\)$WT"
        [ "$(grep -c '^uam-run: --threads: warning: a run ended' "$T/$x.err")" -eq 1 ] \
            || fail "$x: not one warning line"
    done
    frames w1 --threads=2 --save-snapshot "$T/w1.snap"
    [ "$rc" -eq 0 ] || [ "$rc" -eq 2 ] || fail "w1: exit $rc: $(cat "$T/w1.err")"
    has w1 "${WN}no world snapshot \(--save-snapshot\)$WT"
    has w1 '^uam-run: a: stop requested \(status 0\)'
    frames w2 --threads=2 --state-digest
    expect w2 0
    has w2 "${WN}no state digest \(--state-digest\)$WT"
    frames w3 --threads=2 --max-time 1ms --save-snapshot "$T/w3.snap" --state-digest
    expect w3 124
    hasnt w3 '^uam-run: --threads: warning: a run ended'
    has w3 '^uam-run: world snapshot saved to '
    frames w4 --threads=2
    expect w4 0
    hasnt w4 '^uam-run: --threads: warning: a run ended'
fi

# ---- refusals ----------------------------------------------------------------------------
refuse() {
    n=$1 pat=$2
    shift 2
    pair "$n" "$@"
    expect "$n" 2
    has "$n" "$pat"
    hasnt "$n" '^uam-run: [a-z]+: (waiting|running|stop requested)'
}
W='; without --threads \(the turn runner\) the run is the same and takes it$'
refuse r1 "^uam-run: --threads: not with --gdb: .*$W" --threads --gdb a/1
refuse r2 "^uam-run: --threads: not with --monitor: .*$W" --threads --monitor "unix:$T/m.sock"
refuse r3 "^uam-run: --threads: not with a fuzz run \(--fuzz-begin\): .*$W" --threads \
    --fuzz-begin main,hart=a/hart0 --fuzz-input a/uart0 --fuzz-replay "$T"
rc=0
timeout 60 "$TRUN" -b pair-test --image "a=$A" --image "b=$B" --console a/null --console b/stdio \
    --threads >/dev/null 2>"$T/r4.err" </dev/null || rc=$?
expect r4 2
has r4 "^uam-run: --threads: not with --console b/stdio: a console that reads the host .*$W"
refuse r5 "^uam-run: --threads: not with --nic a/net0: a network port that reads the host .*$W" \
    --threads --nic a/net0=udp:0:127.0.0.1:9
refuse r6 '^uam-run: bad --threads=0 ' --threads=0
refuse r7 '^uam-run: --threads=65: at most 64 host threads' --threads=65
if [ "$P" -gt 0 ] && [ "$P" -lt 64 ]; then
    refuse r8 "^uam-run: --threads=$((P + 1)): more than the host's $P online processors" \
        --threads=$((P + 1))
fi
refuse r9 '^uam-run: --threads-group: only with --threads' --threads-group 10us
refuse r10 '^uam-run: --max-insns: not on a board of several machines' --threads -n 100
frames r11 --threads=2 -o arbitrated=wire
expect r11 2
has r11 'fit: /runner \(threaded-runner\): bus wire of the world.s hub is arbitrated'
hasnt r11 '^uam-run: [a-z]+: (waiting|running|stop requested)'
frames r12 -o arbitrated=wire --max-time 1ms   # the turn runner takes it
expect r12 124
rc=0
timeout 60 "$TRUN" -b rv32-test --threads "$A" >/dev/null 2>"$T/r13.err" </dev/null || rc=$?
expect r13 2
has r13 "^uam-run: --threads: board 'rv32-test' has one machine \(main\)"
# scripted consoles are taken
rc=0
timeout 60 "$TRUN" -b pair-test --image "a=$A" --image "b=$B" --console "a/string:x" \
    --console "b/file:$T/s.b,in=/dev/null" --threads >/dev/null 2>"$T/s.err" </dev/null || rc=$?
expect s 0

# ---- help --------------------------------------------------------------------------------
"$TRUN" --help >"$T/help" 2>&1 || true
grep -q -- '--threads\[=K\]' "$T/help" || fail "help: no --threads[=K]"
grep -q -- '--threads-group TIME' "$T/help" || fail "help: no --threads-group TIME"
echo "world-threads: PASS"
