/*
 * test_boards.c - Boards for ember's own tests, built on the reference boards.
 *
 * The reference boards hold only what every board of their architecture has.
 * The tests also exercise generic components no reference board wires, so these
 * boards run a reference board's build and add them on top, the way an
 * out-of-tree board can start from a reference board. They are not shipped:
 * only build/tests/uam-test-run (uam-test-run.c) registers them.
 *
 * "x86_64-test": x86_64-ref plus
 *   0xB2 software SMI port (any write raises SMI# on every processor), for the
 *        SMM tests' SMIs raised by I/O instructions
 *   -o disk=PATH     ATA disk on AHCI port 0 (PCI 00:02.0), -o cdrom=PATH an
 *                    ATAPI disc on port 1 (-o <key>-mode=rw|ro|volatile)
 *   -o nvme=PATH     NVMe namespace 1 (PCI 00:03.0)
 *   -o ide0=PATH, -o ide1=PATH  ATA disks on the IDE primary channel,
 *                    -o idecd=PATH an ATAPI disc on the secondary master; the
 *                    controller (PCI 00:04.0, compatibility mode) decodes
 *                    0x1F0/0x3F6 (IRQ 14) and 0x170/0x376 (IRQ 15)
 *   -o floppy=PATH   82077 floppy controller (0x3F0-0x3F5/0x3F7, IRQ 6,
 *                    DMA 2), drive A: (-o floppyb=PATH: drive B:)
 *   -o vga=1         VGA at 0x3B0-0x3DF and 0xA0000-0xBFFFF (PCI 00:05.0);
 *                    --image vgabios=PATH is its BIOS, at 0xC0000 and behind
 *                    the function's expansion ROM BAR; -o vgadump=1 prints the
 *                    text screen when the machine is torn down
 *   -o lpt=1         parallel port at 0x378 (IRQ 7) printing to the console
 *
 * "rv32-test": rv32-ref plus virtio-mmio network slots: port "netN" (N < 8,
 * --nic netN=SPEC) puts a virtio-net device at 0x10001000 + 0x1000 * N, IRQ to
 * PLIC source 1 + N; -o netN.mac=XX:XX:XX:XX:XX:XX (default 02:75:61:6d:01:0N).
 *
 * "rv32-mips-test": two harts of unlike ISAs in one machine, sharing its RAM: hart0 an
 * RV32, hart1 a big-endian MIPS32 whose architectural id is 0 too (each ISA numbers its
 * cores from 0). Each starts at its own image's entry: the RV32 one is the runner's (the
 * image on the command line), the MIPS32 one --image mips=PATH, placed at every reset.
 * Physical map (the MIPS hart reaches it through kseg0 and kseg1):
 *   0x00000000  RAM, 1 MiB
 *   0x00100000  test finisher
 *   0x10000000  NS16550A UART (the console)
 * The firmware is tests/mixed.
 *
 * "rv32-domain-test": rv32-ref with -o cpus=2 plus reset domains (uam_reset_domain,
 * machine.h): "blk" holds hart1 and latch1, and "sub", nested in it, holds latch2;
 * hart0 and latch0 are under none. A latch (0x10020000 + 0x100 * i) keeps the word
 * written at +0, and counts its resets at +4 (domain) and +8 (system). The reset control
 * at 0x10020400 pulses "blk" when +0 is written, "sub" when +4 is. The firmware is
 * tests/firmware/domaintest.c.
 *
 * Like the reference boards, these place and record: the caller seals the world, which
 * maps the devices, connects the lines and resets the machine (uam/world.h). A device's
 * region takes the device's name.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/boards.h"
#include "uam/dev/ahci.h"
#include "uam/dev/apic.h"
#include "uam/dev/fdc.h"
#include "uam/dev/i8259.h"
#include "uam/dev/ide.h"
#include "uam/dev/lpt.h"
#include "uam/dev/nvme.h"
#include "uam/dev/pc_misc.h"
#include "uam/dev/pci.h"
#include "uam/dev/plic.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/vga.h"
#include "uam/dev/virtio_net.h"
#include "uam/isa/mips32.h"
#include "uam/isa/riscv.h"
#include "uam/isa/x86.h"
#include "uam/loader.h"
#include "uam/machine.h"
#include "uam/world.h"

#include "test_boards.h"

/* PCI functions carry a vendor ID no vendor is assigned: drivers bind them by
 * class code. */
