/* ahci.c -- AHCI 1.x SATA disk driver (PCI class 0x01/0x06/0x01).
 *
 * Supports Intel PCH AHCI (X99 / Q35 ICH9) and discrete AHCI controllers.
 * Probes all implemented SATA ports for ATA drives (signature 0x00000101),
 * identifies capacity/model, and registers them in the unified disk registry
 * (exfat.c) for safe read-only exFAT probing.
 *
 * One command (slot 0) at a time per port, of at most AHCI_PRDT_MAX - 1
 * pages: the PRDT holds the physical address of each page of the caller's
 * buffer (user pages are pinned meanwhile); a buffer that is not 2-byte
 * aligned goes through the 64 KB bounce buffer. The waiting thread sleeps
 * until the controller's MSI (or, without one, the next timer tick). A port
 * whose command times out is stopped and never used again.
 */
#include "disk.h"

#define AHCI_MAX_CTRL   4
#define AHCI_MAX_DISKS  8
#define AHCI_BOUNCE_SZ  65536u      /* 64 KB bounce buffer (128 x 512B sectors) */
#define AHCI_PRDT_MAX   128         /* PRDT entries in the command table (16 bytes each, at +0x80) */
#define AHCI_TIMEOUT    (5 * HZ)

/* HBA Generic Host Control registers (BAR5) */
#define HBA_CAP         0x00
#define HBA_GHC         0x04
#define HBA_IS          0x08
#define HBA_PI          0x0C
#define HBA_CAP2        0x24
#define HBA_BOHC        0x28

#define GHC_IE          (1u << 1)   /* interrupt enable */
#define GHC_AE          (1u << 31)  /* AHCI enable */

/* Port registers (BAR5 + 0x100 + port * 0x80) */
#define PX_CLB          0x00
#define PX_CLBU         0x04
#define PX_FB           0x08
#define PX_FBU          0x0C
#define PX_IS           0x10
#define PX_IE           0x14
#define PX_CMD          0x18
#define PX_TFD          0x20
#define PX_SIG          0x24
#define PX_SSTS         0x28
#define PX_SERR         0x30
#define PX_CI           0x38

#define PX_CMD_ST       (1u << 0)
#define PX_CMD_FRE      (1u << 4)
#define PX_CMD_FR       (1u << 14)
#define PX_CMD_CR       (1u << 15)

/* PxIS / PxIE bits: D2H register FIS, PIO setup FIS, DMA setup FIS, set
   device bits FIS; interface, host bus data, host bus fatal, task file errors. */
#define PX_IS_IFS       (1u << 27)
#define PX_IS_HBDS      (1u << 28)
#define PX_IS_HBFS      (1u << 29)
#define PX_IS_TFES      (1u << 30)
#define PX_IS_ERR       (PX_IS_IFS | PX_IS_HBDS | PX_IS_HBFS | PX_IS_TFES)
#define PX_IE_ALL       (0xFu | PX_IS_ERR)

#define SATA_SIG_ATA    0x00000101u

/* ATA commands */
#define ATA_CMD_READ_DMA_EX  0x25u
#define ATA_CMD_WRITE_DMA_EX 0x35u
#define ATA_CMD_FLUSH_EX     0xEAu
#define ATA_CMD_IDENTIFY     0xECu

typedef struct AhciCtrl {
    volatile u8 *abar;
    int          vector;
    u64          irqs;
} AhciCtrl;

typedef struct AhciDisk {
    int          present;
    int          dead;              /* a command timed out: the port is stopped */
    PciDev       pci;
    AhciCtrl    *ctrl;
    u32          port;
    volatile u8 *pregs;
    u8          *clb;               /* 4 KB page: Command List (+0) & Recv FIS (+0x800) */
    u8          *ctbl;              /* 4 KB page: Command Table (slot 0)                */
    volatile u32 irq_is;            /* PxIS bits taken by the interrupt handler          */
    BlockDev     dev;
} AhciDisk;

static AhciCtrl s_ctrls[AHCI_MAX_CTRL];
static AhciDisk s_disks[AHCI_MAX_DISKS];
static int      s_ndisks;
static u8      *s_bounce;           /* shared 64 KB DMA bounce buffer (< 4 GB)          */
static KMutex   s_lock;

static u32  rd32(volatile u8 *b, u32 o) { return *(volatile u32 *)(b + o); }
static void wr32(volatile u8 *b, u32 o, u32 v) { *(volatile u32 *)(b + o) = v; }

