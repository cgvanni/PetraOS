/* wifi.h -- Vendor-neutral 802.11 STA, WPA2-PSK supplicant, and Wi-Fi driver API.
 *
 * Separation of concerns:
 *   - Shared OS code (kmain.c, kexec.c, win32_audio.c) includes ONLY wifi.h,
 *     never a vendor-specific driver header.
 *   - Hardware drivers (e.g. iwl_ax201.c, future Realtek/MediaTek/USB drivers)
 *     implement WifiOps and register a WifiDev via wifi_register().
 *   - wifi_core.c owns the 802.11 management state machine, RSN/WPA2-PSK
 *     4-way handshake, CCMP software fallback, replay protection, scan table,
 *     saved profiles, kernel worker thread, Settings ABI, and NetDev bridge.
 */
#pragma once
#include "net.h"

#define WIFI_MAX_DEVS      2
#define WIFI_MAX_SSID      32
#define WIFI_MAX_PASS      63
#define WIFI_MAX_SCAN      64
#define WIFI_MAX_FRAME     2346
#define WIFI_MAX_AMSDU     4096
#define WIFI_MAX_CHANS     64
#define WIFI_RX_RING_CAP   64

/* Security modes */
#define WIFI_SEC_OPEN      0
#define WIFI_SEC_WEP       1
#define WIFI_SEC_WPA       2
#define WIFI_SEC_WPA2_PSK  3
#define WIFI_SEC_WPA3_SAE  4
#define WIFI_SEC_UNSUPP    5

/* Cipher suites */
#define WIFI_CIPHER_NONE   0
#define WIFI_CIPHER_CCMP   4

/* Band identifiers */
#define WIFI_BAND_2GHZ     0
#define WIFI_BAND_5GHZ     1

/* Channel flags */
#define WIFI_CHAN_PASSIVE  (1u << 0)
#define WIFI_CHAN_NO_IR    (1u << 1)
#define WIFI_CHAN_RADAR    (1u << 2)

/* Station state machine */
enum WifiState {
    WIFI_STATE_DOWN = 0,
    WIFI_STATE_IDLE,
    WIFI_STATE_SCANNING,
    WIFI_STATE_AUTH,
    WIFI_STATE_ASSOC,
    WIFI_STATE_4WAY,
    WIFI_STATE_CONNECTED,
};

typedef struct WifiChan {
    u16 freq;           /* center frequency in MHz (e.g. 2412, 5220) */
    u8  hw_val;         /* IEEE channel number (e.g. 1..14, 36..165) */
    u8  band;           /* WIFI_BAND_2GHZ or WIFI_BAND_5GHZ */
    u8  flags;          /* WIFI_CHAN_* */
    u8  pad[3];
} WifiChan;

typedef struct WifiScanEntry {
    u8   used;
    u8   ssid_len;
    u8   channel;
    u8   band;
    u8   sec;           /* WIFI_SEC_* */
    u8   has_ht;
    u8   has_vht;
    u8   dtim_period;
    u8   dtim_count;
    i8   rssi;          /* dBm, e.g. -55 */
    u16  freq;
    u16  beacon_int;
    u16  capab;
    u8   bssid[ETH_ALEN];
    u8   rsn_len;
    u8   group_cipher;  /* RSN group cipher suite type (4 = CCMP) */
    u8   mfpr;          /* 1 if AP requires 802.11w PMF */
    char ssid[WIFI_MAX_SSID + 1];
    u8   rsn_ie[64];
    u64  tsf;
    u32  rstamp;
    u32  seen_tick;
} WifiScanEntry;

typedef struct WifiKey {
    u8   key[32];
    u8   len;           /* 16 for CCMP-128 */
    u8   id;            /* 0 for PTK, 1..3 for GTK */
    u8   is_group;      /* 0 = pairwise (PTK), 1 = group (GTK) */
    u8   cipher;        /* WIFI_CIPHER_CCMP */
    u64  pn;            /* initial packet number */
} WifiKey;

struct WifiDev;

/* Hardware driver operations vtable.
 * Calling contract:
 *   - hw_tx_80211 must NOT block and must copy `frame` synchronously before returning.
 *   - hw_diag must be strictly read-only (allowed in remote Dev Mode).
 *   - hw_up / hw_down / hw_scan / hw_auth_prep / hw_assoc_done / hw_disconnect /
 *     hw_set_key run ONLY in thread context (never from wifi_rx_80211 / IRQ context)
 *     and may sleep via sched_sleep(). */
