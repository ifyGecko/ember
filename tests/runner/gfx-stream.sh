#!/bin/sh
# gfx-stream.sh - uam-run --gfx SINK end to end (uam/gfx_sink.h, uam/gfx_stream.h): rv32-gfx-test and
# gfxtest.elf, whose 3D calls leave as a stream, and uam-gfx-replay, which draws it.
#
# The stream is the same bytes on the interpreter and the JIT and in two runs, and the digest sink's
# line too. The guest's output and state are those of a run without one, with every sink, with a
# reader that is slow, and with one that leaves. The replay shows the pictures the guest presents,
# those the scan-out presenter shows. A run cut by a snapshot and run on in another process gives two
# streams with the uncut run's frames between them. A recording made with a stream replays without
# one, and the other way round. -o gfx=capture: the replay shows the same pictures though the guest's
# memory has none. The refusals.
#
#   gfx-stream.sh UAM_TEST_RUN UAM_GFX_REPLAY GFXTEST.ELF
set -u
run=$1
replay=$2
elf=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
bad=0
fail() { echo "FAIL: $*"; bad=1; }
ok() { echo "ok: $*"; }

# go NAME ARGS...: a whole run; NAME.out the guest's output, NAME.err the runner's lines
go() {
    name=$1
    shift
    "$run" -b rv32-gfx-test --state-digest "$@" </dev/null >"$tmp/$name.out" 2>"$tmp/$name.err"
    echo $? >"$tmp/$name.rc"
}
line() { grep '^uam-run: gfx: ' "$tmp/$1.err"; }
state() { sed -n 's/^uam-run: state digest //p' "$tmp/$1.err"; }
# frames NAME...: the frames of the streams, one after the other: time and digest, no number
frames() {
    for s in "$@"; do
        "$replay" "$tmp/$s.gfx" >"$tmp/$s.txt" 2>"$tmp/$s.why" || { echo "refused $s"; cat "$tmp/$s.why"; }
        sed -n 's/^frame [0-9]*: //p' "$tmp/$s.txt"
    done
}

mkfifo "$tmp/slow.fifo" "$tmp/gone.fifo"
{ sleep 1; while dd bs=700 count=1 2>/dev/null | grep -q .; do sleep 0.05; done; } <"$tmp/slow.fifo" &
dd bs=100 count=1 <"$tmp/gone.fifo" >/dev/null 2>&1 &
go none "$elf"
go dig --gfx digest "$elf"
go dig2 --gfx digest "$elf"
go digj --gfx digest --jit "$elf"
go file --gfx "file:$tmp/file.gfx" "$elf"
go filej --gfx "file:$tmp/filej.gfx" --jit "$elf"
go slow --gfx "pipe:$tmp/slow.fifo,timeout=60" "$elf"
go gone --gfx "pipe:$tmp/gone.fifo,timeout=60" "$elf"
wait
same=1
for n in none dig dig2 digj file filej slow gone; do
    [ "$(cat "$tmp/$n.rc")" = 0 ] && cmp -s "$tmp/none.out" "$tmp/$n.out" \
        && [ -n "$(state none)" ] && [ "$(state $n)" = "$(state none)" ] \
        || { same=0; fail "$n: exit $(cat "$tmp/$n.rc"), state '$(state $n)', want '$(state none)'"; cat "$tmp/$n.err"; }
done
[ $same = 1 ] && ok "one output and state with any sink, any reader, none ($(state none))"
if line dig | grep -q 'gfx: [0-9]* bytes, digest 0x[0-9a-f]\{16\}$' \
    && [ "$(line dig)" = "$(line dig2)" ] && [ "$(line dig)" = "$(line digj)" ] \
    && cmp -s "$tmp/file.gfx" "$tmp/filej.gfx"; then
    ok "one stream on both backends: $(line dig)"
else
    fail "streams: '$(line dig)', '$(line dig2)', JIT '$(line digj)'; $(cmp "$tmp/file.gfx" "$tmp/filej.gfx" 2>&1)"
fi

# The pictures: those the presenter shows, without the ones it shows twice.
go shown -o gfx-hz=20000 --video "file:$tmp/v-" "$elf"
"$replay" --ppm "$tmp/r-" "$tmp/file.gfx" >"$tmp/replay.txt" 2>&1 || fail "replay: $(cat "$tmp/replay.txt")"
for f in "$tmp"/v-*.ppm; do cksum <"$f"; done | uniq >"$tmp/shown"
for f in "$tmp"/r-*.ppm; do cksum <"$f"; done >"$tmp/drawn"
# what is on the screen at first is no frame of the guest's
if [ "$(wc -l <"$tmp/drawn")" -ge 3 ] && [ "$(tail -n "$(wc -l <"$tmp/drawn")" "$tmp/shown")" = "$(cat "$tmp/drawn")" ]; then
    ok "the replay's $(wc -l <"$tmp/drawn") pictures are those the machine shows"
else
    fail "pictures: shown"; cat "$tmp/shown"; echo drawn; cat "$tmp/drawn"
fi

# Cut by a snapshot.
frames file >"$tmp/uncut"
total=$("$run" -b rv32-gfx-test -d "$elf" </dev/null 2>&1 >/dev/null \
    | sed -n 's/.*after \([0-9]*\) instructions.*/\1/p' | head -1)
