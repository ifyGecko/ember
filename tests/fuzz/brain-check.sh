#!/bin/sh
# brain-check.sh RUN BOARD FIRMWARE - uam-run --fuzz-net driven by the fuzz brain
# (fuzz/tools/fuzz_brain.py), not a stand-in.
#
# FIRMWARE is a build of tests/fuzz/fuzztarget.h, with sites and a begin marker from
# mk_lists.py. One seed is a planted crash (finding it by mutation is the brain's
# business, not ember's): a fixed-seed session must report it, the brain must save it
# with its reason in the .info sidecar and minimize it, and the
# session must end with the brain's BYE, both sides exiting 0. The saved crash
# replays as a crash, and so does the whole crashes/ directory, running only the inputs
# (not their .info notes). The brain asks for SPARSE replies and must get them.
#
# Then a short session per power schedule (every one but fast, which the first session ran:
# explore, exploit, coe, rare, lin, quad, seek, mmopt; each must save the
# seeded crash, keep a queue and end cleanly, with no unstable entry), and one with no
# crashing seed at all but an ember dictionary holding the trigger (an integer token in the
# target's byte order and a string): the brain must find the planted FAULT by mutation
# (compare logging off, so that the dictionary alone does it).
#
# Compare logging, with block coverage (it sees the branches inside the parser): on by
# default, from the seed "hello world!" and no dictionary, it must find the bug behind the
# 32-bit magic value (the saved input holds it, little-endian, at offset 4) through
# input-to-state finds; the same session with --no-cmplog must not.
#
# Which crash is minimized when, from two seeds that are the two planted FAULTs: the first
# is minimized at once, the second is saved as found and minimized later; with
# --minimize-share 0 it stays as found, until a later session on the same output directory
# takes the queue up again. Both are saved in either case, and each .info says
# whether it was minimized. A crash met while minimizing another (a cut of the seed
# FUZ?FUZ!) is saved as found.
set -eu
run=$1
board=$2
fw=$3
here=$(dirname "$0")
tmp=$(mktemp -d)
brain_pid=
trap '[ -z "$brain_pid" ] || kill "$brain_pid" 2> /dev/null || true; rm -rf "$tmp"' EXIT

python3 "$here/mk_lists.py" "$fw" "$tmp" > /dev/null
panic=$(printf '0x%x' "0x$("${READELF:-readelf}" -sW "$fw" | awk '$8 == "fuzz_panic" { print $2; exit }')")   # unpadded, as the runner prints pcs
mkdir "$tmp/seeds"
printf 'hello' > "$tmp/seeds/a"
printf 'FUZ!x' > "$tmp/seeds/b"
port=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')

python3 "$here/../../fuzz/tools/fuzz_brain.py" --listen "127.0.0.1:$port" --seeds "$tmp/seeds" \
    --out "$tmp/out" --iters 3000 --seed-rng 1 --quiet > "$tmp/brain.log" 2>&1 &
brain_pid=$!
fail=0
rc=0
"$run" -b "$board" --cov-sites "$tmp/sites.uams" --cov-boundary "$tmp/begin.uamb" \
    --cov-ngram 3 --cov-rotate --fuzz-crash-pc "$panic" --fuzz-input uart0 \
    --fuzz-iter-insns 200000 --fuzz-net "127.0.0.1:$port" "$fw" \
    < /dev/null > "$tmp/run.log" 2>&1 || rc=$?
brc=0
wait "$brain_pid" || brc=$?
brain_pid=
crash=$(ls "$tmp/out/crashes" 2> /dev/null | grep -v '\.info$' | head -n 1 || true)
if [ $rc -ne 0 ] || [ $brc -ne 0 ] || [ -z "$crash" ]; then
    echo "brain-check: $board: ember exit $rc, brain exit $brc, crash '${crash}':" >&2
    cat "$tmp/brain.log" "$tmp/run.log" >&2
    fail=1
elif ! grep -q -E '^reason_name=(FAULT|GUARD|ORACLE)$' "$tmp/out/crashes/$crash.info"; then
    echo "brain-check: $board: the crash's reason is not named:" >&2
    cat "$tmp/out/crashes/$crash.info" >&2
    fail=1
