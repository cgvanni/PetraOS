/* nvme.c -- multi-controller NVMe driver.
 *
 * Enumerates all PCI NVMe controllers (class 0x01, subclass 0x08, prog_if 0x02)
 * and their active namespaces. Each controller gets its own admin and I/O queue
 * pair (4 pages = 16 KB), MSI-X/MSI interrupt (polling fallback), KMutex, PRP
 * list pages and bounce buffer. One read or write call is split into commands
 * of at most max_xfer bytes (MDTS, at most 2 MB), and up to nslots of them are
 * in flight at a time. The caller's buffer is the DMA target (PRP entries hold
 * the physical address of each of its pages; user pages are pinned while the
 * commands run); only a buffer that is not 4-byte aligned goes through the
 * bounce buffer.
 *
 * Each namespace is registered via disk_register(). exfat.c probes all
 * discovered NVMe/SATA/USB disks read-only via disk_read_dev() and mounts
 * read-write only the selected "PETRAOS" volume (RULES.md 3.1), so
 * non-PetraOS drives (e.g. a main Windows/Linux OS SSD) are never written to.
 */
#include "disk.h"

BlockDev g_disk;

/* Controller registers (BAR0) */
#define REG_CAP      0x00   /* capabilities (64 bit)            */
#define REG_CC       0x14   /* controller configuration         */
#define REG_CSTS     0x1C   /* controller status                */
#define REG_AQA      0x24   /* admin queue sizes                */
#define REG_ASQ      0x28   /* admin submission queue (64 bit)  */
#define REG_ACQ      0x30   /* admin completion queue (64 bit)  */
#define NVME_REG_DBS 0x1000 /* doorbell base                    */

/* Controller configuration / status bits */
#define NVME_CC_ENABLE (1u << 0)
#define NVME_CC_IOSQES (6u << 16)
#define NVME_CC_IOCQES (4u << 20)
#define NVME_CSTS_RDY  (1u << 0)
#define NVME_CSTS_CFS  (1u << 1)

/* Queue creation flags */
#define NVME_QUEUE_PHYS_CONTIG (1u << 0)
#define NVME_CQ_IRQ_ENABLED    (1u << 1)

/* Admin / I/O opcodes and Identify CNS values */
#define nvme_admin_create_sq 0x01
#define nvme_admin_create_cq 0x05
#define nvme_admin_identify  0x06
#define nvme_admin_abort_cmd 0x08
#define nvme_cmd_write       0x01u
#define nvme_cmd_read        0x02u
#define NVME_ID_CNS_NS       0x00
#define NVME_ID_CNS_CTRL     0x01

/* Identify Controller / Namespace structure byte offsets */
#define NVME_ID_CTRL_MN_OFF    24
#define NVME_ID_CTRL_MDTS_OFF  77
#define NVME_ID_NS_NLBAF_OFF   25
#define NVME_ID_NS_FLBAS_OFF   26
#define NVME_ID_NS_LBAF_OFF    128
#define NVME_NS_FLBAS_LBA_MASK 0x0Fu

#define PCI_CLASS_STORAGE_EXPRESS 0x010802

#define NVME_MAX_CTRL   8
#define NVME_MAX_DISKS  16
#define QENTRIES        64         /* entries per queue (at most CAP.MQES + 1) */
#define NSLOTS          8          /* I/O commands in flight per controller    */
#define BOUNCE_PAGES    64         /* 256 KB per command through the bounce buffer */
#define MAX_XFER        (2u << 20) /* bytes per command: one PRP list page (512 entries) covers it */
#define ADMIN_TIMEOUT   (15 * HZ)  /* admin commands (Identify, Create Q) */
#define IO_TIMEOUT      (30 * HZ)  /* I/O read / write commands */
#define FLUSH_TIMEOUT   (60 * HZ)  /* NVMe Flush (write cache commit to NAND) */
#define ABORT_TIMEOUT   (5 * HZ)   /* bounded wait for Admin Abort + I/O drain */
#define NVME_MAX_RESETS 4u         /* retire controller after this many resets in NVME_RESET_WIN */
#define NVME_RESET_WIN  (300 * HZ) /* 5-minute reset budget window */
#define POLL_US         1000       /* without an interrupt: busy-poll this long, then a tick */

