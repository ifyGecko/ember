#!/bin/sh
# audio-run.sh - uam-run --audio SINK end to end (REDESIGN 23.9, 23.10, stage B4), on rv32-test
# with -o tone=1 (the sample-generating test device, tests/boards/tone.c) and a guest that
# starts it and waits (wfi): the digest line the same in two runs, and in a run recorded and
# its replay; the guest's state digest the same with a digest, a WAV, a pipe sink and none;
# the WAV file a right header for its samples (16-bit mono at 44100); a run cut by a
# snapshot and run on from it ends in the uncut run's state, its two WAV files hold the
# uncut run's samples between them, and with a digest sink in both it ends with the uncut
# run's digest line (the chain in the snapshot); the pipe sink's chunks; the refusals (a board with no
# device to take /audio, an unknown sink, fuzzing).
#
#   audio-run.sh UAM_TEST_RUN
set -u
run=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# lui t0, 0x10020; li t1, 1; sw t1, 0(t0); 1: wfi; j 1b   (the tone device's CTRL = 1)
printf '\267\002\002\020\023\003\020\000\043\240\142\000\163\000\120\020\157\360\337\377' \
    > "$tmp/tone.bin"
bad=0
fail() { echo "FAIL: $*"; bad=1; }
ok() { echo "ok: $*"; }

# go NAME ARGS...: run the tone guest for 100 ms of virtual time with --state-digest;
# $tmp/NAME.err holds its stderr, $tmp/NAME.rc its exit status.
go() {
    name=$1
    shift
    "$run" -b rv32-test --console null -o tone=1 --max-time 100ms --state-digest "$@" \
        "$tmp/tone.bin" </dev/null >"$tmp/$name.out" 2>"$tmp/$name.err"
    echo $? >"$tmp/$name.rc"
}
line() { grep '^uam-run: audio: ' "$tmp/$1.err"; }
state() { sed -n 's/^uam-run: state digest //p' "$tmp/$1.err"; }

go none
go d1 --audio digest
go d2 --audio digest
go wav --audio "wav:$tmp/a.wav"
go pipe --audio "pipe:$tmp/a.raw"
for n in none d1 d2 wav pipe; do
    rc=$(cat "$tmp/$n.rc")
    [ "$rc" = 124 ] || fail "$n: exit $rc, want 124 (the time limit)"
done
want='uam-run: audio: 18 chunks, 4608 sample frames, digest 0x[0-9a-f]\{16\}$'
if line d1 | grep -q "$want" && [ "$(line d1)" = "$(line d2)" ]; then
    ok "digest: two runs, one line: $(line d1)"
else
    fail "digest: '$(line d1)' and '$(line d2)'"
fi
s=$(state none)
if [ -n "$s" ] && [ "$(state d1)" = "$s" ] && [ "$(state wav)" = "$s" ] \
    && [ "$(state pipe)" = "$s" ]; then
    ok "the state digest the same with a digest, WAV or pipe sink and with none ($s)"
else
    fail "state digests: none $s, digest $(state d1), wav $(state wav), pipe $(state pipe)"
fi
line wav >/dev/null && fail "a WAV sink prints no digest line"

# The WAV file: "RIFF", 36 + data, "WAVE", PCM mono 44100 16-bit, data = 4608 frames * 2.
size=$(wc -c <"$tmp/a.wav")
hdr=$(od -An -v -tx1 -N44 "$tmp/a.wav" | tr -d ' \n')
want_hdr=524946462424000057415645666d7420100000000100010044ac000088580100020010006461746100240000
if [ "$size" = $((44 + 9216)) ] && [ "$hdr" = "$want_hdr" ]; then
    ok "wav: $size bytes, the header right"
else
    fail "wav: $size bytes, header $hdr (want $want_hdr)"
fi

# The pipe sink to a file: the first chunk's header (chunk 0 at time 3, the guest's store to
# CTRL being its third instruction; 44100 Hz, mono, 256 frames, 512 bytes), 18 chunks of 40 +
# 512 bytes.
size=$(wc -c <"$tmp/a.raw")
hdr=$(od -An -v -tx1 -N40 "$tmp/a.raw" | tr -d ' \n')
want_hdr=55414d41010000000300000000000000000000000000000044ac0000010000000001000000020000
if [ "$size" = $((18 * 552)) ] && [ "$hdr" = "$want_hdr" ]; then
    ok "pipe: $size bytes, the first header right"
