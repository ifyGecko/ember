#!/bin/sh
# xbench.sh - run the cross-ISA benchmark (tests/bench) on every guest and compare
#
#   tools/xbench.sh [--runs N] [--interp] [--rounds N] [--only K] [--per-kernel [--times]]
#                   [--os [--os-rounds N]] [--check] [--run UAM_RUN] [--out DIR] [--variants LIST]
#   tools/xbench.sh --float [--interp] [--rounds N] [--copies N] [--ref UAM_RUN] [--run UAM_RUN]
#                   [--out DIR] [--variants LIST]
#
# Builds tests/bench (a meson project; rounds and the kernel passed through), runs each guest build on its
# reference board with --jit (--interp: the interpreter) under tools/jitbench.sh, and
# checks its console against the host build's. Every guest does the same work, so
# time_s is the number to compare across ISAs; vs_best is it divided by the fastest
# guest's. Prints one tab-separated row per guest:
#
#   variant board guest_insns time_s MIPS vs_best host_insn_per_guest translate_s ok
#
# --per-kernel instead runs each kernel on its own and prints, for each kernel, every
# guest's time divided by the fastest guest's on that kernel, and last the geometric
# mean of those ratios per guest (1.00 everywhere would be perfect parity). --times also
# prints each kernel's time_s per guest, and their geometric mean: the table to compare two
# builds by, as the ratios hide a change that speeds up every guest alike.
#
# --os runs the operating-system workload instead (tests/bench/os.c: a kernel and user
# processes, system calls, a timer, page remapping, address-space switches) on mips-ref,
# x86_64-ref and ppc-ref, each variant checked against its own host build, in the default
# table: os-mips, os-x86, os-ppc (two processes, a switch every 64 rounds) and, for each
# ISA, the variants of REDESIGN 18.5: -m4 (four processes, a switch every 8 rounds), -h4
# (four, every round), -h8 (eight, every round, smaller working sets), -h4p and -h8p (as
# -h4 and -h8 with each process's code a private copy at the same address) and on x86-64
# -kpti (as -m4 with the root reloaded at every kernel entry and exit, the kernel not
# global); tests/bench/meson.build has their parameters. --os-rounds sets the rounds per
# process of every variant (default: 10000 for the first three, 5000 for the others).
#
# --float runs the float and vector kernels instead (tests/bench/fbench.c; REDESIGN 20.11
# and 20.12), each kernel on its own, on x86_64-ref with SSE scalar float (x86) and with the
# x87 (x87), on ppc-ref (ppc) and on pic32-ref model mz (pic32mz), at fbench.c's full rounds
# unless --rounds says otherwise. The runner is copied --copies times (default 4) and the
# copies run in turn, pinned to one processor (taskset -c 4, where taskset is found); with
# --ref, as many copies of a second runner (the build to compare with) run interleaved with
# them, copy by copy. Each kernel's time is the median of its copies' `stats: time=`.
# Prints one tab-separated row per kernel and variant:
#
#   kernel variant guest_insns time_s MIPS [ref_s ratio] ok
#
# ratio is time_s / ref_s, the figure 20.11's bars are set on. ok: every copy (and every copy
# of the reference) printed the same console, and on x86 the host build's (whose float is
# the guest's); WRONG otherwise.
#
# --check is the quick correctness run of `meson test --suite bench`: 2 rounds, one run
# each, with the interpreter and with the JIT (the operating-system workload too, in 64
# rounds).
#
# Builds go to DIR (default build/firmware-bench), DIR-kN per kernel, DIR-check.
# Variants (default all; with --float: x86 x87 ppc pic32mz): rv32 mips mipsel arm thumb thumb-be ppc x86 avr avr32a avr32b
#   pic32mx pic32mm pic32mz lx106 lx6 lx7
# (the AVR32 ones only when tests/bench built them: an AVR32 toolchain, AVR32_CROSS; the
# Xtensa ones likewise: XTENSA_LX106_CROSS, XTENSA_LX6_CROSS, XTENSA_LX7_CROSS; these and
# RISCV_CROSS, MIPS_CROSS, MIPSEL_CROSS, ARM_CROSS, PPC_CROSS, X86_CROSS, AVR_CROSS, SDCC,
# SDASZ80 in the environment name the toolchains, as tests/bench/meson_options.txt does), and
# with --check also mcs51, 6502, 65c02 and z80 (when SDCC built them): the 8051 needs some
# 450 million instructions a round, the 6502 some 180 million and the Z80 some 137 million
# (SDCC's 64-bit arithmetic), hundreds of times RV32's, so timing them takes --variants
# (and a small --rounds); with --check also every operating-system variant (os-*), which
# --os runs alone.
# Exits non-zero if any guest's console differs from the host build's.
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
runs=5 mode=--jit rounds= os_rounds= only= per_kernel=0 times=0 check=0 os=0 run=$here/build/uam-run
float=0 copies=4 ref=
base=$here/build/firmware-bench
variants=
while [ $# -gt 0 ]; do
    case $1 in
    --runs) runs=$2; shift 2;;
    --interp) mode=; shift;;
    --rounds) rounds=$2; shift 2;;
    --only) only=$2; shift 2;;
    --per-kernel) per_kernel=1; shift;;
    --times) times=1; shift;;
    --os) os=1; shift;;
    --os-rounds) os_rounds=$2; shift 2;;
    --check) check=1 rounds=2 os_rounds=64 runs=1; shift;;
    --run) run=$2; shift 2;;
    --out) base=$2; shift 2;;
    --variants) variants=$2; shift 2;;
    --float) float=1; shift;;
    --copies) copies=$2; shift 2;;
    --ref) ref=$2; shift 2;;
    *) echo "xbench.sh: unknown option $1" >&2; exit 2;;
    esac
