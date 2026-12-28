#!/bin/sh
# gfx-run.sh - a guest drawing with a 3D device, end to end: rv32-gfx-test (boards/gfx_test.c:
# gfxtoy over the 3D library, uam/gfx.h, and the scan-out presenter, uam/dev/scanout.h) and
# gfxtest.elf, which draws a shaded, textured triangle in front of a plain one in three frames.
#
# Headless: the guest's own hashes of its frame buffers are the golden ones (GOLDEN below), on the
# interpreter and the JIT, and so is the picture the presenter shows last. The state digest is the
# same with a digest or a file sink, at another frame rate and with none. A run cut by a snapshot
# in the middle of a frame, at several points, ends in the uncut run's state, output, frames and
# digest line. A recording replays to its state and to every frame's digest.
#
#   gfx-run.sh UAM_TEST_RUN GFXTEST.ELF GOLDEN
#
# GOLDEN: the guest's output, then "picture CKSUM BYTES" of the last PPM (cksum). With
# UAM_GFX_WRITE_GOLDEN=1 the file is written instead of compared.
set -u
run=$1
elf=$2
golden=$3
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
bad=0
fail() { echo "FAIL: $*"; bad=1; }
ok() { echo "ok: $*"; }

hz=20000
# go NAME ARGS...: a whole run; NAME.out the guest's output, NAME.err the runner's lines
go() {
    name=$1
    shift
    "$run" -b rv32-gfx-test --state-digest "$@" </dev/null >"$tmp/$name.out" 2>"$tmp/$name.err"
    echo $? >"$tmp/$name.rc"
}
line() { grep '^uam-run: video: ' "$tmp/$1.err"; }
state() { sed -n 's/^uam-run: state digest //p' "$tmp/$1.err"; }
last() { ls "$tmp/$1"*.ppm | tail -1; }

go none "$elf"
go jit --jit "$elf"
go dig -o gfx-hz=$hz --video digest "$elf"
go digj -o gfx-hz=$hz --video digest --jit "$elf"
go slow -o gfx-hz=3000 --video digest "$elf"
go file -o gfx-hz=$hz --video "file:$tmp/f-" "$elf"
go filej -o gfx-hz=$hz --video "file:$tmp/j-" --jit "$elf"
for n in none jit dig digj slow file filej; do
    [ "$(cat "$tmp/$n.rc")" = 0 ] || { fail "$n: exit $(cat "$tmp/$n.rc")"; cat "$tmp/$n.out" "$tmp/$n.err"; }
done

{ tr -d '\r' <"$tmp/none.out"; echo "picture $(cksum <"$(last f-)")"; } >"$tmp/golden"
if [ "${UAM_GFX_WRITE_GOLDEN:-}" = 1 ]; then
    cp "$tmp/golden" "$golden"
fi
if cmp -s "$tmp/golden" "$golden"; then
    ok "the golden frames: $(tail -1 "$golden")"
else
    fail "not the golden frames:"
    diff "$golden" "$tmp/golden"
fi
same=1
for n in jit dig digj slow file filej; do
    cmp -s "$tmp/none.out" "$tmp/$n.out" || { same=0; fail "$n: another output"; }
    [ -n "$(state none)" ] && [ "$(state $n)" = "$(state none)" ] \
        || { same=0; fail "$n: state '$(state $n)', want '$(state none)'"; }
done
[ $same = 1 ] && ok "one output and state: both backends, any sink, any rate, none ($(state none))"
if [ -n "$(line dig)" ] && [ "$(line dig)" = "$(line digj)" ]; then
    ok "one digest line on both backends: $(line dig)"
else
    fail "digest lines: '$(line dig)', JIT '$(line digj)'"
fi
cat "$tmp"/f-*.ppm >"$tmp/whole"
cat "$tmp"/j-*.ppm >"$tmp/wholej"
pictures=$(for f in "$tmp"/f-*.ppm; do cksum <"$f"; done | sort -u | wc -l)
if cmp -s "$tmp/whole" "$tmp/wholej" && [ "$pictures" -ge 3 ]; then
    ok "the same $(ls "$tmp"/f-*.ppm | wc -l) frames on both backends, $pictures pictures"
else
    fail "frames: $pictures pictures; $(cmp "$tmp/whole" "$tmp/wholej" 2>&1)"
fi

# Cut at a fraction of the run's instructions, by a snapshot in another process.
total=$("$run" -b rv32-gfx-test -d "$elf" </dev/null 2>&1 >/dev/null \
    | sed -n 's/.*after \([0-9]*\) instructions.*/\1/p' | head -1)
[ -n "$total" ] || { fail "no instruction count"; total=100000; }
for part in 11 37 52 68 90; do
    at=$((total * part / 100))
    "$run" -b rv32-gfx-test -o gfx-hz=$hz --video digest -n $at --save-snapshot "$tmp/c.snap" \
        "$elf" </dev/null >"$tmp/c1.out" 2>"$tmp/c1.err"
    go c2 -o gfx-hz=$hz --video digest --load-snapshot "$tmp/c.snap"
    go c3 -o gfx-hz=$hz --video digest --jit --load-snapshot "$tmp/c.snap"
    cat "$tmp/c1.out" "$tmp/c2.out" >"$tmp/c12.out"
    if [ "$(state c2)" = "$(state none)" ] && [ "$(state c3)" = "$(state none)" ] \
        && [ "$(line c2)" = "$(line dig)" ] && [ "$(line c3)" = "$(line dig)" ] \
        && cmp -s "$tmp/c12.out" "$tmp/none.out"; then
        ok "cut at $part %: the uncut run's state, output and digest line"
    else
        fail "cut at $part % ($at): state $(state c2) / $(state c3), '$(line c2)' / '$(line c3)'"
        cat "$tmp/c1.err" "$tmp/c2.err"
    fi
done

# Recorded, and replayed on both backends, every frame's digest compared.
go rec -o gfx-hz=$hz --video digest --record "$tmp/r.log" "$elf"
for b in "" --jit; do
    go rep $b -o gfx-hz=$hz --video digest --replay "$tmp/r.log" --replay-media "$elf"
    if grep -q "state digest agrees, and every media digest" "$tmp/rep.err" \
        && [ "$(state rep)" = "$(state none)" ] && [ "$(line rep)" = "$(line dig)" ]; then
        ok "a recording replays${b:+ on the JIT}: its state and every frame"
    else
        fail "replay $b:"
        cat "$tmp/rec.err" "$tmp/rep.err"
    fi
done

"$run" -b rv32-gfx-test -o gfx-hz=0 "$elf" </dev/null >/dev/null 2>"$tmp/err"
rc=$?
if [ $rc = 2 ] && grep -q "bad -o gfx-hz=0" "$tmp/err"; then
    ok "refused: a bad frame rate"
else
    fail "a bad frame rate: exit $rc"
    cat "$tmp/err"
fi
exit $bad
