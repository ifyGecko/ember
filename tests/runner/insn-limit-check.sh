#!/bin/sh
# insn-limit-check.sh UAM_RUN BOARD IMAGE SLACK [ARG...]: -n N on a board of several harts
# (-o cpus=2 and 4, on the instruction clock and on a unit-cost cycle clock, interpreter
# and JIT) stops the run with the instruction limit (exit 124) after N instructions in
# all, or at most SLACK more: the rest of an instruction group the hardware runs as one (a
# branch's delay slot), as on one hart (include/uam/machine.h, uam_machine_run). The stop
# is the same on every run and on both backends: its line (pc, count) and the state
# digest there. ARG...: more runner arguments (before the image).
set -u
run=$1 board=$2 image=$3 slack=$4
shift 4
tmp=${TMPDIR:-/var/tmp}/insn-limit.$$
mkdir -p "$tmp"
trap 'rm -rf "$tmp"' EXIT
fail=0
for clock in instruction unit; do
    copt=""
    [ "$clock" = unit ] && copt="-o clock=unit"
    for cpus in 2 4; do
        for n in 1 7 1002 1005 4097 99999 150001; do
            ref=""
            for backend in interp jit; do
                jit=""
                [ "$backend" = jit ] && jit=--jit
                for again in 1 2; do
                    rc=0
                    # shellcheck disable=SC2086
                    timeout 20 "$run" -b "$board" $jit -o cpus=$cpus $copt -n $n --state-digest \
                        "$@" "$image" </dev/null >/dev/null 2>"$tmp/err" || rc=$?
                    what="$board cpus=$cpus clock=$clock -n $n $backend (run $again)"
                    if [ "$rc" != 124 ]; then
                        echo "FAIL $what: exit $rc, expected 124 (instruction limit)" >&2
                        tail -2 "$tmp/err" >&2
                        fail=1
                        continue
                    fi
                    stop=$(grep '^uam-run: instruction limit reached' "$tmp/err")
                    digest=$(grep '^uam-run: state digest' "$tmp/err")
                    k=$(echo "$stop" | sed -n 's/.* after \([0-9]*\) instructions.*/\1/p')
                    if [ -z "$k" ] || [ "$k" -lt "$n" ] || [ "$k" -gt $((n + slack)) ]; then
                        echo "FAIL $what: '$stop', expected $n to $((n + slack)) instructions" >&2
                        fail=1
                        continue
                    fi
                    if [ -z "$ref" ]; then
                        ref="$stop $digest"
                    elif [ "$ref" != "$stop $digest" ]; then
                        echo "FAIL $what: stopped at '$stop $digest'," \
                             "the interpreter's first run at '$ref'" >&2
                        fail=1
                    fi
                done
            done
        done
    done
done
[ "$fail" = 0 ] && echo "insn-limit-check: $board ok"
exit $fail
