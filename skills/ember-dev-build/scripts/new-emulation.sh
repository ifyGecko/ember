#!/usr/bin/env bash
# new-emulation.sh - scaffold an ember emulation project directory.
#
# Usage:
#   new-emulation.sh <board> [--dir DIR] [--isa ISA] [--model M] [--recon RECON.md]
#                    [--ember-src DIR | --ember-upstream URL|PATH] [--ember-commit SHA|TAG]
#                    [--ram-base A] [--ram-size N] [--image-base A] [--entry A] [--reset-vec A]
#
#   <board>        ember board name to register (-b <board>), e.g. "myboard"
#   --dir            project directory (default: $EMU_ROOT/<board>, EMU_ROOT=~/emu).
#                    May already exist (e.g. the session directory holding RECON.md);
#                    existing files are never overwritten.
#   --isa            ember ISA descriptor to instantiate (default mips32be), and --model, the
#                    CPU model the board configures (first = default; boards/<isa>_ref.c):
#                      mips32be | mips32le   MIPS32r2, big-/little-endian (uam_isa_mips32)
#                      rv32                  RV32IMAC M-mode (uam_isa_rv32)
#                      arm | armeb           ARMv7-A, little-endian / BE8 at reset (uam_isa_arm)
#                      ppc                   32-bit PowerPC: classic | booke | altivec
#                      ppc64                 64-bit PowerPC: base | altivec
#                      avr                   8-bit AVR: eplus | e | xm | xt | rc
#                      avr32                 AVR32: a (AVR32A, MPU) | b (AVR32B, MMU)
#                      pic                   8-bit PIC: pic18 | baseline | mid | enhanced
#                      pic32                 PIC32 (little-endian MIPS32 with PIC32's map and
#                                            interrupt controller): mx | mm | mz
#                      mcs51 (8051)          8052 | 8051 | cip51
#                      m6502 (6502)          nmos | 2a03 | 65c02 | r65c02
#                      z80                   nmos | cmos
#                      xtensa | xtensaeb     Xtensa, little-/big-endian (uam_isa_xtensa): lx6 | lx106 | lx7
#                      x86_64                an x86-64 PC (uam_isa_x86_64): the board comes from
#                                            templates/board-pc.c.in - ember's generic PC devices,
#                                            boot flash ending at 4 GiB, chipset left to add
#   --ember-upstream clone source for the project's own ember clone (<dir>/subprojects/ember,
#                    the default and the rule), recorded as the url of subprojects/ember.wrap.
#                    Default: $EMBER_UPSTREAM, else ~/ember.
#   --ember-src      use this existing clone instead (recorded in ember.src, reached through
#                    the link subprojects/ember): only a clone dedicated to this project,
#                    never someone's ember working copy. Reset to the pin by build-ember.sh,
#                    which refuses to discard or move work.
#   --ember-commit   commit/tag to pin (the revision of subprojects/ember.wrap). Default and
#                    rule: the latest ember commit (upstream's HEAD). Anything older needs a
#                    reason in the README.
#   --ram-base ...   numbers from RECON.md for the generated board (all optional; the board
#                    file marks them for review either way; addresses are bus addresses, so
#                    a Harvard ISA's data RAM includes its data-space base). Defaults follow
#                    ember's reference boards (boards/*_ref.c): MIPS, ARM and PowerPC RAM at
#                    phys 0, RV32 RAM at 0x80000000, 32 MiB (PowerPC 64); a PC has 512 MiB at
#                    0 (above 4 GiB beyond the MMIO hole) and starts at the reset vector
#                    0xFFFFFFF0; the microcontroller ISAs get the reference model's program
#                    memory, data RAM and reset vector.
#
# Creates the layout every ember board project has (references/organization.md):
# meson.build, subprojects/ember.wrap (where ember comes from and the pinned revision;
# with --ember-src also ember.src), emulation/ (meson.build listing the sources, main.c,
# <board>_board.{c,h}: a minimal board that already builds; a PC also
# master_abort_log.{c,h}), firmware/ (the images under emulation), tests/ (meson.build,
# registered.sh, boot.sh, boot.expect), patches/, tools/, scripts/ (copies of the helpers,
# so the project is self-sufficient), run.sh, README.md, .gitignore; initializes git if the
# directory is not already a repository. Writes NOTHING into ember.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TPL="$HERE/../templates"
die() { echo "new-emulation: $*" >&2; exit 1; }

BOARD=""; DIR=""; ISA="mips32be"; RECON=""; SRC=""; UPSTREAM=""; COMMIT=""
RAM_BASE=""; RAM_SIZE=""; IMAGE_BASE=""; ENTRY=""; RESET_VEC=""; MODEL=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --dir) DIR="$2"; shift 2;;
        --isa) ISA="$2"; shift 2;;
        --model) MODEL="$2"; shift 2;;
        --recon) RECON="$2"; shift 2;;
        --ember-src) SRC="$2"; shift 2;;
        --ember-upstream) UPSTREAM="$2"; shift 2;;
        --ember-commit) COMMIT="$2"; shift 2;;
        --ram-base) RAM_BASE="$2"; shift 2;;
        --ram-size) RAM_SIZE="$2"; shift 2;;
        --image-base) IMAGE_BASE="$2"; shift 2;;
        --entry) ENTRY="$2"; shift 2;;
        --reset-vec) RESET_VEC="$2"; shift 2;;
        -h|--help) sed -n '2,57p' "$0"; exit 0;;
        -*) die "unknown option: $1";;
        *) BOARD="$1"; shift;;
    esac
done
[[ -n "$BOARD" ]] || die "usage: new-emulation.sh <board> [--dir DIR] ..."
[[ "$BOARD" =~ ^[a-z0-9][a-z0-9_-]*$ ]] || die "board name must be lowercase [a-z0-9_-]"
CNAME="$(echo "$BOARD" | tr '-' '_')"
GUARD="$(echo "$CNAME" | tr 'a-z' 'A-Z')"

BOARD_TPL="$TPL/board.c.in"
UNKNOWN_DEFAULT="zero"   # run.sh: unclaimed addresses read 0 and are logged
# Per-ISA pieces of templates/board.c.in (empty unless the ISA needs them): extra includes,
# file-scope helpers, the CPU model, memory besides RAM, platform devices every board of the
# architecture has, default catch-all windows, notes. The defaults follow boards/<isa>_ref.c.
INCLUDES=""; HELPERS=""; CPU_MODEL=""; MEMORY=""; PLATFORM=""; DEFAULT_WINDOWS=""
MEM_NOTE=""; MEM_DEFINES=""; DEVICE_NOTE=""; MAX_CPUS=8; GDB_ENDIAN=little
RAM_MAP='    st = uam_space_map_ram(uam_machine_space(m), "ram", BOARD_RAM_BASE, cfg->ram_size ? cfg->ram_size : BOARD_RAM_SIZE);'
irq_cpu() { IRQ_CONNECT="uam_wire_named(m, \"uart0:irq\", \"hart0:$1\");${2:+
     *       ($2)}"; }
model_of() {  # default, allowed...: validate --model
    local def="$1"; shift
    MODEL="${MODEL:-$def}"
    local m; for m in "$@"; do [[ "$MODEL" == "$m" ]] && return; done
    die "--model for --isa $ISA: $* (default $def)"
}
no_model() { [[ -z "$MODEL" ]] || die "--isa $ISA has one reference CPU model (no --model): copy and change it in the board"; }
# The processors' byte order, for an ISA that serves both (big or little): a board snippet.
byte_order() {
    local big=false; [[ $1 == big ]] && big=true
    printf '%s' "    /* Byte order: the ISA serves both; this board's processors are $1-endian
     * (from reset, where the ISA switches at run time; uam_hart_set_big_endian, before
     * sealing). */
    for (unsigned i = 0; i < ncpu; i++)
        if ((st = uam_hart_set_big_endian(uam_machine_hart(m, i), $big)) != UAM_OK)
            return st;"
}
# Read-only memory (program flash, boot ROM), erased until the loader places an image in it.
FLASH_HELPER='/* Read-only memory, erased (0xFF) until an image is loaded into it: the loader writes ROM,
 * the guest cannot (a guest write is a bus fault; flash that takes commands is ROMD). */
