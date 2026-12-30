/* pci.c -- PCIe configuration space via ACPI MCFG (ECAM, 4 KB per function,
 * multi-segment), falling back to legacy configuration mechanism #1
 * (ports 0xCF8/0xCFC, segment 0, 256 bytes) if MCFG is absent.
 */
#include "disk.h"

#define PCI_ADDR 0xCF8
#define PCI_DATA 0xCFC
#define MAX_ECAM 8

/* PCI / PCIe configuration space sizes, shifts, and register offsets */
#define PCI_CFG_SPACE_SIZE     256
#define PCI_CFG_SPACE_EXP_SIZE 4096
#define PCIE_ECAM_BUS_SHIFT    20
#define PCIE_ECAM_DEVFN_SHIFT  12

#define PCI_VENDOR_ID                  0x00
#define PCI_COMMAND                    0x04
#define PCI_COMMAND_MEMORY             0x0002u
#define PCI_COMMAND_MASTER             0x0004u
#define PCI_COMMAND_INTX_DISABLE       0x0400u
#define PCI_STATUS                     0x06
#define PCI_STATUS_CAP_LIST            0x10
#define PCI_CLASS_REVISION             0x08
#define PCI_HEADER_TYPE                0x0E
#define PCI_HEADER_TYPE_MASK           0x7F
#define PCI_HEADER_TYPE_MFD            0x80
#define PCI_BASE_ADDRESS_0             0x10
#define PCI_BASE_ADDRESS_SPACE_IO      0x01
#define PCI_BASE_ADDRESS_MEM_TYPE_MASK 0x06
#define PCI_BASE_ADDRESS_MEM_TYPE_64   0x04
#define PCI_BASE_ADDRESS_MEM_PREFETCH  0x08
#define PCI_BASE_ADDRESS_MEM_MASK      (~0xFull)
#define PCI_CAPABILITY_LIST            0x34
#define PCI_INTERRUPT_LINE             0x3C
#define PCI_INTERRUPT_PIN              0x3D

#define PCI_BASE_CLASS_STORAGE 0x01
#define PCI_BASE_CLASS_NETWORK 0x02
#define PCI_BASE_CLASS_DISPLAY 0x03

/* PCI capability IDs and offsets */
#define PCI_CAP_ID_PM          0x01
#define PCI_PM_CTRL            4
#define PCI_PM_CTRL_STATE_MASK 0x0003u

#define PCI_CAP_ID_MSI       0x05
#define PCI_MSI_FLAGS        2
#define PCI_MSI_FLAGS_ENABLE 0x0001u
#define PCI_MSI_FLAGS_64BIT  0x0080
#define PCI_MSI_ADDRESS_LO   4
#define PCI_MSI_ADDRESS_HI   8
#define PCI_MSI_DATA_32      8u
#define PCI_MSI_DATA_64      12u
#define PCI_MSI_MASK_32      12u
#define PCI_MSI_MASK_64      16u
#define PCI_MSI_PENDING_32   16u
#define PCI_MSI_PENDING_64   20u

#define PCI_CAP_ID_EXP           0x10
#define PCI_EXP_LNKSTA           0x12
#define PCI_EXP_LNKSTA_CLS       0x000Fu
#define PCI_EXP_LNKSTA_NLW       0x03F0u
#define PCI_EXP_LNKSTA_NLW_SHIFT 4

#define PCI_CAP_ID_MSIX            0x11
#define PCI_MSIX_FLAGS             2
#define PCI_MSIX_FLAGS_QSIZE       0x07FF
#define PCI_MSIX_FLAGS_MASKALL     0x4000u
#define PCI_MSIX_FLAGS_ENABLE      0x8000u
#define PCI_MSIX_TABLE             4
#define PCI_MSIX_TABLE_BIR         0x00000007u
#define PCI_MSIX_PBA               8
#define PCI_MSIX_PBA_BIR           0x00000007u
#define PCI_MSIX_ENTRY_SIZE        16
#define PCI_MSIX_ENTRY_LOWER_ADDR  0
#define PCI_MSIX_ENTRY_UPPER_ADDR  4
#define PCI_MSIX_ENTRY_DATA        8
#define PCI_MSIX_ENTRY_VECTOR_CTRL 12

