/* xhci_msc.inl -- USB Mass Storage Bulk-Only Transport (BOT/SCSI) for xhci.c.
 * Included directly by kernel/drivers/xhci.c.
 */

/* ------------------------------------------- USB Mass Storage (BOT/SCSI) */

#define US_BULK_RESET_REQUEST 0xFF
#define US_BULK_CB_WRAP_LEN   31
#define US_BULK_CB_SIGN       0x43425355u /* 'USBC' */
#define US_BULK_FLAG_IN       0x80u
#define US_BULK_CS_WRAP_LEN   13
#define US_BULK_CS_SIGN       0x53425355u /* 'USBS' */
#define US_BULK_STAT_OK       0
#define US_BULK_STAT_PHASE    2

#define SCSIOP_TEST_UNIT_READY         0x00
#define SCSIOP_REQUEST_SENSE           0x03
#define SCSIOP_INQUIRY                 0x12
#define SCSIOP_READ_CAPACITY           0x25
#define SCSIOP_READ                    0x28u
#define SCSIOP_WRITE                   0x2Au
#define SCSIOP_READ16                  0x88u
#define SCSIOP_WRITE16                 0x8Au
#define SCSIOP_SERVICE_ACTION_IN16     0x9E
#define SERVICE_ACTION_READ_CAPACITY16 0x10
#define INQUIRYDATABUFFERSIZE          36
#define SENSE_BUFFER_SIZE              18

enum {
    US_BULK_CB_OFF_FLAGS = 12,
    US_BULK_CB_OFF_LUN = 13,
    US_BULK_CB_OFF_CBLEN = 14,
    US_BULK_CB_OFF_CDB = 15,
    US_BULK_CS_OFF_STATUS = 12,
    SCSI_INQ_OFF_VENDOR = 8,
    SCSI_INQ_OFF_REV = 32,
    SCSI_RCAP10_OFF_BLOCK_LEN = 4,
    SCSI_RCAP16_OFF_BLOCK_LEN = 8,
};

static u32 be32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}
static u64 be64(const u8 *p) { return ((u64)be32(p) << 32) | be32(p + 4); }
static void put_be16(u8 *p, u16 v)
{
    p[0] = (u8)(v >> 8);
    p[1] = (u8)v;
}
static void put_be32(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)v;
}
static void put_be64(u8 *p, u64 v)
{
    put_be32(p, (u32)(v >> 32));
    put_be32(p + 4, (u32)v);
}

static int msc_port_connected(const XhciMsc *m)
{
    XhciCtrl *c = &s_ctrls[m->ctrl_idx];
    if (m->root_port >= 1 && m->root_port <= c->max_ports) {
        return (rd32(c->op, OP_PORTSC(m->root_port)) & PORTSC_CCS) != 0;
    }

    return 1;
}

static void msc_bot_reset(XhciMsc *m)
{
    XhciCtrl *c = &s_ctrls[m->ctrl_idx];
    if (!xhci_ctrl_ok(c) || !msc_port_connected(m)) {
        return;
    }

    /* USB Mass Storage BOT sec 5.3.4 Reset Recovery: class reset + clear both bulk halts. */
    xhci_ctrl_xfer(c, m->slot_id, USB_TYPE_CLASS | USB_RECIP_INTERFACE, US_BULK_RESET_REQUEST, 0,
                   m->iface, NULL, 0);
    sleep_ms(10);
    xhci_clear_halt(c, m->slot_id, m->ep_in, m->dci_in, &m->ring_in);
    xhci_clear_halt(c, m->slot_id, m->ep_out, m->dci_out, &m->ring_out);
}

static int msc_buf_dma_ok(const XhciCtrl *c, const void *buf, u32 len)
{
    const u8 *p = (const u8 *)buf;
    u32 rem = len;
    while (rem) {
        u64 pa = disk_dma_addr(p);
        if (!pa) {
            return 0;
        }

        u32 k = PAGE_SIZE - (u32)((u64)p & (PAGE_SIZE - 1));
        if (k > rem) {
            k = rem;
        }

        if (!c->ac64 && pa + k > 0x100000000ull) {
            return 0;
        }

        p += k;
        rem -= k;
    }
    return 1;
}

