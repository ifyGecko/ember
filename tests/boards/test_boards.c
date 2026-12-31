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
 *                    ATAPI disc on port 1 (-o <key>-mode=volatile|rw|ro:
 *                    volatile unless given, the image file never changed; these
 *                    and every image below)
 *   -o nvme=PATH     NVMe namespace 1 (PCI 00:03.0)
 *   -o ide0=PATH, -o ide1=PATH  ATA disks on the IDE primary channel,
 *                    -o idecd=PATH an ATAPI disc on the secondary master; the
 *                    controller (PCI 00:04.0, compatibility mode) decodes
 *                    0x1F0/0x3F6 (IRQ 14) and 0x170/0x376 (IRQ 15)
 *   -o floppy=PATH   82077 floppy controller (0x3F0-0x3F5/0x3F7, IRQ 6,
 *                    DMA 2), drive A: (-o floppyb=PATH: drive B:), "fdc.a" and "fdc.b" to
 *                    --medium and the monitor
 *   -o floppy-spare=PATH  another disk drive A: may hold, out at power-on
 *   -o vga=1         VGA at 0x3B0-0x3DF and 0xA0000-0xBFFFF (PCI 00:05.0);
 *                    --image vgabios=PATH is its BIOS, at 0xC0000 and behind
 *                    the function's expansion ROM BAR; -o vgadump=1 prints the
 *                    text screen when the machine is torn down; with the world's
 *                    video stream "/video" (uam-run --video SINK) the VGA
 *                    presenter renders it there at -o vga-hz=N frames a second
 *                    of virtual time (default 60)
 *   -o lpt=1         parallel port at 0x378 (IRQ 7) printing to the console
 *
 * "rv32-test": rv32-ref plus virtio-mmio network slots: port "netN" (N < 8,
 * --nic netN=SPEC) puts a virtio-net device at 0x10001000 + 0x1000 * N, IRQ to
 * PLIC source 1 + N; -o netN.mac=XX:XX:XX:XX:XX:XX (default 02:75:61:6d:01:0N).
 * -o stop-at=TICK places a device "stopper" whose timer stops the machine with status 5
 * at that tick of its clock (uam_machine_stop from a timer, whatever the harts do), and
 * -o stop-later=TICK gives it a second timer, armed for that tick, that does nothing:
 * through uam-run, a stop asked while the harts wait (tests/unit/test_stop_wait.c; REDESIGN
 * 21.17, fixed by step 9's T1).
 * -o tone=1 places the sample-generating test device "tone" (tone.h) at 0x10020000: the
 * board's audio, presented to the world's audio stream "/audio" if there is one (uam-run
 * --audio SINK opens it), taken by the device whether or not the guest makes it sound.
 * -o vga=1 places a VGA "vga" (uam/dev/vga.h): its ports 0x3B0-0x3DF at 0x10040000 (port
 * 0x3B0 + offset), its legacy window (0xA0000 in a PC) at 0x10100000; with the world's video
 * stream "/video" (uam-run --video SINK) the VGA presenter at -o vga-hz=N frames a second of
 * virtual time (default 60). Those are the machine's frames (uam_machine_set_frames), with a
 * presenter or without; -o frame=TICKS declares frames of TICKS ticks on a board with no VGA.
 * -o kbd=1 places an 8042 keyboard controller "i8042" (uam/dev/i8042.h): its data port at
 * 0x10030000, its status/command port at 0x10030004 (a byte each), its interrupts not
 * wired (a guest polls the status); it takes the world's input stream "/input" if there is
 * one (uam-run --input FILE opens it), whose key and pointer events it turns into scan
 * codes and mouse reports. The firmware is tests/firmware/kbdtest.c.
 * -o window=1 places two windows whose place a register sets at run time, as a bus bridge
 * places a BAR: "win", the registers of a device "winregs" (16 words), and "winram", a page
 * of RAM. The control "winctl" at 0x10050000 places "win" when +0 is written and "winram"
 * when +4 is: bit 0 on, bits 4-7 the slot (win at 0x20000000 + 0x1000 * slot, winram at
 * 0x21000000 + 0x1000 * slot); both off at slot 0 after a reset. Its restore puts its
 * registers back and deliberately does not place the windows again: a snapshot's places do
 * (snapshot.c, "places"). The firmware is tests/firmware/windowtest.c.
 * -o slot=1 places a slot "slot0" (uam/slot.h) with two cards, "card" (in at power-on) and
 * "card2" (card.h): the registers of the one in at 0x22000000, its memory at 0x22001000, its
 * interrupt to PLIC source 21; and the slot's control "slotctl" at 0x10060000, whose
 * interrupt, a card gone or come, is PLIC source 22. The firmware is
 * tests/firmware/slottest.c; uam-run --plug slot0=card2@TICK changes the slot too.
 * -o i2c=1 places an I2C bus "i2c0" (uam/i2c.h) with a controller "i2cctl" at 0x10070000,
 * its interrupt PLIC source 23; the memories "mem0" and "mem3", both at address 0x50; and a
 * slot "i2cslot" at a position of the bus, with "mem1" (in at power-on) and "mem2", both at
 * 0x51 (i2c_dev.h). The slot's control "i2cslotctl" is at 0x10071000, its interrupt PLIC
 * source 24. The firmware is tests/firmware/i2ctest.c.
 * -o spi=1 places an SPI bus "spi0" (uam/spi.h) with a controller "spictl" at 0x10080000, its
 * interrupt PLIC source 25; the memories "smem0" and "smem3"; and a slot "spislot" at a
 * position of the bus, with "smem1" (in at power-on) and "smem2" (spi_dev.h). The slot's
 * control "spislotctl" is at 0x10081000, its interrupt PLIC source 26; its output "hold" is
 * the pin that selects smem3. The firmware is tests/firmware/spitest.c.
 * -o disk=1 places a disk "disk0" (disk.h) at 0x10090000, its interrupt PLIC source 27, whose
 * drive "disk0.a" (uam/media.h) has two media in host memory, "red" (in at power-on) and
 * "blue". The firmware is tests/firmware/disktest.c; uam-run --medium disk0.a=blue@TICK
 * changes the medium too.
 * -o calls=1 answers some of hart0's calls (the instrument "calls0", uam/calls.h; the numbers
 * and their work are this board's own): ecall with a7 = 0x100, print a0's character on the
 * UART; 0x101, fold a0 into a sum kept from call to call and return it; 0x102, the machine's
 * time; 0x103, raise PLIC source 28 a0 ticks on; 0x104, lower it; and ebreak, how many there
 * were. Others are declined. On a cycle clock a call takes up to 60 cycles. The device
 * "callsrv" has the line and the timer; the instrument keeps the state (state/calls0).
 * calls=host: the same, declared to consult the host (its type is calls-host). The
 * firmware is tests/firmware/callstest.c.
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
#include "uam/calls.h"
#include "uam/dev/ahci.h"
#include "uam/dev/apic.h"
#include "uam/dev/clint.h"
#include "uam/dev/fdc.h"
#include "uam/dev/i8042.h"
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
#include "uam/host.h"
#include "uam/loader.h"
#include "uam/machine.h"
#include "uam/name.h"
#include "uam/world.h"

#include "card.h"
#include "disk.h"
#include "i2c_dev.h"
#include "spi_dev.h"
#include "test_boards.h"
#include "tone.h"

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
    uam_blockdev *disk, *cdrom, *nvme, *ide[3], *floppy[2], *spare;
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
    if ((st = uam_board_open_disk(m, cfg, "floppy-spare", 512, &t->spare)) != UAM_OK)
        return st;
    if (t->floppy[0] || t->floppy[1] || t->spare) {
        uam_device *fdc = uam_fdc_create(m, "fdc");
        if ((st = made(fdc)) != UAM_OK ||
            (st = uam_port_join(uam_port_of(&fdc->brick, "dma"), uam_port_of(&dma->brick, "ch2"))) != UAM_OK ||
            (st = map_io(m, "fdc", 0x3F0, 6, uam_fdc_regs(fdc))) != UAM_OK ||
            (st = map_io(m, "fdc-dir", 0x3F7, 1, uam_fdc_dir(fdc))) != UAM_OK)
            return st;
        for (unsigned i = 0; i < 2; i++)
            if (t->floppy[i] && (st = uam_fdc_declare(fdc, i, t->floppy[i], true)) != UAM_OK)
                return st;
        if (t->spare && (st = uam_fdc_declare(fdc, 0, t->spare, false)) != UAM_OK)
            return st;
        if ((st = isa_line(m, uam_line_of(&fdc->brick, "irq"), 6)) != UAM_OK)
            return st;
    }
    return UAM_OK;
}