elif [ "$(wc -c < "$tmp/out/crashes/$crash" | tr -d ' ')" -ge 5 ]; then
    echo "brain-check: $board: the crash was not minimized below the 5-byte seed" >&2
    fail=1
else
    # The saved input reproduces a crash on replay.
    rc=0
    "$run" -b "$board" --cov-sites "$tmp/sites.uams" --cov-boundary "$tmp/begin.uamb" \
        --fuzz-crash-pc "$panic" --fuzz-input uart0 --fuzz-iter-insns 200000 \
        --fuzz-replay "$tmp/out/crashes/$crash" "$fw" < /dev/null > "$tmp/replay.log" 2>&1 || rc=$?
    if [ $rc -ne 20 ] && [ $rc -ne 21 ]; then
        echo "brain-check: $board: the saved crash does not replay as a crash (exit $rc)" >&2
        cat "$tmp/replay.log" >&2
        fail=1
    fi
    # The whole directory replays its inputs, not the brain's .info notes beside them.
    rc=0
    "$run" -b "$board" --cov-sites "$tmp/sites.uams" --cov-boundary "$tmp/begin.uamb" \
        --fuzz-crash-pc "$panic" --fuzz-input uart0 --fuzz-iter-insns 200000 \
        --fuzz-replay "$tmp/out/crashes" "$fw" < /dev/null > "$tmp/replay-dir.log" 2>&1 || rc=$?
    inputs=$(ls "$tmp/out/crashes" | grep -c -v '\.info$')
    ran=$(grep -c '^replay: ' "$tmp/replay-dir.log" || true)
    if grep -q '\.info: ' "$tmp/replay-dir.log" || [ "$ran" -ne "$inputs" ] \
       || { [ $rc -ne 20 ] && [ $rc -ne 21 ]; }; then
        echo "brain-check: $board: replaying the crash directory ran $ran files for $inputs" \
             "inputs (exit $rc):" >&2
        cat "$tmp/replay-dir.log" >&2
        fail=1
    fi
fi
# session NAME ITERS EXTRA-BRAIN-ARGS...: one brain + ember session into $tmp/NAME; ember's
# coverage is $cov (the site list unless set).
cov_sites="--cov-sites $tmp/sites.uams --cov-boundary $tmp/begin.uamb --cov-ngram 3 --cov-rotate"
cov=$cov_sites
session() {
    sname=$1; iters=$2; shift 2
    sport=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
    python3 "$here/../../fuzz/tools/fuzz_brain.py" --listen "127.0.0.1:$sport" --out "$tmp/$sname" \
        --iters "$iters" --seed-rng 7 --status-file "$tmp/$sname.status" "$@" > "$tmp/$sname.log" 2>&1 &
    brain_pid=$!
    src=0
    # shellcheck disable=SC2086
    "$run" -b "$board" $cov --fuzz-crash-pc "$panic" --fuzz-input uart0 \
        --fuzz-iter-insns 200000 --fuzz-net "127.0.0.1:$sport" "$fw" \
        < /dev/null > "$tmp/$sname.run" 2>&1 || src=$?
    sbrc=0
    wait "$brain_pid" || sbrc=$?
    brain_pid=
    if [ $src -ne 0 ] || [ $sbrc -ne 0 ]; then
        echo "brain-check: $board: $sname: ember exit $src, brain exit $sbrc:" >&2
        cat "$tmp/$sname.log" "$tmp/$sname.run" >&2
        return 1
    fi
    if ! tail -n 1 "$tmp/$sname.status" | grep -q '"sparse": true'; then
        echo "brain-check: $board: $sname: ember did not send SPARSE replies" >&2
        return 1
    fi
    if ! tail -n 1 "$tmp/$sname.status" | grep -q '"unstable": 0,'; then
        echo "brain-check: $board: $sname: unstable queue entries (ember ran an input differently twice):" >&2
        grep UNSTABLE "$tmp/$sname.log" >&2
        return 1
    fi
    if ! ls "$tmp/$sname/queue" | grep -q '^id:000000,'; then
        echo "brain-check: $board: $sname: no queue saved" >&2
        return 1
    fi
    return 0
}

for sched in explore exploit coe rare lin quad seek mmopt; do
    if session "s-$sched" 600 --seeds "$tmp/seeds" --schedule "$sched"; then
        # Minimizing the seeded crash runs inputs: they are in the totals, and the status
        # says so while it happens (execs is never below the runs it is made of).
        if ! tail -n 1 "$tmp/s-$sched.status" | python3 -c '
