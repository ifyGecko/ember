#!/bin/sh
# The identity gate: does a change leave what a guest sees on the reference boards exactly
# as it was? Every row of the snapshot checks' table (tests/meson.build: a board, an image,
# the runner arguments) is run to its end on the interpreter and on the JIT, and three
# things are kept per run: the console output, the hart state at exit (-d), and the digest
# of the whole guest state (--state-digest: component state and memory). Two runners give
# the same guest-visible results on these rows if and only if those files are equal.
#
#   identity.sh base REF [BUILD]      build REF's uam-run in a scratch worktree, run it and
#                                     BUILD's (default: build) over BUILD's images, compare.
#                                     Exit 0: identical. This is the gate.
#   identity.sh record RBUILD DIR [BUILD]   run the table with the runners built in RBUILD
#                                           over BUILD's images, results into DIR
#   identity.sh compare DIR_A DIR_B         compare two recordings
#   identity.sh self [BUILD]                the table twice with BUILD's runners: the same
#                                           both times, and the interpreter's digest the
#                                           JIT's on every row (the `identity` test)
#   identity.sh list OUT ROW...             (meson) write the table; a row is
#                                           :: NAME RUNNER BOARD IMAGE [ARG...]
#
# REF must hold --state-digest (any commit from the one that added this script on).
# What the gate does not see: speed (tools/xbench.sh, the fuzz-throughput suite); boards and
# options no row uses; the fuzz harness, monitor, gdb stub and links (their own suites).
set -eu

usage() { sed -n '2,23p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }
[ $# -ge 1 ] || usage
cmd=$1
shift
tab=$(printf '\t')

record() {   # RBUILD DIR BUILD: a row's runner is the one at the same place in RBUILD
    rbuild=$(cd "$1" && pwd) dir=$2 list="$3/tests/identity.list"
    ibuild=$(cd "$3" && pwd)
    [ -s "$list" ] || { echo "identity: no table at $list (meson compile -C $3)" >&2; exit 2; }
    cut -f2 "$list" | sort -u | while IFS= read -r r; do
        run="$rbuild${r#"$ibuild"}"
        [ -x "$run" ] || { echo "identity: no runner at $run" >&2; exit 2; }
        if ! "$run" --help 2>&1 | grep -q -e '--state-digest'; then
            echo "identity: $run has no --state-digest (a commit from before the gate)" >&2
            exit 2
        fi
    done || exit 2
    rm -rf "$dir"
    mkdir -p "$dir"
    jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
    n=0
    while IFS= read -r row; do
        for backend in interp jit; do
            (
                set -f
                IFS=$tab
                # shellcheck disable=SC2086
                set -- $row
                name=$1 run="$rbuild${2#"$ibuild"}" board=$3 image=$4
                shift 4
                jit=""
                [ "$backend" = jit ] && jit=--jit
                rc=0
                # shellcheck disable=SC2086
                "$run" -b "$board" $jit -d --state-digest "$@" "$image" </dev/null \
                    >"$dir/$name.$backend.out" 2>"$dir/$name.$backend.err" || rc=$?
                echo "exit $rc" >>"$dir/$name.$backend.err"
            ) &
            n=$((n + 1))
            [ $((n % jobs)) -ne 0 ] || wait
        done
    done <"$list"
    wait
    echo "identity: $n runs recorded in $dir"
}

compare() {   # DIR_A DIR_B
    if diff -r "$1" "$2" >"$2.diff" 2>&1; then
        rm -f "$2.diff"
        echo "identity: identical ($(ls "$1" | wc -l) files)"
        return 0
    fi
    echo "identity: DIFFERENT. Runs that differ:"
    grep -e '^diff ' -e '^Only in ' "$2.diff" | sed 's/^/  /' | head -40
    echo "identity: the full diff is in $2.diff"
    return 1
}

case $cmd in
list)
    out=$1
    shift
    : >"$out"
    line=""
    for a in "$@"; do
        if [ "$a" = "::" ]; then
            [ -z "$line" ] || printf '%s\n' "$line" >>"$out"
            line=""
        else
            case $a in *"$tab"*) echo "identity: a tab in '$a'" >&2; exit 2 ;; esac
            # meson names images relative to the build directory it runs this in
            if [ -f "$a" ]; then case $a in /*) ;; *) a="$PWD/$a" ;; esac; fi
            line="${line:+$line$tab}$a"
        fi
    done
    [ -z "$line" ] || printf '%s\n' "$line" >>"$out"
    ;;
record)
    [ $# -ge 2 ] || usage
    record "$1" "$2" "${3:-$1}"
    ;;
compare)
    [ $# -eq 2 ] || usage
    compare "$1" "$2"
    ;;
self)
    build=${1:-build}
    work="$build/identity-self"
    record "$build" "$work/a" "$build" >/dev/null
    record "$build" "$work/b" "$build" >/dev/null
    compare "$work/a" "$work/b" || exit 1
    bad=0
    for f in "$work"/a/*.interp.err; do
        j="${f%.interp.err}.jit.err"
        d=$(grep '^uam-run: state digest' "$f" || true)
        if [ -z "$d" ] || [ "$d" != "$(grep '^uam-run: state digest' "$j" || true)" ]; then
            echo "identity: $(basename "$f" .interp.err): interpreter and JIT digests differ or are missing"
            bad=1
        fi
    done
    [ $bad -eq 0 ] || exit 1
    rm -rf "$work"
    ;;
base)
    [ $# -ge 1 ] || usage
    ref=$1 build=${2:-build}
    top=$(git rev-parse --show-toplevel)
    rev=$(git rev-parse --verify "$ref^{commit}")
    work="$build/identity"
    rm -rf "$work"
    mkdir -p "$work"
    work=$(cd "$work" && pwd)
    git -C "$top" worktree add --detach --force "$work/src" "$rev" >/dev/null 2>&1
    trap 'git -C "$top" worktree remove --force "$work/src" >/dev/null 2>&1 || true' EXIT
    echo "identity: building the runners of $(git -C "$top" log --oneline -1 "$rev")"
    meson setup "$work/build" "$work/src" >"$work/setup.log" 2>&1 \
        || { echo "identity: meson setup of $ref failed ($work/setup.log)" >&2; exit 2; }
    meson compile -C "$work/build" uam-run uam-test-run >"$work/compile.log" 2>&1 \
        || { echo "identity: building $ref failed ($work/compile.log)" >&2; exit 2; }
    record "$work/build" "$work/base" "$build"
    record "$build" "$work/head" "$build"
    compare "$work/base" "$work/head"
    ;;
*) usage ;;
esac
