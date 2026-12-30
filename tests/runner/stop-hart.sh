#!/bin/sh
# Which hart a stop is of (uam_machine_ended_by): on two harts, the second ending the run in
# one way each, the closing line gives that hart's pc and names it, the exit status is as
# ever, and a fuzz replay's verdict has the same pc and names the hart; a timeout's line has
# every hart's pc. The first hart ending it: the line of a machine of one hart.
#   stop-hart.sh UAM-RUN
set -u
RUN=$1
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL $*" >&2; exit 1; }

# image FILE WORD...: a raw image of 32-bit little-endian words
image() {
    f=$1
    shift
    : >"$f"
    for w in "$@"; do
        for s in 0 8 16 24; do
            # shellcheck disable=SC2059
            printf "\\$(printf %03o $((0x$w >> s & 255)))" >>"$f"
        done
    done
}
# Hart 0 spins at 0x80000008; hart 1 goes on at 0x8000000c.
#   csrr t0, mhartid; bnez t0, +8; j .
HEAD="F14022F3 00029463 0000006F"
# lui t0, 0x40000; csrw mtvec, t0; jr t0: a fetch fault whose handler cannot be fetched
image "$T/loop" $HEAD 400002B7 30529073 00028067
# lui t0, 0x20000; lw t0, 0(t0): nothing decodes it
image "$T/unmapped" $HEAD 200002B7 0002A283 0000006F
# lui t0, 0x100; lui t1, 0x33; addi t1, t1, 0x333; sw t1, 0(t0); j .: the finisher, status 3
image "$T/exit" $HEAD 001002B7 00033337 33330313 0062A023 0000006F
# the fault loop on the first hart (beqz for bnez: hart 1 spins)
image "$T/first" F14022F3 00028463 0000006F 400002B7 30529073 00028067
# j .: both harts spin
image "$T/spin" $HEAD 0000006F

# run NAME IMAGE STATUS PATTERN ARG...: the closing line and the exit status, both backends
run() {
    n=$1 img=$2 want=$3 pat=$4
    shift 4
    for jit in "" --jit; do
        rc=0
        # shellcheck disable=SC2086
        "$RUN" -b rv32-ref -o cpus=2 -n 100000 $jit "$@" "$T/$img" </dev/null >/dev/null 2>"$T/err" || rc=$?
        [ "$rc" = "$want" ] || fail "$n $jit: exit $rc, not $want: $(cat "$T/err")"
        grep -Eq "^uam-run: $pat\$" "$T/err" || fail "$n $jit: no line '$pat': $(cat "$T/err")"
    done
}
run loop loop 126 'fetch fault loop .* \(status 0\) at pc=0x40000000 after [0-9]+ instructions \(hart1\)'
run unmapped unmapped 131 'access to an unmapped address \(status 0\) at pc=0x80000010 after [0-9]+ instructions \(hart1\)' \
    --unknown-mmio stop
run exit exit 3 'stop requested \(status 3\) at pc=0x8000001c after [0-9]+ instructions \(hart1\)'
run rule loop 127 'stopped by a pc hook \(status 0\) at pc=0x80000010 after [0-9]+ instructions \(hart1\)' \
    --on pc=0x80000010,stop
run guard unmapped 129 'guarded memory access \(status 0\) at pc=0x80000010 after [0-9]+ instructions \(hart1\)' \
    --guard p:0x20000000+4
# no hart's stop, and the first's: the first hart's pc, no name
run limit loop 124 'instruction limit reached \(status 0\) at pc=0x80000008 after 100 instructions' -n 100
run first first 126 'fetch fault loop .* \(status 0\) at pc=0x40000000 after [0-9]+ instructions'

# the same stop as a fuzz verdict: its pc is the crash's identity
mkdir "$T/in"
printf A >"$T/in/1"
for jit in "" --jit; do
    # shellcheck disable=SC2086
    "$RUN" -b rv32-ref -o cpus=2 $jit --fuzz-begin 0x80000008 --fuzz-end 0x80000800 \
        --fuzz-crash-exc none --fuzz-input mem:0x80001000,max=16 --fuzz-replay "$T/in" \
        "$T/loop" </dev/null >"$T/out" 2>&1 || true
    grep -Eq '^replay: .*: crash-fault pc=0x40000000 \(fetch fault loop.* buckets=[0-9]+ hart=hart1 \(rv32imac\)$' \
        "$T/out" || fail "replay $jit: $(cat "$T/out")"
    # nobody ends the run
    # shellcheck disable=SC2086
    "$RUN" -b rv32-ref -o cpus=2 $jit --fuzz-begin 0x80000008 --fuzz-end 0x80000800 \
        --fuzz-iter-insns 5000 --fuzz-input mem:0x80001000,max=16 --fuzz-replay "$T/in" \
        "$T/spin" </dev/null >"$T/out" 2>&1 || true
    grep -Eq '^replay: .*: timeout insns=5000 buckets=[0-9]+ harts=hart0@0x80000008,hart1@0x8000000c$' \
        "$T/out" || fail "replay of a timeout $jit: $(cat "$T/out")"
    # a machine of one hart: neither field
    # shellcheck disable=SC2086
    "$RUN" -b rv32-ref $jit --fuzz-begin 0x80000008 --fuzz-end 0x80000800 \
        --fuzz-iter-insns 5000 --fuzz-input mem:0x80001000,max=16 --fuzz-replay "$T/in" \
        "$T/spin" </dev/null >"$T/out" 2>&1 || true
    grep -Eq '^replay: .*: timeout insns=5000 buckets=[0-9]+$' "$T/out" ||
        fail "replay on one hart $jit: $(cat "$T/out")"
done
echo "stop-hart: ok"
