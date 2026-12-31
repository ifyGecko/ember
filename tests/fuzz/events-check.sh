#!/bin/sh
# events-check.sh UAM_TEST_RUN EVENTTEST_ELF FUZZPAIR-B_ELF - uam-run's fuzz route
# events:/STREAM[,every=TICKS] (REDESIGN 26.6, stage S9), on rv32-test with an 8042 at
# 0x10030000 (-o kbd=1) and tests/firmware/eventtest.c.
#
#   replay       inputs written out here (docs/fuzz-formats.md "Event inputs") and random ones, all
#                in one run: each one's line is the one it has in a run of its own, twice, on
#                the interpreter and the JIT, at the begin and spaced; the planted crashes, an
#                empty input, one byte, more than fit;
#   repeat       one input among many that leave events behind: always the same line;
#   snapshot     --fuzz-snapshot saves the begin, a second run starts from it, the same lines;
#   world        machine a of pair-test takes the stream and is under test beside b;
#   campaign     ember's brain, its trim and compare stages with it, finds the key sequence
#                and the button under the shift key from seeds holding neither; each saved
#                crash replays as the crash it was saved as;
#   refusals     no such stream, a script's, a machine that does not take it, a bad spacing,
#                recording, a monitor, threads.
set -eu
run=$1
elf=$2
fb=$3
here=$(dirname "$0")
tmp=$(mktemp -d)
brain_pid=
trap '[ -z "$brain_pid" ] || kill "$brain_pid" 2> /dev/null || true; rm -rf "$tmp"' EXIT
fail=0
bad() {
    echo "events-check: $*" >&2
    fail=1
}

python3 - "$tmp" << 'EOF'
import os, random, struct, sys
tmp = sys.argv[1]
KEY, BUTTON, MOTION, AXIS = range(1, 5)       # byte 1 of a record: the stream's own kinds
U, A, M, SHIFT = 21, 1, 13, 54                # ember's key codes (uam/input.h)

def ev(kind, code, value, device=0):
    return struct.pack("<BBHi", device, kind, code, value)

def put(where, name, data):
    os.makedirs(os.path.join(tmp, where), exist_ok=True)
    with open(os.path.join(tmp, where, name), "wb") as f:
        f.write(data)

tap = lambda k: ev(KEY, k, 1) + ev(KEY, k, 0)
word = ev(KEY, U, 1) + ev(KEY, A, 1) + ev(KEY, M, 1)
put("in", "01-empty", b"")
put("in", "02-byte", b"\x01")
put("in", "03-word", word)
put("in", "04-word-other-bytes",              # the same events, written otherwise
    ev(KEY + 4, U, 3) + ev(KEY + 248, A, -1) + ev(KEY + 8, M, 0x101)[:5])
put("in", "05-shift-button", ev(KEY, SHIFT, 1) + ev(BUTTON, 0, 1))
put("in", "06-order", ev(KEY, A, 1) + ev(KEY, U, 1) + ev(KEY, M, 1))
put("in", "07-other-device", ev(KEY, U, 1, 1) + ev(KEY, A, 1, 1) + ev(KEY, M, 1, 1))
put("in", "08-long", tap(A) * 100)
put("in", "09-motion", ev(MOTION, 0, -2**31) + ev(MOTION, 1, 2**31 - 1) + ev(AXIS, 65535, 5))
put("in", "10-huge", tap(A) * 20000)
rnd = random.Random(5)
for i in range(30):
    put("in", "r%02d" % i, bytes(rnd.choice((0, 0, 1, rnd.randrange(256))) for _ in range(rnd.randrange(200))))
for i in range(300):
    put("rep", "%03d" % i, tap(A) * 60 if i % 2 == 0 else ev(KEY, SHIFT, 1) + tap(M) + ev(MOTION, 0, 9))
put("seeds", "a", tap(M) + tap(A))
put("seeds", "b", tap(U) + ev(KEY, SHIFT, 1) + ev(KEY, SHIFT, 0) + ev(BUTTON, 0, 1) + ev(BUTTON, 0, 0))
put("script", "keys", b"wait 5\npress a\n")
EOF

board="-b rv32-test -o kbd=1 --console null"
target="--input tool --fuzz-begin event_iteration --fuzz-crash-pc event_panic"
lines() { sed -n "s|^replay: [^:]*/\([^:/]*\): |\1: |p" "$1"; }

