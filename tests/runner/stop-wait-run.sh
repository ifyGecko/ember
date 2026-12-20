#!/bin/sh
# stop-wait-run.sh - The run-loop quirk of REDESIGN 21.17 through uam-run, on a board of one
# machine (tests/unit/test_stop_wait.c has it in the library, in a world and alone): rv32-test
# with -o stop-at=1000, whose timer stops the machine with status 5 at tick 1000 while its
# hart sleeps in wfi (no interrupt enabled), with no later timer and with one at tick 2000
# (-o stop-later=2000).
#
#   stop-wait-run.sh UAM_TEST_RUN          what is right: exit 5 at virtual time 1000 in both
#                                          forms (the `stop-wait-run` test, an expected
#                                          failure until step 9's T1 fixes the run loop)
#   stop-wait-run.sh UAM_TEST_RUN today    what the tree does now (`stop-wait-run-today`,
#                                          deleted by T1): with no later timer exit 125, a
#                                          deadlock, at 1000 (the stop's status 5 is lost);
#                                          with the later timer exit 5 at 2000, the clock
#                                          skipped to that timer before the stop was seen
set -u
run=$1 mode=${2:-right}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf '\163\000\120\020\157\360\337\377' > "$tmp/wfi.bin"   # wfi; j .-4
bad=0
for form in none later; do
    extra=
    [ $form = none ] || extra="-o stop-later=2000"
    # shellcheck disable=SC2086
    "$run" -b rv32-test --console null --stats -o stop-at=1000 $extra "$tmp/wfi.bin" \
        </dev/null >"$tmp/out" 2>"$tmp/err"
    rc=$?
    at=$(sed -n 's/.*virtual time=\([0-9]*\).*/\1/p' "$tmp/err" | head -1)
    case $mode:$form in
    right:*)     want_rc=5 want_at=1000;;
    today:none)  want_rc=125 want_at=1000;;
    today:later) want_rc=5 want_at=2000;;
    *) echo "usage: stop-wait-run.sh UAM_TEST_RUN [today]" >&2; exit 2;;
    esac
    if [ "$rc" = "$want_rc" ] && [ "$at" = "$want_at" ]; then
        echo "ok: $mode, $form: exit $rc at virtual time $at"
    else
        echo "FAIL: $mode, $form: exit $rc at virtual time ${at:-?}, want exit $want_rc at $want_at"
        head -3 "$tmp/err"
        bad=1
    fi
done
exit $bad
