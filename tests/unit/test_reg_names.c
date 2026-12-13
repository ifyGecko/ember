/*
 * test_reg_names.c - The names-only register tables of the hand-written device families
 * (uam/regs.h, UAM_REGS_DESCRIBE; REDESIGN 17.10, decision 5).
 *
 * Each family is created as a board creates it and its views are mapped as the pins map
 * them. For every view: the device has the `regs` op and gives a names-only table; the
 * table passes the library's checks (uam_reg_device_init, as a table device's would);
 * every instance of every named register lies inside the view's region; and the device's
 * access ops are its own, not the table engine's (a names-only table names, it never
 * serves). The tables cost nothing until a tool asks: none of this runs on an access.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/regs.h"
#include "uam/space.h"
#include "uam/isa/arm.h"
#include "uam/isa/mcs51.h"
#include "uam/isa/riscv.h"
#include "uam/isa/z80.h"
#include "uam/dev/ahci.h"
#include "uam/dev/apic.h"
#include "uam/dev/fdc.h"
#include "uam/dev/gic.h"
#include "uam/dev/i8042.h"
#include "uam/dev/i8254.h"
#include "uam/dev/i8259.h"
#include "uam/dev/ide.h"
#include "uam/dev/mcs51_timer.h"
#include "uam/dev/nvme.h"
#include "uam/dev/pci.h"
#include "uam/dev/z80_ctc.h"

static int fails;

#define CHECK(c, ...) do {                                                              \
        if (!(c)) {                                                                     \
            fprintf(stderr, "FAIL: ");                                                  \
            fprintf(stderr, __VA_ARGS__);                                               \
            fputc('\n', stderr);                                                        \
            fails++;                                                                    \
        }                                                                               \
    } while (0)

static uam_status stub_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size;
    *val = 0;
    return UAM_OK;
}

static uam_status stub_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_OK;
}

/* The ops a names-only table is checked with: a device's own read, as the check wants. */
static const uam_device_ops stub_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "names-check", .flags = UAM_BRICK_STATELESS },
    .read = stub_read, .write = stub_write,
};

typedef struct each_ctx {
    const char *what;
    uint64_t    size;
    unsigned    n;
} each_ctx;

static void each(void *ctx, const uam_reg *r, unsigned i, uint64_t off)
{
    each_ctx *e = ctx;
    e->n++;
    CHECK(off + r->width <= e->size, "%s: %s instance %u at +0x%llx (%u bytes) lies outside "
          "its %llu-byte region", e->what, r->name, i, (unsigned long long)off, r->width,
          (unsigned long long)e->size);
}

/* One view of a family, mapped `size` bytes long. */
static void check_view(const char *what, uam_device *d, uint64_t size)
{
    if (!d) {
        CHECK(0, "%s: not created", what);
        return;
    }
    const uam_device_ops *o = uam_device_ops_of(d);
    CHECK(o->regs, "%s: no regs op", what);
    if (!o->regs)
        return;
    uam_reg_view v = { 0 };
    const bool ok = o->regs(d, &v);
    CHECK(ok && v.table, "%s: the regs op gives no table", what);
    if (!ok || !v.table)
        return;
    CHECK(v.table->flags & UAM_REGS_DESCRIBE, "%s: table %s is not names-only", what,
          v.table->name);
    /* The device serves its own accesses. */
    CHECK(o->read && o->read != uam_regs_read, "%s: read is not the device's own", what);
    CHECK(o->write && o->write != uam_regs_write, "%s: write is not the device's own", what);
    CHECK(o->write_masked != uam_regs_write_masked, "%s: write_masked is the library's", what);
    CHECK(o->peek != uam_regs_peek, "%s: peek is the library's", what);
    CHECK(o->brick.reset != uam_regs_reset && o->brick.save != uam_regs_save
          && o->brick.restore != uam_regs_restore, "%s: reset or records are the library's",
          what);
    /* The table passes the checks a table device's passes. */
    uam_reg_device rd;
    memset(&rd, 0, sizeof(rd));
    const uam_status st = uam_reg_device_init(&rd, &stub_ops, what, v.table, NULL);
    CHECK(st == UAM_OK, "%s: table %s refused (%d)", what, v.table->name, (int)st);
    if (st == UAM_OK)
        uam_reg_device_fini(&rd);
    /* Every named register inside the region. */
    each_ctx e = { what, size, 0 };
    uam_device_reg_each(d, each, &e);
    CHECK(e.n > 0, "%s: names no register", what);
}

/* ---- the families ------------------------------------------------------------------- */

