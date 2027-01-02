#!/bin/sh
# no-host-float.sh SRCROOT LIB [--object ARCHIVE SOURCE]... CC...: the software float core
# uses no floating point of the host, nor do the ISA modules' FPU files that compute on it.
# Three checks, so that no one compiler's behaviour is trusted:
#
#   sources       the files below (comments included) name no floating-point type (the whole
#                 words "float" and "double"), include none of <math.h> <fenv.h> <float.h>
#                 <complex.h> <tgmath.h>, call no __builtin_ of inf, nan, huge, fabs, sqrt or
#                 fma; the compiler's 128-bit integer appears only in src/fp/fp_int.h, behind
#                 its one switch
#   symbols       LIB needs nothing from outside itself but the allowed names below (a
#                 software floating-point call such as __adddf3 or a libm name fails)
#   instructions  LIB's disassembly has no x87 instruction and no SSE/AVX arithmetic or
#                 conversion (x86-64), no floating-point instruction (AArch64); register
#                 moves are not counted
#
# A positive control first: a two-line file adding two values of the host's binary64 type,
# compiled with CC, must be caught by the symbol or the instruction check, else the check
# cannot see floating point and fails. nm and objdump: $NM and $OBJDUMP, else the ones CC
# names (-print-prog-name), else the ones for CC's target; neither found: exit 77 (skip).
#
# --object ARCHIVE SOURCE: the object of SOURCE (a file name, x86_x87.c) inside ARCHIVE (an
# ISA module's library) gets the instruction check, and a symbol check of its own: it may
# need the core's names (uam_*), its module's (the prefix of SOURCE up to its first "_")
# and the allowed names, nothing else (no libm, no software floating-point call).
#
# The source list: each FPU file of an ISA module joins it once that module computes on
# the core.
files="src/fp/*.c src/fp/*.h include/uam/fp.h isa/xtensa/xtensa_fpu.c isa/ppc32/ppc_fpu.c
isa/mips32/mips_fpu.c isa/x86/x86_sse_fp.c isa/x86/x86_x87.c isa/spu/spu_fp.c"
allowed="memcpy memset memmove __stack_chk_fail __udivti3 __umodti3 __divti3 __modti3
_GLOBAL_OFFSET_TABLE_"

