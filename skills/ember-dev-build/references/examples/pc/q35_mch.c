/*
 * q35_mch.c - Q35-class memory controller hub, PCI 00:00.0 (q35_mch.h).
 *
 * The pattern for any chipset decode: the device owns its regions (mapped disabled at
 * create), and a configuration-space write moves or switches them with
 * uam_space_region_move / uam_space_region_enable; restore rebuilds the decode from the
 * restored configuration space (the PCI bus device saves cfg[]). Translated code is
 * revalidated by ember after every decode change.
 * Adapted from q35_uefi_emu; local emulation model, not part of ember.
 */
#include <stdlib.h>

#include "q35_mch.h"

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
    void         (*smram_window)(void *ctx, unsigned slot, uint64_t base, uint64_t size,
                                 bool data_closed);
    void          *smram_ctx;
    uam_region    *flash;
    uint64_t       low_ram_top;
    uam_region    *ecam;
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

static void update_ecam(mch *m)
{
    uint64_t bar = uam_pci_get(m->fn.cfg, MCH_PCIEXBAR, 4) |
                   (uint64_t)uam_pci_get(m->fn.cfg, MCH_PCIEXBAR + 4, 4) << 32;
    bool en = bar & 1;
    unsigned len = (bar >> 1) & 3;
    uint64_t size = len == 1 ? (128ull << 20) : len == 2 ? (64ull << 20) : (256ull << 20);
    uint64_t base = bar & 0xFFFFFFFFFull & ~(size - 1);   /* bits 35:26..28 */
    if (!m->ecam) {
        if (!en)
            return;
        uam_map_attrs at = { .prio = OVERLAY_PRIO };
        if (uam_space_map_device_ex(m->sys, "mch.ecam", base, size, uam_pci_ecam(m->pci), &at) == UAM_OK)
            m->ecam = uam_space_region(m->sys, "mch.ecam");
        return;
    }
    if (en)
        uam_space_region_move(m->sys, m->ecam, base);
    uam_space_region_enable(m->sys, m->ecam, en);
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
    if (m->smram_window)
        m->smram_window(m->smram_ctx, slot, base, size, data_closed);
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

static const uam_pci_func_ops mch_fn_ops = {
    .config_write = mch_config_write,
    .reset = mch_func_reset,
};

static void mch_destroy(uam_brick *brick) { free(from_dev(uam_device_of(brick))); }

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

static const uam_device_ops mch_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "intel,q35-mch", .save = mch_save,
               .restore = mch_restore, .destroy = mch_destroy },
    .read = none_read, .write = none_write,
};

uam_device *q35_mch_create(const char *name, const q35_mch_config *cfg)
{
    mch *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    uam_device_init(&m->dev, &mch_ops, name);
    m->sys = cfg->sys;
    m->pci = cfg->pci;
    m->smram_window = cfg->smram_window;
    m->smram_ctx = cfg->smram_ctx;
    m->flash = cfg->boot_flash;
    m->low_ram_top = cfg->low_ram_top;

    uam_pci_func *f = &m->fn;
    uam_pci_func_init(f, "mch", 0x8086, Q35_MCH_DID, 0x06000002, &mch_fn_ops, m);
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

    /* overlays: created disabled, switched by the registers */
    uam_map_attrs at = { .prio = OVERLAY_PRIO, .disabled = true };
    uam_status st = uam_space_map_device_ex(m->sys, "mch.aseg", 0xA0000, 0x20000, &m->dev, &at);
    static const char *const tname[3] = { "mch.tseg1m", "mch.tseg2m", "mch.tseg8m" };
    static const uint64_t tsz[3] = { 1u << 20, 2u << 20, 8u << 20 };
    for (unsigned i = 0; i < 3 && st == UAM_OK; i++)
        st = uam_space_map_device_ex(m->sys, tname[i], cfg->low_ram_top - tsz[i], tsz[i], &m->dev, &at);
    if (st != UAM_OK) {
        free(m);
        return NULL;
    }
    m->aseg = uam_space_region(m->sys, "mch.aseg");
    for (unsigned i = 0; i < 3; i++)
        m->tseg[i] = uam_space_region(m->sys, tname[i]);
    /* the SMM view: low RAM as a processor in SMM reaches it (the windows pick where) */
    if (uam_space_map_alias(m->sys, "mch.smm-view", cfg->smm_view, cfg->low_ram_top, cfg->low_ram,
                            0, NULL) != UAM_OK) {
        free(m);
        return NULL;
    }
    if (m->flash && uam_region_info_of(m->flash).size >= 0x20000) {
        static const char *const pname[N_PAM] = { "pam.e0000", "pam.e4000", "pam.e8000",
                                                  "pam.ec000", "pam.f0000" };
        for (unsigned i = 0; i < N_PAM; i++) {
            uint64_t off = uam_region_info_of(m->flash).size - 0x20000 + (pam_seg[i].base - 0xE0000);
            if (uam_space_map_alias(m->sys, pname[i], pam_seg[i].base, pam_seg[i].size, m->flash,
                                    off, &at) == UAM_OK)
                m->pam[i] = uam_space_region(m->sys, pname[i]);
        }
    }
    if (uam_pci_register(m->pci, f, 0, 0) != UAM_OK) {
        free(m);
        return NULL;
    }
    mch_func_reset(f);
    return &m->dev;
}