import json, sys
st = json.loads(sys.stdin.read())
sys.exit(not (st["minimize_execs"] > 0 and st["execs"] >= st["minimize_execs"] + 600))'; then
            echo "brain-check: $board: schedule $sched: the minimizing runs are not counted:" >&2
            tail -n 1 "$tmp/s-$sched.status" >&2
            fail=1
        elif ! grep -q '"stage": "minimize ' "$tmp/s-$sched.status"; then
            echo "brain-check: $board: schedule $sched: no status was written while minimizing" >&2
            fail=1
        fi
        if ! ls "$tmp/s-$sched/crashes" | grep -q -v '\.info$'; then
            echo "brain-check: $board: schedule $sched: the seeded crash was not saved" >&2
            fail=1
        fi
    else
        fail=1
    fi
done

# The trigger only in the dictionary: "FUZ!" as a string and as a u32 in the target's byte
# order (resolved from HELLO), plus a big-endian u16 to exercise explicit orders.
mkdir "$tmp/plain"
printf 'hello' > "$tmp/plain/a"
printf '# the planted bug\n"FUZ!"\nu32be:0x46555a21\nu16be:0x4c78\n' > "$tmp/fuzz.dict"
if session dict 6000 --seeds "$tmp/plain" --dict "$tmp/fuzz.dict" --no-cmplog; then
    if ! grep -q -l '^reason_name=FAULT$' "$tmp/dict/crashes/"*.info 2> /dev/null; then
        echo "brain-check: $board: the dictionary did not lead the brain to the planted FAULT:" >&2
        tail -n 5 "$tmp/dict.log" >&2
        fail=1
    elif ! grep -q 'dictionary: 3 tokens (2 integers' "$tmp/dict.log"; then
        echo "brain-check: $board: the dictionary was not loaded as written:" >&2
        grep dictionary "$tmp/dict.log" >&2
        fail=1
    fi
else
    fail=1
fi