#define TEST_PCI_VENDOR 0xFFFEu

/* A device created in its machine, or why not (the create function logged it). */
static uam_status made(const uam_device *d)
{
    return d ? UAM_OK : UAM_ERR_INVALID;
}

/* ---- x86_64-test ---------------------------------------------------------- */

typedef struct x86_test {
    uam_machine  *m;
    uam_device   *pic, *ioapic;
    void         *ref_data;                    /* x86_64-ref's board state */
    void        (*ref_fini)(uam_machine *m);
    uam_blockdev *disk, *cdrom, *nvme, *ide[3], *floppy[2];
    uam_device   *vga;
    bool          vgadump;
} x86_test;

/* A device's ports, as region `name` (a device with several port ranges names each). */
static uam_status map_io(uam_machine *m, const char *name, uint64_t port, uint64_t size,
                         uam_device *d)
{
    return uam_space_map_device(uam_machine_space(m), d, UAM_X86_PIO_BASE + port, size,
                                &(uam_map_attrs){ .name = name });
}

static bool opt_on(const uam_board_config *cfg, const char *key)
{
    const char *v = uam_board_config_option(cfg, key);
    return v && strcmp(v, "0") != 0;
}

/* An ISA IRQ other than 0 from output `from`: a fan-out "isa<irq>" to the 8259 and to
 * x86_64-ref's wired-OR in front of the I/O APIC pin of the same number. */
static uam_status isa_line(uam_machine *m, uam_line *from, unsigned irq)
{
    char name[16], pic[16], gsi[16];
    snprintf(name, sizeof(name), "isa%u", irq);
    snprintf(pic, sizeof(pic), "in%u", irq);
    snprintf(gsi, sizeof(gsi), "gsi%u", irq);
    uam_brick *fan = uam_wire_fanout(m, name);
    uam_status st;
    if (!fan)
        return UAM_ERR_INVALID;
    if ((st = uam_wire(from, uam_line_of(fan, "in"))) != UAM_OK
        || (st = uam_wire(uam_line_of(fan, "out"), uam_line_of(uam_machine_find(m, "pic"), pic))) != UAM_OK)
        return st;
    return uam_wire(uam_line_of(fan, "out"), uam_line_of(uam_machine_find(m, gsi), "in"));
}

static void x86_test_fini(uam_machine *m)
{
    x86_test *t = uam_machine_board_data(m);
    if (!t)
        return;
    if (t->vga && t->vgadump)
        uam_vga_text_dump(t->vga, stderr);
    /* The disks are the world's (uam_board_open_disk): it closes them after the machine. */
    void (*ref_fini)(uam_machine *m) = t->ref_fini;
    uam_machine_set_board_data(m, t->ref_data, ref_fini);
    free(t);
    if (ref_fini)
        ref_fini(m);
}