/* MSI of a controller: take and clear the status of every port that
   signalled, and wake the thread waiting on it. */
static void ahci_irq(void *arg)
{
    AhciCtrl *c = (AhciCtrl *)arg;
    u32 is = rd32(c->abar, HBA_IS);
    c->irqs++;
    for (int i = 0; i < s_ndisks; i++) {
        AhciDisk *d = &s_disks[i];
        if (d->ctrl != c || !(is >> d->port & 1)) continue;
        u32 pis = rd32(d->pregs, PX_IS);
        wr32(d->pregs, PX_IS, pis);
        d->irq_is |= pis;
        sched_wake(d);
    }
    wr32(c->abar, HBA_IS, is);
}

static int port_stop(volatile u8 *pr)
{
    u32 cmd = rd32(pr, PX_CMD);
    cmd &= ~(PX_CMD_ST | PX_CMD_FRE);
    wr32(pr, PX_CMD, cmd);
    u64 end = g_ticks + HZ / 2;
    while (rd32(pr, PX_CMD) & (PX_CMD_FR | PX_CMD_CR)) {
        if (g_ticks > end) return 0;
        sched_sleep(s_disks, 1);
    }
    return 1;
}

static void port_start(volatile u8 *pr)
{
    u64 end = g_ticks + HZ / 2;
    while ((rd32(pr, PX_CMD) & PX_CMD_CR) && g_ticks <= end)
        sched_sleep(s_disks, 1);
    u32 cmd = rd32(pr, PX_CMD);
    wr32(pr, PX_CMD, cmd | PX_CMD_FRE);
    wr32(pr, PX_CMD, cmd | PX_CMD_FRE | PX_CMD_ST);
}

/* A wait for the port timed out: stop it (which ends its DMA) and mark it
   failed, so that no command is issued to it again. */
static int port_fail(AhciDisk *d)
{
    d->dead = 1;
    port_stop(d->pregs);
    kprintf("ahci: port %u (%s): command timeout -- port disabled\n", d->port, d->dev.model);
    return 0;
}

/* AHCI 1.3 section 6.2.2 error recovery (TFES / HBFS / HBDS / IFS):
   clear PxCMD.ST, wait for PxCMD.CR == 0 (which clears PxCI), clear PxSERR
   and PxIS, and restart PxCMD.ST so subsequent commands can succeed. */
static void port_recover(AhciDisk *d)
{
    volatile u8 *pr = d->pregs;
    u32 cmd = rd32(pr, PX_CMD);
    wr32(pr, PX_CMD, cmd & ~PX_CMD_ST);
    u64 end = g_ticks + HZ / 2;
    while (rd32(pr, PX_CMD) & PX_CMD_CR) {
        if (g_ticks > end) {
            port_fail(d);
            return;
        }
        sched_sleep(s_disks, 1);
    }
    wr32(pr, PX_SERR, 0xFFFFFFFFu);
    wr32(pr, PX_IS, 0xFFFFFFFFu);
    d->irq_is = 0;
    cmd = rd32(pr, PX_CMD);
    wr32(pr, PX_CMD, cmd | PX_CMD_FRE | PX_CMD_ST);
}

/* PRDT entries for `bytes` at buf (2-byte aligned): one per page, each the
   physical address of that part of the buffer. 0 if a page is not mapped. */
static int build_prdt(AhciDisk *d, const u8 *buf, u32 bytes, u32 *nent)
{
    u32 *prdt = (u32 *)(d->ctbl + 0x80), n = 0;
    while (bytes) {
        u64 pa = disk_dma_addr(buf);
        u32 k = PAGE_SIZE - (u32)((u64)buf & (PAGE_SIZE - 1));
        if (k > bytes) k = bytes;
        if (!pa || n == AHCI_PRDT_MAX) return 0;
        prdt[n * 4 + 0] = (u32)pa;
        prdt[n * 4 + 1] = (u32)(pa >> 32);
        prdt[n * 4 + 2] = 0;
        prdt[n * 4 + 3] = k - 1u;                   /* DBC (byte count - 1, odd) */
        n++;
        buf += k;
        bytes -= k;
    }
    if (n) prdt[(n - 1) * 4 + 3] |= 1u << 31;       /* I: interrupt on the last one */
    *nent = n;
    return 1;
}

/* Issue one ATA command on slot 0 (with optional DMA data transfer of
   `bytes` at dma_buf, which build_prdt accepts). */
