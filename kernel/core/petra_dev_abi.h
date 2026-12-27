/* petra_dev_abi.h -- Shared ABI for PetraOS audio control and hardware device
 * enumeration (kernel/win32/win32_audio.c <-> apps/programs/settings.c).
 */
#pragma once

#define PETRA_AUDIO_MAX_DEVS   4
#define PETRA_AUDIO_CMD_VOL    1u  /* arg1 = 0..100 */
#define PETRA_AUDIO_CMD_MUTE   2u  /* arg1 = 0/1 */
#define PETRA_AUDIO_CMD_SELECT 3u  /* arg1 = backend id */
#define PETRA_AUDIO_CMD_BEEP   4u  /* arg1 = freq_hz, arg2 = duration_ms */

typedef struct PetraAudioDevAbi {
    int           id;
    unsigned int  kind;       /* 1 = HDA, 2 = USB */
    unsigned int  rate;
    unsigned char channels;
    unsigned char bits;
    unsigned char active;
    unsigned char pad;
    char          name[64];
} PetraAudioDevAbi;

typedef struct PetraAudioStateAbi {
    unsigned int     version;        /* 1 */
    unsigned int     master_vol;     /* 0..100 */
    unsigned int     master_mute;    /* 0/1 */
    int              active_id;      /* -1 if none */
    unsigned int     active_streams;
    unsigned int     ndevs;
    PetraAudioDevAbi devs[PETRA_AUDIO_MAX_DEVS];
} PetraAudioStateAbi;

enum {
    PETRA_DEV_DISPLAY = 1,
    PETRA_DEV_AUDIO   = 2,
    PETRA_DEV_USB     = 3,
    PETRA_DEV_STORAGE = 4,
    PETRA_DEV_NETWORK = 5,
    PETRA_DEV_PCI     = 6,
};

#define PETRA_DEV_FLAG_ACTIVE  1u
#define PETRA_DEV_FLAG_WARN    2u

typedef struct PetraDeviceAbi {
    unsigned int category;    /* PETRA_DEV_* */
    unsigned int flags;       /* PETRA_DEV_FLAG_* */
    char         name[64];
    char         bus_info[32];
    char         detail[80];
    char         status[24];
} PetraDeviceAbi;

#define PETRA_DISP_MAX_RES    12
#define PETRA_DISP_MAX_RATES  8

typedef struct PetraDispResAbi {
    unsigned int width;
    unsigned int height;
} PetraDispResAbi;

typedef struct PetraDisplayStateAbi {
    unsigned int    version;        /* 1 */
    unsigned int    cur_w;
    unsigned int    cur_h;
    unsigned int    cur_hz;
    unsigned int    native_w;
    unsigned int    native_h;
    unsigned int    native_hz;
    unsigned int    gpu_active;     /* 1 = DCN 3.0 GPU backend, 0 = CPU framebuffer */
    unsigned int    nres;
    unsigned int    nrates;
    PetraDispResAbi res[PETRA_DISP_MAX_RES];
    unsigned int    rates[PETRA_DISP_MAX_RATES];
    char            monitor[32];
    char            link_info[48];
} PetraDisplayStateAbi;

#define PETRA_CFG_RELOAD_ENV     1u
#define PETRA_CFG_RELOAD_TASKBAR 2u
#define PETRA_CFG_RELOAD_APPS    4u
#define PETRA_CFG_RELOAD_AUDIO   8u
#define PETRA_CFG_RELOAD_PRIVACY 16u

#define PETRA_NTFS_STATUS_MOUNTED   1u /* W: is currently mounted (read-only) */
#define PETRA_NTFS_STATUS_CANDIDATE 2u /* an NTFS partition was seen on an attached disk */
#define PETRA_NTFS_STATUS_ALWAYS    4u /* mount_windows=1 persisted in ntfs.cfg */

#define PETRA_NTFS_PROMPT_CANCELLED   0u /* user cancelled or closed the prompt */
#define PETRA_NTFS_PROMPT_MOUNTED     1u /* W: is now mounted (read-only) */
#define PETRA_NTFS_PROMPT_NOT_FOUND   2u /* user approved, but no NTFS volume was found */
#define PETRA_NTFS_PROMPT_DENIED      3u /* caller not permitted, busy, or non-GUI */
#define PETRA_NTFS_PROMPT_SAVE_FAILED 4u /* W: mounted for this session, but saving Always failed */

#define PETRA_NTFS_DISABLE_DENIED      0u /* caller not permitted */
#define PETRA_NTFS_DISABLE_OFF         1u /* saved off and W: unmounted */
#define PETRA_NTFS_DISABLE_BUSY        2u /* saved off; open W: handles prevent live unmount */
#define PETRA_NTFS_DISABLE_SAVE_FAILED 3u /* failed to persist off state to disk */

#define PETRA_WIFI_MAX_SCANS      24
#define PETRA_WIFI_CMD_SCAN       1u
#define PETRA_WIFI_CMD_CONNECT    2u /* arg1 = const PetraWifiConnectAbi * */
#define PETRA_WIFI_CMD_DISCONNECT 3u

typedef struct PetraWifiScanAbi {
    char           ssid[33];
    unsigned char  bssid[6];
    unsigned char  channel;
    signed char    rssi;
    unsigned char  sec;          /* 0=OPEN, 1=WEP, 2=WPA, 3=WPA2-PSK, 4=WPA3 */
    unsigned char  connected;
    unsigned char  pad;
    unsigned short freq;
} PetraWifiScanAbi;

typedef struct PetraWifiStateAbi {
    unsigned int     version;    /* 1 */
    unsigned int     present;    /* 1 if a Wi-Fi adapter is registered */
    unsigned int     state;      /* 0=down,1=idle,2=scan,3=auth,4=assoc,5=4way,6=connected */
    unsigned int     scanning;
    char             iface[16];
    char             model[40];
    char             mac[24];
    char             ssid[33];
    unsigned char    bssid[6];
    unsigned char    channel;
    signed char      rssi;
    unsigned char    sec;
    unsigned char    pad[3];
    unsigned int     nscans;
    PetraWifiScanAbi scans[PETRA_WIFI_MAX_SCANS];
} PetraWifiStateAbi;

typedef struct PetraWifiConnectAbi {
    char         ssid[36];
    char         pass[68];
    unsigned int save;
} PetraWifiConnectAbi;