static uam_status add_storage(x86_test *t, const uam_board_config *cfg, uam_pci_bus *pci,
                              uam_device *dma)
{
    uam_machine *m = t->m;
    uam_status st;
    if ((st = uam_board_open_disk(m, cfg, "disk", 512, &t->disk)) != UAM_OK ||
        (st = uam_board_open_disk(m, cfg, "cdrom", 2048, &t->cdrom)) != UAM_OK)
        return st;
    if (t->disk || t->cdrom) {
        uam_device *ahci = uam_ahci_create(m, "ahci", 2, TEST_PCI_VENDOR, 0x0001, 0);
        if ((st = made(ahci)) != UAM_OK ||
            (st = uam_pci_register(pci, uam_ahci_func(ahci), 2, 0)) != UAM_OK)
            return st;
        if ((t->disk && (st = uam_ahci_attach(ahci, 0, t->disk, false)) != UAM_OK) ||
            (t->cdrom && (st = uam_ahci_attach(ahci, 1, t->cdrom, true)) != UAM_OK))
            return st;
    }
    if ((st = uam_board_open_disk(m, cfg, "nvme", 512, &t->nvme)) != UAM_OK)
        return st;
    if (t->nvme) {
        uam_device *nvme = uam_nvme_create(m, "nvme", TEST_PCI_VENDOR, 0x0002, 0);
        if ((st = made(nvme)) != UAM_OK ||
            (st = uam_pci_register(pci, uam_nvme_func(nvme), 3, 0)) != UAM_OK ||
            (st = uam_nvme_attach(nvme, 1, t->nvme)) != UAM_OK)
            return st;
    }
    static const char *const ide_keys[3] = { "ide0", "ide1", "idecd" };
    for (unsigned i = 0; i < 3; i++)
        if ((st = uam_board_open_disk(m, cfg, ide_keys[i], i == 2 ? 2048 : 512, &t->ide[i])) != UAM_OK)
            return st;
    if (t->ide[0] || t->ide[1] || t->ide[2]) {
        uam_device *ide = uam_ide_create(m, "ide", TEST_PCI_VENDOR, 0x0003, 0);
        if ((st = made(ide)) != UAM_OK ||
            (st = uam_pci_register(pci, uam_ide_func(ide), 4, 0)) != UAM_OK ||
            (st = map_io(m, "ide0", 0x1F0, 8, uam_ide_cmd(ide, 0))) != UAM_OK ||
            (st = map_io(m, "ide0-ctl", 0x3F6, 1, uam_ide_ctl(ide, 0))) != UAM_OK ||
            (st = map_io(m, "ide1", 0x170, 8, uam_ide_cmd(ide, 1))) != UAM_OK ||
            (st = map_io(m, "ide1-ctl", 0x376, 1, uam_ide_ctl(ide, 1))) != UAM_OK)
            return st;
        if ((t->ide[0] && (st = uam_ide_attach(ide, 0, 0, t->ide[0], false)) != UAM_OK) ||
            (t->ide[1] && (st = uam_ide_attach(ide, 0, 1, t->ide[1], false)) != UAM_OK) ||
            (t->ide[2] && (st = uam_ide_attach(ide, 1, 0, t->ide[2], true)) != UAM_OK))
            return st;
        if ((st = isa_line(m, uam_line_of(&ide->brick, "irq0"), 14)) != UAM_OK ||
            (st = isa_line(m, uam_line_of(&ide->brick, "irq1"), 15)) != UAM_OK)
            return st;
    }
    static const char *const fd_keys[2] = { "floppy", "floppyb" };
    for (unsigned i = 0; i < 2; i++)
        if ((st = uam_board_open_disk(m, cfg, fd_keys[i], 512, &t->floppy[i])) != UAM_OK)
            return st;
    if (t->floppy[0] || t->floppy[1]) {
        uam_device *fdc = uam_fdc_create(m, "fdc");
        if ((st = made(fdc)) != UAM_OK ||
            (st = uam_port_join(uam_port_of(&fdc->brick, "dma"), uam_port_of(&dma->brick, "ch2"))) != UAM_OK ||
            (st = map_io(m, "fdc", 0x3F0, 6, uam_fdc_regs(fdc))) != UAM_OK ||
            (st = map_io(m, "fdc-dir", 0x3F7, 1, uam_fdc_dir(fdc))) != UAM_OK)
            return st;
        for (unsigned i = 0; i < 2; i++)
            if (t->floppy[i] && (st = uam_fdc_insert(fdc, i, t->floppy[i], false)) != UAM_OK) {
                uam_log(UAM_LOG_ERROR, "x86_64-test", "%s: not a floppy image size", fd_keys[i]);
                return st;
            }
        if ((st = isa_line(m, uam_line_of(&fdc->brick, "irq"), 6)) != UAM_OK)
            return st;
    }
    return UAM_OK;
}