# ---- replay ------------------------------------------------------------------------------
for route in events:/input events:/input,every=1 events:/input,every=90 events:/input,every=1000000; do
    for bk in interp jit; do
        flag=
        [ $bk = jit ] && flag=--jit
        for k in 1 2; do
            # shellcheck disable=SC2086
            "$run" $board $target $flag --fuzz-input $route --fuzz-replay "$tmp/in" --cov-out "$tmp/map.$bk.$k" \
                "$elf" > "$tmp/all.$bk.$k" 2>&1 || true
        done
        cmp -s "$tmp/all.$bk.1" "$tmp/all.$bk.2" && cmp -s "$tmp/map.$bk.1" "$tmp/map.$bk.2" \
            || bad "$route, $bk: two replays differ"
    done
    cmp -s "$tmp/all.interp.1" "$tmp/all.jit.1" && cmp -s "$tmp/map.interp.1" "$tmp/map.jit.1" \
        || bad "$route: the interpreter and the JIT differ"
    lines "$tmp/all.interp.1" > "$tmp/lines"
    [ "$(wc -l < "$tmp/lines")" = 40 ] || { bad "$route: not a line for each input"; cat "$tmp/all.interp.1" >&2; }
    for f in "$tmp/in/0"* "$tmp/in/1"* "$tmp/in/r07"; do
        n=$(basename "$f")
        # shellcheck disable=SC2086
        "$run" $board $target --fuzz-input $route --fuzz-replay "$f" "$elf" > "$tmp/one" 2>&1 || true
        [ "$(lines "$tmp/one")" = "$(grep "^$n: " "$tmp/lines")" ] \
            || bad "$route: $n alone: $(lines "$tmp/one"); among others: $(grep "^$n: " "$tmp/lines")"
    done
    verdict() { sed -n "s/^$1: \([a-z-]*\).*/\1/p" "$tmp/lines"; }
    want="ok ok crash-fault crash-fault crash-oracle ok ok ok ok ok"
    case $route in
    events:/input) want="ok ok crash-fault crash-fault crash-oracle ok ok ok ok rejected" ;;
    *every=1000000) want="ok ok ok ok ok ok ok ok ok ok" ;;
    esac
    got=$(for i in 01-empty 02-byte 03-word 04-word-other-bytes 05-shift-button 06-order \
        07-other-device 08-long 09-motion 10-huge; do verdict $i; done | tr '\n' ' ')
    [ "$got" = "$want " ] || bad "$route: verdicts $got, expected $want"
    [ "$(sed -n 's/^03-word: //p' "$tmp/lines")" = "$(sed -n 's/^04-word-other-bytes: //p' "$tmp/lines")" ] \
        || bad "$route: the same events written otherwise end otherwise"
done

# ---- repeat ------------------------------------------------------------------------------
for flag in "" --jit; do
    # shellcheck disable=SC2086
    "$run" $board $target $flag --fuzz-input events:/input,every=70 --fuzz-replay "$tmp/rep" "$elf" \
        > "$tmp/rep.out" 2>&1 || bad "repeat: exit $?"
    n=$(lines "$tmp/rep.out" | sed 's/^[^:]*: //' | sort | uniq -c | awk '{ print $1 }' | tr '\n' ' ')
    [ "$n" = "150 150 " ] || { bad "repeat: 300 replays of two inputs end in other ways ($n)"; }
done

# ---- --fuzz-snapshot, groupings ------------------------------------------------------------
for k in 1 2; do
    # shellcheck disable=SC2086
    "$run" $board $target --fuzz-input events:/input,every=90 --fuzz-snapshot "$tmp/snap" \
        --fuzz-replay "$tmp/in" "$elf" > "$tmp/snap.$k" 2>&1 || true
done
grep -q 'starting from the begin snapshot' "$tmp/snap.2" || bad "--fuzz-snapshot: the second run booted"
lines "$tmp/snap.1" > "$tmp/snap.1l"
lines "$tmp/snap.2" > "$tmp/snap.2l"
[ -s "$tmp/snap.1l" ] && cmp -s "$tmp/snap.1l" "$tmp/snap.2l" || bad "--fuzz-snapshot: other lines"

# ---- a board of two machines ---------------------------------------------------------------
pair="-b pair-test -o a/kbd=1 --image a=$elf --image b=$fb --input tool -n 1000000"
for by in isa hart shared; do
    for flag in "" --jit; do
        for k in 1 2; do
            # shellcheck disable=SC2086
            "$run" $pair $flag --fuzz-begin event_iteration,hart=a/hart0 --fuzz-crash-pc event_panic \
                --cov-by $by --fuzz-input events:/input,every=90 --fuzz-replay "$tmp/in" \
                > "$tmp/pair.$k" 2>&1 || true
        done
        cmp -s "$tmp/pair.1" "$tmp/pair.2" || bad "two machines, --cov-by $by $flag: two replays differ"
        lines "$tmp/pair.1" | sed 's/ insns=.*//' > "$tmp/pair.v"
        sed 's/ insns=.*//' "$tmp/snap.1l" | cmp -s - "$tmp/pair.v" \
            || { bad "two machines, --cov-by $by $flag: other verdicts than on one"; cat "$tmp/pair.1" >&2; }
    done