typedef struct Queue {
    volatile u32 *sq;            /* 64-byte submission entries       */
    volatile u32 *cq;            /* 16-byte completion entries       */
    volatile u32 *sqdb, *cqdb;   /* tail / head doorbells            */
    u16 size, tail, head, phase; /* phase: value of the phase bit of new entries */
    u32 busy;                    /* bit n: command with cid n is in flight */
    u32 failed;                  /* bit n: command cid n completed with an error status */
} Queue;

typedef struct NvmeCtrl {
    int present;
    PciDev pci;
    volatile u8 *regs;
    Queue adm, io;
    u8 *qmem;          /* 4 pages: ASQ, ACQ, IOSQ, IOCQ    */
    u64 *prp;          /* nslots pages: the PRP list of each I/O slot */
    u8 *bounce;        /* BOUNCE_PAGES pages               */
    KMutex lock;       /* the I/O queue, prp and bounce    */
    u64 max_xfer;      /* bytes per command (MDTS, MAX_XFER) */
    u64 max_bounce;    /* bytes per command through the bounce buffer */
    u64 ready_timeout; /* ticks, from CAP.TO               */
    u32 stride;        /* doorbell stride in bytes         */
    u16 qsize;         /* entries per queue                */
    u32 nslots;
    u32 resets;
    u64 reset_win_start;
    int dead;
    u8 dma_unstopped; /* 1 if controller did not confirm CSTS.RDY == 0 on fail */
    int vector;
    u64 irqs;
    char model[44];
} NvmeCtrl;

typedef struct NvmeDisk {
    int ctrl_idx;
    u32 nsid;
    BlockDev dev;
} NvmeDisk;

static NvmeCtrl s_ctrls[NVME_MAX_CTRL];
static int s_nctrls;
static NvmeDisk s_disks[NVME_MAX_DISKS];
static int s_ndisks;
static u8 *g_ident; /* one page for Identify, used during init only */

static u32 rd32(const NvmeCtrl *c, u32 off) { return *(volatile u32 *)(c->regs + off); }
static void wr32(const NvmeCtrl *c, u32 off, u32 v) { *(volatile u32 *)(c->regs + off) = v; }
static u64 rd64(const NvmeCtrl *c, u32 off) { return rd32(c, off) | (u64)rd32(c, off + 4) << 32; }
static void wr64(const NvmeCtrl *c, u32 off, u64 v)
{
    wr32(c, off, (u32)v);
    wr32(c, off + 4, (u32)(v >> 32));
}

static void irq_handler(void *arg)
{
    NvmeCtrl *c = (NvmeCtrl *)arg;
    c->irqs++;
    sched_wake(&c->io);
    sched_wake(&c->adm);
}

/* Wait until CSTS.RDY == want, sleeping a tick per poll. */
static int wait_ready(NvmeCtrl *c, u32 want, u64 timeout)
{
    u64 end = g_ticks + timeout;
    for (;;) {
        u32 s = rd32(c, REG_CSTS);
        if (s == 0xFFFFFFFFu) {
            return 0; /* the device is gone */
        }

        if ((s & NVME_CSTS_RDY) == want) {
            return 1;
        }

        if (want && (s & NVME_CSTS_CFS)) {
            return 0; /* controller fatal status */
        }

        if (g_ticks > end) {
            return 0;
        }

        sched_sleep(&c->adm, 1);
    }
}

/* A command did not complete in time: disable the controller (which stops
   its DMA) and never use its queues again. If CSTS.RDY == 0 is not confirmed,
   also clear PCI Bus Master and mark dma_unstopped so callers do not unpin
   pages that might still be targeted by DMA. */
static void ctrl_fail(NvmeCtrl *c)
{
    c->dead = 1;
    wr32(c, REG_CC, rd32(c, REG_CC) & ~NVME_CC_ENABLE);

    if (!wait_ready(c, 0, c->ready_timeout)) {
        pci_enable_mem(&c->pci);
        c->dma_unstopped = 1;
    }

    kprintf("nvme: %s: command timeout -- controller disabled\n", c->model);
}

static void sq_put(Queue *q, u16 cid, u32 *cmd)
{
    cmd[0] = (cmd[0] & 0xFFFFu) | ((u32)cid << 16);
    volatile u32 *e = q->sq + q->tail * 16;
    for (int i = 0; i < 16; i++) {
        e[i] = cmd[i];
    }
    q->tail = (u16)((q->tail + 1) % q->size);
    q->busy |= 1u << cid;
}

