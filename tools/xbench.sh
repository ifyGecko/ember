#!/bin/sh
# xbench.sh - run the cross-ISA benchmark (tests/bench) on every guest and compare
#
#   tools/xbench.sh [--runs N] [--interp] [--rounds N] [--only K] [--per-kernel [--times]]
#                   [--os [--os-rounds N]] [--check] [--run UAM_RUN] [--out DIR] [--variants LIST]
#   tools/xbench.sh --float [--interp] [--rounds N] [--copies N] [--ref UAM_RUN] [--run UAM_RUN]
#                   [--out DIR] [--variants LIST]
#   tools/xbench.sh --world [--copies N] [--wbench WBENCH] [--run UAM_RUN] [--out DIR]
#   tools/xbench.sh --threads [--copies N] [--wbench WBENCH] [--run UAM_RUN]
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
# x86_64-ref, ppc-ref and ppc64-ref, each variant checked against its own host build, in the
# default table: os-mips, os-x86, os-ppc, os-ppc64 (two processes, a switch every 64 rounds) and, for each
# ISA, the variants of REDESIGN 18.5: -m4 (four processes, a switch every 8 rounds), -h4
# (four, every round), -h8 (eight, every round, smaller working sets), -h4p and -h8p (as
# -h4 and -h8 with each process's code a private copy at the same address) and on x86-64
# -kpti (as -m4 with the root reloaded at every kernel entry and exit, the kernel not
# global); tests/bench/meson.build has their parameters. --os-rounds sets the rounds per
# process of every variant (default: 10000 for the first four, 5000 for the others).
#
# --float runs the float and vector kernels instead (tests/bench/fbench.c; REDESIGN 20.11
# and 20.12), each kernel on its own, on x86_64-ref with SSE scalar float (x86) and with the
# x87 (x87), on ppc-ref (ppc), on pic32-ref model mz (pic32mz) and on ppc64-ref without and
# with the vector facility (ppc64, ppc64v), at fbench.c's full rounds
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
# --world measures several machines in one process (REDESIGN 21.1 and 21.10): the shapes of
# tests/bench/wbench.c (built with every build: build/tests/wbench, or --wbench), RV32
# machines on the JIT at 1 GHz, each shape run --copies times (default 5), the copies
# interleaved, pinned to one processor as --float is; and wbench's snapshot shape on the
# stock boards with tests/bench's images (built into DIR) and the rv32 fuzz target (beside
# the runner: build/tests/firmware/fuzztarget.elf). Prints two tab-separated tables: every
# shape's median time,
#
#   shape median_ms insns ok
#
# (ok: every copy ran the instructions the shape asks for, and the same; WRONG otherwise),
# then the figures derived from them beside the study's (21.1, made on the tree at 19050e7)
# and, where 21.10 sets one, the bar and whether the figure is within it:
#
#   figure this study bar verdict
#
# A figure that misses its bar is reported, not failed. Exact time is kept by the world's
# runner from its lookahead graph; free time between machines of one process is refused, so
# the free shapes are the bench's own free turns: the same machines with no link between
# them, each run in turn with uam_machine_run for the slice (21.10's baseline for a turn).
# The study's free figures were the hub's free mode, a little dearer. The window rows are a
# remote window (uam_space_map_remote) onto a waiting owner and onto a busy one, caught up at
# every access; the worst case is the owner of two harts or a chain of three machines. The
# world snapshot rows take and restore a world of four machines, apart and on one bus,
# against the same machines each in a world of its own. Takes about a minute.
#
# --threads measures step 9's bars (REDESIGN 22.11): wbench's threaded shapes (tbusy, tapart,
# tbeacon, twire; 22.12), each run under the turn runner (the twin) and under the threaded
# runner, the two interleaved, --copies times each (default 5), not pinned (threads need
# processors), 50 M ticks a machine (20 M for messages and cross wires, the study's counts);
# the shapes with messages or cross-wire changes and their twins without (tbeacon, twire)
# five times as many, interleaved: a crossing event's figure is the difference of two
# medians of processor time, each spread by about 15 % from one run to the next on threads
# that are not pinned, and with five copies it moved by up to 65 ns from one --threads run
# to the next. And the determinism tester's reference (build/tests/dtester check, 22.10).
# Prints a line naming the host's processors and one tab-separated row per bar of 22.11, and
# rows that have no bar:
#
#   figure bar turn study threads ratio verdict
#
# turn is the turn runner's figure measured now (ms, or ns for a crossing event, s for the
# tester), study the sizing study's turn-runner column (its message rows the prototype's
# sequential runner), threads the threaded runner's, ratio turn / threads (the speed-up), and
# verdict pass or miss against the bar (the tester's rows: its threaded half, `dtester
# threaded 4` and `dtester planted 16`, equal or not, and how long it takes). A runner that
# cannot be placed answers "not built" and so do threads, ratio and verdict; nothing
# fails. On a host of fewer
# processors than the study's six cores the multi-machine bars are read as the same ratios.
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
float=0 copies= ref= world=0 wbench= threads=0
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
    --world) world=1; shift;;
    --threads) threads=1; shift;;
    --wbench) wbench=$2; shift 2;;
    --copies) copies=$2; shift 2;;
    --ref) ref=$2; shift 2;;
    *) echo "xbench.sh: unknown option $1" >&2; exit 2;;
    esac