done

if [ -z "$variants" ] && [ $float = 1 ]; then
    variants="x86 x87 ppc pic32mz"
elif [ -z "$variants" ]; then
    variants="rv32 mips mipsel arm thumb thumb-be ppc x86 avr avr32a avr32b pic32mx pic32mm pic32mz lx106 lx6 lx7"
    os_all="os-mips os-x86 os-ppc"
    for v in m4 h4 h8 h4p h8p; do os_all="$os_all os-mips-$v os-x86-$v os-ppc-$v"; done
    os_all="$os_all os-x86-kpti"
    [ $check = 0 ] || variants="$variants mcs51 6502 65c02 z80 $os_all"
    [ $os = 0 ] || variants=$os_all
fi

if command -v sha256sum >/dev/null 2>&1; then sha256() { sha256sum; }; else sha256() { shasum -a 256; }; fi

tmp=$(mktemp -d)
: > "$tmp/rows"
trap 'rm -rf "$tmp"' EXIT

# build_bench DIR [KERNEL]: configure tests/bench in DIR (again, if the work changed) and build it.
build_bench() {
    set -- "$1" "-Drounds=${rounds:-0}" "-Donly=${2:--1}" "-Dos_rounds=${os_rounds:-0}"
    for v in RISCV_CROSS MIPS_CROSS MIPSEL_CROSS ARM_CROSS PPC_CROSS X86_CROSS AVR_CROSS AVR32_CROSS \
             XTENSA_LX106_CROSS XTENSA_LX6_CROSS XTENSA_LX7_CROSS SDCC SDASZ80; do
        eval "val=\${$v-}"
        [ -z "$val" ] || set -- "$@" "-D$(echo $v | tr A-Z a-z)=$val"
    done
    if [ -f "$1/build.ninja" ]; then
        dir=$1; shift
        meson configure "$dir" "$@" > "$tmp/build.log" 2>&1 || { cat "$tmp/build.log" >&2; exit 1; }
    else
        dir=$1
        meson setup "$@" "$here/tests/bench" > "$tmp/build.log" 2>&1 || { cat "$tmp/build.log" >&2; exit 1; }
    fi
    meson compile -C "$dir" > "$tmp/build.log" 2>&1 || { cat "$tmp/build.log" >&2; exit 1; }
}

