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
#   identity.sh compare DIR_A DIR_B [ROWS_A ROWS_B]   compare two recordings; ROWS_A and
#                                           ROWS_B, the row names of each side's table, mark
#                                           a row only B's table has "new row" and list the
#                                           rows only A's has as vanished (base and code
#                                           pass REF's table and BUILD's)
#   identity.sh self [BUILD]                the table twice with BUILD's runners: the same
#                                           both times, and the interpreter's digest the
#                                           JIT's on every row (the `identity` test)
#   identity.sh list OUT ROW...             (meson) write the table; a row is
#                                           :: NAME RUNNER BOARD IMAGE [ARG...]
#
# The emitted-code check: does a change leave the native code the JIT emits as it was?
# Every row, and every operating-system variant of tests/bench (built in BUILD/identity-
# bench at 64 rounds a process), is run to its end on the JIT with --jit-code (each
# compiled block's bytes, host addresses written as names) and --stats; the code files and
# the `code bytes=` totals of two runners must be equal.
#
#   identity.sh code REF [BUILD]            build REF's uam-run in a scratch worktree, run
#                                           it and BUILD's over BUILD's images, compare.
#                                           Exit 0: identical.
#   identity.sh code-record RBUILD DIR [BUILD]   the same with the runners built in RBUILD,
#                                           results into DIR (compare two with `compare`)
#
# One commit, two builds (another compiler, other flags: tools/clang.sh): no result may
# depend on what compiled the sources.
#
#   identity.sh builds RBUILD [BUILD]       the table as above by the runners built in
#                                           RBUILD and by BUILD's, over BUILD's images; and
#                                           each row's first instructions with
#                                           --save-snapshot and --record, the files equal
#                                           byte for byte. Exit 0: identical. The emitted
#                                           code is compared as well and only reported: a
#                                           lifter's call with two arguments that emit IR
#                                           emits them in its compiler's order (REDESIGN
#                                           27.2), which changes no result.
#
# REF must hold --state-digest (any commit from the one that added this script on), and
# for `code` --jit-code (any commit from the one that added `code` on).
# What the gate does not see: speed (tools/xbench.sh, the fuzz-throughput suite); boards and
# options no row uses; the fuzz harness, monitor, gdb stub and links (their own suites).
set -eu

usage() { sed -n '2,53p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }
[ $# -ge 1 ] || usage
cmd=$1
shift
tab=$(printf '\t')

record() {   # RBUILD DIR BUILD: a row's runner is the one at the same place in RBUILD
    check_runners "$1" "$3" --state-digest
    rbuild=$(cd "$1" && pwd) dir=$2 list="$3/tests/identity.list"
    ibuild=$(cd "$3" && pwd)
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

# check_runners RBUILD BUILD OPTION: every runner of the table, at its place in RBUILD,
# exists and has OPTION.
check_runners() {
    rbuild=$(cd "$1" && pwd) list="$2/tests/identity.list"
    ibuild=$(cd "$2" && pwd)
    [ -s "$list" ] || { echo "identity: no table at $list (meson compile -C $2)" >&2; exit 2; }
    cut -f2 "$list" | sort -u | while IFS= read -r r; do
        run="$rbuild${r#"$ibuild"}"
        [ -x "$run" ] || { echo "identity: no runner at $run" >&2; exit 2; }
        if ! "$run" --help 2>&1 | grep -q -e "$3"; then
            echo "identity: $run has no $3 (a commit from before it)" >&2
            exit 2
        fi
    done || exit 2
}

# os_variants BUILD: the operating-system variants of tests/bench, as rows
# (NAME<TAB>BOARD<TAB>IMAGE[<TAB>ARG...]), built in BUILD/identity-bench at 64 rounds.
os_variants() {
    bdir="$1/identity-bench"
    top=$(git rev-parse --show-toplevel)
    if [ -f "$bdir/build.ninja" ]; then
        meson configure "$bdir" -Dos_rounds=64 >"$1/identity-bench.log" 2>&1
    else
        meson setup "$bdir" "$top/tests/bench" -Dos_rounds=64 >"$1/identity-bench.log" 2>&1
    fi || { echo "identity: configuring tests/bench failed ($1/identity-bench.log)" >&2; exit 2; }
    meson compile -C "$bdir" >>"$1/identity-bench.log" 2>&1 \
        || { echo "identity: building tests/bench failed ($1/identity-bench.log)" >&2; exit 2; }
    bdir=$(cd "$bdir" && pwd)
    for f in "$bdir"/os-x86*.bin; do
        [ -f "$f" ] || continue
        n=$(basename "$f" .bin)
        printf 'bench-%s\tx86_64-ref\t%s\t--raw-base\t0\t--entry\t0\n' "$n" "$f"
    done
    for f in "$bdir"/os-ppc*.elf "$bdir"/os-mips*.elf; do
        [ -f "$f" ] || continue
        n=$(basename "$f" .elf)
        case $n in os-ppc64*) b=ppc64-ref;; os-ppc*) b=ppc-ref;; *) b=mips-ref;; esac
        printf 'bench-%s\t%s\t%s\n' "$n" "$b" "$f"
    done
}