/* The world's video stream "/video" (uam-run --video SINK), if it has one: the VGA presenter
 * of vga, at -o KEY=N frames a second of the root clock's time (default 60). The machine's
 * frames (uam_machine_set_frames) are that period, presenter or none: what it shows first is
 * frame 0 as it ends. */
static uam_status vga_presenter_add(uam_machine *m, const uam_board_config *cfg,
                                    const char *key, const char *board, uam_device *vga)
{
    const char *hz = uam_board_config_option(cfg, key);
    char *end = NULL;
    const unsigned long long fps = hz ? strtoull(hz, &end, 10) : 60;
    const uint64_t root = uam_clock_hz(uam_machine_clock(m));
    if (!fps || (hz && (!*hz || *end)) || fps > root) {
        uam_log(UAM_LOG_ERROR, board, "bad -o %s=%s: frames a second, 1 to the root clock's "
                "rate", key, hz ? hz : "");
        return UAM_ERR_INVALID;
    }
    const uint64_t period = (root + fps / 2) / fps;
    uam_video *video = uam_brick_video(uam_world_find(uam_machine_world(m), "/video"));
    if (video && !uam_vga_presenter_create(m, "vga-presenter", vga, video, period))
        return UAM_ERR_INVALID;
    return uam_machine_set_frames(m, 0, period);
}

/* -o PREFIXframe=TICKS: frames of that many ticks from tick 0, on a board that shows none. */
static uam_status frames_add(uam_machine *m, const uam_board_config *cfg, const char *prefix,
                             const char *board)
{
    char key[UAM_NAME_MAX + 16], *end;
    snprintf(key, sizeof(key), "%sframe", prefix);
    const char *v = uam_board_config_option(cfg, key);
    if (!v)
        return UAM_OK;
    const unsigned long long t = strtoull(v, &end, 0);
    if (!t || *end) {
        uam_log(UAM_LOG_ERROR, board, "bad -o %s=%s: ticks, at least 1", key, v);
        return UAM_ERR_INVALID;
    }
    return uam_machine_set_frames(m, 0, t);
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
        if ((st = vga_presenter_add(m, cfg, "vga-hz", "x86_64-test", vga)) != UAM_OK)
            return st;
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

/* -o stop-at=TICK, -o stop-later=TICK: a timer that stops the machine with status 5, and a
 * later timer that does nothing (both armed at every reset). */
#define STOPPER_STATUS 5

typedef struct stopper {
    uam_device   dev;
    uam_machine *m;
    uam_timer    stop, later;
    uint64_t     stop_at, later_at;   /* 0: not armed */
} stopper;

static void stopper_stop(void *ctx)
{
    stopper *s = ctx;
    uam_machine_stop(s->m, STOPPER_STATUS);
}

static void stopper_later(void *ctx) { (void)ctx; }

static void stopper_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    stopper *s = UAM_CONTAINER_OF(uam_device_of(brick), stopper, dev);
    uam_clock *c = uam_machine_clock(s->m);
    if (s->stop_at)
        uam_clock_arm(c, &s->stop, s->stop_at);
    if (s->later_at)
        uam_clock_arm(c, &s->later, s->later_at);
}

static void stopper_destroy(uam_brick *brick)
{
    stopper *s = UAM_CONTAINER_OF(uam_device_of(brick), stopper, dev);
    uam_clock_cancel(uam_machine_clock(s->m), &s->stop);
    uam_clock_cancel(uam_machine_clock(s->m), &s->later);
}

static const uam_device_ops stopper_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-stopper", .flags = UAM_BRICK_STATELESS,
               .reset = stopper_reset, .destroy = stopper_destroy },
};

static bool tick_option(const uam_board_config *cfg, const char *key, uint64_t *out)
{
    const char *v = uam_board_config_option(cfg, key);
    char *end;
    *out = 0;
    if (!v)
        return true;
    *out = strtoull(v, &end, 0);
    if (*v && !*end && *out)
        return true;
    uam_log(UAM_LOG_ERROR, "rv32-test", "bad -o %s=%s: a tick above 0", key, v);
    return false;
}

static uam_status stopper_add(uam_machine *m, const uam_board_config *cfg)
{
    uint64_t at, later;
    if (!tick_option(cfg, "stop-at", &at) || !tick_option(cfg, "stop-later", &later))
        return UAM_ERR_INVALID;
    if (!at && !later)
        return UAM_OK;
    stopper *s = uam_device_new(m, "stopper", sizeof(*s), &stopper_ops);
    if (!s)
        return UAM_ERR_INVALID;
    s->m = m;
    s->stop_at = at;
    s->later_at = later;
    uam_timer_init(&s->stop, stopper_stop, s);
    uam_timer_init(&s->later, stopper_later, s);
    return UAM_OK;
}

/* -o tone=1: the test tone device, presenting to "/audio" if the world has one. */
#define RV32TEST_TONE_BASE UINT64_C(0x10020000)

static uam_status tone_add(uam_world *w, uam_machine *m, const uam_board_config *cfg)
{
    const char *v = uam_board_config_option(cfg, "tone");
    if (!v || !strcmp(v, "0"))
        return UAM_OK;
    if (strcmp(v, "1")) {
        uam_log(UAM_LOG_ERROR, "rv32-test", "bad -o tone=%s: 1 or 0", v);
        return UAM_ERR_INVALID;
    }
    uam_device *dev = test_tone_create(m, "tone", uam_brick_audio(uam_world_find(w, "/audio")));
    if (!dev)
        return UAM_ERR_INVALID;
    return uam_space_map_device(uam_machine_space(m), dev, RV32TEST_TONE_BASE, TEST_TONE_SIZE,
                                NULL);
}

/* -o PREFIXkbd=1 (PREFIX "" or "M/"): an 8042 keyboard controller, taking "/input" if the
 * world has one. */
#define RV32TEST_KBD_BASE UINT64_C(0x10030000)