#define PCI_EXT_CAP_ID_REBAR      0x0015
#define PCI_REBAR_CAP             4
#define PCI_REBAR_CTRL            8
#define PCI_REBAR_CTRL_BAR_IDX    0x00000007u
#define PCI_REBAR_CTRL_NBAR_MASK  0x000000E0u
#define PCI_REBAR_CTRL_NBAR_SHIFT 5
#define PCI_REBAR_CTRL_BAR_SHIFT  8

typedef struct Ecam {
    u64 phys;
    volatile u8 *va;
    u16 seg;
    u8 bus0, bus1;
} Ecam;

static Ecam s_ecam[MAX_ECAM];
static int s_necam;

void pci_init(void)
{
    const u8 *mcfg = acpi_find("MCFG");
    if (!mcfg) {
        return;
    }

    u32 len = *(const u32 *)(mcfg + 4);
    /* MCFG header is 44 bytes (36 SDT + 8 reserved), followed by 16-byte entries. */
    for (u32 off = 44; off + 16 <= len && s_necam < MAX_ECAM; off += 16) {
        u64 base = *(const u64 *)(mcfg + off);
        u16 seg = *(const u16 *)(mcfg + off + 8);
        u8 b0 = mcfg[off + 10];

        u8 b1 = mcfg[off + 11];
        if (!base || b1 < b0) {
            continue;
        }

        u64 nbuses = (u64)(b1 - b0) + 1;
        /* ECAM base is always the base for bus 0 of the segment; bus b0 starts at base + b0*1MB. */
        u64 phys = base + ((u64)b0 << PCIE_ECAM_BUS_SHIFT);

        volatile u8 *va = (volatile u8 *)mmio_map(phys, nbuses << PCIE_ECAM_BUS_SHIFT);
        if (!va) {
            continue;
        }

        Ecam *e = &s_ecam[s_necam++];
        e->phys = phys;
        e->va = va;
        e->seg = seg;
        e->bus0 = b0;
        e->bus1 = b1;
    }
}

static volatile u8 *ecam_ptr(const PciDev *d, u32 off, u32 width)
{
    if (off + width > PCI_CFG_SPACE_EXP_SIZE) {
        return NULL;
    }

    for (int i = 0; i < s_necam; i++) {
        const Ecam *e = &s_ecam[i];
        if (e->seg == d->seg && d->bus >= e->bus0 && d->bus <= e->bus1) {
            return e->va + ((u64)(d->bus - e->bus0) << PCIE_ECAM_BUS_SHIFT) + ((u64)d->dev << 15) +
                   ((u64)d->fn << PCIE_ECAM_DEVFN_SHIFT) + off;
        }
    }
    return NULL;
}

static void pci_select(const PciDev *d, u32 off)
{
    __outdword(PCI_ADDR, 0x80000000u | (u32)d->bus << 16 | (u32)d->dev << 11 | (u32)d->fn << 8 |
                             (off & 0xFC));
}

u32 pci_read32(const PciDev *d, u32 off)
{
    volatile u8 *p = ecam_ptr(d, off & ~3u, 4);
    if (p) {
        return *(volatile u32 *)p;
    }

    if (d->seg != 0 || off >= PCI_CFG_SPACE_SIZE) {
        return 0xFFFFFFFFu;
    }

    pci_select(d, off);
    return __indword(PCI_DATA);
}

u16 pci_read16(const PciDev *d, u32 off)
{
    volatile u8 *p = ecam_ptr(d, off & ~1u, 2);
    if (p) {
        return *(volatile u16 *)p;
    }

    if (d->seg != 0 || off >= PCI_CFG_SPACE_SIZE) {
        return 0xFFFFu;
    }

    pci_select(d, off);
    return __inword((u16)(PCI_DATA + (off & 2)));
}

u8 pci_read8(const PciDev *d, u32 off)
{
    volatile u8 *p = ecam_ptr(d, off, 1);
    if (p) {
        return *p;
    }

    if (d->seg != 0 || off >= PCI_CFG_SPACE_SIZE) {
        return 0xFFu;
    }

    pci_select(d, off);
    return __inbyte((u16)(PCI_DATA + (off & 3)));
}

void pci_write16(const PciDev *d, u32 off, u16 v)
{
    volatile u8 *p = ecam_ptr(d, off & ~1u, 2);
    if (p) {
        *(volatile u16 *)p = v;
        return;
    }

    if (d->seg != 0 || off >= PCI_CFG_SPACE_SIZE) {
        return;
    }

    pci_select(d, off);
    __outword((u16)(PCI_DATA + (off & 2)), v);
}

