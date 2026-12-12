#!/bin/sh
# trace-check.sh RUNNER RV32_SELFTEST_ELF RV32_SMPTEST_ELF RV32_FUZZTARGET_ELF TEST_RUNNER
#                RV32_NETTEST_ELF - checks of uam-run's traces on rv32-ref (rv32-test for DMA):
#   default      a run without --trace prints none of the new trace lines
#   mmio, sysreg, irq, console
#                on the RISC-V self-test: the lines are there (the UART's LSR read and THR
#                writes, the first write of mtvec, the wire clint:mtip0 -> hart0:mti rising
#                and uart0:irq -> plic:in10, the banner) and every
#                one is identical under the interpreter, --jit and --jit --no-chain
#   --trace-mmio-range, --trace-after  narrow the mmio trace
#   catch-alls   the unknown-mmio first-access line names the instruction (pc, icount);
#                --log-stamp prefixes log lines with the icount
#   exc          exceptions and interrupt entries name the kind and carry the icount, and
#                --trace-after holds them back too
#   sysreg       with --trace-after, first accesses and the summary count from there
#   names        an unknown trace name is an error (exit 2), not a run that traces nothing
#   smp          block lines of processors other than 0 say which processor
#   replay       --fuzz-replay with traces: the boot's section, then one per input, and
#                --history for the input that crashed
#   summaries    mmio (per register), exc (by kind, cause, pc; interrupt handlers), the
#                same on every backend
#   --history    the last N events at the stop, every processor's; the same on every backend
#   --trace-file the traces go to the file, the logs stay on stderr
#   --log-pc     ADDR,REG...: register values; an unknown name is an error
#   --unknown-mmio stop   the run stops at the instruction (exit 131), interpreter and JIT
#   dma          virtio-net's descriptor reads on rv32-test
set -eu
. "$(dirname "$0")/../portable.sh"
RUN=$1
FW=$2
SMP=$3
FUZZ=$4
TRUN=$5
NET=$6
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "trace-check: FAIL: $*" >&2; exit 1; }
R="$RUN --raw-base 0x80000000"

# ---- default: quiet --------------------------------------------------------------
$RUN "$FW" </dev/null >"$T/out" 2>"$T/err" || fail "self-test failed without traces"
grep -q 'SELFTEST PASS' "$T/out" || fail "self-test did not pass"
if grep -Eq '^(mmio|sysreg|irq-in|irq|exc|reset|console|trace):|^blk ' "$T/err"; then
    fail "trace lines printed without --trace"
fi

# ---- mmio, sysreg, irq, console: present and the same on every backend ----------------
for mode in interp jit nochain; do
    case $mode in interp) a="";; jit) a="--jit";; nochain) a="--jit --no-chain";; esac
    # shellcheck disable=SC2086
    $RUN $a -t exc,mmio,sysreg,irq,console --history 16 "$FW" </dev/null >/dev/null 2>"$T/$mode" ||
        fail "$mode: traced self-test failed"
    grep -v '^uam-run:' "$T/$mode" >"$T/$mode.tr"
done
cmp -s "$T/interp.tr" "$T/jit.tr" || { diff "$T/interp.tr" "$T/jit.tr" | head >&2; fail "traces differ: interpreter vs --jit"; }
cmp -s "$T/interp.tr" "$T/nochain.tr" || fail "traces differ: interpreter vs --jit --no-chain"
tr="$T/interp.tr"
grep -Eq '^mmio: r 1 0x10000005 uart0\+0x5 = 0x60 reg=LSR pc=0x[0-9a-f]+ icount=[0-9]+$' "$tr" || fail "no UART LSR read in the mmio trace"
grep -Eq '^mmio: w 1 0x10000000 uart0\+0x0 = 0x55 reg=THR pc=0x[0-9a-f]+ icount=[0-9]+$' "$tr" || fail "no 'U' written to THR"
grep -Eq '^sysreg: first write 0x305 <- 0x[0-9a-f]+ pc=0x[0-9a-f]+ icount=' "$tr" || fail "no first write of mtvec"
grep -Eq '^sysreg: first write 0xc00 <- .*system register exception' "$tr" || fail "faulting CSR write not reported"
grep -Eq '^sysreg:   0x300: [0-9]+ reads, [0-9]+ writes' "$tr" || fail "no sysreg summary"
grep -Eq '^irq-in: clint:mtip0 -> hart0:mti = 1 icount=[0-9]+ ' "$tr" || fail "timer line rise not traced"
grep -Eq '^irq-in: uart0:irq -> plic:in10 = 1 icount=[0-9]+ ' "$tr" || fail "a device-to-device wire not traced"
grep -Eq '^irq-in: hart0:mti: [1-9][0-9]* rises, [1-9][0-9]* falls, level 0 at the stop$' "$tr" || fail "no irq line summary"
grep -Eq '^irq-in: plic:in10: 1 rises, 1 falls, level 0 at the stop$' "$tr" || fail "no summary of a wired device input"
[ "$(grep -c -- '-> hart0:mti = ' "$tr")" -eq "$(grep -c '^irq-in: .*hart0:mti = ' "$tr")" ] ||
    fail "a hart input a wire changes is printed once, as the wire"
