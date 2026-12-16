/*
 * x86_64_ref.c - "x86_64-ref": the x86-64 reference board.
 *
 * A PC made only of ember's generic components and only of what every x86-64
 * PC has: the PC/AT core devices, the APICs, PCI configuration and a boot
 * flash. It is an example and a starting point, not a model of any board. It
 * has no chipset (memory-controller registers, SMRAM control, ACPI and SMI
 * logic) and no optional peripherals (storage, display, printer): a board adds
 * those out of tree, building on these components or on this board
 * (uam_machine_find_device finds its parts after its build has run).
 *
 * Memory map:
 *   0x00000000 - low_top        RAM (up to 2 GiB below 4 GiB)
 *   0x100000000 -               the rest of RAM
 *   0xFEC00000                  I/O APIC
 *   0xFED00000                  HPET
 *   0xFEE00000                  local APIC (relocatable via IA32_APIC_BASE)
 *   4 GiB - flash size - 4 GiB  boot flash (CFI): image "flash"
 * I/O ports (the aperture at UAM_X86_PIO_BASE):
 *   0x20/0xA0/0x4D0 8259 + ELCR, 0x40-0x43/0x61 8254, 0x60/0x64 8042 PS/2,
 *   0x70-0x73 RTC/CMOS,
 *   0x00-0x0F/0xC0-0xDF/0x81-0x8F 8237 DMA controllers and page registers,
 *   0x80 POST codes, 0x92 system control A (and, with the 8042's output
 *   port, the A20 gate), 0x3F8 COM1, 0xCF8-0xCFF PCI configuration,
 *   0x700 test finisher, the rest RAZ/WI.
 * PCI bus 0: empty.
 * Memory no device claims reads as all ones (master abort).
 * Interrupts: ISA IRQs go to the 8259 and to the I/O APIC (IRQ 0 on pin 2);
 * the 8259 feeds the local APIC's LINT0; the local APIC drives the processor.
 * PCI INTx of slot S, pin P (0 = INTA) arrives on I/O APIC pin
 * 16 + (S + P) mod 4; MSI writes are interrupt messages to the local APIC.
 * The board draws them with wires (uam/wire.h): a fan-out "isa<n>" for each ISA
 * IRQ n it uses (into pic:in<n> and the I/O APIC pin), a wired-OR "isa0-or" and
 * "isa8-or" where the HPET's legacy outputs share IRQ 0 and 8 with the 8254 and
 * the RTC, a wired-OR "gsi<n>" in front of each I/O APIC pin n (the ISA line, the
 * HPET route and the PCI line on it), a wired-OR "smi<i>" in front of processor
 * i's SMI# (its local APIC's SMI messages), and a fan-out "a20m" from the A20
 * gate to every processor. A board built on this one wires its own sources into
 * the "gsi<n>" and "smi<i>" ORs; the reset lines of the 8042 and port 92 go to
 * the machine's "reset:system".
 *
 * Virtual time: one tick (instruction) is one nanosecond. The local APIC
 * timer counts at `apic-hz` (option, default 1 GHz); the TSC counts virtual
 * ticks, and the APIC also offers x2APIC mode and the TSC-deadline timer.
 *
 * Without a flash image the board runs a flat image loaded into RAM
 * (--raw-base 0 --entry 0), entered in real mode.
 *
 * Options:
 *   -o cpus=N          processors (default 1; up to 64): one local APIC each
 *                      (APIC ID = index), the others wait for a startup IPI
 *   -o apic-hz=HZ      local APIC timer input clock
 *   -o smm-map=MAP     SMRAM save-state map: intel64 (default) or amd64
 *                      (uam_x86_set_smm_map), for the SMM handler's vendor;
 *                      amd64 also brings AMD's SMM_ADDR/SMM_MASK/HWCR.SMMLOCK
 *   -o smm-code-chk=1  offer Intel's SMM code-access check
 *                      (UAM_X86_FEAT_SMM_CODE_CHK; the firmware enables it)
 *   -o smm-blocked=1   offer Intel's MSR_SMM_BLOCKED/MSR_SMM_DELAYED
 *                      (UAM_X86_FEAT_SMM_BLOCKED; all processors are one package)
 *   -o smm-confine=1   SMM code-fetch confinement (uam_x86_set_smm_confine):
 *                      an SMM fetch outside SMRAM is a machine check
 *   -o persist=1       write flash programs/erases back to the image file
 *
 * --image bios=PATH is a legacy BIOS ROM (up to 1 MiB): it ends at 4 GiB, and
 * its last 128 KiB (all of it if smaller) also appear just below 1 MiB, the
 * way PC chipsets decode the boot ROM; execution starts at the reset vector.
 *
 * The board places and records; the caller seals the world, which maps the devices,
 * connects the lines and resets the machine (uam/world.h). A device's region takes the
 * device's name (the 8259's three register blocks are all "pic").
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/boards.h"
#include "uam/dev/apic.h"
#include "uam/dev/cfi_flash.h"
#include "uam/dev/hpet.h"
#include "uam/dev/i8042.h"
#include "uam/dev/i8237.h"
#include "uam/dev/i8254.h"
#include "uam/dev/i8259.h"
#include "uam/dev/mc146818.h"
#include "uam/dev/pc_misc.h"
#include "uam/dev/pci.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/unimp.h"
#include "uam/dev/unknown_mmio.h"
#include "uam/isa/x86.h"
#include "uam/loader.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#define TICK_HZ        UINT64_C(1000000000)
#define DEFAULT_RAM    (UINT64_C(512) << 20)
#define LOW_RAM_MAX    UINT64_C(0x80000000)
#define HIGH_RAM_BASE  UINT64_C(0x100000000)
#define LAPIC_BASE     UINT64_C(0xFEE00000)
#define IOAPIC_BASE    UINT64_C(0xFEC00000)
#define HPET_BASE      UINT64_C(0xFED00000)
#define FLASH_BLOCK    UINT64_C(0x1000)
#define RTC_EPOCH      UINT64_C(1767225600)   /* 2026-01-01 00:00:00 UTC */

