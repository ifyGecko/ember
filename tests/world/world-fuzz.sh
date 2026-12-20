#!/bin/sh
# world-fuzz.sh RUN FUZZPAIR-A FUZZPAIR-B FUZZTARGET - uam-run's fuzz harness on a board of
# several machines (REDESIGN 21.8): pair-test with tests/firmware/fuzzpair.c, machine a
# under test and machine b beside it.
#
#   replay       the planted inputs' verdicts (b's own stop is crash-peer naming b, exit 27
#                alone), the same output and coverage map over 20 replays, on the
#                interpreter and the JIT, which agree;
#   snapshot     --fuzz-snapshot saves the world's begin snapshot, a second run starts from
#                it and gives the same verdicts and coverage;
#   campaign     ember's brain over --fuzz-net from the seeds "Q\x01" and "hello" finds the
#                bug only the two machines reach together within 3000 executions; b's stop
#                and a's crash pc are crashes of their own (two identities), and the saved
#                fault replays as one;
#   refusals     no machine named, a route into b, a crash pc of b, a console taking host
#                input, a host network port, an option naming b, an option a fuzz run of a
#                board of several does not take;
#   one machine  a board of one fuzzes as before: no peer line in its summary.
set -eu
run=$1
fa=$2
fb=$3
ft=$4
here=$(dirname "$0")
tmp=$(mktemp -d)
brain_pid=
trap '[ -z "$brain_pid" ] || kill "$brain_pid" 2> /dev/null || true; rm -rf "$tmp"' EXIT
fail=0
bad() {
    echo "world-fuzz: $*" >&2
    fail=1
}

pair="-b pair-test --image a=$fa --image b=$fb --fuzz-crash-pc fuzz_panic --fuzz-iter-insns 200000 -n 1000000"
target="--fuzz-begin fuzz_iteration,hart=a/hart0 --fuzz-input uart0"
mkdir "$tmp/in" "$tmp/peer"
printf 'hello' > "$tmp/in/1-ok"
printf 'Q\001' > "$tmp/in/2-ask"
printf 'Q\011' > "$tmp/in/3-bug"
printf 'P!' > "$tmp/in/4-poison"
printf 'W' > "$tmp/in/5-wait"
printf 'L' > "$tmp/in/6-loop"
printf 'FUZ?' > "$tmp/in/7-panic"
printf 'Q\012' > "$tmp/in/8-news"
printf 'P!' > "$tmp/peer/poison"

# ---- replay ------------------------------------------------------------------------------
cat > "$tmp/want" << 'EOF'
replay: IN/1-ok: ok
replay: IN/2-ask: ok
replay: IN/3-bug: crash-fault
replay: IN/4-poison: crash-peer machine=b (stop requested, status=81)
replay: IN/5-wait: hang
replay: IN/6-loop: timeout
replay: IN/7-panic: crash-oracle
replay: IN/8-news: ok
uam-run: fuzz: 8 inputs: 3 ok, 1 crash (fault), 0 crash (guard), 1 crash (oracle), 1 hang, 1 timeout, 0 rejected
uam-run: fuzz: 1 crash (peer); machines restored 10, left as they stood 6
EOF
for bk in interp jit; do
    flag=
    [ $bk = jit ] && flag=--jit
    i=0
    while [ $i -lt 20 ]; do
        rc=0
        # shellcheck disable=SC2086
        "$run" $pair $target $flag --fuzz-replay "$tmp/in" --cov-out "$tmp/map.$bk.$i" \
            > "$tmp/out.$bk.$i" 2>&1 || rc=$?
        if [ $rc -ne 20 ]; then
            bad "$bk replay $i: exit $rc (expected 20, the first crash's)"
            cat "$tmp/out.$bk.$i" >&2
            break
        fi
        if [ $i -gt 0 ] && ! cmp -s "$tmp/out.$bk.0" "$tmp/out.$bk.$i"; then
            bad "$bk replay $i differs from the first:"
            diff "$tmp/out.$bk.0" "$tmp/out.$bk.$i" >&2 || true
        fi
        if [ $i -gt 0 ] && ! cmp -s "$tmp/map.$bk.0" "$tmp/map.$bk.$i"; then
            bad "$bk replay $i: another coverage map"
        fi
        i=$((i + 1))
    done
    sed "s|$tmp/in|IN|; s| pc=.*||; s| insns=.*||; s| (deadlock.*||" "$tmp/out.$bk.0" > "$tmp/got.$bk"
    if ! cmp -s "$tmp/want" "$tmp/got.$bk"; then
        bad "$bk: verdicts:"
        diff "$tmp/want" "$tmp/got.$bk" >&2 || true
    fi
    grep -q 'crash-peer machine=b (stop requested, status=81) pc=0x[0-9a-f]* detail=0x201000000000051 ' \
        "$tmp/out.$bk.0" || bad "$bk: the peer's detail"
    grep -q 'hang (deadlock' "$tmp/out.$bk.0" || bad "$bk: the hang is every machine waiting"
