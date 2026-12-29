#!/bin/sh
# arith-check.sh LIB CC...: the 3D library computes only what gives the same bits on every
# host (src/gfx/gfx_int.h, the arithmetic rules).
#
#   symbols       LIB needs nothing from outside itself but the allowed names below: no libm
#                 function, no software floating-point call
#   instructions  LIB's disassembly fuses no multiply with an add (-ffp-contract=off) and has
#                 no x87 arithmetic and no reciprocal estimate (x86-64, AArch64)
#
# A positive control first: a function of a * b + c compiled with CC and contraction asked
# for must be caught, else the check cannot see a fused operation and fails. nm and objdump:
# $NM and $OBJDUMP, else the ones for CC's target; neither found: exit 77 (skip).
allowed="calloc free memcmp bcmp memcpy memset memmove __stack_chk_fail __stack_chk_guard
_GLOBAL_OFFSET_TABLE_"

lib=$1
[ $# -ge 2 ] || { echo "usage: arith-check.sh LIB CC..." >&2; exit 2; }
shift
machine=$("$@" -dumpmachine 2>/dev/null)

tool() {        # tool NAME CC...: the binutils program for CC's target
    n=$1
    shift
    t=$("$@" -print-prog-name="$n" 2>/dev/null)
    for c in "$t" "$machine-$n"; do
        [ -n "$c" ] && command -v "$c" >/dev/null 2>&1 && { echo "$c"; return; }
    done
}
NM=${NM:-$(tool nm "$@")}
OBJDUMP=${OBJDUMP:-$(tool objdump "$@")}
if [ -z "$NM" ] || [ -z "$OBJDUMP" ]; then
    echo "arith-check: no nm or objdump for $machine: skipped"
    exit 77
fi
case $machine in
x86_64*|amd64*)
    fused='vfn?m(add|sub)[a-z0-9]*' other='|f(add|mul|div|sub|sqrt)[a-z]*|v?(rcp|rsqrt)[a-z0-9]*'
    fma=-mfma ;;
aarch64*|arm64*)
    fused='fn?m(add|sub)|fml[as][a-z0-9.]*' other='|fr(ecp|sqrt)[es][a-z0-9.]*'
    fma= ;;
*)
    echo "arith-check: no instruction list for $machine: skipped"
    exit 77 ;;
esac

insns() {       # insns OBJECT-OR-ARCHIVE: the instructions that are not allowed
    "$OBJDUMP" -d --no-show-raw-insn "$1" 2>/dev/null \
        | awk -F'\t' 'NF >= 2 && $1 ~ /^ *[0-9a-f]+:$/ { split($2, w, " "); print w[1] }' \
        | grep -E "^($fused$other)\$" | sort | uniq -c
}

tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT
printf 'float f(float a, float b, float c);\nfloat f(float a, float b, float c) { return a * b + c; }\n' \
    > "$tmp/control.c"
if ! "$@" -c -O2 $fma -ffp-contract=fast "$tmp/control.c" -o "$tmp/control.o" 2>"$tmp/err"; then
    echo "arith-check: the positive control does not compile:" >&2
    head -5 "$tmp/err" >&2
    exit 1
fi
if [ -z "$(insns "$tmp/control.o")" ]; then
    echo "arith-check: the check cannot see a fused multiply-add on $machine" >&2
    exit 1
fi

fail=0
[ -f "$lib" ] || { echo "arith-check: $lib: no such file" >&2; exit 1; }
"$NM" --defined-only "$lib" 2>/dev/null | awk 'NF >= 3 { print $3 }' | sort -u > "$tmp/defined"
[ -s "$tmp/defined" ] || { echo "arith-check: $lib defines nothing" >&2; exit 1; }
for s in $("$NM" -u "$lib" 2>/dev/null | awk '$1 == "U" { print $2 }' | sort -u); do
    case " $(echo $allowed) " in *" $s "*) continue ;; esac
    case $s in __asan_*|__ubsan_*|__tsan_*|__sanitizer_*) continue ;; esac
    grep -qx "$s" "$tmp/defined" && continue
    echo "arith-check: $(basename "$lib") needs $s" >&2
    fail=1
done
bad=$(insns "$lib")
if [ -n "$bad" ]; then
    echo "arith-check: $(basename "$lib") has instructions that are not allowed:" >&2
    echo "$bad" >&2
    fail=1
fi
[ $fail = 0 ] && echo "arith-check: symbols and instructions of $(basename "$lib") clean ($machine)"
exit $fail
