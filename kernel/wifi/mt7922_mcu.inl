/* mt7922_mcu.inl -- MediaTek MT7922/MT7921 MCU command engine, firmware loader, and MAC/BSS/STA
 * setup. Included by kernel/wifi/mt7922.c.
 */

/* ----------------------------------------------------------- MCU Command Engine */

static int mt_mcu_send(MtSoftc *sc, u32 cmd, const void *data, u32 len, int wait_resp, u8 *resp_out,
                       u32 resp_cap, u32 *resp_len_out, int *status_out)
{
    int is_scatter = (cmd == MT_MCU_CMD(MT_CID_FW_SCATTER));
    int is_uni = (cmd & MT_CMD_FLAG_UNI) != 0;
    MtRing *ring = is_scatter ? &sc->tx_fwdl : &sc->tx_mcu;
    u32 hdr_len = is_scatter ? 0u : (is_uni ? (u32)sizeof(MtMcuUniTxd) : (u32)sizeof(MtMcuTxd));
    int ok = 0;

    if (sc->quiesced || sc->stopping || sc->hw_err) {
        return 0;
    }

    if (hdr_len + len > MT_RING_BUF_SZ) {
        kprintf("mt7922: MCU cmd 0x%08x payload too large (%u B)\n", cmd, len);
        return 0;
    }

    kmutex_lock(&sc->mcu_mtx);

    if (sc->quiesced || sc->stopping || sc->hw_err) {
        goto out;
    }

    mt_tx_cleanup(sc, ring);

    if (ring->queued + 1u >= ring->ndesc - 1u) {
        u64 dl = time_us() + 500000ull;
        while (ring->queued + 1u >= ring->ndesc - 1u && !sc->stopping && !sc->hw_err &&
               time_us() < dl) {
            sched_sleep(NULL, 1);
            mt_tx_cleanup(sc, ring);
        }

        if (ring->queued + 1u >= ring->ndesc - 1u) {
            kprintf("mt7922: MCU ring full for cmd 0x%08x\n", cmd);
            goto out;
        }
    }

    u8 seq = (u8)((++sc->mcu_seq) & 0x0Fu);
    if (!seq) {
        seq = (u8)((++sc->mcu_seq) & 0x0Fu);
    }

    u32 slot = ring->head;
    u8 *buf = ring->slots[slot].cpu;
    u32 tot = hdr_len + len;

    if (is_scatter) {
        if (len && data) {
            memcpy(buf, data, len);
        }
    } else {
        memset(buf, 0, hdr_len);

        if (len && data) {
            memcpy(buf + hdr_len, data, len);
        }

        u32 *txd = (u32 *)buf;
        txd[0] = MT_TXD0_TX_BYTES(tot) | MT_TXD0_PKT_FMT(MT_TX_TYPE_CMD) |
                 MT_TXD0_Q_IDX(MT_TX_MCU_PORT_RX_Q0);
        txd[1] = MT_TXD1_LONG_FORMAT | MT_TXD1_HDR_FORMAT(MT_HDR_FORMAT_CMD);

        u8 mcu_cid = (u8)(cmd & 0xFFu);

        if (is_uni) {
            MtMcuUniTxd *u = (MtMcuUniTxd *)buf;
            u->len = (u16)(tot - sizeof(u->txd));
            u->cid = mcu_cid;
            u->pkt_type = MT_MCU_PKT_ID;
            u->seq = seq;
            u->s2d_index = MT_MCU_S2D_H2N;
            u->option = MT_MCU_CMD_UNI_EXT_ACK;
        } else {
            MtMcuTxd *m = (MtMcuTxd *)buf;
            m->len = (u16)(tot - sizeof(m->txd));
            m->pq_id = MT_MCU_PQ_ID(MT_TX_PORT_IDX_MCU, MT_TX_MCU_PORT_RX_Q0);
            m->cid = mcu_cid;
            m->pkt_type = MT_MCU_PKT_ID;
            m->seq = seq;
            m->ext_cid = (u8)((cmd >> 8) & 0xFFu);
            m->s2d_index = MT_MCU_S2D_H2N;

            if (m->ext_cid || (cmd & MT_CMD_FLAG_CE)) {
                m->set_query = (cmd & MT_CMD_FLAG_QUERY) ? MT_MCU_Q_QUERY : MT_MCU_Q_SET;
                m->ext_cid_ack = m->ext_cid ? 1u : 0u;
            } else {
                m->set_query = MT_MCU_Q_NA;
            }
        }
    }

    if (wait_resp) {
        sc->mcu_wait_seq = seq;
        sc->mcu_resp_ready = 0;
        sc->mcu_resp_len = 0;
        sc->mcu_waiting = 1;
        _mm_sfence();
    }

    if (!mt_tx_submit_raw(sc, ring, (u32)ring->slots[slot].pa, tot)) {
        sc->mcu_waiting = 0;
        goto out;
    }

    if (!wait_resp) {
        ok = 1;
        goto out;
    }

    u64 deadline = time_us() + 3000000ull;
    while (!sc->mcu_resp_ready && !sc->stopping && !sc->hw_err && time_us() < deadline) {
        sched_sleep((void *)&sc->mcu_resp_ready, 10);
    }

    sc->mcu_waiting = 0;

    /* Wipe sensitive DMA payloads (e.g., STA_REC_KEY_V2) once firmware has consumed them */
    if (cmd == MT_MCU_UNI_CMD(MT_UNI_STA_REC_UPDATE)) {
        mt_zero_mem(buf, tot);
    }

    if (!sc->mcu_resp_ready) {
        kprintf("mt7922: MCU cmd 0x%08x (seq=%u) timed out (irqs=%llu rx_ev=%llu sta=0x%08x)\n",
                cmd, seq, sc->irqs, sc->mcu_events, mt_raw_rr(sc, MT_WFDMA0_HOST_INT_STA));
        goto out;
    }

    u32 rlen = sc->mcu_resp_len;
    if (rlen < sizeof(MtMcuRxd)) {
        goto out;
    }

    int st = 0;
    u32 pay_off = (u32)sizeof(MtMcuRxd);

    if (cmd == MT_MCU_CMD(MT_CID_PATCH_SEM_CONTROL) || cmd == MT_MCU_CMD(MT_CID_PATCH_FINISH_REQ)) {
        st = (int)sc->mcu_resp_buf[sizeof(MtMcuRxd) - 4u];
        pay_off = (u32)sizeof(MtMcuRxd) - 4u;
    } else if (is_uni) {
        if (rlen < sizeof(MtMcuRxd) + sizeof(MtMcuUniEvent)) {
            goto out;
        }

        const MtMcuUniEvent *ev = (const MtMcuUniEvent *)(sc->mcu_resp_buf + sizeof(MtMcuRxd));
        if (ev->cid != (u8)(cmd & 0xFFu)) {
            kprintf("mt7922: UNI cmd 0x%02x cid mismatch (got 0x%02x)\n", cmd & 0xFFu, ev->cid);
            goto out;
        }

        st = (int)ev->status;
        if (st != 0) {
            kprintf("mt7922: UNI cmd 0x%02x status=%d\n", cmd & 0xFFu, st);

            if (status_out) {
                *status_out = st;
            }

            goto out;
        }
    }

    if (status_out) {
        *status_out = st;
    }

    if (resp_out && resp_cap > 0 && rlen > pay_off) {
        u32 avail = rlen - pay_off;
        u32 copy = avail < resp_cap ? avail : resp_cap;
        memcpy(resp_out, sc->mcu_resp_buf + pay_off, copy);

        if (resp_len_out) {
            *resp_len_out = copy;
        }
    } else if (resp_len_out) {
        *resp_len_out = 0;
    }

    ok = 1;

out:
    kmutex_unlock(&sc->mcu_mtx);
    return ok;
}