static uam_status add_display(x86_test *t, const uam_board_config *cfg, uam_pci_bus *pci)
{
    uam_machine *m = t->m;
    uam_status st;
    const char *vgabios = uam_board_config_image(cfg, "vgabios");
    if (opt_on(cfg, "vga") || vgabios) {
        uam_device *vga = uam_vga_create(m, "vga", TEST_PCI_VENDOR, 0x0004, 0);
        if ((st = made(vga)) != UAM_OK ||
            (st = map_io(m, "vga", 0x3B0, UAM_VGA_IO_SIZE, uam_vga_io(vga))) != UAM_OK ||
            (st = uam_space_map_device(uam_machine_space(m), uam_vga_mem(vga), 0xA0000,
                                       UAM_VGA_MEM_SIZE, &(uam_map_attrs){ .prio = 1, .name = "vga-mem" })) != UAM_OK)
            return st;
        if (vgabios) {
            uint8_t *data;
            size_t len;
            if ((st = uam_load_file(vgabios, &data, &len)) != UAM_OK)
                return st;
            uint64_t romsz = 2048;
            while (romsz < len)
                romsz <<= 1;
            uam_device *img = uam_pci_rom_image_create(m, "vgabios", data, len);
            st = img ? uam_space_map_rom(uam_machine_space(m), "vgabios-isa", 0xC0000,
                                         (len + 511) & ~511ull, data, len)
                     : UAM_ERR_NOMEM;
            free(data);
            if (st != UAM_OK)
                return st;
            uam_pci_func_rom(uam_vga_func(vga), romsz, img);
        }
        if ((st = uam_pci_register(pci, uam_vga_func(vga), 5, 0)) != UAM_OK)
            return st;
        t->vga = vga;
        t->vgadump = opt_on(cfg, "vgadump");
    }
    if (opt_on(cfg, "lpt")) {
        uam_device *lpt = uam_lpt_create(m, "lpt1", cfg->console);
        if ((st = made(lpt)) != UAM_OK || (st = map_io(m, "lpt1", 0x378, 3, lpt)) != UAM_OK ||
            (st = isa_line(m, uam_line_of(&lpt->brick, "irq"), 7)) != UAM_OK)
            return st;
    }
    return UAM_OK;
}

static uam_status x86_test_build(uam_world *w, const uam_board_config *cfg)
{
    /* the reference board's, -o clock=insn|unit included */
    uam_status st = uam_board_x86_64_ref.build(w, cfg);
    if (st != UAM_OK)
        return st;
    uam_machine *m = uam_world_machine(w, 0);
    uam_machine_set_board_name(m, "x86_64-test");

    x86_test *t = calloc(1, sizeof(*t));
    if (!t)
        return UAM_ERR_NOMEM;
    t->m = m;
    t->ref_data = uam_machine_board_data(m);
    t->ref_fini = uam_machine_board_fini(m);
    uam_machine_set_board_data(m, t, x86_test_fini);
    t->pic = uam_brick_device(uam_machine_find(m, "pic"));
    t->ioapic = uam_brick_device(uam_machine_find(m, "ioapic"));
    uam_device *dma = uam_brick_device(uam_machine_find(m, "dma"));
    uam_pci_bus *pci = uam_pci_bus_of(uam_brick_device(uam_machine_find(m, "pci")));
    if (!t->pic || !t->ioapic || !dma || !pci) {
        uam_log(UAM_LOG_ERROR, "x86_64-test", "x86_64-ref has no pic, ioapic, dma or pci device");
        return UAM_ERR_INVALID;
    }

    /* the SMI port to every processor's SMI#: a fan-out into x86_64-ref's wired-OR
     * "smi<i>" in front of each */
    uam_device *smip = uam_smi_port_create(m, "smi-port");
    if ((st = made(smip)) != UAM_OK || (st = map_io(m, "smi-port", 0xB2, 1, smip)) != UAM_OK)
        return st;
    if (!uam_wire_fanout(m, "smi-all"))
        return UAM_ERR_INVALID;
    if ((st = uam_wire_named(m, "smi-port:smi", "smi-all:in")) != UAM_OK)
        return st;
    for (unsigned i = 0; i < uam_machine_ncpus(m); i++) {
        char smi[24];
        snprintf(smi, sizeof(smi), "smi%u:in", i);
        if ((st = uam_wire_named(m, "smi-all:out", smi)) != UAM_OK)
            return st;
    }

    if ((st = add_storage(t, cfg, pci, dma)) != UAM_OK || (st = add_display(t, cfg, pci)) != UAM_OK)
        return st;
    return UAM_OK;
}

const uam_board test_board_x86_64 = {
    .name = "x86_64-test",
    .description = "x86_64-ref plus the 0xB2 SMI port, storage, VGA and printer options (tests only)",
    .build = x86_test_build,
};

/* ---- rv32-test ------------------------------------------------------------ */

/*
 * A device that talks over a link port (uam/link.h), the way a board's own bus
 * controller or radio would: the board looks the port up by name ("msg0", from
 * --link msg0=...) and the device takes it. A message is one 32-bit word, also
 * sent as the key.
 *   +0  write: send the word        +4  read: 1 when a word has arrived
 *   +8  read: the next word         +12 read: 1 while the port reaches a hub
 */