static int msc_bot_cmd_ex(XhciMsc *m, const u8 *cdb, u8 cdb_len, int dir_in, void *data, u32 len,
                          int direct)
{
    XhciCtrl *c = &s_ctrls[m->ctrl_idx];
    u32 max_direct = m->speed >= 4 ? MSC_MAX_XFER_SS : MSC_MAX_XFER_HS;

    if (!xhci_ctrl_ok(c) || !s_msc_cbw || !s_msc_bounce || !msc_port_connected(m)) {
        return 0;
    }

    if (direct ? (len > max_direct) : (len > MSC_BOUNCE_BYTES)) {
        return 0;
    }

    u8 *cbw = s_msc_cbw;
    u8 *csw = s_msc_cbw + 64;
    u32 tag = ++m->tag;

    memset(cbw, 0, US_BULK_CB_WRAP_LEN);
    *(u32 *)(cbw + 0) = US_BULK_CB_SIGN;
    *(u32 *)(cbw + 4) = tag;
    *(u32 *)(cbw + 8) = len;
    cbw[US_BULK_CB_OFF_FLAGS] = dir_in ? US_BULK_FLAG_IN : 0x00u;
    cbw[US_BULK_CB_OFF_LUN] = 0; /* LUN 0 */
    cbw[US_BULK_CB_OFF_CBLEN] = cdb_len;
    memcpy(cbw + US_BULK_CB_OFF_CDB, cdb, cdb_len);

    if (xhci_bulk_xfer(c, m->root_port, m->slot_id, m->ep_out, m->dci_out, &m->ring_out, (u64)cbw,
                       US_BULK_CB_WRAP_LEN, NULL) != 1) {
        msc_bot_reset(m);
        return 0;
    }

    int data_ok = 1;

    if (len > 0) {
        u32 got = 0;
        int rc;

        if (direct) {
            rc = dir_in ? xhci_bulk_xfer_buf(c, m->root_port, m->slot_id, m->ep_in, m->dci_in,
                                             m->mps_in, &m->ring_in, data, len, &got)
                        : xhci_bulk_xfer_buf(c, m->root_port, m->slot_id, m->ep_out, m->dci_out,
                                             m->mps_out, &m->ring_out, data, len, &got);
        } else {
            if (!dir_in) {
                memcpy(s_msc_bounce, data, len);
            }

            rc = dir_in ? xhci_bulk_xfer(c, m->root_port, m->slot_id, m->ep_in, m->dci_in,
                                         &m->ring_in, (u64)s_msc_bounce, len, &got)
                        : xhci_bulk_xfer(c, m->root_port, m->slot_id, m->ep_out, m->dci_out,
                                         &m->ring_out, (u64)s_msc_bounce, len, &got);
        }

        /* Transport timeout/disconnect: reset immediately instead of waiting another 5 s on CSW. */
        if (rc < 0) {
            msc_bot_reset(m);
            return 0;
        }

        /* A READ(10)/READ(16) that stalled or returned fewer bytes than asked for fails. */
        if (rc == 0) {
            data_ok = 0;
        } else if (dir_in) {
            if (got > len) {
                got = len;
            }

            if (got != len && (cdb[0] == SCSIOP_READ || cdb[0] == SCSIOP_READ16)) {
                data_ok = 0;
            } else if (!direct && !disk_copy_out(data, s_msc_bounce, got)) {
                data_ok = 0;
            }
        }

        /* On STALL (rc == 0), BOT requires reading CSW after Clear Feature Halt. */
    }

    memset(csw, 0, US_BULK_CS_WRAP_LEN);
    u32 csw_got = 0;

    int crc = xhci_bulk_xfer(c, m->root_port, m->slot_id, m->ep_in, m->dci_in, &m->ring_in,
                             (u64)csw, US_BULK_CS_WRAP_LEN, &csw_got);
    if (crc == 0) { /* BOT sec 6.7.2: retry CSW once after stall */
        crc = xhci_bulk_xfer(c, m->root_port, m->slot_id, m->ep_in, m->dci_in, &m->ring_in,
                             (u64)csw, US_BULK_CS_WRAP_LEN, &csw_got);
    }

    if (crc != 1 || csw_got < US_BULK_CS_WRAP_LEN || *(u32 *)(csw + 0) != US_BULK_CS_SIGN ||
        *(u32 *)(csw + 4) != tag || csw[US_BULK_CS_OFF_STATUS] == US_BULK_STAT_PHASE) {
        msc_bot_reset(m);
        return 0;
    }

    if (*(u32 *)(csw + 8) != 0 && (cdb[0] == SCSIOP_READ || cdb[0] == SCSIOP_READ16 ||
                                   cdb[0] == SCSIOP_WRITE || cdb[0] == SCSIOP_WRITE16)) {
        data_ok = 0;
    }

    return csw[US_BULK_CS_OFF_STATUS] == US_BULK_STAT_OK && data_ok;
}