static void sq_ring(Queue *q)
{
    _mm_sfence();
    *q->sqdb = q->tail;
}

/* Take every completion that is in q; one head doorbell write for all of
   them. Returns how many were taken. */
static u32 cq_take(Queue *q)
{
    u32 n = 0;
    for (;;) {
        volatile u32 *ce = q->cq + q->head * 4;

        u32 dw3 = ce[3];
        if (((dw3 >> 16) & 1u) != q->phase) {
            break;
        }

        u32 cid = dw3 & 0xFFFFu;
        if (cid < 32 && (q->busy >> cid & 1)) {
            q->busy &= ~(1u << cid);

            if ((dw3 >> 17) & 0x7FFu) {
                q->failed |= 1u << cid;
            }
        }

        if (++q->head == q->size) {
            q->head = 0;
            q->phase ^= 1;
        }

        n++;
    }

    if (n) {
        *q->cqdb = q->head;
    }

    return n;
}

/* Wait until at least one command of q completes. With an interrupt the
   thread sleeps until it arrives; without one it polls for POLL_US, then a
   tick at a time. Returns 1 if a completion was taken, 0 on timeout or
   controller fatal / gone status. */
static int cq_wait_to(NvmeCtrl *c, Queue *q, u64 timeout)
{
    u64 poll_end = c->vector < 0 ? time_us() + POLL_US : 0;
    u64 end = g_ticks + timeout;
    while (!cq_take(q)) {
        if (poll_end && time_us() < poll_end) {
            _mm_pause();
            continue;
        }

        u32 csts = rd32(c, REG_CSTS);
        if (csts == 0xFFFFFFFFu || (csts & NVME_CSTS_CFS)) {
            return 0;
        }

        if (g_ticks > end) {
            return 0;
        }

        sched_sleep(q, 1);
    }
    return 1;
}

/* One command on q (slot 0), waited for up to `timeout`.
   Returns 1 = completed without error, 0 = completed with NVMe error status,
   -1 = timed out or controller fatal/dead. */
static int cmd_one_raw(NvmeCtrl *c, Queue *q, u32 *cmd, u64 timeout)
{
    if (c->dead) {
        return -1;
    }

    q->failed = 0;
    sq_put(q, 0, cmd);
    sq_ring(q);
    while (q->busy) {
        if (!cq_wait_to(c, q, timeout)) {
            return -1;
        }
    }
    return q->failed ? 0 : 1;
}

static int admin_cmd_raw(NvmeCtrl *c, u32 opcode, u32 nsid, u64 prp1, u32 dw10, u32 dw11,
                         u64 timeout)
{
    u32 cmd[16] = {0};
    cmd[0] = opcode;
    cmd[1] = nsid;
    cmd[6] = (u32)prp1;
    cmd[7] = (u32)(prp1 >> 32);
    cmd[10] = dw10;
    cmd[11] = dw11;
    return cmd_one_raw(c, &c->adm, cmd, timeout);
}

static int admin_cmd(NvmeCtrl *c, u32 opcode, u32 nsid, u64 prp1, u32 dw10, u32 dw11)
{
    int r = admin_cmd_raw(c, opcode, nsid, prp1, dw10, dw11, ADMIN_TIMEOUT);
    if (r < 0) {
        ctrl_fail(c);
        return 0;
    }

    return r;
}

static void queue_init(NvmeCtrl *c, Queue *q, u8 *sq, u8 *cq, u16 qid, u16 size, u32 stride)
{
    q->sq = (volatile u32 *)sq;
    q->cq = (volatile u32 *)cq;
    q->sqdb = (volatile u32 *)(c->regs + NVME_REG_DBS + (2 * qid) * stride);
    q->cqdb = (volatile u32 *)(c->regs + NVME_REG_DBS + (2 * qid + 1) * stride);
    q->size = size;
    q->tail = q->head = 0;
    q->phase = 1;
    q->busy = q->failed = 0;
}

/* Bounded controller reset + I/O queue recreation (caller holds c->lock).
   Confirms CSTS.RDY == 0 (DMA stopped) before reusing queue memory.
   On failure disables the controller via ctrl_fail(). */