#define MAX_CPUS 64

typedef struct ref_board ref_board;
/* A processor's side of the board: the platform hooks' context, and the register view
 * its IA32_APIC_BASE writes reach (mapped in its "msr" space). */
typedef struct ref_cpu {
    uam_device apic_base;
    ref_board *b;
    unsigned   i;
} ref_cpu;

struct ref_board {
    uam_machine *m;
    unsigned     ncpu;
    uam_device  *lapic[MAX_CPUS];
    ref_cpu      pcpu[MAX_CPUS];
    char         lapic_name[MAX_CPUS][12];
    uam_region  *lapic_region;   /* the register page's region ("lapic"), looked up when
                                  * first moved */
};

static uint64_t pio(uint64_t port) { return UAM_X86_PIO_BASE + port; }

/* ---- the processor's APIC base ------------------------------------------- */

/* IA32_APIC_BASE, as the processor took it: move the register page, enable this APIC. */
static uam_status apic_base_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)off; (void)size;
    ref_cpu *c = UAM_CONTAINER_OF(d, ref_cpu, apic_base);
    ref_board *b = c->b;
    uam_device *lapic = b->lapic[c->i];
    bool en = (val >> 11) & 1, x2 = (val >> 10) & 1;
    uam_space *space = uam_machine_space(b->m);
    if (!b->lapic_region)
        b->lapic_region = uam_space_region(space, "lapic");
    uam_space_region_move(space, b->lapic_region, val & 0xFFFFFFFFFF000ull);
    if (b->ncpu == 1)
        uam_space_region_enable(space, b->lapic_region, en && !x2);
    uam_lapic_set_enabled(lapic, en);
    uam_lapic_set_x2apic(lapic, x2);
    return UAM_OK;
}

static uam_status apic_base_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_ERR_INVALID;   /* the processor answers reads itself */
}

static const uam_device_ops apic_base_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "x86_64-ref,apic-base",
               .flags = UAM_BRICK_STATELESS },
    .impl_min = 8, .impl_max = 8, .read = apic_base_read, .write = apic_base_write,
};

/* Processor i's MSRs: its APIC's x2APIC registers and IA32_TSC_DEADLINE, and what a
 * write of IA32_APIC_BASE does to the platform. */