root=$1 lib=$2
shift 2
objects=""
while [ "$1" = --object ]; do
    [ $# -ge 3 ] || break
    objects="$objects $2:$3"
    shift 3
done
if [ -z "$root" ] || [ -z "$lib" ] || [ $# -eq 0 ]; then
    echo "usage: no-host-float.sh SRCROOT LIB [--object ARCHIVE SOURCE]... CC..." >&2
    exit 2
fi
fail=0
machine=$("$@" -dumpmachine 2>/dev/null)

tool() {        # tool NAME: the binutils program for CC's target
    t=$("$@" -print-prog-name="$name" 2>/dev/null)
    case $t in
    */*) [ -x "$t" ] && { echo "$t"; return; } ;;
    esac
    if [ -n "$machine" ] && command -v "$machine-$name" >/dev/null 2>&1; then
        echo "$machine-$name"
        return
    fi
    if [ -n "$t" ] && command -v "$t" >/dev/null 2>&1; then
        echo "$t"
        return
    fi
}
name=nm; NM=${NM:-$(tool "$@")}
name=objdump; OBJDUMP=${OBJDUMP:-$(tool "$@")}
if [ -z "$NM" ] || [ -z "$OBJDUMP" ]; then
    echo "no-host-float: no nm or objdump for $machine: skipped"
    exit 77
fi

# ---- sources ----------------------------------------------------------------------------
cd "$root" || exit 2
for f in $files; do
    [ -f "$f" ] || { echo "no-host-float: $f: no such file" >&2; fail=1; continue; }
    if out=$(grep -nw -E 'float|double' "$f"); then
        echo "no-host-float: $f names a floating-point type:" >&2
        echo "$out" | head -5 >&2
        fail=1
    fi
    if out=$(grep -nE '#[[:space:]]*include[[:space:]]*<(math|fenv|float|complex|tgmath)\.h>' "$f"); then
        echo "no-host-float: $f includes a floating-point header:" >&2
        echo "$out" | head -5 >&2
        fail=1
    fi
    if out=$(grep -nE '__builtin_[A-Za-z0-9_]*(inf|nan|huge|fabs|sqrt|fma)' "$f"); then
        echo "no-host-float: $f calls a floating-point builtin:" >&2
        echo "$out" | head -5 >&2
        fail=1
    fi
    if [ "$f" != src/fp/fp_int.h ] && out=$(grep -n '__int128' "$f"); then
        echo "no-host-float: $f uses __int128 outside src/fp/fp_int.h:" >&2
        echo "$out" | head -5 >&2
        fail=1
    fi
done
cd - >/dev/null || exit 2

# ---- symbols and instructions -------------------------------------------------------------

bad_symbols() {     # bad_symbols OBJECT-OR-ARCHIVE: undefined names not allowed
    defined=$("$NM" --defined-only "$1" 2>/dev/null | awk 'NF >= 3 { print $3 }' | sort -u)
    "$NM" -u "$1" 2>/dev/null | awk '$1 == "U" { print $2 }' | sort -u | while read -r s; do
        case $s in
        __asan_*|__ubsan_*|__sanitizer_*) continue ;;
        esac
        ok=0
        for a in $allowed; do
            [ "$s" = "$a" ] && ok=1
        done
        [ $ok = 1 ] && continue
        echo "$defined" | grep -qx "$s" && continue
        echo "$s"
    done
}

bad_insns() {       # bad_insns OBJECT-OR-ARCHIVE: floating-point mnemonics
    case $machine in
    x86_64*|amd64*|i?86*)
        re='^(f[a-z0-9]+|v?(add|sub|mul|div|sqrt|min|max|cmp|comi|ucomi|rcp|rsqrt|round|fmadd|fmsub|fnmadd|fnmsub)[a-z0-9]*(ss|sd|ps|pd)|v?cvt[a-z0-9]*)$' ;;
    aarch64*|arm64*)
        re='^(f[a-z0-9.]*|scvtf|ucvtf)$' ;;
    *)
        return 0 ;;
    esac
    # an AArch64 fmov to or from a general register is a register move (a vector popcount's
    # result, say), not floating point; an x86 segment prefix the disassembler prints on its
    # own (fs, in the padding of a sanitizer's code) is no instruction: what follows it is
    "$OBJDUMP" -d --no-show-raw-insn "$1" 2>/dev/null \
        | awk -F'\t' 'NF >= 2 && $1 ~ /^ *[0-9a-f]+:$/ {
              n = split($2, w, " ")
              if (w[1] == "fs" || w[1] == "gs") { if (n < 2) next; w[1] = w[2] }
              if (w[1] == "fmov" && $3 ~ /(^|[ ,])[wx]([0-9]+|zr)(,|$)/) next
              print w[1] }' \
        | grep -E "$re" | sort | uniq -c
}

tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT
printf 'double fp_control(double a, double b);\ndouble fp_control(double a, double b) { return a + b; }\n' \
    > "$tmp/control.c"
if ! "$@" -c -O1 "$tmp/control.c" -o "$tmp/control.o" 2>"$tmp/err"; then
    echo "no-host-float: the positive control does not compile:" >&2
    head -5 "$tmp/err" >&2
    exit 1
fi
cs=$(bad_symbols "$tmp/control.o")
ci=$(bad_insns "$tmp/control.o")
if [ -z "$cs" ] && [ -z "$ci" ]; then
    echo "no-host-float: the check cannot see floating point (positive control not caught on $machine)" >&2
    exit 1
fi
echo "no-host-float: positive control caught on $machine:" $cs $(echo "$ci" | awk '{ print $2 }')

if [ ! -f "$lib" ]; then
    echo "no-host-float: $lib: no such file" >&2
    exit 1
fi
bs=$(bad_symbols "$lib")
if [ -n "$bs" ]; then
    echo "no-host-float: $lib needs names outside the allowed list:" >&2
    echo "$bs" >&2
    fail=1
fi
bi=$(bad_insns "$lib")
if [ -n "$bi" ]; then
    echo "no-host-float: $lib has floating-point instructions:" >&2
    echo "$bi" >&2
    fail=1
fi
[ $fail = 0 ] && echo "no-host-float: sources, symbols and instructions of $(basename "$lib") clean ($machine)"

# ---- the ISA modules' objects ------------------------------------------------------------
name=ar; AR=${AR:-$(tool "$@")}
for pair in $objects; do
    archive=${pair%%:*} source=${pair#*:}
    case $archive in
    /*) ;;
    *) archive="$PWD/$archive" ;;
    esac
    prefix=${source%%_*}
    member=$("$AR" t "$archive" 2>/dev/null | grep -E "(^|_)$source\.o\$" | head -1)
    if [ -z "$AR" ] || [ -z "$member" ]; then
        echo "no-host-float: $source: no object in $archive" >&2
        fail=1
        continue
    fi
    mkdir "$tmp/x" && (cd "$tmp/x" && "$AR" x "$archive" "$member") || { fail=1; continue; }
    obj="$tmp/x/$member"
    os=$(bad_symbols "$obj" | grep -v -E "^(uam_|${prefix}_)")
    if [ -n "$os" ]; then
        echo "no-host-float: $source needs names outside the core, its module and the allowed list:" >&2
        echo "$os" >&2
        fail=1
    fi
    oi=$(bad_insns "$obj")
    if [ -n "$oi" ]; then
        echo "no-host-float: $source has floating-point instructions:" >&2
        echo "$oi" >&2
        fail=1
    fi
    [ -z "$os" ] && [ -z "$oi" ] && echo "no-host-float: symbols and instructions of $source clean ($machine)"
    rm -rf "$tmp/x"
done
exit $fail
