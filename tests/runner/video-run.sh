#!/bin/sh
# video-run.sh - uam-run --video SINK end to end (REDESIGN 23.9, 23.19 P2b), on rv32-test with
# -o vga=1 (a VGA and, with --video, the VGA presenter on a passive timer) and a guest whose
# harts write the VGA's palette in a loop, so that every frame shows the time it was taken
# at: the digest line the same in two runs and on the interpreter and the JIT; the guest's
# state digest the same with a digest, a file, a pipe sink and none, on one hart and on two
# in rounds of 97 on unit-cost cycle clocks; the file sink's pictures (one PPM a frame, the
# picture moving); the pipe sink's frames; a run cut by a snapshot and run on from it ends in
# the uncut run's state and its two file sinks hold the uncut run's frames between them,
# none lost or repeated, and with a digest sink in both it ends with the uncut run's digest
# line (the chain in the snapshot); pair-test with a VGA on machine a, on the turn runner and on
# threads: the same frames and states; a script (--input) waiting for frames ends in one state with a sink
# and with none, cut or not; the refusals (a board with no presenter to take
# /video, an unknown sink, fuzzing, two presenters on one stream).
#
#   video-run.sh UAM_TEST_RUN PAIRTEST_A PAIRTEST_B
set -u
run=$1
pa=$2
pb=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# lui t0, 0x10040; li t1, 0; 1: addi t1, t1, 1; sb zero, 0x18(t0) (DAC write index 0);
# sb t1, 0x19(t0); srli t2, t1, 6; sb t2, 0x19(t0); srli t2, t1, 12; sb t2, 0x19(t0); j 1b
# (colour 0, what the VGA shows at reset, from the count)
printf '\267\002\004\020\023\003\000\000\023\003\023\000\043\214\002\000\243\214\142\000\223\123\143\000\243\214\162\000\223\123\303\000\243\214\162\000\157\360\137\376' \
    > "$tmp/dac.bin"
bad=0
fail() { echo "FAIL: $*"; bad=1; }
ok() { echo "ok: $*"; }

# go NAME ARGS...: the guest for 2 ms of virtual time with --state-digest, a frame every
# 10 us; $tmp/NAME.err holds its stderr, $tmp/NAME.rc its exit status.
go() {
    name=$1
    shift
    "$run" -b rv32-test --console null -o vga=1 -o vga-hz=100000 --max-time 2ms \
        --state-digest "$@" "$tmp/dac.bin" </dev/null >"$tmp/$name.out" 2>"$tmp/$name.err"
    echo $? >"$tmp/$name.rc"
}
line() { grep '^uam-run: video: ' "$tmp/$1.err"; }
state() { sed -n 's/^uam-run: state digest //p' "$tmp/$1.err"; }

rounds="-o cpus=2 -o clock=unit --quantum 97"
go none
go d1 --video digest
go d2 --video digest
go dj --video digest --jit
go file --video "file:$tmp/f-"
go pipe --video "pipe:$tmp/v.raw"
go rnone $rounds
go r1 --video digest $rounds
go rj --video digest --jit $rounds
go rfile --video "file:$tmp/rf-" $rounds
for n in none d1 d2 dj file pipe rnone r1 rj rfile; do
    rc=$(cat "$tmp/$n.rc")
    [ "$rc" = 124 ] || fail "$n: exit $rc, want 124 (the time limit)"
done
# 199 frames: those of 10 us to 1990 us (the frame of 2 ms shows that tick complete: later)
want='uam-run: video: 199 frames, digest 0x[0-9a-f]\{16\}$'
if line d1 | grep -q "$want" && [ "$(line d1)" = "$(line d2)" ] && [ "$(line d1)" = "$(line dj)" ]
then
    ok "digest: two runs and the JIT, one line: $(line d1)"
else
    fail "digest: '$(line d1)', '$(line d2)', JIT '$(line dj)'"