static uam_status map_msrs(ref_board *b, unsigned i)
{
    uam_space *msr = uam_hart_reg_space(uam_machine_hart(b->m, i), "msr");
    ref_cpu *c = &b->pcpu[i];
    if (!msr)
        return UAM_ERR_INVALID;
    uam_device_init(&c->apic_base, &apic_base_ops, b->lapic_name[i]);
    uam_status st = uam_space_map_device(msr, uam_lapic_x2apic_msrs(b->lapic[i]),
                                         8 * UAM_LAPIC_X2APIC_MSR, 8 * UAM_LAPIC_X2APIC_MSRS,
                                         &(uam_map_attrs){ .name = "x2apic" });
    if (st == UAM_OK)
        st = uam_space_map_device(msr, uam_lapic_tsc_deadline_msr(b->lapic[i]),
                                  8 * UAM_LAPIC_TSC_DEADLINE_MSR, 8,
                                  &(uam_map_attrs){ .name = "tsc-deadline" });
    if (st == UAM_OK)
        st = uam_space_map_device(msr, &c->apic_base, 8 * 0x1B, 8,
                                  &(uam_map_attrs){ .name = "apic-base" });
    return st;
}

/* A name from a pattern and a number: the number in place of the pattern's "%u", if it has
 * one. */
static void fill(char *buf, size_t size, const char *pat, unsigned n)
{
    const char *p = strstr(pat, "%u");
    if (p)
        snprintf(buf, size, "%.*s%u%s", (int)(p - pat), pat, n, p + 2);
    else
        snprintf(buf, size, "%s", pat);
}

/* A wire between the ends at two paths, each a pattern and its number (fill). */
static uam_status wire(uam_machine *m, const char *out, unsigned o, const char *in, unsigned i)
{
    char a[48], b[48];
    fill(a, sizeof(a), out, o);
    fill(b, sizeof(b), in, i);
    return uam_wire_named(m, a, b);
}

/* A wire brick the board places (NULL: its placing failed, logged). */
static uam_status placed(const uam_brick *b)
{
    return b ? UAM_OK : UAM_ERR_INVALID;
}

/* ISA IRQ n's fan-out "isa<n>", fed from `from` (a path), to the 8259's input n and to
 * the wired-OR of its I/O APIC pin (IRQ 0 on pin 2). */
static uam_status isa_line(uam_machine *m, unsigned n, const char *from)
{
    char name[16];
    snprintf(name, sizeof(name), "isa%u", n);
    uam_status st;
    if ((st = placed(uam_wire_fanout(m, name))) != UAM_OK
        || (st = wire(m, from, 0, "isa%u:in", n)) != UAM_OK
        || (st = wire(m, "isa%u:out", n, "pic:in%u", n)) != UAM_OK)
        return st;
    return wire(m, "isa%u:out", n, "gsi%u:in", n == 0 ? 2 : n);
}

/* ISA IRQ n shared by two sources (the HPET's legacy replacement): the wired-OR
 * "isa<n>-or" into the line's fan-out. */
static uam_status isa_shared(uam_machine *m, unsigned n, const char *a, const char *b)
{
    char name[16], out[24];
    snprintf(name, sizeof(name), "isa%u-or", n);
    snprintf(out, sizeof(out), "%s:out", name);
    uam_status st;
    if ((st = placed(uam_wire_or(m, name))) != UAM_OK
        || (st = wire(m, a, 0, "isa%u-or:in", n)) != UAM_OK
        || (st = wire(m, b, 0, "isa%u-or:in", n)) != UAM_OK)
        return st;
    return isa_line(m, n, out);
}

static void board_fini(uam_machine *m)
{
    free(uam_machine_board_data(m));
    uam_machine_set_board_data(m, NULL, NULL);
}

/* ---- construction -------------------------------------------------------- */

/* A device the machine has created (NULL: its create function failed, logged). */
static uam_status made(const uam_device *d)
{
    return d ? UAM_OK : UAM_ERR_INVALID;
}

/* A device's ports, as region `name` (a device with several port ranges names each). */
static uam_status map_io(uam_machine *m, const char *name, uint64_t port, uint64_t size,
                         uam_device *d)
{
    return uam_space_map_device(uam_machine_space(m), d, pio(port), size,
                                &(uam_map_attrs){ .name = name });
}

