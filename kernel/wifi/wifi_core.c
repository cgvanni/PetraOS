/* wifi_core.c -- Vendor-neutral 802.11 STA, WPA2-PSK supplicant, NetDev bridge,
 * saved profile persistence, kernel worker thread, Settings ABI, shell CLI,
 * and mock-AP security & interoperability self-test suite.
 *
 * All vendor-specific hardware details stay behind WifiOps (wifi.h).
 * wifi_rx_80211() is strictly non-blocking (safe from IRQ context): any
 * blocking WifiOps calls (hw_assoc_done, hw_set_key, hw_disconnect) are
 * deferred to the "wifi" kernel worker thread (or drained inline by the
 * connect loop when running offline in wifitest).
 */
#include "wifi.h"
#include "wifi_crypto.h"
#include "file32.h"
#include "petra_dev_abi.h"

/* EAPOL / 802.1X */
#define ETH_TYPE_EAPOL   0x888Eu
#define EAPOL_TYPE_KEY   3u
#define EAPOL_DESC_RSN   2u
#define KEYINFO_VER_MASK 0x0007u
#define KEYINFO_PAIRWISE 0x0008u
#define KEYINFO_INSTALL  0x0040u
#define KEYINFO_ACK      0x0080u
#define KEYINFO_MIC      0x0100u
#define KEYINFO_SECURE   0x0200u
#define KEYINFO_ENCDATA  0x1000u

#define WIFI_CFG_PATH "C:\\PetraOS\\config\\wifi.cfg"

/* Built-in hardware driver probe table (add future drivers here only). */
extern int iwl_ax201_init(void);
extern int mt7922_init(void);
typedef int (*WifiDriverProbeFn)(void);
static const WifiDriverProbeFn k_wifi_drivers[] = {
    iwl_ax201_init,
    mt7922_init,
};

/* Global Wi-Fi device table & worker state */
static WifiDev *s_devs[WIFI_MAX_DEVS];
static int s_ndevs;
static int s_worker_started;
static int s_worker_chan;
static int s_need_autoconnect;

/* Shared scratch buffers (safe under BKL; avoids > 4 KB stack frames). */
static u8 s_tx_scratch[WIFI_MAX_FRAME + 64];
static u8 s_rx_scratch[WIFI_MAX_AMSDU + 64];
static u8 s_eapol_scratch[640];
static u8 s_unwrap_scratch[512];

extern u32 net_rand(void); /* kernel/net/net.c */

/* ----------------------------------------------------------- helpers */

static __inline u16 le16_rd(const u8 *p) { return (u16)p[0] | ((u16)p[1] << 8); }
static __inline u32 le32_rd(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static __inline u64 le64_rd(const u8 *p) { return (u64)le32_rd(p) | ((u64)le32_rd(p + 4) << 32); }
static __inline void le16_wr(u8 *p, u16 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}
static __inline u16 be16_rd(const u8 *p) { return ((u16)p[0] << 8) | (u16)p[1]; }
static __inline void be16_wr(u8 *p, u16 v)
{
    p[0] = (u8)(v >> 8);
    p[1] = (u8)v;
}
static __inline u64 be64_rd(const u8 *p)
{
    u64 v = 0;
    for (int i = 0; i < 8; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}
static __inline void be64_wr(u8 *p, u64 v)
{
    for (int i = 7; i >= 0; i--) {
        p[i] = (u8)v;
        v >>= 8;
    }
}

static void wifi_rand_bytes(u8 *out, usize n)
{
    for (usize i = 0; i < n;) {
        u32 r = net_rand();
        for (int b = 0; b < 4 && i < n; b++, i++) {
            out[i] = (u8)(r >> (b * 8));
        }
    }
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }

    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }

    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }

    return -1;
}

static int parse_hex(const char *s, u8 *out, usize nbytes)
{
    for (usize i = 0; i < nbytes; i++) {
        int hi = hex_val(s[i * 2]);

        int lo = hex_val(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return 0;
        }

        out[i] = (u8)((hi << 4) | lo);
    }
    return 1;
}

