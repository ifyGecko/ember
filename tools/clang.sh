#!/bin/sh
# The second compiler: ember built by clang with its warnings as errors, and the whole suite
# run on that build (docs/architecture.md, "Hosts"). What a run gives may not depend on the
# compiler, so with --against the two builds' runs are compared as well: results, the JIT's
# code, snapshots and record logs (identity.sh builds).
#
#   clang.sh [--sanitize] [--against OTHER] [--jobs N] [BUILD]
#
#   BUILD         a build directory of its own (default: build-clang, with --sanitize
#                 build-clang-asan), set up if it is not there and brought up to date; one
#                 another compiler made is refused, and with --sanitize one without sanitizers
#   --sanitize    with the address and undefined-behaviour sanitizers. Every program's
#                 reports are kept in files, so one that a test's script hides counts too
#   --against OTHER   then compare with the build in OTHER (build, say): of the same sources
#   --jobs N      so many at once (default: two thirds of the processors, 8 at most)
#
# The compiler is $CC if that is set, else clang: CC=clang-19 tools/clang.sh.
# For the thread sanitizer: CC=clang tools/tsan.sh.
#
# Exit 0: no warning, every test ended as it should, no report, no difference. 1: one did
# not. 2: it could not be run.
set -eu

usage() { sed -n '2,/^set -eu/p' "$0" | sed -e '$d' -e 's/^# \{0,1\}//' >&2; exit 2; }
top=$(cd "$(dirname "$0")/.." && pwd)
sanitize="" against="" jobs="" build=""
while [ $# -gt 0 ]; do
    case $1 in
    --sanitize) sanitize=1 ;;
    --against) [ $# -ge 2 ] || usage; against=$2; shift ;;
    --jobs)
        [ $# -ge 2 ] || usage
        case $2 in ''|0|*[!0-9]*) usage ;; esac
        jobs=$2; shift ;;
    -*) usage ;;
    *) [ -z "$build" ] || usage; build=$1 ;;
    esac
    shift
done
build=${build:-build-clang${sanitize:+-asan}}
if [ -z "$jobs" ]; then
    jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
    jobs=$((jobs * 2 / 3))
    [ $jobs -ge 1 ] || jobs=1
    [ $jobs -le 8 ] || jobs=8
fi
[ -z "$against" ] || [ -s "$against/tests/identity.list" ] \
    || { echo "clang: $against is no build of ember with its tests" >&2; exit 2; }

# ---- the build ----
if [ ! -e "$build/build.ninja" ]; then
    CC=${CC:-clang} meson setup "$build" "$top" \
        ${sanitize:+-Db_sanitize=address,undefined} >/dev/null \
        || { echo "clang: meson setup $build failed" >&2; exit 2; }
fi
build=$(cd "$build" && pwd)
meson introspect "$build" --compilers | grep -q '"id": "clang"' \
    || { echo "clang: $build was not set up with clang; name another directory" >&2; exit 2; }
if [ -n "$sanitize" ] && ! grep -q -e '-fsanitize=address,undefined' "$build/build.ninja"; then
    echo "clang: $build has no sanitizers; name another directory" >&2
    exit 2
fi
out="$build/clang-logs"
rm -rf "$out"
mkdir -p "$out"
if ! ninja -C "$build" -j "$jobs" -k 0 all meson-test-prereq >"$out/build.out" 2>&1; then
    grep -E '(error|warning): ' "$out/build.out" | sort -u >&2 || tail -n 20 "$out/build.out" >&2
    echo "clang: the build failed ($out/build.out)" >&2
    exit 1
fi

# ---- the suite ----
bad=0
set --
if [ -n "$sanitize" ]; then
    ASAN_OPTIONS="log_path=$out/report"
    UBSAN_OPTIONS="halt_on_error=0 print_stacktrace=1 log_path=$out/report"
    export ASAN_OPTIONS UBSAN_OPTIONS
    set -- --timeout-multiplier 5
fi
meson test -C "$build" --no-rebuild --num-processes "$jobs" --logbase clang "$@" \
    >"$out/suite.out" 2>&1 || bad=1
grep -E ' (FAIL|TIMEOUT|ERROR|UNEXPECTEDPASS) ' "$out/suite.out" | sort -u || true
grep -E '^(Ok|Expected Fail|Fail|Unexpected Pass|Skipped|Timeout):' "$out/suite.out" \
    || { echo "clang: the suite did not run ($out/suite.out)" >&2; exit 2; }
if [ -n "$sanitize" ]; then
    n=$(find "$out" -name 'report.*' | wc -l)
    if [ "$n" -gt 0 ]; then
        bad=1
        grep -hE 'runtime error:|^SUMMARY' "$out"/report.* | sort | uniq -c | sort -rn | head -n 40
    fi
    echo "clang: $n program(s) with a sanitizer report"
fi

# ---- the other compiler's results ----
if [ -n "$against" ]; then
    "$top/tools/identity.sh" builds "$build" "$against" || bad=1
fi
[ $bad -eq 0 ] && echo "clang: as it should be; logs in $out" || echo "clang: NOT as it should be; logs in $out"
exit $bad