[ -n "$total" ] || { fail "no instruction count"; total=100000; }
for part in 23 47 61 80; do
    at=$((total * part / 100))
    go c1 --gfx "file:$tmp/c1.gfx" -n $at --save-snapshot "$tmp/c.snap" "$elf"
    go c2 --gfx "file:$tmp/c2.gfx" --load-snapshot "$tmp/c.snap"
    frames c1 c2 >"$tmp/cut"
    if cmp -s "$tmp/uncut" "$tmp/cut" && [ "$(state c2)" = "$(state none)" ]; then
        ok "cut at $part %: two streams with the uncut run's frames"
    else
        fail "cut at $part %"; diff "$tmp/uncut" "$tmp/cut"
    fi
done

# Recorded with a stream, replayed without and with; recorded without, replayed with.
go rec --gfx digest --record "$tmp/r.log" "$elf"
go rec0 --record "$tmp/r0.log" "$elf"
go rep --replay "$tmp/r.log" "$elf"
go rep1 --gfx digest --replay "$tmp/r.log" "$elf"
go rep2 --gfx digest --jit --replay "$tmp/r0.log" "$elf"
if [ "$(state rep)" = "$(state none)" ] && [ "$(state rep1)" = "$(state none)" ] \
    && [ "$(state rep2)" = "$(state none)" ] && [ "$(line rep1)" = "$(line dig)" ] \
    && [ "$(line rep2)" = "$(line dig)" ] && cmp -s "$tmp/r.log" "$tmp/r0.log" \
    && grep -q "state digest agrees" "$tmp/rep.err" && grep -q "state digest agrees" "$tmp/rep2.err"; then
    ok "a recording is the same with a stream, and replays with or without one"
else
    fail "recordings:"; cat "$tmp/rec.err" "$tmp/rep.err" "$tmp/rep1.err" "$tmp/rep2.err"
fi

# A device that draws nothing.
go only -o gfx=capture --gfx "file:$tmp/only.gfx" "$elf"
go only0 -o gfx=capture "$elf"
frames only | sed 's/^time [0-9]*, //' >"$tmp/only.frames"
sed 's/^time [0-9]*, //' "$tmp/uncut" >"$tmp/uncut.frames"
if cmp -s "$tmp/only.frames" "$tmp/uncut.frames" && grep -q 'from a run that drew nothing' "$tmp/only.txt" \
    && [ "$(state only)" = "$(state only0)" ] && [ "$(state only)" != "$(state none)" ]; then
    ok "-o gfx=capture: the reader's pictures are the reference's"
else
    fail "-o gfx=capture:"; diff "$tmp/only.frames" "$tmp/uncut.frames"; cat "$tmp/only.err"
fi
go cross --load-snapshot "$tmp/c.snap" -o gfx=capture
[ "$(cat "$tmp/cross.rc")" != 0 ] && ok "a snapshot of the other device is refused" \
    || fail "-o gfx=capture took a snapshot of a device that draws"

# Refusals.
refused() {     # refused WHAT TEXT ARGS...
    what=$1
    text=$2
    shift 2
    "$run" "$@" "$elf" </dev/null >/dev/null 2>"$tmp/err"
    rc=$?
    if [ $rc = 2 ] && grep -q -- "$text" "$tmp/err"; then ok "refused: $what"; else
        fail "$what: exit $rc"; cat "$tmp/err"; fi
}
refused "a board with no 3D device" "offers no 3D calls" -b rv32-ref --gfx digest
refused "an unknown sink" "unknown sink 'window'" -b rv32-gfx-test --gfx window
refused "a pipe that is none" "not a FIFO" -b rv32-gfx-test --gfx "pipe:$tmp/none.out"
refused "a pipe nobody reads" "no reader came" -b rv32-gfx-test --gfx "pipe:$tmp/gone.fifo,timeout=1"
refused "fuzzing" "does not combine with fuzzing" -b rv32-gfx-test --gfx digest \
    --fuzz-begin sym:work --fuzz-replay "$tmp/none.out" --fuzz-input mem:0x80f00000,max=4
refused "a bad -o gfx" "draw or capture" -b rv32-gfx-test -o gfx=both

# The replay's own.
head -c 3000 "$tmp/file.gfx" >"$tmp/short.gfx"
"$replay" "$tmp/short.gfx" >/dev/null 2>"$tmp/err"
[ $? = 1 ] && grep -q "ends early" "$tmp/err" && ok "replay: a stream that ends early" || fail "short: $(cat "$tmp/err")"
"$replay" "$elf" >/dev/null 2>"$tmp/err"
[ $? = 1 ] && grep -q "not a stream of 3D calls" "$tmp/err" && ok "replay: no stream" || fail "elf: $(cat "$tmp/err")"
"$replay" - <"$tmp/file.gfx" >"$tmp/stdin.txt" 2>&1 && cmp -s "$tmp/stdin.txt" "$tmp/file.txt" \
    && ok "replay: from stdin" || fail "stdin: $(cat "$tmp/stdin.txt")"
"$replay" >/dev/null 2>&1
[ $? = 2 ] && ok "replay: usage" || fail "usage"
exit $bad