/* Boot flash ending at 4 GiB: image "flash". */
static uam_status map_flash(uam_machine *m, const uam_board_config *cfg)
{
    const char *path = uam_board_config_image(cfg, "flash");
    if (!path)
        return UAM_OK;
    uint8_t *data;
    size_t len;
    uam_status st = uam_load_file(path, &data, &len);
    if (st != UAM_OK)
        return st;
    uint64_t size = (len + FLASH_BLOCK - 1) & ~(FLASH_BLOCK - 1);
    if (!size || size > (UINT64_C(16) << 20)) {
        free(data);
        uam_log(UAM_LOG_ERROR, "x86_64-ref", "%s: flash image size %zu not supported", path, len);
        return UAM_ERR_INVALID;
    }
    uam_device *f = uam_cfi_flash_create(m, "flash", uam_machine_space(m),
                                         UINT64_C(0x100000000) - size, size, FLASH_BLOCK, data, len);
    free(data);
    if (!f)
        return UAM_ERR_INVALID;
    const char *persist = uam_board_config_option(cfg, "persist");
    if (persist && strcmp(persist, "0") != 0) {
        st = uam_cfi_flash_set_backing_file(f, path);
        if (st != UAM_OK)
            return st;
        char what[512];
        snprintf(what, sizeof(what), "flash image %s is written back to its file (-o persist)",
                 path);
        return uam_machine_note_unrestorable(m, what, "drop -o persist");
    }
    return UAM_OK;
}

/* A legacy BIOS ROM: ending at 4 GiB, its last 128 KiB also below 1 MiB. */
static uam_status map_bios(uam_machine *m, const char *path)
{
    uint8_t *data;
    size_t len;
    uam_status st = uam_load_file(path, &data, &len);
    if (st != UAM_OK)
        return st;
    if (len < 0x10000 || len > 0x100000 || (len & 0xFFF)) {
        free(data);
        uam_log(UAM_LOG_ERROR, "x86_64-ref", "%s: a BIOS image is 64 KiB to 1 MiB in 4 KiB steps", path);
        return UAM_ERR_INVALID;
    }
    uint64_t base = UINT64_C(0x100000000) - len;
    uam_space *space = uam_machine_space(m);
    st = uam_space_map_rom(space, "bios", base, len, data, len);
    free(data);
    if (st != UAM_OK)
        return st;
    uint64_t low = len < 0x20000 ? len : 0x20000;
    return uam_space_map_alias(space, "bios-low", 0x100000 - low, low, uam_space_region(space, "bios"),
                               len - low, &(uam_map_attrs){ .prio = 1 });
}

/* CMOS memory-size bytes of the PC/AT layout (base and extended memory). */
static void cmos_memory(uam_device *rtc, uint64_t low)
{
    uint64_t ext_kb = low > (1u << 20) ? (low - (1u << 20)) >> 10 : 0;
    if (ext_kb > 0xFFFF) ext_kb = 0xFFFF;
    uam_mc146818_nvram_set(rtc, 0x15, 0x80);   /* 640 KiB base memory */
    uam_mc146818_nvram_set(rtc, 0x16, 0x02);
    uam_mc146818_nvram_set(rtc, 0x17, (uint8_t)ext_kb);
    uam_mc146818_nvram_set(rtc, 0x18, (uint8_t)(ext_kb >> 8));
    uam_mc146818_nvram_set(rtc, 0x30, (uint8_t)ext_kb);
    uam_mc146818_nvram_set(rtc, 0x31, (uint8_t)(ext_kb >> 8));
}