grep -Eq '^console: icount=[0-9]+ pc=0x[0-9a-f]+ "UAM self-test \(rv32imac, rv32-ref\)"$' "$tr" || fail "banner not in the console trace"
# the first console byte is the THR write the mmio trace shows at the same icount
ci=$(sed -n 's/^console: icount=\([0-9]*\) .*"UAM self-test.*/\1/p' "$tr")
grep -q "^mmio: w 1 0x10000000 uart0+0x0 = 0x55 reg=THR pc=0x[0-9a-f]* icount=$ci\$" "$tr" ||
    fail "console line's icount ($ci) is not its first byte's"

# ---- narrowing --------------------------------------------------------------------
$RUN -t mmio --trace-mmio-range 0x10000005:0x10000006 "$FW" </dev/null >/dev/null 2>"$T/rng" || true
grep -q '^mmio: r 1 0x10000005' "$T/rng" || fail "--trace-mmio-range dropped the range"
if grep -E '^mmio: [rw] |^mmio:   0x' "$T/rng" | grep -vq ' 0x10000005 '; then fail "--trace-mmio-range let other addresses through"; fi
$RUN -t mmio --trace-after 2000 "$FW" </dev/null >/dev/null 2>"$T/aft" || true
first=$(sed -n 's/^mmio: [rw] .* icount=\([0-9]*\)$/\1/p' "$T/aft" | head -1)
[ -n "$first" ] && [ "$first" -ge 2000 ] || fail "--trace-after: mmio line at icount $first"

# lui t0,0x20000; 1: lw t1,20(t0); andi t1,t1,0x20; beqz t1,1b; 2: j 2b
printf '\267\002\000\040\003\243\102\001\023\163\003\002\343\014\003\376\157\000\000\000' >"$T/bit.bin"

# ---- catch-all lines name the instruction; --log-stamp ---------------------------------
$R --unknown-mmio zero -n 50 "$T/bit.bin" </dev/null >/dev/null 2>"$T/u" || true
grep -q '^\[warn\] unknown-mmio: first read of 4 bytes at 0x20000014 pc=0x80000004 icount=2$' "$T/u" ||
    fail "unknown-mmio first access without its instruction"
$R --log-stamp --unknown-mmio zero -n 50 "$T/bit.bin" </dev/null >/dev/null 2>"$T/u" || true
grep -q '^@2 \[warn\] unknown-mmio: first read' "$T/u" || fail "--log-stamp: no icount prefix"

# ---- exc: names, icount, --trace-after ----------------------------------------------
$RUN -t exc "$FW" </dev/null >/dev/null 2>"$T/exc" || fail "self-test failed with -t exc"
grep -Eq '^exc: kind=0 \(trap\) pc=0x[0-9a-f]+ cause=0x[0-9a-f]+ tval=0x[0-9a-f]+ icount=[0-9]+$' "$T/exc" ||
    fail "exc line without its kind name or icount"
grep -Eq '^exc: kind=6 \(sysreg\) .* icount=[0-9]+$' "$T/exc" || fail "no faulting CSR access in the exc trace"
grep -Eq '^irq: entered handler at 0x[0-9a-f]+ from pc=0x[0-9a-f]+ lines=0x80 icount=[0-9]+$' "$T/exc" ||
    fail "interrupt entry without its origin, lines or icount"
last=$(sed -n 's/^exc: .* icount=\([0-9]*\)$/\1/p' "$T/exc" | tail -1)
$RUN -t exc --trace-after "$last" "$FW" </dev/null >/dev/null 2>"$T/exc2" || true
lo=$(sed -nE 's/^(exc|irq): .* icount=([0-9]*)$/\2/p' "$T/exc2" | sort -n | head -1)
[ -n "$lo" ] && [ "$lo" -ge "$last" ] || fail "--trace-after $last: an exc/irq line at icount $lo"

