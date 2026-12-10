#!/bin/sh
# names-check.sh RUNNER RV_ELF MIPS_ELF - hart= and space= on uam-run's options, on
# rv32-mips-test (hart0 an RV32 from RV_ELF, hart1 a big-endian MIPS32 from MIPS_ELF, one
# space "bus"; the MIPS code is at 0x80020000, kseg0 of physical 0x20000):
#   --break        hart=hart1 stops at the MIPS main, on hart1; hart=hart0 never does;
#                  main/hart1 (the machine's name) is the same hart
#   --log-pc       registers of the hart= hart's ISA (r29 on the MIPS, a0 on the RV32);
#                  one of the other ISA is refused, listing the hart's; a symbol for the pc
#   --snapshot-at  saved at the hart's arrival
#   --history      the hart named alone keeps one
#   --backtrace    the hart named alone; --guard-returns must name the same hart
#   --trace        blocks of hart1 alone; mmio on space bus
#   --dump-mem     virtual through hart1 (MIPS kseg0) reads the MIPS code; space=bus
#                  translates through the space's first hart (the RV32: no translation)
#   --watch, --mmio-rule, --map  space=bus accepted
#   fuzzing        --fuzz-begin/--fuzz-end/--fuzz-crash-pc hart=, a mem: route's hart= and
#                  space= (where it writes, the length's byte order, the redzones),
#                  --cov-range hart=
#   errors         an unknown hart, space or machine, hart= where space= is wanted and the
#                  other way round, cpu=N on --on: each exit 2 with the names there are
set -eu
RUN=$1
RV=$2
MIPS=$3
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "names-check: FAIL: $*" >&2; exit 1; }
MAIN=0x80020020
run() { "$RUN" -b rv32-mips-test --image "mips=$MIPS" "$@" "$RV" </dev/null; }

# ---- --break ----------------------------------------------------------------------------
rc=0; run --break $MAIN,hart=hart1 >/dev/null 2>"$T/err" || rc=$?
grep -q "^uam-run: breakpoint at $MAIN (icount [0-9]*, hart1)$" "$T/err" ||
    fail "--break hart=hart1: no stop on hart1 (exit $rc)"
run --break $MAIN,hart=hart0 >/dev/null 2>"$T/err" || true
grep -q 'breakpoint' "$T/err" && fail "--break hart=hart0 stopped at the MIPS code"
grep -q '^uam-run: stop requested' "$T/err" || fail "--break hart=hart0: the run did not end"
run --break $MAIN,hart=main/hart1 >/dev/null 2>"$T/err" || true
grep -q "breakpoint at $MAIN (icount [0-9]*, hart1)" "$T/err" || fail "--break main/hart1"

# ---- --log-pc ----------------------------------------------------------------------------
run --log-pc $MAIN,r29,hart=hart1 --log-pc 0x1006c,a0,hart=hart0 -n 20000 >/dev/null 2>"$T/err" || true
grep -q "^uam-run: pc $MAIN reached (hit 1, icount [0-9]*, hart1) r29=0x8002f000$" "$T/err" ||
    fail "--log-pc r29 on hart1"
grep -q "^uam-run: pc 0x1006c reached (hit 1, icount [0-9]*) a0=0x" "$T/err" ||
    fail "--log-pc a0 on hart0"
run --log-pc main+0,a0,hart=hart0 -n 20000 >/dev/null 2>"$T/err" || true
grep -q "^uam-run: pc 0x1006c reached (hit 1, icount [0-9]*) a0=0x" "$T/err" ||
    fail "--log-pc main (a symbol of the image), as --break takes it"
rc=0; run --log-pc $MAIN,a0,hart=hart1 >/dev/null 2>"$T/err" || rc=$?
[ "$rc" -eq 2 ] && grep -q "no register 'a0' (registers: r0 r1" "$T/err" ||
    fail "--log-pc a0 on the MIPS hart not refused (exit $rc)"

# ---- --snapshot-at ----------------------------------------------------------------------------
run --snapshot-at $MAIN,hart=hart1 --save-snapshot "$T/s.snap" >/dev/null 2>"$T/err" || true
grep -q "^uam-run: snapshot saved to $T/s.snap at pc $MAIN (icount [0-9]*, hart1)" "$T/err" ||
    fail "--snapshot-at on hart1"