void pci_write32(const PciDev *d, u32 off, u32 v)
{
    volatile u8 *p = ecam_ptr(d, off & ~3u, 4);
    if (p) {
        *(volatile u32 *)p = v;
        return;
    }

    if (d->seg != 0 || off >= PCI_CFG_SPACE_SIZE) {
        return;
    }

    pci_select(d, off);
    __outdword(PCI_DATA, v);
}

static int walk_range(u16 seg, u32 bus0, u32 bus1, int (*fn)(const PciDev *d, void *ctx), void *ctx)
{
    for (u32 bus = bus0; bus <= bus1; bus++) {
        for (u32 dev = 0; dev < 32; dev++) {
            for (u32 f = 0; f < 8; f++) {
                PciDev d = {seg, (u8)bus, (u8)dev, (u8)f};

                u32 id = pci_read32(&d, PCI_VENDOR_ID);
                if ((id & 0xFFFF) == 0xFFFF) {
                    if (f == 0) {
                        break; /* no device in this slot */
                    }

                    continue;
                }

                u32 cls = pci_read32(&d, PCI_CLASS_REVISION);
                d.vendor = (u16)id;
                d.device = (u16)(id >> 16);
                d.class_code = (u8)(cls >> 24);
                d.subclass = (u8)(cls >> 16);
                d.prog_if = (u8)(cls >> 8);

                if (fn(&d, ctx)) {
                    return 1;
                }

                if (f == 0 && !(pci_read8(&d, PCI_HEADER_TYPE) & PCI_HEADER_TYPE_MFD)) {
                    break; /* single function */
                }
            }
        }
    }
    return 0;
}

/* Visit every function present: fn(d, ctx) returns non-zero to stop the
   walk. Function 0 tells (header type bit 7) whether 1..7 exist. */
static int pci_walk(int (*fn)(const PciDev *d, void *ctx), void *ctx)
{
    if (s_necam > 0) {
        for (int i = 0; i < s_necam; i++) {
            if (walk_range(s_ecam[i].seg, s_ecam[i].bus0, s_ecam[i].bus1, fn, ctx)) {
                return 1;
            }
        }
        return 0;
    }

    return walk_range(0, 0, 255, fn, ctx);
}

typedef struct FindCtx {
    u8 cls, sub;
    int index;
    PciDev *out;
} FindCtx;

static int find_cb(const PciDev *d, void *ctx)
{
    FindCtx *c = ctx;
    if (d->class_code != c->cls || d->subclass != c->sub) {
        return 0;
    }

    if (c->index-- > 0) {
        return 0;
    }

    *c->out = *d;
    return 1;
}

int pci_find_class(u8 class_code, u8 subclass, int index, PciDev *out)
{
    FindCtx c = {class_code, subclass, index, out};
    return pci_walk(find_cb, &c);
}

typedef struct FindVendCtx {
    u16 vendor;
    int index;
    PciDev *out;
} FindVendCtx;

static int find_vend_cb(const PciDev *d, void *ctx)
{
    FindVendCtx *c = ctx;
    if (d->vendor != c->vendor) {
        return 0;
    }

    if (c->index-- > 0) {
        return 0;
    }

    *c->out = *d;
    return 1;
}

int pci_find_vendor(u16 vendor, int index, PciDev *out)
{
    FindVendCtx c = {vendor, index, out};
    return pci_walk(find_vend_cb, &c);
}

/* Sizing writes all-ones to the BAR and reads back which address bits
   stick. Memory decoding is switched off meanwhile so that the device
   never decodes the bogus address. */
u64 pci_bar(const PciDev *d, int bar, u64 *size)
{
    if (size) {
        *size = 0;
    }

    if (bar < 0 || bar > 5) {
        return 0;
    }

    u32 off = PCI_BASE_ADDRESS_0 + 4 * (u32)bar;

    u32 lo = pci_read32(d, off), hi = 0;
    if (lo & PCI_BASE_ADDRESS_SPACE_IO) {
        return 0; /* I/O space */
    }

    int is64 =
        ((lo >> 1) & (PCI_BASE_ADDRESS_MEM_TYPE_MASK >> 1)) == (PCI_BASE_ADDRESS_MEM_TYPE_64 >> 1);
    if (is64 && bar == 5) {
        return 0;
    }

    if (is64) {
        hi = pci_read32(d, off + 4);
    }

    u64 addr = ((u64)hi << 32) | (lo & PCI_BASE_ADDRESS_MEM_MASK);

    if (size) {
        u16 cmd = pci_read16(d, PCI_COMMAND);
        pci_write16(d, PCI_COMMAND, (u16)(cmd & ~PCI_COMMAND_MEMORY));
        pci_write32(d, off, 0xFFFFFFFF);
        u64 mask = pci_read32(d, off) & PCI_BASE_ADDRESS_MEM_MASK;
        pci_write32(d, off, lo);

        if (is64) {
            pci_write32(d, off + 4, 0xFFFFFFFF);
            mask |= (u64)pci_read32(d, off + 4) << 32;
            pci_write32(d, off + 4, hi);
        } else if (mask) {
            mask |= 0xFFFFFFFF00000000ull;
        }

        pci_write16(d, PCI_COMMAND, cmd);
        *size = mask ? ~mask + 1 : 0; /* no writable bit: BAR not implemented */
    }

    return addr;
}