static void fmt_mac(char out[18], const u8 m[6])
{
    ksnprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static const char *state_name(int st)
{
    switch (st) {
    case WIFI_STATE_DOWN: return "down";
    case WIFI_STATE_IDLE: return "idle";
    case WIFI_STATE_SCANNING: return "scanning";
    case WIFI_STATE_AUTH: return "authenticating";
    case WIFI_STATE_ASSOC: return "associating";
    case WIFI_STATE_4WAY: return "wpa2-handshake";
    case WIFI_STATE_CONNECTED: return "connected";
    default: return "unknown";
    }
}

static const char *sec_name(u8 sec)
{
    switch (sec) {
    case WIFI_SEC_OPEN: return "OPEN";
    case WIFI_SEC_WEP: return "WEP";
    case WIFI_SEC_WPA: return "WPA";
    case WIFI_SEC_WPA2_PSK: return "WPA2-PSK";
    case WIFI_SEC_WPA3_SAE: return "WPA3-SAE";
    case WIFI_SEC_UNSUPP: return "UNSUPP";
    default: return "?";
    }
}

u16 wifi_chan_to_freq(u8 chan, u8 band)
{
    if (band == WIFI_BAND_2GHZ) {
        if (chan >= 1 && chan <= 13) {
            return (u16)(2407u + (u16)chan * 5u);
        }

        if (chan == 14) {
            return 2484u;
        }

        return 0;
    }

    if (chan >= 36 && chan <= 177) {
        return (u16)(5000u + (u16)chan * 5u);
    }

    return 0;
}

u8 wifi_freq_to_chan(u16 freq)
{
    if (freq == 2484u) {
        return 14;
    }

    if (freq >= 2412u && freq <= 2472u) {
        return (u8)((freq - 2407u) / 5u);
    }

    if (freq >= 5180u && freq <= 5885u) {
        return (u8)((freq - 5000u) / 5u);
    }

    return 0;
}

static u16 next_seq_ctrl(WifiDev *w)
{
    u16 sc = (u16)((w->tx_seq & IEEE80211_SN_MASK) << 4);
    w->tx_seq = (u16)((w->tx_seq + 1u) & IEEE80211_SN_MASK);
    return sc;
}

static void wifi_clear_temp_keys(WifiDev *w)
{
    wifi_zero(w->tptk_anonce, sizeof w->tptk_anonce);
    wifi_zero(w->tptk_snonce, sizeof w->tptk_snonce);
    wifi_zero(w->tptk_kck, sizeof w->tptk_kck);
    wifi_zero(w->tptk_kek, sizeof w->tptk_kek);
    wifi_zero(w->tptk_tk, sizeof w->tptk_tk);
    w->tptk_valid = 0;
}

static void wifi_clear_keys(WifiDev *w, int clear_pmk)
{
    wifi_clear_temp_keys(w);
    wifi_zero(w->kck, sizeof w->kck);
    wifi_zero(w->kek, sizeof w->kek);
    wifi_zero(w->ptk_tk, sizeof w->ptk_tk);
    wifi_zero(w->gtk, sizeof w->gtk);
    wifi_zero(&w->pend_ptk_key, sizeof w->pend_ptk_key);
    wifi_zero(&w->pend_gtk_key, sizeof w->pend_gtk_key);

    if (clear_pmk) {
        wifi_zero(w->pmk, sizeof w->pmk);
        w->has_pmk = 0;
    }

    memset(w->ptk_rx_pn, 0, sizeof w->ptk_rx_pn);
    memset(w->ptk_rx_seen, 0, sizeof w->ptk_rx_seen);
    memset(w->gtk_rx_pn, 0, sizeof w->gtk_rx_pn);
    memset(w->gtk_rx_seen, 0, sizeof w->gtk_rx_seen);
    memset(w->gtk_valid, 0, sizeof w->gtk_valid);
    memset(w->gtk_hw, 0, sizeof w->gtk_hw);
    w->ptk_tx_pn = 0;
    w->ptk_valid = 0;
    w->ptk_hw = 0;
    w->gtk_id = 0;
    w->last_replay = 0;
    w->replay_valid = 0;
    w->pend_assoc = 0;
    w->pend_ptk = 0;
    w->pend_gtk = 0;
    w->pend_connect_done = 0;
}

static void wifi_flush_rx_ring(WifiDev *w)
{
    w->rx_head = 0;
    w->rx_tail = 0;
}

/* ----------------------------------------------------------- NetDev bridge */

static int wifi_tx_data_frame(WifiDev *w, const u8 *eth, u32 eth_len, int is_eapol)
{
    if (!w || !w->ops || !w->ops->hw_tx_80211) {
        return 0;
    }

    if (eth_len < ETH_HDR || eth_len > ETH_FRAME_MAX) {
        return 0;
    }

    u32 pay_len = eth_len - ETH_HDR;
    if (pay_len > ETH_MTU) {
        return 0;
    }

    if (!w->has_bss) {
        return 0;
    }

    if (!is_eapol && w->state != WIFI_STATE_CONNECTED) {
        return 0;
    }

    /* Encrypt all data frames and post-handshake EAPOL frames (G2 / rekey M2,M4)
     * whenever PTK is already installed. Initial M2 and M4 run before ptk_valid=1. */
    int encrypt = (w->want_sec == WIFI_SEC_WPA2_PSK && w->ptk_valid);

    if (!is_eapol && w->want_sec == WIFI_SEC_WPA2_PSK && !w->ptk_valid) {
        return 0;
    }

    /* Build 24-byte 802.11 Data header (ToDS=1, FromDS=0):
     *   A1 = BSSID, A2 = SA (our MAC), A3 = DA */
    u8 hdr[24];
    memset(hdr, 0, sizeof hdr);
    hdr[0] = FC0_TYPE_DATA | FC0_SUB_DATA;
    hdr[1] = (u8)(FC1_TODS | (encrypt ? FC1_PROTECTED : 0u));
    memcpy(hdr + 4, w->bss.bssid, 6);
    memcpy(hdr + 10, w->netdev.mac, 6);
    memcpy(hdr + 16, eth + 0, 6);
    le16_wr(hdr + WIFI_HDR_SEQ_OFF, next_seq_ctrl(w));

    /* Build RFC 1042 LLC/SNAP + payload */
    static u8 llc_buf[8 + ETH_MTU];
    llc_buf[0] = LLC_SAP_SNAP;
    llc_buf[1] = LLC_SAP_SNAP;
    llc_buf[2] = 0x03;
    llc_buf[3] = 0x00;
    llc_buf[4] = 0x00;
    llc_buf[5] = 0x00;
    llc_buf[6] = eth[12];
    llc_buf[7] = eth[13];

    if (pay_len) {
        memcpy(llc_buf + 8, eth + ETH_HDR, pay_len);
    }

    u32 llc_len = 8u + pay_len;

    u32 out_len = 0;
    int encrypt_hw = 0;
    memcpy(s_tx_scratch, hdr, 24);

    if (encrypt && !w->ptk_hw) {
        w->ptk_tx_pn++;

        u32 clen = wifi_ccmp_encrypt(w->ptk_tk, w->ptk_tx_pn, 0, hdr, 24, llc_buf, llc_len,
                                     s_tx_scratch + 24, (u32)(sizeof(s_tx_scratch) - 24));
        if (!clen) {
            return 0;
        }

        out_len = 24u + clen;
    } else {
        if (24u + llc_len > sizeof(s_tx_scratch)) {
            return 0;
        }

        memcpy(s_tx_scratch + 24, llc_buf, llc_len);
        out_len = 24u + llc_len;

        if (encrypt && w->ptk_hw) {
            w->ptk_tx_pn++;
            encrypt_hw = 1;
        }
    }

    int ok = w->ops->hw_tx_80211(w->hw_ctx, s_tx_scratch, out_len, is_eapol, encrypt_hw);
    if (ok) {
        if (is_eapol) {
            w->eapol_tx++;
        } else {
            w->data_tx++;
            w->netdev.st.tx_frames++;
            w->netdev.st.tx_bytes += eth_len;
        }
    } else if (!is_eapol) {
        w->netdev.st.tx_dropped++;
    }

    return ok;
}

static int wifi_netdev_send(void *ctx, const void *frame, u32 len)
{
    WifiDev *w = (WifiDev *)ctx;
    if (!w || w->netdev.failed || !w->netdev.link) {
        return 0;
    }

    return wifi_tx_data_frame(w, (const u8 *)frame, len, 0);
}

static u32 wifi_netdev_recv(void *ctx, u8 *buf, u32 cap)
{
    WifiDev *w = (WifiDev *)ctx;
    if (!w || w->rx_head == w->rx_tail) {
        return 0;
    }

    WifiRxBuf *rb = &w->rx_ring[w->rx_tail % WIFI_RX_RING_CAP];
    u32 len = rb->len;
    w->rx_tail++;

    if (len > cap) {
        w->netdev.st.rx_dropped++;
        return 0;
    }

    memcpy(buf, rb->data, len);
    w->netdev.st.rx_frames++;
    w->netdev.st.rx_bytes += len;
    return len;
}

static void wifi_deliver_eth(WifiDev *w, const u8 *da, const u8 *sa, u16 ethertype,
                             const u8 *payload, u32 plen)
{
    if (ETH_HDR + plen > ETH_FRAME_MAX) {
        w->netdev.st.rx_dropped++;
        return;
    }

    if (w->rx_head - w->rx_tail >= WIFI_RX_RING_CAP) {
        w->netdev.st.rx_dropped++;
        return;
    }

    WifiRxBuf *rb = &w->rx_ring[w->rx_head % WIFI_RX_RING_CAP];
    memcpy(rb->data + 0, da, 6);
    memcpy(rb->data + 6, sa, 6);
    be16_wr(rb->data + 12, ethertype);

    if (plen) {
        memcpy(rb->data + ETH_HDR, payload, plen);
    }

    rb->len = (u16)(ETH_HDR + plen);
    w->rx_head++;
    net_wake();
}

/* ----------------------------------------------------------- 802.11 management */

static int wifi_tx_mgmt(WifiDev *w, u8 subtype, const u8 *body, u32 body_len)
{
    if (!w->ops || !w->ops->hw_tx_80211 || !w->has_bss) {
        return 0;
    }

    if (24u + body_len > sizeof s_tx_scratch) {
        return 0;
    }

    u8 *p = s_tx_scratch;
    memset(p, 0, 24);
    p[0] = (u8)(FC0_TYPE_MGMT | (subtype & FC0_SUBTYPE_MASK));
    p[1] = 0;
    memcpy(p + 4, w->bss.bssid, 6);
    memcpy(p + 10, w->netdev.mac, 6);
    memcpy(p + 16, w->bss.bssid, 6);
    le16_wr(p + WIFI_HDR_SEQ_OFF, next_seq_ctrl(w));

    if (body_len) {
        memcpy(p + 24, body, body_len);
    }

    int ok = w->ops->hw_tx_80211(w->hw_ctx, p, 24u + body_len, 1, 0);
    if (ok) {
        w->mgmt_tx++;
    }

    return ok;
}

static int wifi_send_auth(WifiDev *w)
{
    u8 body[6] = {0x00, 0x00, 0x01, 0x00, 0x00, 0x00};
    return wifi_tx_mgmt(w, FC0_SUB_AUTH, body, sizeof body);
}

static int wifi_send_deauth(WifiDev *w, u16 reason)
{
    u8 body[2];
    le16_wr(body, reason);
    return wifi_tx_mgmt(w, FC0_SUB_DEAUTH, body, sizeof body);
}

static int wifi_send_assoc_req(WifiDev *w)
{
    u8 body[256];
    u32 n = 0;

    u16 cap = WLAN_CAPABILITY_ESS | WLAN_CAPABILITY_SHORT_SLOT_TIME;

    if (w->want_sec == WIFI_SEC_WPA2_PSK) {
        cap |= WLAN_CAPABILITY_PRIVACY;
    }

    if (w->bss.band == WIFI_BAND_2GHZ) {
        cap |= WLAN_CAPABILITY_SHORT_PREAMBLE;
    }

    le16_wr(body + n, cap);
    n += 2;
    le16_wr(body + n, 10u);
    n += 2;

    /* IE 0: SSID */
    body[n++] = IE_SSID;
    body[n++] = w->bss.ssid_len;

    if (w->bss.ssid_len) {
        memcpy(body + n, w->bss.ssid, w->bss.ssid_len);
        n += w->bss.ssid_len;
    }

    /* IE 1 (+ IE 50 on 2.4 GHz): Supported Rates */
    if (w->bss.band == WIFI_BAND_5GHZ) {
        static const u8 r5[8] = {0x8C, 0x12, 0x98, 0x24, 0xB0, 0x48, 0x60, 0x6C};
        body[n++] = IE_RATES;
        body[n++] = sizeof r5;
        memcpy(body + n, r5, sizeof r5);
        n += sizeof r5;
    } else {
        static const u8 r2[8] = {0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24};
        static const u8 r2x[4] = {0x30, 0x48, 0x60, 0x6C};
        body[n++] = IE_RATES;
        body[n++] = sizeof r2;
        memcpy(body + n, r2, sizeof r2);
        n += sizeof r2;
        body[n++] = IE_EXT_RATES;
        body[n++] = sizeof r2x;
        memcpy(body + n, r2x, sizeof r2x);
        n += sizeof r2x;
    }

    /* IE 48: RSN IE for WPA2-PSK (CCMP group + CCMP pairwise + AKM PSK) */
    w->assoc_rsn_len = 0;

    if (w->want_sec == WIFI_SEC_WPA2_PSK) {
        static const u8 rsn[22] = {
            IE_RSN,
            20,
            0x01,
            0x00,
            WLAN_SUITE_BYTES(WLAN_CIPHER_SUITE_CCMP), /* Group Cipher = AES-CCMP */
            0x01,
            0x00,
            WLAN_SUITE_BYTES(WLAN_CIPHER_SUITE_CCMP), /* Pairwise Cipher = AES-CCMP */
            0x01,
            0x00,
            WLAN_SUITE_BYTES(WLAN_AKM_SUITE_PSK), /* AKM = PSK (HMAC-SHA1) */
            0x00,
            0x00};
        memcpy(w->assoc_rsn_ie, rsn, sizeof rsn);
        w->assoc_rsn_len = sizeof rsn;
        memcpy(body + n, rsn, sizeof rsn);
        n += sizeof rsn;
    }

    /* IE 45: HT Capabilities (20 MHz, MCS 0..7 conservative 1x1 SISO) + WMM IE */
    if (w->bss.has_ht) {
        u8 ht[28];
        memset(ht, 0, sizeof ht);
        ht[0] = IE_HT_CAP;
        ht[1] = 26;
        ht[2] = (u8)(IEEE80211_HT_CAP_SM_PS | IEEE80211_HT_CAP_SGI_20);
        ht[3] = 0x00u; /* SM PS disabled, Short GI 20 MHz */
        ht[4] = (u8)((IEEE80211_HT_MPDU_DENSITY_8 << IEEE80211_HT_AMPDU_PARM_DENSITY_SHIFT) |
                     IEEE80211_HT_MAX_AMPDU_64K); /* Max A-MPDU 64K, MPDU spacing 8us */
        ht[5] = 0xFFu;                            /* MCS 0..7 */
        memcpy(body + n, ht, sizeof ht);
        n += sizeof ht;

        /* WMM Information Element (required by hostapd / modern APs for HT) */
        static const u8 wmm[9] = {
            IE_VENDOR,
            7,
            WLAN_SUITE_BYTES((WLAN_OUI_MICROSOFT << 8) | WLAN_OUI_TYPE_MICROSOFT_WMM),
            0x00,
            0x01,
            0x00};
        memcpy(body + n, wmm, sizeof wmm);
        n += sizeof wmm;
    }

    return wifi_tx_mgmt(w, FC0_SUB_ASSOC_REQ, body, n);
}

static u8 parse_rsn_ie(const u8 *ie, u32 len, u8 *out_grp, u8 *out_mfpr)
{
    if (out_grp) {
        *out_grp = 0;
    }

    if (out_mfpr) {
        *out_mfpr = 0;
    }

    if (len < 18) {
        return WIFI_SEC_UNSUPP;
    }

    if (le16_rd(ie) != 1u) {
        return WIFI_SEC_UNSUPP;
    }

    /* Group data cipher suite (bytes 2..5) */
    u8 grp = 0;

    if (ie[2] == 0x00 && ie[3] == 0x0F && ie[4] == 0xAC) {
        grp = ie[5];
    }

    if (out_grp) {
        *out_grp = grp;
    }

    u32 off = 6;
    u16 pcnt = le16_rd(ie + off);
    off += 2;

    if (pcnt == 0 || pcnt > 16 || off + (u32)pcnt * 4u + 2u > len) {
        return WIFI_SEC_UNSUPP;
    }

    int has_ccmp = 0;
    for (u16 i = 0; i < pcnt; i++, off += 4) {
        if (ie[off] == 0x00 && ie[off + 1] == 0x0F && ie[off + 2] == 0xAC &&
            ie[off + 3] == (WLAN_CIPHER_SUITE_CCMP & 0xFFu)) {
            has_ccmp = 1;
        }
    }
    u16 acnt = le16_rd(ie + off);
    off += 2;

    if (acnt == 0 || acnt > 16 || off + (u32)acnt * 4u > len) {
        return WIFI_SEC_UNSUPP;
    }

    int has_psk = 0, has_sae = 0;
    for (u16 i = 0; i < acnt; i++, off += 4) {
        if (ie[off] == 0x00 && ie[off + 1] == 0x0F && ie[off + 2] == 0xAC) {
            if (ie[off + 3] == (WLAN_AKM_SUITE_PSK & 0xFFu)) {
                has_psk = 1; /* PSK HMAC-SHA1 only */
            }

            if (ie[off + 3] == (WLAN_AKM_SUITE_SAE & 0xFFu)) {
                has_sae = 1;
            }
        }
    }

    if (off + 2 <= len) {
        u16 rsn_cap = le16_rd(ie + off);

        if (out_mfpr) {
            *out_mfpr = (u8)((rsn_cap & (1u << 6)) ? 1u : 0u);
        }
    }

    if (has_ccmp && has_psk) {
        return WIFI_SEC_WPA2_PSK;
    }

    if (has_ccmp && has_sae) {
        return WIFI_SEC_WPA3_SAE;
    }

    return WIFI_SEC_UNSUPP;
}

static int ssid_is_all_zero(const u8 *s, u8 len)
{
    for (u8 i = 0; i < len; i++) {
        if (s[i] != 0) {
            return 0;
        }
    }
    return 1;
}

static void wifi_handle_beacon(WifiDev *w, const u8 *frame, u32 len, i8 rssi, u8 rx_chan,
                               u32 rstamp)
{
    if (len < WIFI_MGMT_BCN_IE_OFF) {
        return;
    }

    const u8 *bssid = frame + WIFI_HDR_A3_OFF;
    u64 tsf = le64_rd(frame + WIFI_MGMT_BCN_TSF_OFF);
    u16 bint = le16_rd(frame + WIFI_MGMT_BCN_INT_OFF);
    u16 cap = le16_rd(frame + WIFI_MGMT_BCN_CAP_OFF);

    WifiScanEntry e;
    memset(&e, 0, sizeof e);
    e.used = 1;
    memcpy(e.bssid, bssid, 6);
    e.beacon_int = bint ? bint : 100u;
    e.capab = cap;
    e.tsf = tsf;
    e.rstamp = rstamp;
    e.rssi = rssi;
    e.channel = rx_chan;
    e.dtim_period = 1;
    e.sec = (cap & WLAN_CAPABILITY_PRIVACY) ? WIFI_SEC_WEP : WIFI_SEC_OPEN;
    e.seen_tick = (u32)g_ticks;

    u32 off = WIFI_MGMT_BCN_IE_OFF;
    while (off + 2 <= len) {
        u8 id = frame[off];
        u8 ilen = frame[off + 1];
        off += 2;

        if (off + ilen > len) {
            break;
        }

        const u8 *val = frame + off;

        if (id == IE_SSID) {
            u8 sl = ilen > WIFI_MAX_SSID ? WIFI_MAX_SSID : ilen;
            if (sl > 0 && !ssid_is_all_zero(val, sl)) {
                memcpy(e.ssid, val, sl);
                e.ssid[sl] = 0;
                e.ssid_len = sl;
            }
        } else if (id == IE_DS_PARAM && ilen == 1) {
            e.channel = val[0];
        } else if (id == IE_HT_OP && ilen >= 1) {
            e.channel = val[0];
            e.has_ht = 1;
        } else if (id == IE_HT_CAP && ilen >= 26) {
            e.has_ht = 1;
        } else if (id == IE_VHT_CAP && ilen >= 12) {
            e.has_vht = 1;
        } else if (id == IE_TIM && ilen >= 2) {
            e.dtim_count = val[0];
            e.dtim_period = val[1] ? val[1] : 1;
        } else if (id == IE_RSN && ilen >= 18) {
            e.sec = parse_rsn_ie(val, ilen, &e.group_cipher, &e.mfpr);
            u8 copy = ilen > sizeof(e.rsn_ie) ? (u8)sizeof(e.rsn_ie) : ilen;
            memcpy(e.rsn_ie, val, copy);
            e.rsn_len = copy;
        } else if (id == IE_VENDOR && ilen >= 8 && val[0] == 0x00 && val[1] == 0x50 &&
                   val[2] == 0xF2 && val[3] == WLAN_OUI_TYPE_MICROSOFT_WPA) {
            if (e.sec == WIFI_SEC_WEP) {
                e.sec = WIFI_SEC_WPA;
            }
        }

        off += ilen;
    }

    e.band = (e.channel >= 36) ? WIFI_BAND_5GHZ : WIFI_BAND_2GHZ;
    e.freq = wifi_chan_to_freq(e.channel, e.band);

    if (w->has_bss && memcmp(w->bss.bssid, bssid, 6) == 0) {
        w->bss.tsf = tsf;
        w->bss.rstamp = rstamp;
        w->bss.rssi = rssi;

        if (e.dtim_period) {
            w->bss.dtim_period = e.dtim_period;
        }

        w->bss.dtim_count = e.dtim_count;
    }

    int slot = -1, weakest = 0;
    for (int i = 0; i < WIFI_MAX_SCAN; i++) {
        if (!w->scans[i].used) {
            if (slot < 0) {
                slot = i;
            }

            continue;
        }

        if (memcmp(w->scans[i].bssid, bssid, 6) == 0) {
            if (e.ssid_len == 0 && w->scans[i].ssid_len > 0) {
                memcpy(e.ssid, w->scans[i].ssid, sizeof e.ssid);
                e.ssid_len = w->scans[i].ssid_len;
            }

            w->scans[i] = e;
            return;
        }

        if (w->scans[i].rssi < w->scans[weakest].rssi) {
            weakest = i;
        }
    }

    if (slot < 0) {
        slot = weakest;
    } else {
        w->nscans++;
    }

    w->scans[slot] = e;
}

static int addr_is_bcast(const u8 a[6])
{
    return (a[0] & a[1] & a[2] & a[3] & a[4] & a[5]) == 0xFFu;
}

static void wifi_handle_auth_resp(WifiDev *w, const u8 *frame, u32 len)
{
    if (w->state != WIFI_STATE_AUTH || !w->has_bss || len < WIFI_MGMT_AUTH_IE_OFF) {
        return;
    }

    if (memcmp(frame + WIFI_HDR_A1_OFF, w->netdev.mac, 6) != 0) {
        return;
    }

    if (memcmp(frame + WIFI_HDR_A2_OFF, w->bss.bssid, 6) != 0) {
        return;
    }

    u16 alg = le16_rd(frame + WIFI_MGMT_AUTH_ALG_OFF);
    u16 seq = le16_rd(frame + WIFI_MGMT_AUTH_SEQ_OFF);
    u16 st = le16_rd(frame + WIFI_MGMT_AUTH_STATUS_OFF);

    if (alg != WLAN_AUTH_OPEN || seq != 2) {
        return;
    }

    if (st != WLAN_STATUS_SUCCESS) {
        kprintf("wifi: auth rejected by AP (status=%u)\n", st);
        w->state = WIFI_STATE_IDLE;
        sched_wake(&w->state);
        return;
    }

    w->state = WIFI_STATE_ASSOC;
    (void)wifi_send_assoc_req(w);
    sched_wake(&w->state);
}

static void wifi_handle_assoc_resp(WifiDev *w, const u8 *frame, u32 len)
{
    if (w->state != WIFI_STATE_ASSOC || !w->has_bss || len < WIFI_MGMT_ASSOC_IE_OFF) {
        return;
    }

    if (memcmp(frame + WIFI_HDR_A1_OFF, w->netdev.mac, 6) != 0) {
        return;
    }

    if (memcmp(frame + WIFI_HDR_A2_OFF, w->bss.bssid, 6) != 0) {
        return;
    }

    u16 st = le16_rd(frame + WIFI_MGMT_ASSOC_STATUS_OFF);

    u16 aid = le16_rd(frame + WIFI_MGMT_ASSOC_AID_OFF) & 0x3FFFu;
    if (st != WLAN_STATUS_SUCCESS || aid == 0) {
        kprintf("wifi: assoc rejected by AP (status=%u aid=%u)\n", st, aid);
        w->state = WIFI_STATE_IDLE;
        sched_wake(&w->state);
        return;
    }

    /* Defer blocking hw_assoc_done() out of IRQ/RX context into worker/connect loop. */
    w->aid = aid;
    w->pend_aid = aid;
    w->pend_assoc = 1;

    if (w->want_sec == WIFI_SEC_WPA2_PSK) {
        w->state = WIFI_STATE_4WAY;
    }

    sched_wake(&s_worker_chan);
    sched_wake(&w->state);
}

static void wifi_handle_deauth(WifiDev *w, const u8 *frame, u32 len)
{
    if (!w->has_bss || len < 26) {
        return;
    }

    if (memcmp(frame + WIFI_HDR_A1_OFF, w->netdev.mac, 6) != 0 &&
        !addr_is_bcast(frame + WIFI_HDR_A1_OFF)) {
        return;
    }

    if (memcmp(frame + WIFI_HDR_A2_OFF, w->bss.bssid, 6) != 0) {
        return;
    }

    u16 reason = le16_rd(frame + WIFI_MGMT_DEAUTH_REASON_OFF);
    kprintf("wifi: disconnected by AP (reason=%u)\n", reason);
    w->netdev.link = 0;
    w->netdev.speed_mbps = 0;
    w->has_bss = 0;
    wifi_clear_keys(w, 1);
    wifi_flush_rx_ring(w);
    w->state = WIFI_STATE_IDLE;
    w->pend_disconnect = 1;
    net_wake();
    sched_wake(&s_worker_chan);
    sched_wake(&w->state);
}

/* ------------------------------------------- WPA2-PSK 4-Way & Group Handshake */

static void wifi_derive_tptk(WifiDev *w, const u8 anonce[32], const u8 snonce[32])
{
    u8 data[76];
    const u8 *aa = w->bss.bssid;

    const u8 *spa = w->netdev.mac;
    if (memcmp(aa, spa, 6) < 0) {
        memcpy(data + 0, aa, 6);
        memcpy(data + 6, spa, 6);
    } else {
        memcpy(data + 0, spa, 6);
        memcpy(data + 6, aa, 6);
    }

    if (memcmp(anonce, snonce, 32) < 0) {
        memcpy(data + 12, anonce, 32);
        memcpy(data + 44, snonce, 32);
    } else {
        memcpy(data + 12, snonce, 32);
        memcpy(data + 44, anonce, 32);
    }

    u8 ptk[48];
    wifi_prf384(w->pmk, "Pairwise key expansion", data, sizeof data, ptk);
    memcpy(w->tptk_anonce, anonce, 32);
    memcpy(w->tptk_snonce, snonce, 32);
    memcpy(w->tptk_kck, ptk + 0, 16);
    memcpy(w->tptk_kek, ptk + 16, 16);
    memcpy(w->tptk_tk, ptk + 32, 16);
    w->tptk_valid = 1;
    wifi_zero(ptk, sizeof ptk);
    wifi_zero(data, sizeof data);
}

static int wifi_send_eapol_key(WifiDev *w, const u8 kck[16], u16 key_info, u64 replay,
                               const u8 *nonce, const u8 *kdata, u16 kdata_len)
{
    u32 body_len = 95u + (u32)kdata_len;

    u32 eapol_len = 4u + body_len;
    if (ETH_HDR + eapol_len > sizeof s_eapol_scratch) {
        return 0;
    }

    u8 *eth = s_eapol_scratch;
    memcpy(eth + 0, w->bss.bssid, 6);
    memcpy(eth + 6, w->netdev.mac, 6);
    be16_wr(eth + 12, ETH_TYPE_EAPOL);

    u8 *ep = eth + ETH_HDR;
    memset(ep, 0, eapol_len);
    ep[0] = 1;
    ep[1] = EAPOL_TYPE_KEY;
    be16_wr(ep + 2, (u16)body_len);

    u8 *kd = ep + 4;
    kd[0] = EAPOL_DESC_RSN;
    be16_wr(kd + 1, key_info);
    be16_wr(kd + 3, 0);
    be64_wr(kd + 5, replay);

    if (nonce) {
        memcpy(kd + 13, nonce, 32);
    }

    be16_wr(kd + 93, kdata_len);

    if (kdata_len && kdata) {
        memcpy(kd + 95, kdata, kdata_len);
    }

    if (key_info & KEYINFO_MIC) {
        u8 mic[20];
        wifi_hmac_sha1(kck, 16, ep, eapol_len, mic);
        memcpy(kd + 77, mic, 16);
        wifi_zero(mic, sizeof mic);
    }

    return wifi_tx_data_frame(w, eth, ETH_HDR + eapol_len, 1);
}

static int wifi_parse_gtk_kde(const u8 *kd, u32 kd_len, u8 out_gtk[16], u8 *out_kid)
{
    u32 off = 0;
    while (off + 2 <= kd_len) {
        u8 tag = kd[off];
        if (tag == 0xDDu && kd[off + 1] == 0) {
            break; /* 0xDD padding */
        }

        u8 elen = kd[off + 1];
        off += 2;

        if (off + elen > kd_len) {
            break;
        }

        if (tag == 0xDDu && elen >= 22 && kd[off] == 0x00 && kd[off + 1] == 0x0F &&
            kd[off + 2] == 0xAC && kd[off + 3] == 0x01) {
            *out_kid = (u8)(kd[off + 4] & 3u);
            memcpy(out_gtk, kd + off + 6, 16);
            return 1;
        }

        off += elen;
    }
    return 0;
}

/* Runs strictly in thread context (worker or connect loop), never in IRQ! */
static void wifi_apply_pending_key(WifiDev *w, const WifiKey *k)
{
    u8 idx = k->id & 3u;

    /* KRACK defense (C2): never reinstall an identical active key or reset its PNs! */
    if (k->is_group) {
        if (w->gtk_valid[idx] && wifi_ct_eq(w->gtk[idx], k->key, 16)) {
            return;
        }
    } else {
        if (w->ptk_valid && wifi_ct_eq(w->ptk_tk, k->key, 16)) {
            return;
        }
    }

    int hw = 0;

    if (w->ops && w->ops->hw_set_key) {
        int rc = w->ops->hw_set_key(w->hw_ctx, k);
        if (rc > 0) {
            hw = 1;
        }
    }

    if (k->is_group) {
        memcpy(w->gtk[idx], k->key, 16);
        w->gtk_rx_pn[idx] = k->pn;
        w->gtk_rx_seen[idx] = (k->pn > 0) ? 1u : 0u;
        w->gtk_valid[idx] = 1;
        w->gtk_hw[idx] = (u8)hw;
        w->gtk_id = idx;
    } else {
        memcpy(w->ptk_tk, k->key, 16);
        w->ptk_tx_pn = 0;
        memset(w->ptk_rx_pn, 0, sizeof w->ptk_rx_pn);
        memset(w->ptk_rx_seen, 0, sizeof w->ptk_rx_seen);
        w->ptk_valid = 1;
        w->ptk_hw = hw;
    }
}

static void wifi_process_deferred(WifiDev *w)
{
    if (!w) {
        return;
    }

    if (w->pend_disconnect) {
        w->pend_disconnect = 0;

        if (w->ops && w->ops->hw_disconnect) {
            (void)w->ops->hw_disconnect(w->hw_ctx);
        }

        return;
    }

    if (w->pend_assoc) {
        u16 aid = w->pend_aid;
        w->pend_assoc = 0;

        if (w->has_bss && w->ops && w->ops->hw_assoc_done) {
            if (!w->ops->hw_assoc_done(w->hw_ctx, &w->bss, aid)) {
                kprintf("wifi: hw_assoc_done failed\n");
                w->state = WIFI_STATE_IDLE;
                sched_wake(&w->state);
                return;
            }
        }

        if (w->has_bss && w->want_sec == WIFI_SEC_OPEN && w->state == WIFI_STATE_ASSOC) {
            w->state = WIFI_STATE_CONNECTED;
            w->netdev.link = 1;
            w->netdev.speed_mbps = w->bss.has_ht ? 144u : 54u;
            net_wake();
            sched_wake(&w->state);
        }
    }

    if (w->pend_ptk) {
        WifiKey k = w->pend_ptk_key;
        wifi_zero(&w->pend_ptk_key, sizeof w->pend_ptk_key);
        w->pend_ptk = 0;
        wifi_apply_pending_key(w, &k);
        wifi_zero(&k, sizeof k);
    }

    if (w->pend_gtk) {
        WifiKey k = w->pend_gtk_key;
        wifi_zero(&w->pend_gtk_key, sizeof w->pend_gtk_key);
        w->pend_gtk = 0;
        wifi_apply_pending_key(w, &k);
        wifi_zero(&k, sizeof k);
    }

    if (w->pend_connect_done) {
        w->pend_connect_done = 0;

        if (w->has_bss && w->ptk_valid) {
            w->state = WIFI_STATE_CONNECTED;
            w->netdev.link = 1;
            w->netdev.speed_mbps = w->bss.has_vht ? 866u : (w->bss.has_ht ? 144u : 54u);
            net_wake();
            sched_wake(&w->state);
        }
    }
}

static void wifi_handle_eapol(WifiDev *w, const u8 *ep, u32 len, int was_protected)
{
    if (!w->has_pmk || !w->has_bss || w->want_sec != WIFI_SEC_WPA2_PSK) {
        return;
    }

    if (w->state != WIFI_STATE_4WAY && w->state != WIFI_STATE_CONNECTED) {
        return;
    }

    /* Once PTK is installed, reject unencrypted EAPOL frames (H1). */
    if (w->ptk_valid && !was_protected) {
        w->crypto_err++;
        return;
    }

    if (len < 4 + 95 || ep[1] != EAPOL_TYPE_KEY) {
        return;
    }

    u16 body_len = be16_rd(ep + 2);
    if (body_len < 95 || (u32)(4u + body_len) > len) {
        return;
    }

    const u8 *kd = ep + 4;
    if (kd[0] != EAPOL_DESC_RSN) {
        return;
    }

    u16 kinfo = be16_rd(kd + 1);

    u16 ver = kinfo & KEYINFO_VER_MASK;
    if (ver != 2u) {
        kprintf("wifi: unsupported EAPOL key descriptor version %u (need WPA2 CCMP v2)\n", ver);
        return;
    }

    u64 replay = be64_rd(kd + 5);

    u16 kdata_len = be16_rd(kd + 93);
    if (95u + (u32)kdata_len > (u32)body_len) {
        return;
    }

    w->eapol_rx++;

    int pairwise = (kinfo & KEYINFO_PAIRWISE) != 0;
    int ack = (kinfo & KEYINFO_ACK) != 0;
    int mic_bit = (kinfo & KEYINFO_MIC) != 0;
    int install = (kinfo & KEYINFO_INSTALL) != 0;
    int secure = (kinfo & KEYINFO_SECURE) != 0;
    int encdata = (kinfo & KEYINFO_ENCDATA) != 0;

    if (!ack) {
        return;
    }

    /* ---- Message 1/4: derive into temporary TPTK only (never overwrite live keys/replay!) ---- */
    if (pairwise && !mic_bit && !install) {
        if (w->replay_valid && replay <= w->last_replay) {
            return;
        }

        u8 snonce[32];
        wifi_rand_bytes(snonce, 32);
        wifi_derive_tptk(w, kd + 13, snonce);
        wifi_zero(snonce, sizeof snonce);
        (void)wifi_send_eapol_key(w, w->tptk_kck, KEYINFO_MIC | KEYINFO_PAIRWISE | 2u, replay,
                                  w->tptk_snonce, w->assoc_rsn_ie, w->assoc_rsn_len);
        return;
    }

    if (!mic_bit) {
        return;
    }

    if (w->replay_valid && replay <= w->last_replay) {
        return;
    }

    u32 eapol_tot = 4u + (u32)body_len;
    if (eapol_tot > sizeof s_eapol_scratch) {
        return;
    }

    /* ---- Message 3/4: requires valid TPTK from M1 + verified MIC + Install + GTK ---- */
    if (pairwise) {
        if (!w->tptk_valid) {
            return; /* C1: never verify M3 against zeroed KCK! */
        }

        if (!install || !encdata) {
            return;
        }

        if (!wifi_ct_eq(w->tptk_anonce, kd + 13, 32)) {
            return;
        }

        memcpy(s_eapol_scratch, ep, eapol_tot);
        memset(s_eapol_scratch + 4 + 77, 0, 16);
        u8 calc_mic[20];
        wifi_hmac_sha1(w->tptk_kck, 16, s_eapol_scratch, eapol_tot, calc_mic);
        int mic_ok = wifi_ct_eq(calc_mic, kd + 77, 16);
        wifi_zero(calc_mic, sizeof calc_mic);

        if (!mic_ok) {
            w->crypto_err++;
            kprintf("wifi: EAPOL M3 MIC failed (wrong passphrase?)\n");
            return;
        }

        if (kdata_len < 24 || (kdata_len & 7u) != 0 || kdata_len > sizeof(s_unwrap_scratch)) {
            return;
        }

        if (!wifi_aes_unwrap(w->tptk_kek, kd + 95, kdata_len, s_unwrap_scratch)) {
            w->crypto_err++;
            kprintf("wifi: EAPOL M3 AES key unwrap failed\n");
            return;
        }

        u8 gtk_bytes[16];
        u8 gtk_kid = 1;
        int got_gtk =
            wifi_parse_gtk_kde(s_unwrap_scratch, (u32)(kdata_len - 8u), gtk_bytes, &gtk_kid);
        wifi_zero(s_unwrap_scratch, sizeof s_unwrap_scratch);

        if (!got_gtk) {
            w->crypto_err++;
            return;
        }

        /* Extract RSC BEFORE any deferred work, commit replay & KCK/KEK. */
        u64 rsc = (u64)kd[61] | ((u64)kd[62] << 8) | ((u64)kd[63] << 16) | ((u64)kd[64] << 24) |
                  ((u64)kd[65] << 32) | ((u64)kd[66] << 40);
        w->last_replay = replay;
        w->replay_valid = 1;
        memcpy(w->kck, w->tptk_kck, 16);
        memcpy(w->kek, w->tptk_kek, 16);

        /* Send Message 4/4 BEFORE installing PTK so initial M4 is plaintext per 802.11i. */
        (void)wifi_send_eapol_key(w, w->kck, KEYINFO_SECURE | KEYINFO_MIC | KEYINFO_PAIRWISE | 2u,
                                  replay, NULL, NULL, 0);

        /* Queue PTK & GTK installation to worker thread (non-blocking from RX/IRQ). */
        memset(&w->pend_ptk_key, 0, sizeof w->pend_ptk_key);
        memcpy(w->pend_ptk_key.key, w->tptk_tk, 16);
        w->pend_ptk_key.len = WLAN_KEY_LEN_CCMP;
        w->pend_ptk_key.id = 0;
        w->pend_ptk_key.is_group = 0;
        w->pend_ptk_key.cipher = WIFI_CIPHER_CCMP;
        w->pend_ptk = 1;

        memset(&w->pend_gtk_key, 0, sizeof w->pend_gtk_key);
        memcpy(w->pend_gtk_key.key, gtk_bytes, 16);
        w->pend_gtk_key.len = WLAN_KEY_LEN_CCMP;
        w->pend_gtk_key.id = gtk_kid;
        w->pend_gtk_key.is_group = 1;
        w->pend_gtk_key.cipher = WIFI_CIPHER_CCMP;
        w->pend_gtk_key.pn = rsc;
        w->pend_gtk = 1;
        w->pend_connect_done = 1;

        wifi_zero(gtk_bytes, sizeof gtk_bytes);
        sched_wake(&s_worker_chan);
        sched_wake(&w->state);
        return;
    }

    /* ---- Group Key Message 1/2: requires live committed PTK/KCK/KEK ---- */
    if (!pairwise && secure && encdata && w->ptk_valid && kdata_len >= 24 &&
        (kdata_len & 7u) == 0 && kdata_len <= sizeof(s_unwrap_scratch)) {
        memcpy(s_eapol_scratch, ep, eapol_tot);
        memset(s_eapol_scratch + 4 + 77, 0, 16);
        u8 calc_mic[20];
        wifi_hmac_sha1(w->kck, 16, s_eapol_scratch, eapol_tot, calc_mic);
        int mic_ok = wifi_ct_eq(calc_mic, kd + 77, 16);
        wifi_zero(calc_mic, sizeof calc_mic);

        if (!mic_ok) {
            w->crypto_err++;
            return;
        }

        if (!wifi_aes_unwrap(w->kek, kd + 95, kdata_len, s_unwrap_scratch)) {
            w->crypto_err++;
            return;
        }

        u8 gtk_bytes[16];
        u8 gtk_kid = 1;
        int got_gtk =
            wifi_parse_gtk_kde(s_unwrap_scratch, (u32)(kdata_len - 8u), gtk_bytes, &gtk_kid);
        wifi_zero(s_unwrap_scratch, sizeof s_unwrap_scratch);

        if (!got_gtk) {
            return;
        }

        u64 rsc = (u64)kd[61] | ((u64)kd[62] << 8) | ((u64)kd[63] << 16) | ((u64)kd[64] << 24) |
                  ((u64)kd[65] << 32) | ((u64)kd[66] << 40);
        w->last_replay = replay;
        w->replay_valid = 1;

        memset(&w->pend_gtk_key, 0, sizeof w->pend_gtk_key);
        memcpy(w->pend_gtk_key.key, gtk_bytes, 16);
        w->pend_gtk_key.len = WLAN_KEY_LEN_CCMP;
        w->pend_gtk_key.id = gtk_kid;
        w->pend_gtk_key.is_group = 1;
        w->pend_gtk_key.cipher = WIFI_CIPHER_CCMP;
        w->pend_gtk_key.pn = rsc;
        w->pend_gtk = 1;
        wifi_zero(gtk_bytes, sizeof gtk_bytes);

        (void)wifi_send_eapol_key(w, w->kck, KEYINFO_SECURE | KEYINFO_MIC | 2u, replay, NULL, NULL,
                                  0);
        sched_wake(&s_worker_chan);
    }
}

/* ----------------------------------------------------------- 802.11 RX entry */

static void wifi_deliver_llc(WifiDev *w, const u8 *da, const u8 *sa, const u8 *llc, u32 llc_len,
                             int was_protected, int allow_eapol)
{
    if (llc_len < 8) {
        return;
    }

    if (llc[0] != LLC_SAP_SNAP || llc[1] != LLC_SAP_SNAP || llc[2] != 0x03) {
        return;
    }

    if (llc[3] != 0x00 || llc[4] != 0x00 || (llc[5] != 0x00 && llc[5] != 0xF8)) {
        return;
    }

    u16 etype = be16_rd(llc + 6);
    const u8 *pay = llc + 8;
    u32 plen = llc_len - 8u;

    if (etype == ETH_TYPE_EAPOL) {
        if (allow_eapol) {
            wifi_handle_eapol(w, pay, plen, was_protected);
        }

        return;
    }

    if (w->state != WIFI_STATE_CONNECTED) {
        return;
    }

    if (w->want_sec == WIFI_SEC_WPA2_PSK && !was_protected) {
        w->crypto_err++;
        return;
    }

    w->data_rx++;
    wifi_deliver_eth(w, da, sa, etype, pay, plen);
}

static void wifi_handle_data(WifiDev *w, const u8 *frame, u32 len, int rx_flags)
{
    if (!w->has_bss || len < 24) {
        return;
    }

    u8 fc0 = frame[0], fc1 = frame[1];

    u8 sub = fc0 & FC0_SUBTYPE_MASK;
    if (sub == FC0_SUB_NULL || sub == FC0_SUB_QOS_NULL) {
        return;
    }

    if (sub != FC0_SUB_DATA && sub != FC0_SUB_QOS_DATA) {
        return;
    }

    /* Drop fragmented 802.11 frames (H2: prevents fragment-injection attacks). */
    if ((fc1 & FC1_MORE_FRAG) || (frame[WIFI_HDR_SEQ_OFF] & IEEE80211_SCTL_FRAG) != 0) {
        return;
    }

    /* Expect FromDS=1, ToDS=0 for AP -> STA frames */
    if ((fc1 & (FC1_TODS | FC1_FROMDS)) != FC1_FROMDS) {
        return;
    }

    const u8 *da = frame + WIFI_HDR_A1_OFF;    /* A1 */
    const u8 *bssid = frame + WIFI_HDR_A2_OFF; /* A2 */
    const u8 *sa = frame + 16;                 /* A3 */

    if (memcmp(bssid, w->bss.bssid, 6) != 0) {
        return;
    }

    int is_mcast = (da[0] & 1u) != 0;
    if (!is_mcast && memcmp(da, w->netdev.mac, 6) != 0) {
        return;
    }

    /* Drop AP-echoed multicast/broadcast frames originated by our own MAC. */
    if (is_mcast && memcmp(sa, w->netdev.mac, 6) == 0) {
        return;
    }

    int is_qos = (sub == FC0_SUB_QOS_DATA);
    u32 hdr_len = is_qos ? 26u : 24u;

    if (is_qos && (fc1 & FC1_ORDER)) {
        hdr_len += 4u; /* HT Control field */
    }

    if (len < hdr_len) {
        return;
    }

    u8 tid = is_qos ? (u8)(frame[24] & IEEE80211_QOS_CTL_TID_MASK) : 16u;
    int is_amsdu = is_qos && ((frame[24] & IEEE80211_QOS_CTL_A_MSDU_PRESENT) != 0);
    int prot = (fc1 & FC1_PROTECTED) != 0;

    const u8 *pay = frame + hdr_len;
    u32 plen = len - hdr_len;

    if (prot) {
        if (rx_flags & WIFI_RX_HWDEC) {
            /* Parse CCMP header for replay protection even when HW decrypted (H3). */
            if (plen < IEEE80211_CCMP_HDR_LEN || !(pay[3] & 0x20u)) {
                w->crypto_err++;
                return;
            }

            u64 pn = ((u64)pay[0]) | ((u64)pay[1] << 8) | ((u64)pay[4] << 16) |
                     ((u64)pay[5] << 24) | ((u64)pay[6] << 32) | ((u64)pay[7] << 40);
            u8 kid = (u8)((pay[3] >> 6) & 3u);
            int same_pn = (rx_flags & WIFI_RX_HWDEC_SAME_PN) != 0;

            if (is_mcast) {
                if (!w->gtk_valid[kid] ||
                    (w->gtk_rx_seen[kid] &&
                     (same_pn ? (pn < w->gtk_rx_pn[kid]) : (pn <= w->gtk_rx_pn[kid])))) {
                    w->crypto_err++;
                    return;
                }

                w->gtk_rx_pn[kid] = pn;
                w->gtk_rx_seen[kid] = 1;
            } else {
                if (!w->ptk_valid ||
                    (w->ptk_rx_seen[tid] &&
                     (same_pn ? (pn < w->ptk_rx_pn[tid]) : (pn <= w->ptk_rx_pn[tid])))) {
                    w->crypto_err++;
                    return;
                }

                w->ptk_rx_pn[tid] = pn;
                w->ptk_rx_seen[tid] = 1;
            }

            pay += IEEE80211_CCMP_HDR_LEN;
            plen -= IEEE80211_CCMP_HDR_LEN;
        } else {
            if (plen < IEEE80211_CCMP_HDR_LEN + IEEE80211_CCMP_MIC_LEN) {
                w->crypto_err++;
                return;
            }

            u8 kid = (u8)((pay[3] >> 6) & 3u);
            const u8 *tk = NULL;
            u64 *last_pn = NULL;
            u8 *seen = NULL;

            if (is_mcast) {
                if (!w->gtk_valid[kid]) {
                    w->crypto_err++;
                    return;
                }

                tk = w->gtk[kid];
                last_pn = &w->gtk_rx_pn[kid];
                seen = &w->gtk_rx_seen[kid];
            } else {
                if (!w->ptk_valid) {
                    w->crypto_err++;
                    return;
                }

                tk = w->ptk_tk;
                last_pn = &w->ptk_rx_pn[tid];
                seen = &w->ptk_rx_seen[tid];
            }

            u64 pn = 0;

            u32 dec_len = wifi_ccmp_decrypt(tk, frame, hdr_len, pay, plen, s_rx_scratch,
                                            (u32)sizeof s_rx_scratch, &pn, NULL);
            if (!dec_len) {
                w->crypto_err++;
                return;
            }

            if (*seen && pn <= *last_pn) {
                w->crypto_err++;
                return;
            }

            *last_pn = pn;
            *seen = 1;
            pay = s_rx_scratch;
            plen = dec_len;
        }
    }

    if (is_amsdu) {
        /* FragAttacks mitigation (CVE-2020-24588): reject A-MSDU starting with RFC 1042 LLC. */
        static const u8 k_llc[6] = {LLC_SAP_SNAP, LLC_SAP_SNAP, 0x03, 0x00, 0x00, 0x00};

        if (plen >= 6 && memcmp(pay, k_llc, 6) == 0) {
            w->crypto_err++;
            return;
        }

        u32 off = 0;
        while (off + ETH_HDR <= plen) {
            const u8 *sda = pay + off;
            const u8 *ssa = pay + off + 6;
            u16 slen = be16_rd(pay + off + 12);
            off += ETH_HDR;

            if (off + slen > plen) {
                break;
            }

            /* Never accept EAPOL inside an A-MSDU (H1). */
            wifi_deliver_llc(w, sda, ssa, pay + off, slen, prot, 0);
            off = (off + slen + 3u) & ~3u;
        }
        return;
    }

    /* EAPOL allowed ONLY on unicast frames addressed directly to our MAC (blocks Hole 196). */
    wifi_deliver_llc(w, da, sa, pay, plen, prot, !is_mcast);
}

void wifi_rx_80211(WifiDev *w, const u8 *frame, u32 len, i8 rssi, u8 chan, u32 rstamp,
                   int hw_decrypted)
{
    if (!w || !frame || len < 16) {
        return;
    }

    u8 type = frame[0] & FC0_TYPE_MASK;
    u8 sub = frame[0] & FC0_SUBTYPE_MASK;

    if (type == FC0_TYPE_MGMT) {
        w->mgmt_rx++;
        switch (sub) {
        case FC0_SUB_BEACON:
        case FC0_SUB_PROBE_RESP: wifi_handle_beacon(w, frame, len, rssi, chan, rstamp); break;
        case FC0_SUB_AUTH: wifi_handle_auth_resp(w, frame, len); break;
        case FC0_SUB_ASSOC_RESP: wifi_handle_assoc_resp(w, frame, len); break;
        case FC0_SUB_DEAUTH:
        case FC0_SUB_DISASSOC: wifi_handle_deauth(w, frame, len); break;
        default: break;
        }
    } else if (type == FC0_TYPE_DATA) {
        wifi_handle_data(w, frame, len, hw_decrypted);
    }
}

void wifi_scan_done(WifiDev *w)
{
    if (!w) {
        return;
    }

    w->scan_active = 0;
    w->scan_gen++;

    if (w->state == WIFI_STATE_SCANNING) {
        w->state = WIFI_STATE_IDLE;
    }

    sched_wake(&w->scan_active);
}

void wifi_hw_error(WifiDev *w, const char *reason)
{
    if (!w) {
        return;
    }

    kprintf("wifi: %s hardware error: %s\n", w->netdev.name, reason ? reason : "unknown");
    w->netdev.link = 0;
    w->netdev.speed_mbps = 0;
    w->scan_active = 0;
    w->has_bss = 0;
    wifi_clear_keys(w, 1);
    wifi_flush_rx_ring(w);
    w->state = WIFI_STATE_DOWN;
    w->hw_up = 0;
    net_wake();
    sched_wake(&w->state);
    sched_wake(&w->scan_active);
}

/* ----------------------------------------------------------- registration & control */

int wifi_register(WifiDev *w)
{
    if (!w || !w->ops || s_ndevs >= WIFI_MAX_DEVS) {
        return 0;
    }

    ksnprintf(w->netdev.name, sizeof w->netdev.name, "wlan%d", s_ndevs);
    w->netdev.ctx = w;
    w->netdev.send = wifi_netdev_send;
    w->netdev.recv = wifi_netdev_recv;
    w->netdev.link = 0;
    w->state = WIFI_STATE_DOWN;

    if (!net_register(&w->netdev)) {
        return 0;
    }

    w->registered = 1;
    s_devs[s_ndevs++] = w;
    char macs[18];
    fmt_mac(macs, w->netdev.mac);
    kprintf("wifi: %s %s at %s, MAC %s\n", w->netdev.name, w->netdev.model, w->netdev.loc, macs);
    return 1;
}

static int wifi_ensure_up(WifiDev *w)
{
    if (w->hw_up) {
        return 1;
    }

    if (!w->ops || !w->ops->hw_up) {
        return 0;
    }

    if (!w->ops->hw_up(w->hw_ctx)) {
        return 0;
    }

    w->hw_up = 1;
    w->state = WIFI_STATE_IDLE;
    return 1;
}

static int wifi_do_scan(WifiDev *w, const char *ssid, u8 ssid_len, u32 timeout_ms)
{
    if (w->state >= WIFI_STATE_AUTH && w->state < WIFI_STATE_CONNECTED) {
        return 0;
    }

    if (!wifi_ensure_up(w)) {
        return 0;
    }

    if (!w->ops->hw_scan) {
        return 0;
    }

    memset(w->scans, 0, sizeof w->scans);
    w->nscans = 0;
    w->scan_active = 1;

    if (w->state == WIFI_STATE_IDLE) {
        w->state = WIFI_STATE_SCANNING;
    }

    if (!w->ops->hw_scan(w->hw_ctx, ssid, ssid_len)) {
        w->scan_active = 0;

        if (w->state == WIFI_STATE_SCANNING) {
            w->state = WIFI_STATE_IDLE;
        }

        return 0;
    }

    u64 deadline = time_us() + (u64)timeout_ms * 1000ull;
    while (w->scan_active && time_us() < deadline) {
        sched_sleep(&w->scan_active, 50);
    }
    w->scan_active = 0;

    if (w->state == WIFI_STATE_SCANNING) {
        w->state = WIFI_STATE_IDLE;
    }

    return 1;
}

static void wifi_do_disconnect(WifiDev *w)
{
    if (!w) {
        return;
    }

    if (w->state >= WIFI_STATE_AUTH && w->has_bss) {
        (void)wifi_send_deauth(w, WLAN_REASON_DEAUTH_LEAVING);
    }

    w->netdev.link = 0;
    w->netdev.speed_mbps = 0;
    net_wake();
    wifi_clear_keys(w, 1);
    wifi_flush_rx_ring(w);
    w->pend_disconnect = 0;

    if (w->ops && w->ops->hw_disconnect) {
        (void)w->ops->hw_disconnect(w->hw_ctx);
    }

    w->has_bss = 0;
    w->aid = 0;

    if (w->hw_up) {
        w->state = WIFI_STATE_IDLE;
    }
}

static const WifiScanEntry *wifi_find_best_bss(WifiDev *w, const char *ssid, u8 ssid_len,
                                               int want_wpa2)
{
    const WifiScanEntry *best = NULL;
    int best_score = -9999;
    for (int i = 0; i < WIFI_MAX_SCAN; i++) {
        const WifiScanEntry *e = &w->scans[i];
        if (!e->used || e->ssid_len != ssid_len) {
            continue;
        }

        if (memcmp(e->ssid, ssid, ssid_len) != 0) {
            continue;
        }

        /* C3: never downgrade a WPA2-PSK profile onto an open twin AP! */
        if (want_wpa2 && e->sec != WIFI_SEC_WPA2_PSK) {
            continue;
        }

        if (!want_wpa2 && e->sec != WIFI_SEC_OPEN) {
            continue;
        }

        /* Slight +10 dB preference for 5 GHz over 2.4 GHz on dual-band routers. */
        int score = (int)e->rssi + (e->band == WIFI_BAND_5GHZ ? 10 : 0);
        if (!best || score > best_score) {
            best = e;
            best_score = score;
        }
    }
    return best;
}

static int wifi_connect_pmk(WifiDev *w, const char *ssid, u8 ssid_len, const u8 *pmk, int has_pmk)
{
    if (!w || !ssid || ssid_len == 0 || ssid_len > WIFI_MAX_SSID) {
        return 0;
    }

    if (w->busy) {
        return 0;
    }

    w->busy = 1;

    if (!wifi_ensure_up(w)) {
        kprintf("wifi: failed to power up %s\n", w->netdev.name);
        w->busy = 0;
        return 0;
    }

    wifi_do_disconnect(w);

    kprintf("wifi: scanning for \"%s\"...\n", ssid);

    if (!wifi_do_scan(w, ssid, ssid_len, 6000u)) {
        kprintf("wifi: scan failed\n");
        w->busy = 0;
        return 0;
    }

    const WifiScanEntry *bss = wifi_find_best_bss(w, ssid, ssid_len, has_pmk ? 1 : 0);
    if (!bss) {
        kprintf("wifi: %s network \"%s\" not found (%d APs seen)\n", has_pmk ? "WPA2-PSK" : "open",
                ssid, w->nscans);
        w->busy = 0;
        return 0;
    }

    if (has_pmk) {
        if (bss->mfpr) {
            kprintf("wifi: \"%s\" requires 802.11w PMF (not supported)\n", ssid);
            w->busy = 0;
            return 0;
        }

        if (bss->group_cipher != 0 && bss->group_cipher != WIFI_CIPHER_CCMP) {
            kprintf("wifi: \"%s\" uses unsupported group cipher %u (CCMP required)\n", ssid,
                    bss->group_cipher);
            w->busy = 0;
            return 0;
        }
    }

    w->bss = *bss;
    w->has_bss = 1;
    memcpy(w->target_ssid, ssid, ssid_len);
    w->target_ssid[ssid_len] = 0;
    w->target_ssid_len = ssid_len;
    w->want_sec = has_pmk ? WIFI_SEC_WPA2_PSK : WIFI_SEC_OPEN;
    wifi_clear_keys(w, 1);

    if (has_pmk) {
        memcpy(w->pmk, pmk, 32);
        w->has_pmk = 1;
    }

    char bs[18];
    fmt_mac(bs, w->bss.bssid);
    kprintf("wifi: joining \"%s\" (%s ch=%u %u MHz rssi=%d dBm %s)\n", w->bss.ssid, bs,
            w->bss.channel, w->bss.freq, (int)w->bss.rssi, sec_name(w->bss.sec));

    if (w->ops->hw_auth_prep && !w->ops->hw_auth_prep(w->hw_ctx, &w->bss)) {
        kprintf("wifi: hw_auth_prep failed\n");
        wifi_do_disconnect(w);
        w->busy = 0;
        return 0;
    }

    w->state = WIFI_STATE_AUTH;

    if (!wifi_send_auth(w)) {
        kprintf("wifi: failed to transmit Auth frame\n");
        wifi_do_disconnect(w);
        w->busy = 0;
        return 0;
    }

    u64 start = time_us();
    u64 deadline = start + 8000000ull;
    int retried_auth = 0, retried_assoc = 0;
    while (w->state != WIFI_STATE_CONNECTED && w->state != WIFI_STATE_IDLE &&
           w->state != WIFI_STATE_DOWN && time_us() < deadline) {
        wifi_process_deferred(w);

        if (w->state == WIFI_STATE_CONNECTED || w->state == WIFI_STATE_IDLE ||
            w->state == WIFI_STATE_DOWN) {
            break;
        }

        u64 elapsed = time_us() - start;
        if (w->state == WIFI_STATE_AUTH && !retried_auth && elapsed > 1200000ull) {
            retried_auth = 1;
            (void)wifi_send_auth(w);
        } else if (w->state == WIFI_STATE_ASSOC && !retried_assoc && elapsed > 2400000ull) {
            retried_assoc = 1;
            (void)wifi_send_assoc_req(w);
        }

        sched_sleep(&w->state, 20);
    }
    wifi_process_deferred(w);

    if (w->state != WIFI_STATE_CONNECTED) {
        kprintf("wifi: connect timed out or failed (state=%s)\n", state_name(w->state));
        wifi_do_disconnect(w);
        w->busy = 0;
        return 0;
    }

    kprintf("wifi: connected to \"%s\" (AID=%u, %s crypto)\n", w->bss.ssid, w->aid,
            w->want_sec == WIFI_SEC_OPEN ? "open" : (w->ptk_hw ? "HW-CCMP" : "SW-CCMP"));
    w->busy = 0;
    return 1;
}

/* ----------------------------------------------------------- saved profile */

static void wifi_save_profile(const char *ssid, const u8 *pmk, int has_pmk)
{
    if (!fs_mounted() || !ssid || !*ssid) {
        return;
    }

    char buf[256];

    int n = ksnprintf(buf, sizeof buf, "ssid=%s\nsec=%s\n", ssid, has_pmk ? "wpa2" : "open");
    if (has_pmk && n > 0 && (usize)n + 72 < sizeof buf) {
        static const char hex[] = "0123456789abcdef";
        n += ksnprintf(buf + n, sizeof(buf) - (usize)n, "psk=");
        for (int i = 0; i < 32 && (usize)n + 2 < sizeof buf; i++) {
            buf[n++] = hex[(pmk[i] >> 4) & 0xF];
            buf[n++] = hex[pmk[i] & 0xF];
        }
        buf[n++] = '\n';
        buf[n] = 0;
    }

    (void)vfs_mkdir("C:\\PetraOS");
    (void)vfs_mkdir("C:\\PetraOS\\config");

    FsFile *f = NULL;
    if (fs_open(WIFI_CFG_PATH + 2, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC, &f) == FS_OK && f) {
        (void)fs_write(f, 0, buf, (usize)n);
        fs_close(f);
    }
}

static void wifi_try_autoconnect(WifiDev *w)
{
    if (!fs_mounted()) {
        return;
    }

    char buf[512];

    i64 got = vfs_read_file(WIFI_CFG_PATH, buf, sizeof(buf) - 1);
    if (got <= 0) {
        return;
    }

    buf[got] = 0;

    char ssid[WIFI_MAX_SSID + 1], pass[WIFI_MAX_PASS + 1];
    u8 pmk[32];
    int has_ssid = 0, has_pmk = 0, has_pass = 0, want_open = 0;
    memset(ssid, 0, sizeof ssid);
    memset(pass, 0, sizeof pass);

    const char *p = buf;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }

        if (!*p) {
            break;
        }

        const char *eol = p;
        while (*eol && *eol != '\r' && *eol != '\n') {
            eol++;
        }

        usize llen = (usize)(eol - p);
        if (llen > 5 && kstrnicmp(p, "ssid=", 5) == 0) {
            usize vl = llen - 5;
            if (vl > WIFI_MAX_SSID) {
                vl = WIFI_MAX_SSID;
            }

            memcpy(ssid, p + 5, vl);
            ssid[vl] = 0;
            has_ssid = (vl > 0);
        } else if (llen == 8 && kstrnicmp(p, "sec=open", 8) == 0) {
            want_open = 1;
        } else if (llen == 68 && kstrnicmp(p, "psk=", 4) == 0) {
            if (parse_hex(p + 4, pmk, 32)) {
                has_pmk = 1;
            }
        } else if (llen > 5 && kstrnicmp(p, "pass=", 5) == 0) {
            usize vl = llen - 5;
            if (vl > WIFI_MAX_PASS) {
                vl = WIFI_MAX_PASS;
            }

            memcpy(pass, p + 5, vl);
            pass[vl] = 0;
            has_pass = (vl >= 8);
        }

        p = eol;
    }

    if (!has_ssid) {
        return;
    }

    if (!has_pmk && has_pass) {
        wifi_pbkdf2_sha1(pass, kstrlen(pass), (const u8 *)ssid, kstrlen(ssid), 4096, pmk);
        has_pmk = 1;
    }

    wifi_zero(pass, sizeof pass);

    if (!has_pmk && !want_open) {
        return; /* C3: never autoconnect open unless explicitly saved as open */
    }

    if (!wifi_connect_pmk(w, ssid, (u8)kstrlen(ssid), pmk, has_pmk)) {
        sched_sleep(&s_worker_chan, 500);
        (void)wifi_connect_pmk(w, ssid, (u8)kstrlen(ssid), pmk, has_pmk);
    }

    wifi_zero(pmk, sizeof pmk);
}

