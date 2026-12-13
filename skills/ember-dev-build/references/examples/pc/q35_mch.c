/*
 * q35_mch.c - Q35-class memory controller hub, PCI 00:00.0 (q35_mch.h).
 *
 * The pattern for any chipset decode: the device owns its regions (mapped disabled at
 * create, each under a name of its own; there from sealing on, when its seal op takes
 * them), and a configuration-space write moves or switches them with
 * uam_space_region_move / uam_space_region_enable; restore rebuilds the decode from the
 * restored configuration space (the PCI bus device saves cfg[]). Translated code is
 * revalidated by ember after every decode change.
 * Adapted from q35_uefi_emu; local emulation model, not part of ember.
 */
#include <stdlib.h>

#include "q35_mch.h"
#include "uam/regs.h"

const uam_port_type q35_port_smram = { .name = "q35-smram" };

enum {
    MCH_MCHBAR = 0x48, MCH_GGC = 0x52, MCH_DEVEN = 0x54, MCH_PCIEXBAR = 0x60, MCH_DMIBAR = 0x68,
    MCH_PAM0 = 0x90, MCH_SMRAM = 0x9D, MCH_ESMRAMC = 0x9E, MCH_TOM = 0xA0, MCH_TOUUD = 0xA2,
    MCH_GBSM = 0xA4, MCH_BGSM = 0xA8, MCH_TSEGMB = 0xAC, MCH_TOLUD = 0xB0,
};
enum { SMRAM_D_OPEN = 0x40, SMRAM_D_CLS = 0x20, SMRAM_D_LCK = 0x10, SMRAM_G_SMRAME = 0x08 };
enum { ESMRAMC_H_SMRAME = 0x80, ESMRAMC_T_EN = 0x01 };

#define OVERLAY_PRIO 5   /* above RAM */

/* BIOS-area segments behind PAM: base, size, PAM register, nibble (0 low, 1 high) */
static const struct { uint32_t base, size; uint8_t reg, hi; } pam_seg[] = {
    { 0xE0000, 0x4000, MCH_PAM0 + 5, 0 }, { 0xE4000, 0x4000, MCH_PAM0 + 5, 1 },
    { 0xE8000, 0x4000, MCH_PAM0 + 6, 0 }, { 0xEC000, 0x4000, MCH_PAM0 + 6, 1 },
    { 0xF0000, 0x10000, MCH_PAM0, 1 },
};
#define N_PAM UAM_ARRAY_LEN(pam_seg)

typedef struct mch {
    uam_device     dev;        /* owns the function; also the "nothing here" device */
    uam_pci_func   fn;
    uam_space     *sys;
    uam_pci_bus   *pci;
    q35_port_smram_ref smram;  /* port "smram" */
    const char    *flash;      /* the boot flash's region name (cfg->boot_flash) */
    uint64_t       low_ram_top;
    uam_region    *ecam[3];    /* the ECAM window per length: 256, 128, 64 MiB */
    uam_region    *pam[N_PAM];
    uam_region    *aseg;
    uam_region    *tseg[3];    /* 1, 2, 8 MiB */
} mch;

/* SMRAM windows of the SMM view, the same for every processor */
enum { WIN_ASEG = 0, WIN_TSEG = 1 };

static mch *from_dev(uam_device *d) { return UAM_CONTAINER_OF(d, mch, dev); }
static mch *from_fn(uam_pci_func *f) { return f->ctx; }

/* ---- the "nothing here" device: reads all ones, ignores writes ----------- */

static uam_status none_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off;
    *val = size >= 8 ? ~0ull : (1ull << (8 * size)) - 1;
    return UAM_OK;
}

static uam_status none_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)d; (void)off; (void)size; (void)v;
    return UAM_OK;
}

/* ---- decode updates ------------------------------------------------------ */

static const char *const ecam_name[3] = { "mch.ecam256m", "mch.ecam128m", "mch.ecam64m" };
static const uint64_t ecam_size[3] = { 256ull << 20, 128ull << 20, 64ull << 20 };