static void test_i8259(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_device *d = uam_i8259_create(m, "pic");
    check_view("i8259 master", uam_i8259_master(d), 2);
    check_view("i8259 slave", uam_i8259_slave(d), 2);
    check_view("i8259 elcr", uam_i8259_elcr(d), 2);
    /* Port 0 reads IRR or ISR as OCW3 selects; the write ports name every word they take. */
    char nm[64];
    const char *n = uam_device_reg_name(d, 0, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "IRR"), "i8259: port 0 read after reset: %s", n ? n : "(none)");
    uam_space *sp = uam_machine_space(m);
    CHECK(uam_space_map_device(sp, d, 0x20, 2, NULL) == UAM_OK, "i8259: map");
    tm_sealed(m);
    CHECK(uam_space_write(sp, 0x20, 1, 0, 0x0B) == UAM_OK, "i8259: OCW3");   /* read ISR */
    n = uam_device_reg_name(d, 0, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "ISR"), "i8259: port 0 read after OCW3 ISR: %s", n ? n : "(none)");
    n = uam_device_reg_name(d, 1, true, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "ICW2_ICW3_ICW4_OCW1"), "i8259: port 1 write: %s", n ? n : "(none)");
    tm_free(m);
}

static void test_i8254(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_device *d = uam_i8254_create(m, "pit");
    check_view("i8254 ports", uam_i8254_ports(d), 4);
    check_view("i8254 port 61h", uam_i8254_port61(d), 1);
    char nm[64];
    const char *n = uam_device_reg_name(d, 2, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "COUNTER[2]"), "i8254: port 2: %s", n ? n : "(none)");
    CHECK(!uam_device_reg_name(d, 3, false, nm, sizeof(nm)), "i8254: port 3 read named");
    tm_free(m);
}

static void test_i8042(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_device *d = uam_i8042_create(m, "kbc");
    check_view("i8042 data", uam_i8042_data(d), 1);
    check_view("i8042 command", uam_i8042_cmd(d), 1);
    char nm[64];
    const char *n = uam_device_reg_name(uam_i8042_cmd(d), 0, true, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "COMMAND"), "i8042: port 64h write: %s", n ? n : "(none)");
    tm_free(m);
}

static void test_lapic(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_device *a = uam_lapic_create(m, "lapic", 100000000u, 0);
    uam_device *win = uam_lapic_window_create(m, "lapic-window", &a, 1);
    uam_apic_bus *bus = uam_apic_bus_create(m, "apic-bus");
    check_view("lapic", a, UAM_LAPIC_SIZE);
    check_view("lapic window", win, UAM_LAPIC_SIZE);
    check_view("lapic x2apic msrs", uam_lapic_x2apic_msrs(a), 8 * UAM_LAPIC_X2APIC_MSRS);
    check_view("lapic tsc deadline", uam_lapic_tsc_deadline_msr(a), 8);
    CHECK(bus && !uam_device_ops_of(uam_apic_bus_device(bus))->regs,
          "apic bus: no registers, no names");
    char nm[64];
    const char *n = uam_device_reg_name(a, 0xB0, true, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "EOI"), "lapic: 0xb0: %s", n ? n : "(none)");
    n = uam_device_reg_name(win, 0x130, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "ISR[3]"), "lapic window: 0x130: %s", n ? n : "(none)");
    n = uam_device_reg_name(uam_lapic_x2apic_msrs(a), 8 * 0x30, true, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "IA32_X2APIC_ICR"), "x2apic: msr 0x830: %s", n ? n : "(none)");
    CHECK(!uam_device_reg_name(a, 0xB4, false, nm, sizeof(nm)), "lapic: 0xb4 named");
    tm_free(m);
}

static void test_gic(void)
{
    uam_machine *m = tm_new(&uam_isa_arm);
    uam_device *d = uam_gic_create(m, "gic", 96, 2);
    check_view("gic distributor", d, UAM_GIC_DIST_SIZE);
    check_view("gic cpu interface", uam_gic_cpu_iface(d), UAM_GIC_CPU_SIZE);
    char nm[64];
    const char *n = uam_device_reg_name(d, 0x400 + 95, true, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "GICD_IPRIORITYR[23]"), "gic: priority of id 95: %s", n ? n : "(none)");
    CHECK(!uam_device_reg_name(d, 0x400 + 96, true, nm, sizeof(nm)), "gic: id 96 named");
    n = uam_device_reg_name(uam_gic_cpu_iface(d), 0x0C, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "GICC_IAR"), "gic: 0x0c: %s", n ? n : "(none)");
    tm_free(m);
}