#include "uam/link.h"

#define MSGPORT_BASE  UINT64_C(0x10010000)
#define MSGPORT_DEPTH 16u

typedef struct msgport {
    uam_device     dev;
    uam_link_port *port;
    uint32_t       rx[MSGPORT_DEPTH];
    uint32_t       head, len;
    bool           up;
} msgport;

static bool msgport_can_receive(void *ctx)
{
    return ((msgport *)ctx)->len < MSGPORT_DEPTH;
}

static void msgport_receive(void *ctx, const uam_link_msg *m)
{
    msgport *d = ctx;
    uint32_t v = 0;
    memcpy(&v, m->data, m->len < 4 ? m->len : 4);
    d->rx[(d->head + d->len++) % MSGPORT_DEPTH] = v;
}

static void msgport_event(void *ctx, uam_link_event ev)
{
    msgport *d = ctx;
    if (ev != UAM_LINK_EV_REWOUND)
        d->up = ev == UAM_LINK_EV_UP;
}

static uam_status msgport_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    msgport *d = UAM_CONTAINER_OF(dev, msgport, dev);
    *val = 0;
    if (off == 4) {
        *val = d->len != 0;
    } else if (off == 8 && d->len) {
        *val = d->rx[d->head];
        d->head = (d->head + 1) % MSGPORT_DEPTH;
        d->len--;
        uam_link_accept_input(d->port);     /* room again: take what waited in the port */
    } else if (off == 12) {
        *val = d->up;
    }
    return UAM_OK;
}

static uam_status msgport_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    msgport *d = UAM_CONTAINER_OF(dev, msgport, dev);
    uint32_t v = (uint32_t)val;
    if (off == 0)
        uam_link_send(d->port, v, 0, UAM_LINK_DATA, &v, sizeof(v));
    return UAM_OK;
}

/* What the device has taken is its own state; what still waits in the port is the node's. */
static void msgport_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *dev = uam_device_of(brick);
    msgport *d = UAM_CONTAINER_OF(dev, msgport, dev);
    uam_state_put_u32(w, d->head);
    uam_state_put_u32(w, d->len);
    for (unsigned i = 0; i < MSGPORT_DEPTH; i++)
        uam_state_put_u32(w, d->rx[i]);
}

static void msgport_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *dev = uam_device_of(brick);
    msgport *d = UAM_CONTAINER_OF(dev, msgport, dev);
    d->head = uam_state_get_u32(r) % MSGPORT_DEPTH;
    d->len = uam_state_get_u32(r);
    if (d->len > MSGPORT_DEPTH)
        uam_state_fail(r, "msgport: more words than the FIFO holds");
    for (unsigned i = 0; i < MSGPORT_DEPTH; i++)
        d->rx[i] = uam_state_get_u32(r);
}

static void msgport_destroy(uam_brick *brick)
{
    uam_device *dev = uam_device_of(brick);
    msgport *d = UAM_CONTAINER_OF(dev, msgport, dev);
    uam_link_port_set_frontend(d->port, NULL, NULL, NULL, NULL);
}

static const uam_device_ops msgport_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,msgport", .save = msgport_save,
               .restore = msgport_restore, .destroy = msgport_destroy },
    .read = msgport_read, .write = msgport_write,
};

static uam_device *msgport_create(uam_machine *m, const char *name, uam_link_port *port)
{
    msgport *d = uam_device_new(m, name, sizeof(*d), &msgport_ops);
    if (!d)
        return NULL;
    d->port = port;
    uam_link_port_set_frontend(port, msgport_can_receive, msgport_receive, msgport_event, d);
    return &d->dev;
}

#define RV32TEST_VIRTIO_BASE   UINT64_C(0x10001000)
#define RV32TEST_VIRTIO_STRIDE UINT64_C(0x1000)
#define RV32TEST_VIRTIO_COUNT  8u
#define RV32TEST_VIRTIO_IRQ    1u

static const char *const virtio_names[RV32TEST_VIRTIO_COUNT] = {
    "virtio0", "virtio1", "virtio2", "virtio3", "virtio4", "virtio5", "virtio6", "virtio7",
};