static uam_status x86_ref_build(uam_world *w, const uam_board_config *cfg)
{
    const char *ncpu = uam_board_config_option(cfg, "cpus");
    unsigned n = ncpu ? (unsigned)strtoul(ncpu, NULL, 0) : 1;
    if (n < 1 || n > MAX_CPUS)
        return UAM_ERR_INVALID;
    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_x86_64, n);
    if (st != UAM_OK)
        return st;
    /* One tick is a nanosecond: the rate every timer device converts with. */
    if ((st = uam_clock_set_hz(uam_machine_clock(m), TICK_HZ)) != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "x86_64-ref");
    uam_machine_set_reset_pc(m, 0xFFFFFFF0ull);

    ref_board *b = calloc(1, sizeof(*b));
    if (!b)
        return UAM_ERR_NOMEM;
    b->m = m;
    b->ncpu = n;
    uam_machine_set_board_data(m, b, board_fini);

    /* RAM */
    uint64_t ram = cfg->ram_size ? cfg->ram_size : DEFAULT_RAM;
    uint64_t low = ram < LOW_RAM_MAX ? ram : LOW_RAM_MAX, high = ram - low;
    uam_space *space = uam_machine_space(m);
    if ((st = uam_space_map_ram(space, "ram", 0, low)) != UAM_OK)
        return st;
    if (high && (st = uam_space_map_ram(space, "ram-high", HIGH_RAM_BASE, high)) != UAM_OK)
        return st;

    /* the port space: a catch-all under the real devices */
    uam_device *iowin = uam_unimp_create(m, "io", UAM_X86_PIO_BASE);
    if ((st = made(iowin)) != UAM_OK ||
        (st = uam_space_map_device(space, iowin, UAM_X86_PIO_BASE, UAM_X86_PIO_SIZE,
                                   &(uam_map_attrs){ .prio = UAM_PRIO_BACKGROUND })) != UAM_OK)
        return st;

    if ((st = map_flash(m, cfg)) != UAM_OK)
        return st;
    const char *bios = uam_board_config_image(cfg, "bios");
    if (bios && (st = map_bios(m, bios)) != UAM_OK)
        return st;

    /* interrupt controllers */
    uam_device *pic = uam_i8259_create(m, "pic");
    const char *ahz = uam_board_config_option(cfg, "apic-hz");
    uint64_t apic_hz = ahz ? strtoull(ahz, NULL, 0) : 1000000000u;
    uam_device *ioapic = uam_ioapic_create(m, "ioapic", (uint8_t)b->ncpu);
    uam_apic_bus *abus = uam_apic_bus_create(m, "apic-bus");
    if ((st = made(pic)) != UAM_OK || (st = made(ioapic)) != UAM_OK ||
        (st = made(abus ? uam_apic_bus_device(abus) : NULL)) != UAM_OK)
        return st;
    /* one local APIC per processor (APIC ID = processor index), on one bus */
    for (unsigned i = 0; i < b->ncpu; i++) {
        uam_hart *hart = uam_machine_hart(m, i);
        snprintf(b->lapic_name[i], sizeof(b->lapic_name[i]), i ? "lapic%u" : "lapic", i);
        uam_device *l = uam_lapic_create(m, b->lapic_name[i], apic_hz, (uint8_t)i);
        if ((st = made(l)) != UAM_OK || (st = uam_apic_bus_add(abus, l)) != UAM_OK)
            return st;
        b->lapic[i] = l;
        b->pcpu[i] = (ref_cpu){ .b = b, .i = i };
        /* the processor acknowledges at its APIC, which starts it (startup IPIs), reads
         * its TSC and broadcasts EOIs to the I/O APIC */
        uam_brick *lb = &l->brick, *hb = uam_hart_brick(hart);
        if ((st = uam_port_join(uam_port_of(hb, "inta"), uam_port_of(lb, "inta"))) != UAM_OK
            || (st = uam_port_join(uam_port_of(lb, "startup"), uam_port_of(hb, "sipi"))) != UAM_OK
            || (st = uam_port_join(uam_port_of(lb, "tsc"), uam_port_of(hb, "tsc"))) != UAM_OK
            || (st = uam_port_join(uam_port_of(lb, "eoi"), uam_port_of(&ioapic->brick, "eoi"))) != UAM_OK)
            return st;
        /* its outputs to the processor's pins, SMI messages through the wired-OR "smi<i>" */
        char smi[16];
        snprintf(smi, sizeof(smi), "smi%u", i);
        uam_brick *smi_or = uam_wire_or(m, smi);
        if ((st = uam_wire(uam_line_of(lb, "intr"), uam_line_of(hb, "intr"))) != UAM_OK
            || (st = uam_wire(uam_line_of(lb, "nmi"), uam_line_of(hb, "nmi"))) != UAM_OK
            || (st = placed(smi_or)) != UAM_OK
            || (st = uam_wire(uam_line_of(lb, "smi"), uam_line_of(smi_or, "in"))) != UAM_OK
            || (st = uam_wire(uam_line_of(smi_or, "out"), uam_line_of(hb, "smi"))) != UAM_OK
            || (st = uam_wire(uam_line_of(lb, "init"), uam_line_of(hb, "init"))) != UAM_OK)
            return st;
    }
    /* every processor sees its own APIC at the register page */
    uam_device *lwin = b->ncpu == 1 ? b->lapic[0]
                     : uam_lapic_window_create(m, "lapic-window", b->lapic, b->ncpu);
    if (b->ncpu > 1 && (st = made(lwin)) != UAM_OK)
        return st;
    if ((st = map_io(m, "pic-master", 0x20, 2, uam_i8259_master(pic))) != UAM_OK ||
        (st = map_io(m, "pic-slave", 0xA0, 2, uam_i8259_slave(pic))) != UAM_OK ||
        (st = map_io(m, "elcr", 0x4D0, 2, uam_i8259_elcr(pic))) != UAM_OK ||
        (st = uam_space_map_device(space, lwin, LAPIC_BASE, UAM_LAPIC_SIZE,
                                   &(uam_map_attrs){ .name = "lapic" })) != UAM_OK ||
        (st = uam_space_map_device(space, ioapic, IOAPIC_BASE, UAM_IOAPIC_SIZE, NULL)) != UAM_OK)
        return st;
    /* the 8259 is wired to the bootstrap processor's LINT0; each I/O APIC pin is fed
     * through a wired-OR */
    if ((st = uam_wire_named(m, "pic:intr", "lapic:lint0")) != UAM_OK)
        return st;
    for (unsigned p = 0; p < UAM_IOAPIC_PINS; p++) {
        char gsi[16];
        snprintf(gsi, sizeof(gsi), "gsi%u", p);
        if ((st = placed(uam_wire_or(m, gsi))) != UAM_OK
            || (st = wire(m, "gsi%u:out", p, "ioapic:in%u", p)) != UAM_OK)
            return st;
    }
    /* ExtINT and pass-through: the bootstrap processor's APIC acknowledges at the 8259 */
    if ((st = uam_port_join_named(m, "lapic:extint", "pic:inta")) != UAM_OK)
        return st;
    /* the I/O APIC's messages go over the APIC bus */
    if ((st = uam_port_join(uam_port_of(&ioapic->brick, "msg"),
                            uam_port_of(&uam_apic_bus_device(abus)->brick, "msg"))) != UAM_OK)
        return st;

    /* timers, RTC/CMOS */
    uam_device *pit = uam_i8254_create(m, "pit");
    uam_device *rtc = uam_mc146818_create(m, "rtc", RTC_EPOCH);
    if ((st = made(pit)) != UAM_OK || (st = made(rtc)) != UAM_OK)
        return st;
    if ((st = map_io(m, "pit", 0x40, 4, uam_i8254_ports(pit))) != UAM_OK ||
        (st = map_io(m, "port61", 0x61, 1, uam_i8254_port61(pit))) != UAM_OK ||
        (st = map_io(m, "rtc", 0x70, 2, uam_mc146818_bank0(rtc))) != UAM_OK ||
        (st = map_io(m, "rtc-bank1", 0x72, 2, uam_mc146818_bank1(rtc))) != UAM_OK)
        return st;
    cmos_memory(rtc, low);

    /* HPET: comparators route to any I/O APIC pin, or replace IRQ 0/8, which the 8254
     * and the RTC drive too */
    uam_device *hpet = uam_hpet_create(m, "hpet");
    if ((st = made(hpet)) != UAM_OK ||
        (st = uam_space_map_device(space, hpet, HPET_BASE, UAM_HPET_SIZE, NULL)) != UAM_OK)
        return st;
    if ((st = isa_shared(m, 0, "pit:irq", "hpet:legacy-irq0")) != UAM_OK ||
        (st = isa_shared(m, 8, "rtc:irq", "hpet:legacy-irq8")) != UAM_OK)
        return st;
    for (unsigned p = 0; p < UAM_IOAPIC_PINS; p++)
        if ((st = wire(m, "hpet:route%u", p, "gsi%u:in", p)) != UAM_OK)
            return st;

    /* PS/2 controller */
    uam_device *kbc = uam_i8042_create(m, "i8042");
    if ((st = made(kbc)) != UAM_OK ||
        (st = map_io(m, "kbc-data", 0x60, 1, uam_i8042_data(kbc))) != UAM_OK ||
        (st = map_io(m, "kbc-cmd", 0x64, 1, uam_i8042_cmd(kbc))) != UAM_OK)
        return st;
    if ((st = isa_line(m, 1, "i8042:kbd")) != UAM_OK ||
        (st = isa_line(m, 12, "i8042:aux")) != UAM_OK ||
        (st = placed(uam_machine_resets(m))) != UAM_OK ||
        (st = uam_wire_named(m, "i8042:reset", "reset:system")) != UAM_OK)
        return st;

    /* COM1 */
    uam_device *uart = uam_uart16550_create(m, "com1", cfg->console);
    if ((st = made(uart)) != UAM_OK || (st = map_io(m, "com1", 0x3F8, 8, uart)) != UAM_OK ||
        (st = isa_line(m, 4, "com1:irq")) != UAM_OK ||
        (st = uam_board_add_uart_input(m, "com1", uart)) != UAM_OK)
        return st;

    /* PCI configuration space: an empty bus 0 behind 0xCF8/0xCFC */
    uam_pci_bus *pci = uam_pci_bus_create(m, "pci", space, UAM_X86_PIO_BASE);
    if (!pci)
        return UAM_ERR_INVALID;
    if ((st = map_io(m, "pci-cfg", 0xCF8, 8, uam_pci_cam(pci))) != UAM_OK)
        return st;
    /* the bus's lines INTA-D (the swizzle is the bus's) onto pins 16-19 */
    static const char *const intx[4] = { "pci:inta", "pci:intb", "pci:intc", "pci:intd" };
    for (unsigned k = 0; k < 4; k++)
        if ((st = wire(m, intx[k], 0, "gsi%u:in", 16 + k)) != UAM_OK)
            return st;
    /* MSI writes go to the APIC bus */
    if ((st = uam_port_join(uam_port_of(&uam_pci_cam(pci)->brick, "msi"),
                            uam_port_of(&uam_apic_bus_device(abus)->brick, "msi"))) != UAM_OK)
        return st;

    /* the 8237 DMA controllers */
    uam_device *dma = uam_i8237_create(m, "dma", space);
    if ((st = made(dma)) != UAM_OK ||
        (st = map_io(m, "dma1", 0x00, 16, uam_i8237_dma1(dma))) != UAM_OK ||
        (st = map_io(m, "dma2", 0xC0, 32, uam_i8237_dma2(dma))) != UAM_OK ||
        (st = map_io(m, "dma-page", 0x81, 15, uam_i8237_page(dma))) != UAM_OK)
        return st;

    /* small platform registers */
    uam_device *sysctl = uam_pc_sysctl_create(m, "sysctl");
    uam_device *post = uam_postcode_create(m, "post");
    uam_device *test = uam_test_finisher_create(m, "test");
    if ((st = made(sysctl)) != UAM_OK || (st = made(post)) != UAM_OK || (st = made(test)) != UAM_OK)
        return st;
    if ((st = map_io(m, "sysctl", 0x92, 1, sysctl)) != UAM_OK ||
        (st = map_io(m, "post", 0x80, 1, post)) != UAM_OK ||
        (st = map_io(m, "test", 0x700, 0x10, test)) != UAM_OK ||
        (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                            uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK)
        return st;
    if ((st = uam_wire_named(m, "sysctl:reset", "reset:system")) != UAM_OK)
        return st;
    /* A20: enabled by the 8042's output port or by port 0x92; A20M# to every processor */
    uam_device *a20 = uam_a20_gate_create(m, "a20");
    if ((st = made(a20)) != UAM_OK ||
        (st = uam_wire_named(m, "i8042:a20", "a20:in0")) != UAM_OK ||
        (st = uam_wire_named(m, "sysctl:a20", "a20:in1")) != UAM_OK ||
        (st = placed(uam_wire_fanout(m, "a20m"))) != UAM_OK ||
        (st = uam_wire_named(m, "a20:a20m", "a20m:in")) != UAM_OK)
        return st;
    for (unsigned i = 0; i < b->ncpu; i++)
        if ((st = wire(m, "a20m:out", 0, "hart%u:a20m", i)) != UAM_OK)
            return st;

    /* each processor's view of the platform; its APIC offers x2APIC mode and
     * the TSC-deadline timer */
    const char *smap = uam_board_config_option(cfg, "smm-map");
    uam_x86_smm_map smm_map = UAM_X86_SMM_MAP_INTEL64;
    if (smap && !strcmp(smap, "amd64"))
        smm_map = UAM_X86_SMM_MAP_AMD64;
    else if (smap && strcmp(smap, "intel64")) {
        uam_log(UAM_LOG_ERROR, "x86_64-ref", "smm-map must be intel64 or amd64, not '%s'", smap);
        return UAM_ERR_INVALID;
    }
    const char *chk = uam_board_config_option(cfg, "smm-code-chk");
    const char *confine = uam_board_config_option(cfg, "smm-confine");
    bool smm_code_chk = chk && strcmp(chk, "0") != 0;
    bool smm_confine = confine && strcmp(confine, "0") != 0;
    const char *blocked = uam_board_config_option(cfg, "smm-blocked");
    bool smm_blocked = blocked && strcmp(blocked, "0") != 0;
    uam_hart *pkg[MAX_CPUS];   /* every processor in one package */
    for (unsigned i = 0; i < b->ncpu; i++) {
        uam_hart *hart = uam_machine_hart(m, i);
        pkg[i] = hart;
        if ((st = map_msrs(b, i)) != UAM_OK)
            return st;
        uam_x86_cpuid_info id;
        uam_x86_get_cpuid(hart, &id);
        id.features |= UAM_X86_FEAT_X2APIC | UAM_X86_FEAT_TSC_DEADLINE |
                       (smm_code_chk ? UAM_X86_FEAT_SMM_CODE_CHK : 0) |
                       (smm_blocked ? UAM_X86_FEAT_SMM_BLOCKED : 0);
        id.logical_cpus = b->ncpu;
        id.initial_apic_id = i;
        uam_x86_set_cpuid(hart, &id);
        uam_x86_set_smm_map(hart, smm_map);
        uam_x86_set_smm_confine(hart, smm_confine);
    }
    if ((st = uam_x86_set_package(pkg, b->ncpu)) != UAM_OK)
        return st;

    /* Unclaimed accesses master-abort (all ones), as on a PC, unless the user
     * asked for the zero/echo policies. */
    uam_device *um = cfg->unknown_mmio == UAM_UNKNOWN_FAULT
        ? uam_master_abort_create(m, "master-abort")
        : uam_unknown_mmio_create(m, "unknown-mmio", cfg->unknown_mmio == UAM_UNKNOWN_ECHO
                                                         ? UAM_UNKNOWN_POLICY_ECHO
                                                         : UAM_UNKNOWN_POLICY_ZERO);
    if ((st = made(um)) != UAM_OK)
        return st;
    if (cfg->unknown_mmio == UAM_UNKNOWN_FAULT) {
        uam_master_abort_name_window(um, UAM_X86_PIO_BASE, UAM_X86_PIO_SIZE, "I/O port", true);
        uam_master_abort_name_window(um, UAM_X86_SMRR_SINK, UINT64_C(1) << 32,
                                     "SMRAM (SMRR/TSeg) outside SMM", false);
        uam_master_abort_name_window(um, UAM_X86_SMM_VIEW, UINT64_C(1) << 32,
                                     "SMM view (no SMRAM mapped)", false);
    }
    return uam_space_set_unmapped(space, um);
}

/* The board, and -o clock=insn|unit on its harts (boards.h). */
static uam_status x86_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = x86_ref_build(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_x86_64_ref = {
    .name = "x86_64-ref",
    .description = "x86-64 PC of generic components: 8259/8254/RTC, APICs, PCI config, CFI flash",
    .build = x86_ref_build_clocked,
};