static int nvme_reset_ctrl(NvmeCtrl *c)
{
    if (c->dead || !c->qmem || !c->qsize) {
        return 0;
    }

    if (c->resets == 0 || g_ticks - c->reset_win_start > NVME_RESET_WIN) {
        c->resets = 0;
        c->reset_win_start = g_ticks;
    }

    if (c->resets >= NVME_MAX_RESETS) {
        kprintf("nvme: %s: too many controller resets (%u in 5 min) -- disabling\n", c->model,
                c->resets);
        ctrl_fail(c);
        return 0;
    }

    kprintf("nvme: %s: command timeout -- resetting controller\n", c->model);

    if (rd32(c, REG_CSTS) == 0xFFFFFFFFu) {
        ctrl_fail(c);
        return 0;
    }

    wr32(c, REG_CC, rd32(c, REG_CC) & ~NVME_CC_ENABLE);

    if (!wait_ready(c, 0, c->ready_timeout)) {
        ctrl_fail(c);
        return 0;
    }

    memset(c->qmem, 0, 4 * PAGE_SIZE);
    queue_init(c, &c->adm, c->qmem + 0 * PAGE_SIZE, c->qmem + 1 * PAGE_SIZE, 0, c->qsize,
               c->stride);
    queue_init(c, &c->io, c->qmem + 2 * PAGE_SIZE, c->qmem + 3 * PAGE_SIZE, 1, c->qsize, c->stride);
    wr32(c, REG_AQA, ((u32)(c->qsize - 1) << 16) | (u32)(c->qsize - 1));
    wr64(c, REG_ASQ, (u64)c->adm.sq);
    wr64(c, REG_ACQ, (u64)c->adm.cq);
    wr32(c, REG_CC, NVME_CC_IOSQES | NVME_CC_IOCQES | NVME_CC_ENABLE);

    if (!wait_ready(c, 1, c->ready_timeout)) {
        ctrl_fail(c);
        return 0;
    }

    u32 ien = c->vector >= 0 ? NVME_CQ_IRQ_ENABLED : 0u;
    if (admin_cmd_raw(c, nvme_admin_create_cq, 0, (u64)c->io.cq, ((u32)(c->qsize - 1) << 16) | 1u,
                      ien | NVME_QUEUE_PHYS_CONTIG, ADMIN_TIMEOUT) != 1 ||
        admin_cmd_raw(c, nvme_admin_create_sq, 0, (u64)c->io.sq, ((u32)(c->qsize - 1) << 16) | 1u,
                      (1u << 16) | NVME_QUEUE_PHYS_CONTIG, ADMIN_TIMEOUT) != 1) {
        ctrl_fail(c);
        return 0;
    }

    c->resets++;
    kprintf("nvme: %s: controller reset succeeded (resets=%u)\n", c->model, c->resets);
    return 1;
}

/* Try Admin Abort (opcode 0x08) for stuck I/O commands, falling back to a
   bounded controller reset if abort does not drain all in-flight I/O.
   Caller holds c->lock. On return, either DMA has stopped and the controller is
   ready (returns 1), or the controller has been disabled via ctrl_fail (0). */
static int nvme_recover_io(NvmeCtrl *c, int try_abort)
{
    if (c->dead) {
        return 0;
    }

    u32 csts = rd32(c, REG_CSTS);
    if (try_abort && c->io.busy && !c->adm.busy &&
        (csts & (NVME_CSTS_RDY | NVME_CSTS_CFS)) == NVME_CSTS_RDY) {
        u32 stuck = c->io.busy;
        u32 nabort = 0;
        int adm_ok = 1;
        for (u32 cid = 0; cid < 32; cid++) {
            if (!((stuck >> cid) & 1u)) {
                continue;
            }

            /* Admin Abort (0x08): DW10 = (CID << 16) | SQID (1 = I/O SQ). */
            int r =
                admin_cmd_raw(c, nvme_admin_abort_cmd, 0, 0, (cid << 16) | 1u, 0, ABORT_TIMEOUT);
            if (r < 0) {
                adm_ok = 0;
                break;
            }

            nabort++;
        }

        if (adm_ok) {
            u64 drain_end = g_ticks + ABORT_TIMEOUT;
            while (c->io.busy) {
                if (cq_take(&c->io)) {
                    continue;
                }

                u32 s = rd32(c, REG_CSTS);
                if (s == 0xFFFFFFFFu || (s & NVME_CSTS_CFS) || g_ticks > drain_end) {
                    break;
                }

                sched_sleep(&c->io, 1);
            }

            if (!c->io.busy) {
                kprintf("nvme: %s: I/O timeout, aborted %u command(s)\n", c->model, nabort);
                return 1;
            }
        }
    }

    return nvme_reset_ctrl(c);
}