/* ----------------------------------------------------------- Firmware Loader */

static u8 *mt_read_fw_blob(const char *name, u32 *size_out, u64 *pages_out)
{
    if (!fs_mounted()) {
        kprintf("mt7922: filesystem not mounted; cannot load %s\n", name);
        return NULL;
    }

    char path[VFS_PATH];
    ksnprintf(path, sizeof path, "%s\\%s", MT_FW_DIR, name);
    FsStat st;

    if (vfs_stat(path, &st) != FS_OK || (st.attr & FS_ATTR_DIR) || st.size < 64 ||
        st.size > MT_MAX_FW_BYTES) {
        kprintf("mt7922: firmware not found or invalid: %s\n", path);
        return NULL;
    }

    u64 np = (st.size + PAGE_SIZE - 1ull) / PAGE_SIZE;

    u8 *buf = (u8 *)pages_alloc(np, 0);
    if (!buf) {
        return NULL;
    }

    if (vfs_read_file(path, buf, (usize)st.size) != (i64)st.size) {
        pages_free(buf, np);
        kprintf("mt7922: failed reading %s\n", path);
        return NULL;
    }

    *size_out = (u32)st.size;
    *pages_out = np;
    return buf;
}

static int mt_mcu_init_download(MtSoftc *sc, u32 addr, u32 len, u32 mode)
{
    struct {
        u32 addr;
        u32 len;
        u32 mode;
    } req = {addr, len, mode};
    u32 cmd = (addr == 0x200000u || addr == 0x900000u) ? MT_MCU_CMD(MT_CID_PATCH_START_REQ)
                                                       : MT_MCU_CMD(MT_CID_TARGET_ADDR_LEN_REQ);
    return mt_mcu_send(sc, cmd, &req, sizeof req, 1, NULL, 0, NULL, NULL);
}

static int mt_mcu_send_scatter(MtSoftc *sc, const u8 *data, u32 len)
{
    while (len > 0) {
        u32 chunk = len < MT_FW_SCATTER_MAX ? len : MT_FW_SCATTER_MAX;
        if (!mt_mcu_send(sc, MT_MCU_CMD(MT_CID_FW_SCATTER), data, chunk, 0, NULL, 0, NULL, NULL)) {
            return 0;
        }

        data += chunk;
        len -= chunk;
        mt_tx_cleanup(sc, &sc->tx_fwdl);
    }
    return 1;
}

static int mt_mcu_patch_sem(MtSoftc *sc, int get, int *sem_out)
{
    u32 op = get ? MT_PATCH_SEM_GET : MT_PATCH_SEM_RELEASE;
    return mt_mcu_send(sc, MT_MCU_CMD(MT_CID_PATCH_SEM_CONTROL), &op, sizeof op, 1, NULL, 0, NULL,
                       sem_out);
}

static u32 mt_patch_data_mode(u32 sec_info)
{
    u32 mode = MT_DL_MODE_NEED_RSP;

    if (sec_info == MT_PATCH_SEC_NOT_SUPPORT) {
        return mode;
    }

    u32 enc = (sec_info >> 24) & 0xFFu;
    if (enc == MT_PATCH_SEC_ENC_AES) {
        mode |= MT_DL_MODE_ENCRYPT | MT_PREP(2, 1, sec_info & 0xFFu) | MT_DL_MODE_RESET_SEC_IV;
    } else if (enc == MT_PATCH_SEC_ENC_SCRAMBLE) {
        mode |= MT_DL_MODE_ENCRYPT | MT_DL_CONFIG_ENCRY_MODE_SEL | MT_DL_MODE_RESET_SEC_IV;
    }

    return mode;
}

static int mt_load_patch(MtSoftc *sc)
{
    int sem = 0;
    if (!mt_mcu_patch_sem(sc, 1, &sem)) {
        kprintf("mt7922: PATCH_SEM_CONTROL(GET) failed\n");
        return 0;
    }

    if (sem == MT_PATCH_IS_DL) {
        kprintf("mt7922: ROM patch already loaded\n");
        return 1;
    }

    if (sem != MT_PATCH_NOT_DL_SEM_SUCCESS) {
        kprintf("mt7922: unexpected patch sem=%d\n", sem);
        return 0;
    }

    u32 fw_sz = 0;
    u64 fw_pages = 0;

    u8 *fw = mt_read_fw_blob(sc->patch_name, &fw_sz, &fw_pages);
    if (!fw) {
        (void)mt_mcu_patch_sem(sc, 0, &sem);
        return 0;
    }

    int ok = 0;

    if (fw_sz < sizeof(MtPatchHdr)) {
        goto done;
    }

    const MtPatchHdr *hdr = (const MtPatchHdr *)fw;

    u32 n_region = mt_be32(hdr->desc_n_region);
    if (sizeof(MtPatchHdr) + (u64)n_region * sizeof(MtPatchSec) > fw_sz) {
        kprintf("mt7922: patch header truncated (regions=%u)\n", n_region);
        goto done;
    }

    for (u32 i = 0; i < n_region; i++) {
        const MtPatchSec *sec =
            (const MtPatchSec *)(fw + sizeof(MtPatchHdr) + i * sizeof(MtPatchSec));
        if ((mt_be32(sec->type) & MT_PATCH_SEC_TYPE_MASK) != MT_PATCH_SEC_TYPE_INFO) {
            kprintf("mt7922: unsupported patch section type 0x%x\n", mt_be32(sec->type));
            goto done;
        }

        u32 offs = mt_be32(sec->offs);
        u32 addr = mt_be32(sec->addr);
        u32 len = mt_be32(sec->len);
        u32 info = mt_be32(sec->sec_key_idx);

        if ((u64)offs + len > fw_sz) {
            goto done;
        }

        u32 mode = mt_patch_data_mode(info);
        if (!mt_mcu_init_download(sc, addr, len, mode)) {
            kprintf("mt7922: patch init_download failed (sec %u addr=0x%x)\n", i, addr);
            goto done;
        }

        if (!mt_mcu_send_scatter(sc, fw + offs, len)) {
            kprintf("mt7922: patch scatter failed (sec %u)\n", i);
            goto done;
        }
    }

    u8 fin_req[4] = {0, 0, 0, 0};

    int fin_st = 0;
    if (!mt_mcu_send(sc, MT_MCU_CMD(MT_CID_PATCH_FINISH_REQ), fin_req, sizeof fin_req, 1, NULL, 0,
                     NULL, &fin_st) ||
        fin_st != 0) {
        kprintf("mt7922: PATCH_FINISH_REQ failed (st=%d)\n", fin_st);
        goto done;
    }

    ok = 1;

done: {
    int rel_sem = 0;
    if (!mt_mcu_patch_sem(sc, 0, &rel_sem) || rel_sem != MT_PATCH_REL_SEM_SUCCESS) {
        kprintf("mt7922: patch sem release failed (sem=%d)\n", rel_sem);
        ok = 0;
    }
}
    pages_free(fw, fw_pages);

    if (ok) {
        kprintf("mt7922: ROM patch loaded (%s)\n", sc->patch_name);
    }

    return ok;
}