static uam_status kbd_add(uam_world *w, uam_machine *m, const uam_board_config *cfg,
                          const char *prefix, const char *board)
{
    char key[UAM_NAME_MAX + 16];
    snprintf(key, sizeof(key), "%skbd", prefix);
    const char *v = uam_board_config_option(cfg, key);
    if (!v || !strcmp(v, "0"))
        return UAM_OK;
    if (strcmp(v, "1")) {
        uam_log(UAM_LOG_ERROR, board, "bad -o %s=%s: 1 or 0", key, v);
        return UAM_ERR_INVALID;
    }
    uam_device *kbc = uam_i8042_create(m, "i8042");
    if (!kbc)
        return UAM_ERR_INVALID;
    uam_input *in = uam_brick_input(uam_world_find(w, "/input"));
    uam_status st;
    if ((in && (st = uam_i8042_take_input(kbc, in)) != UAM_OK)
        || (st = uam_space_map_device(uam_machine_space(m), uam_i8042_data(kbc),
                                      RV32TEST_KBD_BASE, 1,
                                      &(uam_map_attrs){ .name = "kbc-data" })) != UAM_OK
        || (st = uam_space_map_device(uam_machine_space(m), uam_i8042_cmd(kbc),
                                      RV32TEST_KBD_BASE + 4, 1,
                                      &(uam_map_attrs){ .name = "kbc-cmd" })) != UAM_OK)
        return st;
    return UAM_OK;
}

/* -o PREFIXvga=1 (PREFIX "" or "M/"): a VGA, its ports at 0x10040000 and its legacy window
 * at 0x10100000, and with the world's "/video" its presenter at -o PREFIXvga-hz=N. */
#define RV32TEST_VGA_IO  UINT64_C(0x10040000)
#define RV32TEST_VGA_MEM UINT64_C(0x10100000)

static uam_status vga_mmio_add(uam_machine *m, const uam_board_config *cfg, const char *prefix,
                               const char *board)
{
    char key[UAM_NAME_MAX + 16];
    snprintf(key, sizeof(key), "%svga", prefix);
    const char *v = uam_board_config_option(cfg, key);
    if (!v || !strcmp(v, "0"))
        return UAM_OK;
    if (strcmp(v, "1")) {
        uam_log(UAM_LOG_ERROR, board, "bad -o %s=%s: 1 or 0", key, v);
        return UAM_ERR_INVALID;
    }
    uam_space *space = uam_machine_space(m);
    uam_device *vga = uam_vga_create(m, "vga", TEST_PCI_VENDOR, 0x0004, 0);
    uam_status st;
    snprintf(key, sizeof(key), "%svga-hz", prefix);
    if ((st = made(vga)) != UAM_OK
        || (st = uam_space_map_device(space, uam_vga_io(vga), RV32TEST_VGA_IO, UAM_VGA_IO_SIZE,
                                      NULL)) != UAM_OK
        || (st = uam_space_map_device(space, uam_vga_mem(vga), RV32TEST_VGA_MEM,
                                      UAM_VGA_MEM_SIZE,
                                      &(uam_map_attrs){ .name = "vga-mem" })) != UAM_OK)
        return st;
    return vga_presenter_add(m, cfg, key, board, vga);
}

/* -o window=1: two windows a register places (the header above). */
#define RV32TEST_WINCTL_BASE  UINT64_C(0x10050000)
#define RV32TEST_WIN_AREA     UINT64_C(0x20000000)
#define RV32TEST_WINRAM_AREA  UINT64_C(0x21000000)
#define RV32TEST_WIN_SIZE     UINT64_C(0x1000)

typedef struct winregs {
    uam_device dev;
    uint32_t   reg[16];
} winregs;

static uam_status winregs_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    *val = UAM_CONTAINER_OF(dev, winregs, dev)->reg[(off >> 2) & 15];
    return UAM_OK;
}

static uam_status winregs_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    UAM_CONTAINER_OF(dev, winregs, dev)->reg[(off >> 2) & 15] = (uint32_t)val;
    return UAM_OK;
}

static void winregs_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    memset(UAM_CONTAINER_OF(uam_device_of(brick), winregs, dev)->reg, 0, sizeof(uint32_t) * 16);
}

static void winregs_save(uam_brick *brick, uam_state_writer *w)
{
    const winregs *g = UAM_CONTAINER_OF(uam_device_of(brick), winregs, dev);
    for (unsigned i = 0; i < 16; i++)
        uam_state_put_u32(w, g->reg[i]);
}

static void winregs_restore(uam_brick *brick, uam_state_reader *r)
{
    winregs *g = UAM_CONTAINER_OF(uam_device_of(brick), winregs, dev);
    for (unsigned i = 0; i < 16; i++)
        g->reg[i] = uam_state_get_u32(r);
}

static const uam_device_ops winregs_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,winregs", .reset = winregs_reset,
               .save = winregs_save, .restore = winregs_restore },
    .read = winregs_read, .write = winregs_write,
};

typedef struct winctl {
    uam_device  dev;
    uam_space  *space;
    uam_region *win[2];   /* "win", "winram": looked up when first placed */
    uint32_t    ctl[2];
} winctl;

/* Window i where control word v says: moved to its slot, then on or off. */
static void winctl_place(winctl *c, unsigned i, uint32_t v)
{
    static const char *const names[2] = { "win", "winram" };
    static const uint64_t areas[2] = { RV32TEST_WIN_AREA, RV32TEST_WINRAM_AREA };
    if (!c->win[i] && !(c->win[i] = uam_space_region(c->space, names[i])))
        return;
    uam_space_region_move(c->space, c->win[i], areas[i] + RV32TEST_WIN_SIZE * ((v >> 4) & 15));
    uam_space_region_enable(c->space, c->win[i], v & 1);
}

static uam_status winctl_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    *val = off < 8 ? UAM_CONTAINER_OF(dev, winctl, dev)->ctl[off >> 2] : 0;
    return UAM_OK;
}

static uam_status winctl_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    winctl *c = UAM_CONTAINER_OF(dev, winctl, dev);
    if (off < 8) {
        c->ctl[off >> 2] = (uint32_t)val & 0xF1u;
        winctl_place(c, (unsigned)(off >> 2), c->ctl[off >> 2]);
    }
    return UAM_OK;
}

static void winctl_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    winctl *c = UAM_CONTAINER_OF(uam_device_of(brick), winctl, dev);
    for (unsigned i = 0; i < 2; i++)
        winctl_place(c, i, c->ctl[i] = 0);
}

static void winctl_save(uam_brick *brick, uam_state_writer *w)
{
    const winctl *c = UAM_CONTAINER_OF(uam_device_of(brick), winctl, dev);
    uam_state_put_u32(w, c->ctl[0]);
    uam_state_put_u32(w, c->ctl[1]);
}

/* The registers only: the windows' places are not derived again from them here (the
 * snapshot's places put them back, before this runs). */
static void winctl_restore(uam_brick *brick, uam_state_reader *r)
{
    winctl *c = UAM_CONTAINER_OF(uam_device_of(brick), winctl, dev);
    c->ctl[0] = uam_state_get_u32(r);
    c->ctl[1] = uam_state_get_u32(r);
}

static const uam_device_ops winctl_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,winctl", .reset = winctl_reset,
               .save = winctl_save, .restore = winctl_restore },
    .read = winctl_read, .write = winctl_write,
};