# ---- --history, --backtrace, --guard-returns --------------------------------------------------
run --history 3,hart=hart1 -n 20000 >/dev/null 2>"$T/err" || true
grep -q '^history: hart1: the last 3 events' "$T/err" && ! grep -q '^history: hart0' "$T/err" ||
    fail "--history hart=hart1: not hart1's alone"
run --backtrace=hart=hart1 --break $MAIN,hart=hart1 >/dev/null 2>"$T/err" || true
grep -q "^backtrace: hart1 #0 $MAIN called" "$T/err" && ! grep -q '^backtrace: hart0' "$T/err" ||
    fail "--backtrace=hart=hart1: not hart1's alone"
rc=0; run --guard-returns=hart=hart1 --backtrace=hart=hart0 >/dev/null 2>"$T/err" || rc=$?
[ "$rc" -eq 2 ] && grep -q 'the same hart=' "$T/err" ||
    fail "--guard-returns and --backtrace on two harts accepted (exit $rc)"
run --guard-returns=log,hart=hart1 >/dev/null 2>"$T/err" || fail "--guard-returns=log,hart=hart1"

# ---- --trace ----------------------------------------------------------------------------------
run -t blocks,hart=hart1 -n 10000 >/dev/null 2>"$T/err" || true
[ "$(grep -c '^blk .* hart=hart1$' "$T/err")" -gt 0 ] || fail "-t blocks,hart=hart1: no blocks"
[ "$(grep '^blk ' "$T/err" | grep -vc ' hart=hart1$')" -eq 0 ] || fail "-t blocks,hart=hart1: hart0's"
run -t mmio,space=bus -n 40000 >/dev/null 2>"$T/err" || true
grep -q '^mmio: ' "$T/err" || fail "-t mmio,space=bus: no lines"

# ---- --dump-mem ----------------------------------------------------------------------------
run --dump-mem $MAIN+4,hart=hart1 --dump-mem 0x20020+4,space=bus -n 100 >/dev/null 2>"$T/err" || true
[ "$(grep -c '^  [0-9a-f]*  27 bd ff f0 ' "$T/err")" -eq 2 ] ||
    fail "--dump-mem through hart1 and in space bus: $(cat "$T/err")"

# ---- --watch, --mmio-rule, --map ----------------------------------------------------------------
run --watch 0x100000+4,space=bus -n 40000 >/dev/null 2>"$T/err" || true
grep -q '^guard 0x100000+4 (log): ' "$T/err" || fail "--watch space=bus"
run --mmio-rule 0x200000=fixed:0x5,space=bus --map=space=bus -n 10 >/dev/null 2>"$T/err" || true
grep -q "^bus map of 'rv32-mips-test', space bus:" "$T/err" && grep -q 'rule0-0x200000' "$T/err" ||
    fail "--mmio-rule and --map on space=bus"

# ---- fuzzing on hart1 ---------------------------------------------------------------------------
# The MIPS idle loop (0x800200cc: a store to the stack, 0x800200e0 its inner loop) is the
# iteration; the input goes to MIPS kseg0 0x80080000 (physical 0x80000).
LOOP=0x800200cc
printf 'hello world' > "$T/in"
FZ="--fuzz-begin $LOOP,hart=hart1 --fuzz-end 0x800200e0 --fuzz-replay $T/in"
probe="pc=0x800200e0,hart=hart1,count=1,log [p:0x80100]:4 [p:0x80000]:4"
run $FZ --fuzz-input mem:0x80080000,len=0x80080100 --on "$probe" >/dev/null 2>"$T/err" || true
grep -q '^rule pc=0x800200e0: hart1 pc 0x800200e0 \[p:0x80100\]:4=0xb \[p:0x80000\]:4=0x68656c6c ' \
    "$T/err" || fail "fuzz: the input through hart1 (the boundaries' hart), length big endian: $(cat "$T/err")"