done
cmp -s "$tmp/out.interp.0" "$tmp/out.jit.0" || {
    bad "the interpreter and the JIT disagree:"
    diff "$tmp/out.interp.0" "$tmp/out.jit.0" >&2 || true
}
cmp -s "$tmp/map.interp.0" "$tmp/map.jit.0" || bad "the interpreter's and the JIT's maps differ"
rc=0
# shellcheck disable=SC2086
"$run" $pair $target --fuzz-replay "$tmp/peer" > "$tmp/peer.out" 2>&1 || rc=$?
[ $rc -eq 27 ] || { bad "crash-peer alone: exit $rc (expected 27)"; cat "$tmp/peer.out" >&2; }

# ---- --fuzz-snapshot ---------------------------------------------------------------------
for k in 1 2; do
    rc=0
    # shellcheck disable=SC2086
    "$run" $pair $target --fuzz-snapshot "$tmp/snap" --fuzz-replay "$tmp/in" \
        --cov-out "$tmp/snapmap.$k" > "$tmp/snap.$k" 2>&1 || rc=$?
    [ $rc -eq 20 ] || { bad "--fuzz-snapshot run $k: exit $rc"; cat "$tmp/snap.$k" >&2; }
done
grep -q 'no boot' "$tmp/snap.1" && bad "--fuzz-snapshot: the first run did not boot"
grep -q 'starting from the begin snapshot' "$tmp/snap.2" || bad "--fuzz-snapshot: the second run booted"
grep -v '^uam-run: \(fuzz: starting\|resumed\)' "$tmp/snap.2" > "$tmp/snap.2v"
cmp -s "$tmp/snap.1" "$tmp/snap.2v" || {
    bad "--fuzz-snapshot: the run from the file differs:"
    diff "$tmp/snap.1" "$tmp/snap.2v" >&2 || true
}
cmp -s "$tmp/snapmap.1" "$tmp/snapmap.2" || bad "--fuzz-snapshot: another coverage map"
cmp -s "$tmp/snap.1" "$tmp/out.interp.0" || bad "--fuzz-snapshot: the booting run differs from a plain one"

# ---- a campaign: ember's brain over --fuzz-net -------------------------------------------
mkdir "$tmp/seeds"
printf 'Q\001' > "$tmp/seeds/a"
printf 'hello' > "$tmp/seeds/b"
port=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
python3 "$here/../../fuzz/tools/fuzz_brain.py" --listen "127.0.0.1:$port" --seeds "$tmp/seeds" \
    --out "$tmp/camp" --iters 3000 --seed-rng 1 --quiet > "$tmp/brain.log" 2>&1 &
brain_pid=$!
rc=0
# shellcheck disable=SC2086
"$run" $pair $target --fuzz-net "127.0.0.1:$port" < /dev/null > "$tmp/camp.log" 2>&1 || rc=$?
brc=0
wait "$brain_pid" || brc=$?
brain_pid=
if [ $rc -ne 0 ] || [ $brc -ne 0 ]; then
    bad "campaign: uam-run exit $rc, brain exit $brc"
    tail -n 5 "$tmp/camp.log" "$tmp/brain.log" >&2