done

if [ -z "$variants" ] && [ $float = 1 ]; then
    variants="x86 x87 ppc pic32mz ppc64 ppc64v"
elif [ -z "$variants" ]; then
    variants="rv32 mips mipsel arm thumb thumb-be ppc x86 avr avr32a avr32b pic32mx pic32mm pic32mz lx106 lx6 lx7 ppc64"
    os_all="os-mips os-x86 os-ppc"
    for v in m4 h4 h8 h4p h8p; do os_all="$os_all os-mips-$v os-x86-$v os-ppc-$v"; done
    os_all="$os_all os-x86-kpti os-ppc64"
    for v in m4 h4 h8 h4p h8p; do os_all="$os_all os-ppc64-$v"; done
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
        ppc64)    board=ppc64-ref  img=bench-ppc64.elf;;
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
        os-ppc64*) board=ppc64-ref img=$v.elf;;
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

# world_shapes: the --world tables (see above).
world_shapes() {
    pin=
    command -v taskset >/dev/null 2>&1 && pin="taskset -c 4"
    [ -n "$wbench" ] || wbench=$(dirname "$run")/tests/wbench
    [ -x "$wbench" ] || { echo "xbench.sh: no world bench $wbench (--wbench)" >&2; exit 2; }
    T=100000000 NT=400000000
    # label<TAB>wbench's arguments, a shape a line, in the order every copy runs them
    : > "$tmp/shapes"
    shape() { printf '%s\t%s\n' "$1" "$2" >> "$tmp/shapes"; }
    shape "one $T" "one $T"
    for q in 64 256 1024 4096 16384 65536; do
        for s in harts free exact; do shape "$s $q $T" "$s $q $T"; done
    done
    shape "one $((NT / 2))" "one $((NT / 2))"
    for n in 2 4 8 16; do
        shape "exactn $n" "exactn $n 1024 $((NT / n))"
        shape "freen $n" "freen $n 1024 $((NT / n))"
    done
    for l in 100 1000 10000; do shape "beacon $l" "beacon $l 2000 50000"; done
    for l in 1000 10000; do shape "beaconbusy $l" "beaconbusy $l 2000 50000"; done
    for l in 1000 10000; do shape "wire $l" "wire $l 2000 50000"; done
    for k in 10000000 1000000; do
        shape "ownram $k" "ownram $k"
        shape "window $k" "window $k"
    done
    for s in catchup catchup2 chain; do shape "$s 1000000" "$s 1000000"; done
    shape "wsnap 4 apart" "wsnap 4 7000 300 0"
    shape "wsnap 4 linked" "wsnap 4 7000 300 1"
    # The fuzz harness on pair-test (21.8): the rv32 fuzz target beside an idle peer, alone,
    # restoring the whole world, joined; and fuzzpair.c asking its live peer every input.
    fw=$(dirname "$run")/tests/firmware
    if [ -f "$fw/fuzzpair-b.elf" ]; then
        for m in alone idle whole joined; do
            shape "fuzz $m" "fuzz $m $fw/fuzztarget.elf $fw/fuzzpair-b.elf 40000"
        done
        shape "fuzz live" "fuzz live $fw/fuzzpair-a.elf $fw/fuzzpair-b.elf 40000"
    fi
    build_bench "$base"
    fuzz=$(dirname "$run")/tests/firmware/fuzztarget.elf
    for v in "rv32-fuzz rv32-ref $fuzz" "rv32 rv32-ref $base/bench-rv32.elf" \
             "mips mips-ref $base/bench-mips.elf" "arm arm-ref $base/bench-arm.elf" \
             "ppc ppc-ref $base/bench-ppc.elf" "x86 x86_64-ref $base/bench-x86.elf"; do
        set -- $v
        if [ -f "$3" ]; then
            shape "snap $1" "snap $2 $3 4 2000000 7000 300"
        else
            echo "xbench.sh: the snapshot of $2 skipped (no $3: its toolchain was not found)" >&2
        fi
    done
    : > "$tmp/out"
    tab=$(printf '\t')
    i=1
    while [ $i -le "$copies" ]; do
        while IFS=$tab read -r label args; do
            # shellcheck disable=SC2086
            line=$($pin "$wbench" $args </dev/null 2>"$tmp/err") \
                || { echo "xbench.sh: wbench $args failed:" >&2; cat "$tmp/err" >&2; exit 1; }
            printf '%s\t%s\n' "$label" "${line#wbench: }" >> "$tmp/out"
        done < "$tmp/shapes"
        i=$((i + 1))
    done
    awk -F'\t' -v T=$T -v NT=$NT -v rows="$tmp/rows" '
        { key = $1; if (!(key in cnt)) keys[++nk] = key
          c = ++cnt[key]; nf = split($2, f, " ")
          for (i = 1; i <= nf; i++)
              if ((e = index(f[i], "=")) > 0) v[key, substr(f[i], 1, e - 1), c] = substr(f[i], e + 1) }
        # the median of a field over the copies of a shape (-1: none)
        function med(key, name,    m, i, j, t, a) {
            m = cnt[key]
            if (!m || !((key, name, 1) in v)) return -1
            for (i = 1; i <= m; i++) a[i] = v[key, name, i] + 0
            for (i = 2; i <= m; i++) {
                t = a[i]
                for (j = i - 1; j >= 1 && a[j] > t; j--) a[j + 1] = a[j]
                a[j + 1] = t
            }
            return m % 2 ? a[(m + 1) / 2] : (a[m / 2] + a[m / 2 + 1]) / 2
        }
        function ms(key) { return (key in cnt) ? med(key, "time") * 1e3 : -1 }
        # the guest instructions a shape runs
        function want(key,    f) {
            split(key, f, " ")
            if (f[1] == "one") return 2 * f[2]
            if (f[1] == "harts" || f[1] == "free" || f[1] == "exact") return 2 * f[3]
            if (f[1] == "exactn" || f[1] == "freen") return NT
            if (f[1] == "ownram" || f[1] == "window" || f[1] == "catchup" || f[1] == "catchup2" \
                || f[1] == "chain") return 5 * f[2]
            return -1
        }
        function fmt(x, p) { return x < 0 ? "-" : sprintf("%." p "f", x) }
        # a figure with p decimals, the study figure, a bar: dir "<" (at most) or ">" (at least)
        function row(name, this, p, study, bar, dir,    verdict) {
            verdict = "-"
            if (bar != "" && this >= 0)
                verdict = (dir == "<" ? this <= bar + 0 : this >= bar + 0) ? "pass" : "miss"
            printf "%s\t%s\t%s\t%s\t%s\n", name, fmt(this, p), study, bar == "" ? "-" : bar, verdict
        }
        END {
            printf "shape\tmedian_ms\tinsns\tok\n"
            for (k = 1; k <= nk; k++) {
                key = keys[k]
                if (key ~ /^w?snap /) continue
                ok = "ok"
                for (c = 1; c <= cnt[key]; c++)
                    if (v[key, "insns", c] != v[key, "insns", 1]) ok = "WRONG"
                w = want(key)
                if (w >= 0 && v[key, "insns", 1] != w) ok = "WRONG"
                if (key ~ /^beacon/ && v[key, "msgs", 1] != 100000) ok = "WRONG"
                if (key ~ /^wire/ && v[key, "changes", 1] != 100000) ok = "WRONG"
                printf "%s\t%.3f\t%s\t%s\n", key, ms(key), v[key, "insns", 1], ok
                print ok >> rows
            }
            one = ms("one " T)
            printf "\nfigure\tthis\tstudy\tbar\tverdict\n"
            # a switch: the time beyond one machine alone, over the switches made
            for (q = 64; q <= 256; q *= 4)
                row("hart slice switch, quantum " q " (ns)", (ms("harts " q " " T) - one) * 1e6 / (2 * T / q), 1, "19 to 20", "", "")
            for (q = 64; q <= 1024; q *= 4)
                row("machine turn, exact, latency " q " (ns)", (ms("exact " q " " T) - one) * 1e6 / (2 * T / q), 1, "41", "", "")
            row("machine turn, free turns, slice 64 (ns)", (ms("free 64 " T) - one) * 1e6 / (2 * T / 64), 1, "45.5", "", "")
            split("4.20 1.80 1.20 1.05 1.00 0.99", st, " ")
            i = 1
            for (q = 64; q <= 65536; q *= 4) {
                bar = q == 1024 ? "1.25" : q == 4096 ? "1.10" : ""
                row("2 machines exact / 1 alone, lookahead " q, ms("exact " q " " T) / one, 2, st[i++], bar, "<")
            }
            row("1 machine alone, 400 M instructions (ms)", ms("one " NT / 2), 1, "77.2", "", "")
            split("95.0 173.1 1176 15670", se, " ")
            split("98.3 101.3 125.9 156.4", sf, " ")
            i = 1
            for (n = 2; n <= 16; n *= 2) {
                row(n " machines exact, lookahead 1024 (ms)", ms("exactn " n), 1, se[i], "", "")
                row(n " machines free turns, slice 1024 (ms)", ms("freen " n), 1, sf[i], "", "")
                row(n " machines exact / free turns", ms("exactn " n) / ms("freen " n), 2,
                    sprintf("%.2f", se[i] / sf[i]), n == 16 ? "1.5" : "", "<")
                i++
            }
            split("91.0 17.1 9.3", sb, " ")
            i = 1
            for (l = 100; l <= 10000; l *= 10)
                row("messages, idle harts, latency " l " (ms)", ms("beacon " l), 1, sb[i++], "", "")
            row("messages, busy harts, latency 1000 (ms)", ms("beaconbusy 1000"), 1, "62.3", "", "")
            row("messages, busy harts, latency 10000 (ms)", ms("beaconbusy 10000"), 1, "53.4", "", "")
            # A message, and a cross-wire change: the idle exchange at latency 10000 less its
            # turns (each machine one a latency of world time) at the exact turn cost of
            # latency 64, over what arrived.
            turn = (ms("exact 64 " T) - one) * 1e6 / (2 * T / 64)
            turns = 2 * v["beacon 10000", "now", 1] / 10000
            row("a message in one process (ns)",
                (ms("beacon 10000") * 1e6 - turns * turn) / v["beacon 10000", "msgs", 1], 1, "85", "", "")
            row("cross-wire changes, idle harts, latency 1000 (ms)", ms("wire 1000"), 1, "-", "", "")
            row("cross-wire changes, idle harts, latency 10000 (ms)", ms("wire 10000"), 1, "-", "", "")
            turns = 2 * v["wire 10000", "now", 1] / 10000
            row("a cross-wire change, sent and delivered (ns)",
                (ms("wire 10000") * 1e6 - turns * turn) / v["wire 10000", "changes", 1], 1, "-", "100", "<")
            # A remote window'"'"'s access beyond the reader'"'"'s own RAM, its owner waiting (nothing
            # to catch up), and the owner caught up first at every access (its run from inside
            # the access, the owner'"'"'s instructions between two accesses included): 21.10'"'"'s
            # bar. The study'"'"'s figures are its stand-in'"'"'s (a device of the bench'"'"'s own; it
            # divided its window time by 20 M accesses where its loop made 25 M). The worst
            # case: every catch-up runs an owner of two harts, or the middle of a chain of
            # three, which catches the last up from inside.
            win = (ms("window 10000000") - ms("ownram 10000000")) * 1e6 / v["window 10000000", "accesses", 1]
            cu = (ms("catchup 1000000") - ms("window 1000000")) * 1e6 / v["catchup 1000000", "catchups", 1]
            row("window access (ns)", win, 1, "21.6", "", "")
            row("owner caught up first (ns)", cu, 1, "33.8", "", "")
            row("window access, owner caught up (ns)", win + cu, 1, "55", "100", "<")
            row("worst case: owner of two harts (ns)", win + (ms("catchup2 1000000") - ms("window 1000000")) \
                * 1e6 / v["catchup2 1000000", "catchups", 1], 1, "-", "", "")
            row("worst case: a chain of three (ns)", win + (ms("chain 1000000") - ms("window 1000000")) \
                * 1e6 / v["chain 1000000", "catchups", 1], 1, "-", "", "")
            split("rv32-fuzz rv32 mips arm ppc x86", sn, " ")
            split("4.0 4.0 1.2 2.2 2.3 15.2", stake, " ")
            split("9426 21738 31015 21582 30172 33154", sfile, " ")
            split("6.7 1.5 2.5 2.2 1.5 3.0", srun, " ")
            split("1.12 1.12 0.97 0.86 2.84 3.85", sran, " ")
            split("0.89 0.86 0.97 0.61 2.45 3.77", sidle, " ")
            for (i = 1; i <= 6; i++) {
                key = "snap " sn[i]
                if (!(key in cnt)) continue
                row(key ": take (ms)", med(key, "take_ms"), 1, stake[i], "", "")
                row(key ": file (bytes)", med(key, "file"), 0, sfile[i], "", "")
                row(key ": run 7000 instructions (us)", med(key, "run_us"), 2, srun[i], "", "")
                row(key ": restore, ran (us)", med(key, "restore_ran_us"), 2, sran[i], "", "")
                row(key ": restore, idle (us)", med(key, "restore_idle_us"), 2, sidle[i], "", "")
            }
            # A world'"'"'s snapshot of four machines against the four machines'"'"' own (each a
            # world of one), taken and restored: apart, and on one bus of the world'"'"'s hub.
            for (i = 1; i <= 2; i++) {
                key = i == 1 ? "wsnap 4 apart" : "wsnap 4 linked"
                if (!(key in cnt)) continue
                row(key ": take, world / sum of its machines'"'"'", med(key, "take_world_ms") \
                    / med(key, "take_sum_ms"), 3, "-", "1.1", "<")
                row(key ": restore, world / sum of its machines'"'"'", med(key, "restore_world_us") \
                    / med(key, "restore_sum_us"), 3, "-", "1.1", "<")
                row(key ": restore, world of 4 (us)", med(key, "restore_world_us"), 3, "-", "", "")
            }
            # Fuzzing beside an idle rv32-ref peer (21.8, wbench fuzz): the harness'"'"'s executions
            # per second against the target alone; the same restoring the whole world every
            # input (before partial restores), and beside a peer joined to it (pair-test'"'"'s
            # links); and the executions per second of a target asking its live peer every input.
            if ("fuzz alone" in cnt && "fuzz idle" in cnt) {
                a = med("fuzz alone", "execs_s")
                row("fuzz target with an idle rv32-ref peer / alone (execs/s)",
                    med("fuzz idle", "execs_s") / a, 2, "0.88", "0.8", ">")
                row("... every input from a whole restore (before partial restores)",
                    med("fuzz whole", "execs_s") / a, 2, "-", "", "")
                row("... the idle peer joined to it (pair-test as joined)",
                    med("fuzz joined", "execs_s") / a, 2, "-", "", "")
                row("fuzz target alone (execs/s)", a, 0, "-", "", "")
                row("fuzz target asking a live peer every input (execs/s)",
                    med("fuzz live", "execs_s"), 0, "-", "", "")
            }
        }' "$tmp/out"
}

# threads_shapes: the --threads table (see above).
threads_shapes() {
    [ -n "$wbench" ] || wbench=$(dirname "$run")/tests/wbench
    [ -x "$wbench" ] || { echo "xbench.sh: no world bench $wbench (--wbench)" >&2; exit 2; }
    dtester=$(dirname "$wbench")/dtester
    T=50000000 TM=20000000
    # key<TAB>runner<TAB>wbench's arguments; every copy runs every line, the turn runner's
    # twin first
    : > "$tmp/shapes"
    shape() { printf '%s\t%s\t%s\n' "$1" "$2" "$3" >> "$tmp/shapes"; }
    both() { shape "$1" turn "$2"; shape "$1" "${3:-threads}" "$2"; }
    for v in "2 4096" "2 1024" "4 4096" "8 4096" "8 1024" "16 4096"; do
        both "busy $v" "tbusy $v $T"
    done
    shape "busy 4 1024" turn "tbusy 4 1024 $T"
    shape "group 4 1024" "threads,group=2048" "tbusy 4 1024 $T"
    shape "worker 4 1024" "threads=1" "tbusy 4 1024 $T"
    both "apart 8" "tapart 8 $T"
    both "apart 1" "tapart 1 $T"
    for e in 1 2 3 4 5; do   # five times the copies (above)
        for p in 1000 0; do
            both "beacon 8 1024 $p" "tbeacon 8 1024 $p $TM"
            both "wire 8 1024 $p" "twire 8 1024 $p $TM"
        done
    done
    : > "$tmp/out"
    tab=$(printf '\t')
    i=1
    while [ $i -le "$copies" ]; do
        while IFS=$tab read -r key runner args; do
            rc=0
            # shellcheck disable=SC2086
            line=$("$wbench" $args "$runner" </dev/null 2>"$tmp/err") || rc=$?
            case $rc in
            0) printf '%s\t%s\t%s\n' "$key" "$runner" "${line#wbench: }" >> "$tmp/out";;
            3) printf '%s\t%s\tnotbuilt=1\n' "$key" "$runner" >> "$tmp/out";;
            *) echo "xbench.sh: wbench $args $runner failed:" >&2; cat "$tmp/err" >&2; exit 1;;
            esac
        done < "$tmp/shapes"
        i=$((i + 1))
    done
    # The tester's reference: stable over repeated runs and cuts, and how long its check takes;
    # its threaded half (short mode: the threaded runs and the planted race, as meson test
    # runs them) against it, and how long that takes.
    tester=- tthr="not built"
    if [ -x "$dtester" ]; then
        t0=$(date +%s.%N)
        if "$dtester" check >"$tmp/dt" 2>&1; then tester=stable; else tester=UNSTABLE; fi
        t1=$(date +%s.%N)
        tester_s=$(echo "$t1 $t0" | awk '{ printf "%.2f", $1 - $2 }')
        if "$dtester" threaded 4 >"$tmp/dtt" 2>&1 && "$dtester" planted 16 >>"$tmp/dtt" 2>&1; then
            tthr=equal
        else
            tthr=DIFFERS
        fi
        t2=$(date +%s.%N)
        tthr_s=$(echo "$t2 $t1" | awk '{ printf "%.2f", $1 - $2 }')
    fi
    printf 'host: %s processors\n' "$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo '?')"
    awk -F'\t' -v T=$T -v TM=$TM -v tester="$tester" -v tester_s="${tester_s:-}" \
        -v tthr="$tthr" -v tthr_s="${tthr_s:-}" '
        { key = $1 SUBSEP $2; if (!(key in cnt)) cnt[key] = 0
          c = ++cnt[key]; nf = split($3, f, " ")
          for (i = 1; i <= nf; i++)
              if ((e = index(f[i], "=")) > 0) v[key, substr(f[i], 1, e - 1), c] = substr(f[i], e + 1) }
        # the median of a field over the copies of key under runner r (-1: none or not built)
        function med(k, r, name,    key, m, i, j, t, a) {
            key = k SUBSEP r; m = cnt[key]
            if (!m || !((key, name, 1) in v)) return -1
            for (i = 1; i <= m; i++) a[i] = v[key, name, i] + 0
            for (i = 2; i <= m; i++) {
                t = a[i]
                for (j = i - 1; j >= 1 && a[j] > t; j--) a[j + 1] = a[j]
                a[j + 1] = t
            }
            return m % 2 ? a[(m + 1) / 2] : (a[m / 2] + a[m / 2 + 1]) / 2
        }
        function built(k, r) { return !((k SUBSEP r, "notbuilt", 1) in v) }
        function ms(k, r) { return built(k, r) ? med(k, r, "time") * 1e3 : -1 }
        # ns of processor time per event: the shape with events less its twin without
        function ev_ns(k, k0, r,    e) {
            if (!built(k, r) || !built(k0, r)) return -1
            e = med(k, r, "events")
            return e > 0 ? (med(k, r, "cpu") - med(k0, r, "cpu")) * 1e9 / e : -1
        }
        function fmt(x, p) { return x < 0 ? "not built" : sprintf("%." p "f", x) }
        # a figure: the turn runner'"'"'s, the study'"'"'s, the threaded runner'"'"'s; the ratio
        # turn / threads (dir ">") or the threaded figure itself (dir "<") against the bar
        function row(name, bar, turn, p, study, thr, dir, ratio_p,    ratio, verdict) {
            ratio = "-"
            verdict = thr < 0 ? "not built" : "-"
            if (thr >= 0 && dir == ">") {
                ratio = sprintf("%." ratio_p "f", turn / thr)
                verdict = bar == "-" ? "-" : turn / thr >= bar + 0 ? "pass" : "miss"
            } else if (thr >= 0 && dir == "<") {
                verdict = bar == "-" ? "-" : thr <= bar + 0 ? "pass" : "miss"
            }
            printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\n", name, bar, turn < 0 ? "-" : sprintf("%." p "f", turn),
                study, fmt(thr, p), ratio, verdict
        }
        END {
            # every copy ran what it asks: the instructions, and the same events and digest
            ok = 1
            for (key in cnt) {
                split(key, kr, SUBSEP)
                if (!built(kr[1], kr[2])) continue
                split(kr[1], f, " ")
                want = (f[1] == "beacon" || f[1] == "wire" ? TM : T) * f[2]
                if (f[1] == "group" || f[1] == "worker") want = T * f[2]
                for (c = 1; c <= cnt[key]; c++)
                    if (v[key, "insns", c] != want || v[key, "events", c] != v[key, "events", 1] \
                        || v[key, "digest", c] != v[key, "digest", 1]) ok = 0
            }
            printf "figure\tbar\tturn\tstudy\tthreads\tratio\tverdict\n"
            printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\n", "digests at every pause point, every tester world and seed",
                "equal, 0 late", tester, "equal in 320 runs, 0 late", tthr, "-",
                tthr == "equal" ? "pass" : tthr == "not built" ? "not built" : "miss"
            row("two busy machines, lookahead 4096 (ms)", "1.6", ms("busy 2 4096", "turn"), 1, "20.1", ms("busy 2 4096", "threads"), ">", 2)
            row("two busy machines, lookahead 1024 (ms)", "1.25", ms("busy 2 1024", "turn"), 1, "22.2", ms("busy 2 1024", "threads"), ">", 2)
            row("four busy machines, lookahead 4096 (ms)", "2.8", ms("busy 4 4096", "turn"), 1, "40.9", ms("busy 4 4096", "threads"), ">", 2)
            row("eight busy machines, lookahead 4096 (ms)", "4.5", ms("busy 8 4096", "turn"), 1, "84.0", ms("busy 8 4096", "threads"), ">", 2)
            row("eight busy machines, lookahead 1024 (ms)", "2.5", ms("busy 8 1024", "turn"), 1, "99.2", ms("busy 8 1024", "threads"), ">", 2)
            row("sixteen busy machines, lookahead 4096, default workers (ms)", "3.0", ms("busy 16 4096", "turn"), 1, "173.3",
                ms("busy 16 4096", "threads"), ">", 2)
            one = ms("apart 1", "turn")
            row("eight machines with no link, against eight times one machine (ms)", "6.0", one < 0 ? -1 : 8 * one, 1, "78.4",
                ms("apart 8", "threads"), ">", 2)
            row("a world in one thread group, against the turn runner (ms)", "0.97", ms("busy 4 1024", "turn"), 1, "45.6",
                ms("group 4 1024", "threads,group=2048"), ">", 3)
            row("a world on one worker, against the turn runner (ms)", "0.97", ms("busy 4 1024", "turn"), 1, "45.6",
                ms("worker 4 1024", "threads=1"), ">", 3)
            row("a world of one machine, against the turn runner (ms)", "0.99", one, 2, "9.8", ms("apart 1", "threads"), ">", 3)
            row("a crossing event, thread time (ns; turn: a message in a turn)", "150",
                ev_ns("beacon 8 1024 1000", "beacon 8 1024 0", "turn"), 1, "89 to 125 (prototype)",
                ev_ns("beacon 8 1024 1000", "beacon 8 1024 0", "threads"), "<", 2)
            row("eight machines, a message each every 1000 ticks, lookahead 1024 (ms)", "4.0", ms("beacon 8 1024 1000", "turn"), 1,
                "176.6 (prototype)", ms("beacon 8 1024 1000", "threads"), ">", 2)
            printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\n", "the tester'"'"'s short mode in meson test (s; turn: the reference check)",
                "15", tester_s == "" ? "-" : tester_s, "30 for 320 runs (prototype)", tthr_s == "" ? "not built" : tthr_s, "-",
                tthr_s == "" ? "not built" : tthr_s + 0 <= 15 ? "pass" : "miss"
            # no bar
            row("eight machines with no link, the turn runner (ms)", "-", ms("apart 8", "turn"), 1, "78.4", ms("apart 8", "threads"), ">", 2)
            row("eight machines, the folding loop without messages (ms)", "-", ms("beacon 8 1024 0", "turn"), 1, "-",
                ms("beacon 8 1024 0", "threads"), ">", 2)
            row("eight machines in a ring of cross wires, a change each every 1000 ticks (ms)", "-", ms("wire 8 1024 1000", "turn"), 1, "-",
                ms("wire 8 1024 1000", "threads"), ">", 2)
            row("a cross-wire change, thread time (ns; turn: in a turn)", "-",
                ev_ns("wire 8 1024 1000", "wire 8 1024 0", "turn"), 1, "48 (step 8, a turn)",
                ev_ns("wire 8 1024 1000", "wire 8 1024 0", "threads"), "<", 2)
            if (!ok) print "xbench.sh: a copy ran other instructions, events or digests than another (WRONG)"
        }' "$tmp/out"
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
            ppc64)   args="-b ppc64-ref" img=fbench-ppc64.elf;;
            ppc64v)  args="-b ppc64-ref -o altivec=1" img=fbench-ppc64v.elf;;
            pic32mz) args="-b pic32-ref -o model=mz --ram 0x20000" img=fbench-pic32mz.elf;;
            *) echo "xbench.sh: no fbench variant $v (x86 x87 ppc pic32mz ppc64 ppc64v)" >&2; exit 2;;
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
if [ $threads = 1 ]; then
    copies=${copies:-5}
    threads_shapes
elif [ $world = 1 ]; then
    copies=${copies:-5}
    world_shapes
elif [ $float = 1 ]; then
    copies=${copies:-4}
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