static u32 mt_ram_dl_mode(u8 feature_set)
{
    u32 mode = MT_DL_MODE_NEED_RSP;

    if (feature_set & MT_FW_FEATURE_SET_ENCRYPT) {
        mode |= MT_DL_MODE_ENCRYPT | MT_DL_MODE_RESET_SEC_IV;
    }

    if (feature_set & MT_FW_FEATURE_ENCRY_MODE) {
        mode |= MT_DL_CONFIG_ENCRY_MODE_SEL;
    }

    mode |= MT_PREP(2, 1, MT_GET(2, 1, feature_set));
    return mode;
}

static int mt_load_clc_from_buf(MtSoftc *sc, const u8 *fw, u32 fw_sz)
{
    if (fw_sz < sizeof(MtFwTrailer)) {
        return 1;
    }

    const MtFwTrailer *hdr = (const MtFwTrailer *)(fw + fw_sz - sizeof(MtFwTrailer));
    if (sizeof(MtFwTrailer) + (u64)hdr->n_region * sizeof(MtFwRegion) > fw_sz) {
        return 1;
    }

    /* Query HW encapsulation type from eFuse offset 0x55b */
    MtEepromInfo eereq, eersp;
    memset(&eereq, 0, sizeof eereq);
    memset(&eersp, 0, sizeof eersp);
    eereq.addr = MT_EE_HW_TYPE & ~(MT_EEPROM_BLOCK_SIZE - 1u);
    u32 got = 0;
    u8 hw_encap = 0;

    if (mt_mcu_send(sc, MT_MCU_EXT_QUERY(MT_EXT_EFUSE_ACCESS), &eereq, sizeof eereq, 1,
                    (u8 *)&eersp, sizeof eersp, &got, NULL) &&
        got >= sizeof eersp) {
        hw_encap = eersp.data[MT_EE_HW_TYPE % MT_EEPROM_BLOCK_SIZE] & MT_EE_HW_TYPE_ENCAP;
    }

    const u8 *clc_base = NULL;
    u32 clc_len = 0;
    u32 off = 0;
    for (u32 i = 0; i < hdr->n_region; i++) {
        const MtFwRegion *reg =
            (const MtFwRegion *)((const u8 *)hdr - (hdr->n_region - i) * sizeof(MtFwRegion));
        if ((u64)off + reg->len > fw_sz) {
            return 1;
        }

        if ((reg->feature_set & MT_FW_FEATURE_NON_DL) && reg->type == MT_FW_TYPE_CLC) {
            clc_base = fw + off;
            clc_len = reg->len;
            break;
        }

        off += reg->len;
    }

    if (!clc_base || clc_len < sizeof(MtClcHdr)) {
        return 1;
    }

    static u8 clc_msg[3072];
    u64 pos = 0;
    int sent = 0;
    while (pos + sizeof(MtClcHdr) <= (u64)clc_len) {
        const MtClcHdr *clc = (const MtClcHdr *)(clc_base + pos);
        if (clc->len < sizeof(MtClcHdr) || pos + (u64)clc->len > (u64)clc_len) {
            break;
        }

        if (clc->idx == 0 && (clc->type & MT_EE_HW_TYPE_ENCAP) != hw_encap) {
            pos += (u64)clc->len;
            continue;
        }

        u64 rpos = (u64)sizeof(MtClcHdr);
        while (rpos + 16ull < (u64)clc->len) {
            const MtClcRule *rule = (const MtClcRule *)(clc_base + pos + rpos);
            u32 rlen = rule->len;

            u64 step = (u64)sizeof(MtClcRule) + (u64)rlen;
            if (rpos + step > (u64)clc->len) {
                break;
            }

            if (rule->alpha2[0] == '0' && rule->alpha2[1] == '0' &&
                sizeof(MtClcReqHdr) + (u64)rlen <= sizeof clc_msg) {
                MtClcReqHdr *req = (MtClcReqHdr *)clc_msg;
                memset(req, 0, sizeof *req);
                req->ver = 1;
                req->len = (u16)(sizeof(MtClcReqHdr) + rlen);
                req->idx = clc->idx;
                req->env = 1; /* ENVIRON_INDOOR */
                req->mtcl_conf = 0x0Fu;
                req->alpha2[0] = rule->alpha2[0];
                req->alpha2[1] = rule->alpha2[1];
                req->type[0] = rule->type[0];
                req->type[1] = rule->type[1];

                if (sc->chip_cap & MT7922_CHIP_CAP_CLC_EVT_EN) {
                    req->cap |= 1u;
                }

                memcpy(clc_msg + sizeof(MtClcReqHdr), (const u8 *)rule + sizeof(MtClcRule), rlen);

                int wait = (req->cap & 1u) ? 1 : 0;
                if (mt_mcu_send(sc, MT_MCU_CE_CMD(MT_CE_SET_CLC), clc_msg,
                                (u32)sizeof(MtClcReqHdr) + rlen, wait, NULL, 0, NULL, NULL)) {
                    sent++;
                }
            }

            rpos += step;
        }
        pos += (u64)clc->len;
    }

    if (sent) {
        kprintf("mt7922: loaded %d CLC power table(s)\n", sent);
    }

    return 1;
}

