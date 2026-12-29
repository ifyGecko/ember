#!/bin/sh
# view.sh - uam-gfx-view (docs/gfx-view.md) against the reference rasteriser, without a display.
#
# The scenes of gfx_view_scenes, every frame held against the reference's within that scene's tolerance:
# what is measured on a software driver, doubled or more. A component is within it, too, when it is one
# step of the surface's own away (--compare).
# Bytes that are no stream, or a bad one (test_gfx_view_hostile). Then, with a runner and gfxtest.elf: the
# guest's stream from a file, and live through a pipe, with the guest's output and state those of a run
# without a viewer, also when the viewer leaves; its pictures. The exit statuses.
#
#   view.sh UAM_GFX_VIEW UAM_GFX_REPLAY SCENES HOSTILE [UAM_TEST_RUN GFXTEST.ELF]
# Exit: 77 this machine gives no OpenGL 4.5 without a display.
set -u
view=$1
replay=$2
scenes=$3
hostile=$4
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
bad=0
fail() { echo "FAIL: $*"; bad=1; }
ok() { echo "ok: $*"; }

"$view" --info --headless >"$tmp/info" 2>&1
case $? in
0) sed 's/^/with: /' "$tmp/info" ;;
4) echo "skipped: $(cat "$tmp/info")"; exit 77 ;;
*) fail "--info: $(cat "$tmp/info")"; exit 1 ;;
esac

# held WHAT STREAM TOLERANCE
held() {
    if "$view" --compare --tolerance "$3" "$2" >"$tmp/held" 2>&1 && ! grep -q 'left out\|cut short' "$tmp/held"; then
        ok "$1: $(tail -1 "$tmp/held")"
    else
        fail "$1:"; grep 'TOO FAR\|view: \|left out' "$tmp/held" | head -20
    fi
}
"$scenes" "$tmp" >/dev/null || fail "scenes"
held targets "$tmp/targets.gfx" 2,1500
held edges "$tmp/edges.gfx" 0,0
held triangles "$tmp/triangles.gfx" 2,3000
held depth "$tmp/depth.gfx" 2,10000
# several blended draws into few bits, each rounded: some pixels are two steps away
held output "$tmp/output.gfx" 3,100000
held "output, all of it" "$tmp/output.gfx" 34,3000
held formats "$tmp/formats.gfx" 0,0
held samples "$tmp/samples.gfx" 2,1000
held aliases "$tmp/aliases.gfx" 2,10000
held programs "$tmp/programs.gfx" 2,10000
held vertices "$tmp/vertices.gfx" 2,2000

"$hostile" "$tmp"/*.gfx >"$tmp/hostile" 2>&1 && ok "$(tail -1 "$tmp/hostile")" || { fail "hostile"; tail -5 "$tmp/hostile"; }

# exits WANT TEXT WHAT ARGS...
exits() {
    want=$1
    text=$2
    what=$3
    shift 3
    "$view" --headless "$@" >"$tmp/x" 2>&1
    rc=$?
    if [ $rc = "$want" ] && grep -q -- "$text" "$tmp/x"; then ok "exit $want: $what"; else
        fail "$what: exit $rc"; cat "$tmp/x"; fi
}
head -c 5000 "$tmp/targets.gfx" >"$tmp/short"
exits 1 "ends early" "a stream that ends early" "$tmp/short"
exits 1 "not a stream" "no stream" "$scenes"
exits 1 "cannot open" "no file" "$tmp/none"
exits 1 "record" "a draw of more than --max-vertices" --max-vertices 3 "$tmp/output.gfx"
exits 2 "usage" "no stream named"
exits 2 "usage" "an unknown option" --window "$tmp/targets.gfx"
exits 3 "TOO FAR" "out of tolerance" --compare --tolerance 0,0 "$tmp/targets.gfx"

# A window on no screen, where the library has one.
SDL_VIDEODRIVER=offscreen "$view" "$tmp/targets.gfx" >"$tmp/window" 2>&1
case $? in
0) grep -q '^36 frames' "$tmp/window" && ok "a window" || fail "window: $(cat "$tmp/window")" ;;
4) echo "no window here: $(cat "$tmp/window")" ;;
*) fail "window: $(cat "$tmp/window")" ;;
esac

[ $# = 6 ] || exit $bad
run=$5
elf=$6
# go NAME ARGS...: a whole run
go() {
    name=$1
    shift
    "$run" -b rv32-gfx-test --state-digest "$@" "$elf" </dev/null >"$tmp/$name.out" 2>"$tmp/$name.err"
    echo $? >"$tmp/$name.rc"
}
same() {        # same NAME: output, state and status of the run without a viewer
    [ "$(cat "$tmp/$1.rc")" = 0 ] && cmp -s "$tmp/none.out" "$tmp/$1.out" \
        && [ "$(grep 'state digest' "$tmp/$1.err")" = "$(grep 'state digest' "$tmp/none.err")" ]
}
mkfifo "$tmp/fifo"
go none
go file --gfx "file:$tmp/toy.gfx"
held "the guest's frames" "$tmp/toy.gfx" 0,0
"$replay" --ppm "$tmp/r" "$tmp/toy.gfx" | sed -n 's/.*digest //p' >"$tmp/digests"
"$view" --compare "$tmp/toy.gfx" | sed -n 's/.*reference \(0x[0-9a-f]*\).*/\1/p' | cmp -s - "$tmp/digests" \
    && ok "held against the frames of uam-gfx-replay" || fail "not uam-gfx-replay's frames"
go only -o gfx=capture --gfx "file:$tmp/only.gfx"
held "a device that draws nothing" "$tmp/only.gfx" 0,0

"$view" --headless --ppm "$tmp/v" "$tmp/fifo" >"$tmp/live" 2>&1 &
pid=$!
go live --gfx "pipe:$tmp/fifo,timeout=60"
wait $pid
rc=$?
"$view" --headless --ppm "$tmp/f" "$tmp/toy.gfx" >/dev/null
n=0
for f in "$tmp"/f0*.ppm; do
    cmp -s "$f" "$tmp/v${f#"$tmp/f"}" && [ "$(wc -c <"$f")" = "$(wc -c <"$tmp/r${f#"$tmp/f"}")" ] && n=$((n + 1))
done
if [ $rc = 0 ] && same live && [ $n = "$(wc -l <"$tmp/digests")" ] && [ $n -ge 3 ]; then
    ok "live: $n pictures, those of the file; the guest does not notice"
else
    fail "live: exit $rc, $n pictures: $(cat "$tmp/live" "$tmp/live.err")"
fi
"$view" --headless --max-vertices 3 "$tmp/fifo" >/dev/null 2>&1 &
pid=$!
go gone --gfx "pipe:$tmp/fifo,timeout=60"
wait $pid
same gone && ok "a viewer that leaves: the guest does not notice" || fail "gone: $(cat "$tmp/gone.err")"
exit $bad