void pci_enable_mem(const PciDev *d)
{
    u16 cmd = pci_read16(d, PCI_COMMAND);
    pci_write16(d, PCI_COMMAND,
                (u16)((cmd & ~PCI_COMMAND_MASTER) | PCI_COMMAND_MEMORY |
                      PCI_COMMAND_INTX_DISABLE)); /* memory only, bus master off, INTx off */
}

void pci_enable(const PciDev *d)
{
    u16 cmd = pci_read16(d, PCI_COMMAND);
    pci_write16(d, PCI_COMMAND,
                (u16)(cmd | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER |
                      PCI_COMMAND_INTX_DISABLE)); /* memory, bus master, INTx disable */
}

void pci_to_d0(const PciDev *d)
{
    int pm = pci_find_cap(d, PCI_CAP_ID_PM);
    if (!pm) {
        return;
    }

    u16 csr = pci_read16(d, (u32)pm + PCI_PM_CTRL);
    if (csr & PCI_PM_CTRL_STATE_MASK) { /* PowerState D1..D3hot */
        pci_write16(d, (u32)pm + PCI_PM_CTRL, (u16)(csr & ~PCI_PM_CTRL_STATE_MASK));
        static int s_pm_chan;
        u64 end = time_us() + 10000;
        while (time_us() < end) {
            sched_sleep(&s_pm_chan, (10u * HZ + 999u) / 1000u + 1u);
        }
    }
}

int pci_find_cap(const PciDev *d, u8 id)
{
    if (!(pci_read16(d, PCI_STATUS) & PCI_STATUS_CAP_LIST)) {
        return 0; /* status: no capability list */
    }

    u32 p = pci_read8(d, PCI_CAPABILITY_LIST) & 0xFC;
    for (int n = 0; p >= 0x40 && n < 48; n++) { /* bounded: a broken list may loop */
        if (pci_read8(d, p) == id) {
            return (int)p;
        }

        p = pci_read8(d, p + 1) & 0xFC;
    }
    return 0;
}

int pci_find_ext_cap(const PciDev *d, u16 id)
{
    u32 p = PCI_CFG_SPACE_SIZE;
    for (int n = 0; p >= PCI_CFG_SPACE_SIZE && p <= 0xFFC && n < 64; n++) {
        u32 hdr = pci_read32(d, p);
        if (hdr == 0 || hdr == 0xFFFFFFFFu) {
            return 0;
        }

        if ((u16)(hdr & 0xFFFF) == id) {
            return (int)p;
        }

        p = (hdr >> 20) & 0xFFC;
    }
    return 0;
}

int pci_link_info(const PciDev *d, u32 *gen, u32 *width)
{
    int cap = pci_find_cap(d, PCI_CAP_ID_EXP);
    if (!cap) {
        return 0;
    }

    u16 lstat = pci_read16(d, (u32)cap + PCI_EXP_LNKSTA);

    if (gen) {
        *gen = lstat & PCI_EXP_LNKSTA_CLS;
    }

    if (width) {
        *width =
            (lstat >> PCI_EXP_LNKSTA_NLW_SHIFT) & (PCI_EXP_LNKSTA_NLW >> PCI_EXP_LNKSTA_NLW_SHIFT);
    }

    return 1;
}