static int mt_load_ram_and_boot(MtSoftc *sc)
{
    u32 fw_sz = 0;
    u64 fw_pages = 0;

    u8 *fw = mt_read_fw_blob(sc->ram_name, &fw_sz, &fw_pages);
    if (!fw) {
        return 0;
    }

    int ok = 0;

    if (fw_sz < sizeof(MtFwTrailer)) {
        goto done;
    }

    const MtFwTrailer *hdr = (const MtFwTrailer *)(fw + fw_sz - sizeof(MtFwTrailer));
    if (sizeof(MtFwTrailer) + (u64)hdr->n_region * sizeof(MtFwRegion) > fw_sz) {
        kprintf("mt7922: RAM trailer truncated (regions=%u)\n", hdr->n_region);
        goto done;
    }

    char ver_s[11], date_s[16];
    memcpy(ver_s, hdr->fw_ver, 10);
    ver_s[10] = '\0';
    memcpy(date_s, hdr->build_date, 15);
    date_s[15] = '\0';
    ksnprintf(sc->fw_ver, sizeof sc->fw_ver, "%s-%s", ver_s, date_s);

    u32 offset = 0, override = 0;
    for (u32 i = 0; i < hdr->n_region; i++) {
        const MtFwRegion *reg =
            (const MtFwRegion *)((const u8 *)hdr - (hdr->n_region - i) * sizeof(MtFwRegion));
        if ((u64)offset + reg->len > fw_sz) {
            goto done;
        }

        if (!(reg->feature_set & MT_FW_FEATURE_NON_DL)) {
            if (reg->feature_set & MT_FW_FEATURE_OVERRIDE_ADDR) {
                override = reg->addr;
            }

            u32 mode = mt_ram_dl_mode(reg->feature_set);
            if (!mt_mcu_init_download(sc, reg->addr, reg->len, mode)) {
                kprintf("mt7922: RAM init_download failed (region %u addr=0x%x)\n", i, reg->addr);
                goto done;
            }

            if (!mt_mcu_send_scatter(sc, fw + offset, reg->len)) {
                kprintf("mt7922: RAM scatter failed (region %u)\n", i);
                goto done;
            }
        }

        offset += reg->len;
    }

    struct {
        u32 option;
        u32 addr;
    } start_req;
    start_req.option = override ? MT_FW_START_OVERRIDE : 0u;
    start_req.addr = override;

    if (!mt_mcu_send(sc, MT_MCU_CMD(MT_CID_FW_START_REQ), &start_req, sizeof start_req, 1, NULL, 0,
                     NULL, NULL)) {
        kprintf("mt7922: FW_START_REQ failed\n");
        goto done;
    }

    if (!mt_poll_ms(sc, MT_CONN_ON_MISC, MT_TOP_MISC2_FW_N9_RDY, MT_TOP_MISC2_FW_N9_RDY, 1500)) {
        kprintf("mt7922: firmware N9 ready timeout (MISC=0x%08x)\n", mt_rr(sc, MT_CONN_ON_MISC));
        goto done;
    }

    mt_tx_cleanup(sc, &sc->tx_fwdl);
    kprintf("mt7922: WM firmware ready (%s)\n", sc->fw_ver);

    /* Query NIC capabilities (MAC address, antenna mask, bands) */
    static u8 cap_buf[1024];

    u32 cap_len = 0;
    if (!mt_mcu_send(sc, MT_MCU_CE_CMD(MT_CE_GET_NIC_CAPAB), NULL, 0, 1, cap_buf, sizeof cap_buf,
                     &cap_len, NULL) ||
        cap_len < sizeof(MtNicCapHdr)) {
        kprintf("mt7922: GET_NIC_CAPAB failed\n");
        goto done;
    }

    const MtNicCapHdr *ch = (const MtNicCapHdr *)cap_buf;
    u32 pos = (u32)sizeof(MtNicCapHdr);
    for (u32 i = 0; i < ch->n_element && pos + sizeof(MtNicCapTlv) <= cap_len; i++) {
        const MtNicCapTlv *tlv = (const MtNicCapTlv *)(cap_buf + pos);
        pos += (u32)sizeof(MtNicCapTlv);

        if (tlv->len > cap_len - pos) {
            break;
        }

        const u8 *val = cap_buf + pos;

        if (tlv->type == MT_NIC_CAP_MAC_ADDR && tlv->len >= ETH_ALEN) {
            memcpy(sc->wdev.netdev.mac, val, ETH_ALEN);
        } else if (tlv->type == MT_NIC_CAP_PHY && tlv->len >= sizeof(MtPhyCap)) {
            const MtPhyCap *pc = (const MtPhyCap *)val;
            sc->antenna_mask = (pc->nss > 0 && pc->nss <= 4) ? (u8)((1u << pc->nss) - 1u) : 3u;
            sc->has_2ghz = (pc->hw_path & MT_BIT(0)) ? 1u : 0u;
            sc->has_5ghz = (pc->hw_path & MT_BIT(1)) ? 1u : 0u;
        } else if (tlv->type == MT_NIC_CAP_6G && tlv->len >= 1) {
            sc->has_6ghz = val[0];
        } else if (tlv->type == MT_NIC_CAP_CHIP_CAP && tlv->len >= 8) {
            memcpy(&sc->chip_cap, val, sizeof sc->chip_cap);
        }

        pos += tlv->len;
    }

    if (!sc->antenna_mask) {
        sc->antenna_mask = 3u;
    }

    if (!sc->has_2ghz && !sc->has_5ghz) {
        sc->has_2ghz = 1;
        sc->has_5ghz = 1;
    }

    /* Non-fatal CLC regulatory power table upload from RAM image */
    (void)mt_load_clc_from_buf(sc, fw, fw_sz);

    /* Disable verbose firmware debug logs to host */
    u8 log_req[4] = {0, 0, 0, 0};
    (void)mt_mcu_send(sc, MT_MCU_CE_CMD(MT_CE_FWLOG_2_HOST), log_req, sizeof log_req, 0, NULL, 0,
                      NULL, NULL);

    ok = 1;
done:
    pages_free(fw, fw_pages);
    return ok;
}

/* ----------------------------------------------------------- MAC & Radio Setup */

static int mt_wtbl_update(MtSoftc *sc, u32 idx, u32 mask)
{
    mt_rmw(sc, MT_WTBL_UPDATE, MT_WTBL_UPDATE_WLAN_IDX_MASK, MT_PREP(9, 0, idx) | mask);

    if (mt_poll_us(sc, MT_WTBL_UPDATE, MT_WTBL_UPDATE_BUSY, 0u, 500)) {
        return 1;
    }

    return mt_poll_ms(sc, MT_WTBL_UPDATE, MT_WTBL_UPDATE_BUSY, 0u, 5);
}