static uam_status rv32_test_build(uam_world *w, const uam_board_config *cfg)
{
    uam_status st = uam_board_rv32_ref.build(w, cfg);
    if (st != UAM_OK)
        return st;
    uam_machine *m = uam_world_machine(w, 0);
    uam_machine_set_board_name(m, "rv32-test");
    uam_device *plic = uam_brick_device(uam_machine_find(m, "plic"));
    if (!plic) {
        uam_log(UAM_LOG_ERROR, "rv32-test", "rv32-ref has no plic device");
        return UAM_ERR_INVALID;
    }
    for (unsigned i = 0; i < RV32TEST_VIRTIO_COUNT; i++) {
        char port[8], key[16];
        snprintf(port, sizeof(port), "net%u", i);
        snprintf(key, sizeof(key), "net%u.mac", i);
        uam_netdev *nd = uam_board_config_netdev(cfg, port);
        if (!nd)
            continue;   /* unplugged: nothing in this slot */
        uint8_t mac[6] = { 0x02, 0x75, 0x61, 0x6d, 0x01, (uint8_t)i };
        const char *opt = uam_board_config_option(cfg, key);
        unsigned b[6];
        if (opt) {
            if (sscanf(opt, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
                uam_log(UAM_LOG_ERROR, "rv32-test", "bad %s '%s'", key, opt);
                return UAM_ERR_INVALID;
            }
            for (int k = 0; k < 6; k++)
                mac[k] = (uint8_t)b[k];
        }
        uam_device *dev = uam_virtio_net_create(m, virtio_names[i], uam_machine_space(m), nd, mac);
        char in[16];
        snprintf(in, sizeof(in), "in%u", RV32TEST_VIRTIO_IRQ + i);
        if ((st = made(dev)) != UAM_OK ||
            (st = uam_space_map_device(uam_machine_space(m), dev,
                                       RV32TEST_VIRTIO_BASE + i * RV32TEST_VIRTIO_STRIDE,
                                       UAM_VIRTIO_MMIO_SIZE, NULL)) != UAM_OK ||
            (st = uam_wire(uam_line_of(&dev->brick, "irq"), uam_line_of(&plic->brick, in))) != UAM_OK)
            return st;
    }
    /* --link msg0=...: a device of the board's own on a link port. */
    uam_link_port *msg = uam_board_config_link(cfg, "msg0");
    if (msg) {
        uam_device *dev = msgport_create(m, "msg0", msg);
        if (!dev)
            return UAM_ERR_INVALID;
        if ((st = uam_space_map_device(uam_machine_space(m), dev, MSGPORT_BASE, 0x1000,
                                       NULL)) != UAM_OK)
            return st;
    }
    return test_heap_hooks_install(m, cfg);

}

const uam_board test_board_rv32 = {
    .name = "rv32-test",
    .description = "rv32-ref plus virtio-net ports net0..net7, a message port on the link port msg0 "
                   "(--link msg0=...) and, with -o heap=BASE+SIZE, a guarded "
                   "heap behind -o malloc=ADDR, free=ADDR, realloc=ADDR (tests only)",
    .build = rv32_test_build,
};

/* ---- rv32-mips-test ---------------------------------------------------------- */

#define MIXED_RAM_SIZE   (UINT64_C(1) << 20)
#define MIXED_TEST_BASE  UINT64_C(0x00100000)
#define MIXED_UART_BASE  UINT64_C(0x10000000)
#define MIXED_RV_ENTRY   UINT64_C(0x00010000)

static uam_status rv32_mips_test_build(uam_world *w, const uam_board_config *cfg)
{
    const char *mips_image = uam_board_config_image(cfg, "mips");
    if (!mips_image) {
        uam_log(UAM_LOG_ERROR, "rv32-mips-test", "the MIPS hart's image: --image mips=PATH");
        return UAM_ERR_INVALID;
    }
    uam_machine *m = uam_machine_new(w, "main");
    uam_hart *rv = m ? uam_machine_add_hart(m, "hart0", &uam_isa_rv32) : NULL;
    uam_hart *mips = rv ? uam_machine_add_hart(m, "hart1", &uam_isa_mips32) : NULL;
    if (!mips || uam_hart_set_big_endian(mips, true) != UAM_OK)
        return UAM_ERR_INVALID;
    uam_machine_set_board_name(m, "rv32-mips-test");
    uam_machine_set_reset_pc(m, MIXED_RV_ENTRY);   /* the RV32 image's entry, as linked */
    uam_hart_set_arch_id(mips, 0);
    uam_space *space = uam_machine_space(m);
    uam_status st = uam_space_map_ram(space, "ram", 0, cfg->ram_size ? cfg->ram_size
                                                                       : MIXED_RAM_SIZE);
    uam_device *test = uam_test_finisher_create(m, "test");
    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);
    if (st != UAM_OK || (st = made(test)) != UAM_OK || (st = made(uart)) != UAM_OK
        || (st = uam_space_map_device(space, test, MIXED_TEST_BASE, UAM_TEST_FINISHER_SIZE,
                                      NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = uam_space_map_device(space, uart, MIXED_UART_BASE, UAM_UART16550_SIZE,
                                      NULL)) != UAM_OK)
        return st;
    uam_image_info info;
    if ((st = uam_machine_add_image(m, mips, mips_image, 0, &info)) != UAM_OK)
        return st;
    uam_hart_set_reset_pc(mips, info.entry);
    /* -o clock=insn|unit (boards.h); on unit, -o mips-div=N: the MIPS hart's clock at 1/N
     * of the root's rate, two harts at two rates (REDESIGN 19.9) */
    if ((st = uam_board_clock_option(m, cfg)) != UAM_OK)
        return st;
    const char *div = uam_board_config_option(cfg, "mips-div");
    if (div) {
        char *end;
        const unsigned long n = strtoul(div, &end, 0);
        if (*end || !n || n > UINT32_MAX || uam_hart_clock(mips) == uam_machine_clock(m)) {
            uam_log(UAM_LOG_ERROR, "rv32-mips-test", "mips-div=%s: a divider from 1, with "
                    "-o clock=unit", div);
            return UAM_ERR_INVALID;
        }
        if ((st = uam_clock_node_set(uam_hart_clock(mips), 1, (uint32_t)n)) != UAM_OK)
            return st;
    }
    return UAM_OK;
}

const uam_board test_board_rv32_mips = {
    .name = "rv32-mips-test",
    .description = "an RV32 hart and a big-endian MIPS32 hart sharing RAM, each from its own "
                   "image (the RV32 one the runner's, --image mips=PATH; -o clock=insn|unit, "
                   "and with unit -o mips-div=N, the MIPS hart at 1/N of the rate; tests only)",
    .build = rv32_mips_test_build,
};

/* ---- rv32-domain-test ---------------------------------------------------------- */

#define DOMAIN_LATCH_BASE  UINT64_C(0x10020000)
#define DOMAIN_LATCH_STEP  UINT64_C(0x100)
#define DOMAIN_RSTCTL_BASE UINT64_C(0x10020400)

/* A word that a reset clears, and how many resets of each kind reached it. */
typedef struct latch {
    uam_device dev;
    uint32_t   value, domain_resets, system_resets;
} latch;

static uam_status latch_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    const latch *l = UAM_CONTAINER_OF(dev, latch, dev);
    *val = off == 0 ? l->value : off == 4 ? l->domain_resets : off == 8 ? l->system_resets : 0;
    return UAM_OK;
}