# run_all ONLY ROWS [SUFFIX]: build (kernel ONLY, or all when empty) into its own
# directory and append "board<TAB>jitbench row<TAB>ok" for every variant to ROWS.
run_all() {
    out=$base${1:+-k$1}${3:-}
    build_bench "$out" "$1"
    bench_ref=$("$out/bench-host" | sha256 | cut -c1-12)
    for v in $variants; do
        extra= ref=$bench_ref
        case $v in
        rv32)     board=rv32-ref   img=bench-rv32.elf;;
        mips)     board=mips-ref   img=bench-mips.elf;;
        mipsel)   board=mipsel-ref img=bench-mipsel.elf;;
        arm)      board=arm-ref    img=bench-arm.elf;;
        thumb)    board=arm-ref    img=bench-thumb.elf;;
        thumb-be) board=armeb-ref  img=bench-thumb-be.elf;;
        ppc)      board=ppc-ref    img=bench-ppc.elf;;
        x86)      board=x86_64-ref img=bench-x86.bin extra="--raw-base 0 --entry 0";;
        avr)      board=avr-ref    img=bench-avr.elf extra="--ram 0xFE00";;
        avr32a)   board=avr32-ref  img=bench-avr32a.elf extra="-o model=a";;
        avr32b)   board=avr32-ref  img=bench-avr32b.elf extra="-o model=b";;
        mcs51)    board=mcs51-ref  img=bench-mcs51.bin;;
        6502)     board=6502-ref   img=bench-6502.bin;;
        65c02)    board=6502-ref   img=bench-65c02.bin extra="-o model=65c02";;
        z80)      board=z80-ref    img=bench-z80.bin;;
        pic32mx)  board=pic32-ref  img=bench-pic32mx.elf extra="-o model=mx --ram 0x20000";;
        pic32mm)  board=pic32-ref  img=bench-pic32mm.elf extra="-o model=mm --ram 0x20000";;
        pic32mz)  board=pic32-ref  img=bench-pic32mz.elf extra="-o model=mz --ram 0x20000";;
        lx106)    board=xtensa-ref img=bench-lx106.elf extra="-o model=lx106";;
        lx6)      board=xtensa-ref img=bench-lx6.elf extra="-o model=lx6";;
        lx7)      board=xtensa-ref img=bench-lx7.elf extra="-o model=lx7";;
        os-mips*) board=mips-ref   img=$v.elf;;
        os-x86*)  board=x86_64-ref img=$v.bin extra="--raw-base 0 --entry 0";;
        os-ppc*)  board=ppc-ref    img=$v.elf;;
        *) echo "xbench.sh: unknown variant $v" >&2; exit 2;;
        esac
        if [ ! -f "$out/$img" ]; then
            echo "xbench.sh: $v skipped (no $img: its toolchain was not found)" >&2
            continue
        fi
        case $v in   # an operating-system variant: its own host build (os-host-SUFFIX)
        os-*) rest=${v#os-*-}; [ "$rest" = "$v" ] && sfx= || sfx=-$rest
              ref=$("$out/os-host$sfx" | sha256 | cut -c1-12);;
        esac
        # shellcheck disable=SC2086
        row=$("$here/tools/jitbench.sh" --runs "$runs" --label "$v$([ -n "$mode" ] || echo /interp)" -- \
              "$run" -b "$board" $extra $mode --stats "$out/$img")
        ok=WRONG
        [ "$(printf '%s' "$row" | cut -f11)" = "$ref" ] && ok=ok
        printf '%s\t%s\t%s\n' "$board" "$row" "$ok" >> "$2"
    done
}

# float_kernels: the --float table (see above).
float_kernels() {
    pin=
    command -v taskset >/dev/null 2>&1 && pin="taskset -c 4"
    sides="new"
    [ -z "$ref" ] || sides="new ref"
    for side in $sides; do
        [ $side = new ] && src=$run || src=$ref
        [ -x "$src" ] || { echo "xbench.sh: no runner $src" >&2; exit 2; }
        i=1
        while [ $i -le "$copies" ]; do cp "$src" "$tmp/$side-$i"; i=$((i + 1)); done
    done
    printf 'kernel\tvariant\tguest_insns\ttime_s\tMIPS%s\tok\n' "$([ -z "$ref" ] || printf '\tref_s\tratio')"
    k=0
    while :; do
        dir=$base-k$k
        build_bench "$dir" $k
        "$dir/fbench-host" > "$tmp/host"
        name=$(sed -n '1s/^fb: \([^ ]*\) .*/\1/p' "$tmp/host")
        [ "$name" != total ] || break
        for v in $variants; do
            case $v in
            x86)     args="-b x86_64-ref --raw-base 0 --entry 0" img=fbench-x86.bin;;
            x87)     args="-b x86_64-ref --raw-base 0 --entry 0" img=fbench-x87.bin;;
            ppc)     args="-b ppc-ref" img=fbench-ppc.elf;;
            pic32mz) args="-b pic32-ref -o model=mz --ram 0x20000" img=fbench-pic32mz.elf;;
            *) echo "xbench.sh: no fbench variant $v (x86 x87 ppc pic32mz)" >&2; exit 2;;
            esac
            if [ ! -f "$dir/$img" ]; then
                echo "xbench.sh: $v skipped (no $img: its toolchain was not found)" >&2
                continue
            fi
            : > "$tmp/t-new"; : > "$tmp/t-ref"; rm -f "$tmp/con"
            ok=ok
            i=1
            while [ $i -le "$copies" ]; do
                for side in $sides; do
                    # shellcheck disable=SC2086
                    $pin "$tmp/$side-$i" $args $mode --stats "$dir/$img" </dev/null \
                        >"$tmp/out" 2>"$tmp/err" || true
                    line=$(grep -a '^stats: time=' "$tmp/err" | tail -1 || true)
                    [ -n "$line" ] || { echo "xbench.sh: $v $name: no stats line:" >&2; tail -5 "$tmp/err" >&2; exit 1; }
                    echo "$line" | sed -n 's/.*time=\([0-9.]*\)s instructions=\([0-9]*\).*/\1 \2/p' >> "$tmp/t-$side"
                    [ -f "$tmp/con" ] || cp "$tmp/out" "$tmp/con"
                    cmp -s "$tmp/out" "$tmp/con" || ok=WRONG
                done
                i=$((i + 1))
            done
            [ $v != x86 ] || cmp -s "$tmp/con" "$tmp/host" || ok=WRONG
            med() { sort -n "$1" | awk '{ t[NR] = $1; n = $2 } END { m = NR % 2 ? t[(NR + 1) / 2] : (t[NR / 2] + t[NR / 2 + 1]) / 2; printf "%s %.4f %.1f", n, m, (m > 0 ? n / m / 1e6 : 0) }'; }
            set -- $(med "$tmp/t-new")
            row=$(printf '%s\t%s\t%s\t%s\t%s' "$name" "$v" "$1" "$2" "$3")
            if [ -n "$ref" ]; then
                r=$(med "$tmp/t-ref" | cut -d' ' -f2)
                row=$(printf '%s\t%s\t%s' "$row" "$r" "$(awk -v a="$2" -v b="$r" 'BEGIN { printf "%.3f", (b > 0 ? a / b : 0) }')")
            fi
            printf '%s\t%s\n' "$row" "$ok"
            printf '%s\n' "$ok" >> "$tmp/rows"
        done
        k=$((k + 1))
    done
}