# code_record RBUILD DIR BUILD: every row (on its runner at the same place in RBUILD) and
# every OS variant (on RBUILD's uam-run) on the JIT: DIR/NAME.code, the distinct blocks of
# --jit-code's file in the order first written, and DIR/NAME.size, how many blocks were
# written, distinct, and arena recycles, the exit status, the console's checksum and the
# code bytes --stats counted.
code_record() {
    check_runners "$1" "$3" --jit-code
    rbuild=$(cd "$1" && pwd) dir=$2 list="$3/tests/identity.list"
    ibuild=$(cd "$3" && pwd)
    rows=$(mktemp)
    # the table's rows: NAME RUNNER BOARD IMAGE ARG..., runner made RBUILD's
    while IFS= read -r row; do
        name=${row%%"$tab"*} rest=${row#*"$tab"}
        r=${rest%%"$tab"*} rest=${rest#*"$tab"}
        printf '%s\t%s\t%s\n' "$name" "$rbuild${r#"$ibuild"}" "$rest"
    done <"$list" >"$rows"
    os_variants "$ibuild" | while IFS= read -r row; do
        printf '%s\t%s\t%s\n' "${row%%"$tab"*}" "$rbuild/uam-run" "${row#*"$tab"}"
    done >>"$rows"
    rm -rf "$dir"
    mkdir -p "$dir"
    jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
    n=0
    while IFS= read -r row; do
        (
            set -f
            IFS=$tab
            # shellcheck disable=SC2086
            set -- $row
            name=$1 run=$2 board=$3 image=$4
            shift 4
            rc=0
            # shellcheck disable=SC2086
            "$run" -b "$board" --jit --stats --jit-code "$dir/$name.raw" "$@" "$image" </dev/null \
                >"$dir/$name.out" 2>"$dir/$name.err" || rc=$?
            # A block retranslated to the same code is written each time: keep each distinct
            # block once, in the order first written, and count them all.
            awk -v counts="$dir/$name.size" '
                function put() { if (rec != "" && !(rec in seen)) { seen[rec] = 1; print rec; u++ } }
                /^block / { put(); n++; rec = $0; next }
                /^arena recycled$/ { put(); r++; rec = ""; next }
                { rec = rec "\n" $0 }
                END { put(); printf "blocks %d distinct %d arena-recycled %d\n", n, u, r > counts }
            ' "$dir/$name.raw" >"$dir/$name.code"
            {
                echo "exit $rc"
                echo "console $(cksum <"$dir/$name.out")"
                sed -n 's/^stats: .* \(code bytes=[0-9]*\)$/\1/p' "$dir/$name.err"
            } >>"$dir/$name.size"
            rm -f "$dir/$name.raw" "$dir/$name.out" "$dir/$name.err"
        ) &
        n=$((n + 1))
        [ $((n % jobs)) -ne 0 ] || wait
    done <"$rows"
    wait
    rm -f "$rows"
    echo "identity: $n runs' code recorded in $dir"
}

# build_ref REF WORK BUILD: REF's runners, built in WORK/build from a worktree at WORK/src that
# is removed when the script exits; sets work. WORK/rows.ref and WORK/rows.head get the
# names of REF's rows and of BUILD's.
build_ref() {
    top=$(git rev-parse --show-toplevel)
    rev=$(git rev-parse --verify "$1^{commit}")
    work=$2
    rm -rf "$work"
    mkdir -p "$work"
    work=$(cd "$work" && pwd)
    git -C "$top" worktree add --detach --force "$work/src" "$rev" >/dev/null 2>&1
    trap 'git -C "$top" worktree remove --force "$work/src" >/dev/null 2>&1 || true' EXIT
    echo "identity: building the runners of $(git -C "$top" log --oneline -1 "$rev")"
    meson setup "$work/build" "$work/src" >"$work/setup.log" 2>&1 \
        || { echo "identity: meson setup of $1 failed ($work/setup.log)" >&2; exit 2; }
    meson compile -C "$work/build" uam-run uam-test-run >"$work/compile.log" 2>&1 \
        || { echo "identity: building $1 failed ($work/compile.log)" >&2; exit 2; }
    # The names of REF's own rows, from the command that writes its table (none: REF has no
    # table target, and no row is marked)
    ninja -C "$work/build" -t commands tests/identity.list 2>/dev/null | grep -F 'identity.sh list' \
        | tail -n 1 | tr ' ' '\n' | awk 'p { print; p = 0 } $0 == "::" { p = 1 }' \
        >"$work/rows.ref" || true
    cut -f1 "$3/tests/identity.list" >"$work/rows.head"
}

# files_record RBUILD DIR BUILD: every row's first instructions, by both backends, with a
# snapshot at the stop (NAME.BACKEND.snap) and the run's record log (NAME.BACKEND.log): what
# the runners write, padding and all. Run in DIR, so that no line names it.
files_record() {
    rbuild=$(cd "$1" && pwd) ibuild=$(cd "$3" && pwd)
    rm -rf "$2"
    mkdir -p "$2"
    jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
    n=0
    while IFS= read -r row; do
        for backend in interp jit; do
            (
                cd "$2"
                set -f
                IFS=$tab
                # shellcheck disable=SC2086
                set -- $row
                out=$1.$backend run="$rbuild${2#"$ibuild"}" board=$3 image=$4
                shift 4
                jit=""
                [ "$backend" = jit ] && jit=--jit
                rc=0
                # shellcheck disable=SC2086
                "$run" -b "$board" $jit "$@" -n 50000 --save-snapshot "$out.snap" \
                    --record "$out.log" "$image" </dev/null >"$out.out" 2>"$out.err" || rc=$?
                echo "exit $rc" >>"$out.err"
                # no snapshot: the two sides would agree on nothing
                [ -s "$out.snap" ] && [ -s "$out.log" ] || echo "$out" >>missing
            ) &
            n=$((n + 1))
            [ $((n % jobs)) -ne 0 ] || wait
        done
    done <"$ibuild/tests/identity.list"
    wait
    if [ -f "$2/missing" ]; then
        echo "identity: no snapshot or no log from:" $(sort "$2/missing")
        rm -f "$2/missing"
    fi
    echo "identity: $n runs' snapshots and logs recorded in $2"
}

# row_of FILE: the row a recorded file is of (NAME.interp.out, NAME.jit.err, NAME.code, ...).
row_of() {
    f=${1##*/}
    case $f in
    *.interp.out|*.interp.err|*.jit.out|*.jit.err) f=${f%.*}; echo "${f%.*}" ;;
    *) echo "${f%.*}" ;;
    esac
}

compare() {   # DIR_A DIR_B [ROWS_A ROWS_B]
    new="" gone=""
    if [ $# -ge 4 ] && [ -s "$3" ]; then   # rows only B's table has, rows only A's has
        new=$(sort -u "$3" | comm -13 - "$(sort -u "$4" >"$4.sorted"; echo "$4.sorted")")
        gone=$(sort -u "$3" | comm -23 - "$4.sorted")
        rm -f "$4.sorted"
    fi
    rc=0
    if diff -r "$1" "$2" >"$2.diff" 2>&1; then
        rm -f "$2.diff"
        echo "identity: identical ($(ls "$1" | wc -l) files)"
    else
        echo "identity: DIFFERENT. Runs that differ:"
        # the rows of both tables first, then the new rows' runs
        grep -e '^diff ' -e '^Only in ' "$2.diff" | while IFS= read -r l; do
            f=${l##* }
            if [ -n "$new" ] && printf '%s\n' "$new" | grep -qxF "$(row_of "$f")"; then
                echo "1  new row: $l"
            else
                echo "0  $l"
            fi
        done | sort -s -k1,1 | cut -c2- | head -40
        echo "identity: the full diff is in $2.diff"
        rc=1
    fi
    # shellcheck disable=SC2086
    [ -z "$new" ] || echo "identity: new rows (in this table, not in the base's; run on both):" $new
    # shellcheck disable=SC2086
    [ -z "$gone" ] || echo "identity: vanished rows (in the base's table, not in this one; not run):" $gone
    return $rc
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
    [ $# -eq 2 ] || [ $# -eq 4 ] || usage
    compare "$@"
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
    build=${2:-build}
    build_ref "$1" "$build/identity" "$build"
    record "$work/build" "$work/base" "$build"
    record "$build" "$work/head" "$build"
    compare "$work/base" "$work/head" "$work/rows.ref" "$work/rows.head"
    ;;
code-record)
    [ $# -ge 2 ] || usage
    code_record "$1" "$2" "${3:-$1}"
    ;;
code)
    [ $# -ge 1 ] || usage
    build=${2:-build}
    build_ref "$1" "$build/identity-code" "$build"
    code_record "$work/build" "$work/base" "$build"
    code_record "$build" "$work/head" "$build"
    compare "$work/base" "$work/head" "$work/rows.ref" "$work/rows.head"
    ;;
builds)
    [ $# -ge 1 ] || usage
    build=${2:-build}
    work="$(cd "$build" && pwd)/identity-builds"
    rm -rf "$work"
    mkdir -p "$work"
    bad=0
    for what in record files_record; do
        "$what" "$1" "$work/$what.other" "$build"
        "$what" "$build" "$work/$what.build" "$build"
        compare "$work/$what.other" "$work/$what.build" || bad=1
    done
    code_record "$1" "$work/code.other" "$build"
    code_record "$build" "$work/code.build" "$build"
    same=0 all=0
    for f in "$work"/code.build/*.code; do
        all=$((all + 1))
        ! cmp -s "$f" "$work/code.other/${f##*/}" || same=$((same + 1))
    done
    echo "identity: the emitted code of $same of $all runs is the same (reported only)"
    [ $bad -eq 0 ] || exit 1
    rm -rf "$work"
    ;;
*) usage ;;
esac