static void test_ide(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_device *d = uam_ide_create(m, "ide", 0x8086, 0x7010, 0);
    for (unsigned ch = 0; ch < 2; ch++) {
        check_view(ch ? "ide command 1" : "ide command 0", uam_ide_cmd(d, ch), 8);
        check_view(ch ? "ide control 1" : "ide control 0", uam_ide_ctl(d, ch), 1);
    }
    check_view("ide bus master", uam_ide_bm(d), 16);
    char nm[64];
    uam_device *c0 = uam_ide_cmd(d, 0), *k0 = uam_ide_ctl(d, 0);
    const char *n = uam_device_reg_name(c0, 3, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "LBA_LOW"), "ide: +3 read: %s", n ? n : "(none)");
    uam_space *sp = uam_machine_space(m);
    CHECK(uam_space_map_device(sp, k0, 0x3F6, 1, NULL) == UAM_OK, "ide: map");
    tm_sealed(m);
    CHECK(uam_space_write(sp, 0x3F6, 1, 0, 0x80) == UAM_OK, "ide: HOB");
    n = uam_device_reg_name(c0, 3, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "LBA_LOW_HOB"), "ide: +3 read with HOB: %s", n ? n : "(none)");
    n = uam_device_reg_name(c0, 3, true, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "LBA_LOW"), "ide: +3 write: %s", n ? n : "(none)");
    n = uam_device_reg_name(uam_ide_bm(d), 0xC, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "BM_PRD_ADDR[1]"), "ide: bus master +0xc: %s", n ? n : "(none)");
    tm_free(m);
}

static void test_fdc(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_device *d = uam_fdc_create(m, "fdc");
    check_view("fdc registers", uam_fdc_regs(d), 6);
    check_view("fdc dir", uam_fdc_dir(d), 1);
    char nm[64];
    const char *n = uam_device_reg_name(d, 4, true, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "DSR"), "fdc: +4 write: %s", n ? n : "(none)");
    tm_free(m);
}

static void test_mcs51_timer(void)
{
    uam_machine *m = tm_new(&uam_isa_mcs51);
    uam_device *d = uam_mcs51_timer_create(m, "timer");
    check_view("mcs51 timer", d, UAM_MCS51_TIMER_SIZE);
    tm_free(m);
}

static void test_z80_ctc(void)
{
    uam_machine *m = tm_new(&uam_isa_z80);
    uam_device *d = uam_z80_ctc_create(m, "ctc");
    check_view("z80 ctc", d, UAM_Z80_CTC_SIZE);
    tm_free(m);
}

static uam_status cam_wr(uam_device *cam, uint64_t off, unsigned size, uint64_t v)
{
    return uam_device_ops_of(cam)->write(cam, off, size, v);
}

static const char *named(uam_device *d, uint64_t off, bool write, char *nm, size_t n)
{
    const char *r = uam_device_reg_name(d, off, write, nm, n);
    return r ? r : "(none)";
}