# Row columns: 1 board, then jitbench's (2 label, 4 time_s, 5 MIPS,
# 6 host_insn_per_guest, 7 translate_s, 13 guest_insns), 14 ok.
if [ $float = 1 ]; then
    float_kernels
elif [ $check = 1 ]; then
    mode=; run_all "" "$tmp/rows" -check
    mode=--jit; run_all "" "$tmp/rows" -check
    cut -f2,14 "$tmp/rows"
elif [ $per_kernel = 0 ]; then
    run_all "$only" "$tmp/rows"
    awk -F'\t' '
        { r[NR] = $0; if (NR == 1 || $4 < best) best = $4 }
        END {
            printf "variant\tboard\tguest_insns\ttime_s\tMIPS\tvs_best\thost_insn_per_guest\ttranslate_s\tok\n"
            for (i = 1; i <= NR; i++) {
                split(r[i], f, "\t")
                printf "%s\t%s\t%s\t%s\t%s\t%.2f\t%s\t%s\t%s\n", f[2], f[1], f[13], f[4], f[5],
                       (best > 0 ? f[4] / best : 0), f[6], f[7], f[14]
            }
        }' "$tmp/rows"
else
    k=0
    while :; do
        build_bench "$base-k$k" $k
        name=$("$base-k$k/bench-host" | sed -n '1s/^bench: \([^ ]*\) .*/\1/p')
        [ "$name" != total ] || break
        run_all $k "$tmp/k$k"
        sed "s/^/$name\t/" "$tmp/k$k" >> "$tmp/rows"
        k=$((k + 1))
    done
    # columns now: 1 kernel, 2 board, 3 label, 5 time_s, 15 ok
    awk -F'\t' -v times=$times '
        { if (!($1 in seen)) { seen[$1] = 1; ks[++nk] = $1 }
          if (!($3 in vseen)) { vseen[$3] = 1; vs[++nv] = $3 }
          t[$1, $3] = $5; if (!(($1) in best) || $5 < best[$1]) best[$1] = $5
          if ($15 != "ok") bad[$1, $3] = 1 }
        END {
            printf "kernel"; for (j = 1; j <= nv; j++) printf "\t%s", vs[j]; printf "\n"
            for (i = 1; i <= nk; i++) {
                printf "%s", ks[i]
                for (j = 1; j <= nv; j++) {
                    q = best[ks[i]] > 0 ? t[ks[i], vs[j]] / best[ks[i]] : 1
                    lg[j] += log(q)
                    printf "\t%.2f%s", q, ((ks[i], vs[j]) in bad) ? "!" : ""
                }
                printf "\n"
            }
            printf "geomean"; for (j = 1; j <= nv; j++) printf "\t%.2f", exp(lg[j] / nk); printf "\n"
            if (!times) exit
            printf "\ntime_s"; for (j = 1; j <= nv; j++) printf "\t%s", vs[j]; printf "\n"
            for (i = 1; i <= nk; i++) {
                printf "%s", ks[i]
                for (j = 1; j <= nv; j++) { printf "\t%.4f", t[ks[i], vs[j]]; lt[j] += log(t[ks[i], vs[j]]) }
                printf "\n"
            }
            printf "geomean"; for (j = 1; j <= nv; j++) printf "\t%.4f", exp(lt[j] / nk); printf "\n"
        }' "$tmp/rows"
fi
! grep -q 'WRONG$' "$tmp/rows"