static uam_status map_flash(uam_machine *m, const char *name, uint64_t base, uint64_t size)
{
    uint8_t *erased = malloc((size_t)size);
    if (!erased)
        return UAM_ERR_NOMEM;
    memset(erased, 0xFF, (size_t)size);
    uam_status st = uam_space_map_rom(uam_machine_space(m), name, base, size, erased, (size_t)size);
    free(erased);
    return st;
}

'
case "$ISA" in
    mips32be|mips32le)
        no_model
        ISA_HEADER="uam/isa/mips32.h"; ISA_DESC="uam_isa_mips32"
        RAM_BASE="${RAM_BASE:-0x0}"; IMAGE_BASE="${IMAGE_BASE:-0x80010000}"
        RESET_VEC="${RESET_VEC:-0xbfc00000}"; irq_cpu hw0 "Cause.IP2"
        [[ $ISA == mips32be ]] && GDB_ENDIAN=big
        CPU_MODEL="$(byte_order "$GDB_ENDIAN")
    /* CPU identity the firmware checks (RECON: PRId/Config compares, TLB size): a
     * board-local copy of ember's reference identity, changed where the firmware looks
     * (prid, config0-3, status_rw, tlb_entries, shadow_sets). Config1.CA/FP and Config3.ISA/
     * DSPP/DSP2P/VEIC switch MIPS16e, the FPU, microMIPS, the DSP ASE and an external
     * interrupt controller on (uam/isa/mips32.h). Every processor gets it. */
    uam_mips_config cpu_model = uam_mips_ref;
    cpu_model.name = \"@BOARD@-cpu\";
    for (unsigned i = 0; i < ncpu; i++)
        if ((st = uam_mips_configure(uam_machine_hart(m, i), &cpu_model)) != UAM_OK)
            return st;
";;
    rv32)
        no_model
        ISA_HEADER="uam/isa/riscv.h"; ISA_DESC="uam_isa_rv32"
        RAM_BASE="${RAM_BASE:-0x80000000}"; IMAGE_BASE="${IMAGE_BASE:-0x80000000}"
        RESET_VEC="${RESET_VEC:-0x80000000}"; irq_cpu mei "mip.MEIP; usually through a PLIC"
        DEVICE_NOTE="
     * Stock SiFive-layout timers and interrupt controller: uam/dev/clint.h, uam/dev/plic.h.";;
    arm|armeb)
        no_model
        ISA_HEADER="uam/isa/arm.h"; ISA_DESC="uam_isa_arm"
        RAM_BASE="${RAM_BASE:-0x0}"; IMAGE_BASE="${IMAGE_BASE:-0x0}"
        RESET_VEC="${RESET_VEC:-0x0}"; irq_cpu irq "usually through a GIC"
        [[ $ISA == armeb ]] && GDB_ENDIAN=big
        DEVICE_NOTE="
     * Stock interrupt controller: uam/dev/gic.h (GICv2 distributor + CPU interfaces)."
        CPU_MODEL="$(byte_order "$GDB_ENDIAN")
    /* CPU identity the firmware checks (RECON: MIDR/MPIDR/CTR reads, CNTFRQ): a
     * board-local copy of ember's reference identity (ARMv7-A, no VFP/NEON). Every processor
     * gets it; each reads its number in MPIDR.Aff0. The generic timer is inside each
     * processor: its outputs are the hart's ends \"cntp\" and \"cntv\" (uam/wire.h); wire them
     * once the interrupt controller exists, e.g. to the GIC's PPIs 30 and 27
     * (\"hart<i>:cntp\" to \"gic:ppi<i>.30\", \"hart<i>:cntv\" to \"gic:ppi<i>.27\"). A Thumb entry
     * point has bit 0 set (BOARD_ENTRY | 1), as in a Thumb function symbol. */
    uam_arm_config cpu_model = uam_arm_ref;
    cpu_model.name = \"@BOARD@-cpu\";
    for (unsigned i = 0; i < ncpu; i++)
        if ((st = uam_arm_configure(uam_machine_hart(m, i), &cpu_model)) != UAM_OK)
            return st;
";;
    ppc|ppc32)
        ISA=ppc; model_of classic classic booke altivec
        ISA_HEADER="uam/isa/ppc.h"; ISA_DESC="uam_isa_ppc32"; GDB_ENDIAN=big
        RAM_BASE="${RAM_BASE:-0x0}"; RAM_SIZE="${RAM_SIZE:-0x4000000}"; IMAGE_BASE="${IMAGE_BASE:-0x0}"
        irq_cpu int0 "a source of the external interrupt pin"
        MEM_DEFINES='#define BOARD_ROM_BASE   UINT64_C(0xfff00000)  /* boot ROM under the reset vector */
#define BOARD_ROM_SIZE   UINT64_C(0x100000)
'
        HELPERS="$FLASH_HELPER"
        MEMORY='    if ((st = map_flash(m, "boot-rom", BOARD_ROM_BASE, BOARD_ROM_SIZE)) != UAM_OK)
        return st;