static uam_status window_add(uam_machine *m, const uam_board_config *cfg)
{
    const char *v = uam_board_config_option(cfg, "window");
    if (!v || !strcmp(v, "0"))
        return UAM_OK;
    if (strcmp(v, "1")) {
        uam_log(UAM_LOG_ERROR, "rv32-test", "bad -o window=%s: 1 or 0", v);
        return UAM_ERR_INVALID;
    }
    uam_space *space = uam_machine_space(m);
    winregs *g = uam_device_new(m, "winregs", sizeof(*g), &winregs_ops);
    winctl *c = uam_device_new(m, "winctl", sizeof(*c), &winctl_ops);
    if (!g || !c)
        return UAM_ERR_INVALID;
    c->space = space;
    const uam_map_attrs off = { .disabled = true, .name = "win" };
    uam_status st;
    if ((st = uam_space_map_device(space, &c->dev, RV32TEST_WINCTL_BASE, 0x100, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, &g->dev, RV32TEST_WIN_AREA, RV32TEST_WIN_SIZE,
                                      &off)) != UAM_OK)
        return st;
    return uam_space_map_ram_ex(space, "winram", RV32TEST_WINRAM_AREA, RV32TEST_WIN_SIZE,
                                &(uam_map_attrs){ .disabled = true }, NULL);
}

/* -o PREFIXslot=1 (PREFIX "" or "M/"): a slot, two cards for it and its control (card.h). */
#define RV32TEST_SLOTCTL_BASE UINT64_C(0x10060000)
#define RV32TEST_SLOT_BASE    UINT64_C(0x22000000)

/* -o PREFIXWHAT=1: asked for (*on). Anything but 1 or 0 is refused. */
static uam_status asked(const uam_board_config *cfg, const char *prefix, const char *what,
                        const char *board, bool *on)
{
    char key[UAM_NAME_MAX + 16];
    snprintf(key, sizeof(key), "%s%s", prefix, what);
    const char *v = uam_board_config_option(cfg, key);
    *on = v && !strcmp(v, "1");
    if (!v || *on || !strcmp(v, "0"))
        return UAM_OK;
    uam_log(UAM_LOG_ERROR, board, "bad -o %s=%s: 1 or 0", key, v);
    return UAM_ERR_INVALID;
}

static uam_status slot_add(uam_machine *m, const uam_board_config *cfg, const char *prefix,
                           const char *board)
{
    bool on;
    const uam_status ask = asked(cfg, prefix, "slot", board, &on);
    if (!on)
        return ask;
    uam_space *space = uam_machine_space(m);
    uam_slot *s = test_card_slot(m, "slot0", space, RV32TEST_SLOT_BASE);
    uam_device *ctl = s ? test_slotctl_create(m, "slotctl", s) : NULL;
    uam_status st;
    if (!ctl)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, ctl, RV32TEST_SLOTCTL_BASE, 0x100, NULL)) != UAM_OK
        || (st = uam_wire_named(m, "slot0:irq", "plic:in21")) != UAM_OK
        || (st = uam_wire_named(m, "slotctl:irq", "plic:in22")) != UAM_OK
        || (st = uam_wire_named(m, "slot0:present", "slotctl:present")) != UAM_OK
        || (st = uam_wire_named(m, "slotctl:hold", "slot0:hold")) != UAM_OK
        || (st = uam_port_join_named(m, "slotctl:total", "slot0:total")) != UAM_OK)
        return st;
    return uam_port_join_named(m, "slot0:tick", "slotctl:tick");
}

/* -o PREFIXi2c=1: an I2C bus, its controller, memories and a slot at one of its positions
 * (i2c_dev.h), with the slot's control. */
#define RV32TEST_I2CCTL_BASE     UINT64_C(0x10070000)
#define RV32TEST_I2CSLOTCTL_BASE UINT64_C(0x10071000)

static uam_status i2c_add(uam_machine *m, const uam_board_config *cfg, const char *prefix,
                          const char *board)
{
    bool on;
    uam_status st = asked(cfg, prefix, "i2c", board, &on);
    if (!on)
        return st;
    uam_space *space = uam_machine_space(m);
    uam_slot *s = test_i2c_add(m);
    uam_device *ctl = s ? test_slotctl_create(m, "i2cslotctl", s) : NULL;
    if (!ctl)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, uam_brick_device(uam_machine_find(m, "i2cctl")),
                                   RV32TEST_I2CCTL_BASE, TEST_I2CCTL_SIZE, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, ctl, RV32TEST_I2CSLOTCTL_BASE, 0x100, NULL)) != UAM_OK
        || (st = uam_wire_named(m, "i2cctl:irq", "plic:in23")) != UAM_OK
        || (st = uam_wire_named(m, "i2cslotctl:irq", "plic:in24")) != UAM_OK)
        return st;
    return uam_wire_named(m, "i2cslot:present", "i2cslotctl:present");
}

/* -o PREFIXspi=1: an SPI bus, its controller, memories and a slot at one of its positions
 * (spi_dev.h), with the slot's control, a pin of which selects position 2. */
#define RV32TEST_SPICTL_BASE     UINT64_C(0x10080000)
#define RV32TEST_SPISLOTCTL_BASE UINT64_C(0x10081000)

static uam_status spi_add(uam_machine *m, const uam_board_config *cfg, const char *prefix,
                          const char *board)
{
    bool on;
    uam_status st = asked(cfg, prefix, "spi", board, &on);
    if (!on)
        return st;
    uam_space *space = uam_machine_space(m);
    uam_slot *s = test_spi_add(m);
    uam_device *ctl = s ? test_slotctl_create(m, "spislotctl", s) : NULL;
    if (!ctl)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, uam_brick_device(uam_machine_find(m, "spictl")),
                                   RV32TEST_SPICTL_BASE, TEST_SPICTL_SIZE, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, ctl, RV32TEST_SPISLOTCTL_BASE, 0x100, NULL)) != UAM_OK
        || (st = uam_wire_named(m, "spictl:irq", "plic:in25")) != UAM_OK
        || (st = uam_wire_named(m, "spislotctl:irq", "plic:in26")) != UAM_OK
        || (st = uam_wire_named(m, "spislotctl:hold", "spi0:select2")) != UAM_OK)
        return st;
    return uam_wire_named(m, "spislot:present", "spislotctl:present");
}

/* -o PREFIXdisk=1: a disk whose drive has two media (disk.h), named after the machine where
 * there are several. */
#define RV32TEST_DISK_BASE UINT64_C(0x10090000)

static uam_status disk_add(uam_machine *m, const uam_board_config *cfg, const char *prefix,
                           const char *board)
{
    bool on;
    uam_status st = asked(cfg, prefix, "disk", board, &on);
    if (!on)
        return st;
    char stores[UAM_NAME_MAX];
    snprintf(stores, sizeof(stores), "%s%s", *prefix ? uam_machine_name(m) : "",
             *prefix ? "." : "");
    uam_device *dev = test_disk_add(m, stores);
    if (!dev)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(uam_machine_space(m), dev, RV32TEST_DISK_BASE, TEST_DISK_SIZE,
                                   NULL)) != UAM_OK)
        return st;
    return uam_wire_named(m, "disk0:irq", "plic:in27");
}

/* -o PREFIXcalls=1: calls answered (uam/calls.h). */
typedef struct callsrv {
    uam_device dev;
    uam_clock *clock;
    uam_timer  timer;
    uam_signal irq;
    uint32_t   sum, breaks;
} callsrv;