/* One I/O command on slot 0 with timeout + one abort/reset recovery retry. */
static int cmd_one_io(NvmeCtrl *c, u32 *cmd, u64 timeout, int try_abort)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        u32 copy[16];
        memcpy(copy, cmd, sizeof copy);

        int r = cmd_one_raw(c, &c->io, copy, timeout);
        if (r >= 0) {
            return r;
        }

        if (c->dead) {
            return 0;
        }

        if (attempt == 0 && nvme_recover_io(c, try_abort)) {
            continue;
        }

        ctrl_fail(c);
        return 0;
    }
    return 0;
}

static int nvme_init_ctrl(const PciDev *d, int ctrl_idx)
{
    NvmeCtrl *c = &s_ctrls[ctrl_idx];
    memset(c, 0, sizeof *c);
    c->pci = *d;
    c->vector = -1;

    /* Enable PCI Memory Space only while resetting the controller (CC.EN = 0). */
    pci_enable_mem(d);
    u64 barsize, bar = pci_bar(d, 0, &barsize);

    if (!bar || barsize < 0x2000) {
        return 0;
    }

    u64 maplen = barsize < 0x100000 ? barsize : 0x100000;

    c->regs = (volatile u8 *)mmio_map(bar, maplen);
    if (!c->regs) {
        return 0;
    }

    u64 capreg = rd64(c, REG_CAP);
    u32 stride = 4u << ((capreg >> 32) & 0xF);

    u64 timeout = ((capreg >> 24) & 0xFF) * HZ / 2 + HZ;
    if (timeout < 5 * HZ) {
        timeout = 5 * HZ;
    }

    u32 qn = (u32)(capreg & 0xFFFF) + 1;

    u16 qsize = (u16)(qn < QENTRIES ? qn : QENTRIES);
    if (NVME_REG_DBS + 4 * stride > maplen || !((capreg >> 37) & 1) ||
        ((capreg >> 48) & 0xF) != 0 || qsize < 2) {
        return 0;
    }

    c->ready_timeout = timeout;
    c->stride = stride;
    c->qsize = qsize;
    c->nslots = qsize - 1u < NSLOTS ? qsize - 1u : NSLOTS;

    /* Reset controller before enabling PCI Bus Master or interrupts. */
    wr32(c, REG_CC, rd32(c, REG_CC) & ~NVME_CC_ENABLE);

    if (!wait_ready(c, 0, timeout)) {
        return 0;
    }

    pci_enable(d);
    c->vector = pci_setup_irq(d, irq_handler, c);

    c->qmem = (u8 *)pages_alloc(4 + NSLOTS + BOUNCE_PAGES, 1);
    if (!c->qmem) {
        return 0;
    }

    c->prp = (u64 *)(c->qmem + 4 * PAGE_SIZE);
    c->bounce = c->qmem + (4 + NSLOTS) * PAGE_SIZE;

    queue_init(c, &c->adm, c->qmem + 0 * PAGE_SIZE, c->qmem + 1 * PAGE_SIZE, 0, qsize, stride);
    queue_init(c, &c->io, c->qmem + 2 * PAGE_SIZE, c->qmem + 3 * PAGE_SIZE, 1, qsize, stride);
    wr32(c, REG_AQA, ((u32)(qsize - 1) << 16) | (u32)(qsize - 1));
    wr64(c, REG_ASQ, (u64)c->adm.sq);
    wr64(c, REG_ACQ, (u64)c->adm.cq);
    wr32(c, REG_CC, NVME_CC_IOSQES | NVME_CC_IOCQES | NVME_CC_ENABLE);

    if (!wait_ready(c, 1, timeout)) {
        goto fail;
    }

    /* Identify Controller (CNS = 1). */
    memset(g_ident, 0, PAGE_SIZE);

    if (!admin_cmd(c, nvme_admin_identify, 0, (u64)g_ident, NVME_ID_CNS_CTRL, 0)) {
        goto fail;
    }

    int n = 40;
    while (n > 0 && (g_ident[NVME_ID_CTRL_MN_OFF + n - 1] == ' ' ||
                     g_ident[NVME_ID_CTRL_MN_OFF + n - 1] == 0)) {
        n--;
    }
    for (int i = 0; i < n; i++) {
        u8 ch = g_ident[NVME_ID_CTRL_MN_OFF + i];
        c->model[i] = (char)(ch >= 32 && ch < 127 ? ch : '?');
    }
    c->model[n] = 0;

    /* MDTS: 2^mdts pages of CAP.MPSMIN (4 KB) per command, 0 = no limit. */
    u32 mdts = g_ident[NVME_ID_CTRL_MDTS_OFF];
    c->max_xfer = MAX_XFER;
    c->max_bounce = BOUNCE_PAGES * PAGE_SIZE;

    if (mdts && mdts < 20 && ((u64)PAGE_SIZE << mdts) < c->max_xfer) {
        c->max_xfer = (u64)PAGE_SIZE << mdts;
    }

    if (c->max_bounce > c->max_xfer) {
        c->max_bounce = c->max_xfer;
    }

    u32 nn = *(u32 *)(g_ident + 516); /* Number of Namespaces */
    if (nn == 0) {
        nn = 1;
    }

    if (nn > 8) {
        nn = 8;
    }

    /* Create I/O completion and submission queues. */
    u32 ien = c->vector >= 0 ? NVME_CQ_IRQ_ENABLED : 0u;
    if (!admin_cmd(c, nvme_admin_create_cq, 0, (u64)c->io.cq, ((u32)(qsize - 1) << 16) | 1u,
                   ien | NVME_QUEUE_PHYS_CONTIG) ||
        !admin_cmd(c, nvme_admin_create_sq, 0, (u64)c->io.sq, ((u32)(qsize - 1) << 16) | 1u,
                   (1u << 16) | NVME_QUEUE_PHYS_CONTIG)) {
        goto fail;
    }

    c->present = 1;

    if (c->vector >= 0) {
        kprintf("nvme: %02x:%02x.%u %s: interrupt vector %d, %llu KB per command, %u in flight\n",
                d->bus, d->dev, d->fn, c->model, c->vector, c->max_xfer >> 10, c->nslots);
    } else {
        kprintf(
            "nvme: %02x:%02x.%u %s: no interrupt (polling), %llu KB per command, %u in flight\n",
            d->bus, d->dev, d->fn, c->model, c->max_xfer >> 10, c->nslots);
    }

    /* Probe namespaces 1..nn. */
    int found = 0;
    for (u32 nsid = 1; nsid <= nn && s_ndisks < NVME_MAX_DISKS; nsid++) {
        memset(g_ident, 0, PAGE_SIZE);

        if (!admin_cmd(c, nvme_admin_identify, nsid, (u64)g_ident, NVME_ID_CNS_NS, 0)) {
            continue;
        }

        u64 nsze = *(u64 *)g_ident;
        u32 flbas = g_ident[NVME_ID_NS_FLBAS_OFF],
            fmt = (flbas & NVME_NS_FLBAS_LBA_MASK) |
                  (g_ident[NVME_ID_NS_NLBAF_OFF] >= 16 ? ((flbas >> 5) & 3u) << 4 : 0u);

        if (fmt > 63) {
            continue;
        }

        u32 lbaf = *(u32 *)(g_ident + NVME_ID_NS_LBAF_OFF + 4 * fmt);

        u32 lbads = (lbaf >> 16) & 0xFFu;
        if (nsze == 0 || (lbads != 9 && lbads != 12) || (lbaf & 0xFFFFu) != 0) {
            continue;
        }

        NvmeDisk *dk = &s_disks[s_ndisks++];
        dk->ctrl_idx = ctrl_idx;
        dk->nsid = nsid;
        dk->dev.present = 1;
        dk->dev.nblocks = nsze;
        dk->dev.block_size = 1u << lbads;
        kstrlcpy(dk->dev.model, c->model, sizeof dk->dev.model);
        found++;
    }
    return found > 0;

fail:
    /* The controller may still own the queue memory: leave it allocated
       unless the controller is disabled again. */
    wr32(c, REG_CC, rd32(c, REG_CC) & ~NVME_CC_ENABLE);

    if (wait_ready(c, 0, timeout)) {
        pages_free(c->qmem, 4 + NSLOTS + BOUNCE_PAGES);
        c->qmem = NULL;
    }

    c->present = 0;
    return 0;
}