typedef struct WifiOps {
    int  (*hw_up)(void *ctx);
    void (*hw_down)(void *ctx);
    int  (*hw_scan)(void *ctx, const char *ssid, u8 ssid_len);
    int  (*hw_auth_prep)(void *ctx, const WifiScanEntry *bss);
    int  (*hw_assoc_done)(void *ctx, const WifiScanEntry *bss, u16 aid);
    int  (*hw_disconnect)(void *ctx);
    /* Install CCMP key into hardware. Return 1 if HW crypto offload is active
     * for this key (HW inserts CCMP IV/MIC on TX and verifies MIC on RX),
     * 0 to use software CCMP in wifi_core, < 0 on error. */
    int  (*hw_set_key)(void *ctx, const WifiKey *key);
    /* Transmit a complete 802.11 frame (header + payload, without FCS).
     * encrypt_hw=1 means hardware applies the installed CCMP PTK. */
    int  (*hw_tx_80211)(void *ctx, const u8 *frame, u32 len, int high_prio, int encrypt_hw);
    void (*hw_diag)(void *ctx);
    void (*hw_kexec_quiesce)(void *ctx);
} WifiOps;

typedef struct WifiRxBuf {
    u16 len;
    u8  data[ETH_FRAME_MAX];
} WifiRxBuf;

typedef struct WifiDev {
    NetDev        netdev;
    const WifiOps *ops;
    void          *hw_ctx;
    int           hw_up;
    int           registered;
    int           state;            /* enum WifiState */
    int           busy;             /* serializes scan/connect/disconnect */
    int           scan_active;
    u32           scan_gen;
    u16           tx_seq;           /* 12-bit 802.11 sequence counter */
    u16           aid;              /* Association ID (without top 2 bits) */

    /* Supported channels populated by hardware driver (or defaults). */
    WifiChan      chans[WIFI_MAX_CHANS];
    int           nchans;

    /* Scan results table */
    WifiScanEntry scans[WIFI_MAX_SCAN];
    int           nscans;

    /* Current / target connection state */
    WifiScanEntry bss;
    int           has_bss;
    char          target_ssid[WIFI_MAX_SSID + 1];
    u8            target_ssid_len;
    u8            pmk[32];
    int           has_pmk;
    int           want_sec;

    /* Temporary PTK derived from M1 (committed only after M3 MIC passes). */
    u8            tptk_anonce[32];
    u8            tptk_snonce[32];
    u8            tptk_kck[16];
    u8            tptk_kek[16];
    u8            tptk_tk[16];
    int           tptk_valid;

    /* Committed WPA2-PSK keys & per-TID replay tracking */
    u8            kck[16];
    u8            kek[16];
    u8            ptk_tk[16];
    u64           ptk_tx_pn;
    u64           ptk_rx_pn[17];    /* 0..15 = QoS TID, 16 = non-QoS */
    u8            ptk_rx_seen[17];
    int           ptk_valid;
    int           ptk_hw;
    u8            gtk[4][16];
    u64           gtk_rx_pn[4];
    u8            gtk_rx_seen[4];
    u8            gtk_valid[4];
    u8            gtk_hw[4];
    u8            gtk_id;
    u64           last_replay;
    int           replay_valid;
    u8            assoc_rsn_ie[24];
    u8            assoc_rsn_len;

    /* Deferred blocking HW operations queued from IRQ/RX -> worker thread */
    int           pend_assoc;
    u16           pend_aid;
    int           pend_ptk;
    WifiKey       pend_ptk_key;
    int           pend_gtk;
    WifiKey       pend_gtk_key;
    int           pend_disconnect;
    int           pend_connect_done;

    /* Decapsulated Ethernet II frames waiting for net_poll() */
    WifiRxBuf     rx_ring[WIFI_RX_RING_CAP];
    u32           rx_head;
    u32           rx_tail;

    /* Stats */
    u64           mgmt_rx;
    u64           mgmt_tx;
    u64           data_rx;
    u64           data_tx;
    u64           eapol_rx;
    u64           eapol_tx;
    u64           crypto_err;
} WifiDev;

#define WIFI_RX_HWDEC          (1 << 0)  /* HW decrypted & verified CCMP MIC */
#define WIFI_RX_HWDEC_SAME_PN  (1 << 1)  /* HW-deaggregated A-MSDU subframe >0 shares PN */

/* Driver registration and hardware->core callbacks (safe in IRQ context) */
int  wifi_register(WifiDev *dev);
void wifi_rx_80211(WifiDev *dev, const u8 *frame, u32 len, i8 rssi, u8 chan, u32 rstamp, int rx_flags);
void wifi_scan_done(WifiDev *dev);
void wifi_hw_error(WifiDev *dev, const char *reason);

/* Shared OS lifecycle, Settings ABI & shell hooks */
void wifi_boot_init(void);
void wifi_kexec_quiesce(void);
void wifi_cmd(const char *arg);
int  wifi_cmd_reads_only(const char *arg);
void wifi_selftest(void);
void wifi_query_abi(void *out_abi);
int  wifi_control_abi(u32 cmd, const void *arg);

/* Helper: IEEE channel <-> MHz conversion */
u16  wifi_chan_to_freq(u8 chan, u8 band);
u8   wifi_freq_to_chan(u16 freq);