static void callsrv_fire(void *ctx) { uam_signal_set(&((callsrv *)ctx)->irq, 1); }
static void callsrv_seal(uam_brick *b)
{
    callsrv *s = UAM_CONTAINER_OF(uam_device_of(b), callsrv, dev);
    s->clock = uam_device_clock(&s->dev);
}
static void callsrv_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    callsrv *s = UAM_CONTAINER_OF(uam_device_of(b), callsrv, dev);
    uam_clock_cancel(s->clock, &s->timer);
    uam_signal_set(&s->irq, 0);
    s->sum = s->breaks = 0;
}
static void callsrv_destroy(uam_brick *b)
{
    callsrv *s = UAM_CONTAINER_OF(uam_device_of(b), callsrv, dev);
    if (s->clock)
        uam_clock_cancel(s->clock, &s->timer);
}
/* (stateless: what it holds is saved with the instrument, calls_save) */
static const uam_device_ops callsrv_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-calls", .flags = UAM_BRICK_STATELESS,
               .seal = callsrv_seal, .reset = callsrv_reset, .destroy = callsrv_destroy },
};

static void calls_save(void *ctx, uam_state_writer *w)
{
    const callsrv *s = ctx;
    uam_state_put_u32(w, s->sum);
    uam_state_put_u32(w, s->breaks);
    uam_state_put_timer(w, &s->timer);
    uam_state_put_signal(w, &s->irq);
}
static void calls_restore(void *ctx, uam_state_reader *r)
{
    callsrv *s = ctx;
    s->sum = uam_state_get_u32(r);
    s->breaks = uam_state_get_u32(r);
    uam_state_get_timer(r, &s->timer);
    uam_state_get_signal(r, &s->irq);
}

static uam_call_verdict calls_answer(void *ctx, uam_hart *h, uam_call *c)
{
    callsrv *s = ctx;
    uam_space *space = uam_machine_space(uam_hart_brick(h)->machine);
    uint64_t a7, a0;
    uam_hart_reg_read(h, "a0", &a0);
    if (c->cls == UAM_CALL_BREAK) {
        uam_hart_reg_write(h, "a0", ++s->breaks);
        return UAM_CALL_ANSWERED;
    }
    uam_hart_reg_read(h, "a7", &a7);
    switch (a7) {
    case 0x100: uam_space_write(space, 0x10000000, 1, UAM_ACC_LE, a0 & 0xFF); break;
    case 0x101: a0 = s->sum = s->sum * 31u + (uint32_t)a0; break;
    case 0x102: a0 = (uint32_t)uam_clock_now(s->clock); break;
    case 0x103: uam_clock_arm(s->clock, &s->timer, uam_clock_now(s->clock) + a0); break;
    case 0x104: uam_signal_set(&s->irq, 0); break;
    default:    return UAM_CALL_DECLINED;
    }
    uam_hart_reg_write(h, "a0", a0);
    c->cycles = (uint32_t)(a0 % 61);
    return UAM_CALL_ANSWERED;
}

static uam_status calls_add(uam_machine *m, const uam_board_config *cfg, const char *prefix,
                            const char *board)
{
    char key[UAM_NAME_MAX + 16];
    snprintf(key, sizeof(key), "%scalls", prefix);
    const char *v = uam_board_config_option(cfg, key);
    const bool host = v && !strcmp(v, "host");
    bool on = host;
    uam_status st = host ? UAM_OK : asked(cfg, prefix, "calls", board, &on);
    if (!on)
        return st;
    callsrv *s = uam_device_new(m, "callsrv", sizeof(*s), &callsrv_ops);
    if (!s)
        return UAM_ERR_INVALID;
    uam_timer_init(&s->timer, callsrv_fire, s);
    uam_line_out(&s->dev.brick, "irq", &s->irq);
    if ((st = uam_wire_named(m, "callsrv:irq", "plic:in28")) != UAM_OK)
        return st;
    uam_instrument *i = uam_calls_create(m, "calls0", uam_hart_brick(uam_machine_hart(m, 0)),
        &(uam_calls_config){ .classes = UAM_CALL_SYSTEM | UAM_CALL_BREAK, .fn = calls_answer,
                             .ctx = s, .max_cycles = 60, .uses_host = host, .save = calls_save,
                             .restore = calls_restore });
    return i ? uam_instrument_save_as(i, "calls0") : UAM_ERR_INVALID;
}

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
    if ((st = stopper_add(m, cfg)) != UAM_OK || (st = tone_add(w, m, cfg)) != UAM_OK
        || (st = kbd_add(w, m, cfg, "", "rv32-test")) != UAM_OK || (st = vga_mmio_add(m, cfg, "", "rv32-test")) != UAM_OK
        || (st = frames_add(m, cfg, "", "rv32-test")) != UAM_OK
        || (st = window_add(m, cfg)) != UAM_OK || (st = slot_add(m, cfg, "", "rv32-test")) != UAM_OK
        || (st = i2c_add(m, cfg, "", "rv32-test")) != UAM_OK
        || (st = spi_add(m, cfg, "", "rv32-test")) != UAM_OK
        || (st = disk_add(m, cfg, "", "rv32-test")) != UAM_OK
        || (st = calls_add(m, cfg, "", "rv32-test")) != UAM_OK)
        return st;
    return test_heap_hooks_install(m, cfg);
}

const uam_board test_board_rv32 = {
    .name = "rv32-test",
    .description = "rv32-ref plus virtio-net ports net0..net7, a message port on the link port msg0 "
                   "(--link msg0=...) and, with -o heap=BASE+SIZE, a guarded "
                   "heap behind -o malloc=ADDR, free=ADDR, realloc=ADDR, and with -o "
                   "stop-at=TICK a timer stopping the machine, with -o tone=1 a "
                   "sample-generating device, the board's audio (--audio), and with -o kbd=1 "
                   "an 8042 keyboard controller taking the board's input (--input), and with "
                   "-o window=1 two windows a register places, and with -o slot=1 a slot "
                   "\"slot0\" for the cards card and card2, and with -o i2c=1 an I2C bus "
                   "\"i2c0\", with -o spi=1 an SPI bus \"spi0\", each with memories and a slot "
                   "at a position, and with -o disk=1 a disk \"disk0\" of two media, and "
                   "with -o calls=1 calls answered (tests only)",
    .build = rv32_test_build,
};

/* ---- rv32-mips-test ---------------------------------------------------------- */

#define MIXED_RAM_SIZE   (UINT64_C(1) << 20)
#define MIXED_TEST_BASE  UINT64_C(0x00100000)
#define MIXED_UART_BASE  UINT64_C(0x10000000)
#define MIXED_RV_ENTRY   UINT64_C(0x00010000)

static uam_chardev *pair_console(uam_world *w, const char *name);

/* The machine `name`: with `twin` one of the two of -o twice=1, its console the world's
 * /NAME.console and its RV32 image --image NAME=PATH; else the board's one, its console
 * and RV32 image the runner's. */