'
        if [[ $MODEL == booke ]]; then
            RESET_VEC="${RESET_VEC:-0xfffffffc}"
            CPU_MODEL="    /* CPU identity the firmware checks (RECON: PVR compares, the TLB geometry it
     * programs): a board-local copy of ember's Book E reference identity (uam_ppc_booke_ref:
     * FPU, isel, TLB0 512 x 4-way, TLB1 16 entries, MAS interface v1, the boot page
     * 0xFFFFF000 mapped at reset around the reset vector 0xFFFFFFFC). Implementation SPRs
     * (HID0, L1CSR0, ...): a device mapped in each processor's \"spr\" register space
     * (uam_hart_reg_space, SPR n at 4 * n); device control registers: one in its \"dcr\"
     * space (DCR n at 4 * n); a TLB interface other than MAS: a board brick offering the
     * processor's port \"tlb\" (uam_ppc_offer_tlb). Each processor reads its number in PIR.
     * The decrementer, the fixed-interval timer and the watchdog are inside the processor;
     * the watchdog's reset (TCR[WRC]) goes to the port of its kind: \"reset-core\" resets
     * the processors, \"reset-chip\" and \"reset-system\" the machine. */
    uam_ppc_config cpu_model = uam_ppc_booke_ref;
    cpu_model.name = \"@BOARD@-cpu\";
    uam_brick *resets = uam_machine_resets(m);
    for (unsigned i = 0; i < ncpu; i++) {
        uam_brick *hb = uam_hart_brick(uam_machine_hart(m, i));
        if ((st = uam_ppc_configure(uam_machine_hart(m, i), &cpu_model)) != UAM_OK
            || (st = uam_port_join(uam_port_of(hb, \"reset-core\"), uam_port_of(resets, \"cpu\"))) != UAM_OK
            || (st = uam_port_join(uam_port_of(hb, \"reset-chip\"), uam_port_of(resets, \"system\"))) != UAM_OK
            || (st = uam_port_join(uam_port_of(hb, \"reset-system\"), uam_port_of(resets, \"system\"))) != UAM_OK)
            return st;
    }
"
        else
            RESET_VEC="${RESET_VEC:-0xfff00100}"; PPC_REF=uam_ppc_ref; PPC_HAS="FPU"
            [[ $MODEL == altivec ]] && { ISA_DESC=uam_isa_ppc32v; PPC_REF=uam_ppc_vec_ref; PPC_HAS="FPU, AltiVec"; }
            CPU_MODEL="    /* CPU identity the firmware checks (RECON: PVR compares, HID0 and the other
     * implementation SPRs): a board-local copy of ember's classic reference identity
     * ($PPC_REF: $PPC_HAS, 4 BAT pairs, 32-byte cache blocks). It resets with MSR[IP] = 1:
     * exception vectors at 0xFFF00000 until the firmware clears it (reset_ip = false starts
     * with them at 0). Implementation SPRs: a device mapped in each processor's \"spr\"
     * register space (uam_hart_reg_space, SPR n at 4 * n; an SPR nobody claims reads back
     * what was written). Each processor reads its number in PIR. The decrementer
     * and the time base are inside the processor. */
    uam_ppc_config cpu_model = $PPC_REF;
    cpu_model.name = \"@BOARD@-cpu\";
    for (unsigned i = 0; i < ncpu; i++)
        if ((st = uam_ppc_configure(uam_machine_hart(m, i), &cpu_model)) != UAM_OK)
            return st;
"
        fi
        DEVICE_NOTE="
     * Several processors interrupt each other through a doorbell block: uam/dev/ipi.h.";;
    ppc64)
        model_of base base altivec
        ISA_HEADER="uam/isa/ppc.h"; ISA_DESC="uam_isa_ppc64"; GDB_ENDIAN=big
        RAM_BASE="${RAM_BASE:-0x0}"; RAM_SIZE="${RAM_SIZE:-0x4000000}"; IMAGE_BASE="${IMAGE_BASE:-0x0}"
        RESET_VEC="${RESET_VEC:-0xfff00100}"
        irq_cpu int0 "a source of the external interrupt pin"
        MEM_DEFINES='#define BOARD_ROM_BASE   UINT64_C(0xfff00000)  /* boot ROM under the reset vector */
#define BOARD_ROM_SIZE   UINT64_C(0x100000)
'
        HELPERS="$FLASH_HELPER"
        MEMORY='    if ((st = map_flash(m, "boot-rom", BOARD_ROM_BASE, BOARD_ROM_SIZE)) != UAM_OK)
        return st;
'
        CPU_MODEL="    /* CPU identity the firmware checks (RECON: PVR compares, HID and the other
     * implementation SPRs, the page sizes it uses): a board-local copy of ember's 64-bit
     * reference identity (uam_ppc64_ref: FPU, the segment lookaside buffer, the large page
     * sizes and how a page table entry says them). The exception vectors are at 0.
     * Implementation SPRs: a device mapped in each processor's \"spr\" register space
     * (uam_hart_reg_space, SPR n at 8 * n; an SPR nobody claims reads back what was
     * written). Each processor reads its number in PIR. The decrementer and the time base
     * are inside the processor. */
    uam_ppc_config cpu_model = uam_ppc64_ref;
    cpu_model.name = \"@BOARD@-cpu\";
"
        [[ $MODEL == altivec ]] && CPU_MODEL+="    cpu_model.altivec = true;
"
        CPU_MODEL+="    for (unsigned i = 0; i < ncpu; i++)
        if ((st = uam_ppc_configure(uam_machine_hart(m, i), &cpu_model)) != UAM_OK)
            return st;
"
        DEVICE_NOTE="
     * Several processors interrupt each other through a doorbell block: uam/dev/ipi.h.";;
    avr)
        model_of eplus e eplus xm xt rc
        ISA_HEADER="uam/isa/avr.h"; ISA_DESC="uam_isa_avr"; MAX_CPUS=1
        case $MODEL in   # internal SRAM (data addresses) and the I/O space, as avr-ref lays them out
            e)     sram=0x0100; ssz=0x800;  io=0x20; iosz=0xE0;;
            eplus) sram=0x0200; ssz=0x2000; io=0x20; iosz=0x1E0;;
            xm)    sram=0x2000; ssz=0x2000; io=0x0;  iosz=0x1000;;
            xt)    sram=0x2800; ssz=0x1800; io=0x0;  iosz=0x1000;;
            rc)    sram=0x0040; ssz=0x100;  io=0x0;  iosz=0x40;;
        esac
        RAM_BASE="${RAM_BASE:-$(printf '0x%x' $((0x800000 + sram)))}"; RAM_SIZE="${RAM_SIZE:-$ssz}"
        IMAGE_BASE="${IMAGE_BASE:-0x0}"; RESET_VEC="${RESET_VEC:-0x0}"; ENTRY="${ENTRY:-$RESET_VEC}"
        irq_cpu irq1 "interrupt vector 1"
        MEM_NOTE="
 * AVR is Harvard: program memory at bus 0 (byte addresses; the pc is twice the word PC),
 * data address a at UAM_AVR_DATA_BASE + a (0x800000, as in avr-gcc's ELF files). RAM below
 * is the internal SRAM; board_windows[] are bus addresses too (data 0x$(printf %x $io) = $(printf '0x%x' $((0x800000 + io))))."
        HELPERS="$FLASH_HELPER"
        DEFAULT_WINDOWS="    { \"io\", UAM_AVR_DATA_BASE + $(printf '0x%x' $io), $(printf '0x%x' $iosz) },   /* the I/O space: peripherals */
"
        MEMORY='    /* Program memory: the model'"'"'s flash, at bus 0. */
    if ((st = map_flash(m, "flash", 0, cpu_model.flash_size)) != UAM_OK)
        return st;
'
        if [[ $MODEL == xt || $MODEL == rc ]]; then
            MEMORY+='    /* AVRxt and AVRrc parts also see program memory in the data space at 0x4000. */
    uam_space *space = uam_machine_space(m);
    if ((st = uam_space_map_alias(space, "flash-data", UAM_AVR_DATA_BASE + 0x4000,
                                  cpu_model.flash_size < 0xC000 ? cpu_model.flash_size : 0xC000,
                                  uam_space_region(space, "flash"), 0, NULL)) != UAM_OK)
        return st;
'
        fi
        levels=""
        [[ $MODEL == xm ]] && levels="
     * AVRxm: give each vector its PMIC level, uam_avr_set_irq_level(uam_machine_hart(m, 0), vector, 1..3)."
        [[ $MODEL == xt ]] && levels="
     * AVRxt: give each vector its CPUINT level, uam_avr_set_irq_level(uam_machine_hart(m, 0), vector, 0|1)."
        CPU_MODEL="    /* CPU model (RECON: the part, avr-gcc -mmcu=): a board-local copy of ember's
     * reference model of the core family (uam_avr_${MODEL}_ref): flash_size, sp_reset (the end
     * of SRAM), vector_size, features (MUL, JMP/CALL, ELPM, SPM, BREAK). r0-r31 and the
     * core's I/O registers (SREG, SP, RAMPx, EIND, CCP, PMIC/CPUINT) are the hart's.$levels
     * Peripherals whose flag clears when their vector is taken: join the hart's port
     * \"hart0:ack<v>\" to the device's acknowledge (uam_port_join_named, uam/port.h);
     * self-programming (SPM): the hart's port \"hart0:spm\" (uam/isa/avr_port.h) to the
     * flash controller. One processor. */
    uam_avr_config cpu_model = uam_avr_${MODEL}_ref;
    cpu_model.name = \"@BOARD@-cpu\";
    if ((st = uam_avr_configure(uam_machine_hart(m, 0), &cpu_model)) != UAM_OK)
        return st;
"
        DEVICE_NOTE="
     * A stand-in timer while the part's own is not modelled: uam/dev/gptimer.h.";;
    avr32)
        model_of a a b
        ISA_HEADER="uam/isa/avr32.h"; ISA_DESC="uam_isa_avr32"; MAX_CPUS=1; GDB_ENDIAN=big
        INCLUDES='#include "uam/dev/avr32_intc.h"'
        if [[ $MODEL == b ]]; then
            RAM_BASE="${RAM_BASE:-0x10000000}"; RAM_SIZE="${RAM_SIZE:-0x2000000}"; code=0x0
            IMAGE_BASE="${IMAGE_BASE:-0xa0000000}"; RESET_VEC="${RESET_VEC:-0xa0000000}"
            MEM_NOTE="
 * AVR32B: segmented map, P1 (0x80000000) and P2 (0xA0000000) reach physical 0-0x1FFFFFFF
 * untranslated, P4 (0xE0000000-) the peripherals; the loader translates image addresses."
        else
            RAM_BASE="${RAM_BASE:-0x0}"; RAM_SIZE="${RAM_SIZE:-0x1000000}"; code=0x80000000
            IMAGE_BASE="${IMAGE_BASE:-0x80000000}"; RESET_VEC="${RESET_VEC:-0x80000000}"
        fi
        ENTRY="${ENTRY:-$RESET_VEC}"
        IRQ_CONNECT="uam_wire_named(m, \"uart0:irq\", \"intc:in32\");
     *       (group 1, line 0)"
        MEM_DEFINES="#define BOARD_CODE_BASE  UINT64_C($code)  /* code memory: the reset address */
#define BOARD_CODE_SIZE  UINT64_C(0x800000)
#define BOARD_INTC_BASE  UINT64_C(0xffff0800)
"
        MEMORY='    /* Code memory, writable as on avr32-ref (internal flash is written through its own
     * page buffer; a part whose firmware never writes it can make this a ROM). */
    if ((st = uam_space_map_ram(uam_machine_space(m), "code", BOARD_CODE_BASE, BOARD_CODE_SIZE)) != UAM_OK)
        return st;