/* ----------------------------------------------------------- worker thread */

static void wifi_worker_thread(void *arg)
{
    (void)arg;
    for (;;) {
        if (s_need_autoconnect && s_ndevs > 0) {
            s_need_autoconnect = 0;
            wifi_try_autoconnect(s_devs[0]);
        }

        for (int i = 0; i < s_ndevs; i++) {
            wifi_process_deferred(s_devs[i]);
        }
        sched_sleep(&s_worker_chan, 200);
    }
}

/* ----------------------------------------------------------- Settings ABI */

void wifi_query_abi(void *out_abi)
{
    PetraWifiStateAbi *st = (PetraWifiStateAbi *)out_abi;
    if (!st) {
        return;
    }

    memset(st, 0, sizeof *st);
    st->version = 1u;

    if (s_ndevs == 0) {
        return;
    }

    WifiDev *w = s_devs[0];
    st->present = 1u;
    st->state = (u32)w->state;
    st->scanning = (u32)(w->scan_active ? 1u : 0u);
    kstrlcpy(st->iface, w->netdev.name, sizeof st->iface);
    kstrlcpy(st->model, w->netdev.model, sizeof st->model);
    fmt_mac(st->mac, w->netdev.mac);

    if (w->has_bss) {
        kstrlcpy(st->ssid, w->bss.ssid, sizeof st->ssid);
        memcpy(st->bssid, w->bss.bssid, 6);
        st->channel = w->bss.channel;
        st->rssi = w->bss.rssi;
        st->sec = w->bss.sec;
    }

    /* Deduplicate by SSID (keep strongest AP per SSID), sorted by descending RSSI. */
    int idx_list[WIFI_MAX_SCAN];
    int nidx = 0;
    for (int i = 0; i < WIFI_MAX_SCAN; i++) {
        const WifiScanEntry *e = &w->scans[i];
        if (!e->used || e->ssid_len == 0) {
            continue;
        }

        int dup = -1;
        for (int j = 0; j < nidx; j++) {
            const WifiScanEntry *o = &w->scans[idx_list[j]];
            if (o->ssid_len == e->ssid_len && memcmp(o->ssid, e->ssid, e->ssid_len) == 0) {
                dup = j;
                break;
            }
        }

        if (dup >= 0) {
            if (e->rssi > w->scans[idx_list[dup]].rssi) {
                idx_list[dup] = i;
            }
        } else {
            idx_list[nidx++] = i;
        }
    }
    for (int i = 1; i < nidx; i++) {
        int key = idx_list[i];
        int j = i - 1;
        while (j >= 0 && w->scans[idx_list[j]].rssi < w->scans[key].rssi) {
            idx_list[j + 1] = idx_list[j];
            j--;
        }
        idx_list[j + 1] = key;
    }

    if (nidx > PETRA_WIFI_MAX_SCANS) {
        nidx = PETRA_WIFI_MAX_SCANS;
    }

    st->nscans = (u32)nidx;
    for (int i = 0; i < nidx; i++) {
        const WifiScanEntry *e = &w->scans[idx_list[i]];
        PetraWifiScanAbi *o = &st->scans[i];
        kstrlcpy(o->ssid, e->ssid, sizeof o->ssid);
        memcpy(o->bssid, e->bssid, 6);
        o->channel = e->channel;
        o->rssi = e->rssi;
        o->sec = e->sec;
        o->freq = e->freq;
        o->connected = (w->state == WIFI_STATE_CONNECTED && w->has_bss &&
                        memcmp(w->bss.bssid, e->bssid, 6) == 0)
                           ? 1u
                           : 0u;
    }
}