static int msc_bot_cmd(XhciMsc *m, const u8 *cdb, u8 cdb_len, int dir_in, void *data, u32 len)
{
    return msc_bot_cmd_ex(m, cdb, cdb_len, dir_in, data, len, 0);
}

static int msc_xfer(void *ctx, int write, u64 lba, u64 count, u8 *buf)
{
    kmutex_lock(&s_xhci_lock);

    XhciMsc *m = msc_from_ctx(ctx);
    if (!m || !m->dev.present || !xhci_ctrl_ok(&s_ctrls[m->ctrl_idx]) || !msc_port_connected(m) ||
        !count || count > m->dev.nblocks || lba > m->dev.nblocks - count) {
        kmutex_unlock(&s_xhci_lock);
        return 0;
    }

    XhciCtrl *c = &s_ctrls[m->ctrl_idx];
    int ok = 1, pin = 0, direct = 1;
    u32 bs = m->dev.block_size;

    u64 va = (u64)buf, first = va & ~(u64)(PAGE_SIZE - 1);
    if (va >= USER_MIN) {
        pin = vm_pin(first, (va + count * bs - first + PAGE_SIZE - 1) / PAGE_SIZE, !write);
        direct = pin != 0;
    }

    u32 max_direct = m->speed >= 4 ? MSC_MAX_XFER_SS : MSC_MAX_XFER_HS;
    if (!c->ac64 && max_direct > MSC_BOUNCE_BYTES) {
        max_direct = MSC_BOUNCE_BYTES;
    }

    u64 max_blk = (direct ? max_direct : MSC_BOUNCE_BYTES) / bs;
    while (count && ok) {
        u32 nb = (u32)(count < max_blk ? count : max_blk);
        u32 bytes = nb * bs;

        int use_direct = direct && msc_buf_dma_ok(c, buf, bytes);
        if (!use_direct && bytes > MSC_BOUNCE_BYTES) {
            nb = MSC_BOUNCE_BYTES / bs;
            bytes = nb * bs;
        }

        u8 cdb[16];
        memset(cdb, 0, sizeof cdb);
        u8 clen;

        if (lba + nb > 0xFFFFFFFFull) { /* READ(16) / WRITE(16) for >2 TB drives */
            cdb[0] = write ? SCSIOP_WRITE16 : SCSIOP_READ16;
            put_be64(cdb + 2, lba);
            put_be32(cdb + 10, nb);
            clen = 16;
        } else { /* READ(10) / WRITE(10) */
            cdb[0] = write ? SCSIOP_WRITE : SCSIOP_READ;
            put_be32(cdb + 2, (u32)lba);
            put_be16(cdb + 7, (u16)nb);
            clen = 10;
        }

        ok = msc_bot_cmd_ex(m, cdb, clen, !write, buf, bytes, use_direct);
        lba += nb;
        count -= nb;
        buf += bytes;
    }

    if (pin) {
        vm_unpin(pin);
    }

    kmutex_unlock(&s_xhci_lock);
    return ok;
}

static int msc_read_cb(void *ctx, u64 lba, u64 count, void *buf)
{
    return msc_xfer(ctx, 0, lba, count, (u8 *)buf);
}
static int msc_write_cb(void *ctx, u64 lba, u64 count, const void *buf)
{
    return msc_xfer(ctx, 1, lba, count, (u8 *)buf);
}
static int msc_flush_cb(void *ctx)
{
    kmutex_lock(&s_xhci_lock);
    XhciMsc *m = msc_from_ctx(ctx);
    /* USB BOT flash drives without a confirmed MODE SENSE WCE=1 cache are write-through;
       sending SCSI SYNCHRONIZE CACHE(10) hangs several USB 2.0 stick firmwares. */
    int ok = m && m->dev.present && xhci_ctrl_ok(&s_ctrls[m->ctrl_idx]) && msc_port_connected(m);
    kmutex_unlock(&s_xhci_lock);
    return ok;
}