static void update_ecam(mch *m)
{
    uint64_t bar = uam_pci_get(m->fn.cfg, MCH_PCIEXBAR, 4) |
                   (uint64_t)uam_pci_get(m->fn.cfg, MCH_PCIEXBAR + 4, 4) << 32;
    bool en = bar & 1;
    unsigned len = (bar >> 1) & 3;
    unsigned sel = len == 1 ? 1 : len == 2 ? 2 : 0;
    uint64_t base = bar & 0xFFFFFFFFFull & ~(ecam_size[sel] - 1);   /* bits 35:26..28 */
    /* One window per length, the one PCIEXBAR selects enabled where it says; a window
     * that would overlap another overlay decodes nowhere. */
    for (unsigned i = 0; i < 3; i++) {
        bool on = en && i == sel;
        if (on && (uam_space_region_move(m->sys, m->ecam[i], base) != UAM_OK
                   || uam_space_region_enable(m->sys, m->ecam[i], true) != UAM_OK))
            on = false;
        if (!on)
            uam_space_region_enable(m->sys, m->ecam[i], false);
    }
}

static void update_pam(mch *m)
{
    for (unsigned i = 0; i < N_PAM; i++) {
        if (!m->pam[i])
            continue;
        uint8_t v = m->fn.cfg[pam_seg[i].reg] >> (pam_seg[i].hi ? 4 : 0);
        /* read enable clear: reads go to the DMI side, i.e. the BIOS flash */
        uam_space_region_enable(m->sys, m->pam[i], !(v & 1));
    }
}

static uint64_t tolud(const mch *m)
{
    return (uint64_t)(uam_pci_get(m->fn.cfg, MCH_TOLUD, 2) >> 4) << 20;
}

static void set_window(mch *m, unsigned slot, uint64_t base, uint64_t size, bool data_closed)
{
    if (uam_port_joined(&m->smram.ref))
        ((const q35_port_smram_ops *)m->smram.ref.ops)->window(m->smram.ref.ctx, slot, base, size,
                                                               data_closed);
}

/*
 * SMRAM is decoded by SMIACT#, which every access carries: a processor in SMM reaches the
 * A-segment and TSEG through the SMM view (where this device mirrors low RAM), while
 * everyone else - another processor, DMA, this one outside SMM - sees the normal decode
 * below. Nothing changes on SMM entry or exit.
 */
static void update_smram(mch *m)
{
    uint8_t smram = m->fn.cfg[MCH_SMRAM], esm = m->fn.cfg[MCH_ESMRAMC];
    bool g = smram & SMRAM_G_SMRAME;
    /* the normal decode: the A-segment is legacy video space unless D_OPEN shows the RAM;
     * an enabled TSEG reads as all ones */
    uam_space_region_enable(m->sys, m->aseg, !(g && (smram & SMRAM_D_OPEN)));
    unsigned szsel = (esm >> 1) & 3;
    bool tseg_on = g && (esm & ESMRAMC_T_EN) && szsel < 3;
    static const uint64_t tsz[3] = { 1u << 20, 2u << 20, 8u << 20 };
    for (unsigned i = 0; i < 3; i++) {
        bool on = tseg_on && i == szsel;
        if (on)
            uam_space_region_move(m->sys, m->tseg[i], tolud(m) - tsz[i]);
        uam_space_region_enable(m->sys, m->tseg[i], on);
    }
    /* the SMM view: both are RAM; D_CLS sends SMM's data accesses to the A-segment to
     * video space (code still runs from SMRAM) */
    set_window(m, WIN_ASEG, g ? 0xA0000 : 0, g ? 0x20000 : 0, (smram & SMRAM_D_CLS) != 0);
    set_window(m, WIN_TSEG, tseg_on ? tolud(m) - tsz[szsel] : 0, tseg_on ? tsz[szsel] : 0, false);
}

/* ---- configuration space ------------------------------------------------- */

static void mch_config_write(uam_pci_func *f, unsigned off, unsigned size, uint32_t val)
{
    (void)val;
    mch *m = from_fn(f);
    unsigned end = off + size;
    if (off < MCH_PCIEXBAR + 8 && end > MCH_PCIEXBAR)
        update_ecam(m);
    if (off < MCH_PAM0 + 7 && end > MCH_PAM0)
        update_pam(m);
    if (off < MCH_SMRAM + 2 && end > MCH_SMRAM) {
        if (f->cfg[MCH_SMRAM] & SMRAM_D_LCK) {
            /* locked: only D_CLS stays writable, and D_OPEN is forced off */
            f->cfg[MCH_SMRAM] &= (uint8_t)~SMRAM_D_OPEN;
            f->wmask[MCH_SMRAM] = SMRAM_D_CLS;
            f->wmask[MCH_ESMRAMC] = 0;
        }
        update_smram(m);
    }
    if (off < MCH_TOLUD + 2 && end > MCH_TOLUD)
        update_smram(m);
}