static void mt_mac_init_band(MtSoftc *sc, u8 band)
{
    mt_rmw(sc, MT_TMAC_CTCR0(band), MT_TMAC_CTCR0_REFTIME_MASK, 0x3Fu);
    mt_set(sc, MT_TMAC_CTCR0(band), MT_TMAC_CTCR0_INS_DDLMT_VHT_EN | MT_TMAC_CTCR0_INS_DDLMT_EN);

    mt_set(sc, MT_WF_RMAC_MIB_TIME0(band), MT_WF_RMAC_MIB_RXTIME_EN);
    mt_set(sc, MT_WF_RMAC_MIB_AIRTIME0(band), MT_WF_RMAC_MIB_RXTIME_EN);
    mt_set(sc, MT_MIB_SCR1(band), MT_MIB_TXDUR_EN | MT_MIB_RXDUR_EN);

    mt_rmw(sc, MT_DMA_DCR0(band), MT_DMA_DCR0_MAX_RX_LEN_MASK, MT_PREP(15, 3, 1536u));
    mt_clear(sc, MT_DMA_DCR0(band), MT_DMA_DCR0_RXD_G5_EN);

    mt_rmw(sc, MT_WTBLOFF_TOP_RSCR(band),
           MT_WTBLOFF_RSCR_RCPI_MODE_MASK | MT_WTBLOFF_RSCR_RCPI_PARAM_MASK,
           MT_PREP(31, 30, 0u) | MT_PREP(25, 24, 3u));
}

static int mt_mac_init(MtSoftc *sc)
{
    mt_rmw(sc, MT_MDP_DCR1, MT_MDP_DCR1_MAX_RX_LEN_MASK, MT_PREP(15, 3, 1536u));
    /* Keep native 802.11 RX frames (no 802.3 header translation or A-MSDU split) */
    mt_clear(sc, MT_MDP_DCR0, MT_MDP_DCR0_RX_HDR_TRANS_EN | MT_MDP_DCR0_DAMSDU_EN);

    for (u32 i = 0; i < MT7922_WTBL_SIZE; i++) {
        (void)mt_wtbl_update(sc, i, MT_WTBL_UPDATE_ADM_COUNT_CLEAR);
    }
    mt_mac_init_band(sc, 0);
    mt_mac_init_band(sc, 1);

    struct {
        u8 prot_idx;
        u8 band;
        u8 rsv[2];
        u32 len_thresh;
        u32 pkt_thresh;
    } rts = {1u, 0u, {0, 0}, 0x92Bu, 2u};
    return mt_mcu_send(sc, MT_MCU_EXT_CMD(MT_EXT_PROTECT_CTRL), &rts, sizeof rts, 1, NULL, 0, NULL,
                       NULL);
}

static void mt_mac_set_timing(MtSoftc *sc)
{
    u32 cck = MT_TIMEOUT_VAL_PLCP(231u) | MT_TIMEOUT_VAL_CCA(48u);
    u32 ofdm = MT_TIMEOUT_VAL_PLCP(60u) | MT_TIMEOUT_VAL_CCA(28u);
    int is_2g = (sc->cur_band == WIFI_BAND_2GHZ);
    u32 sifs = is_2g ? 10u : 16u;
    u32 slot = sc->slottime ? sc->slottime : 9u;

    mt_set(sc, MT_ARB_SCR(0), MT_ARB_SCR_TX_DISABLE | MT_ARB_SCR_RX_DISABLE);
    udelay(2);

    mt_wr(sc, MT_TMAC_CDTR(0), cck);
    mt_wr(sc, MT_TMAC_ODTR(0), ofdm);
    mt_wr(sc, MT_TMAC_ICR0(0),
          MT_IFS_EIFS(360u) | MT_IFS_RIFS(2u) | MT_IFS_SIFS(sifs) | MT_IFS_SLOT(slot));

    u32 cfend = (slot < 20u || !is_2g) ? MT7922_CFEND_RATE_DEFAULT : MT7922_CFEND_RATE_11B;
    mt_rmw(sc, MT_AGG_ACR0(0), MT_AGG_ACR_CFEND_RATE_MASK, cfend);
    mt_clear(sc, MT_ARB_SCR(0), MT_ARB_SCR_TX_DISABLE | MT_ARB_SCR_RX_DISABLE);
}

static void mt_populate_channels(MtSoftc *sc)
{
    static const u8 k_ch5[] = {36,  40,  44,  48,  52,  56,  60,  64,  100, 104, 108, 112, 116,
                               120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165};
    int n = 0;

    if (sc->has_2ghz) {
        for (u8 ch = 1; ch <= 11 && n < WIFI_MAX_CHANS; ch++) {
            sc->wdev.chans[n].hw_val = ch;
            sc->wdev.chans[n].band = WIFI_BAND_2GHZ;
            sc->wdev.chans[n].freq = wifi_chan_to_freq(ch, WIFI_BAND_2GHZ);
            sc->wdev.chans[n].flags = 0;
            n++;
        }
    }

    if (sc->has_5ghz) {
        for (u32 i = 0; i < (u32)(sizeof(k_ch5) / sizeof(k_ch5[0])) && n < WIFI_MAX_CHANS; i++) {
            u8 ch = k_ch5[i];
            sc->wdev.chans[n].hw_val = ch;
            sc->wdev.chans[n].band = WIFI_BAND_5GHZ;
            sc->wdev.chans[n].freq = wifi_chan_to_freq(ch, WIFI_BAND_5GHZ);
            sc->wdev.chans[n].flags = (ch >= 52 && ch <= 144) ? WIFI_CHAN_PASSIVE : 0;
            n++;
        }
    }

    sc->wdev.nchans = n;
}

static int mt_set_channel_domain(MtSoftc *sc)
{
    u8 buf[sizeof(MtChanDomainHdr) + WIFI_MAX_CHANS * sizeof(MtChanDomainEntry)];
    memset(buf, 0, sizeof buf);
    MtChanDomainHdr *h = (MtChanDomainHdr *)buf;
    h->alpha2[0] = '0';
    h->alpha2[1] = '0';
    h->bw_2g = 0; /* 20/40 */
    h->bw_5g = 3; /* 20/40/80/160 */
    h->bw_6g = 3;

    MtChanDomainEntry *e = (MtChanDomainEntry *)(buf + sizeof(MtChanDomainHdr));
    u32 cnt = 0;
    for (int i = 0; i < sc->wdev.nchans; i++) {
        if (sc->wdev.chans[i].band != WIFI_BAND_2GHZ) {
            continue;
        }

        e[cnt].hw_value = sc->wdev.chans[i].hw_val;
        e[cnt].flags = 0;
        cnt++;
        h->n_2ch++;
    }
    for (int i = 0; i < sc->wdev.nchans; i++) {
        if (sc->wdev.chans[i].band != WIFI_BAND_5GHZ) {
            continue;
        }

        e[cnt].hw_value = sc->wdev.chans[i].hw_val;
        e[cnt].flags = (sc->wdev.chans[i].flags & WIFI_CHAN_PASSIVE)
                           ? (MT_CHAN_FLAG_NO_IR | MT_CHAN_FLAG_RADAR)
                           : 0u;
        cnt++;
        h->n_5ch++;
    }
    u32 tot = (u32)sizeof(MtChanDomainHdr) + cnt * (u32)sizeof(MtChanDomainEntry);
    return mt_mcu_send(sc, MT_MCU_CE_CMD(MT_CE_SET_CHAN_DOMAIN), buf, tot, 0, NULL, 0, NULL, NULL);
}