run $FZ --fuzz-input mem:0x80000,len=0x80100,space=bus --on "$probe" >/dev/null 2>"$T/err" || true
grep -q '\[p:0x80100\]:4=0xb000000 ' "$T/err" ||
    fail "fuzz: space=bus writes physically, the length in its first hart's (RV32) order"
rc=0; run $FZ --fuzz-input mem:0x80080000,hart=hart0 >/dev/null 2>"$T/err" || rc=$?
grep -q 'delivering an input' "$T/err" || fail "fuzz: 0x80080000 through hart0 (unmapped) did not fail"
for h in hart0:0 hart1:1; do
    run $FZ --fuzz-input mem:0x80080000 --cov-range 0x80020000+0x1000,hart=${h%:*} >"$T/out" 2>&1 || true
    grep -q "^replay: .*: ok .* buckets=${h#*:}$" "$T/out" || fail "fuzz: --cov-range hart=${h%:*}: $(cat "$T/out")"
done
run $FZ --fuzz-input mem:0x80080000 --fuzz-crash-pc 0x800200d4,hart=hart1 >"$T/out" 2>&1 || true
grep -q ': crash-oracle pc=0x800200d4 ' "$T/out" || fail "fuzz: --fuzz-crash-pc hart=hart1"
run $FZ --fuzz-input mem:0x80080000 --fuzz-crash-pc 0x800200d4,hart=hart0 >"$T/out" 2>&1 || true
grep -q ': ok ' "$T/out" || fail "fuzz: --fuzz-crash-pc hart=hart0 is not hart1's"
# the after redzone through hart1's kseg0: the loop's store to sp = 0x80080010 is past the input
run $FZ --fuzz-input mem:0x80080000,after,hart=hart1 --on "pc=$LOOP,hart=hart1,set r29=0x80080010" \
    >"$T/out" 2>&1 || true
grep -q ': crash-guard pc=0x800200cc .*guard mem-after \[0x8000b, 0x81000)' "$T/out" ||
    fail "fuzz: the after redzone through hart1: $(cat "$T/out")"

# ---- errors ------------------------------------------------------------------------------------
check_bad() {   # PATTERN OPTION...
    pat=$1; shift
    rc=0; run "$@" -n 10 >/dev/null 2>"$T/err" || rc=$?
    [ "$rc" -eq 2 ] && grep -qF "$pat" "$T/err" || fail "$*: exit $rc, not '$pat': $(cat "$T/err")"
}
check_bad 'no brick "hart9" in machine main (harts: hart0 hart1)' --break $MAIN,hart=hart9
check_bad 'no machine "other" (machines: main)' --history 3,hart=other/hart1
check_bad 'uart0 of main is a device, not a hart (harts: hart0 hart1)' -t blocks,hart=uart0
check_bad '(spaces: bus)' --watch 0x100000,space=nope
check_bad 'this takes hart=, not space=' --break $MAIN,space=bus
check_bad 'this takes space=, not hart=' --map=hart=hart0
check_bad 'hart= given twice' --snapshot-at $MAIN,hart=hart1,hart=hart1
check_bad 'hart=NAME (harts: hart0 hart1)' --on "pc=$MAIN,cpu=1,stop"
check_bad 'unlike ISAs' --on "pc=$MAIN,set r8=1"
check_bad 'the boundaries are on one hart, and another names hart=hart1' \
    --fuzz-begin $MAIN,hart=hart1 --fuzz-end 0x10000,hart=hart0 --fuzz-input mem:0 --fuzz-replay "$T/in"
check_bad 'every --cov-range names the same hart=' --cov-range 0+4,hart=hart0 --cov-range 8+4 --cov-blocks
check_bad '(spaces: bus)' --fuzz-begin $MAIN --fuzz-input mem:0,space=nope --fuzz-replay "$T/in"
rc=0; run --on "pc=$MAIN,hart=hart1,count=1,set r8=0x55,log r8" -n 20000 >/dev/null 2>"$T/err" || rc=$?
grep -q '^rule pc=0x80020020: hart1 pc 0x80020020 r8=0x55 ' "$T/err" ||
    fail "--on hart=hart1: $(cat "$T/err")"
echo "names-check: ok"