int wifi_control_abi(u32 cmd, const void *arg)
{
    if (s_ndevs == 0) {
        return 0;
    }

    WifiDev *w = s_devs[0];

    if (cmd == PETRA_WIFI_CMD_SCAN) {
        if (w->busy) {
            return 0;
        }

        w->busy = 1;
        int ok = wifi_do_scan(w, NULL, 0, 5000u);
        w->busy = 0;
        return ok;
    }

    if (cmd == PETRA_WIFI_CMD_DISCONNECT) {
        if (w->busy) {
            return 0;
        }

        w->busy = 1;
        wifi_do_disconnect(w);
        w->busy = 0;
        return 1;
    }

    if (cmd == PETRA_WIFI_CMD_CONNECT && arg) {
        const PetraWifiConnectAbi *req = (const PetraWifiConnectAbi *)arg;
        usize slen = kstrlen(req->ssid);
        usize plen = kstrlen(req->pass);

        if (slen == 0 || slen > WIFI_MAX_SSID) {
            return 0;
        }

        u8 pmk[32];
        int has_pmk = 0;

        if (plen > 0) {
            if (plen == 64 && parse_hex(req->pass, pmk, 32)) {
                has_pmk = 1;
            } else if (plen >= 8 && plen <= WIFI_MAX_PASS) {
                wifi_pbkdf2_sha1(req->pass, plen, (const u8 *)req->ssid, slen, 4096, pmk);
                has_pmk = 1;
            } else {
                return 0;
            }
        }

        int ok = wifi_connect_pmk(w, req->ssid, (u8)slen, pmk, has_pmk);
        if (ok && req->save) {
            wifi_save_profile(req->ssid, pmk, has_pmk);
        }

        wifi_zero(pmk, sizeof pmk);
        return ok;
    }

    return 0;
}