int pci_rebar_info(const PciDev *d, int bar, u32 *sup_mask, u32 *cur_mb)
{
    int cap = pci_find_ext_cap(d, PCI_EXT_CAP_ID_REBAR);
    if (!cap) {
        return 0;
    }

    u32 ctrl0 = pci_read32(d, (u32)cap + PCI_REBAR_CTRL);

    int nbars = (int)((ctrl0 >> PCI_REBAR_CTRL_NBAR_SHIFT) &
                      (PCI_REBAR_CTRL_NBAR_MASK >> PCI_REBAR_CTRL_NBAR_SHIFT));
    if (nbars == 0 || nbars > 6) {
        nbars = 1;
    }

    for (int i = 0; i < nbars; i++) {
        u32 rcap = pci_read32(d, (u32)cap + PCI_REBAR_CAP + (u32)i * 8);
        u32 rctrl = pci_read32(d, (u32)cap + PCI_REBAR_CTRL + (u32)i * 8);

        int idx = (int)(rctrl & PCI_REBAR_CTRL_BAR_IDX);
        if (idx == bar) {
            u32 sz_exp = (rctrl >> PCI_REBAR_CTRL_BAR_SHIFT) & 0x3Fu;

            if (sup_mask) {
                *sup_mask = rcap >> 4;
            }

            if (cur_mb) {
                *cur_mb = sz_exp < 31 ? (1u << sz_exp) : 0;
            }

            return 1;
        }
    }
    return 0;
}

int pci_enable_msix(const PciDev *d, int entry, int vector)
{
    int cap = pci_find_cap(d, PCI_CAP_ID_MSIX);
    if (!cap || entry < 0 || vector < 0) {
        return 0;
    }

    /* PCIe spec requires MSI and MSI-X to be mutually exclusive. */
    int msi = pci_find_cap(d, PCI_CAP_ID_MSI);
    if (msi) {
        u16 mctrl = pci_read16(d, (u32)msi + PCI_MSI_FLAGS);
        if (mctrl & PCI_MSI_FLAGS_ENABLE) {
            pci_write16(d, (u32)msi + PCI_MSI_FLAGS, (u16)(mctrl & ~PCI_MSI_FLAGS_ENABLE));
        }
    }

    u16 mc = pci_read16(d, (u32)cap + PCI_MSIX_FLAGS);

    int nent = (mc & PCI_MSIX_FLAGS_QSIZE) + 1;
    if (entry >= nent) {
        return 0;
    }

    u32 tbl = pci_read32(d, (u32)cap + PCI_MSIX_TABLE); /* table offset | BIR */
    u64 size, base = pci_bar(d, (int)(tbl & PCI_MSIX_TABLE_BIR), &size);

    u64 off = (u64)(tbl & ~PCI_MSIX_TABLE_BIR) + (u64)entry * PCI_MSIX_ENTRY_SIZE;
    if (!base || off + PCI_MSIX_ENTRY_SIZE > size) {
        return 0;
    }

    volatile u32 *t = (volatile u32 *)mmio_map(base + off, PCI_MSIX_ENTRY_SIZE);
    if (!t) {
        return 0;
    }

    pci_write16(d, (u32)cap + PCI_MSIX_FLAGS,
                (u16)(mc | PCI_MSIX_FLAGS_ENABLE |
                      PCI_MSIX_FLAGS_MASKALL)); /* enable, whole function masked */
    t[PCI_MSIX_ENTRY_LOWER_ADDR / 4] = irq_msi_addr();
    t[PCI_MSIX_ENTRY_UPPER_ADDR / 4] = 0;
    t[PCI_MSIX_ENTRY_DATA / 4] = (u32)vector;
    t[PCI_MSIX_ENTRY_VECTOR_CTRL / 4] = 0; /* vector control: unmasked */
    pci_write16(d, (u32)cap + PCI_MSIX_FLAGS,
                (u16)((mc | PCI_MSIX_FLAGS_ENABLE) & ~PCI_MSIX_FLAGS_MASKALL));
    pci_write16(
        d, PCI_COMMAND,
        (u16)(pci_read16(d, PCI_COMMAND) | PCI_COMMAND_INTX_DISABLE)); /* disable legacy INTx */
    return 1;
}

