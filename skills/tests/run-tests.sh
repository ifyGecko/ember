#!/usr/bin/env bash
# run-tests.sh - end-to-end regression test of the skills' tooling (ember-dev-build, and the
# ember-fuzz checks in steps 3 and 4) against an ember checkout. Re-run it after moving the pin.
#
#   1. scaffold a project per ISA (MIPS BE, RV32, ARM LE and BE8, x86-64 PC, PowerPC classic
#      and Book E, 64-bit PowerPC, AVR, AVR32A and B, PIC18, PIC32, 8051, 6502, Z80, Xtensa LE and BE); every
#      template must build warning-free and register its board; every other --model's board
#      must compile warning-free
#   2. run ember's own self-tests on the bare boards: each must stall on (or, Z80, write
#      to) the reference board's console UART, which the bare board does not have, and
#      log_summary.py must report that address; with UNKNOWN_MMIO=stop, --history and the
#      exc/mmio summaries the RV run stops at the first unmodelled access (exit 131) and
#      log_summary.py reports all of it; the x86-64 PC template must run the x86
#      self-test (real, protected and long mode, SMM) to PASS, interpreter and JIT
#   3. wire the example devices (references/examples) into the fixture board, build the
#      fixture firmware, and run it: stride-4 16550 behind reg_stride, soc_uart byte stores,
#      entry registers from the board hook, a guest-triggered chip reset (image re-placed),
#      NOR flash as ROMD (ID, program, erase; kseg0/kseg1/mirror views),
#      timer -> intc -> CPU interrupt with WAIT, the test finisher - interpreter and --jit;
#      with the interrupt unwired the run must end in a clean deadlock (exit 125); an HLE
#      PC hook (fixture/testbrd_hle.c) replaces a firmware function; its system calls answered
#      (-o calls=1, --trace call, a snapshot between two calls); an --mmio-rule answers
#      an unmodelled register; runs split by --save-snapshot / --load-snapshot (interpreter
#      and JIT on either side) equal the uninterrupted run, so every example device saves
#      and restores its state; ember-fuzz: the harness replays inputs through the board's
#      named input (uart0) from a snapshot at a begin pc, and replay_summary.py groups them;
#      a --guard read guard gives the crash-guard verdict (exit 25), grouped by guard;
#      the board's -o parts=1 (testbrd_parts_board.c: a card in a slot, a memory and a slot on
#      an I2C bus, a memory on an SPI bus, a drive on the media base) with fixture/fw/parts.c:
#      interpreter and --jit, --plug and --medium, cuts inside a transaction and a request,
#      --trace slot,i2c,spi, a recording and its replay, the image file left as it was,
#      a change in each fuzz input, a store written through refused
#   4. the PC platform: the x86 template with the PC examples (references/examples/pc) wired
#      in as a Q35-class chipset (fixture/pc/pcbrd_board.c) runs fixture/pc/fw from the reset
#      vector: Super I/O deciding COM1's decode, PCI IDs, ECAM through PCIEXBAR, PAM
#      shadowing, the ACPI PM timer, an APM SMI with TSEG visible only in SMM, the SPI
#      controller (descriptor, write gate, program/erase seen through the BIOS window, code
#      rewritten in place), SMBus SPD reads, a 0xCF9 reset - from CFI and from SPI flash,
#      interpreter and JIT; snapshot splits; x86 fuzz replay through the board's com1 input
#      (an oracle crash and a #UD); gdb_trace_calls.py on 32-bit code; and, when OVMF is
#      installed, OVMF boots to the UEFI shell on the same board
#   5. layering: a device may include uam/state.h, uam/blockdev.h, uam/machine.h, uam/dma_map.h and uam/input.h;
#      check-layering.sh rejects one including uam/hart.h. Guardrails: rebuild.sh rejects uncaptured ember
#      edits; regen-patches.sh exports them as a format-patch file that build-ember.sh applies
#      as a commit on the pin and `git am` lands upstream; repin.sh rebases it onto a newer
#      upstream and drops it once upstream has it; build-ember.sh refuses a dirty working copy
#   6. a board of several machines (ember's test board pair-test, through its test runner):
#      the run's closing lines, a name without its machine refused, log_summary.py on one
#      machine's lines, a world snapshot saved at --max-time and loaded, the monitor's world
#      commands, --threads (several-machines.md's worked command: the digests of the run
#      without it, late events 0; --gdb with it refused); fuzzing one machine: crash-peer (exit 27), replay_summary.py grouping it,
#      triage.py naming the machine under test, minimize.py on a crash-peer input, the
#      peer's stop as a plain run from the begin snapshot
#   7. recording and the media streams (with a script's waits for frames, places and conditions, a session
#      entered from the monitor and replayed, the fuzz route events:, --cov-by): a console session recorded and replayed (with a
#      trace and --history; --backtrace refused; a --break keeps exit 127; cut into a snapshot and
#      replayed on; refused with fuzzing), a recorded crash replayed, cut and fuzzed from the
#      cut; a run on a hub recorded and replayed with --link PORT=none; --input through the rv32-test 8042 and the PC template's (refused without a
#      taker); --audio digest the same in two runs; --video digest the same in two runs, the
#      state digest the one without it
#   8. bus timing: the 6502 scaffold on fixture/bus's board (a cycle clock, the example DMA
#      engine references/examples/soc_dma.c behind a wait state): bus-timing.md's program
#      to its hand-worked cycle counts with the brick (interpreter and JIT) and without, the
#      engine read busy only without it, a snapshot holding a pending steal, the time limit
#      never passed, the refusal on the instruction clock; every SKILL.md description at
#      most 1024 characters, every reference a SKILL.md names present
#
# Usage: skills/tests/run-tests.sh [EMBER_GIT_SOURCE]   (default: $EMBER_UPSTREAM or ~/ember)
# The projects pin EMBER_GIT_SOURCE's HEAD commit: commit ember changes before testing them.
# Needs: git, meson, ninja, cc, python3; mips-linux-gnu-gcc (step 3); gcc with -m32 support
# (step 4); ember's own test firmware (`meson compile -C build firmware` in
# EMBER_GIT_SOURCE; another build directory: EMBER_BUILD) for step 2 (each run skipped
# when absent); gdb-multiarch and an OVMF install (OVMF_DIR, default
# /usr/share/OVMF: OVMF_CODE_4M.fd + OVMF_VARS_4M.fd) for the optional checks in step 4.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SK="$HERE/../ember-dev-build"
UP="${1:-${EMBER_UPSTREAM:-$HOME/ember}}"
UP="$(cd "$UP" && pwd)"
FW="${EMBER_BUILD:-$UP/build}/tests"   # ember's test firmware: $FW/firmware-<isa>/
pin_of() { sed -n 's/^revision *= *//p' "$1/subprojects/ember.wrap"; }
# list every emulation/*.c of a project in its emulation/meson.build
list_sources() {
    { echo "board_sources = files("; for f in "$1"/emulation/*.c; do echo "  '$(basename "$f")',"; done; echo ")"; } \
        > "$1/emulation/meson.build"
}
T="$(mktemp -d)"
pass=0; fail=0; finished=0
# A step outside a check that fails stops the run (set -e). It is a failure: the ERR trap
# names the command (one at this level; one inside a function only stops the run), and the
# EXIT trap counts it and prints the totals, so that the last line is never the PASS of a
# run that did not finish.
trap 'echo "FAIL  line $LINENO: $BASH_COMMAND (exit $?)"' ERR
trap 'rc=$?; rm -rf "$T"; if [[ $finished -eq 0 ]]; then
          echo "FAIL  the run stopped (exit $rc) before its end"
          echo "== $pass passed, $((fail + 1)) failed (stopped early) =="; exit 1; fi' EXIT
ok()  { echo "PASS  $*"; pass=$((pass+1)); }
bad() { echo "FAIL  $*"; fail=$((fail+1)); }
check() { local what="$1"; shift; if "$@" >/dev/null 2>&1; then ok "$what"; else bad "$what"; fi; }
# grep that reads all its input: in `cmd | grep -q` grep stops at the first match, and with
# pipefail cmd's SIGPIPE then fails the pipeline: a match taken for none. Text held in a
# variable is searched with grep -q ... <<< "$out" (no pipeline).
has() { grep "$@" > /dev/null; }

# 1. scaffolds
"$SK/scripts/new-emulation.sh" testbrd --dir "$T/mips" --isa mips32be --ember-upstream "$UP" \
    --image-base 0x80000000 --entry 0x80000000 >/dev/null
"$SK/scripts/new-emulation.sh" rv-test --dir "$T/rv" --isa rv32 --ember-upstream "$UP" >/dev/null
"$SK/scripts/new-emulation.sh" arm-test --dir "$T/arm" --isa arm --ember-upstream "$UP" >/dev/null
"$SK/scripts/new-emulation.sh" armeb-test --dir "$T/armeb" --isa armeb --ember-upstream "$UP" >/dev/null
"$SK/scripts/new-emulation.sh" pcbrd --dir "$T/pc" --isa x86_64 --ember-upstream "$UP" >/dev/null
# the other ISAs: name isa model [scaffold options]
NEW_ISAS=("ppc ppc classic" "ppcbe ppc booke" "ppc64 ppc64 base" "avr avr eplus" "avr32 avr32 a" "avr32b avr32 b"
          "pic pic pic18" "pic32 pic32 mx" "mcs51 mcs51 8052" "m6502 m6502 nmos --ram-size 0x7f00"
          "z80 z80 nmos" "xtensa xtensa lx6" "xtensaeb xtensaeb lx6")
for v in "${NEW_ISAS[@]}"; do
    read -r p isa model extra <<< "$v"
    "$SK/scripts/new-emulation.sh" "$p-test" --dir "$T/$p" --isa "$isa" --model "$model" $extra \
        --ember-upstream "$UP" >/dev/null || bad "$p: scaffold"
done
# one hash, even from a local clone (ls-remote HEAD also lists refs/remotes/origin/HEAD)
[[ "$(pin_of "$T/pc")" =~ ^[0-9a-f]{40}$ ]] && ok "new-emulation.sh: the pin is one hash" \
    || { bad "new-emulation.sh: the pin is one hash"; cat "$T/pc/subprojects/ember.wrap"; }
for p in mips rv arm armeb pc ppc ppcbe ppc64 avr avr32 avr32b pic pic32 mcs51 m6502 z80 xtensa xtensaeb; do
    out="$("$T/$p/scripts/build-ember.sh" 2>&1)" && ok "$p: template builds" || { bad "$p: template builds"; echo "$out" | tail -20; }
    grep -q "warning:" <<< "$out" && bad "$p: template has warnings" || ok "$p: no warnings"
    grep -q "registered" <<< "$out" && ok "$p: board registered" || bad "$p: board registered"
done
# the scaffold's own check, through meson
out="$(meson test -C "$T/rv/build" 2>&1)" && grep -q "registered  *OK" <<< "$out" \
    && ok "rv: meson test runs the scaffold's registered check" || { bad "rv: meson test"; echo "$out" | tail -8; }
# every other CPU model: the generated board compiles warning-free, with ember's include/ alone
for v in "ppc booke" "ppc altivec" "ppc64 altivec" "avr e" "avr xm" "avr xt" "avr rc" "pic baseline" "pic mid" "pic enhanced" \
         "pic32 mm" "pic32 mz" "mcs51 8051" "mcs51 cip51" "m6502 2a03" "m6502 65c02" "m6502 r65c02" \
         "z80 cmos" "xtensa lx106" "xtensa lx7" "xtensaeb lx106" "xtensaeb lx7"; do
    read -r isa model <<< "$v"; d="$T/models/$isa-$model"
    "$SK/scripts/new-emulation.sh" mt --dir "$d" --isa "$isa" --model "$model" --ember-upstream "$UP" >/dev/null \
        && out="$(cc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
                  -I"$T/mips/subprojects/ember/include" \
                  -I"$d/emulation" -c "$d/emulation/mt_board.c" -o /dev/null 2>&1)" \
        && [[ -z "$out" ]] && ok "$isa --model $model: board compiles warning-free" \
        || { bad "$isa --model $model: board compiles warning-free"; echo "$out" | head -10; }
done

# 2. bare boards stall on the console poll
run_bare() {  # proj image expect-addr-substring [exit code, default 124]
    [[ -f "$2" ]] || { echo "skip  $1 bare run ($2 missing: meson compile -C ${EMBER_BUILD:-$UP/build} firmware)"; return; }
    (cd "$T/$1" && mkdir -p build && IMAGE="$2" timeout -k 5 60 ./run.sh -n 2000000 > build/c.txt 2> build/e.log < /dev/null) || true
    python3 "$T/$1/scripts/log_summary.py" "$T/$1/build/e.log" > "$T/$1/build/s.txt"
    grep -q "exit ${4:-124}" "$T/$1/build/s.txt" && grep -q "$3" "$T/$1/build/s.txt" \
        && ok "$1: bare board stalls on the console UART ($3)" \
        || { bad "$1: bare board stalls on the console UART ($3)"; sed -n '2,3p;/first distinct/,/^$/p' "$T/$1/build/s.txt" | head -12; }
}
run_bare mips "$FW/firmware-mips/selftest-be.elf" "0x1fd003fd"
run_bare rv "$FW/firmware/selftest.elf" "0x10000005"
run_bare arm "$FW/firmware-arm/selftest-arm.elf" "0x1c000005"
run_bare armeb "$FW/firmware-arm/selftest-arm-be.elf" "0x1c000005"
run_bare ppc "$FW/firmware-ppc/selftest.elf" "0xf0000005"
run_bare ppcbe "$FW/firmware-ppc/selftest-booke.elf" "0xf0000005"
run_bare ppc64 "$FW/firmware-ppc64/selftest.elf" "0xf0000005"
run_bare avr "$FW/firmware-avr/selftest-eplus.elf" "phys 0x8000e5"
run_bare avr32 "$FW/firmware-avr32/selftest-a.elf" "0xffff1405"
run_bare avr32b "$FW/firmware-avr32/selftest-b.elf" "0xffff1405"
run_bare pic "$FW/firmware-pic/selftest-pic18.elf" "phys 0x800f65"
run_bare pic32 "$FW/firmware-pic32/selftest-mx.elf" "0x1f820005"
run_bare mcs51 "$FW/firmware-mcs51/selftest-8052.bin" "phys 0x2000098"
run_bare m6502 "$FW/firmware-6502/selftest-nmos.bin" "0x7f05"
run_bare z80 "$FW/firmware-z80/selftest-nmos.bin" "phys 0x10000)" 125
run_bare xtensa "$FW/firmware-xtensa/selftest-lx6.elf" "0x60000005"
run_bare xtensaeb "$FW/firmware-xtensa/selftest-lx6-be.bin" "0x60000005"
# an 8-bit core has no bus error: a store to ROM stops it, and log_summary must say so
python3 -c "
import sys
rom = bytearray(b'\xea' * 0x8000); rom[:3] = b'\x8d\x00\x90'; rom[0x7ffc:0x7ffe] = b'\x00\x80'
open(sys.argv[1], 'wb').write(rom)" "$T/m6502/build/halt.bin"
(cd "$T/m6502" && IMAGE="$T/m6502/build/halt.bin" timeout -k 5 60 ./run.sh -n 100000 > build/c.txt 2> build/halt.log < /dev/null) || true
python3 "$T/m6502/scripts/log_summary.py" "$T/m6502/build/halt.log" | has "core halted at pc 0x8000: store to nothing at bus address 0x9000" \
    && ok "log_summary: a halted 8-bit core is reported" \
    || { bad "log_summary: a halted 8-bit core is reported"; tail -5 "$T/m6502/build/halt.log"; }
# diagnostics through run.sh: UNKNOWN_MMIO=stop halts at the first unmodelled access (exit 131),
# and log_summary.py reports the access, the --history tail and the exc and mmio summaries
if [[ -f "$FW/firmware/selftest.elf" ]]; then
    (cd "$T/rv" && IMAGE="$FW/firmware/selftest.elf" UNKNOWN_MMIO=stop TRACE=exc,mmio-summary \
        timeout -k 5 60 ./run.sh -n 2000000 --history 8 > build/c.txt 2> build/stop.log < /dev/null) || true
    python3 "$T/rv/scripts/log_summary.py" "$T/rv/build/stop.log" > "$T/rv/build/stop.txt"
    grep -q "exit 131" "$T/rv/build/stop.txt" \
        && grep -q "^== --unknown-mmio stop" "$T/rv/build/stop.txt" \
        && grep -q "^== --history" "$T/rv/build/stop.txt" \
        && grep -q "^== device registers at the stop" "$T/rv/build/stop.txt" \
        && ok "diagnostics: UNKNOWN_MMIO=stop, --history and the summaries through run.sh and log_summary" \
        || { bad "diagnostics: UNKNOWN_MMIO=stop, --history and the summaries through run.sh and log_summary"; \
             tail -8 "$T/rv/build/stop.log"; }
fi
# ember-fuzz: fuzz.sh's UNKNOWN_MMIO=fault is what turns a wild load into a crash
python3 -c "
import struct, sys
open(sys.argv[1], 'wb').write(struct.pack('<5I', 0x13, 0x400005b7, 0x5a503, 0x13, 0x6f))" "$T/rv/build/wild.bin"
mkdir -p "$T/rv/wild-in"; printf x > "$T/rv/wild-in/a"
for v in "fault 20 crash-fault" "zero 0 ok"; do
    read -r um want verdict <<< "$v"; rc=0
    (cd "$T/rv" && IMAGE="$T/rv/build/wild.bin" UNKNOWN_MMIO="$um" TRACE= timeout -k 5 60 ./run.sh -n 100000 \
        --fuzz-begin 0x80000000 --fuzz-end 0x8000000c --fuzz-input mem:0x80001000 --fuzz-replay "$T/rv/wild-in" \
        > build/w.txt 2> build/w.log < /dev/null) || rc=$?
    [[ $rc == "$want" ]] && grep -q ": $verdict" "$T/rv/build/w.txt" && ok "ember-fuzz: UNKNOWN_MMIO=$um gives $verdict" \
        || { bad "ember-fuzz: UNKNOWN_MMIO=$um gives $verdict (exit $rc)"; cat "$T/rv/build/w.txt"; tail -3 "$T/rv/build/w.log"; }
done
# the PC template runs ember's x86 self-test as a raw stage (real mode at 0); its software
# SMIs need the stand-in APM port
X86ST="$FW/firmware-x86/selftest.bin"
if [[ -f "$X86ST" ]]; then
    for v in "" "--jit"; do
        (cd "$T/pc" && mkdir -p build && IMAGE="$X86ST" timeout -k 5 60 ./run.sh -o apm-smi=1 $v -n 20000000 \
            > build/st.txt 2> build/st.log < /dev/null) || true
        grep -q "x86 selftest: real prot long PASS" "$T/pc/build/st.txt" && ok "pc: template runs the x86 self-test ${v:-(interp)}" \
            || { bad "pc: template runs the x86 self-test $v"; cat "$T/pc/build/st.txt"; tail -3 "$T/pc/build/st.log"; }
    done
    # the AMD64 SMRAM save state and AMD's SMRAM registers, by board option
    if [[ -f "$FW/firmware-x86/smm-amd.bin" ]]; then
        (cd "$T/pc" && IMAGE="$FW/firmware-x86/smm-amd.bin" timeout -k 5 60 ./run.sh -o apm-smi=1 -o smm-map=amd64 -n 20000000 > build/amd.txt 2> build/amd.log < /dev/null) || true
        grep -q "io+0x700: .*(last 0x5555)" "$T/pc/build/amd.log" && ok "pc: template runs the AMD64 SMM self-test" \
            || { bad "pc: template runs the AMD64 SMM self-test"; cat "$T/pc/build/amd.txt"; tail -3 "$T/pc/build/amd.log"; }
    fi
    # --input reaches the PC template's 8042 (references/record-replay.md); a template
    # without a device that takes it refuses it
    printf 'wait 1ms\ntype ok\\n\nclick 0\n' > "$T/pc/build/keys.txt"
    (cd "$T/pc" && IMAGE="$X86ST" timeout -k 5 60 ./run.sh -o apm-smi=1 --input build/keys.txt -n 20000000 \
        > build/keys.out 2> build/keys.log < /dev/null) || true
    grep -q "x86 selftest: real prot long PASS" "$T/pc/build/keys.out" && ! grep -q 'refused\|no input stream' "$T/pc/build/keys.log" \
        && ok "pc: the template's 8042 takes --input" \
        || { bad "pc: the template's 8042 takes --input"; tail -3 "$T/pc/build/keys.log"; }
    rc=0; (cd "$T/rv" && IMAGE="$FW/firmware/selftest.elf" TRACE= timeout -k 5 60 ./run.sh --input "$T/pc/build/keys.txt" \
        -n 1000 > /dev/null 2> build/keys.log < /dev/null) || rc=$?
    [[ $rc -eq 2 ]] && grep -q "offers no input stream (no device of it takes /input)" "$T/rv/build/keys.log" \
        && ok "--input refused by a board without a taker" || bad "--input refused by a board without a taker"
    # without the APM port the SMI goes nowhere: log_summary must say so
    (cd "$T/pc" && IMAGE="$X86ST" timeout -k 5 60 ./run.sh -n 20000000 > build/nosmi.txt 2> build/nosmi.log < /dev/null) || true
    python3 "$T/pc/scripts/log_summary.py" "$T/pc/build/nosmi.log" | has "software SMI lost" \
        && ok "log_summary: a software SMI nothing decodes is reported" \
        || { bad "log_summary: lost software SMI"; grep -i "b2" "$T/pc/build/nosmi.log" | head -3; }
else
    echo "skip  pc: x86 self-test ($X86ST missing: meson compile -C ${EMBER_BUILD:-$UP/build} firmware)"
fi

# 3. fixture firmware on the wired board
P="$T/mips"
cp "$SK"/references/examples/*.[ch] "$P/emulation/"
cp "$HERE"/fixture/testbrd_*.[ch] "$P/emulation/"
if "$P/scripts/rebuild.sh" >/dev/null 2>&1; then bad "a source not in emulation/meson.build is rejected"; else ok "a source not in emulation/meson.build is rejected"; fi
list_sources "$P"
check "fixture: rebuild" "$P/scripts/rebuild.sh"
if command -v mips-linux-gnu-gcc >/dev/null; then
    mkdir -p "$T/fw"
    mips-linux-gnu-gcc -march=mips32r2 -mabi=32 -EB -O2 -std=gnu11 -ffreestanding -fno-builtin \
        -fno-pic -mno-abicalls -fno-stack-protector -nostdlib -nostartfiles -G0 -static -no-pie \
        -Wl,-T,"$HERE/fixture/fw/link.ld" -Wl,--build-id=none -Wl,--no-warn-rwx-segments \
        "$HERE/fixture/fw/start.S" "$HERE/fixture/fw/main.c" -o "$T/fw/fw.elf"
    mips-linux-gnu-objcopy -O binary "$T/fw/fw.elf" "$T/fw/fw.bin"
    expect=$'boot a0=00001234 sp=803fffe0\nchip reset\nboot a0=00001234 sp=803fffe0\nafter reset\nflash ok\nirq ok'
    for v in "con=stride" "con=soc" "con=stride --jit"; do
        rc=0; (cd "$P" && IMAGE="$T/fw/fw.bin" ./run.sh -o $v -n 5000000 > build/fx.txt 2> build/fx.log < /dev/null) || rc=$?
        [[ "$rc" -eq 0 && "$(cat "$P/build/fx.txt")" == "$expect" ]] && ok "fixture run ($v)" \
            || { bad "fixture run ($v): exit $rc"; cat "$P/build/fx.txt"; tail -5 "$P/build/fx.log"; }
    done
    # the scaffold's boot check: skipped without an image, then the firmware through run.sh
    out="$(meson test -C "$P/build" 2>&1)" && grep -q "boot  *SKIP" <<< "$out" \
        && ok "meson test: boot is skipped without an image" || { bad "meson test: boot skipped without an image"; echo "$out" | tail -8; }
    cp "$T/fw/fw.bin" "$P/firmware/firmware.bin"; printf 'chip reset\nafter reset\nirq ok\n' > "$P/tests/boot.expect"
    out="$(meson test -C "$P/build" 2>&1)" && grep -q "boot  *OK" <<< "$out" \
        && ok "meson test: boot runs the firmware to boot.expect" || { bad "meson test: boot"; echo "$out" | tail -8; }
    printf 'no such line\n' > "$P/tests/boot.expect"
    if meson test -C "$P/build" >/dev/null 2>&1; then bad "meson test: boot fails on a missing line"; else ok "meson test: boot fails on a missing line"; fi
    rm -f "$P/firmware/firmware.bin"; : > "$P/tests/boot.expect"
    rc=0; (cd "$P" && IMAGE="$T/fw/fw.bin" ./run.sh -o hle=1 -n 5000000 > build/hx.txt 2> build/hx.log < /dev/null) || rc=$?
    [[ "$rc" -eq 0 && "$(cat "$P/build/hx.txt")" == "00001234803fffe000001234803fffe0" ]] \
        && ok "HLE hook replaces puts_" || bad "HLE hook replaces puts_ (exit $rc)"
    # board-skeleton.md, "Answering the guest's system calls": v0 = 1, a0 = 20, syscall; v0 = 1, syscall; v0 = 9, syscall
    printf '\044\002\000\001\044\004\000\024\000\000\000\014\044\002\000\001\000\000\000\014\044\002\000\011\000\000\000\014\020\000\377\377\000\000\000\000' > "$T/sys.bin"
    rc=0; (cd "$P" && IMAGE="$T/sys.bin" ./run.sh -o calls=1 -n 6 -t call --log-pc 0x80000014,r2 --state-digest \
        > build/ca.txt 2> build/ca.log < /dev/null) || rc=$?
    [[ $rc -eq 124 ]] && grep -q '^call: system number=0 pc=0x80000008 answered by sys0 icount=3' "$P/build/ca.log" \
        && grep -q 'r2=0x28\b' "$P/build/ca.log" \
        && ok "calls: a board answers the guest's system calls" \
        || { bad "calls: a board answers the guest's system calls (exit $rc)"; tail -6 "$P/build/ca.log"; }
    (cd "$P" && rm -f build/ca.snap && IMAGE="$T/sys.bin" ./run.sh -o calls=1 -n 3 --save-snapshot build/ca.snap \
        && IMAGE="$T/sys.bin" ./run.sh -o calls=1 -n 3 --load-snapshot build/ca.snap --state-digest) > "$P/build/cb.log" 2>&1 < /dev/null || true
    dg="$(grep -o 'state digest [0-9a-f]*' "$P/build/ca.log" || true)"
    [[ -n "$dg" ]] && grep -q "$dg" "$P/build/cb.log" \
        && ok "calls: a snapshot between two calls keeps the handler's state" \
        || { bad "calls: a snapshot between two calls keeps the handler's state"; tail -4 "$P/build/cb.log"; }
    rc=0; (cd "$P" && IMAGE="$T/sys.bin" ./run.sh -o calls=1 -n 7 -t call > build/ca.txt 2> build/ca.log < /dev/null) || rc=$?
    grep -q '^call: system number=0 pc=0x80000018 declined icount=7' "$P/build/ca.log" \
        && ok "calls: a number the board does not know is declined" \
        || { bad "calls: a number the board does not know is declined (exit $rc)"; tail -4 "$P/build/ca.log"; }
    rc=0; (cd "$P" && IMAGE="$T/fw/fw.bin" timeout -k 5 30 ./run.sh -o noirq=1 -n 5000000 > build/nx.txt 2> build/nx.log < /dev/null) || rc=$?
    [[ "$rc" -eq 125 ]] && ok "unwired interrupt ends in deadlock (exit 125)" || bad "unwired interrupt: exit $rc, expected 125"
    rc=0; (cd "$P" && IMAGE="$T/fw/fw.bin" ./run.sh -o con=stride -n 5000000 --mmio-rule 0x18070000=fixed:0x600d \
        > build/rx.txt 2> build/rx.log < /dev/null) || rc=$?
    [[ "$rc" -eq 0 && "$(cat "$P/build/rx.txt")" == "${expect/flash ok/flash ok$'\n'rule ok}" ]] \
        && ok "--mmio-rule answers an unmodelled register" || bad "--mmio-rule answers an unmodelled register (exit $rc)"
    # snapshot split runs: same console, same final icount as the uninterrupted run
    (cd "$P" && IMAGE="$T/fw/fw.bin" ./run.sh -o con=stride -n 5000000 > build/sn-full.txt 2> build/sn-full.log < /dev/null) || true
    full_end="$(grep -o 'after [0-9]* instructions' "$P/build/sn-full.log")"
    for v in "con=stride 1500 - --jit" "con=stride 3150 --jit -" "con=soc 2600 - -" "con=soc 3150 --jit --jit"; do
        read -r con n a b <<< "$v"; [[ "$a" == - ]] && a=""; [[ "$b" == - ]] && b=""
        rm -f "$P/build/s.snap"; rc=0
        (cd "$P" && IMAGE="$T/fw/fw.bin" ./run.sh -o $con -n $n $a --save-snapshot build/s.snap \
            > build/s1.txt 2> build/s1.log < /dev/null) || true
        (cd "$P" && IMAGE="$T/fw/fw.bin" ./run.sh -o $con -n 5000000 $b --load-snapshot build/s.snap \
            > build/s2.txt 2> build/s2.log < /dev/null) || rc=$?
        [[ "$rc" -eq 0 && "$(cat "$P/build/s1.txt" "$P/build/s2.txt")" == "$expect" ]] \
            && grep -q "$full_end" "$P/build/s2.log" && ok "snapshot split ($v)" \
            || { bad "snapshot split ($v): exit $rc"; grep -h "error" "$P/build/s1.log" "$P/build/s2.log" | head -3; }
    done
    # ember-fuzz: snapshot at fuzz_entry, inputs through the board's "uart0" input
    nm_of() { mips-linux-gnu-nm "$T/fw/fw.elf" | awk -v s="$1" '$3==s {print "0x"$1}'; }
    mkdir -p "$T/in"; printf 'ok!' > "$T/in/1-ok"; printf 'BUG' > "$T/in/2-bug"
    rc=0; (cd "$P" && IMAGE="$T/fw/fw.bin" ./run.sh -n 5000000 --cov-blocks --fuzz-begin "$(nm_of fuzz_entry)" \
        --fuzz-crash-pc "$(nm_of fuzz_bug)" --fuzz-input uart0 --fuzz-iter-insns 100000 \
        --fuzz-replay "$T/in" > build/fz.txt 2> build/fz.log < /dev/null) || rc=$?
    [[ "$rc" -eq 21 ]] && grep -q "1-ok: ok" "$P/build/fz.txt" && grep -q "2-bug: crash-oracle" "$P/build/fz.txt" \
        && ok "ember-fuzz: replay through the board's uart0 input (exit 21)" || bad "ember-fuzz: replay (exit $rc, expected 21)"
    python3 "$HERE/../ember-fuzz/scripts/replay_summary.py" "$P/build/fz.txt" > "$P/build/fz-sum.txt" 2>&1 \
        && grep -q "^2 inputs: 1 crash-oracle, 1 ok" "$P/build/fz-sum.txt" \
        && grep -q "^crash-oracle *pc=$(nm_of fuzz_bug)  x1" "$P/build/fz-sum.txt" \
        && ok "ember-fuzz: replay_summary groups the verdicts" || { bad "ember-fuzz: replay_summary"; cat "$P/build/fz-sum.txt"; }
    # ember-fuzz-triage: the first pass on the crashing input, as a report
    rc=0; (cd "$P" && IMAGE="$T/fw/fw.bin" python3 "$HERE/../ember-fuzz-triage/scripts/triage.py" \
        --out build/triage "$T/in/2-bug" -- ./run.sh -n 5000000 --cov-blocks \
        --fuzz-begin "$(nm_of fuzz_entry)" --fuzz-crash-pc "$(nm_of fuzz_bug)" --fuzz-input uart0 \
        --fuzz-iter-insns 100000 > build/triage.txt 2>&1) || rc=$?
    [[ "$rc" -eq 0 ]] && grep -q "crash-oracle pc=$(nm_of fuzz_bug)" "$P/build/triage/report.md" \
        && grep -q "^- Repeatable: yes" "$P/build/triage/report.md" \
        && grep -q "^- On the JIT: the same verdict" "$P/build/triage/report.md" \
        && grep -q "^history: " "$P/build/triage/report.md" && grep -q "^backtrace: #0" "$P/build/triage/report.md" \
        && ok "ember-fuzz-triage: triage.py writes the first-pass report" \
        || { bad "ember-fuzz-triage: triage.py (exit $rc)"; cat "$P/build/triage.txt"; }
    # ember-fuzz-triage: a padded crashing input shrinks to the three bytes that matter
    printf 'BUGpadding-the-firmware-never-reads' > "$T/long-bug"
    rc=0; (cd "$P" && IMAGE="$T/fw/fw.bin" python3 "$HERE/../ember-fuzz-triage/scripts/minimize.py" \
        -o build/min.bin "$T/long-bug" -- ./run.sh -n 5000000 --cov-blocks \
        --fuzz-begin "$(nm_of fuzz_entry)" --fuzz-crash-pc "$(nm_of fuzz_bug)" --fuzz-input uart0 \
        --fuzz-iter-insns 100000 > build/minimize.txt 2>&1) || rc=$?
    [[ "$rc" -eq 0 && "$(cat "$P/build/min.bin" 2>/dev/null)" == "BUG" ]] \
        && grep -q "removing any one byte changes the result" "$P/build/minimize.txt" \
        && ok "ember-fuzz-triage: minimize.py shrinks the input to BUG" \
        || { bad "ember-fuzz-triage: minimize.py (exit $rc)"; cat "$P/build/minimize.txt"; }
    # ember-fuzz: a read guard on the soc_uart RX register, which only fuzz_entry reads:
    # the boot passes, every input is a crash-guard (exit 25), grouped by pc and guard
    rc=0; (cd "$P" && IMAGE="$T/fw/fw.bin" ./run.sh -n 5000000 --fuzz-begin "$(nm_of fuzz_entry)" \
        --fuzz-crash-pc "$(nm_of fuzz_bug)" --fuzz-input uart0 --fuzz-iter-insns 100000 \
        --guard p:0x18030000+4:r,name=rx --fuzz-replay "$T/in" > build/fg.txt 2> build/fg.log < /dev/null) || rc=$?
    python3 "$HERE/../ember-fuzz/scripts/replay_summary.py" "$P/build/fg.txt" > "$P/build/fg-sum.txt" 2>&1 || true
    [[ "$rc" -eq 25 ]] && grep -q "1-ok: crash-guard pc=0x[0-9a-f]* (read 4 at 0x18030000: +0 into guard rx " "$P/build/fg.txt" \
        && grep -q "^2 inputs: 2 crash-guard" "$P/build/fg-sum.txt" \
        && grep -q "^crash-guard *pc=0x[0-9a-f]* (read 4, guard rx)  x2" "$P/build/fg-sum.txt" \
        && ok "ember-fuzz: --guard gives crash-guard (exit 25), replay_summary groups it" \
        || { bad "ember-fuzz: crash-guard (exit $rc, expected 25)"; cat "$P/build/fg.txt" "$P/build/fg-sum.txt"; tail -3 "$P/build/fg.log"; }
    python3 "$P/scripts/log_summary.py" "$P/build/fx.log" > "$P/build/fx-sum.txt"
    grep -q "resets: {'system': 1}" "$P/build/fx-sum.txt" && grep -q "interrupt entries: 1" "$P/build/fx-sum.txt" \
        && ok "log_summary reports reset + interrupt" || bad "log_summary reports reset + interrupt"
    # slots-buses-media.md: a slot, an I2C and an SPI bus and a drive on the media base
    # (testbrd_parts_board.c, -o parts=1), driven by fixture/fw/parts.c
    mips-linux-gnu-gcc -march=mips32r2 -mabi=32 -EB -O2 -std=gnu11 -ffreestanding -fno-builtin \
        -fno-pic -mno-abicalls -fno-stack-protector -nostdlib -nostartfiles -G0 -static -no-pie \
        -Wl,-T,"$HERE/fixture/fw/link.ld" -Wl,--build-id=none -Wl,--no-warn-rwx-segments \
        "$HERE/fixture/fw/start.S" "$HERE/fixture/fw/parts.c" -o "$T/fw/parts.elf"
    mips-linux-gnu-objcopy -O binary "$T/fw/parts.elf" "$T/fw/parts.bin"
    # one run: its console in $T/pt.txt, its stderr in $T/pt.log, its status in $rc
    parts() { rc=0; (cd "$P" && TRACE= IMAGE="$T/fw/parts.bin" timeout -k 5 60 ./run.sh -o parts=1 -n 5000000 "$@" \
        > "$T/pt.txt" 2> "$T/pt.log" < /dev/null) || rc=$?; }
    pdigest() { sed -n 's/^uam-run: state digest //p' "$T/pt.log"; }
    head_="$(printf 'parts\ni2c 50 TB-1 51 none\nspi PRM! ok\ndisk 00000040 ok beyond refused\ncard ca4d0001 present\ncard irq\nwatching')"
    changed="$head_"$'\ncard 00000000 absent\nmodule MOD7\ndisk 00000028\ncard ca4d0002 present\nend'
    PLUG=(--plug slot0=@9000 --plug slot0=card2@14000 --plug slot1=module@11000 --medium disk0.a=blue@12000)
    for j in "" --jit; do
        parts $j
        [[ $rc -eq 0 && "$(cat "$T/pt.txt")" == "$head_"$'\nend' ]] \
            && ok "parts: the I2C and SPI memories, the drive and the card answer${j:+ ($j)}" \
            || { bad "parts: the devices${j:+ ($j)}: exit $rc"; cat "$T/pt.txt"; tail -3 "$T/pt.log"; }
        parts $j "${PLUG[@]}" --state-digest
        [[ $rc -eq 0 && "$(cat "$T/pt.txt")" == "$changed" ]] \
            && ok "parts: --plug and --medium: the card, the module and the medium change${j:+ ($j)}" \
            || { bad "parts: --plug and --medium${j:+ ($j)}: exit $rc"; cat "$T/pt.txt"; tail -3 "$T/pt.log"; }
    done
    whole="$(pdigest)"
    # cut inside the I2C transaction, with a write under way, with the slot empty, after the medium
    split=""
    for n in 300 2700 10500 13000; do
        rm -f "$T/pt.snap"; parts "${PLUG[@]}" -n $n --save-snapshot "$T/pt.snap"; cp "$T/pt.txt" "$T/pt1.txt"
        parts "${PLUG[@]}" --jit --load-snapshot "$T/pt.snap" --state-digest
        [[ $rc -eq 0 && "$(cat "$T/pt1.txt" "$T/pt.txt")" == "$changed" && -n "$whole" && "$(pdigest)" == "$whole" ]] \
            || split="$split $n"
    done
    [[ -z "$split" ]] && ok "parts: runs cut in a transaction, in a disk request and with the slot empty end as the whole" \
        || { bad "parts: cut at$split"; tail -3 "$T/pt.log"; }
    parts "${PLUG[@]}" -t slot,i2c,spi
    grep -q '^slot: slot0: card out at tick 900[0-9] ' "$T/pt.log" && grep -q '^slot: slot1: module in at tick 1100[0-9] ' "$T/pt.log" \
        && grep -q '^i2c: i2c0: start 0x50 write: ack t0 at tick ' "$T/pt.log" \
        && grep -q '^i2c: i2c0: start 0x51 write: nack nobody at tick ' "$T/pt.log" \
        && grep -q '^i2c: i2c0: start 0x51 write: ack t1 at tick ' "$T/pt.log" \
        && grep -q '^spi: spi0: select0 up: t0 at tick ' "$T/pt.log" \
        && ok "parts: --trace slot,i2c,spi names the changes and who answered" \
        || { bad "parts: --trace slot,i2c,spi"; grep '^slot\|^i2c\|^spi' "$T/pt.log" | head -5; }
    parts "${PLUG[@]}" --record "$T/pt.rec"; parts "${PLUG[@]}" --replay "$T/pt.rec"
    [[ $rc -eq 0 ]] && grep -q "every machine's state digest agrees" "$T/pt.log" \
        && ok "parts: a recording with --plug and --medium replays" || { bad "parts: replay with --plug: exit $rc"; tail -3 "$T/pt.log"; }
    parts --replay "$T/pt.rec"
    [[ $rc -eq 2 ]] && grep -q "machine main's altering instruments differ from the log's" "$T/pt.log" \
        && ok "parts: a replay without the recording's --plug is refused" || bad "parts: a replay without --plug: exit $rc"
    # the image file: unchanged by default; written through on request, and then no recording
    head -c 32768 /dev/zero > "$T/disk.img"
    parts -o disk="$T/disk.img"; rc1=$rc; cmp -s <(head -c 32768 /dev/zero) "$T/disk.img" && same=1 || same=0
    parts -o disk="$T/disk.img" -o disk-mode=rw --record "$T/ptw.rec"; rc2=$rc
    [[ $rc1 -eq 0 && $same -eq 1 && $rc2 -eq 2 ]] \
        && grep -q 'the store /disk (blockdev-file), taken by main/disk0, writes through to its host file' "$T/pt.log" \
        && ok "parts: a disk image is not written by default; --record refuses one written through" \
        || { bad "parts: the disk image: exit $rc1, same $same, --record exit $rc2"; tail -3 "$T/pt.log"; }
    # ember-fuzz's gate: changes after the begin come in every input, a write-through store refused
    W0="0x$(mips-linux-gnu-nm "$T/fw/parts.elf" | awk '$3=="parts_watch" {print $1}')"
    FZ=(--fuzz-begin "$W0" --fuzz-input uart0 --fuzz-iter-insns 200000 -t slot --fuzz-replay "$T/in")
    parts "${PLUG[@]}" "${FZ[@]}"
    [[ $rc -eq 0 && "$(grep -c '^replay: .*: ok' "$T/pt.txt")" -eq 2 \
        && "$(grep -c '^slot: slot0: card out at tick ' "$T/pt.log")" -eq 2 ]] \
        && ok "ember-fuzz: a --plug after the begin is made in each input" \
        || { bad "ember-fuzz: --plug after the begin: exit $rc"; cat "$T/pt.txt"; grep '^slot' "$T/pt.log" | head; tail -3 "$T/pt.log"; }
    parts -o disk="$T/disk.img" -o disk-mode=rw "${FZ[@]}"
    [[ $rc -eq 2 ]] && grep -q '^.*fit: main (machine) and the fuzz harness: ' "$T/pt.log" \
        && ok "ember-fuzz: a store written through is refused (exit 2)" || { bad "ember-fuzz: a store written through: exit $rc"; tail -3 "$T/pt.log"; }
else
    echo "skip  fixture firmware (no mips-linux-gnu-gcc)"
fi

# 4. the PC platform: the x86 template + references/examples/pc as a Q35-class chipset
Q="$T/pc"
cp "$SK"/references/examples/pc/*.[ch] "$Q/emulation/"
cp "$HERE"/fixture/pc/pcbrd_board.c "$Q/emulation/"
list_sources "$Q"
check "pc fixture: rebuild" "$Q/scripts/rebuild.sh"
if echo 'int x;' | cc -m32 -c -x c -o /dev/null - 2>/dev/null; then
    F="$T/pcfw"; mkdir -p "$F"
    "$HERE/fixture/pc/fw/build.sh" "$F" >/dev/null 2>&1 && ok "pc fixture firmware builds" || bad "pc fixture firmware builds"
    pc_run() {  # out-file flash extra-args...
        local out="$1" fl="$2"; shift 2
        (cd "$Q" && FLASH="$fl" timeout -k 5 120 ./run.sh --ram 64M -n 50000000 "$@" \
            > "build/$out.txt" 2> "build/$out.log" < /dev/null)
    }
    cfi_expect=$'pcfw boot bist=00000000\nchipset ok\nsmm ok\nreset ok\ndone'
    spi_expect=$'sio ok\npcfw boot bist=00000000\nchipset ok\nsmm ok\nspi ok\nsmbus ok\nsio ok\nreset ok\ndone'
    SPI_ARGS=(-o flash=spi -o superio=1 --image spd="$F/spd.bin")
    for v in "" "--jit"; do
        rc=0; pc_run cfi "$F/fw.bin" $v || rc=$?
        [[ "$rc" -eq 0 && "$(cat "$Q/build/cfi.txt")" == "$cfi_expect" ]] && ok "pc fixture from CFI flash ${v:-(interp)}" \
            || { bad "pc fixture from CFI flash $v: exit $rc"; cat "$Q/build/cfi.txt"; tail -3 "$Q/build/cfi.log"; }
        rc=0; pc_run spi "$F/spi.bin" "${SPI_ARGS[@]}" $v || rc=$?
        [[ "$rc" -eq 0 && "$(cat "$Q/build/spi.txt")" == "$spi_expect" ]] && ok "pc fixture from SPI flash, Super I/O, SMBus ${v:-(interp)}" \
            || { bad "pc fixture from SPI flash $v: exit $rc"; cat "$Q/build/spi.txt"; tail -3 "$Q/build/spi.log"; }
    done
    python3 "$Q/scripts/log_summary.py" "$Q/build/spi.log" > "$Q/build/spi-sum.txt"
    grep -q "resets: {'system': 1}" "$Q/build/spi-sum.txt" && grep -q "handler pcs: {'38000': 1}" "$Q/build/spi-sum.txt" \
        && ok "log_summary reports the 0xCF9 reset and the SMI" || bad "log_summary reports the 0xCF9 reset and the SMI"
    # snapshot splits across the chipset, SMM, SPI and post-reset phases
    pc_run full "$F/spi.bin" "${SPI_ARGS[@]}" || true
    full_end="$(grep -o 'after [0-9]* instructions' "$Q/build/full.log")"
    for v in "3000 - --jit" "9000 --jit -" "12000 --jit --jit" "13500 - -"; do
        read -r n a b <<< "$v"; [[ "$a" == - ]] && a=""; [[ "$b" == - ]] && b=""
        rm -f "$Q/build/s.snap"; rc=0
        (cd "$Q" && FLASH="$F/spi.bin" ./run.sh --ram 64M "${SPI_ARGS[@]}" -n $n $a --save-snapshot build/s.snap \
            > build/s1.txt 2> build/s1.log < /dev/null) || true
        (cd "$Q" && FLASH="$F/spi.bin" ./run.sh --ram 64M "${SPI_ARGS[@]}" -n 50000000 $b --load-snapshot build/s.snap \
            > build/s2.txt 2> build/s2.log < /dev/null) || rc=$?
        [[ "$rc" -eq 0 && "$(cat "$Q/build/s1.txt" "$Q/build/s2.txt")" == "$spi_expect" ]] \
            && grep -q "$full_end" "$Q/build/s2.log" && ok "pc snapshot split ($v)" \
            || { bad "pc snapshot split ($v): exit $rc"; grep -h "error" "$Q/build/s1.log" "$Q/build/s2.log" | head -3; }
    done
    # ember-fuzz on x86: inputs through the board's com1 input; an oracle crash and a #UD
    pc_nm() { nm "$F/fw.elf" | awk -v s="$1" '$3==s {print "0x"$1}'; }
    mkdir -p "$T/pcin"; printf 'ok!' > "$T/pcin/1-ok"; printf 'BUG' > "$T/pcin/2-bug"; printf 'UD!' > "$T/pcin/3-ud"
    rc=0; (cd "$Q" && FLASH="$F/fw.bin" TRACE= ./run.sh --ram 64M -n 50000000 --cov-blocks \
        --fuzz-begin "$(pc_nm fuzz_entry)" --fuzz-crash-pc "$(pc_nm fuzz_bug)" \
        --fuzz-crash-exc fetch,load,store,align,trap --fuzz-input com1 --fuzz-iter-insns 100000 \
        --fuzz-replay "$T/pcin" > build/fz.txt 2> build/fz.log < /dev/null) || rc=$?
    python3 "$HERE/../ember-fuzz/scripts/replay_summary.py" "$Q/build/fz.txt" > "$Q/build/fz-sum.txt" 2>&1 || true
    [[ "$rc" -eq 20 || "$rc" -eq 21 ]] && grep -q "^3 inputs: 1 crash-fault, 1 crash-oracle, 1 ok" "$Q/build/fz-sum.txt" \
        && grep -q "^crash-fault *pc=0x[0-9a-f]* (trap cause 0x6)  x1" "$Q/build/fz-sum.txt" \
        && ok "ember-fuzz on x86: com1 route, oracle crash and #UD" \
        || { bad "ember-fuzz on x86 (exit $rc)"; cat "$Q/build/fz-sum.txt"; }
    # gdb_trace_calls.py on 32-bit protected-mode code
    if command -v gdb-multiarch >/dev/null; then
        (cd "$Q" && FLASH="$F/fw.bin" timeout -k 5 60 ./run.sh --ram 64M --gdb 47391 -n 50000000 \
            > build/g.txt 2> build/g.log < /dev/null &)
        sleep 1
        timeout -k 5 60 gdb-multiarch -q -batch -ex 'target remote :47391' -ex "source $Q/scripts/gdb_trace_calls.py" \
            -ex 'trace-abi i386' -ex "trace $(pc_nm fw_main) fw_main" -ex "trace $(pc_nm fuzz_entry) fuzz_entry" \
            -ex continue > "$Q/build/gdb.txt" 2>&1 || true
        [[ "$(grep -c '^-> fw_main(0x0, ' "$Q/build/gdb.txt")" -eq 2 ]] && grep -q "<- fuzz_entry returned" "$Q/build/gdb.txt" \
            && ok "gdb_trace_calls.py traces x86 calls" || { bad "gdb_trace_calls.py traces x86 calls"; tail -5 "$Q/build/gdb.txt"; }
    else
        echo "skip  gdb_trace_calls.py on x86 (no gdb-multiarch)"
    fi
    # OVMF to the UEFI shell on the same board (CFI code + vars), JIT, about a minute
    OV="${OVMF_DIR:-/usr/share/OVMF}"
    if [[ -f "$OV/OVMF_CODE_4M.fd" && -f "$OV/OVMF_VARS_4M.fd" ]]; then
        cp "$OV/OVMF_VARS_4M.fd" "$Q/build/vars.fd"
        (cd "$Q" && CODE="$OV/OVMF_CODE_4M.fd" VARS=build/vars.fd TRACE= timeout -k 5 600 ./run.sh --jit \
            -n 12000000000 > build/ovmf.txt 2> build/ovmf.log < /dev/null) || true
        tr -d '\000-\010\016-\037' < "$Q/build/ovmf.txt" | grep -aq "UEFI Interactive Shell" \
            && tr -d '\000-\010\016-\037' < "$Q/build/ovmf.txt" | grep -aq "Shell>" \
            && ok "OVMF boots to the UEFI shell on the PC fixture board" \
            || { bad "OVMF boots to the UEFI shell"; tail -3 "$Q/build/ovmf.log"; }
    else
        echo "skip  OVMF boot (no $OV/OVMF_CODE_4M.fd + OVMF_VARS_4M.fd)"
    fi
else
    echo "skip  pc fixture firmware (cc has no -m32 support: install gcc-multilib)"
fi

# 4b. recon tools on PC images (ember-dev-recon): uefi_scan.py on the fixture SPI image and,
# when installed, OVMF; FindX86Io.java on the fixture firmware when Ghidra is installed, and
# ghidra-query.sh (the MCP fallback) on the project that import made, also while it is locked
RS="$HERE/../ember-dev-recon/scripts"
if [[ -f "$T/pcfw/spi.bin" ]]; then
    python3 "$RS/uefi_scan.py" "$T/pcfw/spi.bin" > "$T/scan-spi.txt" 2>&1 || true
    grep -q "BIOS region flash 0x80000-0xfffff -> physical 0xfff80000-0xffffffff" "$T/scan-spi.txt" \
        && grep -q "jmp near 0x0000 -> 0xffff0000" "$T/scan-spi.txt" \
        && ok "uefi_scan.py: flash descriptor, BIOS window and reset vector" \
        || { bad "uefi_scan.py on the fixture SPI image"; head -20 "$T/scan-spi.txt"; }
fi
OV="${OVMF_DIR:-/usr/share/OVMF}"
if [[ -f "$OV/OVMF_CODE_4M.fd" ]]; then
    python3 "$RS/uefi_scan.py" "$OV/OVMF_CODE_4M.fd" --extract "$T/ovmf-mods" > "$T/scan-ovmf.txt" 2>&1 || true
    grep -q "SEC .*SecMain .*XIP 0x[0-9a-f]* (rebased)" "$T/scan-ovmf.txt" && grep -q "PEI_CORE .*PeiCore" "$T/scan-ovmf.txt" \
        && grep -q "DXE_CORE .*DxeCore" "$T/scan-ovmf.txt" && grep -q "PlatformPei" "$T/ovmf-mods/modules.tsv" \
        && ok "uefi_scan.py: OVMF volumes (LZMA), modules, XIP SEC, extraction" \
        || { bad "uefi_scan.py on OVMF"; tail -20 "$T/scan-ovmf.txt"; }
    # recon.sh symlinks the modules.tsv paths into a selection dir: they must be absolute
    # even when --extract is relative
    (cd "$T" && python3 "$RS/uefi_scan.py" "$OV/OVMF_CODE_4M.fd" --extract ovmf-rel >/dev/null 2>&1) || true
    [[ -f "$T/ovmf-rel/modules.tsv" ]] && awk -F'\t' 'NR > 1 && $9 != "-" && $9 !~ /^\// { bad = 1 } END { exit bad }' "$T/ovmf-rel/modules.tsv" \
        && ok "uefi_scan.py: modules.tsv paths are absolute with a relative --extract" \
        || { bad "uefi_scan.py: relative paths in modules.tsv"; head -3 "$T/ovmf-rel/modules.tsv"; }
fi
GH=""
for c in "${GHIDRA_HOME:-}/support/analyzeHeadless" "$(command -v analyzeHeadless 2>/dev/null)" "$HOME"/ghidra*/support/analyzeHeadless; do
    [[ -n "$c" && -x "$c" ]] && { GH="$c"; break; }
done
if [[ -n "$GH" && -f "$T/pcfw/fw.elf" ]]; then
    mkdir -p "$T/gp"
    timeout -k 5 900 "$GH" "$T/gp" pcfw -import "$T/pcfw/fw.elf" -scriptPath "$RS/ghidra" \
        -postScript FindX86Io.java "$T/x86io.txt" > "$T/gh.log" 2>&1 || true
    grep -q "^0x002e " "$T/x86io.txt" && grep -q "^00:1f.5 reg 0x0dc" "$T/x86io.txt" && grep -q "^0x0cf9 " "$T/x86io.txt" \
        && ok "FindX86Io.java: ports, PCI configuration addresses" \
        || { bad "FindX86Io.java on the fixture firmware"; tail -5 "$T/gh.log"; }
    # the MCP fallback: headless queries on that project, read-only
    GQ=(env GHIDRA_HOME="$(dirname "$(dirname "$GH")")" GHIDRA_PROJECTS="$T/gp" "$RS/ghidra-query.sh" --project pcfw)
    "${GQ[@]}" info > "$T/gq-info.txt" 2>&1 && grep -q "^=== program fw.elf (x86:LE:32" "$T/gq-info.txt" \
        && ok "ghidra-query.sh: info" || { bad "ghidra-query.sh: info"; tail -5 "$T/gq-info.txt"; }
    "${GQ[@]}" decompile fail > "$T/gq-dec.txt" 2>&1 && grep -q "^--- fail: fail @" "$T/gq-dec.txt" \
        && grep -q "^void fail(" "$T/gq-dec.txt" \
        && ok "ghidra-query.sh: decompile by name" || { bad "ghidra-query.sh: decompile"; tail -5 "$T/gq-dec.txt"; }
    "${GQ[@]}" xrefs fail > "$T/gq-xr.txt" 2>&1 && grep -q "CALL" "$T/gq-xr.txt" \
        && ok "ghidra-query.sh: xrefs (callers)" || { bad "ghidra-query.sh: xrefs"; tail -5 "$T/gq-xr.txt"; }
    a="$(awk '$NF == "puts_" {print $1}' <("${GQ[@]}" functions puts_ 2>/dev/null))" || true
    [[ -n "$a" ]] && "${GQ[@]}" disasm "0x$a" 2>/dev/null | has "^--- 0x$a: puts_ @" \
        && ok "ghidra-query.sh: functions + disasm by address" || bad "ghidra-query.sh: functions + disasm"
    "${GQ[@]}" decompile no_such_function >/dev/null 2>&1 && bad "ghidra-query.sh: unknown name fails" \
        || ok "ghidra-query.sh: unknown name fails"
    # a project the GUI holds (a channel lock on <name>.lock~) is queried on a copy
    touch "$T/gp/pcfw.lock"
    python3 -c 'import fcntl, subprocess, sys
f = open(sys.argv[1], "w"); fcntl.lockf(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
sys.exit(subprocess.run(sys.argv[2:]).returncode)' "$T/gp/pcfw.lock~" "${GQ[@]}" info > "$T/gq-lock.txt" 2>&1 \
        && grep -q "querying a temporary copy" "$T/gq-lock.txt" && grep -q "^=== program fw.elf" "$T/gq-lock.txt" \
        && ok "ghidra-query.sh: locked project queried on a copy" || { bad "ghidra-query.sh: locked project"; tail -5 "$T/gq-lock.txt"; }
else
    echo "skip  FindX86Io.java (no Ghidra analyzeHeadless, or no fixture firmware)"
fi

# 4c. strings_scan.py (ember-dev-recon): a made-up big-endian image at 0x80001000 holding one
# string of each kind and a {name, handler} table; kinds, addresses, --near and --ptrs
python3 - "$T/strs.bin" <<'EOF'
import struct, sys
base, blob, at = 0x80001000, bytearray(b"\x00" * 0x100), {}
for s in ["VxWorks 5.5.1", "AR9331: AP121 Board", "Assertion failed: mac, file target/config/ar9331/ag7240End.c, line 631",
          "sysUartInit: baud %d", "PLL lock timeout", "bad image checksum 0x%x", "help", "bootdelay=3", "RedBoot> "]:
    at[s] = base + len(blob); blob += s.encode() + b"\x00"
blob += b"\x00" * (-len(blob) % 4)
blob += struct.pack(">II", at["help"], base + 0x40)
open(sys.argv[1], "wb").write(blob)
EOF
SSC=(python3 "$RS/strings_scan.py" "$T/strs.bin" --base 0x80001000)
"${SSC[@]}" > "$T/strs.txt" 2>&1 || true
k_has() { awk -v k="== $1:" -v w="$2" 'index($0, "== ") == 1 { on = index($0, k) == 1 } on && index($0, w) { f = 1 } END { exit !f }' "$T/strs.txt"; }
k_has identity '0x80001100   "VxWorks 5.5.1"' && k_has chip "AR9331" && k_has source "ag7240End.c" \
    && k_has func "sysUartInit: baud" && k_has wait "PLL lock timeout" && k_has error "bad image checksum" \
    && k_has shell '"help"' && k_has config "bootdelay=3" && k_has device "uart / console" \
    && ok "strings_scan.py: every kind of lead, with addresses" || { bad "strings_scan.py kinds"; cat "$T/strs.txt"; }
"${SSC[@]}" --ptrs --grep '^help$' 2>&1 | has "next word 0x80001040 is inside the image" \
    && ok "strings_scan.py: --ptrs finds the {name, handler} table" || bad "strings_scan.py --ptrs"
"${SSC[@]}" --near 0x80001100 --window 0x20 > "$T/strs-near.txt" 2>&1 || true
grep -q "AR9331: AP121 Board" "$T/strs-near.txt" && ! grep -q "bootdelay" "$T/strs-near.txt" \
    && ok "strings_scan.py: --near by address" || bad "strings_scan.py --near"

# 5. layering and guardrails
printf '#include "uam/state.h"\n#include "uam/blockdev.h"\n#include "uam/machine.h"\n#include "uam/dma_map.h"\n#include "uam/input.h"\nint ok_dev_x;\n' > "$P/emulation/ok_dev.c"
check "device may include uam/state.h, uam/blockdev.h, uam/machine.h, uam/dma_map.h and uam/input.h" "$P/scripts/check-layering.sh"
rm -f "$P/emulation/ok_dev.c"
printf '#include "uam/hart.h"\nint bad_dev_x;\n' > "$P/emulation/bad_dev.c"
cp "$P/emulation/meson.build" "$T/sources.keep"; list_sources "$P"
if "$P/scripts/rebuild.sh" >/dev/null 2>&1; then bad "layering violation rejected"; else ok "layering violation rejected"; fi
rm -f "$P/emulation/bad_dev.c"; cp "$T/sources.keep" "$P/emulation/meson.build"
# Every ember change is a git format-patch file applied to the clone at the pin as a commit.
export GIT_AUTHOR_NAME="${GIT_AUTHOR_NAME:-skills-test}" GIT_AUTHOR_EMAIL="${GIT_AUTHOR_EMAIL:-skills-test@localhost}"
export GIT_COMMITTER_NAME="${GIT_COMMITTER_NAME:-skills-test}" GIT_COMMITTER_EMAIL="${GIT_COMMITTER_EMAIL:-skills-test@localhost}"
PIN="$(pin_of "$P")"
echo "/* stray */" >> "$P/subprojects/ember/src/core/common.c"
if "$P/scripts/rebuild.sh" >/dev/null 2>&1; then bad "uncaptured ember edit rejected"; else ok "uncaptured ember edit rejected"; fi
if "$P/scripts/regen-patches.sh" >/dev/null 2>&1; then bad "regen-patches wants a commit message"; else ok "regen-patches wants a commit message"; fi
check "regen-patches -m commits and exports it" "$P/scripts/regen-patches.sh" -m "core: a test change"
PF="$(ls "$P"/patches/*.patch 2>/dev/null | head -1)"
[[ "$(ls "$P"/patches/*.patch 2>/dev/null | wc -l)" -eq 1 ]] && grep -q '^Subject: \[PATCH\] core: a test change$' "$PF" \
    && ok "one format-patch file with the message" || bad "one format-patch file with the message"
check "rebuild accepts the exported patch" "$P/scripts/rebuild.sh"
check "full build re-applies the patch" "$P/scripts/build-ember.sh"
[[ "$(git -C "$P/subprojects/ember" log --format=%s "$PIN..HEAD")" == "core: a test change" && -z "$(git -C "$P/subprojects/ember" status --porcelain -uno)" ]] \
    && grep -q "stray" "$P/subprojects/ember/src/core/common.c" \
    && ok "patch applied as a commit on the pin" || bad "patch applied as a commit on the pin"
git clone -q "$UP" "$T/upx"; git -C "$T/upx" checkout -q -B main "$PIN"
git -C "$T/upx" am -q "$PF" && [[ "$(git -C "$T/upx" log -1 --format=%s)" == "core: a test change" ]] \
    && ok "the patch lands upstream with git am" || bad "the patch lands upstream with git am"
# Re-pin to a newer upstream: the patch is rebased; once upstream has taken it, it drops out.
git -C "$T/upx" reset -q --hard "$PIN"; echo "repin test" > "$T/upx/REPIN-TEST"
git -C "$T/upx" add REPIN-TEST; git -C "$T/upx" commit -q -m "upstream moves on"
git -C "$P/subprojects/ember" remote set-url origin "$T/upx"
check "repin.sh moves to the latest commit" "$P/scripts/repin.sh" --no-build
[[ "$(pin_of "$P")" == "$(git -C "$T/upx" rev-parse HEAD)" && "$(ls "$P"/patches/*.patch | wc -l)" -eq 1 ]] \
    && ok "pin moved, patch carried" || bad "pin moved, patch carried"
git -C "$T/upx" am -q "$PF"
check "repin.sh onto an upstream that took the patch" "$P/scripts/repin.sh" --no-build
[[ "$(pin_of "$P")" == "$(git -C "$T/upx" rev-parse HEAD)" ]] && ! ls "$P"/patches/*.patch >/dev/null 2>&1 \
    && ok "a patch taken upstream drops out" || bad "a patch taken upstream drops out"
git -C "$P/subprojects/ember" remote set-url origin "$UP"
git clone -q "$UP" "$T/wc"; echo "# user work" >> "$T/wc/meson.build"
"$SK/scripts/new-emulation.sh" wc-test --dir "$T/wcp" --ember-src "$T/wc" >/dev/null
if "$T/wcp/scripts/build-ember.sh" >/dev/null 2>&1; then bad "dirty working copy protected"; else ok "dirty working copy protected"; fi
grep -q "user work" "$T/wc/meson.build" && ok "working copy untouched" || bad "working copy untouched"

# 6. a board of several machines (references/several-machines.md, ember-fuzz's harness.md,
# ember-fuzz-triage's "crash-peer"), on ember's test board pair-test
WR="${EMBER_BUILD:-$UP/build}/tests/uam-test-run"; WF="$FW/firmware"
MON="${EMBER_BUILD:-$UP/build}/uam-mon"
if [[ -x "$WR" && -f "$WF/pairtest-a.elf" && -f "$WF/fuzzpair-a.elf" && -f "$WF/linktest.elf" ]]; then
    W=("$WR" -b pair-test --image "a=$WF/pairtest-a.elf" --image "b=$WF/pairtest-b.elf")
    rc=0; timeout 60 "${W[@]}" --console a/null --console b/null -t exc,machine=a < /dev/null \
        > /dev/null 2> "$T/w.log" || rc=$?
    [[ $rc -eq 0 ]] && grep '^uam-run: ' "$T/w.log" | tail -1 | has '^uam-run: a: stop requested (status 0)' \
        && grep '^uam-run: ' "$T/w.log" | tail -2 | sed -n 1p | has '^uam-run: b: waiting at ' \
        && ok "world: the first machine to stop ends the run, its line last" \
        || bad "world: the first machine to stop ends the run, its line last"
    rc=0; timeout 30 "${W[@]}" -t exc < /dev/null > /dev/null 2> "$T/wn.log" || rc=$?
    [[ $rc -eq 2 ]] && grep -q 'several machines: name one .*its machines: a, b' "$T/wn.log" \
        && ok "world: an option without its machine refused, machines listed" \
        || bad "world: an option without its machine refused, machines listed"
    sed -n -e 's/^a: //p' -e 's/^uam-run: a: /uam-run: /p' "$T/w.log" > "$T/wa.log"
    python3 "$SK/scripts/log_summary.py" "$T/wa.log" 2>&1 | has 'stop requested (status 0)' \
        && python3 "$SK/scripts/log_summary.py" "$T/wa.log" 2>&1 | has 'interrupt entries: 8' \
        && ok "world: log_summary.py on one machine's lines" || bad "world: log_summary.py on one machine's lines"
    rc=0; timeout 60 "${W[@]}" --console a/null --console b/null --max-time 100us --save-snapshot "$T/w.snap" \
        < /dev/null > /dev/null 2>&1 || rc=$?
    rc2=0; timeout 60 "${W[@]}" --console a/null --console b/null --load-snapshot "$T/w.snap" < /dev/null \
        > /dev/null 2> "$T/wl.log" || rc2=$?
    [[ $rc -eq 124 && $rc2 -eq 0 ]] && grep -q 'resumed the world from' "$T/wl.log" \
        && ok "world: snapshot at --max-time (124), loaded, runs to the end" \
        || bad "world: snapshot at --max-time (124), loaded, runs to the end"
    # --threads: several-machines.md's worked command (two thread groups that talk)
    TH=("$WR" -b pair-test -o join=none --image "a=$WF/linktest.elf" --image "b=$WF/linktest.elf"
        -o a/net0.bus=wire -o a/net0.latency=50us -o b/net0.bus=wire -o b/net0.latency=50us
        -o a/net0.mac=02:00:00:64:00:01 -o b/net0.mac=02:00:00:64:00:02 --console a/null
        --console b/null --max-time 3ms --state-digest -s)
    rc=0; timeout 60 "${TH[@]}" < /dev/null > /dev/null 2> "$T/wt0.log" || rc=$?
    rc2=0; timeout 60 "${TH[@]}" --threads < /dev/null > /dev/null 2> "$T/wt1.log" || rc2=$?
    [[ $rc -eq 124 && $rc2 -eq 124 ]] && grep -q 'state digest' "$T/wt0.log" \
        && [[ "$(grep 'state digest' "$T/wt0.log")" == "$(grep 'state digest' "$T/wt1.log")" ]] \
        && grep -q '^stats: threads: workers=2 thread groups=2 late events=0$' "$T/wt1.log" \
        && ok "world: --threads gives the digests of the run without it, late events 0" \
        || bad "world: --threads gives the digests of the run without it, late events 0"
    rc=0; timeout 30 "${W[@]}" --gdb a/1234 --threads < /dev/null > /dev/null 2> "$T/wtg.log" || rc=$?
    [[ $rc -eq 2 ]] && grep -q '^uam-run: --threads: not with --gdb' "$T/wtg.log" \
        && ok "world: --threads with --gdb refused, the switch named" \
        || bad "world: --threads with --gdb refused, the switch named"
    S="$T/wm.sock"
    timeout -k 5 60 "${W[@]}" --console a/null --console b/null --monitor "unix:$S" --monitor-wait \
        --monitor-hold < /dev/null > /dev/null 2>&1 &
    MP=$!; for _ in $(seq 100); do [[ -S "$S" ]] && break; sleep 0.1; done
    if ! "$MON" "unix:$S" -c "regs" > /dev/null 2>&1 \
        && "$MON" "unix:$S" -c "break add 0x80000284 hart=b/hart0; cont; wait; status" 2>&1 | has '^reason: b: break 1' \
        && "$MON" "unix:$S" -c "hart b/hart0; regs; step 10 hart=a/hart0; run-for 1000000; snap save s1 $T/wm.snap; snap list" > /dev/null 2>&1 \
        && [[ -s "$T/wm.snap" ]]; then ok "world: the monitor's world commands"; else bad "world: the monitor's world commands"; fi
    "$MON" "unix:$S" -c "quit 0" > /dev/null 2>&1 || true; wait "$MP" 2>/dev/null || true
    # fuzzing one machine: the peer's stop is crash-peer
    FZ=("$WR" -b pair-test --image "a=$WF/fuzzpair-a.elf" --image "b=$WF/fuzzpair-b.elf"
        --fuzz-begin fuzz_iteration,hart=a/hart0 --fuzz-crash-pc fuzz_panic --fuzz-input uart0)
    mkdir -p "$T/win"; printf 'P!' > "$T/win/peer"; printf 'Q\011' > "$T/win/fault"; printf 'hello' > "$T/win/ok"
    rc=0; timeout 120 "${FZ[@]}" --fuzz-replay "$T/win/peer" < /dev/null > "$T/wp.txt" 2> /dev/null || rc=$?
    [[ $rc -eq 27 ]] && grep -q 'crash-peer machine=b (stop requested, status=81)' "$T/wp.txt" \
        && ok "world fuzz: a peer's stop is crash-peer (exit 27)" || bad "world fuzz: a peer's stop is crash-peer (exit 27)"
    timeout 120 "${FZ[@]}" --fuzz-replay "$T/win/" < /dev/null > "$T/wr.txt" 2> /dev/null || true
    out="$(python3 "$HERE/../ember-fuzz/scripts/replay_summary.py" "$T/wr.txt" 2>&1)"
    grep -q '^3 inputs: 1 crash-fault, 1 crash-peer, 1 ok' <<< "$out" \
        && grep -q '^crash-peer   machine=b (stop requested, status=81) pc=0x[0-9a-f]*  x1$' <<< "$out" \
        && ok "world fuzz: replay_summary.py groups crash-peer by machine" \
        || { bad "world fuzz: replay_summary.py groups crash-peer by machine"; echo "$out" | tail -6; }
    rc=0; (cd "$T" && timeout 400 python3 "$HERE/../ember-fuzz-triage/scripts/triage.py" --no-jit --timeout 120 \
        win/peer -- "${FZ[@]}" > /dev/null 2>&1) || rc=$?
    [[ $rc -eq 0 ]] && grep -q '^\*\*crash-peer\*\*' "$T/triage-peer/report.md" \
        && grep -q 'machine b.s, the peer that stopped' "$T/triage-peer/report.md" \
        && grep -q -- '--history 32,machine=a .*-t exc,machine=a' "$T/triage-peer/report.md" \
        && grep -q '^backtrace: #0' "$T/triage-peer/report.md" \
        && ok "world fuzz: triage.py names the machine under test" || bad "world fuzz: triage.py names the machine under test"
    printf 'P!yyyyyyyy' > "$T/wpeer-long"
    timeout 400 python3 "$HERE/../ember-fuzz-triage/scripts/minimize.py" "$T/wpeer-long" -- "${FZ[@]}" \
        > /dev/null 2>&1 && [[ "$(cat "$T/wpeer-long.min" 2>/dev/null)" == "P!" ]] \
        && ok "world fuzz: minimize.py keeps a crash-peer's machine and reason" \
        || bad "world fuzz: minimize.py keeps a crash-peer's machine and reason"
    timeout 120 "${FZ[@]}" --fuzz-snapshot "$T/begin.snap" --fuzz-replay "$T/win/peer" < /dev/null > /dev/null 2>&1 || true
    rc=0; timeout 60 "$WR" -b pair-test --image "a=$WF/fuzzpair-a.elf" --image "b=$WF/fuzzpair-b.elf" \
        --load-snapshot "$T/begin.snap" --console "a/file:/dev/null,in=$T/win/peer" --max-time 10ms \
        -t exc,machine=b --history 16,machine=b < /dev/null > /dev/null 2> "$T/wpeer.log" || rc=$?
    [[ $rc -eq 81 ]] && grep '^uam-run: ' "$T/wpeer.log" | tail -1 | has '^uam-run: b: stop requested (status 81)' \
        && ok "world fuzz: the peer's stop as a plain run from the begin snapshot" \
        || bad "world fuzz: the peer's stop as a plain run from the begin snapshot"
else
    echo "skip  boards of several machines ($WR or its firmware missing: meson compile -C ${EMBER_BUILD:-$UP/build})"
fi
# 7. recording, replaying and the media streams (ember-dev-build's references/record-replay.md,
# ember-fuzz's harness.md "Reaching the handler", ember-fuzz-triage's "A crash from a recorded
# session"), on ember's reference and test boards
RR="${EMBER_BUILD:-$UP/build}/uam-run"
if [[ -x "$RR" && -x "$WR" && -f "$WF/echotest.elf" && -f "$WF/kbdtest.elf" && -f "$WF/fuzztarget.elf" ]]; then
    E=("$RR" -b rv32-ref); EC="$WF/echotest.elf"; FT="$WF/fuzztarget.elf"
    rc=0; printf 'abq' | timeout 60 "${E[@]}" --record "$T/s.log" "$EC" > /dev/null 2> "$T/rec.log" || rc=$?
    [[ $rc -eq 0 ]] && grep -q "^uam-run: recorded [1-9][0-9]* entries to $T/s.log, closed at time" "$T/rec.log" \
        && ok "record: live console input logged" || { bad "record: live console input logged"; tail -3 "$T/rec.log"; }
    rc=0; timeout 60 "${E[@]}" --replay "$T/s.log" -t exc --history 4 --console null "$EC" < /dev/null \
        > /dev/null 2> "$T/rep.log" || rc=$?
    [[ $rc -eq 0 ]] && grep -q "replay of $T/s.log: .* every machine's state digest agrees" "$T/rep.log" \
        && grep -q '^history: hart0: the last 4 events' "$T/rep.log" \
        && ok "replay: agrees, with a trace and --history the recording lacked" \
        || { bad "replay: agrees, with a trace and --history the recording lacked"; tail -3 "$T/rep.log"; }
    rc=0; timeout 60 "${E[@]}" --replay "$T/s.log" --backtrace "$EC" < /dev/null > /dev/null 2> "$T/rep.log" || rc=$?
    [[ $rc -eq 2 ]] && grep -q "the world's state differs from the log's start" "$T/rep.log" \
        && ok "replay: --backtrace the recording lacked is refused" || bad "replay: --backtrace the recording lacked is refused"
    rc=0; timeout 60 "${E[@]}" --replay "$T/s.log" --break putdec "$EC" < /dev/null > /dev/null 2> "$T/rep.log" || rc=$?
    [[ $rc -eq 127 ]] && grep -q "replay of $T/s.log: .*stopped short of the log's end (.*): no digests compared" "$T/rep.log" \
        && ok "replay: a --break stops it short, exit 127 kept" || bad "replay: a --break stops it short, exit 127 kept"
    rc=0; timeout 60 "${E[@]}" --replay "$T/s.log" --max-ticks 250 --save-snapshot "$T/cut.snap" "$EC" < /dev/null \
        > /dev/null 2> "$T/cut.log" || rc=$?
    rc2=0; timeout 60 "${E[@]}" --load-snapshot "$T/cut.snap" --replay "$T/s.log" < /dev/null > /dev/null 2> "$T/rep.log" || rc2=$?
    [[ $rc -eq 124 && $rc2 -eq 0 ]] && grep -q "stopped short of the log's end" "$T/cut.log" \
        && grep -q "every machine's state digest agrees" "$T/rep.log" \
        && ok "replay: cut at a time bound into a snapshot, replayed on from it" \
        || { bad "replay: cut at a time bound into a snapshot, replayed on from it"; tail -n 2 "$T/cut.log" "$T/rep.log"; }
    rc=0; timeout 60 "${E[@]}" --replay "$T/s.log" --fuzz-begin fuzz_iteration --fuzz-input uart0 \
        --fuzz-replay "$T/s.log" "$FT" < /dev/null > /dev/null 2> "$T/rep.log" || rc=$?
    [[ $rc -eq 2 ]] && grep -q "a fuzz input changes the run, which then leaves the log's" "$T/rep.log" \
        && ok "replay: refused with fuzzing" || { bad "replay: refused with fuzzing"; tail -2 "$T/rep.log"; }
    # a crash in a recorded session, replayed; a session replayed to a snapshot and fuzzed from it
    F=("$RR" -b rv32-ref --unknown-mmio fault)
    printf 'FUZ!' | timeout 60 "${F[@]}" --record "$T/crash.log" --max-time 20ms "$FT" > /dev/null 2>&1 || true
    rc=0; timeout 60 "${F[@]}" --replay "$T/crash.log" -t exc "$FT" < /dev/null > /dev/null 2> "$T/rep.log" || rc=$?
    [[ $rc -eq 124 ]] && grep -q '^exc: kind=3 (store-fault) pc=0x800003a6 .*tval=0x40000000' "$T/rep.log" \
        && grep -q "every machine's state digest agrees" "$T/rep.log" \
        && ok "triage: the recorded crash replays" || { bad "triage: the recorded crash replays"; tail -3 "$T/rep.log"; }
    printf 'hi' | timeout 60 "${F[@]}" --record "$T/hi.log" --max-time 1ms "$FT" > /dev/null 2>&1 || true
    timeout 60 "${F[@]}" --replay "$T/hi.log" --max-time 1ms --save-snapshot "$T/fz.snap" "$FT" < /dev/null \
        > /dev/null 2> "$T/cut.log" || true
    printf 'FUZ!' > "$T/in1"
    rc=0; timeout 60 "${F[@]}" --load-snapshot "$T/fz.snap" --fuzz-begin fuzz_iteration --fuzz-crash-pc fuzz_panic \
        --fuzz-input uart0 --fuzz-replay "$T/in1" "$FT" < /dev/null > "$T/fz.log" 2>&1 || rc=$?
    [[ $rc -eq 20 ]] && grep -q "replay: .*in1: crash-fault pc=0x800003a6" "$T/fz.log" \
        && ok "fuzz: from a snapshot cut out of a replayed session" \
        || { bad "fuzz: from a snapshot cut out of a replayed session"; tail -n 3 "$T/cut.log" "$T/fz.log"; }
    # a session with another emulation on a hub, recorded at the node, replayed with no hub
    HUB="${EMBER_BUILD:-$UP/build}/uam-link-hub"
    if [[ -x "$HUB" && -f "$WF/linktest.elf" ]]; then
        node() { echo "--link net0=$1,bus=wire,latency=50us --nic net0=link:net0 -o net0.mac=02:00:00:14:00:$2 --link-name $3"; }
        "$HUB" "unix:$T/hub" --sync exact --nodes 2 > "$T/hub.log" 2>&1 & hubpid=$!
        for i in $(seq 100); do [[ -S "$T/hub" ]] && break; sleep 0.1; done
        timeout 60 "$WR" -b rv32-test $(node "unix:$T/hub" 02 p) "$WF/linktest.elf" < /dev/null > /dev/null 2>&1 & peer=$!
        rc=0; timeout 60 "$WR" -b rv32-test $(node "unix:$T/hub" 01 q) --record "$T/lk.log" --state-digest \
            "$WF/linktest.elf" < /dev/null > "$T/lk.out" 2> "$T/lk.err" || rc=$?
        kill "$hubpid" "$peer" 2> /dev/null || true; wait "$hubpid" "$peer" 2> /dev/null || true
        rc2=0; timeout 60 "$WR" -b rv32-test $(node none 01 q) --replay "$T/lk.log" --state-digest \
            "$WF/linktest.elf" < /dev/null > "$T/lk2.out" 2> "$T/lk2.err" || rc2=$?
        [[ $rc -eq 0 && $rc2 -eq 0 ]] && grep -q "recorded [1-9][0-9]* entries" "$T/lk.err" \
            && grep -q "every machine's state digest agrees" "$T/lk2.err" && cmp -s "$T/lk.out" "$T/lk2.out" \
            && ok "triage: a run recorded on a hub replays with --link net0=none" \
            || { bad "triage: a hub's recording, --link net0=none: exit $rc, $rc2"; tail -n 3 "$T/lk.err" "$T/lk2.err"; }
    else
        echo "skip  a hub's recording ($HUB or linktest.elf missing)"
    fi
    # scripted keys to the test board's 8042, and the tone device's sound
    printf 'expect kbd: ready\nwait 1ms\npress a\ntype Hi\npress enter\nexpect prompt>\\x20\nclick 0\nmove 10 -3\npress escape\n' \
        > "$T/keys.txt"
    rc=0; timeout 60 "$WR" -b rv32-test -o kbd=1 --console stdout --input "$T/keys.txt" "$WF/kbdtest.elf" < /dev/null \
        > "$T/kbd.out" 2> "$T/kbd.log" || rc=$?
    [[ "$(grep -o '\b[ak]:[0-9a-f][0-9a-f]' "$T/kbd.out" | wc -l)" -eq 24 ]] && grep -q '^kbd: 24 bytes' "$T/kbd.out" \
        && [[ "$(grep -o '\bk:[0-9a-f][0-9a-f]' "$T/kbd.out" | cut -c3- | tr '\n' ' ')" == "1e 9e 2a 23 a3 aa 17 97 1c 9c 01 " ]] \
        && ok "--input: keys and the mouse through the 8042 (record-replay.md's script)" \
        || { bad "--input: keys and the mouse through the 8042"; cat "$T/kbd.out"; tail -2 "$T/kbd.log"; }
    # waits for the guest (record-replay.md's second script), and a script the board cannot serve
    printf 'frame 3\npress a\non write=p:0x10000000,if value==10,count=2\npress b\nwait 2 frames\npress c\npoll 500 [main]:4!=0\npress escape\n' \
        > "$T/waits.txt"
    for j in "" "--jit"; do
        rc=0; timeout 60 "$WR" -b rv32-test -o kbd=1 -o frame=4000 $j --console stdout --input "$T/waits.txt" --state-digest \
            "$WF/kbdtest.elf" < /dev/null > "$T/kbd.out" 2> "$T/kbd$j.log" || rc=$?
        [[ $rc -eq 0 && "$(grep -o '\bk:[0-9a-f][0-9a-f]' "$T/kbd.out" | cut -c3- | tr '\n' ' ')" == "1e 9e 30 b0 2e ae 01 " ]] \
            && ok "--input: waits for frames, a place and a condition ${j}" \
            || { bad "--input: waits for frames, a place and a condition ${j} (exit $rc)"; cat "$T/kbd.out"; tail -2 "$T/kbd$j.log"; }
    done
    [[ -s "$T/kbd.log" ]] && [[ "$(grep 'state digest' "$T/kbd.log")" == "$(grep 'state digest' "$T/kbd--jit.log")" ]] \
        && ok "--input: the waits pass at the same ticks with --jit" || bad "--input: the waits pass at the same ticks with --jit"
    rc=0; timeout 60 "$WR" -b rv32-test -o kbd=1 --input "$T/waits.txt" "$WF/kbdtest.elf" < /dev/null > /dev/null 2> "$T/kbd.log" || rc=$?
    [[ $rc -eq 2 ]] && grep -q 'waits.txt:1: frame: machine main declares no frames' "$T/kbd.log" \
        && ok "--input: frame refused on a board that declares none" || { bad "--input: frame refused on a board that declares none"; tail -2 "$T/kbd.log"; }
    # keys from the monitor, recorded and replayed (record-replay.md, "Playing by hand")
    MON="${EMBER_BUILD:-$UP/build}/uam-mon"
    TR=("$WR" -b rv32-test -o kbd=1 -o frame=4000 --console null --state-digest --input tool)
    timeout 60 "${TR[@]}" --monitor "unix:$T/mon.sock" --monitor-wait --record "$T/play.log" "$WF/kbdtest.elf" \
        < /dev/null > /dev/null 2> "$T/play1.log" & runpid=$!
    for i in $(seq 100); do [[ -S "$T/mon.sock" ]] && break; sleep 0.1; done
    timeout 30 "$MON" "$T/mon.sock" -c 'until frame 3; event "press a" "move 10 -3"; until wait 2 frames' > "$T/mon.out" 2>&1 || true
    timeout 30 "$MON" "$T/mon.sock" -c 'event "press escape"; cont' >> "$T/mon.out" 2>&1 || true
    rc=0; wait "$runpid" || rc=$?
    rc2=0; timeout 60 "${TR[@]}" --replay "$T/play.log" "$WF/kbdtest.elf" < /dev/null > /dev/null 2> "$T/play2.log" || rc2=$?
    [[ $rc -eq 0 && $rc2 -eq 0 ]] && grep -q '^reason: until' "$T/mon.out" && grep -q '^icount: 12000' "$T/mon.out" \
        && grep -q '^tick: 12001' "$T/mon.out" && grep -q "recorded 2 entries" "$T/play1.log" \
        && grep -q "every machine's state digest agrees" "$T/play2.log" \
        && [[ "$(grep '^uam-run: state digest' "$T/play1.log")" == "$(grep '^uam-run: state digest' "$T/play2.log")" ]] \
        && ok "--input tool: a session of event and until, recorded and replayed" \
        || { bad "--input tool: a session of event and until, recorded and replayed ($rc, $rc2)"; cat "$T/mon.out"; tail -n 3 "$T/play1.log" "$T/play2.log"; }
    # events as the fuzz input (harness.md, "Routes")
    if [[ -f "$WF/eventtest.elf" ]]; then
        mkdir -p "$T/ev"
        python3 -c 'import struct, sys
for d, kind, code, value in [(0, 0, 21, 1), (0, 0, 1, 1), (0, 0, 13, 1)]:
    sys.stdout.buffer.write(struct.pack("<BBHi", d, kind, code, value))' > "$T/ev/word"
        for e in "" ",every=90"; do
            rc=0; timeout 60 "$WR" -b rv32-test -o kbd=1 --console null --input tool --fuzz-begin event_iteration \
                --fuzz-crash-pc event_panic --fuzz-input "events:/input$e" --fuzz-replay "$T/ev" "$WF/eventtest.elf" \
                < /dev/null > "$T/ev.log" 2>&1 || rc=$?
            [[ $rc -eq 20 ]] && grep -q 'ev/word: crash-fault pc=0x[0-9a-f]* (store-fault cause 0x0 tval 0x30000000)' "$T/ev.log" \
                && ok "fuzz: the route events:/input$e" || { bad "fuzz: the route events:/input$e (exit $rc)"; tail -3 "$T/ev.log"; }
        done
    else
        echo "skip  the route events: (eventtest.elf missing)"
    fi
    # whose crash it is (harness.md, "Coverage"; verdicts.md)
    SF="${WF}-ppc64-spu/fuzztarget.elf"
    if [[ -f "$SF" ]]; then
        printf 'FUZ!' > "$T/in1"
        for by in "isa:" "hart: group=1" "shared: group=0"; do
            rc=0; timeout 60 "$WR" -b ppc64-spu-test -o spus=2 -o delay=40 --fuzz-begin fuzz_iteration,hart=hart0 --fuzz-input uart0 \
                --fuzz-iter-insns 200000 --fuzz-crash-exc default,trap --cov-by "${by%%:*}" --fuzz-replay "$T/in1" "$SF" \
                < /dev/null > "$T/by.log" 2>&1 || rc=$?
            [[ $rc -eq 20 ]] && grep -q "in1: crash-fault pc=0xf0 .* hart=spu0 (spu)${by#*:}\$" "$T/by.log" \
                && ok "fuzz: --cov-by ${by%%:*} names the hart that crashed" \
                || { bad "fuzz: --cov-by ${by%%:*} names the hart that crashed (exit $rc)"; tail -3 "$T/by.log"; }
        done
    else
        echo "skip  --cov-by ($SF missing)"
    fi
    printf '\267\002\002\020\023\003\020\000\043\240\142\000\163\000\120\020\157\360\337\377' > "$T/tone.bin"
    for i in 1 2; do
        timeout 60 "$WR" -b rv32-test -o tone=1 --console null --max-time 20ms --audio digest "$T/tone.bin" \
            < /dev/null 2>&1 | grep '^uam-run: audio:' > "$T/tone$i.txt" || true
    done
    grep -q '^uam-run: audio: [1-9][0-9]* chunks, [1-9][0-9]* sample frames, digest 0x' "$T/tone1.txt" \
        && cmp -s "$T/tone1.txt" "$T/tone2.txt" \
        && ok "--audio digest: the same line in two runs" || { bad "--audio digest: the same line in two runs"; cat "$T/tone1.txt"; }
    # the VGA presenter: a loop writing colour 0 of the palette from a count (record-replay.md)
    printf '\267\002\004\020\023\003\000\000\023\003\023\000\043\214\002\000\243\214\142\000\223\123\143\000\243\214\162\000\223\123\303\000\243\214\162\000\157\360\137\376' > "$T/dac.bin"
    for v in "--video digest" "--video digest" ""; do
        timeout 60 "$WR" -b rv32-test -o vga=1 -o vga-hz=10000 --console null --max-time 20ms --state-digest $v "$T/dac.bin" \
            < /dev/null 2>&1 | grep '^uam-run: \(video:\|state digest\)' >> "$T/vga.txt" || true
    done
    [[ "$(grep -c '^uam-run: video: 199 frames, digest 0x' "$T/vga.txt")" -eq 2 ]] \
        && [[ "$(grep '^uam-run: video:' "$T/vga.txt" | sort -u | wc -l)" -eq 1 ]] \
        && [[ "$(grep -c '^uam-run: state digest' "$T/vga.txt")" -eq 3 ]] \
        && [[ "$(grep '^uam-run: state digest' "$T/vga.txt" | sort -u | wc -l)" -eq 1 ]] \
        && ok "--video digest: the same line in two runs, the state the one without" \
        || { bad "--video digest: the same line in two runs, the state the one without"; cat "$T/vga.txt"; }
else
    echo "skip  recording and media ($RR, $WR or their firmware missing: meson compile -C ${EMBER_BUILD:-$UP/build})"
fi
# 8. bus timing (ember-dev-build's references/bus-timing.md): the 6502 scaffold of step 1 on
# fixture/bus's board, a cycle clock with the example DMA engine (references/examples/
# soc_dma.c); the program of bus-timing.md, its cycle counts worked out there by hand
P="$T/m6502"
cp "$SK"/references/examples/soc_dma.[ch] "$HERE"/fixture/bus/m6502_test_board.c "$P/emulation/"
list_sources "$P"
if "$P/scripts/rebuild.sh" > "$T/bus-build.log" 2>&1; then
    ok "bus timing: the board with soc_dma builds (layering checked)"
    python3 - "$T/dma.bin" <<'EOF'
import sys
img = bytearray(b'\xff' * 0x8000)
prog = []
for val, reg in ((0x00, 0), (0x81, 1), (0x00, 2), (0x02, 3), (0x08, 4), (0x01, 5)):
    prog += [0xA9, val, 0x8D, reg, 0x7F]               # LDA #val ; STA $7F00+reg
prog += [0xAD, 0x06, 0x7F, 0x29, 0x01, 0xD0, 0xF9]     # poll: LDA STATUS ; AND #1 ; BNE poll
prog += [0x02]                                         # JAM: the run ends (exit 125)
img[0:len(prog)] = bytes(prog)
img[0x100:0x108] = b'bus-time'                         # the 8 bytes copied to 0x0200
img[0x7FFC:0x7FFE] = b'\x00\x80'
open(sys.argv[1], 'wb').write(img)
EOF
    # one run: its exit, its cycles, its STATUS reads (the values), the 8 bytes at 0x0200
    brun() { local rc=0; (cd "$P" && IMAGE="$T/dma.bin" ./run.sh -t mmio --dump-mem 0x200+8 "$@" \
        < /dev/null > /dev/null 2> "$T/bus.log") || rc=$?
        echo "$rc $(sed -n 's/^stats: hart 0 cycles=\([0-9]*\) .*/\1/p' "$T/bus.log")" \
            "$(sed -n 's/^mmio: r 1 0x7f06 .* = \(0x[0-9a-f]*\) .*/\1/p' "$T/bus.log" | tr '\n' ' ')" \
            "$(grep -c '^  0000000000000200  62 75 73 2d 74 69 6d 65 ' "$T/bus.log")"; }
    for j in "" --jit; do
        out="$(brun -o bus=1 $j)"
        [[ "$out" == "125 69 0x00  1" ]] && ok "bus timing: a wait state and the steal, 69 cycles, the copy made (bus=1${j:+ $j})" \
            || { bad "bus timing: bus=1 $j: $out (expected 125 69 0x00  1)"; tail -3 "$T/bus.log"; }
    done
    out="$(brun -o ws=0)"; out1="$(brun -o ws=0 -o bus=1)"
    [[ "$out" == "125 71 0x01 0x00  1" && "$out1" == "125 62 0x00  1" ]] \
        && ok "bus timing: without the brick the processor reads the engine busy (71 cycles), with it it is halted (62)" \
        || bad "bus timing: ws=0 without the brick: $out (expected 125 71 0x01 0x00  1), with it: $out1 (expected 125 62 0x00  1)"
    # a snapshot after the CTRL write holds the steal not yet taken (the record bus/hart0)
    rm -f "$T/bus.snap"; (cd "$P" && IMAGE="$T/dma.bin" ./run.sh -o ws=0 -n 12 --save-snapshot "$T/bus.snap" \
        < /dev/null > /dev/null 2>&1) || true
    out="$(brun -o ws=0 --jit --load-snapshot "$T/bus.snap")"
    grep -q 'bus/hart0' "$T/bus.snap" && [[ "$out" == "125 71 0x01 0x00  1" ]] \
        && ok "bus timing: a pending steal in a snapshot (bus/hart0), restored on the JIT: the whole run" \
        || bad "bus timing: the pending steal's snapshot: $out (expected 125 71 0x01 0x00  1)"
    # the time limit: never passed, the declared stalls make it stop early; run on from there
    rm -f "$T/bus.snap"; rc=0; (cd "$P" && IMAGE="$T/dma.bin" ./run.sh -o bus=1 --max-ticks 80 \
        --save-snapshot "$T/bus.snap" < /dev/null > /dev/null 2> "$T/bus-cut.log") || rc=$?
    c="$(sed -n 's/^stats: hart 0 cycles=\([0-9]*\) .*/\1/p' "$T/bus-cut.log")"
    out="$(brun -o bus=1 --load-snapshot "$T/bus.snap")"
    [[ "$rc" -eq 124 && "$c" -le 80 && "$out" == "125 69 0x00  1" ]] \
        && ok "bus timing: --max-ticks 80 stops at cycle $c (never past it), the rest from its snapshot: 69" \
        || bad "bus timing: the time limit: exit $rc at cycle $c, then $out"
    rc=0; (cd "$P" && IMAGE="$T/dma.bin" ./run.sh -o bus=1 -o clock=insn < /dev/null > /dev/null 2> "$T/bus.log") || rc=$?
    [[ "$rc" -ne 0 ]] && grep -q 'main/hart0 (m6502): it is bus-timed (uam_hart_set_bus_timing), and counts on the instruction clock' "$T/bus.log" \
        && ok "bus timing: refused at sealing on the instruction clock, naming the hart" \
        || bad "bus timing: the refusal on the instruction clock (exit $rc)"
else
    bad "bus timing: the board with soc_dma builds"; tail -10 "$T/bus-build.log"
fi
for f in "$HERE"/../*/SKILL.md; do
    n="$(python3 -c 'import re,sys; print(len(re.search(r"^description: \"(.*)\"$", open(sys.argv[1]).read(), re.M).group(1)))' "$f")"
    [[ "$n" -le 1024 ]] && ok "description of $(basename "$(dirname "$f")"): $n characters" \
        || bad "description of $(basename "$(dirname "$f")"): $n characters (over 1024)"
done
missing=""
for f in "$HERE"/../*/SKILL.md; do
    d="$(dirname "$f")"
    for r in $(grep -o 'references/[a-z0-9-]*\.md' "$f" | sort -u); do   # its own, or another skill's
        [[ -f "$d/$r" ]] || ls "$HERE"/../*/"$r" > /dev/null 2>&1 || missing="$missing $d/$r"
    done
done
[[ -z "$missing" ]] && ok "every reference a SKILL.md names exists" || bad "every reference a SKILL.md names exists:$missing"
grep -q 'references/several-machines.md' "$SK/SKILL.md" && ok "SKILL.md links several-machines.md" \
    || bad "SKILL.md links several-machines.md"
grep -q 'references/record-replay.md' "$SK/SKILL.md" && ok "SKILL.md links record-replay.md" \
    || bad "SKILL.md links record-replay.md"
grep -q 'references/slots-buses-media.md' "$SK/SKILL.md" && ok "SKILL.md links slots-buses-media.md" \
    || bad "SKILL.md links slots-buses-media.md"
grep -q 'references/bus-timing.md' "$SK/SKILL.md" && ok "SKILL.md links bus-timing.md" \
    || bad "SKILL.md links bus-timing.md"

finished=1
echo "== $pass passed, $fail failed =="
exit $((fail == 0 ? 0 : 1))