static uam_status latch_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    if (off == 0)
        UAM_CONTAINER_OF(dev, latch, dev)->value = (uint32_t)val;
    return UAM_OK;
}

static void latch_reset(uam_brick *brick, uam_reset_kind kind)
{
    latch *l = UAM_CONTAINER_OF(uam_device_of(brick), latch, dev);
    l->value = 0;
    l->domain_resets += kind == UAM_RESET_DOMAIN;
    l->system_resets += kind == UAM_RESET_SYSTEM;
}

static void latch_save(uam_brick *brick, uam_state_writer *w)
{
    const latch *l = UAM_CONTAINER_OF(uam_device_of(brick), latch, dev);
    uam_state_put_u32(w, l->value);
    uam_state_put_u32(w, l->domain_resets);
    uam_state_put_u32(w, l->system_resets);
}

static void latch_restore(uam_brick *brick, uam_state_reader *r)
{
    latch *l = UAM_CONTAINER_OF(uam_device_of(brick), latch, dev);
    l->value = uam_state_get_u32(r);
    l->domain_resets = uam_state_get_u32(r);
    l->system_resets = uam_state_get_u32(r);
}

static void latch_describe(uam_brick *brick, void (*line)(void *ctx, const char *text), void *ctx)
{
    const latch *l = UAM_CONTAINER_OF(uam_device_of(brick), latch, dev);
    char t[96];
    snprintf(t, sizeof(t), "value=0x%x domain_resets=%u system_resets=%u", (unsigned)l->value,
             (unsigned)l->domain_resets, (unsigned)l->system_resets);
    line(ctx, t);
}