int pci_enable_msi(const PciDev *d, int vector)
{
    int cap = pci_find_cap(d, PCI_CAP_ID_MSI);
    if (!cap || vector < 0) {
        return 0;
    }

    int msix = pci_find_cap(d, PCI_CAP_ID_MSIX);
    if (msix) {
        u16 xctrl = pci_read16(d, (u32)msix + PCI_MSIX_FLAGS);
        if (xctrl & PCI_MSIX_FLAGS_ENABLE) {
            pci_write16(d, (u32)msix + PCI_MSIX_FLAGS,
                        (u16)((xctrl | PCI_MSIX_FLAGS_MASKALL) & ~PCI_MSIX_FLAGS_ENABLE));
        }
    }

    u16 mc = pci_read16(d, (u32)cap + PCI_MSI_FLAGS);
    int is64 = (mc & PCI_MSI_FLAGS_64BIT) != 0;
    int pvm = (mc & 0x0100) != 0;
    pci_write16(d, (u32)cap + PCI_MSI_FLAGS,
                (u16)(mc & ~PCI_MSI_FLAGS_ENABLE)); /* disable while programming */
    pci_write32(d, (u32)cap + PCI_MSI_ADDRESS_LO, irq_msi_addr());

    if (is64) {
        pci_write32(d, (u32)cap + PCI_MSI_ADDRESS_HI, 0);
        pci_write16(d, (u32)cap + PCI_MSI_DATA_64, (u16)vector);

        if (pvm) {
            pci_write32(d, (u32)cap + PCI_MSI_MASK_64, 0); /* unmask */
        }
    } else {
        pci_write16(d, (u32)cap + PCI_MSI_DATA_32, (u16)vector);

        if (pvm) {
            pci_write32(d, (u32)cap + PCI_MSI_MASK_32, 0); /* unmask */
        }
    }

    pci_write16(d, (u32)cap + PCI_MSI_FLAGS,
                (u16)((mc & ~0x0070) | PCI_MSI_FLAGS_ENABLE)); /* 1 vector, enable */
    pci_write16(
        d, PCI_COMMAND,
        (u16)(pci_read16(d, PCI_COMMAND) | PCI_COMMAND_INTX_DISABLE)); /* disable legacy INTx */
    return 1;
}

int pci_setup_irq(const PciDev *d, void (*handler)(void *arg), void *arg)
{
    int has_msix = pci_find_cap(d, PCI_CAP_ID_MSIX) != 0;

    int has_msi = pci_find_cap(d, PCI_CAP_ID_MSI) != 0;
    if (!has_msix && !has_msi) {
        return -1;
    }

    int vec = irq_alloc(handler, arg);
    if (vec < 0) {
        return -1;
    }

    if (has_msix && pci_enable_msix(d, 0, vec)) {
        return vec;
    }

    if (has_msi && pci_enable_msi(d, vec)) {
        return vec;
    }

    return -1;
}

static const char *class_name(const PciDev *d)
{
    static const struct {
        u8 cls, sub;
        const char *name;
    } names[] = {
        {0x01, 0x00, "SCSI"},        {0x01, 0x01, "IDE"},        {0x01, 0x06, "SATA"},
        {0x01, 0x08, "NVMe"},        {0x02, 0x00, "Ethernet"},   {0x03, 0x00, "VGA"},
        {0x03, 0x02, "3D"},          {0x04, 0x01, "audio"},      {0x04, 0x03, "HD audio"},
        {0x06, 0x00, "host bridge"}, {0x06, 0x01, "ISA bridge"}, {0x06, 0x04, "PCI bridge"},
        {0x07, 0x00, "serial"},      {0x0C, 0x03, "USB"},        {0x0C, 0x05, "SMBus"},
    };
    static const char *classes[] = {
        "unclassified",  "storage", "network", "display", "multimedia", "memory",    "bridge",
        "communication", "system",  "input",   "docking", "processor",  "serial bus"};
    for (u32 i = 0; i < ARRAY_LEN(names); i++) {
        if (names[i].cls == d->class_code && names[i].sub == d->subclass) {
            return names[i].name;
        }
    }
    return d->class_code < ARRAY_LEN(classes) ? classes[d->class_code] : "other";
}

static int list_cb(const PciDev *d, void *ctx)
{
    (void)ctx;

    if (d->seg) {
        kprintf("  %04x:%02x:%02x.%u  %04x:%04x  class %02x/%02x/%02x  %s\n", d->seg, d->bus,
                d->dev, d->fn, d->vendor, d->device, d->class_code, d->subclass, d->prog_if,
                class_name(d));
    } else {
        kprintf("  %02x:%02x.%u  %04x:%04x  class %02x/%02x/%02x  %s\n", d->bus, d->dev, d->fn,
                d->vendor, d->device, d->class_code, d->subclass, d->prog_if, class_name(d));
    }

    return 0;
}