'
        CPU_MODEL="    /* CPU model (RECON: CONFIG0/CONFIG1 reads, the part): a board-local copy of ember's
     * AVR32${MODEL^^} reference model (uam_avr32${MODEL}_ref: arch, config0, mmu_entries (MPU
     * regions on A, entries per TLB on B), int3_shadow, simd). One processor. */
    uam_avr32_config cpu_model = uam_avr32${MODEL}_ref;
    cpu_model.name = \"@BOARD@-cpu\";
    if ((st = uam_avr32_configure(uam_machine_hart(m, 0), &cpu_model)) != UAM_OK)
        return st;
"
        PLATFORM='    /* The interrupt controller every AVR32 board has (uam/dev/avr32_intc.h: request line l
     * of group g is its input "in<g * 32 + l>"; IPRg gives each group a level and an
     * autovector). Its outputs "int0" .. "int3" drive the processor'"'"'s and its port
     * "autovector" answers the processor'"'"'s (uam/port.h); the COUNT/COMPARE request is the processor'"'"'s output "compare", wired to
     * it (group 0, line 0, as on avr32-ref). Wires are recorded and carried out at sealing
     * (uam/wire.h). Base: RECON. */
    uam_device *intc = uam_avr32_intc_create(m, "intc", 32);
    if ((st = attach(m, intc, BOARD_INTC_BASE, UAM_AVR32_INTC_SIZE)) != UAM_OK)
        return st;
    if ((st = uam_wire_named(m, "intc:int0", "hart0:int0")) != UAM_OK
        || (st = uam_wire_named(m, "intc:int1", "hart0:int1")) != UAM_OK
        || (st = uam_wire_named(m, "intc:int2", "hart0:int2")) != UAM_OK
        || (st = uam_wire_named(m, "intc:int3", "hart0:int3")) != UAM_OK
        || (st = uam_port_join_named(m, "hart0:autovector", "intc:autovector")) != UAM_OK)
        return st;
    if ((st = uam_wire_named(m, "hart0:compare", "intc:in0")) != UAM_OK)
        return st;
';;
    pic)
        model_of pic18 baseline mid enhanced pic18
        ISA_HEADER="uam/isa/pic.h"; ISA_DESC="uam_isa_pic"; MAX_CPUS=1
        case $MODEL in   # data RAM and the reset vector, as pic-ref lays them out
            baseline) dsz=0x100;  rv=0xffe; common=0;;
            mid)      dsz=0x200;  rv=0x0;   common=4;;
            enhanced) dsz=0x1000; rv=0x0;   common=32;;
            pic18)    dsz=0x800;  rv=0x0;   common=0;;
        esac
        RAM_BASE="${RAM_BASE:-0x800000}"; RAM_SIZE="${RAM_SIZE:-$dsz}"
        IMAGE_BASE="${IMAGE_BASE:-0x0}"; RESET_VEC="${RESET_VEC:-$rv}"; ENTRY="${ENTRY:-$RESET_VEC}"
        irq_cpu periph "PIC18 with IPEN: high priority; hart0:low the low one"
        [[ $MODEL == baseline ]] && IRQ_CONNECT="(baseline parts have no interrupts)"
        MEM_NOTE="
 * PIC is Harvard: program memory at bus 0 (12/14-bit words two bytes each, so the pc is
 * twice the word PC; PIC18 byte addressed), data address a at UAM_PIC_DATA_BASE + a
 * (0x800000). board_windows[] are bus addresses too. The core's SFRs never reach the bus."
        MEM_DEFINES="#define BOARD_RAM_PRIO   (UAM_PRIO_BACKGROUND - 1000)  /* data RAM under everything */
"
        RAM_MAP='    /* Data RAM as pic-ref lays it out, mapped UNDER everything: the part'"'"'s peripheral
     * SFRs sit in the banks among the general-purpose bytes, so a device, an --mmio-rule or a
     * board_windows[] catch-all over an SFR range wins over it. */
    st = uam_space_map_ram_ex(uam_machine_space(m), "ram", BOARD_RAM_BASE,
                              cfg->ram_size ? cfg->ram_size : BOARD_RAM_SIZE,
                              &(uam_map_attrs){ .prio = BOARD_RAM_PRIO }, NULL);'
        HELPERS="$FLASH_HELPER"
        MEMORY='    /* Program memory: the model'"'"'s flash, at bus 0. */
    if ((st = map_flash(m, "flash", 0, 2u * cpu_model.prog_words)) != UAM_OK)
        return st;
'
        if [[ $common -gt 0 ]]; then
            INCLUDES='#include <stdio.h>'
            MEMORY+="    /* 0x70-0x7F of every bank is one common RAM, as on the parts. */
    for (unsigned bank = 1; bank < $common; bank++) {
        char name[24];
        snprintf(name, sizeof(name), \"common%u\", bank);
        uam_space *space = uam_machine_space(m);
        if ((st = uam_space_map_alias(space, name, BOARD_RAM_BASE + bank * 0x80u + 0x70u, 0x10,
                                      uam_space_region(space, \"ram\"), 0x70,
                                      &(uam_map_attrs){ .prio = BOARD_RAM_PRIO + 1 })) != UAM_OK)
            return st;
    }
"
        fi
        [[ $MODEL == pic18 ]] && DEFAULT_WINDOWS='    { "sfr", UAM_PIC_DATA_BASE + 0xF60, 0xA0 },   /* the peripheral SFRs (access bank) */
'
        [[ $MODEL == baseline ]] && MEM_NOTE+="
 * Baseline: OPTION and the TRIS registers that the OPTION/TRIS instructions write are at
 * data address UAM_PIC_SPECIAL (+f): unmapped here, so --unknown-mmio logs them."
        CPU_MODEL="    /* CPU model (RECON: the part): a board-local copy of ember's reference model of the
     * core family (uam_pic_${MODEL}_ref: prog_words, banks, features). Configuration-word
     * options the firmware relies on go in features: UAM_PIC_F_STVREN, and on PIC18
     * UAM_PIC_F_XINST (the extended instruction set). INTCON's timer 0 / external /
     * port-change flags: uam_pic_intcon_set; PIC18 TBLWT: the hart's port \"tblwt\"
     * (uam/isa/pic_port.h) joined to the flash controller. A RESET instruction, or a stack
     * overflow/underflow with STVREN, resets the core and calls its port \"reset\": joined
     * to the machine's \"reset:system\", the rest of the device resets too. One processor. */
    uam_pic_config cpu_model = uam_pic_${MODEL}_ref;
    cpu_model.name = \"@BOARD@-cpu\";
    if ((st = uam_pic_configure(uam_machine_hart(m, 0), &cpu_model)) != UAM_OK)
        return st;
    uam_machine_resets(m);
    if ((st = uam_port_join_named(m, \"hart0:reset\", \"reset:system\")) != UAM_OK)
        return st;
"
        CPU_MODEL="${CPU_MODEL//uam_pic_pic18_ref/uam_pic18_ref}"
        DEVICE_NOTE="
     * A stand-in timer while the part's own is not modelled: uam/dev/gptimer.h.";;
    pic32)
        model_of mx mx mm mz
        ISA_HEADER="uam/isa/mips32.h"; ISA_DESC="uam_isa_mips32"; MAX_CPUS=1   # little-endian
        INCLUDES='#include "uam/dev/pic32_intc.h"'
        case $MODEL in   # pic32-ref's models
            mx) cpu=uam_mips_m16_ref;   ram=0x20000; flash=0x80000;  intc=0x1f881000; vo=false; nirq=96;  nvec=64;  srs=7;;
            mm) cpu=uam_mips_umips_ref; ram=0x8000;  flash=0x40000;  intc=0x1f810000; vo=true;  nirq=64;  nvec=64;  srs=0;;
            mz) cpu=uam_mips_mz_ref;    ram=0x80000; flash=0x200000; intc=0x1f810000; vo=true;  nirq=256; nvec=256; srs=0;;
        esac
        RAM_BASE="${RAM_BASE:-0x0}"; RAM_SIZE="${RAM_SIZE:-$ram}"
        IMAGE_BASE="${IMAGE_BASE:-0xbfc00000}"; RESET_VEC="${RESET_VEC:-0xbfc00000}"; ENTRY="${ENTRY:-$RESET_VEC}"
        IRQ_CONNECT="uam_wire_named(m, \"uart0:irq\", \"intc:in3\");
     *       (source 3)"
        MEM_NOTE="
 * PIC32: kseg0 = physical + 0x80000000, kseg1 = physical + 0xA0000000 (fixed mapping or TLB)."
        MEM_DEFINES="#define BOARD_FLASH_BASE UINT64_C(0x1d000000)  /* program flash */
#define BOARD_FLASH_SIZE UINT64_C($flash)
#define BOARD_BOOT_BASE  UINT64_C(0x1fc00000)  /* boot flash: the reset address 0xBFC00000 */
#define BOARD_BOOT_SIZE  UINT64_C(0x10000)
#define BOARD_INTC_BASE  UINT64_C($intc)
"
        HELPERS="$FLASH_HELPER"
        MEMORY='    if ((st = map_flash(m, "flash", BOARD_FLASH_BASE, BOARD_FLASH_SIZE)) != UAM_OK
        || (st = map_flash(m, "boot-flash", BOARD_BOOT_BASE, BOARD_BOOT_SIZE)) != UAM_OK)
        return st;