/* ----------------------------------------------------------- lifecycle & CLI */

void wifi_boot_init(void)
{
    for (usize i = 0; i < ARRAY_LEN(k_wifi_drivers); i++) {
        (void)k_wifi_drivers[i]();
    }

    if (s_ndevs > 0 && !s_worker_started) {
        s_worker_started = 1;
        s_need_autoconnect = 1;
        (void)thread_create("wifi", wifi_worker_thread, NULL, NULL, as_kernel(), 1);
    }
}

void wifi_kexec_quiesce(void)
{
    for (int i = 0; i < s_ndevs; i++) {
        WifiDev *w = s_devs[i];
        if (w->state >= WIFI_STATE_AUTH && w->has_bss && w->hw_up) {
            (void)wifi_send_deauth(w, WLAN_REASON_DEAUTH_LEAVING);
            udelay(15000);
        }

        w->netdev.link = 0;
        w->has_bss = 0;
        wifi_clear_keys(w, 1);
        wifi_flush_rx_ring(w);

        if (w->ops && w->ops->hw_kexec_quiesce) {
            w->ops->hw_kexec_quiesce(w->hw_ctx);
        }

        w->hw_up = 0;
        w->state = WIFI_STATE_DOWN;
    }
}

int wifi_cmd_reads_only(const char *arg)
{
    while (arg && (*arg == ' ' || *arg == '\t')) {
        arg++;
    }

    if (!arg || !*arg) {
        return 1;
    }

    return kstricmp(arg, "status") == 0 || kstricmp(arg, "info") == 0 ||
           kstricmp(arg, "diag") == 0 || kstricmp(arg, "list") == 0;
}