fi
if line r1 | grep -q "$want" && [ "$(line r1)" = "$(line rj)" ] && [ "$(line r1)" != "$(line d1)" ]
then
    ok "two harts in rounds: interpreter and JIT, one line: $(line r1)"
else
    fail "two harts in rounds: '$(line r1)', JIT '$(line rj)' (one hart '$(line d1)')"
fi
s=$(state none)
if [ -n "$s" ] && [ "$(state d1)" = "$s" ] && [ "$(state dj)" = "$s" ] \
    && [ "$(state file)" = "$s" ] && [ "$(state pipe)" = "$s" ]; then
    ok "the state digest the same with a digest, file or pipe sink and with none ($s)"
else
    fail "state digests: none $s, digest $(state d1), JIT $(state dj), file $(state file)," \
        "pipe $(state pipe)"
fi
rs=$(state rnone)
if [ -n "$rs" ] && [ "$(state r1)" = "$rs" ] && [ "$(state rj)" = "$rs" ] \
    && [ "$(state rfile)" = "$rs" ]; then
    ok "two harts in rounds: the state digest the same with a sink and with none ($rs)"
else
    fail "rounds state digests: none $rs, digest $(state r1), JIT $(state rj), file $(state rfile)"
fi
line file >/dev/null && fail "a file sink prints no digest line"

# Frames as a wait's time: they are the board's, a presenter attached or not. The script's keys
# (nobody reads them) come in at frame 40's tick, two frames later and so on: one state digest
# with a sink, without, on the JIT and in a run cut in the middle of a wait, and another than
# without the script.
printf 'frame 40\npress a\nwait 2 frames\ntype xy\non write=0x10040019,if value==7,count=2\npress b\nframe 150\npress c\n' \
    > "$tmp/frames.txt"