done

# ---- a campaign ------------------------------------------------------------------------------
port=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
python3 "$here/../../fuzz/tools/fuzz_brain.py" --listen "127.0.0.1:$port" --seeds "$tmp/seeds" \
    --out "$tmp/camp" --iters 20000 --seed-rng 5 --accept-timeout 300 --quiet > "$tmp/brain.log" 2>&1 &
brain_pid=$!
rc=0
# shellcheck disable=SC2086
"$run" $board $target --jit --fuzz-input events:/input,every=90 --fuzz-net "127.0.0.1:$port" "$elf" \
    < /dev/null > "$tmp/camp.log" 2>&1 || rc=$?
brc=0
wait "$brain_pid" || brc=$?
brain_pid=
[ $rc -eq 0 ] && [ $brc -eq 0 ] || { bad "campaign: uam-run exit $rc, brain exit $brc"; tail -n 5 "$tmp/camp.log" "$tmp/brain.log" >&2; }
for reason in FAULT:20 ORACLE:21; do
    n=0
    for info in $(grep -l "^reason_name=${reason%:*}\$" "$tmp/camp/crashes"/*.info 2> /dev/null); do
        n=$((n + 1))
        rc=0
        # shellcheck disable=SC2086
        "$run" $board $target --fuzz-input events:/input,every=90 --fuzz-replay "${info%.info}" "$elf" \
            > "$tmp/one" 2>&1 || rc=$?
        [ $rc -eq "${reason#*:}" ] || bad "campaign: a saved crash (${reason%:*}) replays with exit $rc"
        pc=$(sed -n 's/.* pc=\(0x[0-9a-f]*\).*/\1/p' "$tmp/one" | head -n 1)
        [ "$(sed -n 's/^status=//p' "$info")" = "$((${pc:-0}))" ] \
            || bad "campaign: a saved crash replays at $pc: $(grep '^status' "$info")"
    done
    [ $n -gt 0 ] || { bad "campaign: ${reason%:*} not found"; tail -n 5 "$tmp/brain.log" >&2; }
done

# ---- refusals ----------------------------------------------------------------------------------
refuse() {
    want=$1
    shift
    rc=0
    "$run" "$@" > "$tmp/ref.out" 2>&1 < /dev/null || rc=$?
    if [ $rc -ne 2 ] || ! grep -qF -- "$want" "$tmp/ref.out"; then
        bad "refusal of '$*': exit $rc, expected 2 and '$want':"
        cat "$tmp/ref.out" >&2
    fi
}
fz="--fuzz-begin event_iteration --fuzz-replay $tmp/in"
# shellcheck disable=SC2086
{
refuse '--fuzz-input: events:/input: there is no input stream of that name (--input tool opens /input)' \
    $board $fz --fuzz-input events:/input "$elf"
refuse '--fuzz-input: events:/input: a script feeds it; open it with --input tool' \
    $board $fz --input "$tmp/script/keys" --fuzz-input events:/input "$elf"
refuse 'expected events:/STREAM[,every=TICKS]' $board $fz --input tool --fuzz-input events:/input,every=0 "$elf"
refuse '--fuzz-input: events:/input: machine a takes it, not the machine under test (b)' \
    $pair --fuzz-begin 0x80000000,hart=b/hart0 --fuzz-replay "$tmp/in" --fuzz-input events:/input
refuse '--record does not combine with fuzzing' \
    $board $fz --input tool --fuzz-input events:/input --record "$tmp/r.log" "$elf"
refuse 'the monitor does not combine with fuzzing' \
    $board $fz --input tool --fuzz-input events:/input --monitor tcp:127.0.0.1:0 "$elf"
refuse 'a fuzz run (--fuzz-begin)' $pair --fuzz-begin event_iteration,hart=a/hart0 \
    --fuzz-replay "$tmp/in" --fuzz-input events:/input --threads=1
}
"$run" --help > "$tmp/help" 2>&1 || true
grep -q 'events:/STREAM\[,every=TICKS\]' "$tmp/help" || bad "--help does not name the route"

[ $fail -eq 0 ] && echo "events-check: ok"
exit $fail