static void wifi_print_status(WifiDev *w)
{
    char macs[18];
    fmt_mac(macs, w->netdev.mac);
    kprintf("  %s: %s at %s  MAC %s  state=%s\n", w->netdev.name, w->netdev.model, w->netdev.loc,
            macs, state_name(w->state));

    if (w->has_bss) {
        char bs[18];
        fmt_mac(bs, w->bss.bssid);
        kprintf("    SSID=\"%s\" BSSID=%s ch=%u (%u MHz) rssi=%d dBm sec=%s aid=%u\n", w->bss.ssid,
                bs, w->bss.channel, w->bss.freq, (int)w->bss.rssi, sec_name(w->bss.sec), w->aid);
    }

    kprintf(
        "    mgmt rx=%llu tx=%llu  data rx=%llu tx=%llu  eapol rx=%llu tx=%llu  crypto_err=%llu\n",
        w->mgmt_rx, w->mgmt_tx, w->data_rx, w->data_tx, w->eapol_rx, w->eapol_tx, w->crypto_err);
}

static void wifi_print_scans(WifiDev *w)
{
    kprintf("  %-32s  %-17s  %3s  %5s  %4s  %s\n", "SSID", "BSSID", "CH", "FREQ", "RSSI", "SEC");
    int shown = 0;
    for (int i = 0; i < WIFI_MAX_SCAN; i++) {
        const WifiScanEntry *e = &w->scans[i];
        if (!e->used) {
            continue;
        }

        char bs[18];
        fmt_mac(bs, e->bssid);
        kprintf("  %-32s  %s  %3u  %5u  %4d  %s\n", e->ssid_len ? e->ssid : "<hidden>", bs,
                e->channel, e->freq, (int)e->rssi, sec_name(e->sec));
        shown++;
    }
    kprintf("  (%d access point(s))\n", shown);
}