for r in "" "$rounds"; do
    k="-o kbd=1 --input $tmp/frames.txt $r"
    go w0 $k
    go w1 $k --video digest
    go w2 $k --video digest --jit
    go w3 $k --jit
    go wx -o kbd=1 $r
    fs=$(state w0)
    if [ -n "$fs" ] && [ "$(state w1)" = "$fs" ] && [ "$(state w2)" = "$fs" ] \
        && [ "$(state w3)" = "$fs" ] && [ "$(state wx)" != "$fs" ] \
        && [ "$(line w1)" = "$(line w2)" ] && ! grep -q "script" "$tmp/w0.err"; then
        ok "a script waiting for frames${r:+, two harts}: one state with a presenter and without ($fs)"
    else
        fail "a script waiting for frames ($r): $fs, with a presenter $(state w1), JIT $(state w2)," \
            "$(state w3); without the script $(state wx); $(cat "$tmp/w0.err")"
    fi
    # cut at 0.2 ms (the rest of the 2 ms from there; frame 40's wait), 0.41 (two frames'), 1 ms: with a presenter, on without
    # the JIT, and the other way about
    for t in 200:1800 410:1590 1000:1000; do
        # shellcheck disable=SC2086
        "$run" -b rv32-test --console null -o vga=1 -o vga-hz=100000 $k --video digest \
            --max-time ${t%:*}us --save-snapshot "$tmp/w.snap" "$tmp/dac.bin" </dev/null \
            >/dev/null 2>"$tmp/wcut.err"
        "$run" -b rv32-test --console null -o vga=1 -o vga-hz=100000 $k --video digest --jit \
            --max-time ${t#*:}us --state-digest --load-snapshot "$tmp/w.snap" </dev/null \
            >/dev/null 2>"$tmp/wc.err"
        [ "$(state wc)" = "$fs" ] && ok "cut at ${t%:*} us${r:+, two harts}: the uncut run's state" \
            || fail "cut at ${t%:*} us ($r): $(state wc), want $fs: $(cat "$tmp/wcut.err" "$tmp/wc.err")"
    done
done

# The file sink: 199 PPMs of the 8 x 1 picture the VGA shows at reset (one cell of text),
# its colour moving.
nf=$(ls "$tmp" | grep -c '^f-[0-9]*\.ppm$')
hdr=$(head -c 11 "$tmp/f-000000.ppm" | od -An -c | tr -s ' ')
distinct=$(cat "$tmp"/f-*.ppm | od -An -v -tx1 -w35 | sort -u | wc -l)
if [ "$nf" = 199 ] && [ "$hdr" = " P 6 \n 8 1 \n 2 5 5 \n" ] && [ "$distinct" -gt 100 ]; then
    ok "file: 199 frames, P6 8 x 1, $distinct pictures"
else
    fail "file: $nf frames, header '$hdr', $distinct pictures"
fi

# The pipe sink to a file: 199 frames of 32 + 24 bytes, the first frame 0 at 10 us (1000
# ticks of rv32-test's 100 MHz), 8 x 1.
size=$(wc -c <"$tmp/v.raw")
hdr=$(od -An -v -tx1 -N32 "$tmp/v.raw" | tr -d ' \n')
want_hdr=55414d5601000000e80300000000000000000000000000000800000001000000
if [ "$size" = $((199 * 56)) ] && [ "$hdr" = "$want_hdr" ]; then
    ok "pipe: $size bytes, the first header right"
else
    fail "pipe: $size bytes, header $hdr (want $want_hdr)"
fi

# Cut by a snapshot at 1 ms (inside a turn on two harts) and run on from it for 1 ms: the
# uncut run's state, and the two file sinks' frames are the uncut run's, in order.
cut() {   # cut NAME PREFIX_OF_WHOLE STATE ARGS...
    n=$1 whole=$2 st=$3
    shift 3
    mkdir -p "$tmp/$n.1" "$tmp/$n.2"
    "$run" -b rv32-test --console null -o vga=1 -o vga-hz=100000 --max-time 1ms \
        --video "file:$tmp/$n.1/f-" --save-snapshot "$tmp/$n.snap" "$@" "$tmp/dac.bin" \
        </dev/null >/dev/null 2>"$tmp/$n.1.err"
    go "$n" --max-time 1ms --load-snapshot "$tmp/$n.snap" --video "file:$tmp/$n.2/f-" "$@"
    cat "$tmp/$n.1"/f-*.ppm "$tmp/$n.2"/f-*.ppm >"$tmp/$n.joined"
    cat "$tmp/$whole"*.ppm >"$tmp/$n.whole"
    n1=$(ls "$tmp/$n.1" | wc -l)
    n2=$(ls "$tmp/$n.2" | wc -l)
    if [ "$(state "$n")" = "$st" ] && [ $((n1 + n2)) = 199 ] && cmp -s "$tmp/$n.joined" "$tmp/$n.whole"
    then
        ok "cut by a snapshot ($n): the same state, the same frames ($n1 + $n2)"
    else
        fail "cut by a snapshot ($n): state $(state "$n") (want $st), $n1 + $n2 frames:" \
            "$(cmp "$tmp/$n.joined" "$tmp/$n.whole" 2>&1)"
        cat "$tmp/$n.1.err" "$tmp/$n.err"
    fi
}
cut cut f- "$s"
cut rcut rf- "$rs" $rounds

# The same cut with a digest sink in both runs: its chain is state of the machine (the
# snapshot's record, left out of the state digest), so the run on from the snapshot ends with
# the uncut run's digest line; a run on with no sink, or with a file sink, takes the snapshot.
dcut() {   # dcut NAME WHOLE STATE ARGS...
    n=$1 whole=$2 st=$3
    shift 3
    "$run" -b rv32-test --console null -o vga=1 -o vga-hz=100000 --max-time 1ms \
        --video digest --save-snapshot "$tmp/$n.snap" "$@" "$tmp/dac.bin" \
        </dev/null >/dev/null 2>"$tmp/$n.1.err"
    go "$n" --max-time 1ms --load-snapshot "$tmp/$n.snap" --video digest "$@"
    go "$n.plain" --max-time 1ms --load-snapshot "$tmp/$n.snap" "$@"
    if [ "$(state "$n")" = "$st" ] && [ "$(line "$n")" = "$(line "$whole")" ] \
        && [ "$(state "$n.plain")" = "$st" ]; then
        ok "cut by a snapshot, a digest sink in both ($n): the uncut run's line and state"
    else
        fail "cut by a snapshot, a digest sink ($n): '$(line "$n")' (want '$(line "$whole")')," \
            "state $(state "$n") / $(state "$n.plain") (want $st)"
        cat "$tmp/$n.1.err" "$tmp/$n.err"
    fi
}
dcut dcut d1 "$s"
dcut drcut r1 "$rs" $rounds

# pair-test, its machines not joined (two thread groups; joined by b's window they are one, on
# one thread), a VGA on machine a: on the turn runner and on two threads, the same frames and
# states at a time budget, before a's firmware stops (it does not touch the VGA: the frames'
# times and count are compared).
pair() {
    name=$1
    shift
    "$run" -b pair-test --image "a=$pa" --image "b=$pb" --console a/null --console b/null \
        -o a/vga=1 -o a/vga-hz=100000 --max-time 300us --state-digest --video digest "$@" \
        </dev/null >/dev/null 2>"$tmp/$name.err"
    echo $? >"$tmp/$name.rc"
}
pair turn -o join=none
pair thr -o join=none --threads=2 -s
pstate() { grep -E '^uam-run: (a: |b: )?state digest ' "$tmp/$1.err"; }
if [ "$(cat "$tmp/turn.rc")" = "$(cat "$tmp/thr.rc")" ] && line turn | grep -q 'frames' \
    && [ "$(line turn)" = "$(line thr)" ] && [ -n "$(pstate turn)" ] \
    && [ "$(pstate turn)" = "$(pstate thr)" ] \
    && grep -q '^stats: threads: workers=2 ' "$tmp/thr.err"; then
    ok "pair-test: the turn runner and --threads, one line: $(line turn)"
else
    fail "pair-test: turn '$(line turn)' exit $(cat "$tmp/turn.rc"), threads '$(line thr)'" \
        "exit $(cat "$tmp/thr.rc")"
    cat "$tmp/turn.err" "$tmp/thr.err"
fi

# Refusals: exit 2, the reason named.
refuse() {
    what=$1
    pattern=$2
    shift 2
    "$run" -b rv32-test --console null --max-time 1ms "$@" "$tmp/dac.bin" </dev/null \
        >/dev/null 2>"$tmp/refuse.err"
    rc=$?
    if [ $rc = 2 ] && grep -q "$pattern" "$tmp/refuse.err"; then
        ok "refused: $what"
    else
        fail "$what: exit $rc, want 2 with '$pattern'"
        cat "$tmp/refuse.err"
    fi
}
refuse "a board with no presenter" "board 'rv32-test' offers no video stream" --video digest
refuse "an unknown sink" "unknown video sink 'screen'" -o vga=1 --video screen
refuse "fuzzing" "video does not combine with fuzzing" -o vga=1 --video digest \
    --fuzz-begin 0x80000000 --fuzz-input uart0 --fuzz-replay /dev/null
refuse "a bad frame rate" "bad -o vga-hz=0" -o vga=1 -o vga-hz=0 --video digest
"$run" -b pair-test --image "a=$pa" --image "b=$pb" --console a/null --console b/null \
    -o a/vga=1 -o b/vga=1 --max-time 1ms --video digest </dev/null >/dev/null 2>"$tmp/two.err"
rc=$?
if [ $rc != 0 ] && grep -q "is taken by vga-presenter already" "$tmp/two.err"; then
    ok "refused: two presenters on one stream"
else
    fail "two presenters on one stream: exit $rc"
    cat "$tmp/two.err"
fi
"$run" --help 2>&1 | grep -q -- '--video SINK' || fail "--help names --video"
exit $bad