static int mt_set_chan_info(MtSoftc *sc, u32 cmd, u8 ch, u8 band)
{
    MtChanInfoReq req;
    memset(&req, 0, sizeof req);

    u8 nss = mt_popcount8(sc->antenna_mask);
    if (!nss) {
        nss = 1;
    }

    req.control_ch = ch;
    req.center_ch = ch;
    req.bw = MT_CMD_CBW_20MHZ;
    req.tx_streams_num = nss;
    req.rx_streams = (cmd == MT_MCU_EXT_CMD(MT_EXT_CHANNEL_SWITCH)) ? nss : sc->antenna_mask;
    req.switch_reason = MT_CH_SWITCH_NORMAL;
    req.band_idx = 0;
    req.channel_band = (band == WIFI_BAND_5GHZ) ? 1u : 0u;
    return mt_mcu_send(sc, cmd, &req, sizeof req, 1, NULL, 0, NULL, NULL);
}

static int mt_set_rx_filter(MtSoftc *sc, u32 fif, u8 bit_op, u32 bit_map)
{
    MtRxFilterReq req;
    memset(&req, 0, sizeof req);
    req.mode = fif ? 1u : 2u;
    req.fif = fif;
    req.bit_map = bit_map;
    req.bit_op = bit_op;
    return mt_mcu_send(sc, MT_MCU_CE_CMD(MT_CE_SET_RX_FILTER), &req, sizeof req, 0, NULL, 0, NULL,
                       NULL);
}

static int mt_set_deep_sleep(MtSoftc *sc, int enable)
{
    MtChipConfigReq req;
    memset(&req, 0, sizeof req);
    ksnprintf(req.data, sizeof req.data, "KeepFullPwr %d", enable ? 0 : 1);
    return mt_mcu_send(sc, MT_MCU_CE_CMD(MT_CE_CHIP_CONFIG), &req, sizeof req, 0, NULL, 0, NULL,
                       NULL);
}

static int mt_uni_add_dev(MtSoftc *sc, int enable)
{
    MtDevInfoReq dev_req;
    memset(&dev_req, 0, sizeof dev_req);
    dev_req.omac_idx = 0;
    dev_req.band_idx = 0;
    dev_req.tag = MT_DEV_INFO_ACTIVE;
    dev_req.len = 12;
    dev_req.active = (u8)(enable ? 1 : 0);
    dev_req.link_idx = 0;
    memcpy(dev_req.omac_addr, sc->wdev.netdev.mac, ETH_ALEN);

    struct {
        u8 bss_idx;
        u8 pad[3];
        MtBssBasicTlv basic;
    } bss_req;
    memset(&bss_req, 0, sizeof bss_req);
    bss_req.bss_idx = 0;
    bss_req.basic.tag = MT_UNI_BSS_INFO_BASIC;
    bss_req.basic.len = (u16)sizeof(MtBssBasicTlv);
    bss_req.basic.active = (u8)(enable ? 1 : 0);
    bss_req.basic.omac_idx = 0;
    bss_req.basic.hw_bss_idx = 0;
    bss_req.basic.band_idx = 0;
    bss_req.basic.conn_type = MT_CONN_INFRA_STA;
    bss_req.basic.conn_state = 1; /* disconnected */
    bss_req.basic.wmm_idx = 0;
    bss_req.basic.bmc_tx_wlan_idx = (u16)MT7922_WTBL_RESERVED;
    bss_req.basic.sta_idx = (u16)MT7922_WTBL_RESERVED;
    bss_req.basic.link_idx = 0;

    if (enable) {
        if (!mt_mcu_send(sc, MT_MCU_UNI_CMD(MT_UNI_DEV_INFO_UPDATE), &dev_req, sizeof dev_req, 1,
                         NULL, 0, NULL, NULL)) {
            return 0;
        }

        if (!mt_mcu_send(sc, MT_MCU_UNI_CMD(MT_UNI_BSS_INFO_UPDATE), &bss_req, sizeof bss_req, 1,
                         NULL, 0, NULL, NULL)) {
            return 0;
        }

        sc->dev_active = 1;
    } else {
        (void)mt_mcu_send(sc, MT_MCU_UNI_CMD(MT_UNI_BSS_INFO_UPDATE), &bss_req, sizeof bss_req, 1,
                          NULL, 0, NULL, NULL);
        (void)mt_mcu_send(sc, MT_MCU_UNI_CMD(MT_UNI_DEV_INFO_UPDATE), &dev_req, sizeof dev_req, 1,
                          NULL, 0, NULL, NULL);
        sc->dev_active = 0;
    }

    return 1;
}

static int mt_uni_add_bss(MtSoftc *sc, const WifiScanEntry *bss, int enable)
{
    u8 band = bss ? bss->band : sc->cur_band;
    u8 ch = bss ? bss->channel : sc->cur_chan;
    int is_5g = (band == WIFI_BAND_5GHZ);

    struct {
        u8 bss_idx;
        u8 pad[3];
        MtBssBasicTlv basic;
        MtBssQosTlv qos;
    } req;
    memset(&req, 0, sizeof req);
    req.bss_idx = 0;
    req.basic.tag = MT_UNI_BSS_INFO_BASIC;
    req.basic.len = (u16)sizeof(MtBssBasicTlv);
    req.basic.active = 1;
    req.basic.omac_idx = 0;
    req.basic.hw_bss_idx = 0;
    req.basic.band_idx = 0;
    req.basic.conn_type = MT_CONN_INFRA_STA;
    req.basic.conn_state = (u8)(enable ? 0 : 1);
    req.basic.wmm_idx = 0;

    if (bss) {
        memcpy(req.basic.bssid, bss->bssid, ETH_ALEN);
    } else {
        memcpy(req.basic.bssid, sc->cur_bssid, ETH_ALEN);
    }

    req.basic.bmc_tx_wlan_idx = (u16)MT7922_WTBL_RESERVED;
    req.basic.sta_idx = (u16)MT7922_WTBL_RESERVED;
    req.basic.bcn_interval = (bss && bss->beacon_int) ? bss->beacon_int : 100u;
    req.basic.dtim_period = (bss && bss->dtim_period) ? bss->dtim_period : 1u;
    req.basic.phymode = is_5g ? (u8)(MT_PHY_MODE_A | MT_PHY_MODE_AN)
                              : (u8)(MT_PHY_MODE_B | MT_PHY_MODE_G | MT_PHY_MODE_GN);
    req.basic.nonht_basic_phy =
        is_5g ? (u16)(MT_PHY_TYPE_BIT_OFDM | MT_PHY_TYPE_BIT_HT)
              : (u16)(MT_PHY_TYPE_BIT_HR_DSSS | MT_PHY_TYPE_BIT_ERP | MT_PHY_TYPE_BIT_HT);
    req.basic.link_idx = 0;

    req.qos.tag = MT_UNI_BSS_INFO_QBSS;
    req.qos.len = (u16)sizeof(MtBssQosTlv);
    req.qos.qos = 1;

    if (!mt_mcu_send(sc, MT_MCU_UNI_CMD(MT_UNI_BSS_INFO_UPDATE), &req, sizeof req, 1, NULL, 0, NULL,
                     NULL)) {
        return 0;
    }

    struct {
        u8 bss_idx;
        u8 pad[3];
        MtBssRlmTlv rlm;
    } rlm_req;
    memset(&rlm_req, 0, sizeof rlm_req);

    u8 nss = mt_popcount8(sc->antenna_mask);
    if (!nss) {
        nss = 1;
    }

    rlm_req.bss_idx = 0;
    rlm_req.rlm.tag = MT_UNI_BSS_INFO_RLM;
    rlm_req.rlm.len = (u16)sizeof(MtBssRlmTlv);
    rlm_req.rlm.control_channel = ch ? ch : 1u;
    rlm_req.rlm.center_chan = ch ? ch : 1u;
    rlm_req.rlm.bw = MT_CMD_CBW_20MHZ;
    rlm_req.rlm.tx_streams = nss;
    rlm_req.rlm.rx_streams = sc->antenna_mask ? sc->antenna_mask : 3u;
    rlm_req.rlm.short_st = 1;
    rlm_req.rlm.band = is_5g ? 1u : 0u;

    if (!mt_mcu_send(sc, MT_MCU_UNI_CMD(MT_UNI_BSS_INFO_UPDATE), &rlm_req, sizeof rlm_req, 1, NULL,
                     0, NULL, NULL)) {
        return 0;
    }

    sc->bss_active = enable ? 1 : 0;
    return 1;
}