static void test_pci(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_space *sp = uam_machine_space(m);
    uam_pci_bus *pb = uam_pci_bus_create(m, "pci", sp, 0x10000);
    uam_device *ahci = uam_ahci_create(m, "ahci", 2, 0x8086, 0x0001, 0);
    uam_device *nvme = uam_nvme_create(m, "nvme", 0x8086, 0x0002, 0);
    uam_device *ide = uam_ide_create(m, "ide", 0x8086, 0x0003, 0);
    static uam_pci_func bridge, leaf;
    uam_pci_bridge_init(&bridge, "bridge", 0x8086, 0x0010, 0x06040000u, NULL, NULL);
    uam_pci_add_pcie_cap(&bridge, UAM_PCIE_ROOT_PORT, 1);
    uam_pci_func_init(&leaf, "leaf", 0x8086, 0x0011, 0xFF000000u, NULL, NULL);
    uam_pci_msi_init(&leaf, 2, true, true);
    CHECK(pb && ahci && nvme && ide, "pci: devices");
    CHECK(uam_pci_register(pb, uam_ahci_func(ahci), 1, 0) == UAM_OK
          && uam_pci_register(pb, uam_nvme_func(nvme), 2, 0) == UAM_OK
          && uam_pci_register(pb, uam_ide_func(ide), 4, 0) == UAM_OK
          && uam_pci_register(pb, &bridge, 0x1F, 0) == UAM_OK
          && uam_pci_register_at(pb, &bridge, &leaf, 0, 0) == UAM_OK, "pci: registering");
    uam_device *cam = uam_pci_cam(pb), *ecam = uam_pci_ecam(pb);
    char nm[96];
    /* The CAM: CONFIG_ADDRESS, then the dword CONFIG_DATA reaches. */
    check_view("pci cam, nothing selected", cam, 8);
    CHECK(!strcmp(named(cam, 4, false, nm, sizeof(nm)), "CONFIG_DATA"), "pci cam: data: %s", nm);
    CHECK(!strcmp(named(cam, 0, true, nm, sizeof(nm)), "CONFIG_ADDRESS"), "pci cam: %s", nm);
    CHECK(cam_wr(cam, 0, 4, 0x80000000u | 1u << 11 | 0x04) == UAM_OK, "pci cam: address");
    check_view("pci cam, 00:01.0 +0x04", cam, 8);
    CHECK(!strcmp(named(cam, 4, true, nm, sizeof(nm)), "CONFIG_DATA:00:01.0:COMMAND"),
          "pci cam: 00:01.0 +4: %s", nm);
    CHECK(!strcmp(named(cam, 6, false, nm, sizeof(nm)), "CONFIG_DATA:00:01.0:STATUS"),
          "pci cam: 00:01.0 +6: %s", nm);
    CHECK(cam_wr(cam, 0, 4, 0x80000000u | 1u << 11 | 0x90) == UAM_OK, "pci cam: address");
    check_view("pci cam, 00:01.0 +0x90", cam, 8);
    CHECK(!strcmp(named(cam, 4, false, nm, sizeof(nm)), "CONFIG_DATA:00:01.0:+0x90"),
          "pci cam: 00:01.0 +0x90: %s", nm);
    CHECK(cam_wr(cam, 0, 4, 0x80000000u | 0x1Fu << 11 | 0x18) == UAM_OK, "pci cam: address");
    CHECK(!strcmp(named(cam, 5, true, nm, sizeof(nm)), "CONFIG_DATA:00:1f.0:SECONDARY_BUS"),
          "pci cam: bridge +0x19: %s", nm);
    /* The ECAM: every function a cycle reaches, with its capabilities. */
    check_view("pci ecam, root bus", ecam, UAM_PCI_ECAM_SIZE(256));
    CHECK(!strcmp(named(ecam, 2u << 15 | 0x04, true, nm, sizeof(nm)), "00:02.0:COMMAND"),
          "pci ecam: 00:02.0 +4: %s", nm);
    CHECK(!strcmp(named(ecam, 0x1Fu << 15 | 0x1A, false, nm, sizeof(nm)),
                  "00:1f.0:SUBORDINATE_BUS"), "pci ecam: bridge +0x1a: %s", nm);
    const unsigned pcie = bridge.cfg[UAM_PCI_CAP_PTR];
    CHECK(!strcmp(named(ecam, 0x1Fu << 15 | (pcie + 0x12), false, nm, sizeof(nm)),
                  "00:1f.0:PCIE.LNKSTA"), "pci ecam: bridge link status: %s", nm);
    const unsigned msix = uam_nvme_func(nvme)->msix_cap;
    CHECK(msix && !strcmp(named(ecam, 2u << 15 | (msix + 2), false, nm, sizeof(nm)),
                          "00:02.0:MSIX.CTRL"), "pci ecam: nvme MSI-X control: %s", nm);
    CHECK(!strcmp(named(ecam, 1u << 20, false, nm, sizeof(nm)), "(none)"),
          "pci ecam: bus 1 before the bridge forwards it: %s", nm);
    /* The bridge forwards bus 1: its leaf, with a 64-bit maskable MSI, appears. */
    uam_pci_cfg_write(pb, 0, 0x1F << 3, UAM_PCI_SECONDARY_BUS, 1, 1);
    uam_pci_cfg_write(pb, 0, 0x1F << 3, UAM_PCI_SUBORDINATE_BUS, 1, 1);
    check_view("pci ecam, with bus 1", ecam, UAM_PCI_ECAM_SIZE(256));
    const unsigned msi = leaf.msi_cap;
    CHECK(msi && !strcmp(named(ecam, 1u << 20 | (msi + 0x10), false, nm, sizeof(nm)),
                         "01:00.0:MSI.MASK"), "pci ecam: leaf MSI mask: %s", nm);
    /* With a device behind CONFIG_ADDRESS's narrower accesses, only its first byte. */
    uam_device *thr = uam_i8254_create(m, "through");
    uam_pci_cam_passthrough(pb, thr);
    check_view("pci cam with a passthrough", cam, 8);
    CHECK(!strcmp(named(cam, 1, true, nm, sizeof(nm)), "(none)"), "pci cam: +1: %s", nm);
    uam_pci_func_fini(&leaf);
    uam_pci_func_fini(&bridge);
    tm_free(m);
}

int main(void)
{
    test_i8259();
    test_i8254();
    test_i8042();
    test_lapic();
    test_gic();
    test_ide();
    test_fdc();
    test_mcs51_timer();
    test_z80_ctc();
    test_pci();
    if (fails) {
        fprintf(stderr, "%d failure(s)\n", fails);
        return 1;
    }
    printf("ok\n");
    return 0;
}