else
    fail "pipe: $size bytes, header $hdr (want $want_hdr)"
fi

# Cut by a snapshot at 50 ms and run on from it for 50 ms: the uncut run's state, and the
# two WAV files' samples are the uncut file's.
"$run" -b rv32-test --console null -o tone=1 --max-time 50ms --audio "wav:$tmp/p1.wav" \
    --save-snapshot "$tmp/cut.snap" "$tmp/tone.bin" </dev/null >/dev/null 2>"$tmp/cut1.err"
go cut2 --max-time 50ms --load-snapshot "$tmp/cut.snap" --audio "wav:$tmp/p2.wav"
tail -c +45 "$tmp/p1.wav" >"$tmp/joined"
tail -c +45 "$tmp/p2.wav" >>"$tmp/joined"
tail -c +45 "$tmp/a.wav" >"$tmp/whole"
if [ "$(state cut2)" = "$s" ] && cmp -s "$tmp/joined" "$tmp/whole"; then
    ok "cut by a snapshot: the same state, the same samples"
else
    fail "cut by a snapshot: state $(state cut2) (want $s), samples:" \
        "$(cmp "$tmp/joined" "$tmp/whole" 2>&1)"
    cat "$tmp/cut1.err" "$tmp/cut2.err"
fi

# The same cut with a digest sink in both runs: the run on ends with the uncut run's line.
"$run" -b rv32-test --console null -o tone=1 --max-time 50ms --audio digest \
    --save-snapshot "$tmp/dcut.snap" "$tmp/tone.bin" </dev/null >/dev/null 2>"$tmp/dcut1.err"
go dcut2 --max-time 50ms --load-snapshot "$tmp/dcut.snap" --audio digest
if [ "$(state dcut2)" = "$s" ] && [ "$(line dcut2)" = "$(line d1)" ]; then
    ok "cut by a snapshot, a digest sink in both: the uncut run's line and state"
else
    fail "cut by a snapshot, a digest sink: '$(line dcut2)' (want '$(line d1)'), state" \
        "$(state dcut2) (want $s)"
    cat "$tmp/dcut1.err" "$tmp/dcut2.err"
fi

# Recorded and replayed: the same audio.
go rec --audio digest --record "$tmp/r.log"
"$run" -b rv32-test --console null -o tone=1 --audio digest --replay "$tmp/r.log" \
    "$tmp/tone.bin" </dev/null >/dev/null 2>"$tmp/rep.err"
rep=$(grep '^uam-run: audio: ' "$tmp/rep.err")
if [ "$(line rec)" = "$(line d1)" ] && [ "$rep" = "$(line d1)" ] && grep -q 'agrees' "$tmp/rep.err"
then
    ok "recorded and replayed: the same audio"
else
    fail "record/replay: '$(line rec)', '$rep'"
    cat "$tmp/rep.err"
fi

# Refusals: exit 2, the reason named.
refuse() {
    what=$1
    pattern=$2
    shift 2
    "$run" -b rv32-test --console null --max-time 1ms "$@" "$tmp/tone.bin" </dev/null \
        >/dev/null 2>"$tmp/refuse.err"
    rc=$?
    if [ $rc = 2 ] && grep -q "$pattern" "$tmp/refuse.err"; then
        ok "refused: $what"
    else
        fail "$what: exit $rc, want 2 with '$pattern'"
        cat "$tmp/refuse.err"
    fi
}
refuse "a board with no audio" "board 'rv32-test' offers no audio stream" --audio digest
refuse "an unknown sink" "unknown audio sink 'speaker'" -o tone=1 --audio speaker
refuse "fuzzing" "audio does not combine with fuzzing" -o tone=1 --audio digest \
    --fuzz-begin 0x80000000 --fuzz-input uart0 --fuzz-replay /dev/null
"$run" --help 2>&1 | grep -q -- '--audio SINK' || fail "--help names --audio"
exit $bad