static uam_status mixed_machine(uam_world *w, const uam_board_config *cfg, const char *name,
                                bool twin)
{
    const char *mips_image = uam_board_config_image(cfg, "mips");
    const char *rv_image = twin ? uam_board_config_image(cfg, name) : NULL;
    if (!mips_image || (twin && !rv_image)) {
        uam_log(UAM_LOG_ERROR, "rv32-mips-test", "the %s hart's image: --image %s=PATH",
                mips_image ? "RV32" : "MIPS", mips_image ? name : "mips");
        return UAM_ERR_INVALID;
    }
    uam_machine *m = uam_machine_new(w, name);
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
    uam_device *uart = uam_uart16550_create(m, "uart0", twin ? pair_console(w, name) : cfg->console);
    if (st != UAM_OK || (st = made(test)) != UAM_OK || (st = made(uart)) != UAM_OK
        || (st = uam_space_map_device(space, test, MIXED_TEST_BASE, UAM_TEST_FINISHER_SIZE,
                                      NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = uam_space_map_device(space, uart, MIXED_UART_BASE, UAM_UART16550_SIZE,
                                      NULL)) != UAM_OK)
        return st;
    uam_image_info info;
    if (twin && (st = uam_machine_add_image(m, rv, rv_image, 0, &info)) != UAM_OK)
        return st;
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

/* -o twice=1: two such machines, a and b, side by side (nothing joins them), each with its
 * RV32 image --image a=PATH, --image b=PATH and the MIPS one --image mips=PATH, a world's
 * consoles: a board of several machines of several harts (tests/world/world-harts.sh). */
static uam_status rv32_mips_test_build(uam_world *w, const uam_board_config *cfg)
{
    if (!uam_board_config_option(cfg, "twice"))
        return mixed_machine(w, cfg, "main", false);
    uam_status st = mixed_machine(w, cfg, "a", true);
    return st == UAM_OK ? mixed_machine(w, cfg, "b", true) : st;
}

const uam_board test_board_rv32_mips = {
    .name = "rv32-mips-test",
    .description = "an RV32 hart and a big-endian MIPS32 hart sharing RAM, each from its own "
                   "image (the RV32 one the runner's, --image mips=PATH; -o clock=insn|unit, "
                   "and with unit -o mips-div=N, the MIPS hart at 1/N of the rate; -o twice=1: "
                   "two such machines a and b, --image a=PATH and b=PATH; tests only)",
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

/* ---- pair-test, rv32-mips-pair-test: boards of two machines ------------------------------ */

/*
 * The test boards of several machines (REDESIGN 21.11), each machine its own, joined three
 * ways, as uam-run runs them (docs/link.md, "Several machines in one process"):
 *
 *   a link bus      each machine's message port msg0 (rv32-test's device) on a link port of
 *                   the world, bus "words", latency 20 us: the bus and latency of
 *                   tests/link/hub-trace.sh's words scenario, so the same two machines can
 *                   run as two processes on an exact hub
 *   cross wires     each machine's doorbell "bell" (below): its output ring drives the other
 *                   machine's bell input, a cross wire of latency 1 us each way
 *   a remote window the second machine's space maps 64 KiB of the first machine's RAM
 *                   (0x80F00000): the second reads and writes the first's memory
 *
 * The machines take their images by name, --image MACHINE=PATH (each placed at every
 * reset, entry as linked), their consoles from the runner's --console MACHINE/SPEC (the
 * world's backend "/MACHINE.console"; none: output discarded), their network ports from
 * --nic MACHINE/netN=SPEC and their options as -o MACHINE/KEY=VALUE.
 *
 * "pair-test": machines a and b, each rv32-test's machine (rv32-ref's devices at its
 * addresses, the virtio-net slots netN with -o M/netN.mac=, msg0 at 0x10010000) plus the
 * bell at 0x10020000 (irq to PLIC source 20); b's window onto a at 0x40000000. The
 * firmware is tests/firmware/pairtest.c (pairtest-a.elf, pairtest-b.elf), or linktest.elf
 * on both for the equivalence with two processes (tests/world/world-hub.sh), or fuzzpair.c
 * for the fuzz harness (fuzzpair-a.elf under test on a, fuzzpair-b.elf beside it). -o
 * join=none leaves out every join between a and b (each msg0 on a bus of its own, no bells
 * across, no window): two machines side by side; -o only=a builds machine a alone (a world
 * of one). The fuzz bench compares those (tests/bench/wbench.c, fuzz). A slot is
 * plugged by --nic M/netN=SPEC, or onto a link port of the world called netN by
 * -o M/netN.bus=BUS (and -o M/netN.latency=TIME, default 0): frames between the machines,
 * as --nic netN=link:PORT between processes. With join=none and net0 of both on one bus,
 * a and b are two thread groups that talk (uam-run --threads, tests/world/world-threads.sh);
 * -o arbitrated=BUS declares the world's bus BUS arbitrated, which --threads refuses.
 * -o M/vga=1 places a VGA in machine M (its ports at 0x10040000, its window at 0x10100000;
 * nothing of the firmware touches it) and, with the world's video stream "/video" (uam-run
 * --video SINK), the VGA presenter at -o M/vga-hz=N frames a second (default 60).
 * -o M/kbd=1 places rv32-test's 8042 in machine M, at its addresses, taking the world's
 * input stream "/input" (uam-run --input FILE; one machine can). Its firmware is kbdtest.c.
 * -o M/slot=1 puts rv32-test's slot0, its two cards and its slot control in machine M, and
 * -o M/i2c=1 its I2C bus with what is on it, -o M/spi=1 its SPI bus, -o M/disk=1 its disk, whose media
 * are M.red and M.blue.
 *
 * "rv32-mips-pair-test": machine rv as a's above, and machine mips, a big-endian MIPS32
 * at 80 MHz (rv at 100 MHz): 1 MiB of RAM at physical 0, the finisher at 0x00100000, the
 * console's UART at 0x10000000, msg0 at 0x10010000, the bell at 0x10020000 (its irq left
 * unconnected: the MIPS side polls) and the window onto rv's RAM at 0x10100000, reached
 * through kseg1. The firmware is pairtest-a.elf on rv and tests/firmware-mips/pairtest.c
 * on mips.
 *
 * The bell:
 *   +0  write: bit 0 is the level of the output ring
 *   +4  read: how many rising edges reached the input in
 *   +8  write: acknowledge: the output irq goes low (a rising edge raises it)
 *   +12 read: the level of in
 */
#define RV32TEST_DRAM_BASE UINT64_C(0x80000000)
#define RV32TEST_DRAM_SIZE (UINT64_C(128) << 20)
#define PAIR_MSG_LATENCY   UINT64_C(20000000)    /* 20 us, in ps */
#define PAIR_WIRE_LATENCY  UINT64_C(1000000)     /* 1 us */
#define PAIR_BELL_BASE     UINT64_C(0x10020000)
#define PAIR_BELL_IRQ      20u
#define PAIR_WIN_OWNER     UINT64_C(0x80F00000)  /* in the first machine's RAM */
#define PAIR_WIN_SIZE      UINT64_C(0x10000)
#define PAIR_RV_WIN_BASE   UINT64_C(0x40000000)
#define PAIR_MIPS_WIN_BASE UINT64_C(0x10100000)
#define PAIR_MIPS_HZ       UINT64_C(80000000)

typedef struct bell {
    uam_device dev;
    uam_signal ring, irq;
    uint32_t   edges;
    int        in;
} bell;

static void bell_sink(void *ctx, unsigned input, int level)
{
    (void)input;
    bell *b = ctx;
    if (level && !b->in) {
        b->edges++;
        uam_signal_set(&b->irq, 1);
    }
    b->in = level != 0;
}

static uam_status bell_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    const bell *b = UAM_CONTAINER_OF(dev, bell, dev);
    *val = off == 4 ? b->edges : off == 12 ? (uint64_t)b->in : 0;
    return UAM_OK;
}

static uam_status bell_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    bell *b = UAM_CONTAINER_OF(dev, bell, dev);
    if (off == 0)
        uam_signal_set(&b->ring, (int)(val & 1));
    else if (off == 8)
        uam_signal_set(&b->irq, 0);
    return UAM_OK;
}

static void bell_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    bell *b = UAM_CONTAINER_OF(uam_device_of(brick), bell, dev);
    b->edges = 0;
    uam_signal_set(&b->ring, 0);
    uam_signal_set(&b->irq, 0);
}