static const uam_device_ops latch_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,latch", .reset = latch_reset,
               .save = latch_save, .restore = latch_restore, .describe = latch_describe },
    .read = latch_read, .write = latch_write,
};

/* The reset control: a write pulses a line (high, then low at once). */
typedef struct rstctl {
    uam_device dev;
    uam_signal out[2];   /* "blk", "sub" */
} rstctl;

static uam_status rstctl_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)dev; (void)off; (void)size;
    *val = 0;
    return UAM_OK;
}

static uam_status rstctl_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size; (void)val;
    rstctl *c = UAM_CONTAINER_OF(dev, rstctl, dev);
    if (off == 0 || off == 4) {
        uam_signal_set(&c->out[off / 4], 1);
        uam_signal_set(&c->out[off / 4], 0);
    }
    return UAM_OK;
}

static const uam_device_ops rstctl_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,reset-control",
               .flags = UAM_BRICK_STATELESS },   /* its lines are low between accesses */
    .read = rstctl_read, .write = rstctl_write,
};

static uam_status rv32_domain_test_build(uam_world *w, const uam_board_config *cfg)
{
    uam_status st = uam_board_rv32_ref.build(w, cfg);
    if (st != UAM_OK)
        return st;
    uam_machine *m = uam_world_machine(w, 0);
    uam_machine_set_board_name(m, "rv32-domain-test");
    uam_hart *h1 = uam_machine_hart(m, 1);
    if (!h1 || uam_machine_hart(m, 2)) {
        uam_log(UAM_LOG_ERROR, "rv32-domain-test", "two harts: -o cpus=2");
        return UAM_ERR_INVALID;
    }
    uam_space *space = uam_machine_space(m);
    uam_device *latches[3];
    for (unsigned i = 0; i < 3; i++) {
        char name[8];
        snprintf(name, sizeof(name), "latch%u", i);
        latch *l = uam_device_new(m, name, sizeof(*l), &latch_ops);
        if (!l)
            return UAM_ERR_INVALID;
        latches[i] = &l->dev;
        if ((st = uam_space_map_device(space, &l->dev, DOMAIN_LATCH_BASE + i * DOMAIN_LATCH_STEP,
                                       0x100, NULL)) != UAM_OK)
            return st;
    }
    rstctl *c = uam_device_new(m, "rstctl", sizeof(*c), &rstctl_ops);
    if (!c)
        return UAM_ERR_INVALID;
    uam_line_out(&c->dev.brick, "blk", &c->out[0]);
    uam_line_out(&c->dev.brick, "sub", &c->out[1]);
    uam_brick *blk = uam_reset_domain(m, "blk", NULL);
    uam_brick *sub = blk ? uam_reset_domain(m, "sub", blk) : NULL;
    if (!sub)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, &c->dev, DOMAIN_RSTCTL_BASE, 0x100, NULL)) != UAM_OK
        || (st = uam_reset_domain_add(blk, uam_hart_brick(h1))) != UAM_OK
        || (st = uam_reset_domain_add(blk, &latches[1]->brick)) != UAM_OK
        || (st = uam_reset_domain_add(sub, &latches[2]->brick)) != UAM_OK
        || (st = uam_wire_named(m, "rstctl:blk", "blk:reset")) != UAM_OK
        || (st = uam_wire_named(m, "rstctl:sub", "sub:reset")) != UAM_OK)
        return st;
    return UAM_OK;
}

const uam_board test_board_rv32_domain = {
    .name = "rv32-domain-test",
    .description = "rv32-ref with -o cpus=2 and reset domains: blk (hart1, latch1) and sub "
                   "inside it (latch2), pulsed through rstctl (tests only)",
    .build = rv32_domain_test_build,
};