static void mch_func_reset(uam_pci_func *f)
{
    mch *m = from_fn(f);
    f->wmask[MCH_SMRAM] = 0x78;
    f->wmask[MCH_ESMRAMC] = 0x87;
    update_ecam(m);
    update_pam(m);
    update_smram(m);
}

/*
 * The bridge's own configuration registers, named for tools: `--trace mmio` prints
 * `reg=CONFIG_DATA:00:00.0:SMRAM` for a configuration access through 0xCFC, and the
 * monitor's `dev` lists them. Names only (UAM_REGS_DESCRIBE): the bus keeps the values in
 * cfg[] and serves every access, so a table here has no storage, no masks, no callbacks.
 * The bus names the standard header itself (VENDOR_ID, COMMAND, ...). Names and bits:
 * the Intel 3 Series Express chipset datasheet, device 0; a 64-bit register is two
 * dwords, the high one with _HI (a configuration access is at most a dword).
 */
static const uam_field pciexbar_fields[] = {
    { "PCIEXBAREN", 0, 1 }, { "LENGTH", 1, 2 }, { "BASE", 26, 6 },
};
static const uam_field mchbar_fields[] = { { "MCHBAREN", 0, 1 }, { "BASE", 14, 18 } };
static const uam_field dmibar_fields[] = { { "DMIBAREN", 0, 1 }, { "BASE", 12, 20 } };
static const uam_field ggc_fields[] = { { "IVD", 1, 1 }, { "GMS", 4, 3 }, { "GGMS", 8, 2 } };
static const uam_field deven_fields[] = {
    { "D0EN", 0, 1 }, { "D1EN", 1, 1 }, { "D2F0EN", 3, 1 }, { "D2F1EN", 4, 1 },
};
static const uam_field pam0_fields[] = { { "HIENABLE", 4, 2 } };
static const uam_field pam_fields[] = { { "LOENABLE", 0, 2 }, { "HIENABLE", 4, 2 } };
static const uam_field smram_fields[] = {
    { "C_BASE_SEG", 0, 3 }, { "G_SMRAME", 3, 1 }, { "D_LCK", 4, 1 }, { "D_CLS", 5, 1 },
    { "D_OPEN", 6, 1 },
};
static const uam_field esmramc_fields[] = {
    { "T_EN", 0, 1 }, { "TSEG_SZ", 1, 2 }, { "SM_L2", 3, 1 }, { "SM_L1", 4, 1 },
    { "SM_CACHE", 5, 1 }, { "E_SMERR", 6, 1 }, { "H_SMRAME", 7, 1 },
};
static const uam_field tolud_fields[] = { { "TOLUD", 4, 12 } };
#define F(a) .fields = a, .nfields = UAM_ARRAY_LEN(a)