static int ahci_cmd(AhciDisk *d, u8 ata_cmd, u64 lba, u16 sectors, int write, const void *dma_buf, u32 bytes)
{
    volatile u8 *pr = d->pregs;
    if (d->dead) return 0;

    /* Wait until port is not busy (BSY | DRQ clear). */
    u64 end = g_ticks + AHCI_TIMEOUT;
    while (rd32(pr, PX_TFD) & 0x88u) {
        if (g_ticks > end) return port_fail(d);
        sched_sleep(d, 1);
    }

    wr32(pr, PX_IS, 0xFFFFFFFFu);
    d->irq_is = 0;

    u32 nent = 0;
    memset(d->ctbl, 0, 0x80);
    if (bytes && !build_prdt(d, (const u8 *)dma_buf, bytes, &nent)) return 0;

    /* Command Header 0 (32 bytes at clb + 0) */
    u32 *hdr = (u32 *)d->clb;
    memset(hdr, 0, 32);
    u32 flags = 5u;                                 /* CFL = 5 dwords (20-byte H2D FIS) */
    if (write) flags |= (1u << 6);                  /* W = write */
    hdr[0] = flags | (nent << 16);                  /* PRDTL */
    hdr[1] = 0;                                     /* PRDBC */
    hdr[2] = (u32)(u64)d->ctbl;
    hdr[3] = (u32)((u64)d->ctbl >> 32);

    /* Command Table: H2D Register FIS (20 bytes at ctbl + 0), PRDT at +0x80 */
    u8 *fis = d->ctbl;
    fis[0] = 0x27;                                  /* FIS_TYPE_REG_H2D */
    fis[1] = 0x80;                                  /* C = command      */
    fis[2] = ata_cmd;
    fis[4] = (u8)(lba & 0xFF);
    fis[5] = (u8)((lba >> 8) & 0xFF);
    fis[6] = (u8)((lba >> 16) & 0xFF);
    fis[7] = (ata_cmd == ATA_CMD_IDENTIFY || ata_cmd == ATA_CMD_FLUSH_EX) ? 0x00u : 0x40u; /* LBA mode */
    fis[8] = (u8)((lba >> 24) & 0xFF);
    fis[9] = (u8)((lba >> 32) & 0xFF);
    fis[10] = (u8)((lba >> 40) & 0xFF);
    fis[12] = (u8)(sectors & 0xFF);
    fis[13] = (u8)(sectors >> 8);

    _mm_sfence();
    wr32(pr, PX_CI, 1u);

    end = g_ticks + AHCI_TIMEOUT;
    for (;;) {
        u32 is = rd32(pr, PX_IS) | d->irq_is;
        if (is & PX_IS_ERR) {                       /* TFES / HBFS / HBDS / IFS */
            port_recover(d);
            return 0;
        }
        if (!(rd32(pr, PX_CI) & 1u)) {
            u32 tfd = rd32(pr, PX_TFD);
            if (tfd & 0x01u) {                      /* ERR bit set */
                port_recover(d);
                return 0;
            }
            return 1;
        }
        if (g_ticks > end)
            return port_fail(d);
        sched_sleep(d, 1);
    }
}

static int ahci_xfer(void *ctx, int write, u64 lba, u64 count, u8 *buf)
{
    AhciDisk *d = (AhciDisk *)ctx;
    if (!d->present || !count || count > d->dev.nblocks || lba > d->dev.nblocks - count) return 0;
    kmutex_lock(&s_lock);
    u32 bs = d->dev.block_size;
    u64 va = (u64)buf, first = va & ~(u64)(PAGE_SIZE - 1);
    int pin = 0, ok = 1;
    int direct = !(va & 1);
    if (direct && va >= USER_MIN) {
        /* User pages stay mapped to this process while the device uses them. */
        pin = vm_pin(first, (va + count * bs - first + PAGE_SIZE - 1) / PAGE_SIZE, !write);
        direct = pin != 0;
    }
    u64 max_sec = (direct ? (u64)(AHCI_PRDT_MAX - 1) * PAGE_SIZE : AHCI_BOUNCE_SZ) / bs;
    while (count && ok) {
        u32 nb = (u32)(count < max_sec ? count : max_sec);
        u32 bytes = nb * bs;
        u8 *mem = direct ? buf : s_bounce;
        if (write && !direct) memcpy(s_bounce, buf, bytes);
        ok = ahci_cmd(d, write ? ATA_CMD_WRITE_DMA_EX : ATA_CMD_READ_DMA_EX,
                      lba, (u16)nb, write, mem, bytes);
        if (ok && !write && !direct) ok = disk_copy_out(buf, s_bounce, bytes);
        lba += nb;
        count -= nb;
        buf += bytes;
    }
    if (pin) vm_unpin(pin);
    kmutex_unlock(&s_lock);
    return ok;
}