static const char *next_arg_tok(const char *p, char *out, usize cap)
{
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    if (!*p) {
        out[0] = 0;
        return p;
    }

    usize n = 0;

    if (*p == '"') {
        p++;
        while (*p && *p != '"' && n + 1 < cap) {
            out[n++] = *p++;
        }

        if (*p == '"') {
            p++;
        }
    } else {
        while (*p && *p != ' ' && *p != '\t' && n + 1 < cap) {
            out[n++] = *p++;
        }
    }

    out[n] = 0;
    return p;
}

void wifi_cmd(const char *arg)
{
    char sub[32];
    const char *rest = next_arg_tok(arg ? arg : "", sub, sizeof sub);

    if (kstricmp(sub, "test") == 0) {
        wifi_selftest();
        return;
    }

    if (s_ndevs == 0) {
        kprintf("wifi: no supported Wi-Fi adapter detected\n");
        return;
    }

    WifiDev *w = s_devs[0];

    if (!sub[0] || kstricmp(sub, "status") == 0 || kstricmp(sub, "info") == 0) {
        for (int i = 0; i < s_ndevs; i++) {
            wifi_print_status(s_devs[i]);
        }
        return;
    }

    if (kstricmp(sub, "list") == 0) {
        wifi_print_scans(w);
        return;
    }

    if (kstricmp(sub, "diag") == 0) {
        wifi_print_status(w);

        if (w->ops && w->ops->hw_diag) {
            w->ops->hw_diag(w->hw_ctx);
        }

        return;
    }

    if (kstricmp(sub, "scan") == 0) {
        if (w->busy) {
            kprintf("wifi: adapter busy\n");
            return;
        }

        w->busy = 1;
        int ok = wifi_do_scan(w, NULL, 0, 6000u);
        w->busy = 0;

        if (!ok) {
            kprintf("wifi: scan failed\n");
            return;
        }

        wifi_print_scans(w);
        return;
    }

    if (kstricmp(sub, "disconnect") == 0) {
        if (w->busy) {
            kprintf("wifi: adapter busy\n");
            return;
        }

        w->busy = 1;
        wifi_do_disconnect(w);
        w->busy = 0;
        kprintf("wifi: disconnected\n");
        return;
    }

    if (kstricmp(sub, "connect") == 0) {
        char ssid[WIFI_MAX_SSID + 1], pass[80], opt[16];
        rest = next_arg_tok(rest, ssid, sizeof ssid);
        rest = next_arg_tok(rest, pass, sizeof pass);
        rest = next_arg_tok(rest, opt, sizeof opt);

        if (!ssid[0]) {
            kprintf("usage: wifi connect <ssid> [passphrase] [--nosave]\n");
            return;
        }

        u8 pmk[32];
        int has_pmk = 0;

        if (pass[0]) {
            usize plen = kstrlen(pass);
            if (plen == 64 && parse_hex(pass, pmk, 32)) {
                has_pmk = 1;
            } else if (plen >= 8 && plen <= WIFI_MAX_PASS) {
                kprintf("wifi: deriving WPA2 PMK...\n");
                wifi_pbkdf2_sha1(pass, plen, (const u8 *)ssid, kstrlen(ssid), 4096, pmk);
                has_pmk = 1;
            } else {
                wifi_zero(pass, sizeof pass);
                kprintf("wifi: WPA2 passphrase must be 8..63 chars (or 64-hex PMK)\n");
                return;
            }

            wifi_zero(pass, sizeof pass);
        }

        if (wifi_connect_pmk(w, ssid, (u8)kstrlen(ssid), pmk, has_pmk)) {
            if (kstricmp(opt, "--nosave") != 0) {
                wifi_save_profile(ssid, pmk, has_pmk);
            }
        }

        wifi_zero(pmk, sizeof pmk);
        return;
    }

    kprintf(
        "usage: wifi [status | scan | list | connect <ssid> [pass] | disconnect | diag | test]\n");
}

/* ------------------------------------------- Offline Mock-AP Self-Test Suite */

typedef struct MockApCtx {
    WifiDev *sta;
    u8 bssid[6];
    u8 twin_bssid[6];
    u8 pmk[32];
    u8 anonce[32];
    u8 gtk[16];
    u8 kck[16], kek[16], tk[16];
    u64 ap_pn;
    int got_m2;
    int got_m4;
    int got_enc_data;
} MockApCtx;

static int mock_up(void *ctx)
{
    (void)ctx;
    return 1;
}
static void mock_down(void *ctx) { (void)ctx; }
static int mock_auth_prep(void *ctx, const WifiScanEntry *bss)
{
    (void)ctx;
    (void)bss;
    return 1;
}
static int mock_assoc_done(void *ctx, const WifiScanEntry *bss, u16 aid)
{
    (void)ctx;
    (void)bss;
    (void)aid;
    return 1;
}
static int mock_disconnect(void *ctx)
{
    (void)ctx;
    return 1;
}
static int mock_set_key(void *ctx, const WifiKey *key)
{
    (void)ctx;
    (void)key;
    return 0;
}

static int mock_scan(void *ctx, const char *ssid, u8 ssid_len)
{
    (void)ssid;
    (void)ssid_len;
    MockApCtx *ap = (MockApCtx *)ctx;

    /* Inject a stronger rogue OPEN twin AP ("MockAP" at -30 dBm) to verify C3 rejection! */
    u8 twin[96];
    memset(twin, 0, sizeof twin);
    twin[0] = FC0_TYPE_MGMT | FC0_SUB_BEACON;
    memset(twin + 4, 0xFF, 6);
    memcpy(twin + 10, ap->twin_bssid, 6);
    memcpy(twin + 16, ap->twin_bssid, 6);
    le16_wr(twin + WIFI_MGMT_BCN_INT_OFF, 100);
    le16_wr(twin + WIFI_MGMT_BCN_CAP_OFF,
            WLAN_CAPABILITY_ESS | WLAN_CAPABILITY_SHORT_SLOT_TIME); /* OPEN */
    u32 tn = WIFI_MGMT_BCN_IE_OFF;
    twin[tn++] = IE_SSID;
    twin[tn++] = 6;
    memcpy(twin + tn, "MockAP", 6);
    tn += 6;
    twin[tn++] = IE_DS_PARAM;
    twin[tn++] = 1;
    twin[tn++] = 44;
    wifi_rx_80211(ap->sta, twin, tn, -30, 44, 1200, 0);

    /* Inject genuine WPA2-PSK AP ("MockAP" at -48 dBm, ch 44) */
    u8 bcn[128];
    memset(bcn, 0, sizeof bcn);
    bcn[0] = FC0_TYPE_MGMT | FC0_SUB_BEACON;
    memset(bcn + 4, 0xFF, 6);
    memcpy(bcn + 10, ap->bssid, 6);
    memcpy(bcn + 16, ap->bssid, 6);
    le16_wr(bcn + WIFI_MGMT_BCN_INT_OFF, 100);
    le16_wr(bcn + WIFI_MGMT_BCN_CAP_OFF,
            WLAN_CAPABILITY_ESS | WLAN_CAPABILITY_PRIVACY | WLAN_CAPABILITY_SHORT_SLOT_TIME);
    u32 n = WIFI_MGMT_BCN_IE_OFF;
    bcn[n++] = IE_SSID;
    bcn[n++] = 6;
    memcpy(bcn + n, "MockAP", 6);
    n += 6;
    bcn[n++] = IE_DS_PARAM;
    bcn[n++] = 1;
    bcn[n++] = 44;
    static const u8 rsn[22] = {IE_RSN,
                               20,
                               1,
                               0,
                               WLAN_SUITE_BYTES(WLAN_CIPHER_SUITE_CCMP),
                               1,
                               0,
                               WLAN_SUITE_BYTES(WLAN_CIPHER_SUITE_CCMP),
                               1,
                               0,
                               WLAN_SUITE_BYTES(WLAN_AKM_SUITE_PSK),
                               0,
                               0};
    memcpy(bcn + n, rsn, sizeof rsn);
    n += sizeof rsn;
    wifi_rx_80211(ap->sta, bcn, n, -48, 44, 1234, 0);
    wifi_scan_done(ap->sta);
    return 1;
}

static void mock_ap_send_eapol(MockApCtx *ap, const u8 *ep, u32 ep_len, int encrypt)
{
    u8 hdr[24], frm[320], llc[8 + 200];
    memset(hdr, 0, sizeof hdr);
    hdr[0] = FC0_TYPE_DATA | FC0_SUB_DATA;
    hdr[1] = (u8)(FC1_FROMDS | (encrypt ? FC1_PROTECTED : 0u));
    memcpy(hdr + 4, ap->sta->netdev.mac, 6);
    memcpy(hdr + 10, ap->bssid, 6);
    memcpy(hdr + 16, ap->bssid, 6);
    llc[0] = LLC_SAP_SNAP;
    llc[1] = LLC_SAP_SNAP;
    llc[2] = 0x03;
    llc[3] = 0;
    llc[4] = 0;
    llc[5] = 0;
    llc[6] = (u8)(ETH_TYPE_EAPOL >> 8);
    llc[7] = (u8)(ETH_TYPE_EAPOL & 0xFFu);
    memcpy(llc + 8, ep, ep_len);
    memcpy(frm, hdr, 24);

    if (encrypt) {
        ap->ap_pn++;

        u32 clen = wifi_ccmp_encrypt(ap->tk, ap->ap_pn, 0, hdr, 24, llc, 8u + ep_len, frm + 24,
                                     sizeof(frm) - 24);
        if (clen) {
            wifi_rx_80211(ap->sta, frm, 24u + clen, -48, 44, 2000, 0);
        }
    } else {
        memcpy(frm + 24, llc, 8u + ep_len);
        wifi_rx_80211(ap->sta, frm, 32u + ep_len, -48, 44, 2000, 0);
    }
}

static void mock_ap_build_m3(MockApCtx *ap, u64 replay, u8 out_m3[4 + 95 + 32])
{
    u8 plain_kd[24];
    memset(plain_kd, 0, sizeof plain_kd);
    plain_kd[0] = IE_VENDOR;
    plain_kd[1] = 22;
    plain_kd[2] = 0x00;
    plain_kd[3] = 0x0F;
    plain_kd[4] = 0xAC;
    plain_kd[5] = 0x01;
    plain_kd[6] = 1;
    memcpy(plain_kd + 8, ap->gtk, 16);

    memset(out_m3, 0, 4 + 95 + 32);
    out_m3[0] = 2;
    out_m3[1] = EAPOL_TYPE_KEY;
    be16_wr(out_m3 + 2, 95 + 32);
    out_m3[4] = EAPOL_DESC_RSN;
    be16_wr(out_m3 + 5, 0x13CAu);
    be16_wr(out_m3 + 7, 16);
    be64_wr(out_m3 + 9, replay);
    memcpy(out_m3 + 17, ap->anonce, 32);
    be16_wr(out_m3 + 97, 32);
    wifi_aes_wrap(ap->kek, plain_kd, 24, out_m3 + 99);
    u8 mic[20];
    wifi_hmac_sha1(ap->kck, 16, out_m3, 4 + 95 + 32, mic);
    memcpy(out_m3 + 81, mic, 16);
}