fi
fault=$(grep -l '^reason_name=FAULT$' "$tmp/camp/crashes"/*.info 2> /dev/null | head -n 1 || true)
[ -n "$fault" ] || bad "campaign: the bug the two machines reach together was not found in 3000 executions"
grep -q '^status=144396663052566609$' "$tmp/camp/crashes"/*.info 2> /dev/null \
    || bad "campaign: b's stop is not a crash of its own (status 0x201000000000051)"
n_oracle=$(grep -l '^reason_name=ORACLE$' "$tmp/camp/crashes"/*.info 2> /dev/null | wc -l)
[ "$n_oracle" -ge 2 ] || bad "campaign: a's crash pc and b's stop are not two crashes ($n_oracle)"
if [ -n "$fault" ]; then
    mkdir "$tmp/one"
    cp "${fault%.info}" "$tmp/one/"
    rc=0
    # shellcheck disable=SC2086
    "$run" $pair $target --fuzz-replay "$tmp/one" > "$tmp/one.out" 2>&1 || rc=$?
    [ $rc -eq 20 ] || { bad "campaign: the saved fault replays with exit $rc"; cat "$tmp/one.out" >&2; }
fi

# ---- refusals ----------------------------------------------------------------------------
refuse() {
    want=$1
    shift
    rc=0
    # shellcheck disable=SC2086
    "$run" $pair "$@" --fuzz-replay "$tmp/in" > "$tmp/ref.out" 2>&1 || rc=$?
    if [ $rc -ne 2 ] || ! grep -q -- "$want" "$tmp/ref.out"; then
        bad "refusal of '$*': exit $rc, expected 2 and '$want':"
        cat "$tmp/ref.out" >&2
    fi
}
refuse 'name the one under test' --fuzz-begin fuzz_iteration --fuzz-input uart0
refuse 'no machine .c.' --fuzz-begin fuzz_iteration,hart=c/hart0 --fuzz-input uart0
refuse 'a route into machine b' $target --fuzz-input b/uart0
refuse 'not of the machine under test' --fuzz-begin fuzz_iteration,hart=a/hart0 \
    --fuzz-input uart0 --fuzz-crash-pc 0x80000000,hart=b/hart0
refuse 'takes input from the host' $target --console a/stdio
refuse 'a network port to the host' $target --nic b/net0=null
refuse 'names machine b' $target -t exc,machine=b
refuse 'max-ticks: not on a fuzz run' $target --max-ticks 5
refuse 'does not combine with --gdb' $target --gdb a/0
refuse 'monitor does not combine' $target --monitor tcp:127.0.0.1:0
rc=0
# shellcheck disable=SC2086
"$run" $pair $target --console a/null --console b/file:"$tmp/b.txt" --fuzz-replay "$tmp/in" \
    > "$tmp/cons.out" 2>&1 || rc=$?
[ $rc -eq 20 ] || { bad "consoles without host input: exit $rc"; cat "$tmp/cons.out" >&2; }
# a machine waiting with a fuzz-begin found only beside it: --fuzz-input MACHINE/ROUTE names it
rc=0
# shellcheck disable=SC2086
"$run" $pair --fuzz-begin fuzz_iteration --fuzz-input a/uart0 --fuzz-replay "$tmp/in" \
    > "$tmp/named.out" 2>&1 || rc=$?
[ $rc -eq 20 ] && cmp -s "$tmp/named.out" "$tmp/out.interp.0" \
    || bad "the machine under test named by --fuzz-input a/uart0: exit $rc"

# ---- a board of one ----------------------------------------------------------------------
mkdir "$tmp/solo"
printf 'FUZ!' > "$tmp/solo/x"
rc=0
"$run" -b rv32-ref --fuzz-begin fuzz_iteration --fuzz-input uart0 --fuzz-iter-insns 200000 \
    -n 1000000 --fuzz-replay "$tmp/solo/x" "$ft" > "$tmp/solo.out" 2>&1 || rc=$?
[ $rc -eq 20 ] || { bad "a board of one: exit $rc"; cat "$tmp/solo.out" >&2; }
grep -q 'crash (peer)\|machines restored' "$tmp/solo.out" && bad "a board of one: a peer line"

[ $fail -eq 0 ] && echo "world-fuzz: ok"
exit $fail