# ---- sysreg: the window decides what is first ---------------------------------------
$RUN -t sysreg --trace-after 3000 "$FW" </dev/null >/dev/null 2>"$T/sr" || true
if sed -n 's/^sysreg: first .* icount=\([0-9]*\)$/\1/p' "$T/sr" | awk '$1 < 3000 { bad = 1 } END { exit !bad }'; then
    fail "--trace-after 3000: a sysreg line from before the window"
fi
grep -Eq '^sysreg: first (read|write) ' "$T/sr" || fail "no first accesses in the --trace-after window"

# ---- an unknown trace name stops the run before it starts ----------------------------
rc=0; $RUN -t mmio,nosuch "$FW" </dev/null >/dev/null 2>"$T/bad" || rc=$?
[ "$rc" = 2 ] || fail "-t nosuch: exit $rc, not 2"
grep -q "unknown trace 'nosuch'" "$T/bad" || fail "-t nosuch: not named"

# ---- smp: which hart ran a block -------------------------------------------------------
$RUN -o cpus=2 -t blocks -n 20000 "$SMP" </dev/null >/dev/null 2>"$T/smp" || true
grep -Eq '^blk 0x[0-9a-f]+ icount=[0-9]+ hart=hart1$' "$T/smp" || fail "no block line marked hart=hart1"
grep -Eq '^blk 0x[0-9a-f]+ icount=[0-9]+$' "$T/smp" || fail "no block line of processor 0"

# ---- replay: one section per input ---------------------------------------------------
mkdir "$T/in"
printf 'hello' >"$T/in/1"
printf 'again' >"$T/in/2"
begin=$("${READELF:-readelf}" -sW "$FUZZ" | awk '$NF == "fuzz_iteration" { print "0x" $2; exit }')
$RUN --fuzz-begin "$begin" --fuzz-input uart0 -t sysreg --fuzz-replay "$T/in" "$FUZZ" </dev/null \
    >/dev/null 2>"$T/rp" || fail "replay with traces failed"
grep '^trace: ' "$T/rp" >"$T/rp.s"
printf 'trace: the boot to the begin pc ends\ntrace: input 1\ntrace: input 2\n' >"$T/rp.want"
cmp -s "$T/rp.s" "$T/rp.want" || { cat "$T/rp.s" >&2; fail "replay: trace sections are not boot, input 1, input 2"; }

# ---- summaries (from the backend runs above) ------------------------------------------
grep -Eq '^mmio:   0x10000005 uart0\+0x5: [1-9][0-9]* reads \(always 0x60\), 0 writes, first pc=0x[0-9a-f]+ reg=LSR$' "$tr" ||
    fail "no summary line for the UART's LSR"
grep -Eq '^mmio:   0x10000000 uart0\+0x0: 0 reads, [1-9][0-9]* writes \(last 0x[0-9a-f]+\)' "$tr" ||
    fail "no summary line for the UART's THR"
grep -Eq '^mmio: [0-9]+ device registers accessed' "$tr" || fail "no mmio summary heading"
grep -Eq '^exc: [1-9][0-9]* exceptions taken \(by kind, cause and pc\):$' "$tr" || fail "no exc summary"
grep -Eq '^exc:   load-fault cause=0x0 pc=0x[0-9a-f]+: 1 time, last tval=0xf0000000, first icount=[0-9]+$' "$tr" ||
    fail "the load fault is not in the exc summary"
grep -Eq '^irq:   0x[0-9a-f]+: [1-9][0-9]* times?, last lines=0x[0-9a-f]+, first icount=[0-9]+$' "$tr" ||
    fail "the timer handler is not in the interrupt summary"
grep -Eq '^history: hart0: the last 16 events before the stop \(oldest first\):$' "$tr" || fail "no history heading"
[ "$(grep -c '^history:   ' "$tr")" = 16 ] || fail "history: not 16 events"
$RUN -t mmio-summary "$FW" </dev/null >/dev/null 2>"$T/ms" || true
grep -q '^mmio:   0x10000005 uart0+0x5' "$T/ms" || fail "mmio-summary: no summary"
grep -Eq '^mmio: [rw] ' "$T/ms" && fail "mmio-summary printed per-access lines"
# a range next to mmio-summary narrows the summary and does not turn the stream on
$RUN -t mmio-summary --trace-mmio-range 0x10000005:0x10000006 "$FW" </dev/null >/dev/null 2>"$T/msr" || true
grep -q '^mmio:   0x10000005 uart0+0x5' "$T/msr" || fail "mmio-summary with a range: no summary"
grep -Eq '^mmio: [rw] ' "$T/msr" && fail "mmio-summary with a range printed per-access lines"
if grep -E '^mmio:   0x' "$T/msr" | grep -vq ' 0x10000005 '; then fail "mmio-summary with a range: other registers in the summary"; fi
# and a range by itself still asks for the mmio trace
$RUN --trace-mmio-range 0x10000005:0x10000006 "$FW" </dev/null >/dev/null 2>"$T/ronly" || true
grep -q '^mmio: r 1 0x10000005' "$T/ronly" || fail "--trace-mmio-range alone: no mmio trace"