static int list_cb_verbose(const PciDev *d, void *ctx)
{
    list_cb(d, ctx);

    u32 gen = 0, width = 0;
    if (pci_link_info(d, &gen, &width) && width > 0) {
        kprintf("      PCIe Gen%u x%u\n", gen, width);
    }

    /* Type-0 endpoints only (header type bits 6:0 == 0): size memory BARs. */
    if ((pci_read8(d, PCI_HEADER_TYPE) & PCI_HEADER_TYPE_MASK) == 0) {
        for (int b = 0; b < 6; b++) {
            u32 lo = pci_read32(d, PCI_BASE_ADDRESS_0 + 4 * (u32)b);
            if (!lo || lo == 0xFFFFFFFFu || (lo & PCI_BASE_ADDRESS_SPACE_IO)) {
                continue;
            }

            int is64 = ((lo >> 1) & (PCI_BASE_ADDRESS_MEM_TYPE_MASK >> 1)) ==
                       (PCI_BASE_ADDRESS_MEM_TYPE_64 >> 1);

            u64 sz = 0, addr = pci_bar(d, b, &sz);
            if (sz) {
                kprintf("      BAR%d: 0x%llx (%s, ", b, addr,
                        (lo & PCI_BASE_ADDRESS_MEM_PREFETCH) ? "pref" : "mmio");

                if (sz >= (1ull << 30)) {
                    kprintf("%llu GB", sz >> 30);
                } else if (sz >= (1ull << 20)) {
                    kprintf("%llu MB", sz >> 20);
                } else {
                    kprintf("%llu KB", sz >> 10);
                }

                u32 sup = 0, cur = 0;
                if (pci_rebar_info(d, b, &sup, &cur)) {
                    kprintf(", ReBAR cur=%uMB cap=0x%x", cur, sup);
                }

                kprintf(")\n");
            }

            if (is64) {
                b++;
            }
        }
    }

    return 0;
}

void pci_list(void)
{
    if (s_necam > 0) {
        for (int i = 0; i < s_necam; i++) {
            kprintf("  [ECAM seg %u bus %02x..%02x at 0x%llx]\n", s_ecam[i].seg, s_ecam[i].bus0,
                    s_ecam[i].bus1, s_ecam[i].phys);
        }
    }

    pci_walk(list_cb, NULL);
}

void pci_list_verbose(void)
{
    if (s_necam > 0) {
        for (int i = 0; i < s_necam; i++) {
            kprintf("  [ECAM seg %u bus %02x..%02x at 0x%llx]\n", s_ecam[i].seg, s_ecam[i].bus0,
                    s_ecam[i].bus1, s_ecam[i].phys);
        }
    }

    pci_walk(list_cb_verbose, NULL);
}