static int xhci_setup_msc(XhciCtrl *c, int ctrl_idx, u8 root_port, u8 slot, u8 speed, u16 vid,
                          u16 pid, u8 iface, u8 ep_in, u16 mps_in, u8 ep_out, u16 mps_out)
{
    int mslot = -1;
    for (int i = 0; i < XHCI_MAX_MSC; i++) {
        if (!s_mscs[i].used && !s_mscs[i].detaching) {
            mslot = i;
            break;
        }
    }

    if (mslot < 0) {
        return 0;
    }

    u8 din = (u8)((ep_in & USB_ENDPOINT_NUMBER_MASK) * 2u + 1u);

    u8 dout = (u8)((ep_out & USB_ENDPOINT_NUMBER_MASK) * 2u);
    if (!din || !dout || din > EP_CTX_PER_DEV || dout > EP_CTX_PER_DEV) {
        return 0;
    }

    if (!mps_in) {
        mps_in = 512;
    }

    if (!mps_out) {
        mps_out = 512;
    }

    if (!s_msc_bounce) {
        u64 pa = 0;
        s_msc_bounce = (u8 *)dma_alloc(MSC_BOUNCE_BYTES / PAGE_SIZE, MSC_BOUNCE_BYTES / PAGE_SIZE,
                                       DMA_LOW4G | DMA_ZERO, &pa);

        s_msc_cbw = (u8 *)page_alloc();
        if (!s_msc_bounce || !s_msc_cbw) {
            return 0;
        }
    }

    XhciTrb *tr_in = (XhciTrb *)page_alloc();

    XhciTrb *tr_out = (XhciTrb *)page_alloc();
    if (!tr_in || !tr_out) {
        if (tr_in) {
            page_free(tr_in);
        }

        if (tr_out) {
            page_free(tr_out);
        }

        return 0;
    }

    memset(c->in_ctx, 0, PAGE_SIZE);
    u32 *icc = ctx_slot_ptr(c, c->in_ctx, 0);
    u32 *in_slot = ctx_slot_ptr(c, c->in_ctx, 1);
    u32 *dev_slot = ctx_slot_ptr(c, c->dev_ctx[slot], 0);
    icc[1] = SLOT_FLAG | (1u << din) | (1u << dout);
    memcpy(in_slot, dev_slot, c->csz ? 64u : 32u);
    u32 max_dci = din > dout ? din : dout;

    u32 old_ent = (in_slot[0] >> 27) & (LAST_CTX_MASK >> 27);
    if (max_dci > old_ent) {
        in_slot[0] = (in_slot[0] & ~LAST_CTX_MASK) | LAST_CTX(max_dci);
    }

    u32 *ein = ctx_slot_ptr(c, c->in_ctx, (int)din + 1);
    ein[1] = ERROR_COUNT(3) | EP_TYPE(BULK_IN_EP) | MAX_PACKET(mps_in);
    ein[2] = (u32)((u64)tr_in | EP_CTX_CYCLE_MASK);
    ein[3] = (u32)((u64)tr_in >> 32);
    ein[4] = 3072u;

    u32 *eout = ctx_slot_ptr(c, c->in_ctx, (int)dout + 1);
    eout[1] = ERROR_COUNT(3) | EP_TYPE(BULK_OUT_EP) | MAX_PACKET(mps_out);
    eout[2] = (u32)((u64)tr_out | EP_CTX_CYCLE_MASK);
    eout[3] = (u32)((u64)tr_out >> 32);
    eout[4] = 3072u;

    if (!xhci_cmd(c, (u64)c->in_ctx, 0, TRB_TYPE(TRB_CONFIG_EP) | ((u32)slot << 24), NULL)) {
        page_free(tr_in);
        page_free(tr_out);
        return 0;
    }

    XhciMsc *m = &s_mscs[mslot];
    memset(m, 0, sizeof *m);

    u32 gen = ++s_msc_gen;
    if (!gen) {
        gen = ++s_msc_gen;
    }

    m->gen = gen;
    ring_init(&m->ring_in, tr_in);
    ring_init(&m->ring_out, tr_out);
    m->ctrl_idx = ctrl_idx;
    m->disk_idx = -1;
    m->root_port = root_port;
    m->slot_id = slot;
    m->speed = speed;
    m->iface = iface;
    m->ep_in = ep_in;
    m->ep_out = ep_out;
    m->dci_in = din;
    m->dci_out = dout;
    m->mps_in = mps_in;
    m->mps_out = mps_out;
    m->vid = vid;
    m->pid = pid;

    /* SCSI INQUIRY (36 bytes) */
    u8 inq_cdb[6] = {SCSIOP_INQUIRY, 0, 0, 0, INQUIRYDATABUFFERSIZE, 0};
    u8 inq[INQUIRYDATABUFFERSIZE];
    memset(inq, 0, sizeof inq);

    if (!msc_bot_cmd(m, inq_cdb, 6, 1, inq, INQUIRYDATABUFFERSIZE)) {
        m->ring_in.trbs = m->ring_out.trbs = NULL;
        page_free(tr_in);
        page_free(tr_out);
        return 0;
    }

    int k = 0;
    for (int i = SCSI_INQ_OFF_VENDOR; i < SCSI_INQ_OFF_REV && k < 40; i++) {
        u8 ch = inq[i];
        m->dev.model[k++] = (char)(ch >= 32 && ch < 127 ? ch : ' ');
    }
    while (k > 0 && m->dev.model[k - 1] == ' ') {
        k--;
    }
    m->dev.model[k] = 0;

    if (!m->dev.model[0]) {
        kstrlcpy(m->dev.model, "USB Mass Storage", sizeof m->dev.model);
    }

    /* TEST UNIT READY (retry up to 5 times for UNIT ATTENTION) */
    u8 tur[6] = {SCSIOP_TEST_UNIT_READY};
    u8 rsq[6] = {SCSIOP_REQUEST_SENSE, 0, 0, 0, SENSE_BUFFER_SIZE, 0};
    u8 sense[SENSE_BUFFER_SIZE];
    for (int tries = 0; tries < 5; tries++) {
        if (msc_bot_cmd(m, tur, 6, 0, NULL, 0)) {
            break;
        }

        msc_bot_cmd(m, rsq, 6, 1, sense, SENSE_BUFFER_SIZE);
        sleep_ms(50);
    }

    /* READ CAPACITY(10), falling back to READ CAPACITY(16) for >2 TB drives */
    u8 cap10_cdb[10] = {SCSIOP_READ_CAPACITY};
    u8 cap10[8] = {0};

    if (!msc_bot_cmd(m, cap10_cdb, 10, 1, cap10, 8)) {
        m->ring_in.trbs = m->ring_out.trbs = NULL;
        page_free(tr_in);
        page_free(tr_out);
        return 0;
    }

    u32 last10 = be32(cap10 + 0);
    u32 bs = be32(cap10 + SCSI_RCAP10_OFF_BLOCK_LEN);
    u64 nblocks = (u64)last10 + 1;

    if (last10 == 0xFFFFFFFFu) {
        u8 cap16_cdb[16] = {SCSIOP_SERVICE_ACTION_IN16,
                            SERVICE_ACTION_READ_CAPACITY16,
                            0,
                            0,
                            0,
                            0,
                            0,
                            0,
                            0,
                            0,
                            0,
                            0,
                            0,
                            32,
                            0,
                            0};
        u8 cap16[32] = {0};

        if (msc_bot_cmd(m, cap16_cdb, 16, 1, cap16, 32)) {
            nblocks = be64(cap16 + 0) + 1;
            bs = be32(cap16 + SCSI_RCAP16_OFF_BLOCK_LEN);
        }
    }

    if ((bs != 512 && bs != 4096) || nblocks == 0) {
        m->ring_in.trbs = m->ring_out.trbs = NULL;
        page_free(tr_in);
        page_free(tr_out);
        return 0;
    }

    m->dev.present = 1;
    m->dev.nblocks = nblocks;
    m->dev.block_size = bs;
    m->used = 1;
    s_nmscs++;
    c->mscs++;
    return 1;
}

int xhci_register_disks(void)
{
    int added = 0;
    for (int i = 0; i < XHCI_MAX_MSC; i++) {
        XhciMsc *m = &s_mscs[i];
        if (!m->used || m->disk_idx >= 0) {
            continue;
        }

        DiskDev dd;
        memset(&dd, 0, sizeof dd);
        ksnprintf(dd.name, sizeof dd.name, "usb%d", i);
        ksnprintf(dd.loc, sizeof dd.loc, "xhci%d slot %u", m->ctrl_idx, m->slot_id);
        dd.dev = m->dev;
        dd.ctx = msc_make_ctx(i, m->gen);
        dd.read = msc_read_cb;
        dd.write = msc_write_cb;
        dd.flush = msc_flush_cb;

        int idx = disk_register(&dd);
        if (idx >= 0) {
            m->disk_idx = idx;
            added++;
        }
    }
    return added;
}