static int ahci_read_cb(void *ctx, u64 lba, u64 count, void *buf) { return ahci_xfer(ctx, 0, lba, count, (u8 *)buf); }
static int ahci_write_cb(void *ctx, u64 lba, u64 count, const void *buf) { return ahci_xfer(ctx, 1, lba, count, (u8 *)buf); }
static int ahci_flush_cb(void *ctx)
{
    AhciDisk *d = (AhciDisk *)ctx;
    if (!d->present) return 0;
    kmutex_lock(&s_lock);
    int ok = ahci_cmd(d, ATA_CMD_FLUSH_EX, 0, 0, 0, NULL, 0);
    kmutex_unlock(&s_lock);
    return ok;
}

static void ahci_probe_ctrl(const PciDev *pci, AhciCtrl *c)
{
    /* Enable PCI Memory Space only while stopping all implemented ports. */
    pci_enable_mem(pci);
    u64 barsize, bar = pci_bar(pci, 5, &barsize);
    if (!bar || barsize < 0x180) return;
    u64 maplen = barsize > 0x10000 ? 0x10000 : barsize;
    volatile u8 *abar = (volatile u8 *)mmio_map(bar, maplen);
    if (!abar) return;
    c->abar = abar;
    c->vector = -1;

    /* BIOS/OS handoff (BOHC) if supported by CAP2.BOH */
    if (rd32(abar, HBA_CAP2) & 1u) {
        wr32(abar, HBA_BOHC, rd32(abar, HBA_BOHC) | 2u);    /* OOS = 1 */
        u64 end = g_ticks + HZ;
        while ((rd32(abar, HBA_BOHC) & 1u) && g_ticks <= end)
            sched_sleep(s_disks, 1);
    }

    /* Enable AHCI mode with interrupts masked, and stop EVERY implemented port
       (including unused/ATAPI ports) before enabling PCI Bus Master. */
    wr32(abar, HBA_GHC, (rd32(abar, HBA_GHC) & ~GHC_IE) | GHC_AE);

    u32 pi = rd32(abar, HBA_PI);
    for (u32 p = 0; p < 32; p++) {
        if (!((pi >> p) & 1u)) continue;
        if (0x100 + (p + 1) * 0x80 > maplen) break;
        volatile u8 *pr = abar + 0x100 + p * 0x80;
        wr32(pr, PX_IE, 0);
        port_stop(pr);
        wr32(pr, PX_SERR, 0xFFFFFFFFu);
        wr32(pr, PX_IS, 0xFFFFFFFFu);
    }
    wr32(abar, HBA_IS, 0xFFFFFFFFu);
    pci_enable(pci);
    int first_disk = s_ndisks;
    for (u32 p = 0; p < 32 && s_ndisks < AHCI_MAX_DISKS; p++) {
        if (!((pi >> p) & 1u)) continue;
        if (0x100 + (p + 1) * 0x80 > maplen) break;
        volatile u8 *pr = abar + 0x100 + p * 0x80;
        u32 ssts = rd32(pr, PX_SSTS);
        if ((ssts & 0xFu) != 3u || ((ssts >> 8) & 0xFu) != 1u) continue;
        if (rd32(pr, PX_SIG) != SATA_SIG_ATA) continue;

        if (!port_stop(pr)) continue;

        u8 *clb  = (u8 *)page_alloc();
        u8 *ctbl = (u8 *)page_alloc();
        if (!clb || !ctbl) {
            if (clb) page_free(clb);
            if (ctbl) page_free(ctbl);
            continue;
        }
        wr32(pr, PX_CLB,  (u32)(u64)clb);
        wr32(pr, PX_CLBU, (u32)((u64)clb >> 32));
        wr32(pr, PX_FB,   (u32)((u64)clb + 0x800));
        wr32(pr, PX_FBU,  (u32)(((u64)clb + 0x800) >> 32));
        wr32(pr, PX_SERR, 0xFFFFFFFFu);
        wr32(pr, PX_IS,   0xFFFFFFFFu);
        wr32(pr, PX_IE,   0);
        port_start(pr);

        AhciDisk *d = &s_disks[s_ndisks];
        memset(d, 0, sizeof *d);
        d->pci = *pci;
        d->ctrl = c;
        d->port = p;
        d->pregs = pr;
        d->clb = clb;
        d->ctbl = ctbl;

        memset(s_bounce, 0, 512);
        if (!ahci_cmd(d, ATA_CMD_IDENTIFY, 0, 1, 0, s_bounce, 512)) {
            port_stop(pr);
            page_free(clb);
            page_free(ctbl);
            continue;
        }
        const u16 *id = (const u16 *)s_bounce;
        /* Model name: words 27..46, big-endian pairs of ASCII chars. */
        int n = 0;
        for (int w = 27; w <= 46; w++) {
            u8 hi = (u8)(id[w] >> 8), lo = (u8)(id[w] & 0xFF);
            d->dev.model[n++] = (char)(hi >= 32 && hi < 127 ? hi : ' ');
            d->dev.model[n++] = (char)(lo >= 32 && lo < 127 ? lo : ' ');
        }
        while (n > 0 && d->dev.model[n - 1] == ' ') n--;
        d->dev.model[n] = 0;
        if (!d->dev.model[0]) kstrlcpy(d->dev.model, "SATA Disk", sizeof d->dev.model);

        u64 nsec = (id[83] & (1u << 10))
            ? ((u64)id[100] | ((u64)id[101] << 16) | ((u64)id[102] << 32) | ((u64)id[103] << 48))
            : ((u64)id[60]  | ((u64)id[61]  << 16));
        u32 bs = 512;
        if ((id[106] & 0xC000u) == 0x4000u && (id[106] & (1u << 12))) {
            u32 wsec = (u32)id[117] | ((u32)id[118] << 16);
            if (wsec * 2u == 4096u) bs = 4096u;
        }
        if (nsec == 0) {
            port_stop(pr);
            page_free(clb);
            page_free(ctbl);
            continue;
        }
        d->dev.present = 1;
        d->dev.nblocks = nsec;
        d->dev.block_size = bs;
        d->present = 1;
        s_ndisks++;
    }

    /* Interrupts: one MSI for the controller, every port's command
       completion and error bits. Without it the waits poll each tick. */
    if (s_ndisks > first_disk && (c->vector = pci_setup_irq(pci, ahci_irq, c)) >= 0) {
        for (int i = first_disk; i < s_ndisks; i++) {
            wr32(s_disks[i].pregs, PX_IS, 0xFFFFFFFFu);
            wr32(s_disks[i].pregs, PX_IE, PX_IE_ALL);
        }
        wr32(abar, HBA_IS, 0xFFFFFFFFu);
        wr32(abar, HBA_GHC, rd32(abar, HBA_GHC) | GHC_IE);
    }

    for (int i = first_disk; i < s_ndisks; i++) {
        AhciDisk *d = &s_disks[i];
        DiskDev dd;
        memset(&dd, 0, sizeof dd);
        ksnprintf(dd.name, sizeof dd.name, "sata%d", i);
        ksnprintf(dd.loc, sizeof dd.loc, "%02x:%02x.%u p%u", pci->bus, pci->dev, pci->fn, d->port);
        dd.dev = d->dev;
        dd.ctx = d;
        dd.read = ahci_read_cb;
        dd.write = ahci_write_cb;
        dd.flush = ahci_flush_cb;
        disk_register(&dd);
    }
}

int ahci_init_all(void)
{
    PciDev pci;
    if (!s_bounce) {
        u64 pa = 0;
        s_bounce = (u8 *)dma_alloc(AHCI_BOUNCE_SZ / PAGE_SIZE, 1, DMA_LOW4G | DMA_ZERO, &pa);
        if (!s_bounce) return 0;
    }
    int nctrl = 0;
    for (int idx = 0; nctrl < AHCI_MAX_CTRL && pci_find_class(0x01, 0x06, idx, &pci); idx++) {
        if (pci.prog_if != 0x01) continue;          /* AHCI 1.0 */
        ahci_probe_ctrl(&pci, &s_ctrls[nctrl]);
        nctrl++;
    }
    if (s_ndisks == 0 && s_bounce) {
        dma_free(s_bounce, AHCI_BOUNCE_SZ / PAGE_SIZE);
        s_bounce = NULL;
    }
    return s_ndisks;
}