static int mt_uni_set_bss_ps(MtSoftc *sc, u8 ps_state)
{
    struct {
        u8 bss_idx;
        u8 pad[3];
        MtBssPsTlv ps;
    } req;
    memset(&req, 0, sizeof req);
    req.bss_idx = 0;
    req.ps.tag = MT_UNI_BSS_INFO_PS;
    req.ps.len = (u16)sizeof(MtBssPsTlv);
    req.ps.ps_state = ps_state;
    (void)mt_mcu_send(sc, MT_MCU_UNI_CMD(MT_UNI_BSS_INFO_UPDATE), &req, sizeof req, 1, NULL, 0,
                      NULL, NULL);

    struct {
        u8 bss_idx;
        u8 ps_state;
    } prof = {0u, ps_state};
    return mt_mcu_send(sc, MT_MCU_CE_CMD(MT_CE_SET_PS_PROFILE), &prof, sizeof prof, 0, NULL, 0,
                       NULL, NULL);
}

static int mt_set_edca(MtSoftc *sc)
{
    /* Standard 802.11 WMM defaults (ACI order: BE=0, BK=1, VI=2, VO=3) */
    MtEdcaReq req;
    memset(&req, 0, sizeof req);
    req.bss_idx = 0;
    req.qos = 1;
    req.wmm_idx = 0;

    /* BE */
    req.edca[0].cw_min = 4;
    req.edca[0].cw_max = 10;
    req.edca[0].aifs = 3;
    req.edca[0].txop = 0;
    /* BK */
    req.edca[1].cw_min = 4;
    req.edca[1].cw_max = 10;
    req.edca[1].aifs = 7;
    req.edca[1].txop = 0;
    /* VI */
    req.edca[2].cw_min = 3;
    req.edca[2].cw_max = 4;
    req.edca[2].aifs = 2;
    req.edca[2].txop = 94;
    /* VO */
    req.edca[3].cw_min = 2;
    req.edca[3].cw_max = 3;
    req.edca[3].aifs = 2;
    req.edca[3].txop = 47;

    return mt_mcu_send(sc, MT_MCU_CE_CMD(MT_CE_SET_EDCA_PARMS), &req, sizeof req, 0, NULL, 0, NULL,
                       NULL);
}

/* Helper to append TLVs into a STA_REC_UPDATE buffer cleanly */
typedef struct MtStaBuilder {
    u8 buf[512];
    u32 len;
    MtStaReqHdr *hdr;
} MtStaBuilder;

static void mt_sb_init(MtStaBuilder *b, u16 wcid, u8 muar_idx)
{
    memset(b, 0, sizeof *b);
    b->hdr = (MtStaReqHdr *)b->buf;
    b->hdr->bss_idx = 0;
    b->hdr->wlan_idx_lo = (u8)(wcid & 0xFFu);
    b->hdr->wlan_idx_hi = (u8)((wcid >> 8) & 0x07u);
    b->hdr->is_tlv_append = 1;
    b->hdr->muar_idx = muar_idx;
    b->len = (u32)sizeof(MtStaReqHdr);
}

static void *mt_sb_add(MtStaBuilder *b, u16 tag, u16 tlv_len, MtTlvHdr *outer_wtbl,
                       MtWtblReqHdr *whdr)
{
    if (b->len + tlv_len > sizeof b->buf) {
        return NULL;
    }

    MtTlvHdr *t = (MtTlvHdr *)(b->buf + b->len);
    memset(t, 0, tlv_len);
    t->tag = tag;
    t->len = tlv_len;
    b->len += tlv_len;

    if (whdr) {
        whdr->tlv_num++;

        if (outer_wtbl) {
            outer_wtbl->len = (u16)(outer_wtbl->len + tlv_len);
        }
    } else {
        b->hdr->tlv_num++;
    }

    return t;
}