static void bell_save(uam_brick *brick, uam_state_writer *w)
{
    const bell *b = UAM_CONTAINER_OF(uam_device_of(brick), bell, dev);
    uam_state_put_u32(w, b->edges);
    uam_state_put_bool(w, b->in);
    uam_state_put_bool(w, b->ring.level);
    uam_state_put_bool(w, b->irq.level);
}

static void bell_restore(uam_brick *brick, uam_state_reader *r)
{
    bell *b = UAM_CONTAINER_OF(uam_device_of(brick), bell, dev);
    b->edges = uam_state_get_u32(r);
    b->in = uam_state_get_bool(r);
    b->ring.level = uam_state_get_bool(r);
    b->irq.level = uam_state_get_bool(r);
}

static const uam_device_ops bell_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,bell", .reset = bell_reset,
               .save = bell_save, .restore = bell_restore },
    .read = bell_read, .write = bell_write,
};

static bell *bell_create(uam_machine *m)
{
    bell *b = uam_device_new(m, "bell", sizeof(*b), &bell_ops);
    if (!b)
        return NULL;
    uam_line_out(&b->dev.brick, "ring", &b->ring);
    uam_line_out(&b->dev.brick, "irq", &b->irq);
    uam_line_in(&b->dev.brick, "in", bell_sink, b, 0);
    return b;
}

/* Machine `name`'s console: the world's backend "/NAME.console" (NULL: none, output
 * discarded). */
static uam_chardev *pair_console(uam_world *w, const char *name)
{
    char path[UAM_NAME_MAX + 16];
    snprintf(path, sizeof(path), "/%s.console", name);
    return uam_brick_chardev(uam_world_find(w, path));
}

/* The image --image NAME=PATH, placed through hart h at every reset, the hart's reset pc
 * its entry. */
static uam_status pair_image(const char *board, uam_machine *m, uam_hart *h,
                             const uam_board_config *cfg)
{
    const char *path = uam_board_config_image(cfg, uam_machine_name(m));
    if (!path) {
        uam_log(UAM_LOG_ERROR, board, "machine %s's image: --image %s=PATH", uam_machine_name(m),
                uam_machine_name(m));
        return UAM_ERR_INVALID;
    }
    uam_image_info info;
    uam_status st = uam_machine_add_image(m, h, path, 0, &info);
    if (st == UAM_OK)
        uam_hart_set_reset_pc(h, info.entry);
    return st;
}

/* The message port msg0 of machine m on the world's bus "words", and the bell (attrs: their
 * mappings'). */
static uam_status pair_ports(uam_machine *m, bell **out, const uam_map_attrs *attrs,
                             const char *bus)
{
    uam_link_port *port = uam_machine_add_link_port(m, "msg0", bus, PAIR_MSG_LATENCY);
    uam_device *msg = port ? msgport_create(m, "msg0", port) : NULL;
    bell *b = bell_create(m);
    uam_status st = made(msg);
    if (st == UAM_OK)
        st = made(b ? &b->dev : NULL);
    if (st == UAM_OK)
        st = uam_space_map_device(uam_machine_space(m), msg, MSGPORT_BASE, 0x1000, attrs);
    if (st == UAM_OK)
        st = uam_space_map_device(uam_machine_space(m), &b->dev, PAIR_BELL_BASE, 0x100, attrs);
    *out = b;
    return st;
}

/* rv32-test's machine called `name` (rv32-ref's devices, the virtio-net slots), with msg0
 * and the bell, its image --image NAME=PATH. */