'
        DEFAULT_WINDOWS='    { "sfr", UINT64_C(0x1f800000), 0x100000 },   /* the peripheral SFRs */
'
        CPU_MODEL="    /* CPU identity (RECON: the part): a board-local copy of ember's ${MODEL^^}-class reference
     * identity ($cpu, uam/isa/mips32.h): Config1.CA (MIPS16e), Config3.ISA (microMIPS;
     * 3 resets into it), Config1.FP, Config3.DSPP/DSP2P, VEIC (the external interrupt
     * controller below), fixed mapping or a TLB, shadow_sets. One processor. */
    uam_mips_config cpu_model = $cpu;
    cpu_model.name = \"@BOARD@-cpu\";
    if ((st = uam_mips_configure(uam_machine_hart(m, 0), &cpu_model)) != UAM_OK)
        return st;
"
        PLATFORM="    /* The interrupt controller every PIC32 has (uam/dev/pic32_intc.h; layout and source
     * counts as pic32-ref's \"$MODEL\"): it presents its request to the core's external
     * interrupt controller interface (Config3.VEIC), so the core timer and the software
     * interrupts (the hart's outputs \"timer\", \"swint0\", \"swint1\") are its sources 0-2, not
     * Cause.IP bits. Wires are recorded and carried out at sealing (uam/wire.h). */
    const uam_pic32_intc_config intc_cfg = {
        .n_irqs = $nirq, .n_vectors = $nvec, .variable_offset = $vo, .srs_priority = $srs,
    };
    uam_device *intc = uam_pic32_intc_create(m, \"intc\", &intc_cfg);
    if ((st = attach(m, intc, BOARD_INTC_BASE, UAM_PIC32_INTC_SIZE)) != UAM_OK)
        return st;
    if ((st = uam_port_join_named(m, \"intc:eic\", \"hart0:eic\")) != UAM_OK
        || (st = uam_wire_named(m, \"hart0:timer\", \"intc:in0\")) != UAM_OK
        || (st = uam_wire_named(m, \"hart0:swint0\", \"intc:in1\")) != UAM_OK
        || (st = uam_wire_named(m, \"hart0:swint1\", \"intc:in2\")) != UAM_OK)
        return st;
"
        DEVICE_NOTE="
     * A stand-in timer while the part's own is not modelled: uam/dev/gptimer.h.";;
    mcs51|8051)
        ISA=mcs51; model_of 8052 8051 8052 cip51
        ISA_HEADER="uam/isa/mcs51.h"; ISA_DESC="uam_isa_mcs51"; MAX_CPUS=1
        code=0x10000; sfr=0x100; [[ $MODEL == cip51 ]] && { code=0x20000; sfr=0x1000; }
        RAM_BASE="${RAM_BASE:-0x1000000}"; RAM_SIZE="${RAM_SIZE:-0x10000}"
        IMAGE_BASE="${IMAGE_BASE:-0x0}"; RESET_VEC="${RESET_VEC:-0x0}"; ENTRY="${ENTRY:-$RESET_VEC}"
        irq_cpu irq4 "source 4, the serial port: vector 0x23"
        MEM_NOTE="
 * 8051 spaces on the one bus: code at 0, external data (MOVX) at UAM_MCS51_XDATA_BASE + a
 * (RAM below), SFRs at UAM_MCS51_SFR_BASE + a (with SFR paging + page * 0x100). The
 * internal RAM and the core's SFRs (ACC, B, PSW, SP, DPTR, IE, IP, PCON, ...) are the hart's."
        MEM_DEFINES="#define BOARD_CODE_SIZE  UINT64_C($code)  /* program memory at bus 0 */
"
        HELPERS="$FLASH_HELPER"
        MEMORY='    if ((st = map_flash(m, "code", 0, BOARD_CODE_SIZE)) != UAM_OK)
        return st;
'
        DEFAULT_WINDOWS="    { \"sfr\", UAM_MCS51_SFR_BASE, $sfr },   /* every SFR the core does not own */
"
        banking=""
        [[ $MODEL == cip51 ]] && banking="
     * CIP-51: SFR paging (SFRPAGE at 0x84) and code banking from 0x8000: the bank-select
     * register is a device (uam_mcs51_reg_create) whose port \"value\" the board joins to
     * \"hart0:code-bank\" (fetch bank in bits 1:0, MOVC bank in bits 5:4).
     * Automatic SFR paging on interrupts: uam_mcs51_set_sfr_autopage, uam_mcs51_set_irq_sfrpage."
        CPU_MODEL="    /* CPU model (RECON: the part): a board-local copy of ember's reference model
     * (uam_mcs51_${MODEL}_ref: iram_size, interrupt sources and their enable/priority SFRs,
     * dual DPTR, the MOVX @Ri page register, SFR paging, code banking).$banking
     * Peripherals that clear their flag when the source is taken: join the hart's port
     * \"hart0:ack<n>\" to the device's acknowledge (uam/port.h; mcs51_timer.h offers
     * \"ie0\", \"tf0\", \"ie1\", \"tf1\").
     * One processor; every instruction is one tick of virtual time. */
    uam_mcs51_config cpu_model = uam_mcs51_${MODEL}_ref;
    cpu_model.name = \"@BOARD@-cpu\";
    if ((st = uam_mcs51_configure(uam_machine_hart(m, 0), &cpu_model)) != UAM_OK)
        return st;
"
        DEVICE_NOTE="
     * Every 8051's own blocks are stock devices for the SFR space: uam/dev/mcs51_timer.h
     * (TCON at 0x88, sources 0-3), mcs51_serial.h (SCON at 0x98, source 4: the console),
     * mcs51_port.h (P0-P3 at 0x80/0x90/0xA0/0xB0)." ;;
    m6502|6502)
        ISA=m6502; model_of nmos nmos 2a03 65c02 r65c02
        ISA_HEADER="uam/isa/m6502.h"; ISA_DESC="uam_isa_m6502"; MAX_CPUS=1
        case $MODEL in nmos) cpu=uam_m6502_nmos;; 2a03) cpu=uam_m6502_2a03;; 65c02) cpu=uam_m6502_w65c02;; r65c02) cpu=uam_m6502_r65c02;; esac
        RAM_BASE="${RAM_BASE:-0x0}"; RAM_SIZE="${RAM_SIZE:-0x8000}"
        IMAGE_BASE="${IMAGE_BASE:-0x8000}"; RESET_VEC="${RESET_VEC:-0x8000}"; ENTRY="${ENTRY:-$RESET_VEC}"
        irq_cpu irq0 "irq0 .. irq29 are wired-OR into IRQ; hart0:nmi is the NMI"
        MEM_NOTE="
 * 6502: one 64 KiB space. Reset starts at the address in the reset vector 0xFFFC (the
 * entry passed to the reset is used only if it cannot be read): BOARD_ENTRY matters only
 * for entry registers, so set it to that address."
        MEM_DEFINES='#define BOARD_ROM_BASE   UINT64_C(0x8000)  /* ROM up to 0xFFFF, the vectors at its top */
#define BOARD_ROM_SIZE   UINT64_C(0x8000)
'
        HELPERS="$FLASH_HELPER"
        MEMORY='    if ((st = map_flash(m, "rom", BOARD_ROM_BASE, BOARD_ROM_SIZE)) != UAM_OK)
        return st;
'
        CPU_MODEL="    /* CPU model (RECON: NMOS or CMOS, decimal mode, the 65C02 extras): a board-local
     * copy of ember's $cpu. A 6502 has no on-chip peripheral and no interrupt acknowledge:
     * a device clears its own line. One processor; one instruction is one tick. */
    uam_m6502_config cpu_model = $cpu;
    cpu_model.name = \"@BOARD@-cpu\";
    if ((st = uam_m6502_configure(uam_machine_hart(m, 0), &cpu_model)) != UAM_OK)
        return st;
"
        DEVICE_NOTE="
     * A stand-in timer while the system's own is not modelled: uam/dev/gptimer.h.";;
    z80)
        model_of nmos nmos cmos
        ISA_HEADER="uam/isa/z80.h"; ISA_DESC="uam_isa_z80"; MAX_CPUS=1
        RAM_BASE="${RAM_BASE:-0x0}"; RAM_SIZE="${RAM_SIZE:-0x10000}"
        IMAGE_BASE="${IMAGE_BASE:-0x0}"; RESET_VEC="${RESET_VEC:-0x0}"; ENTRY="${ENTRY:-$RESET_VEC}"
        irq_cpu int "/INT; hart0:nmi is /NMI"
        MEM_NOTE="
 * Z80: memory at bus 0 + address, I/O port p at UAM_Z80_IO_BASE + p (devices on ports
 * are mapped there; board_windows[] too)."
        DEFAULT_WINDOWS='    { "io", UAM_Z80_IO_BASE, 0x100 },   /* every I/O port (low byte decoded) */
'
        CPU_MODEL="    /* CPU model: a board-local copy of ember's uam_z80_${MODEL}_ref. Port decoding: most
     * systems decode the low byte of the port address (RECON: check the I/O decode logic).
     * IM 2 vectors and IM 0 opcodes come from the device joined to the hart's port
     * \"inta\" (irq-ack, uam/port.h; with none the bus reads 0xFF); a peripheral that
     * watches for RETI offers a notify port joined to \"reti\":
     *     uam_port_join_named(m, \"hart0:inta\", \"ctc:inta\");
     * One processor; one instruction is one tick. */
    uam_z80_config cpu_model = uam_z80_${MODEL}_ref;
    cpu_model.name = \"@BOARD@-cpu\";
    if ((st = uam_z80_configure(uam_machine_hart(m, 0), &cpu_model)) != UAM_OK)
        return st;
    uam_z80_set_io_decode(uam_machine_hart(m, 0), 0x00FF);
"
        DEVICE_NOTE="
     * Stock Z80 CTC (counter/timer, IM 2 vector, daisy chain): uam/dev/z80_ctc.h.";;
    xtensa|xtensaeb)
        model_of lx6 lx106 lx6 lx7
        ISA_HEADER="uam/isa/xtensa.h"; ISA_DESC="uam_isa_xtensa"; MAX_CPUS=4
        [[ $ISA == xtensaeb ]] && GDB_ENDIAN=big
        rv=0x40000400; [[ $MODEL == lx106 ]] && rv=0x40000080
        RAM_BASE="${RAM_BASE:-0x40000000}"; RAM_SIZE="${RAM_SIZE:-0x400000}"
        IMAGE_BASE="${IMAGE_BASE:-0x40000000}"; RESET_VEC="${RESET_VEC:-$rv}"; ENTRY="${ENTRY:-$RESET_VEC}"
        irq_cpu irq5 "interrupt 5: external, level 1, in every model's table"
        CPU_MODEL="$(byte_order "$GDB_ENDIAN")
    /* CPU model (RECON: the chip): a board-local copy of ember's uam_xtensa_$MODEL (the
     * options, interrupt table, vectors, VECBASE and reset vector of that core as its chip
     * configures it); every processor gets it, PRID 0xCDCD, then 0xABAB, 0xABAC, ... (the
     * ESP32's two cores answer 0xCDCD and 0xABAB). CCOUNT/CCOMPARE are the core's own.
     * RER/WER reach a device mapped in each processor's \"eri\" register space
     * (uam_hart_reg_space, the register at its own address). */
    uam_xtensa_config cpu_model = uam_xtensa_$MODEL;
    cpu_model.name = \"@BOARD@-cpu\";
    for (unsigned i = 0; i < ncpu; i++) {
        if ((st = uam_xtensa_configure(uam_machine_hart(m, i), &cpu_model)) != UAM_OK)
            return st;
        uam_xtensa_set_prid(uam_machine_hart(m, i), i == 0 ? 0xCDCDu : 0xABAAu + i);
    }
";;
    x86_64|x86-64|pc)
        ISA="x86_64"; no_model; ISA_HEADER="uam/isa/x86.h"; ISA_DESC="uam_isa_x86_64"
        BOARD_TPL="$TPL/board-pc.c.in"
        RAM_BASE="0x0"; RAM_SIZE="${RAM_SIZE:-0x20000000}"
        IMAGE_BASE="${IMAGE_BASE:-0x0}"; RESET_VEC="${RESET_VEC:-0xfffffff0}"
        irq_cpu intr
        # A PC master-aborts (all ones) and firmware depends on it (absent TPM, PCI MMIO,
        # SMRR-protected memory): for "fault" the board installs a master abort that also
        # logs each first access (emulation/master_abort_log.c, from templates/).
        UNKNOWN_DEFAULT="fault";;
    spu) die "--isa spu: no scaffold: an SPU has no device at an address, only channels. Start the board from ember's boards/spu_ref.c and docs/spu.md, in a project scaffolded for another ISA";;
    *) die "--isa: mips32be mips32le rv32 arm armeb x86_64 ppc avr avr32 pic pic32 mcs51 m6502 z80 xtensa xtensaeb (ember has no other ISA module)";;
esac
RAM_SIZE="${RAM_SIZE:-0x2000000}"
ENTRY="${ENTRY:-$IMAGE_BASE}"

DIR="${DIR:-${EMU_ROOT:-$HOME/emu}/$BOARD}"
mkdir -p "$DIR"; PROJ="$(cd "$DIR" && pwd)"
for f in emulation patches subprojects run.sh scripts meson.build tests; do
    [[ -e "$PROJ/$f" ]] && die "$PROJ/$f already exists; refusing to clobber an existing project"
done

# --- ember checkout + commit ---------------------------------------------------------
if [[ -n "$SRC" ]]; then
    SRC="$(cd "$SRC" && pwd)"; [[ -d "$SRC/.git" ]] || die "--ember-src is not a git checkout: $SRC"
    [[ -f "$SRC/include/uam/machine.h" ]] || die "$SRC does not look like ember (no include/uam/machine.h)"
    echo "$SRC" > "$PROJ/ember.src"
    UPSTREAM="$SRC"
    [[ -n "$COMMIT" ]] || COMMIT="$(git -C "$SRC" rev-parse HEAD)"
else
    if [[ -z "$UPSTREAM" ]]; then
        UPSTREAM="${EMBER_UPSTREAM:-}"
        [[ -z "$UPSTREAM" && -d "$HOME/ember/.git" ]] && UPSTREAM="$HOME/ember"
    fi
    [[ -n "$UPSTREAM" ]] || die "no ember source: pass --ember-src or --ember-upstream (or set EMBER_UPSTREAM)"
    [[ -d "$UPSTREAM" ]] && UPSTREAM="$(cd "$UPSTREAM" && pwd)"
    if [[ -z "$COMMIT" ]]; then
        # the pattern HEAD also matches refs/remotes/*/HEAD in a local clone: take HEAD itself
        COMMIT="$(git ls-remote "$UPSTREAM" HEAD | awk '$2 == "HEAD" {print $1; exit}')" || true
        [[ -n "$COMMIT" ]] || die "could not resolve HEAD of $UPSTREAM; pass --ember-commit"
    fi
fi
LATEST="$(if [[ -n "$SRC" ]]; then git -C "$SRC" rev-parse HEAD; else git ls-remote "$UPSTREAM" HEAD | awk '$2 == "HEAD" {print $1; exit}'; fi 2>/dev/null || true)"
if [[ -n "$LATEST" && "$COMMIT" != "$LATEST"* ]]; then
    echo "note: pinning $COMMIT, not the latest ember commit ${LATEST:0:12}; record why in README.md" >&2
fi
mkdir -p "$PROJ/emulation" "$PROJ/patches" "$PROJ/scripts" "$PROJ/tools" "$PROJ/subprojects" \
         "$PROJ/firmware" "$PROJ/tests"
touch "$PROJ/patches/.keep" "$PROJ/tools/.keep"
cat > "$PROJ/subprojects/ember.wrap" <<EOF
# The ember this project builds against: where it comes from, and the pin. scripts/repin.sh
# moves the revision; scripts/build-ember.sh puts it, plus patches/, in subprojects/ember.
[wrap-git]
url = $UPSTREAM
revision = $COMMIT

[provide]
uam = uam_dep
EOF
[[ -z "$SRC" ]] || ln -sfn "$SRC" "$PROJ/subprojects/ember"

# --- project-local copies of the helpers ---------------------------------------------
cp "$HERE"/_common.sh "$HERE"/build-ember.sh "$HERE"/rebuild.sh "$HERE"/regen-patches.sh \
   "$HERE"/repin.sh "$HERE"/check-layering.sh "$HERE"/log_summary.py "$HERE"/gdb_trace_calls.py "$PROJ/scripts/"
chmod +x "$PROJ"/scripts/*.sh "$PROJ"/scripts/*.py

subst() {  # template -> file
    sed -e "s|@BOARD@|$BOARD|g" -e "s|@CNAME@|$CNAME|g" -e "s|@GUARD@|$GUARD|g" \
        -e "s|@ISA_HEADER@|$ISA_HEADER|g" -e "s|@ISA_DESC@|$ISA_DESC|g" \
        -e "s|@RAM_BASE@|$RAM_BASE|g" -e "s|@RAM_SIZE@|$RAM_SIZE|g" \
        -e "s|@IMAGE_BASE@|$IMAGE_BASE|g" -e "s|@ENTRY@|$ENTRY|g" -e "s|@RESET_VEC@|$RESET_VEC|g" \
        -e "s|@MAX_CPUS@|$MAX_CPUS|g" -e "s|@DESC@|$BOARD firmware emulation ($ISA${MODEL:+, $MODEL})|g" \
        "$1" > "$2"
}
# The board: the per-ISA pieces go in first (they may hold @BOARD@), then the substitution.
TMPB="$(mktemp)"; trap 'rm -f "$TMPB"' EXIT
SNIP_INCLUDES="$INCLUDES" SNIP_HELPERS="$HELPERS" SNIP_CPU_MODEL="$CPU_MODEL" SNIP_MEMORY="$MEMORY" \
SNIP_PLATFORM="$PLATFORM" SNIP_DEFAULT_WINDOWS="$DEFAULT_WINDOWS" SNIP_MEM_NOTE="$MEM_NOTE" \
SNIP_MEM_DEFINES="$MEM_DEFINES" SNIP_DEVICE_NOTE="$DEVICE_NOTE" SNIP_RAM_MAP="$RAM_MAP" \
SNIP_IRQ_CONNECT="$IRQ_CONNECT" python3 - "$BOARD_TPL" "$TMPB" <<'EOF'
import os, sys
src, dst = sys.argv[1:3]
s = open(src).read()
for key in ("INCLUDES", "HELPERS", "CPU_MODEL", "MEMORY", "PLATFORM", "DEFAULT_WINDOWS",
            "MEM_NOTE", "MEM_DEFINES", "DEVICE_NOTE", "RAM_MAP", "IRQ_CONNECT"):
    v = os.environ.get("SNIP_" + key, "")
    tag = "@%s@" % key
    if key in ("INCLUDES", "RAM_MAP"):              # whole lines
        s = s.replace(tag + "\n", v.rstrip("\n") + "\n" if v else "")
    elif key in ("CPU_MODEL", "PLATFORM"):          # blocks, a blank line after them
        s = s.replace(tag + "\n", v.rstrip("\n") + "\n\n" if v else "")
    s = s.replace(tag, v)
open(dst, "w").write(s)
EOF
subst "$TMPB" "$PROJ/emulation/${CNAME}_board.c"
subst "$TPL/board.h.in" "$PROJ/emulation/${CNAME}_board.h"
subst "$TPL/main.c.in" "$PROJ/emulation/main.c"
subst "$TPL/meson.build.in" "$PROJ/meson.build"
EXTRA_SOURCES=""; IMAGE_VAR=IMAGE
if [[ "$ISA" == x86_64 ]]; then
    cp "$TPL/master_abort_log.c" "$TPL/master_abort_log.h" "$PROJ/emulation/"
    EXTRA_SOURCES="  'master_abort_log.c',   # logs each first access nothing answers (a PC master-aborts)\\n"
    IMAGE_VAR=FLASH
fi
sed -e "s|@CNAME@|$CNAME|g" -e "s|^@EXTRA_SOURCES@|$EXTRA_SOURCES|" "$TPL/emulation.meson.build.in" \
    > "$PROJ/emulation/meson.build"
sed -e "s|@IMAGE_VAR@|$IMAGE_VAR|g" "$TPL/tests.meson.build.in" > "$PROJ/tests/meson.build"
cp "$TPL/registered.sh" "$TPL/boot.sh" "$PROJ/tests/"
chmod +x "$PROJ/tests/registered.sh" "$PROJ/tests/boot.sh"
: > "$PROJ/tests/boot.expect"
cat > "$PROJ/firmware/README.md" <<EOF
# firmware/

The firmware images this board runs: inputs, never edited. For each image record where it
came from (vendor, version, how it was extracted) and its SHA-256. Commit an image only if
you may redistribute it; otherwise list it in \`.gitignore\` and say here how to obtain it.

| file | what | sha256 |
|---|---|---|
| \`firmware.bin\` | the image under emulation: \`tests/meson.build\` boots it; by hand, \`$IMAGE_VAR=firmware/firmware.bin ./run.sh\` | |

Data the firmware reads that is not part of the image (flash partitions, NVRAM,
calibration) is generated by a script under \`tools/\` into \`build/\`, never kept here.
EOF

# The images run.sh hands the board (literal text for the script below).
if [[ "$ISA" == x86_64 ]]; then
    RUN_USAGE='FLASH=bios.bin'
    RUN_IMAGES='IMG=()
[[ -n "${FLASH:-}" ]] && IMG+=(--image flash="$FLASH")   # boot flash (BIOS region) ending at 4 GiB
[[ -n "${CODE:-}" ]] && IMG+=(--image code="$CODE")      # or an OVMF-style split: code ...
[[ -n "${VARS:-}" ]] && IMG+=(--image vars="$VARS")      # ... and the variable store below it
[[ -n "${CMOS:-}" ]] && IMG+=(--image cmos="$CMOS")      # initial CMOS contents
[[ -n "${IMAGE:-}" ]] && IMG+=(--image os="$IMAGE")      # a raw stage in RAM, real mode
[[ ${#IMG[@]} -gt 0 ]] || { echo "run.sh: set FLASH=bios.bin, or CODE= and VARS=, or IMAGE=stage.bin" >&2; exit 2; }'
    RUN_IMAGE_ARGS='"${IMG[@]}"'
else
    RUN_USAGE='IMAGE=fw.bin'
    RUN_IMAGES='IMAGE="${IMAGE:?set IMAGE=/path/to/firmware (raw blob or ELF)}"'
    RUN_IMAGE_ARGS='--image os="$IMAGE"'
fi
cat > "$PROJ/run.sh" <<EOF
#!/usr/bin/env bash
# run.sh - launch the $BOARD emulation. Extra args go to the runner, e.g.
#   -n 200000000 (instruction budget)  --gdb 1234  --log-pc 0x...[,REG,...]  --break 0x... -d  --jit
#   -t mmio-summary  -t mmio --trace-mmio-range LO:HI  -t irq,sysreg,dma,console  --history 64
#   --trace-file build/trace.txt  (diagnostics: the skill's references/diagnostics.md)
#   --monitor unix:build/mon.sock --monitor-hold   (a live run you ask with
#     build/subprojects/ember/uam-mon build/mon.sock -c "stop; status; regs": references/monitor.md)
# Env: UNKNOWN_MMIO=zero|echo|fault|stop (stop: halt at the first unmodelled access, exit 131),
#      TRACE=exc (the default; TRACE= for none, TRACE=exc,mmio-summary ...)
# Console on stdout, diagnostics (catch-all logs, --trace exc, exit line, stats) on stderr:
#   $RUN_USAGE timeout -k 5 300 ./run.sh -n 200000000 > build/console.txt 2> build/emu.log < /dev/null
set -euo pipefail
ISA=$ISA
GDB_ENDIAN=$GDB_ENDIAN
PROJ="\$(cd "\$(dirname "\${BASH_SOURCE[0]}")" && pwd)"
RUN="\${EMU_BIN:-\$PROJ/build/$BOARD-run}"
$RUN_IMAGES

exec "\$RUN" -b $BOARD \\
    $RUN_IMAGE_ARGS \\
    --unknown-mmio "\${UNKNOWN_MMIO:-$UNKNOWN_DEFAULT}" \\
    --trace "\${TRACE-exc}" --stats \\
    "\$@"
# Grows with the board, e.g.:
#   --image flash="\$PROJ/build/flash.bin"        (a named image the board places itself)
#   -o key=value                                  (board options: uam_board_config_option)
#   --mmio-rule 0x18040010=fixed:0x1              (answer one register before it has a device;
#                                                  an x86 I/O port is at 0x10000000000 + port)
#   --nic lan=tap:tap0,pcap=build/lan.pcap        (ports named by the board)
#   --console string:'help\\r'                     (deterministic console input; ,after='> ' waits for
#                                                  the prompt; script:FILE for expect/send steps)
#   --watch p:0x80001000+4 / --guard ADDR+LEN:w   (log / stop on guest accesses to memory)
#   --dump-mem 0x80100000+256                     (hex-dump guest memory when the run stops)
#   --snapshot-at 0x... --save-snapshot build/booted.snap   then  --load-snapshot build/booted.snap
#                                                 (boot once; same board, options and rules)
#   --record build/session.log   then  --replay build/session.log < /dev/null
#                                                 (live console input typed once, replayed exactly:
#                                                  the skill's references/record-replay.md)
#   --input build/keys.txt  /  --audio digest  /  --video digest
#                                                 (scripted keys and pointer, the board's sound,
#                                                  its display, for a board whose devices or
#                                                  VGA presenter take them)
EOF
chmod +x "$PROJ/run.sh"

[[ -e "$PROJ/README.md" ]] || cat > "$PROJ/README.md" <<EOF
# $BOARD emulation

An ember board for \`$BOARD\` ($ISA). **No code here lives in the ember tree**: the
project links against ember's library, built from a pinned commit.

| path | what |
|---|---|
| \`RECON.md\` | recon fact sheet (input) |
| \`iter-XX.md\` | bring-up journal, one per iteration |
| \`meson.build\` | the build: ember as a subproject, \`build/$BOARD-run\` from the sources listed in \`emulation/meson.build\` |
| \`subprojects/ember.wrap\` | where ember comes from (\`url\`) and the pinned commit (\`revision\`); \`subprojects/ember/\` is the project's own clone (not committed) |
| \`emulation/\` | our C sources: \`${CNAME}_board.c\` (wiring only), one file per hardware component, \`main.c\`, and \`meson.build\` listing them |
| \`firmware/\` | the firmware images under emulation (inputs, never edited) |
| \`tests/\` | the board's checks (\`meson test -C build\`): the board is registered; the firmware boots to the lines in \`boot.expect\` |
| \`patches/\` | every change to ember itself, as \`git format-patch\` files applied as commits on the pin (normally empty) |
| \`scripts/\` | build-ember.sh, rebuild.sh, regen-patches.sh, repin.sh, check-layering.sh, log_summary.py, gdb_trace_calls.py |
| \`tools/\` | generators for data the firmware reads (flash, NVRAM, calibration) |
| \`run.sh\` | the runner invocation under construction |

## The ember pin
\`$COMMIT\` (\`revision\` in \`subprojects/ember.wrap\`): the latest ember commit when the
project was created. Move it to the latest with \`scripts/repin.sh\` (it rebases patches/
onto the new commit), and note each move here.

## Build (meson and ninja)
    scripts/build-ember.sh    # full: subprojects/ember reset to the pin -> patches/ as commits -> meson setup build -> build/$BOARD-run
    scripts/rebuild.sh        # fast: after editing emulation/ files (a new file: add it to emulation/meson.build)
    meson test -C build       # the checks in tests/
    scripts/regen-patches.sh  # after committing a change to ember in subprojects/ember: export it to patches/
    scripts/repin.sh          # move to the latest ember commit, carrying patches/ along
## Run
    IMAGE=/path/to/firmware timeout -k 5 300 ./run.sh -n 200000000 > build/console.txt 2> build/emu.log < /dev/null
    python3 scripts/log_summary.py build/emu.log
## Diagnose (all off by default; see run.sh's header)
    UNKNOWN_MMIO=stop ./run.sh -n 200000000 --history 32 -d ...   # stop at the next unmodelled register
    ./run.sh -n 200000000 -t mmio-summary,exc ...                  # registers used / polled; exceptions
    ./run.sh -n 200000000 -t mmio --trace-mmio-range LO:HI --trace-file build/dev.txt ...
EOF

if [[ -n "$RECON" ]]; then
    [[ -f "$RECON" ]] || die "recon report not found: $RECON"
    [[ "$(cd "$(dirname "$RECON")" && pwd)/$(basename "$RECON")" == "$PROJ/RECON.md" ]] || cp -n "$RECON" "$PROJ/RECON.md"
fi

touch "$PROJ/.gitignore"
for pat in build/ subprojects/ember subprojects/packagecache/ .repin-target '*.log' __pycache__/; do
    grep -qxF "$pat" "$PROJ/.gitignore" || echo "$pat" >> "$PROJ/.gitignore"
done
if ! git -C "$PROJ" rev-parse --git-dir >/dev/null 2>&1; then
    git -C "$PROJ" init -q
fi
echo "== scaffolded $PROJ (board '$BOARD', $ISA, ember ${COMMIT:0:12}) =="
echo "next: fill BOARD_* constants and board_windows[] in emulation/${CNAME}_board.c from RECON.md,"
echo "      put the image in firmware/ (firmware/README.md), then scripts/build-ember.sh"