static int mt_sta_update_bmc(MtSoftc *sc, const WifiScanEntry *bss, u16 aid, int enable)
{
    MtStaBuilder sb;
    mt_sb_init(&sb, (u16)MT7922_WTBL_RESERVED, 0x0Eu);

    MtTlvHdr *wt = (MtTlvHdr *)mt_sb_add(&sb, MT_STA_REC_WTBL, (u16)sizeof(MtTlvHdr), NULL, NULL);
    if (!wt || sb.len + sizeof(MtWtblReqHdr) > sizeof sb.buf) {
        return 0;
    }

    MtWtblReqHdr *wh = (MtWtblReqHdr *)(sb.buf + sb.len);
    memset(wh, 0, sizeof *wh);
    wh->wlan_idx_lo = (u8)MT7922_WTBL_RESERVED;
    wh->operation = MT_WTBL_RESET_AND_SET;
    sb.len += (u32)sizeof(MtWtblReqHdr);
    wt->len = (u16)(wt->len + sizeof(MtWtblReqHdr));

    if (enable) {
        MtWtblGeneric *gen =
            (MtWtblGeneric *)mt_sb_add(&sb, MT_WTBL_GENERIC, (u16)sizeof(MtWtblGeneric), wt, wh);
        if (!gen) {
            return 0;
        }

        if (bss) {
            memcpy(gen->peer_addr, bss->bssid, ETH_ALEN);
        } else {
            memcpy(gen->peer_addr, sc->cur_bssid, ETH_ALEN);
        }

        gen->muar_idx = 0x0Eu;
        gen->partial_aid = aid;

        MtWtblRx *rx = (MtWtblRx *)mt_sb_add(&sb, MT_WTBL_RX, (u16)sizeof(MtWtblRx), wt, wh);
        if (!rx) {
            return 0;
        }

        rx->rca1 = 1;
        rx->rca2 = 1;
        rx->rv = 1;

        MtWtblHdrTrans *htr = (MtWtblHdrTrans *)mt_sb_add(&sb, MT_WTBL_HDR_TRANS,
                                                          (u16)sizeof(MtWtblHdrTrans), wt, wh);
        if (!htr) {
            return 0;
        }

        htr->to_ds = 1;
        htr->from_ds = 0;
        htr->no_rx_trans = 1;
    }

    return mt_mcu_send(sc, MT_MCU_UNI_CMD(MT_UNI_STA_REC_UPDATE), sb.buf, sb.len, 1, NULL, 0, NULL,
                       NULL);
}

static int mt_sta_update_ap(MtSoftc *sc, const WifiScanEntry *bss, u16 aid, u8 sta_state,
                            int enable, int newly)
{
    MtStaBuilder sb;
    mt_sb_init(&sb, (u16)MT7922_WTBL_STA_WCID, 0u);

    MtStaRecBasic *basic =
        (MtStaRecBasic *)mt_sb_add(&sb, MT_STA_REC_BASIC, (u16)sizeof(MtStaRecBasic), NULL, NULL);
    if (!basic) {
        return 0;
    }

    basic->conn_type = MT_CONN_INFRA_AP;
    basic->conn_state = enable ? MT_CONN_STATE_PORT_SECURE : MT_CONN_STATE_DISCONNECT;
    basic->qos = 1;
    basic->aid = aid;

    if (bss) {
        memcpy(basic->peer_addr, bss->bssid, ETH_ALEN);
    } else {
        memcpy(basic->peer_addr, sc->cur_bssid, ETH_ALEN);
    }

    basic->extra_info = MT_EXTRA_INFO_VER | ((newly && enable) ? MT_EXTRA_INFO_NEW : 0u);

    if (enable) {
        int is_5g = ((bss ? bss->band : sc->cur_band) == WIFI_BAND_5GHZ);

        MtStaRecPhy *phy =
            (MtStaRecPhy *)mt_sb_add(&sb, MT_STA_REC_PHY, (u16)sizeof(MtStaRecPhy), NULL, NULL);
        if (!phy) {
            return 0;
        }

        phy->phy_type =
            is_5g ? (u8)MT_PHY_TYPE_BIT_OFDM : (u8)(MT_PHY_TYPE_BIT_HR_DSSS | MT_PHY_TYPE_BIT_ERP);
        phy->basic_rate = is_5g ? 0x0001u : 0x000Fu;
        int rssi = (bss && bss->rssi < 0) ? (int)bss->rssi : -60;

        int rcpi = 2 * rssi + 220;
        if (rcpi < 0) {
            rcpi = 0;
        }

        if (rcpi > 220) {
            rcpi = 220;
        }

        phy->rcpi = (u8)rcpi;

        MtStaRecRaInfo *ra = (MtStaRecRaInfo *)mt_sb_add(&sb, MT_STA_REC_RA,
                                                         (u16)sizeof(MtStaRecRaInfo), NULL, NULL);
        if (!ra) {
            return 0;
        }

        ra->legacy = is_5g ? (u16)RA_LEGACY_OFDM(0xFFu)
                           : (u16)(RA_LEGACY_OFDM(0xFFu) | RA_LEGACY_CCK(0x0Fu));

        MtStaRecState *st = (MtStaRecState *)mt_sb_add(&sb, MT_STA_REC_STATE,
                                                       (u16)sizeof(MtStaRecState), NULL, NULL);
        if (!st) {
            return 0;
        }

        st->state = sta_state;
    }

    MtTlvHdr *wt = (MtTlvHdr *)mt_sb_add(&sb, MT_STA_REC_WTBL, (u16)sizeof(MtTlvHdr), NULL, NULL);
    if (!wt || sb.len + sizeof(MtWtblReqHdr) > sizeof sb.buf) {
        return 0;
    }

    MtWtblReqHdr *wh = (MtWtblReqHdr *)(sb.buf + sb.len);
    memset(wh, 0, sizeof *wh);
    wh->wlan_idx_lo = (u8)MT7922_WTBL_STA_WCID;
    wh->operation = MT_WTBL_RESET_AND_SET;
    sb.len += (u32)sizeof(MtWtblReqHdr);
    wt->len = (u16)(wt->len + sizeof(MtWtblReqHdr));

    if (enable) {
        MtWtblGeneric *gen =
            (MtWtblGeneric *)mt_sb_add(&sb, MT_WTBL_GENERIC, (u16)sizeof(MtWtblGeneric), wt, wh);
        if (!gen) {
            return 0;
        }

        if (bss) {
            memcpy(gen->peer_addr, bss->bssid, ETH_ALEN);
        } else {
            memcpy(gen->peer_addr, sc->cur_bssid, ETH_ALEN);
        }

        gen->muar_idx = 0;
        gen->qos = 1;
        gen->partial_aid = aid;

        MtWtblRx *rx = (MtWtblRx *)mt_sb_add(&sb, MT_WTBL_RX, (u16)sizeof(MtWtblRx), wt, wh);
        if (!rx) {
            return 0;
        }

        rx->rca1 = 1;
        rx->rca2 = 1;
        rx->rv = 1;

        MtWtblHdrTrans *htr = (MtWtblHdrTrans *)mt_sb_add(&sb, MT_WTBL_HDR_TRANS,
                                                          (u16)sizeof(MtWtblHdrTrans), wt, wh);
        if (!htr) {
            return 0;
        }

        htr->to_ds = 1;
        htr->from_ds = 0;
        htr->no_rx_trans = 1;

        MtWtblSmps *smps =
            (MtWtblSmps *)mt_sb_add(&sb, MT_WTBL_SMPS, (u16)sizeof(MtWtblSmps), wt, wh);
        if (!smps) {
            return 0;
        }

        smps->smps = 0;
    }

    return mt_mcu_send(sc, MT_MCU_UNI_CMD(MT_UNI_STA_REC_UPDATE), sb.buf, sb.len, 1, NULL, 0, NULL,
                       NULL);
}