static const uam_reg mch_names[] = {
    { .name = "MCHBAR", .off = MCH_MCHBAR, .width = 4, F(mchbar_fields) },
    { .name = "MCHBAR_HI", .off = MCH_MCHBAR + 4, .width = 4 },
    { .name = "GGC", .off = MCH_GGC, .width = 2, F(ggc_fields) },
    { .name = "DEVEN", .off = MCH_DEVEN, .width = 4, F(deven_fields) },
    { .name = "PCIEXBAR", .off = MCH_PCIEXBAR, .width = 4, F(pciexbar_fields) },
    { .name = "PCIEXBAR_HI", .off = MCH_PCIEXBAR + 4, .width = 4 },
    { .name = "DMIBAR", .off = MCH_DMIBAR, .width = 4, F(dmibar_fields) },
    { .name = "DMIBAR_HI", .off = MCH_DMIBAR + 4, .width = 4 },
    { .name = "PAM0", .off = MCH_PAM0, .width = 1, F(pam0_fields) },
    { .name = "PAM1", .off = MCH_PAM0 + 1, .width = 1, F(pam_fields) },
    { .name = "PAM2", .off = MCH_PAM0 + 2, .width = 1, F(pam_fields) },
    { .name = "PAM3", .off = MCH_PAM0 + 3, .width = 1, F(pam_fields) },
    { .name = "PAM4", .off = MCH_PAM0 + 4, .width = 1, F(pam_fields) },
    { .name = "PAM5", .off = MCH_PAM0 + 5, .width = 1, F(pam_fields) },
    { .name = "PAM6", .off = MCH_PAM0 + 6, .width = 1, F(pam_fields) },
    { .name = "SMRAM", .off = MCH_SMRAM, .width = 1, F(smram_fields) },
    { .name = "ESMRAMC", .off = MCH_ESMRAMC, .width = 1, F(esmramc_fields) },
    { .name = "TOM", .off = MCH_TOM, .width = 2 },
    { .name = "TOUUD", .off = MCH_TOUUD, .width = 2 },
    { .name = "GBSM", .off = MCH_GBSM, .width = 4 },
    { .name = "BGSM", .off = MCH_BGSM, .width = 4 },
    { .name = "TSEGMB", .off = MCH_TSEGMB, .width = 4 },
    { .name = "TOLUD", .off = MCH_TOLUD, .width = 2, F(tolud_fields) },
};
#undef F

static const uam_reg_table mch_names_table = {
    .name = "q35-mch", .regs = mch_names, .nregs = UAM_ARRAY_LEN(mch_names),
    .flags = UAM_REGS_DESCRIBE,
};

static const uam_pci_func_ops mch_fn_ops = {
    .config_write = mch_config_write,
    .reset = mch_func_reset,
    .names = &mch_names_table,   /* checked by uam_pci_register */
};

static void mch_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    (void)d; (void)w;   /* everything is in the configuration space, which the PCI bus saves */
}

static void mch_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    mch *m = from_dev(d);
    (void)r;
    /* the PCI bus restored the configuration space; rebuild the decode */
    update_ecam(m);
    update_pam(m);
    update_smram(m);
}

/* Sealing mapped the overlays: take their regions, and shadow the boot flash's last
 * 128 KiB behind PAM (aliases of the flash's region, which is there from now on). */
static void mch_seal(uam_brick *brick)
{
    mch *h = from_dev(uam_device_of(brick));
    static const char *const tname[3] = { "mch.tseg1m", "mch.tseg2m", "mch.tseg8m" };
    h->aseg = uam_space_region(h->sys, "mch.aseg");
    for (unsigned i = 0; i < 3; i++) {
        h->tseg[i] = uam_space_region(h->sys, tname[i]);
        h->ecam[i] = uam_space_region(h->sys, ecam_name[i]);
    }
    const uam_region *flash = h->flash ? uam_space_region(h->sys, h->flash) : NULL;
    if (flash && uam_region_info_of(flash).size >= 0x20000) {
        static const char *const pname[N_PAM] = { "pam.e0000", "pam.e4000", "pam.e8000",
                                                  "pam.ec000", "pam.f0000" };
        uam_map_attrs at = { .prio = OVERLAY_PRIO, .disabled = true };
        for (unsigned i = 0; i < N_PAM; i++) {
            uint64_t off = uam_region_info_of(flash).size - 0x20000 + (pam_seg[i].base - 0xE0000);
            if (uam_space_map_alias(h->sys, pname[i], pam_seg[i].base, pam_seg[i].size, flash,
                                    off, &at) == UAM_OK)
                h->pam[i] = uam_space_region(h->sys, pname[i]);
        }
    }
}

static const uam_device_ops mch_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "intel,q35-mch", .seal = mch_seal,
               .save = mch_save, .restore = mch_restore },
    .read = none_read, .write = none_write,
};