static int nvme_read_cb(void *ctx, u64 lba, u64 count, void *buf);
static int nvme_write_cb(void *ctx, u64 lba, u64 count, const void *buf);
static int nvme_flush_cb(void *ctx);

int nvme_init_all(void)
{
    PciDev d;

    if (!g_ident) {
        g_ident = (u8 *)pages_alloc(1, 1);
        if (!g_ident) {
            return 0;
        }
    }

    for (int idx = 0; s_nctrls < NVME_MAX_CTRL &&
                      pci_find_class(PCI_CLASS_STORAGE_EXPRESS >> 16,
                                     (PCI_CLASS_STORAGE_EXPRESS >> 8) & 0xFF, idx, &d);
         idx++) {
        if (d.prog_if != (PCI_CLASS_STORAGE_EXPRESS & 0xFF)) {
            continue; /* NVMe I/O controller */
        }

        if (nvme_init_ctrl(&d, s_nctrls)) {
            s_nctrls++;
        }
    }
    for (int i = 0; i < s_ndisks; i++) {
        NvmeDisk *dk = &s_disks[i];
        NvmeCtrl *c = &s_ctrls[dk->ctrl_idx];
        DiskDev dd;
        memset(&dd, 0, sizeof dd);
        ksnprintf(dd.name, sizeof dd.name, "nvme%d", i);
        ksnprintf(dd.loc, sizeof dd.loc, "%02x:%02x.%u ns%u", c->pci.bus, c->pci.dev, c->pci.fn,
                  dk->nsid);
        dd.dev = dk->dev;
        dd.ctx = dk;
        dd.read = nvme_read_cb;
        dd.write = nvme_write_cb;
        dd.flush = nvme_flush_cb;
        disk_register(&dd);
    }
    return s_ndisks;
}

