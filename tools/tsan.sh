#!/bin/sh
# The thread sanitizer over everything of ember's that runs on several host threads
# (docs/threads.md, "The thread sanitizer"): the tests that start threads, the determinism
# tester on threads (JIT and interpreter), and uam-run --threads with the options that hook
# into a run. Each program's reports go to files of its own, so one that a test's script or an
# exit status it expects would hide is counted all the same.
#
#   tsan.sh [--long] [--repeat N] [--jobs N] [--only WORD] [BUILD]
#
#   BUILD       a build directory of its own (default: build-tsan), set up with
#               -Db_sanitize=thread if it is not there and brought up to date; one that is there
#               and is no thread sanitizer build is refused
#   --long      every test ten times, and twice the two that take ten minutes each and are
#               left out otherwise (`slow` below); the tester 40 seeds a world on each backend
#               and its draws of 32 seeds (default: each once, 4 seeds, 4 draws)
#   --repeat N  every test and every run of uam-run N times
#   --jobs N    so many at once (default: two thirds of the processors, 8 at most)
#   --only WORD   only the steps that have WORD in their name: tests, tester, options
#
# Exit 0: no report, and every test and run ended as it should. 1: a report, or one that did
# not; each is named, with the files. 2: it could not be run.
#
# What starts a thread was found by running the whole default suite with pthread_create
# counted. Left out on purpose: gfx-view (the threads are the host's graphics driver's) and the
# tests that run a disassembler or a debugger (theirs). A test that starts threads is added to
# `tests` below. The sanitizer does not see what code the JIT emits loads and stores: hence the
# tester on the interpreter too.
set -eu

usage() { sed -n '2,/^set -eu/p' "$0" | sed -e '$d' -e 's/^# \{0,1\}//' >&2; exit 2; }
top=$(cd "$(dirname "$0")/.." && pwd)
long=0 repeat="" jobs="" only="" build=""
while [ $# -gt 0 ]; do
    case $1 in
    --long) long=1 ;;
    --repeat|--jobs)
        [ $# -ge 2 ] || usage
        case $2 in ''|0|*[!0-9]*) usage ;; esac
        if [ "$1" = --repeat ]; then repeat=$2; else jobs=$2; fi
        shift ;;
    --only) [ $# -ge 2 ] || usage; only=$2; shift ;;
    -*) usage ;;
    *) [ -z "$build" ] || usage; build=$1 ;;
    esac
    shift
done
case $only in ''|tests|tester|options) ;; *) usage ;; esac
build=${build:-build-tsan}
if [ -z "$jobs" ]; then
    jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
    jobs=$((jobs * 2 / 3))
    [ $jobs -ge 1 ] || jobs=1
    [ $jobs -le 8 ] || jobs=8
fi
if [ $long = 1 ]; then repeat=${repeat:-10} seeds=40 draws=32; else repeat=${repeat:-1} seeds=4 draws=4; fi

# ---- the build ----
if [ -e "$build/build.ninja" ]; then
    grep -q -e '-fsanitize=thread' "$build/build.ninja" \
        || { echo "tsan: $build is no thread sanitizer build; name another directory" >&2; exit 2; }
else
    meson setup "$build" "$top" -Db_sanitize=thread >/dev/null \
        || { echo "tsan: meson setup $build failed" >&2; exit 2; }
fi
build=$(cd "$build" && pwd)
out="$build/tsan-logs"
rm -rf "$out"
mkdir -p "$out"
ninja -C "$build" -j "$jobs" all meson-test-prereq >"$out/build.out" 2>&1 \
    || { tail -n 20 "$out/build.out" >&2; echo "tsan: the build failed ($out/build.out)" >&2; exit 2; }

# ---- a program under the sanitizer: its command in $out/PID.cmd, its reports and its
# children's in $out/PID.report.* ----
cat >"$out/wrap" <<'W'
#!/bin/sh
echo "$*" >"$TSAN_OUT/$$.cmd"
TSAN_OPTIONS="halt_on_error=0 second_deadlock_stack=1 history_size=7 log_path=$TSAN_OUT/$$.report"
export TSAN_OPTIONS
exec "$@"
W
# NAME EXIT COMMAND...: one run, its output in NAME.out, a line in `failed` where it does not
# end with EXIT
cat >"$out/one" <<'W'
#!/bin/sh
name=$1 want=$2
shift 2
rc=0
"$TSAN_OUT/wrap" "$@" </dev/null >"$TSAN_OUT/$name.out" 2>&1 || rc=$?
[ "$rc" = "$want" ] || echo "$name: exit $rc, not $want ($TSAN_OUT/$name.out)" >>"$TSAN_OUT/failed"
W
chmod +x "$out/wrap" "$out/one"
TSAN_OUT=$out
export TSAN_OUT
: >"$out/failed"
want() { [ -z "$only" ] || [ "$only" = "$1" ]; }

# ---- the tests that start threads ----
tests="threaded threads instruments xq waits entry_held audio video input
    turn-cut-world turn-cut-passive gfx-sink world-threads-shapes world-threads-shapes-queued
    world-threaded cross_wire-threaded link-threaded remote-threaded world_snapshot-threaded
    line_restore-threaded world-threaded-seeded cross_wire-threaded-seeded
    link-threaded-seeded remote-threaded-seeded world_snapshot-threaded-seeded
    line_restore-threaded-seeded tester-threaded tester-planted tester-draws world-threads
    record-run record-link video-run slot-run i2c-run spi-run disk-run joined-tools"