static int mock_tx_80211(void *ctx, const u8 *frame, u32 len, int high_prio, int encrypt_hw)
{
    (void)high_prio;
    (void)encrypt_hw;
    MockApCtx *ap = (MockApCtx *)ctx;
    u8 type = frame[0] & FC0_TYPE_MASK;
    u8 sub = frame[0] & FC0_SUBTYPE_MASK;

    if (type == FC0_TYPE_MGMT && sub == FC0_SUB_AUTH) {
        u8 rsp[30];
        memset(rsp, 0, sizeof rsp);
        rsp[0] = FC0_TYPE_MGMT | FC0_SUB_AUTH;
        memcpy(rsp + 4, ap->sta->netdev.mac, 6);
        memcpy(rsp + 10, ap->bssid, 6);
        memcpy(rsp + 16, ap->bssid, 6);
        le16_wr(rsp + WIFI_MGMT_AUTH_SEQ_OFF, 2);
        wifi_rx_80211(ap->sta, rsp, sizeof rsp, -48, 44, 1500, 0);
        return 1;
    }

    if (type == FC0_TYPE_MGMT && sub == FC0_SUB_ASSOC_REQ) {
        u8 rsp[30];
        memset(rsp, 0, sizeof rsp);
        rsp[0] = FC0_TYPE_MGMT | FC0_SUB_ASSOC_RESP;
        memcpy(rsp + 4, ap->sta->netdev.mac, 6);
        memcpy(rsp + 10, ap->bssid, 6);
        memcpy(rsp + 16, ap->bssid, 6);
        le16_wr(rsp + WIFI_MGMT_ASSOC_AID_OFF, 0xC005u);
        wifi_rx_80211(ap->sta, rsp, sizeof rsp, -48, 44, 1600, 0);

        u8 m1[4 + 95];
        memset(m1, 0, sizeof m1);
        m1[0] = 2;
        m1[1] = EAPOL_TYPE_KEY;
        be16_wr(m1 + 2, 95);
        m1[4] = EAPOL_DESC_RSN;
        be16_wr(m1 + 5, 0x008Au);
        be16_wr(m1 + 7, 16);
        be64_wr(m1 + 9, 1ull);
        memcpy(m1 + 17, ap->anonce, 32);
        mock_ap_send_eapol(ap, m1, sizeof m1, 0);
        return 1;
    }

    if (type == FC0_TYPE_DATA && len >= 32) {
        if ((frame[1] & FC1_PROTECTED) == 0 && frame[30] == 0x88 && frame[31] == 0x8E) {
            const u8 *ep = frame + 32;

            u16 kinfo = be16_rd(ep + 5);
            if ((kinfo & KEYINFO_SECURE) == 0) {
                u8 snonce[32], d[76], ptk[48];
                memcpy(snonce, ep + 17, 32);

                if (memcmp(ap->bssid, ap->sta->netdev.mac, 6) < 0) {
                    memcpy(d, ap->bssid, 6);
                    memcpy(d + 6, ap->sta->netdev.mac, 6);
                } else {
                    memcpy(d, ap->sta->netdev.mac, 6);
                    memcpy(d + 6, ap->bssid, 6);
                }

                if (memcmp(ap->anonce, snonce, 32) < 0) {
                    memcpy(d + 12, ap->anonce, 32);
                    memcpy(d + 44, snonce, 32);
                } else {
                    memcpy(d + 12, snonce, 32);
                    memcpy(d + 44, ap->anonce, 32);
                }

                wifi_prf384(ap->pmk, "Pairwise key expansion", d, 76, ptk);
                memcpy(ap->kck, ptk, 16);
                memcpy(ap->kek, ptk + 16, 16);
                memcpy(ap->tk, ptk + 32, 16);
                ap->got_m2 = 1;

                u8 m3[4 + 95 + 32];
                mock_ap_build_m3(ap, 2ull, m3);
                mock_ap_send_eapol(ap, m3, sizeof m3, 0);
            } else {
                ap->got_m4 = 1;
            }

            return 1;
        }

        if ((frame[1] & FC1_PROTECTED) != 0) {
            u8 dec[128];

            u32 dlen = wifi_ccmp_decrypt(ap->tk, frame, 24, frame + 24, len - 24u, dec, sizeof dec,
                                         NULL, NULL);
            if (dlen >= 8 && dec[6] == (u8)(ETH_P_IP >> 8) && dec[7] == (u8)(ETH_P_IP & 0xFFu)) {
                ap->got_enc_data = 1;
                u8 rhdr[24], rfrm[256];
                memset(rhdr, 0, sizeof rhdr);
                rhdr[0] = FC0_TYPE_DATA | FC0_SUB_DATA;
                rhdr[1] = FC1_FROMDS | FC1_PROTECTED;
                memcpy(rhdr + 4, ap->sta->netdev.mac, 6);
                memcpy(rhdr + 10, ap->bssid, 6);
                memcpy(rhdr + 16, ap->bssid, 6);
                memcpy(rfrm, rhdr, 24);
                ap->ap_pn++;

                u32 clen = wifi_ccmp_encrypt(ap->tk, ap->ap_pn, 0, rhdr, 24, dec, dlen, rfrm + 24,
                                             sizeof(rfrm) - 24);
                if (clen) {
                    wifi_rx_80211(ap->sta, rfrm, 24u + clen, -48, 44, 3000, 0);
                }
            }

            return 1;
        }
    }

    return 1;
}

static const WifiOps k_mock_ops = {
    mock_up,         mock_down,    mock_scan,     mock_auth_prep, mock_assoc_done,
    mock_disconnect, mock_set_key, mock_tx_80211, NULL,           NULL};

void wifi_selftest(void)
{
    int pass = 0, fail = 0;
    u64 free0 = mm_free_pages();
    kprintf("wifitest: starting vendor-neutral Wi-Fi & WPA2-PSK self-test...\n");

    if (wifi_crypto_selftest()) {
        kprintf("  [PASS] crypto vectors (SHA-1, HMAC, PBKDF2, AES-128, KeyWrap, CCMP)\n");
        pass++;
    } else {
        kprintf("  [FAIL] crypto vectors\n");
        fail++;
    }

    u64 wpages = (sizeof(WifiDev) + PAGE_SIZE - 1) / PAGE_SIZE;
    WifiDev *w = (WifiDev *)pages_alloc(wpages, 0);
    MockApCtx ap;
    memset(&ap, 0, sizeof ap);

    if (!w) {
        kprintf("  [FAIL] OOM allocating test WifiDev\n");
        fail++;
    } else {
        memset(w, 0, sizeof *w);
        u8 sta_mac[6] = {0x02, 0x50, 0x45, 0x54, 0x52, 0x41};
        u8 ap_mac[6] = {0xBA, 0x4B, 0xD8, 0x3F, 0x08, 0x68};
        u8 twin_mac[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01};
        memcpy(w->netdev.mac, sta_mac, 6);
        kstrlcpy(w->netdev.name, "wlanT", sizeof w->netdev.name);
        w->ops = &k_mock_ops;
        w->hw_ctx = &ap;
        ap.sta = w;
        memcpy(ap.bssid, ap_mac, 6);
        memcpy(ap.twin_bssid, twin_mac, 6);
        for (int i = 0; i < 32; i++) {
            ap.anonce[i] = (u8)(0xA0 + i);
        }
        for (int i = 0; i < 16; i++) {
            ap.gtk[i] = (u8)(0x50 + i);
        }
        wifi_pbkdf2_sha1("testpassphrase", 14, (const u8 *)"MockAP", 6, 4096, ap.pmk);

        /* Test 1: Open twin rejected (C3), WPA2-PSK 4-way handshake + GTK succeeds */
        int ok = wifi_connect_pmk(w, "MockAP", 6, ap.pmk, 1);
        if (ok && ap.got_m2 && ap.got_m4 && w->state == WIFI_STATE_CONNECTED &&
            memcmp(w->bss.bssid, ap_mac, 6) == 0 && w->aid == 5 && w->ptk_valid &&
            w->gtk_valid[1] && wifi_ct_eq(w->gtk[1], ap.gtk, 16)) {
            kprintf("  [PASS] 802.11 scan/auth/assoc + open-twin rejection + WPA2 4-way + GTK\n");
            pass++;
        } else {
            kprintf("  [FAIL] 4-way handshake (ok=%d m2=%d m4=%d st=%d)\n", ok, ap.got_m2,
                    ap.got_m4, w->state);
            fail++;
        }

        /* Test 2: Encrypted Ethernet II TX/RX round-trip */
        u8 eth[ETH_HDR + 16];
        memcpy(eth + 0, ap_mac, 6);
        memcpy(eth + 6, sta_mac, 6);
        be16_wr(eth + 12, 0x0800u);
        memcpy(eth + 14, "PetraWiFiTest123", 16);
        int sent = wifi_netdev_send(w, eth, sizeof eth);
        u8 rxbuf[64];

        u32 rlen = wifi_netdev_recv(w, rxbuf, sizeof rxbuf);
        if (sent && ap.got_enc_data && rlen == sizeof eth &&
            memcmp(rxbuf + 14, "PetraWiFiTest123", 16) == 0) {
            kprintf("  [PASS] CCMP-encrypted Ethernet II TX/RX round-trip\n");
            pass++;
        } else {
            kprintf("  [FAIL] CCMP data round-trip (sent=%d ap=%d rlen=%u)\n", sent,
                    ap.got_enc_data, rlen);
            fail++;
        }

        /* Test 3: Negative security checks (KRACK, unauth M1, plaintext data, forged M3 in IDLE) */
        u64 pn_before = w->ptk_tx_pn;
        u8 m3_dup[4 + 95 + 32];
        mock_ap_build_m3(&ap, 3ull, m3_dup);
        mock_ap_send_eapol(&ap, m3_dup, sizeof m3_dup, 1);
        wifi_process_deferred(w);
        /* M4 reply to retransmitted M3 is encrypted under live PTK (H4) without resetting PN (C2).
         */
        int krack_ok = (pn_before > 0 && w->ptk_tx_pn == pn_before + 1ull);

        /* Inject plaintext EAPOL M1 while connected: must NOT touch live keys or replay! */
        u8 bad_m1[4 + 95];
        memset(bad_m1, 0, sizeof bad_m1);
        bad_m1[0] = 2;
        bad_m1[1] = EAPOL_TYPE_KEY;
        be16_wr(bad_m1 + 2, 95);
        bad_m1[4] = EAPOL_DESC_RSN;
        be16_wr(bad_m1 + 5, 0x008Au);
        be64_wr(bad_m1 + 9, 0xFFFFFFFFFFFFFFFFull);
        mock_ap_send_eapol(&ap, bad_m1, sizeof bad_m1, 0);
        int m1_ok = (w->last_replay == 3ull && wifi_ct_eq(w->ptk_tk, ap.tk, 16));

        /* Inject plaintext non-EAPOL data while connected: must be dropped! */
        u8 pfrm[64];
        memset(pfrm, 0, sizeof pfrm);
        pfrm[0] = FC0_TYPE_DATA | FC0_SUB_DATA;
        pfrm[1] = FC1_FROMDS; /* unencrypted */
        memcpy(pfrm + 4, sta_mac, 6);
        memcpy(pfrm + 10, ap_mac, 6);
        memcpy(pfrm + 16, ap_mac, 6);
        pfrm[24] = LLC_SAP_SNAP;
        pfrm[25] = LLC_SAP_SNAP;
        pfrm[26] = 0x03;
        pfrm[30] = (u8)(ETH_P_IP >> 8);
        pfrm[31] = (u8)(ETH_P_IP & 0xFFu);
        u64 rx_before = w->data_rx;
        wifi_rx_80211(w, pfrm, 48, -48, 44, 4000, 0);
        int plain_ok = (w->data_rx == rx_before);

        /* Deauth then forge M3 with zero KCK/ANonce: must stay IDLE and link=0 (C1)! */
        wifi_do_disconnect(w);
        u8 zero_kck[16];
        memset(zero_kck, 0, sizeof zero_kck);
        u8 fake_m3[4 + 95 + 32];
        memset(fake_m3, 0, sizeof fake_m3);
        fake_m3[0] = 2;
        fake_m3[1] = EAPOL_TYPE_KEY;
        be16_wr(fake_m3 + 2, 95 + 32);
        fake_m3[4] = EAPOL_DESC_RSN;
        be16_wr(fake_m3 + 5, 0x13CAu);
        be64_wr(fake_m3 + 9, 99ull);
        be16_wr(fake_m3 + 97, 32);
        u8 mic[20];
        wifi_hmac_sha1(zero_kck, 16, fake_m3, sizeof fake_m3, mic);
        memcpy(fake_m3 + 81, mic, 16);
        mock_ap_send_eapol(&ap, fake_m3, sizeof fake_m3, 0);
        wifi_process_deferred(w);
        int c1_ok = (w->state == WIFI_STATE_IDLE && w->netdev.link == 0 && !w->ptk_valid);

        if (krack_ok && m1_ok && plain_ok && c1_ok) {
            kprintf("  [PASS] security defenses (C1 forged-M3, C2 KRACK, H1 M1-inject, plaintext "
                    "drop)\n");
            pass++;
        } else {
            kprintf("  [FAIL] security defenses (krack=%d m1=%d plain=%d c1=%d)\n", krack_ok, m1_ok,
                    plain_ok, c1_ok);
            fail++;
        }

        pages_free(w, wpages);
    }

    u64 free1 = mm_free_pages();
    if (free0 == free1) {
        kprintf("  [PASS] zero memory leaked (%llu pages)\n", free1);
        pass++;
    } else {
        kprintf("  [FAIL] page leak: before=%llu after=%llu\n", free0, free1);
        fail++;
    }

    kprintf("wifitest: %d passed, %d failed\n", pass, fail);
}