static uam_status pair_rv32(uam_world *w, const uam_board_config *cfg, const char *board,
                            const char *name, uam_machine **out, bell **bl, const char *words)
{
    uam_machine *m = uam_machine_new(w, name);
    *out = m;
    uam_hart *h = m ? uam_machine_add_hart(m, "hart0", &uam_isa_rv32) : NULL;
    if (!h)
        return UAM_ERR_INVALID;
    uam_machine_set_board_name(m, board);
    uam_machine_set_reset_pc(m, RV32TEST_DRAM_BASE);
    uam_space *space = uam_machine_space(m);
    uam_status st = uam_space_map_ram(space, "dram", RV32TEST_DRAM_BASE, RV32TEST_DRAM_SIZE);
    uam_device *test = uam_test_finisher_create(m, "test");
    uam_device *clint = uam_clint_create(m, "clint", 1);
    uam_device *plic = uam_plic_create(m, "plic", 96, 2);
    uam_device *uart = uam_uart16550_create(m, "uart0", pair_console(w, name));
    if (st != UAM_OK || (st = made(test)) != UAM_OK || (st = made(clint)) != UAM_OK
        || (st = made(plic)) != UAM_OK || (st = made(uart)) != UAM_OK
        || (st = uam_space_map_device(space, test, 0x00100000, UAM_TEST_FINISHER_SIZE, NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = uam_space_map_device(space, clint, 0x02000000, UAM_CLINT_SIZE, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, plic, 0x0C000000, UAM_PLIC_SIZE, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, uart, 0x10000000, UAM_UART16550_SIZE, NULL)) != UAM_OK
        || (st = uam_wire_named(m, "clint:msip0", "hart0:msi")) != UAM_OK
        || (st = uam_wire_named(m, "clint:mtip0", "hart0:mti")) != UAM_OK
        || (st = uam_wire_named(m, "plic:ctx0", "hart0:mei")) != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", "plic:in10")) != UAM_OK
        || (st = uam_board_add_uart_input(m, "uart0", uart)) != UAM_OK)
        return st;
    for (unsigned i = 0; i < RV32TEST_VIRTIO_COUNT; i++) {
        char port[UAM_NAME_MAX + 8], key[UAM_NAME_MAX + 16], in[16];
        snprintf(port, sizeof(port), "%s/net%u", name, i);
        snprintf(key, sizeof(key), "%s/net%u.mac", name, i);
        uam_netdev *nd = uam_board_config_netdev(cfg, port);
        const char *opt = uam_board_config_option(cfg, key);
        /* -o NAME/netN.bus=BUS[,NAME/netN.latency=TIME]: the slot on a link port of the
         * world (frames keep their length), as --nic netN=link:PORT on a board of one */
        snprintf(key, sizeof(key), "%s/net%u.bus", name, i);
        const char *bus = uam_board_config_option(cfg, key);
        snprintf(key, sizeof(key), "%s/net%u.latency", name, i);
        const char *lat = uam_board_config_option(cfg, key);
        snprintf(key, sizeof(key), "%s/net%u.mac", name, i);
        if (bus && !nd) {
            uint64_t ps = 0;
            if (lat && !uam_link_parse_time(lat, &ps)) {
                uam_log(UAM_LOG_ERROR, board, "bad %s/net%u.latency '%s'", name, i, lat);
                return UAM_ERR_INVALID;
            }
            char pn[16], bn[UAM_NAME_MAX + 16];
            snprintf(pn, sizeof(pn), "net%u", i);
            snprintf(bn, sizeof(bn), "%s.net%u", name, i);
            uam_link_port *lp = uam_machine_add_link_port(m, pn, bus, ps);
            nd = lp ? uam_netdev_link_create(w, bn, lp) : NULL;
            if (!nd)
                return UAM_ERR_INVALID;
        }
        if (!nd)
            continue;   /* unplugged: nothing in this slot */
        uint8_t mac[6] = { 0x02, 0x75, 0x61, 0x6d, 0x01, (uint8_t)i };
        unsigned b[6];
        if (opt) {
            if (sscanf(opt, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
                uam_log(UAM_LOG_ERROR, board, "bad %s '%s'", key, opt);
                return UAM_ERR_INVALID;
            }
            for (int k = 0; k < 6; k++)
                mac[k] = (uint8_t)b[k];
        }
        uam_device *dev = uam_virtio_net_create(m, virtio_names[i], space, nd, mac);
        snprintf(in, sizeof(in), "in%u", RV32TEST_VIRTIO_IRQ + i);
        if ((st = made(dev)) != UAM_OK
            || (st = uam_space_map_device(space, dev, RV32TEST_VIRTIO_BASE + i * RV32TEST_VIRTIO_STRIDE,
                                          UAM_VIRTIO_MMIO_SIZE, NULL)) != UAM_OK
            || (st = uam_wire(uam_line_of(&dev->brick, "irq"), uam_line_of(&plic->brick, in))) != UAM_OK)
            return st;
    }
    char in[16];
    snprintf(in, sizeof(in), "plic:in%u", PAIR_BELL_IRQ);
    if ((st = pair_ports(m, bl, NULL, words)) != UAM_OK || (st = uam_wire_named(m, "bell:irq", in)) != UAM_OK)
        return st;
    char prefix[UAM_NAME_MAX + 2];
    snprintf(prefix, sizeof(prefix), "%s/", name);
    if ((st = vga_mmio_add(m, cfg, prefix, board)) != UAM_OK
        || (st = frames_add(m, cfg, prefix, board)) != UAM_OK
        || (st = kbd_add(w, m, cfg, prefix, board)) != UAM_OK
        || (st = slot_add(m, cfg, prefix, board)) != UAM_OK
        || (st = i2c_add(m, cfg, prefix, board)) != UAM_OK
        || (st = spi_add(m, cfg, prefix, board)) != UAM_OK
        || (st = disk_add(m, cfg, prefix, board)) != UAM_OK)
        return st;
    return pair_image(board, m, h, cfg);
}

/* The bells rung across, both ways. */
static uam_status pair_bells(bell *x, bell *y)
{
    uam_status st = uam_wire_cross(uam_line_of(&x->dev.brick, "ring"),
                                   uam_line_of(&y->dev.brick, "in"), PAIR_WIRE_LATENCY);
    return st != UAM_OK ? st : uam_wire_cross(uam_line_of(&y->dev.brick, "ring"),
                                              uam_line_of(&x->dev.brick, "in"), PAIR_WIRE_LATENCY);
}

static uam_status pair_test_build(uam_world *w, const uam_board_config *cfg)
{
    uam_machine *a, *b;
    bell *ba, *bb;
    const char *join = uam_board_config_option(cfg, "join"), *only = uam_board_config_option(cfg, "only");
    /* -o arbitrated=BUS: the world's bus BUS arbitrated (uam-run --threads refuses it) */
    const char *arb = uam_board_config_option(cfg, "arbitrated");
    const bool apart = join && !strcmp(join, "none");
    if ((join && !apart) || (only && strcmp(only, "a")) || (arb && !arb[0])) {
        uam_log(UAM_LOG_ERROR, "pair-test", "-o join=none, -o only=a and -o arbitrated=BUS are "
                "the options");
        return UAM_ERR_INVALID;
    }
    uam_status ast = arb ? uam_link_hub_add_bus(uam_world_link_hub(w), arb, UAM_LINK_ARBITRATED, 0)
                         : UAM_OK;
    if (ast != UAM_OK)
        return ast;
    uam_status st = pair_rv32(w, cfg, "pair-test", "a", &a, &ba, apart ? "words-a" : "words");
    if (st != UAM_OK || only)
        return st;
    st = pair_rv32(w, cfg, "pair-test", "b", &b, &bb, apart ? "words-b" : "words");
    if (st != UAM_OK || apart)
        return st;
    st = pair_bells(ba, bb);
    if (st == UAM_OK)
        st = uam_space_map_remote(uam_machine_space(b), "win", PAIR_RV_WIN_BASE, PAIR_WIN_SIZE,
                                  uam_machine_space(a), PAIR_WIN_OWNER, NULL);
    return st;
}

const uam_board test_board_pair = {
    .name = "pair-test",
    .description = "two RV32 machines, a and b (rv32-test's machine each, --image a=PATH, "
                   "--image b=PATH), joined by a link bus, cross wires and b's window onto a "
                   "(tests only)",
    .build = pair_test_build,
};

static uam_status rv32_mips_pair_build(uam_world *w, const uam_board_config *cfg)
{
    static const char board[] = "rv32-mips-pair-test";
    uam_machine *rv, *mp;
    bell *brv, *bmp;
    uam_status st = pair_rv32(w, cfg, board, "rv", &rv, &brv, "words");
    if (st != UAM_OK)
        return st;
    mp = uam_machine_new(w, "mips");
    uam_hart *h = mp ? uam_machine_add_hart(mp, "hart0", &uam_isa_mips32) : NULL;
    if (!h || uam_hart_set_big_endian(h, true) != UAM_OK)
        return UAM_ERR_INVALID;
    uam_machine_set_board_name(mp, board);
    if ((st = uam_clock_set_hz(uam_machine_clock(mp), PAIR_MIPS_HZ)) != UAM_OK)
        return st;
    uam_space *space = uam_machine_space(mp);
    st = uam_space_map_ram(space, "ram", 0, UINT64_C(1) << 20);
    uam_device *test = uam_test_finisher_create(mp, "test");
    uam_device *uart = uam_uart16550_create(mp, "uart0", pair_console(w, "mips"));
    /* its registers in the hart's byte order: a word reads as written */
    static const uam_map_attrs be = { .endian = UAM_ACC_BE };
    if (st != UAM_OK || (st = made(test)) != UAM_OK || (st = made(uart)) != UAM_OK
        || (st = uam_space_map_device(space, test, 0x00100000, UAM_TEST_FINISHER_SIZE, &be)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(mp), "status"))) != UAM_OK
        || (st = uam_space_map_device(space, uart, 0x10000000, UAM_UART16550_SIZE, NULL)) != UAM_OK
        || (st = pair_ports(mp, &bmp, &be, "words")) != UAM_OK
        || (st = pair_bells(brv, bmp)) != UAM_OK
        || (st = uam_space_map_remote(space, "win", PAIR_MIPS_WIN_BASE, PAIR_WIN_SIZE,
                                      uam_machine_space(rv), PAIR_WIN_OWNER, NULL)) != UAM_OK)
        return st;
    return pair_image(board, mp, h, cfg);
}

const uam_board test_board_rv32_mips_pair = {
    .name = "rv32-mips-pair-test",
    .description = "an RV32 machine rv and a big-endian MIPS32 machine mips at another clock "
                   "rate (--image rv=PATH, --image mips=PATH), joined as pair-test's (tests only)",
    .build = rv32_mips_pair_build,
};