uam_device *q35_mch_create(uam_machine *m, const char *name, const q35_mch_config *cfg)
{
    mch *h = uam_device_new(m, name, sizeof(*h), &mch_ops);
    if (!h)
        return NULL;
    h->sys = cfg->sys;
    h->pci = cfg->pci;
    q35_need_smram(&h->dev.brick, "smram", &h->smram, 0);
    h->flash = cfg->boot_flash;
    h->low_ram_top = cfg->low_ram_top;

    uam_pci_func *f = &h->fn;
    uam_pci_func_init(f, "mch", 0x8086, Q35_MCH_DID, 0x06000002, &mch_fn_ops, h);
    uam_pci_set(f->wmask, UAM_PCI_COMMAND, 2, 0);       /* the host bridge decodes nothing */
    uam_pci_set(f->cfg, UAM_PCI_COMMAND, 2, 0x0006);
    uam_pci_set(f->cfg, UAM_PCI_SUBSYS_VENDOR, 2, 0x8086);
    uam_pci_set(f->cfg, UAM_PCI_SUBSYS, 2, Q35_MCH_DID);
    uam_pci_set(f->wmask, MCH_MCHBAR, 4, 0xFFFFC001);
    uam_pci_set(f->wmask, MCH_MCHBAR + 4, 4, 0xF);
    uam_pci_set(f->wmask, MCH_GGC, 2, 0xFFF2);
    uam_pci_set(f->cfg, MCH_GGC, 2, 0x0030);
    uam_pci_set(f->wmask, MCH_DEVEN, 4, 0x3FB);
    uam_pci_set(f->cfg, MCH_DEVEN, 4, 0x3DB);
    uam_pci_set(f->wmask, MCH_PCIEXBAR, 4, 0xFC000007);
    uam_pci_set(f->wmask, MCH_PCIEXBAR + 4, 4, 0xF);
    uam_pci_set(f->wmask, MCH_DMIBAR, 4, 0xFFFFF001);
    uam_pci_set(f->wmask, MCH_DMIBAR + 4, 4, 0xF);
    f->wmask[MCH_PAM0] = 0x30;
    for (unsigned i = 1; i < 7; i++)
        f->wmask[MCH_PAM0 + i] = 0x33;
    f->cfg[MCH_SMRAM] = 0x02;                            /* C_BASE_SEG: A-segment */
    f->wmask[MCH_SMRAM] = 0x78;
    f->cfg[MCH_ESMRAMC] = 0x38;
    f->wmask[MCH_ESMRAMC] = 0x87;
    uam_pci_set(f->wmask, MCH_TOM, 2, 0xFFFF);
    uam_pci_set(f->wmask, MCH_TOUUD, 2, 0xFFFF);
    uam_pci_set(f->wmask, MCH_GBSM, 4, 0xFFF00000);
    uam_pci_set(f->wmask, MCH_BGSM, 4, 0xFFF00000);
    uam_pci_set(f->wmask, MCH_TSEGMB, 4, 0xFFF00000);
    uam_pci_set(f->wmask, MCH_TOLUD, 2, 0xFFF0);
    uam_pci_set(f->cfg, MCH_TOLUD, 2, (uint32_t)(cfg->low_ram_top >> 20) << 4);
    uam_pci_set(f->cfg, MCH_TSEGMB, 4, (uint32_t)cfg->low_ram_top & 0xFFF00000);

    /* overlays: mapped disabled, each under its own name, switched by the registers */
    uam_map_attrs at = { .prio = OVERLAY_PRIO, .disabled = true, .name = "mch.aseg" };
    uam_status st = uam_space_map_device(h->sys, &h->dev, 0xA0000, 0x20000, &at);
    static const char *const tname[3] = { "mch.tseg1m", "mch.tseg2m", "mch.tseg8m" };
    static const uint64_t tsz[3] = { 1u << 20, 2u << 20, 8u << 20 };
    for (unsigned i = 0; i < 3 && st == UAM_OK; i++) {
        at.name = tname[i];
        st = uam_space_map_device(h->sys, &h->dev, cfg->low_ram_top - tsz[i], tsz[i], &at);
    }
    for (unsigned i = 0; i < 3 && st == UAM_OK; i++) {
        at.name = ecam_name[i];
        st = uam_space_map_device(h->sys, uam_pci_ecam(h->pci), 0, ecam_size[i], &at);
    }
    if (st != UAM_OK)
        return NULL;   /* it stays in m */
    /* the SMM view: low RAM as a processor in SMM reaches it (the windows pick where) */
    if (uam_space_map_alias(h->sys, "mch.smm-view", cfg->smm_view, cfg->low_ram_top, cfg->low_ram,
                            0, NULL) != UAM_OK)
        return NULL;
    if (uam_pci_register(h->pci, f, 0, 0) != UAM_OK)
        return NULL;
    return &h->dev;
}