# Compare logging (block coverage).
begin=$(printf '0x%x' "0x$("${READELF:-readelf}" -sW "$fw" | awk '$8 == "fuzz_iteration" { print $2; exit }')")
cov="--cov-blocks --fuzz-begin $begin"
mkdir "$tmp/world"
printf 'hello world!' > "$tmp/world/a"
# magic_found DIR: a saved crash holds 'M' and FUZZ_MAGIC little-endian at offset 4
magic_found() { grep -q -l '^hex=4d[0-9a-f]\{6\}e5913c6a' "$1"/crashes/*.info 2> /dev/null; }
if session cmplog 3000 --seeds "$tmp/world"; then
    if ! magic_found "$tmp/cmplog"; then
        echo "brain-check: $board: compare logging did not find the magic value:" >&2
        tail -n 8 "$tmp/cmplog.log" >&2
        fail=1
    elif ! grep -q 'compare logging on' "$tmp/cmplog.log" \
         || ! tail -n 1 "$tmp/cmplog.status" | grep -q '"cmplog_finds": [1-9]'; then
        echo "brain-check: $board: compare logging was not used, or found nothing itself" >&2
        fail=1
    fi
else
    fail=1
fi
if session nocmplog 3000 --seeds "$tmp/world" --no-cmplog; then
    if magic_found "$tmp/nocmplog"; then
        echo "brain-check: $board: the magic value was found without compare logging (the test" \
             "no longer tells anything)" >&2
        fail=1
    fi
else
    fail=1
fi

# Crash triage: the two FAULT seeds.
mkdir "$tmp/two"
printf 'hello' > "$tmp/two/a"
printf 'FUZ!x' > "$tmp/two/b"
printf 'Mxxx\345\221\074\152pad' > "$tmp/two/c"
# faults DIR: the FAULTs saved there; minimized DIR HOW: how many of them say minimized=HOW
faults() { grep -l '^reason_name=FAULT$' "$1"/crashes/*.info 2> /dev/null | wc -l | tr -d ' '; }
minimized() { grep -l '^reason_name=FAULT$' "$1"/crashes/*.info 2> /dev/null | xargs grep -l "^minimized=$2\$" 2> /dev/null | wc -l | tr -d ' '; }
if session later 300 --seeds "$tmp/two" --no-cmplog; then
    if [ "$(faults "$tmp/later")" -ne 2 ] || [ "$(minimized "$tmp/later" yes)" -ne 2 ] \
       || ! grep -q 'as found: it waits its turn to be minimized' "$tmp/later.log" \
       || ! grep -q 'minimized later' "$tmp/later.log" \
       || ! tail -n 1 "$tmp/later.status" | grep -q '"crashes_deferred": 0,'; then
        echo "brain-check: $board: the second crash was not saved as found and minimized later:" >&2
        grep CRASH "$tmp/later.log" >&2
        fail=1
    fi
else
    fail=1
fi
if session stay 300 --seeds "$tmp/two" --no-cmplog --minimize-share 0; then
    if [ "$(faults "$tmp/stay")" -ne 2 ] || [ "$(minimized "$tmp/stay" yes)" -ne 1 ] \
       || [ "$(minimized "$tmp/stay" later)" -ne 1 ] \
       || ! tail -n 1 "$tmp/stay.status" | grep -q '"crashes_deferred": 1,'; then
        echo "brain-check: $board: with --minimize-share 0 the second crash did not stay as found:" >&2
        grep CRASH "$tmp/stay.log" >&2
        fail=1
    else
        # as found means the seed itself
        later=$(grep -l '^minimized=later$' "$tmp"/stay/crashes/*.info)
        if ! cmp -s "${later%.info}" "$tmp/two/b" && ! cmp -s "${later%.info}" "$tmp/two/c"; then
            echo "brain-check: $board: the crash left for later is not the input as found" >&2
            fail=1
        fi
    fi
    # A later session on the same output directory (a restarted worker) takes the queue up
    # again: the crash left for later is minimized, though this session never finds it.
    if session stay 3000 --seeds "$tmp/plain" --no-cmplog; then
        if ! grep -q '1 saved crashes from an earlier session wait' "$tmp/stay.log" \
           || [ "$(faults "$tmp/stay")" -ne 2 ] || [ "$(minimized "$tmp/stay" yes)" -ne 2 ]; then
            echo "brain-check: $board: a crash left for later was not minimized after a restart:" >&2
            grep -E 'CRASH|wait' "$tmp/stay.log" >&2
            fail=1
        fi
        # One more session, with the crashing seeds again: both crashes are on disk
        # minimized, so nothing is saved again and nothing that was there goes away.
        ls "$tmp/stay/crashes" > "$tmp/stay.before"
        if session stay 300 --seeds "$tmp/two" --no-cmplog; then
            ls "$tmp/stay/crashes" > "$tmp/stay.after"
            if [ "$(grep -c 'known: minimized in an earlier session' "$tmp/stay.log")" -ne 2 ] \
               || ! cmp -s "$tmp/stay.before" "$tmp/stay.after" \
               || [ "$(minimized "$tmp/stay" yes)" -ne 2 ]; then
                echo "brain-check: $board: crashes held minimized were saved again after a restart:" >&2
                grep CRASH "$tmp/stay.log" >&2
                fail=1
            fi
        else
            fail=1
        fi
    else
        fail=1
    fi
else
    fail=1
fi

# A crash met while minimizing another: the seed FUZ?FUZ! is the assertion, and its first cut,
# FUZ!, the bad store. The cuts go to ember as PROBE_INPUTs; this one is another (reason,
# status), so the brain saves it as found (to be minimized later) and has ember record it.
mkdir "$tmp/nest"
printf 'FUZ?FUZ!' > "$tmp/nest/a"
if session nest 300 --seeds "$tmp/nest" --no-cmplog; then
    if [ "$(faults "$tmp/nest")" -ne 1 ] \
       || ! grep -q 'as found: found while minimizing another crash' "$tmp/nest.log"; then
        echo "brain-check: $board: a crash met while minimizing was not saved:" >&2
        grep CRASH "$tmp/nest.log" >&2
        fail=1
    fi
else
    fail=1
fi

[ $fail -eq 0 ] && echo "brain-check: $board: $(basename "$fw"): the brain saved and minimized the crash; every schedule; a dictionary find; compare logging; later crashes minimized later; a crash met while minimizing"
exit $fail