/* PRP1/PRP2 for `bytes` at buf (4-byte aligned, at most max_xfer): the
   physical address of each page, in the list page of `slot` if more than
   two pages are touched. 0 if a page is not mapped. */
static int build_prp(NvmeCtrl *c, u32 slot, u8 *buf, u64 bytes, u64 *prp1, u64 *prp2)
{
    u64 va = (u64)buf, first = va & ~(u64)(PAGE_SIZE - 1);
    u64 npages = (va + bytes - first + PAGE_SIZE - 1) / PAGE_SIZE;
    u64 *list = c->prp + (u64)slot * (PAGE_SIZE / 8);
    *prp1 = disk_dma_addr(buf);
    *prp2 = 0;

    if (!*prp1) {
        return 0;
    }

    for (u64 i = 1; i < npages; i++) {
        u64 pa = disk_dma_addr((u8 *)(first + i * PAGE_SIZE));
        if (!pa) {
            return 0;
        }

        if (npages == 2) {
            *prp2 = pa;
        } else {
            list[i - 1] = pa;
        }
    }

    if (npages > 2) {
        *prp2 = (u64)list;
    }

    return 1;
}

static void rw_cmd(u32 *cmd, int write, u32 nsid, u64 prp1, u64 prp2, u64 lba, u64 nb)
{
    memset(cmd, 0, 64);
    cmd[0] = write ? nvme_cmd_write : nvme_cmd_read;
    cmd[1] = nsid;
    cmd[6] = (u32)prp1;
    cmd[7] = (u32)(prp1 >> 32);
    cmd[8] = (u32)prp2;
    cmd[9] = (u32)(prp2 >> 32);
    cmd[10] = (u32)lba;
    cmd[11] = (u32)(lba >> 32);
    cmd[12] = (u32)(nb - 1);
}

/* count blocks at lba to/from buf (4-byte aligned, every page mapped for
   the whole call), in commands of at most max_xfer bytes with up to nslots
   in flight. Returns 1 = ok, 0 = media/PRP error, -1 = timeout (DMA stopped
   via abort/reset or ctrl_fail before returning). */