slow="record bus_z80"   # mostly one thread's work
if want tests; then
    meson test -C "$build" --no-rebuild --list 2>/dev/null | sed 's/.* \/ //' | sort -u >"$out/list"
    run_tests() {   # NAME REPEAT TEST...
        name=$1 times=$2 have=""
        shift 2
        for t in "$@"; do
            if grep -qxF "$t" "$out/list"; then have="$have $t"
            else echo "tsan: no test $t in this build (a toolchain missing?): left out"; fi
        done
        [ -n "$have" ] || return 0
        # shellcheck disable=SC2086
        meson test -C "$build" --no-rebuild --num-processes "$jobs" -t 20 --repeat "$times" \
            --logbase tsan --wrapper "$out/wrap" $have >"$out/$name.out" 2>&1 || true
        grep -E ' (FAIL|TIMEOUT|ERROR|UNEXPECTEDPASS) ' "$out/$name.out" | sort -u >>"$out/failed" || true
        n=$(sed -n 's/^Ok: *\([0-9]*\).*/\1/p' "$out/$name.out")
        all=$(($(echo "$have" | wc -w) * times))   # (meson ends at the first round with a failure)
        echo "tsan: $name: ${n:-0} of $all runs passed"
        [ "${n:-0}" = "$all" ] || echo "$name: ${n:-0} of $all runs passed ($out/$name.out)" >>"$out/failed"
    }
    # shellcheck disable=SC2086
    run_tests tests "$repeat" $tests
    # shellcheck disable=SC2086
    [ $long = 0 ] || run_tests slow $(((repeat + 4) / 5)) $slow
fi

# ---- the tester on both backends, and the runner's options: a command a line ----
: >"$out/commands"
F="$build/tests/firmware"
if want tester; then
    img="--watchdog 200"
    [ ! -f "$F/pairtest-a.elf" ] || img="$img --image-a $F/pairtest-a.elf --image-b $F/pairtest-b.elf"
    m="$build/tests/firmware-mips/pairtest-mips.elf"
    [ ! -f "$m" ] || img="$img --image-mips $m"
    dt="$build/tests/dtester"
    # the worlds of the long mode, from its tests' names
    worlds=$(meson test -C "$build" --no-rebuild --list --suite threads-long 2>/dev/null \
        | sed -n 's/.*tester-long-//p')
    for w in $worlds; do
        for b in "" --interp; do
            echo "tester-$w$b 0 $dt threaded $seeds --long $b --world $w $img"
        done
    done >>"$out/commands"
    echo "tester-draws 0 $dt draws $draws $img" >>"$out/commands"
    echo "tester-draws-interp 0 $dt draws $draws --interp $img" >>"$out/commands"
fi
if want options && [ -f "$F/linktest.elf" ]; then
    # two machines that talk over a bus: two thread groups on two threads, each given the option
    run="$build/tests/uam-test-run -b pair-test -o join=none --threads=2
        --image a=$F/linktest.elf --image b=$F/linktest.elf
        -o a/net0.bus=wire -o a/net0.latency=50us -o b/net0.bus=wire -o b/net0.latency=50us
        -o a/net0.mac=02:00:00:64:00:01 -o b/net0.mac=02:00:00:64:00:02"
    run=$(echo "$run" | tr -s '\n ' '  ')
    null="--console a/null --console b/null" end="--max-time 3ms"
    each() { echo "$1 '$2,machine=a' $1 '$2,machine=b'"; }   # OPTION VALUE, once a machine
    k=0
    while [ $k -lt "$repeat" ]; do
        for j in "" --jit; do
            o() { echo "option-$1$j-$k $2 $run $j $3"; }
            o plain 124 "$null $end --stats -d --state-digest --map"
            o consoles 124 "--console a/stdout --console b/stdout $end"
            o stop 0 "$null -d"
            o trace 124 "$null $end $(each --trace all,blocks,call,ir)"
            o trace-file 124 "$null $end $(each --trace all) --trace-file $out/trace$j-$k --log-stamp -v -v"
            o history 124 "$null $end $(each --history 64)"
            o log-pc 124 "$null $end $(each --log-pc 0x80000762,a0)"
            o rules 124 "$null $end $(each --on 'pc=0x80000762,log a0')"
            o watch 124 "$null $end $(each --watch 0x80000000+0x100000:w)"
            o mmio-rule 124 "$null $end $(each --mmio-rule 0x20000000+4=zero)"
            o break 127 "$null $end --break 0x80000762,machine=a"
            o save 124 "$null $end --save-snapshot $out/snap$j-$k"
            o jit-files 124 "$null $end --jit-code $out/code$j-$k --jit-opmap $out/opmap$j-$k"
        done
        k=$((k + 1))
    done >>"$out/commands"
fi
if [ -s "$out/commands" ]; then
    xargs -P "$jobs" -L 1 "$out/one" <"$out/commands" || true
    echo "tsan: tester and options: $(wc -l <"$out/commands" | tr -d ' ') runs"
fi

# ---- the verdict ----
bad=0
for f in "$out"/*.report.*; do
    [ -f "$f" ] || continue
    n=$(grep -c '^WARNING: ThreadSanitizer\|^ThreadSanitizer: CHECK\|^FATAL' "$f" || true)
    [ "$n" -gt 0 ] || continue
    bad=$((bad + n))
    p=${f##*/}
    echo "tsan: $n report(s): $f"
    echo "    of: $(cut -c1-150 "$out/${p%%.*}.cmd")"
    grep '^SUMMARY' "$f" | sort | uniq -c | head -n 5
done
if [ -s "$out/failed" ]; then
    echo "tsan: did not end as it should:"
    sed 's/^/    /' "$out/failed"
fi
echo "tsan: $bad report(s), $(wc -l <"$out/failed" | tr -d ' ') failure(s); logs in $out"
[ $bad -eq 0 ] && [ ! -s "$out/failed" ]