static int list_cb_irq(const PciDev *d, void *ctx)
{
    (void)ctx;

    if (d->class_code != PCI_BASE_CLASS_STORAGE && d->class_code != PCI_BASE_CLASS_NETWORK &&
        d->class_code != PCI_BASE_CLASS_DISPLAY && d->class_code != 0x0C) {
        return 0;
    }

    u16 cmd = pci_read16(d, PCI_COMMAND), sts = pci_read16(d, PCI_STATUS);
    u8 line = pci_read8(d, PCI_INTERRUPT_LINE), pin = pci_read8(d, PCI_INTERRUPT_PIN);
    kprintf("  %02x:%02x.%u %04x:%04x cls=%02x/%02x cmd=%04x sts=%04x pin=%u line=%u", d->bus,
            d->dev, d->fn, d->vendor, d->device, d->class_code, d->subclass, cmd, sts, pin, line);

    int msi = pci_find_cap(d, PCI_CAP_ID_MSI);
    if (msi) {
        u16 mc = pci_read16(d, (u32)msi + PCI_MSI_FLAGS);
        int is64 = (mc & PCI_MSI_FLAGS_64BIT) != 0, pvm = (mc & 0x0100) != 0;
        u64 addr = pci_read32(d, (u32)msi + PCI_MSI_ADDRESS_LO);

        if (is64) {
            addr |= (u64)pci_read32(d, (u32)msi + PCI_MSI_ADDRESS_HI) << 32;
        }

        u16 data = pci_read16(d, (u32)msi + (is64 ? PCI_MSI_DATA_64 : PCI_MSI_DATA_32));
        kprintf(" MSI@%02x(mc=%04x a=%llx d=%04x", msi, mc, addr, data);

        if (pvm) {
            kprintf(" msk=%x pend=%x",
                    pci_read32(d, (u32)msi + (is64 ? PCI_MSI_MASK_64 : PCI_MSI_MASK_32)),
                    pci_read32(d, (u32)msi + (is64 ? PCI_MSI_PENDING_64 : PCI_MSI_PENDING_32)));
        }

        kprintf(")");
    }

    int msix = pci_find_cap(d, PCI_CAP_ID_MSIX);
    if (msix) {
        u16 mc = pci_read16(d, (u32)msix + PCI_MSIX_FLAGS);
        u32 tbl = pci_read32(d, (u32)msix + PCI_MSIX_TABLE),
            pba = pci_read32(d, (u32)msix + PCI_MSIX_PBA);
        u64 tbase = pci_bar(d, (int)(tbl & PCI_MSIX_TABLE_BIR), NULL);
        u64 pbase = pci_bar(d, (int)(pba & PCI_MSIX_PBA_BIR), NULL);
        kprintf(" MSIX@%02x(mc=%04x", msix, mc);

        if (tbase) {
            volatile u32 *t =
                (volatile u32 *)mmio_map(tbase + (tbl & ~PCI_MSIX_TABLE_BIR), PCI_MSIX_ENTRY_SIZE);
            if (t) {
                kprintf(" e0=[%08x %08x %08x %08x]", t[0], t[1], t[2], t[3]);
                mmio_unmap((void *)t, PCI_MSIX_ENTRY_SIZE);
            }
        }

        if (pbase) {
            volatile u32 *p = (volatile u32 *)mmio_map(pbase + (pba & ~PCI_MSIX_PBA_BIR), 4);
            if (p) {
                kprintf(" pba=%08x", p[0]);
                mmio_unmap((void *)p, 4);
            }
        }

        kprintf(")");
    }

    kprintf("\n");
    return 0;
}

void pci_list_irq(void)
{
    irq_diag();
    pci_walk(list_cb_irq, NULL);
}

typedef struct PciEnumWrap {
    void (*cb)(const PciDev *d, const char *cls_name, void *ctx);
    void *ctx;
} PciEnumWrap;

static int enum_all_cb(const PciDev *d, void *ctx)
{
    PciEnumWrap *w = (PciEnumWrap *)ctx;
    w->cb(d, class_name(d), w->ctx);
    return 0;
}

void pci_enum_all(void (*cb)(const PciDev *d, const char *cls_name, void *ctx), void *ctx)
{
    if (!cb) {
        return;
    }

    PciEnumWrap w = {cb, ctx};
    pci_walk(enum_all_cb, &w);
}

static int quiesce_cb(const PciDev *d, void *ctx)
{
    (void)ctx;

    /* Stop bus-master DMA and legacy INTx on storage (0x01), network (0x02),
       and USB/serial-bus (0x0C) controllers. Leave display (0x03) and bridges
       (0x06) untouched so the UEFI GOP framebuffer remains active. */
    if (d->class_code == PCI_BASE_CLASS_STORAGE || d->class_code == PCI_BASE_CLASS_NETWORK ||
        d->class_code == 0x0C) {
        int msi = pci_find_cap(d, PCI_CAP_ID_MSI);
        if (msi) {
            u16 mc = pci_read16(d, (u32)msi + PCI_MSI_FLAGS);
            if (mc & PCI_MSI_FLAGS_ENABLE) {
                pci_write16(d, (u32)msi + PCI_MSI_FLAGS, (u16)(mc & ~PCI_MSI_FLAGS_ENABLE));
            }
        }

        int msix = pci_find_cap(d, PCI_CAP_ID_MSIX);
        if (msix) {
            u16 mc = pci_read16(d, (u32)msix + PCI_MSIX_FLAGS);
            if (mc & PCI_MSIX_FLAGS_ENABLE) {
                pci_write16(d, (u32)msix + PCI_MSIX_FLAGS,
                            (u16)((mc | PCI_MSIX_FLAGS_MASKALL) & ~PCI_MSIX_FLAGS_ENABLE));
            }
        }

        u16 cmd = pci_read16(d, PCI_COMMAND);
        cmd &= ~(u16)PCI_COMMAND_MASTER;
        cmd |= PCI_COMMAND_INTX_DISABLE;
        pci_write16(d, PCI_COMMAND, cmd);
    }

    return 0;
}

void pci_quiesce_dma(void) { pci_walk(quiesce_cb, NULL); }