static int xfer_direct(NvmeCtrl *c, NvmeDisk *dk, int write, u64 lba, u64 count, u8 *buf,
                       int allow_recover)
{
    Queue *q = &c->io;
    u32 bs = dk->dev.block_size;
    u64 per = c->max_xfer / bs;
    int ok = 1;
    q->failed = 0;
    for (;;) {
        int added = 0;
        while (ok && count && q->busy != (1u << c->nslots) - 1u) {
            u32 slot = 0;
            while (q->busy >> slot & 1) {
                slot++;
            }
            u64 nb = count < per ? count : per, prp1, prp2;
            u32 cmd[16];

            if (!build_prp(c, slot, buf, nb * bs, &prp1, &prp2)) {
                ok = 0;
                break;
            }

            rw_cmd(cmd, write, dk->nsid, prp1, prp2, lba, nb);
            sq_put(q, (u16)slot, cmd);
            added = 1;
            lba += nb;
            count -= nb;
            buf += nb * bs;
        }

        if (added) {
            sq_ring(q);
        }

        if (!q->busy) {
            break;
        }

        if (!cq_wait_to(c, q, IO_TIMEOUT)) {
            if (allow_recover) {
                nvme_recover_io(c, 1);
            } else {
                ctrl_fail(c);
            }

            return -1;
        }

        if (q->failed) {
            ok = 0;
        }
    }
    return ok && !q->failed ? 1 : 0;
}

/* Through the bounce buffer, one command at a time: for buffers that are
   not 4-byte aligned. A read is copied out with disk_copy_out(). */
static int xfer_bounce(NvmeCtrl *c, NvmeDisk *dk, int write, u64 lba, u64 count, u8 *buf)
{
    u32 bs = dk->dev.block_size;
    u64 per = c->max_bounce / bs;
    while (count) {
        u64 nb = count < per ? count : per, bytes = nb * bs, prp1, prp2;
        u32 cmd[16];

        if (write) {
            memcpy(c->bounce, buf, bytes);
        }

        if (!build_prp(c, 0, c->bounce, bytes, &prp1, &prp2)) {
            return 0;
        }

        rw_cmd(cmd, write, dk->nsid, prp1, prp2, lba, nb);

        if (!cmd_one_io(c, cmd, IO_TIMEOUT, 1)) {
            return 0;
        }

        if (!write && !disk_copy_out(buf, c->bounce, bytes)) {
            return 0;
        }

        lba += nb;
        count -= nb;
        buf += bytes;
    }
    return 1;
}

static int xfer_disk(NvmeDisk *dk, int write, u64 lba, u64 count, u8 *buf)
{
    NvmeCtrl *c = &s_ctrls[dk->ctrl_idx];
    u32 bs = dk->dev.block_size;

    if (!dk->dev.present || !count || count > dk->dev.nblocks || lba > dk->dev.nblocks - count) {
        return 0;
    }

    kmutex_lock(&c->lock);
    int ok = 0, pin = 0;

    if (c->dead) {
        ok = 0;
    } else if ((u64)buf & 3) {
        ok = xfer_bounce(c, dk, write, lba, count, buf);
    } else {
        /* User pages stay mapped to this process while the device uses them.
           Kernel memory (identity map, or direct map above USER_MAX) needs no pin. */
        u64 va = (u64)buf, first = va & ~(u64)(PAGE_SIZE - 1);

        int user = va >= USER_MIN && va < USER_MAX;
        if (user) {
            pin = vm_pin(first, (va + count * bs - first + PAGE_SIZE - 1) / PAGE_SIZE, !write);
        }

        if (user && !pin) {
            ok = xfer_bounce(c, dk, write, lba, count, buf);
        } else {
            for (int attempt = 0; attempt < 2; attempt++) {
                int r = xfer_direct(c, dk, write, lba, count, buf, attempt == 0);
                if (r >= 0) {
                    ok = r;
                    break;
                }

                if (c->dead) {
                    ok = 0;
                    break;
                }
            }
        }

        if (pin && !c->dma_unstopped) {
            vm_unpin(pin);
        }
    }

    kmutex_unlock(&c->lock);
    return ok;
}

static int nvme_read_cb(void *ctx, u64 lba, u64 count, void *buf)
{
    return xfer_disk((NvmeDisk *)ctx, 0, lba, count, (u8 *)buf);
}

static int nvme_write_cb(void *ctx, u64 lba, u64 count, const void *buf)
{
    return xfer_disk((NvmeDisk *)ctx, 1, lba, count, (u8 *)buf);
}

static int nvme_flush_cb(void *ctx)
{
    NvmeDisk *dk = (NvmeDisk *)ctx;
    NvmeCtrl *c = &s_ctrls[dk->ctrl_idx];
    kmutex_lock(&c->lock);
    u32 cmd[16] = {0};
    cmd[1] = dk->nsid;
    int ok = cmd_one_io(c, cmd, FLUSH_TIMEOUT, 1);
    kmutex_unlock(&c->lock);
    return ok;
}