# ---- --history on every processor ---------------------------------------------------
$RUN -o cpus=2 --history 4 -n 20000 "$SMP" </dev/null >/dev/null 2>"$T/hs" || true
grep -q '^history: hart0: the last 4 events' "$T/hs" || fail "--history: no hart0 history"
grep -q '^history: hart1: the last 4 events' "$T/hs" || fail "--history: no hart1 history"

# ---- --trace-file ---------------------------------------------------------------------
$RUN -t exc,mmio --history 4 --trace-file "$T/tf" "$FW" </dev/null >/dev/null 2>"$T/tfe" || fail "--trace-file run failed"
grep -q '^exc: kind=' "$T/tf" && grep -q '^mmio: r ' "$T/tf" && grep -q '^history: hart0' "$T/tf" ||
    fail "--trace-file: traces missing from the file"
grep -Eq '^(exc|mmio|history):' "$T/tfe" && fail "--trace-file: traces still on stderr"
grep -q '^uam-run: stop requested' "$T/tfe" || fail "--trace-file: the stop line left stderr"

# ---- --log-pc with registers ---------------------------------------------------------
main=$("${READELF:-readelf}" -sW "$FW" | awk '$NF == "main" { print "0x" $2; exit }')
$RUN --log-pc "$main,a0,ra,sp" "$FW" </dev/null >/dev/null 2>"$T/lp" || true
grep -Eq "^uam-run: pc $main reached \(hit 1, icount [0-9]+\) a0=0x[0-9a-f]+ ra=0x[0-9a-f]+ sp=0x[0-9a-f]+\$" "$T/lp" ||
    fail "--log-pc: no register values"
rc=0; $RUN --log-pc "$main,nosuch" "$FW" </dev/null >/dev/null 2>"$T/lp2" || rc=$?
[ "$rc" = 2 ] && grep -q "no register 'nosuch' (registers: zero ra sp" "$T/lp2" ||
    fail "--log-pc: an unknown register is not an error naming the registers"

# ---- --unknown-mmio stop ----------------------------------------------------------------
for a in "" "--jit"; do
    rc=0
    # shellcheck disable=SC2086
    $R $a --unknown-mmio stop -d "$T/bit.bin" </dev/null >/dev/null 2>"$T/us" || rc=$?
    [ "$rc" = 131 ] || fail "--unknown-mmio stop $a: exit $rc, not 131"
    grep -q '^uam-run: unmapped read of 4 bytes at 0x20000014 by hart0 pc 0x80000004 (icount 2): nothing decodes it' "$T/us" ||
        fail "--unknown-mmio stop $a: no report of the access"
    grep -q '^uam-run: access to an unmapped address (status 0) at pc=0x80000004 after 2 instructions$' "$T/us" ||
        fail "--unknown-mmio stop $a: not stopped at the instruction"
done
rc=0; $RUN --unknown-mmio stop --fuzz-begin 0x80000000 --fuzz-replay "$T/in" "$FUZZ" </dev/null >/dev/null 2>&1 || rc=$?
[ "$rc" = 2 ] || fail "--unknown-mmio stop with fuzzing: exit $rc, not 2"

# ---- replay: --history for the input that crashed ---------------------------------------
printf 'FUZ!' >"$T/in/3"
$RUN --fuzz-begin "$begin" --fuzz-input uart0 --history 3 --fuzz-replay "$T/in" "$FUZZ" </dev/null \
    >/dev/null 2>"$T/rh" || true
sed -n '/^trace: input 3$/,$p' "$T/rh" | grep -q '^history: hart0: the last 3 events' ||
    fail "replay --history: no history for the crashing input"
sed -n '/^trace: input 1$/,/^trace: input 3$/p' "$T/rh" | grep -q '^history:' &&
    fail "replay --history: history printed for an ok input"

# ---- dma ---------------------------------------------------------------------------------
timeout 60 $TRUN -b rv32-test --nic net0=null -t dma -n 5000000 "$NET" </dev/null >/dev/null 2>"$T/dma" || true
grep -Eq '^dma: r 16 0x[0-9a-f]+ dram\+0x[0-9a-f]+ by [a-z0-9_.-]+ pc=0x[0-9a-f]+ icount=[0-9]+$' "$T/dma" ||
    fail "no virtio descriptor read in the dma trace"

echo "trace-check: ok"
