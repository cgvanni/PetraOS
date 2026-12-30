/* win32_audio.c -- Win32 WASAPI (MMDevice / IAudioClient / IAudioClient3 /
 * IAudioRenderClient / IAudioClock / ISimpleAudioVolume / IPropertyStore /
 * IAudioEndpointVolume) and WinMM (waveOut*) backed by PetraOS kernel audio mixer.
 *
 * Pure integer C (no FPU/SSE instructions in kernel).
 */
#include "win32_int.h"
#include "audio.h"
#include "disk.h"
#include "net.h"
#include "wifi.h"
#include "amdgpu.h"
#include "nvgpu.h"
#include "petra_dev_abi.h"

#define AUDCLNT_E_NOT_INITIALIZED  0x88890001ull
#define AUDCLNT_E_ALREADY_INIT     0x88890002ull
#define AUDCLNT_E_BUFFER_TOO_LARGE 0x88890006ull
#define AUDCLNT_E_UNSUPPORTED_FMT  0x88890008ull
#define AUDCLNT_E_INVALID_SIZE     0x88890009ull
#define AUDCLNT_E_OFFLOAD_ONLY     0x88890024ull

#define AUDCLNT_BUFFERFLAGS_SILENT 0x2u

/* Windows WAVEFORMATEX / WAVEFORMATEXTENSIBLE (1-byte packed per mmreg.h!) */
#define WAVE_FORMAT_PCM        1u
#define WAVE_FORMAT_IEEE_FLOAT 3u
#define WAVE_FORMAT_EXTENSIBLE 0xFFFEu

#pragma pack(push, 1)
typedef struct WfxHeader {
    u16 wFormatTag;
    u16 nChannels;
    u32 nSamplesPerSec;
    u32 nAvgBytesPerSec;
    u16 nBlockAlign;
    u16 wBitsPerSample;
    u16 cbSize;
} WfxHeader;

typedef struct WfxExtensible {
    WfxHeader Format;
    u16 wValidBitsPerSample;
    u32 dwChannelMask;
    u8 SubFormat[16];
} WfxExtensible;
#pragma pack(pop)

typedef char petra_wfx_size_chk[(sizeof(WfxHeader) == 18 && sizeof(WfxExtensible) == 40) ? 1 : -1];

/* Standard GUIDs */
static const u8 K_IID_IUNKNOWN[16] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                      0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
static const u8 K_CLSID_MMDEV_ENUM[16] = {0x95, 0x03, 0xDE, 0xBC, 0x2F, 0xE5, 0x7C, 0x46,
                                          0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E};
static const u8 K_IID_IMMDEV_ENUM[16] = {0xD2, 0x64, 0x56, 0xA9, 0x14, 0x96, 0x35, 0x4F,
                                         0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6};
static const u8 K_IID_IMMDEV_COLL[16] = {0xBE, 0xA1, 0xD7, 0x0B, 0x1A, 0x7A, 0xDB, 0x44,
                                         0x83, 0x97, 0xCC, 0x53, 0x92, 0x38, 0x7B, 0x5E};
static const u8 K_IID_IMMDEVICE[16] = {0x3F, 0x06, 0x66, 0xD6, 0x87, 0x15, 0x43, 0x4E,
                                       0x81, 0xF1, 0xB9, 0x48, 0xE8, 0x07, 0x36, 0x3F};
static const u8 K_IID_IMMENDPOINT[16] = {0x88, 0x97, 0xE0, 0x1B, 0x94, 0x68, 0x89, 0x40,
                                         0x85, 0x86, 0x9A, 0x2A, 0x6C, 0x26, 0x5A, 0xC5};
static const u8 K_IID_IPROPSTORE[16] = {0xEB, 0x8E, 0x6D, 0x88, 0xF2, 0x8C, 0x46, 0x44,
                                        0x8D, 0x02, 0xCD, 0xBA, 0x1D, 0xBD, 0xCF, 0x99};
static const u8 K_IID_IAUDIOCLIENT[16] = {0x4C, 0xAD, 0xB9, 0x1C, 0xFA, 0xDB, 0x32, 0x4C,
                                          0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2};
static const u8 K_IID_IAUDIOCLIENT2[16] = {0xCD, 0x78, 0x67, 0x72, 0x0A, 0xF6, 0xDA, 0x4E,
                                           0x82, 0xDE, 0xE4, 0x76, 0x10, 0xCD, 0x78, 0xAA};
static const u8 K_IID_IAUDIOCLIENT3[16] = {0x07, 0xEE, 0xD4, 0x7E, 0x67, 0x8E, 0xD4, 0x4C,
                                           0x8C, 0x1A, 0x2B, 0x7A, 0x59, 0x87, 0xAD, 0x42};
static const u8 K_IID_IRENDERCLIENT[16] = {0xFC, 0xAC, 0x94, 0xF2, 0x46, 0x31, 0x83, 0x44,
                                           0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2};
static const u8 K_IID_IAUDIOCLOCK[16] = {0x4F, 0x31, 0x63, 0xCD, 0xBA, 0x3F, 0x1B, 0x4A,
                                         0x81, 0x2C, 0xEF, 0x96, 0x35, 0x87, 0x28, 0xE7};
static const u8 K_IID_ISIMPLEVOL[16] = {0x98, 0x54, 0xCE, 0x87, 0xD6, 0x68, 0xE5, 0x44,
                                        0x92, 0x15, 0x6D, 0xA4, 0x7E, 0xF8, 0x83, 0xD8};
static const u8 K_IID_ISTREAMVOL[16] = {0x87, 0x48, 0x01, 0x93, 0x2D, 0x24, 0x68, 0x40,
                                        0x8A, 0x15, 0xCF, 0x5E, 0x93, 0xB9, 0x0F, 0xE3};
static const u8 K_IID_ISESSIONCTL[16] = {0x99, 0xA5, 0xB1, 0xF4, 0x66, 0x72, 0x19, 0x43,
                                         0xA8, 0xCA, 0xE7, 0x0A, 0xCB, 0x11, 0xE8, 0xCD};
static const u8 K_IID_IENDPTVOL[16] = {0x82, 0x2C, 0xDF, 0x5C, 0x1E, 0x84, 0x46, 0x45,
                                       0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A};
static const u8 K_SUBTYPE_PCM[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                     0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
static const u8 K_SUBTYPE_FLOAT[16] = {0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                       0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
/* PKEY_Device_FriendlyName: {A45C254E-DF1C-4EFD-8020-67D146A850E0}, pid=14 */
static const u8 K_PKEY_DEV_FMTID[16] = {0x4E, 0x25, 0x5C, 0xA4, 0x1C, 0xDF, 0xFD, 0x4E,
                                        0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0};
/* PKEY_DeviceInterface_FriendlyName: {026E516E-B814-414B-83CD-856D6FEF4822}, pid=2 */
static const u8 K_PKEY_IF_FMTID[16] = {0x6E, 0x51, 0x6E, 0x02, 0x14, 0xB8, 0x4B, 0x41,
                                       0x83, 0xCD, 0x85, 0x6D, 0x6F, 0xEF, 0x48, 0x22};
/* PKEY_AudioEngine_DeviceFormat: {F19F064D-082C-4E27-BC73-6882A1BB8E4C}, pid=0 */
static const u8 K_PKEY_AE_FMTID[16] = {0x4D, 0x06, 0x9F, 0xF1, 0x2C, 0x08, 0x27, 0x4E,
                                       0xBC, 0x73, 0x68, 0x82, 0xA1, 0xBB, 0x8E, 0x4C};

/* Kernel-side COM object kinds (never stored in or trusted from user memory) */
#define AUD_MAGIC_ENUM   0x4155454Eu /* 'AUEN' */
#define AUD_MAGIC_COLL   0x4155434Fu /* 'AUCO' */
#define AUD_MAGIC_DEV    0x41554456u /* 'AUDV' */
#define AUD_MAGIC_ENDPT  0x41554550u /* 'AUEP' */
#define AUD_MAGIC_PROP   0x41555052u /* 'AUPR' */
#define AUD_MAGIC_CLIENT 0x4155434Cu /* 'AUCL' */
#define AUD_MAGIC_RENDER 0x4155524Eu /* 'AURN' */
#define AUD_MAGIC_CLOCK  0x41554B4Cu /* 'AUKL' */
#define AUD_MAGIC_VOL    0x4155564Cu /* 'AUVL' */
#define AUD_MAGIC_SVOL   0x41555356u /* 'AUSV' */
#define AUD_MAGIC_EPVOL  0x41554556u /* 'AUEV' */
#define AUD_MAGIC_SESS   0x41555343u /* 'AUSC' */

/* User-heap COM stub: holds ONLY the ring-3 vtable and an opaque (idx, gen)
 * token into the kernel-side s_aud_objs[] table. No trusted state lives here. */
typedef struct AudComStub {
    u64 vtbl;
    u32 idx;
    u32 gen;
    u64 slots[24]; /* inline vtable storage (ring-3 builtin thunks) */
} AudComStub;

/* Kernel-side trusted state for every WASAPI COM object */
#define MAX_AUD_OBJS      512
#define MAX_PROC_AUD_OBJS 32

typedef struct AudKernObj {
    int used;
    u32 gen; /* non-zero generation */
    Process *owner;
    u32 magic; /* AUD_MAGIC_* */
    u32 refcnt;
    u64 user_va;    /* user-heap AudComStub VA */
    u32 flag0;      /* collection count (0 or 1) */
    int parent_idx; /* -1 if none; else kernel idx of parent AUD_MAGIC_CLIENT */
    u32 parent_gen; /* generation of parent object */
    /* IAudioClient state (AUD_MAGIC_CLIENT only) */
    int sid; /* kernel audio stream id, -1 before Initialize */
    AudioStreamFmt fmt;
    u32 buf_frames;
    u32 block_align;
    u32 rate;
    u32 locked_frames;
    u64 stage_va; /* user-heap staging buffer for GetBuffer/ReleaseBuffer */
    u64 stage_bytes;
} AudKernObj;

static AudKernObj s_aud_objs[MAX_AUD_OBJS];
static u32 s_aud_gen = 1;
static u64 s_aud_proc_lim_tick = 0;
static u64 s_aud_glob_lim_tick = 0;

static AudKernObj *aud_alloc_obj(u32 magic, u64 *out_va, AudComStub **out_stub)
{
    int proc_cnt = 0;
    int slot = -1;
    for (int i = 0; i < MAX_AUD_OBJS; i++) {
        if (s_aud_objs[i].used) {
            if (s_aud_objs[i].owner == g_proc) {
                proc_cnt++;
            }
        } else if (slot < 0) {
            slot = i;
        }
    }

    if (proc_cnt >= MAX_PROC_AUD_OBJS) {
        if (!s_aud_proc_lim_tick || g_ticks - s_aud_proc_lim_tick >= 5 * HZ) {
            s_aud_proc_lim_tick = g_ticks ? g_ticks : 1;
            kprintf("win32_audio: process %s reached COM object limit (%d/%d)\n",
                    g_proc ? g_proc->name : "?", proc_cnt, MAX_PROC_AUD_OBJS);
        }

        return NULL;
    }

    if (slot < 0) {
        if (!s_aud_glob_lim_tick || g_ticks - s_aud_glob_lim_tick >= 5 * HZ) {
            s_aud_glob_lim_tick = g_ticks ? g_ticks : 1;
            kprintf("win32_audio: global COM object table full (%d/%d)\n", MAX_AUD_OBJS,
                    MAX_AUD_OBJS);
        }

        return NULL;
    }

    u64 mem = heap_alloc(sizeof(AudComStub), HEAP_ZERO_MEMORY);
    if (!mem) {
        return NULL;
    }

    u32 gen = s_aud_gen++;

    if (s_aud_gen == 0) {
        s_aud_gen = 1;
    }

    AudKernObj *ko = &s_aud_objs[slot];
    memset(ko, 0, sizeof *ko);
    ko->used = 1;
    ko->gen = gen;
    ko->owner = g_proc;
    ko->magic = magic;
    ko->refcnt = 1;
    ko->user_va = mem;
    ko->parent_idx = -1;
    ko->sid = -1;

    AudComStub *st = (AudComStub *)mem;
    st->vtbl = (u64)st->slots;
    st->idx = (u32)slot;
    st->gen = gen;
    st->slots[0] = builtin_fn(-1, "_PetraAudQI");
    st->slots[1] = builtin_fn(-1, "_PetraAudAddRef");
    st->slots[2] = builtin_fn(-1, "_PetraAudRelease");

    if (out_va) {
        *out_va = mem;
    }

    if (out_stub) {
        *out_stub = st;
    }

    return ko;
}

static AudKernObj *aud_lookup(u64 va, int *out_idx)
{
    if (!va || !uok(va, 16, 0)) {
        return NULL;
    }

    u32 idx = *(const u32 *)(va + 8);

    u32 gen = *(const u32 *)(va + 12);
    if (idx >= MAX_AUD_OBJS || gen == 0) {
        return NULL;
    }

    AudKernObj *ko = &s_aud_objs[idx];
    if (!ko->used || ko->gen != gen || ko->owner != g_proc || ko->user_va != va) {
        return NULL;
    }

    if (out_idx) {
        *out_idx = (int)idx;
    }

    return ko;
}

static AudKernObj *aud_parent_client(const AudKernObj *sub)
{
    if (!sub) {
        return NULL;
    }

    int pidx = sub->parent_idx;
    if (pidx < 0 || pidx >= MAX_AUD_OBJS) {
        return NULL;
    }

    AudKernObj *par = &s_aud_objs[pidx];
    if (!par->used || par->gen != sub->parent_gen || par->owner != g_proc ||
        par->magic != AUD_MAGIC_CLIENT) {
        return NULL;
    }

    return par;
}

/* ----------------------------------------------------- Helpers */

static void fill_mix_format_ext(WfxExtensible *w)
{
    memset(w, 0, sizeof *w);
    w->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    w->Format.nChannels = 2;
    w->Format.nSamplesPerSec = AUDIO_MIX_RATE;
    w->Format.wBitsPerSample = 32;
    w->Format.nBlockAlign = 8;
    w->Format.nAvgBytesPerSec = AUDIO_MIX_RATE * 8u;
    w->Format.cbSize = sizeof(WfxExtensible) - sizeof(WfxHeader);
    w->wValidBitsPerSample = 32;
    w->dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    memcpy(w->SubFormat, K_SUBTYPE_FLOAT, 16);
}

static int parse_wfx(u64 wfx_va, AudioStreamFmt *out_fmt, u32 *out_block_align)
{
    if (!wfx_va || !uok(wfx_va, sizeof(WfxHeader), 0)) {
        return 0;
    }

    WfxHeader h;
    memcpy(&h, (const void *)wfx_va, sizeof h);

    if (h.nSamplesPerSec < 8000 || h.nSamplesPerSec > 192000) {
        return 0;
    }

    if (h.nChannels == 0 || h.nChannels > 8) {
        return 0;
    }

    u8 is_float = 0;
    u16 valid_bits = h.wBitsPerSample;

    if (h.wFormatTag == WAVE_FORMAT_PCM) {
        is_float = 0;
    } else if (h.wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        is_float = 1;
    } else if (h.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        if (h.cbSize < (int)(sizeof(WfxExtensible) - sizeof(WfxHeader)) ||
            !uok(wfx_va, sizeof(WfxExtensible), 0)) {
            return 0;
        }

        WfxExtensible ext;
        memcpy(&ext, (const void *)wfx_va, sizeof ext);

        if (memcmp(ext.SubFormat, K_SUBTYPE_FLOAT, 16) == 0) {
            is_float = 1;
        } else if (memcmp(ext.SubFormat, K_SUBTYPE_PCM, 16) == 0) {
            is_float = 0;
        } else {
            return 0;
        }

        valid_bits = ext.wValidBitsPerSample;
    } else {
        return 0;
    }

    if (is_float && h.wBitsPerSample != 32) {
        return 0;
    }

    if (!is_float && h.wBitsPerSample != 8 && h.wBitsPerSample != 16 && h.wBitsPerSample != 24 &&
        h.wBitsPerSample != 32) {
        return 0;
    }

    if (valid_bits > h.wBitsPerSample) {
        return 0;
    }

    u32 expected_ba = (u32)h.nChannels * (u32)(h.wBitsPerSample >> 3);
    if (expected_ba == 0 || (u32)h.nBlockAlign != expected_ba) {
        return 0;
    }

    out_fmt->rate = h.nSamplesPerSec;
    out_fmt->channels = h.nChannels;
    out_fmt->bits = h.wBitsPerSample;
    out_fmt->is_float = is_float;

    if (out_block_align) {
        *out_block_align = expected_ba;
    }

    return 1;
}

static u64 alloc_wstr_cotask(const char *ascii)
{
    usize len = kstrlen(ascii);

    u64 mem = heap_alloc((len + 1) * 2u, HEAP_ZERO_MEMORY);
    if (!mem) {
        return 0;
    }

    u16 *w = (u16 *)mem;
    for (usize i = 0; i < len; i++) {
        w[i] = (u16)(u8)ascii[i];
    }
    w[len] = 0;
    return mem;
}

/* Convert integer 0..100 to approximate IEEE-754 float32 bits for 0.0f..1.0f (zero FPU) */
static u32 pct_to_f32_bits(u32 pct)
{
    if (pct == 0) {
        return 0u;
    }

    if (pct >= 100) {
        return 0x3F800000u; /* 1.0f */
    }

    /* val = (pct << 24) / 100 in Q24 */
    u32 q = (u32)(((u64)pct << 24) / 100u);
    int msb = 23;
    while (msb > 0 && !((q >> msb) & 1u)) {
        msb--;
    }
    u32 exp = (u32)(127 - (24 - msb));
    u32 mant = (q << (23 - msb)) & 0x7FFFFFu;
    return (exp << 23) | mant;
}

/* Precomputed IEEE-754 float32 bit patterns for 20*log10(v/100) in [-96.0f, 0.0f] dB (zero FPU) */
static const u32 k_pct_to_db_f32[101] = {
    0xC2C00000u, 0xC2200000u, 0xC207EAE8u, 0xC1F3A91Du, 0xC1DFAB9Fu, 0xC1D02A30u, 0xC1C37EEDu,
    0xC1B8C8C9u, 0xC1AF816Fu, 0xC1A7523Au, 0xC1A00000u, 0xC199608Eu, 0xC19354BCu, 0xC18DC4E1u,
    0xC1889E98u, 0xC183D34Du, 0xC17EAE7Eu, 0xC17641A0u, 0xC16E5014u, 0xC166CC81u, 0xC15FAB9Fu,
    0xC158E3CCu, 0xC1526CBCu, 0xC14C3F41u, 0xC1465518u, 0xC140A8C1u, 0xC13B3562u, 0xC135F6AEu,
    0xC130E8D0u, 0xC12C085Bu, 0xC127523Au, 0xC122C3A6u, 0xC11E5A1Du, 0xC11A1357u, 0xC115ED3Fu,
    0xC111E5F2u, 0xC10DFBB3u, 0xC10A2CEAu, 0xC1067821u, 0xC102DBFDu, 0xC0FEAE7Eu, 0xC0F7D17Eu,
    0xC0F11ED6u, 0xC0EA9487u, 0xC0E430B7u, 0xC0DDF1A9u, 0xC0D7D5C2u, 0xC0D1DB7Du, 0xC0CC0170u,
    0xC0C64646u, 0xC0C0A8C1u, 0xC0BB27B4u, 0xC0B5C203u, 0xC0B076A4u, 0xC0AB449Bu, 0xC0A62AFAu,
    0xC0A128E0u, 0xC09C3D77u, 0xC09767F5u, 0xC092A79Bu, 0xC08DFBB3u, 0xC089638Fu, 0xC084DE8Cu,
    0xC0806C0Bu, 0xC07816F2u, 0xC06F788Du, 0xC066FBD8u, 0xC05E9FCFu, 0xC056637Bu, 0xC04E45EEu,
    0xC0464646u, 0xC03E63AAu, 0xC0369D4Au, 0xC02EF25Du, 0xC0276226u, 0xC01FEBEDu, 0xC0188F01u,
    0xC0114AB8u, 0xC00A1E71u, 0xC003098Eu, 0xBFF816F2u, 0xBFEA4742u, 0xBFDCA2F4u, 0xBFCF28FBu,
    0xBFC1D854u, 0xBFB4B003u, 0xBFA7AF18u, 0xBF9AD4AAu, 0xBF8E1FD6u, 0xBF818FC4u, 0xBF6A4742u,
    0xBF51B544u, 0xBF396805u, 0xBF215E08u, 0xBF0995DCu, 0xBEE41C3Bu, 0xBEB58AE6u, 0xBE87751Bu,
    0xBE33B0A2u, 0xBDB2C84Du, 0x00000000u,
};

static u32 pct_to_db_f32_bits(u32 pct)
{
    if (pct > 100u) {
        pct = 100u;
    }

    return k_pct_to_db_f32[pct];
}

/* ----------------------------------------------------- Generic IUnknown */

static u64 aud_create_device(void);
static u64 aud_create_endpoint(void);

u64 aud_qi(u64 *a)
{
    if (!a[1] || !uok(a[1], 16, 0) || !a[2] || !uok(a[2], 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)a[2] = 0;

    AudKernObj *ko = aud_lookup(a[0], NULL);
    if (!ko) {
        return E_INVALIDARG;
    }

    u8 iid[16];
    memcpy(iid, (const void *)a[1], 16);
    u32 magic = ko->magic;

    int match_self = (memcmp(iid, K_IID_IUNKNOWN, 16) == 0);
    if (!match_self) {
        if (magic == AUD_MAGIC_ENUM && memcmp(iid, K_IID_IMMDEV_ENUM, 16) == 0) {
            match_self = 1;
        } else if (magic == AUD_MAGIC_COLL && memcmp(iid, K_IID_IMMDEV_COLL, 16) == 0) {
            match_self = 1;
        } else if (magic == AUD_MAGIC_DEV && memcmp(iid, K_IID_IMMDEVICE, 16) == 0) {
            match_self = 1;
        } else if (magic == AUD_MAGIC_ENDPT && memcmp(iid, K_IID_IMMENDPOINT, 16) == 0) {
            match_self = 1;
        } else if (magic == AUD_MAGIC_PROP && memcmp(iid, K_IID_IPROPSTORE, 16) == 0) {
            match_self = 1;
        } else if (magic == AUD_MAGIC_CLIENT && (memcmp(iid, K_IID_IAUDIOCLIENT, 16) == 0 ||
                                                 memcmp(iid, K_IID_IAUDIOCLIENT2, 16) == 0 ||
                                                 memcmp(iid, K_IID_IAUDIOCLIENT3, 16) == 0)) {
            match_self = 1;
        } else if (magic == AUD_MAGIC_RENDER && memcmp(iid, K_IID_IRENDERCLIENT, 16) == 0) {
            match_self = 1;
        } else if (magic == AUD_MAGIC_CLOCK && memcmp(iid, K_IID_IAUDIOCLOCK, 16) == 0) {
            match_self = 1;
        } else if (magic == AUD_MAGIC_VOL && memcmp(iid, K_IID_ISIMPLEVOL, 16) == 0) {
            match_self = 1;
        } else if (magic == AUD_MAGIC_SESS && memcmp(iid, K_IID_ISESSIONCTL, 16) == 0) {
            match_self = 1;
        } else if (magic == AUD_MAGIC_SVOL && memcmp(iid, K_IID_ISTREAMVOL, 16) == 0) {
            match_self = 1;
        } else if (magic == AUD_MAGIC_EPVOL && memcmp(iid, K_IID_IENDPTVOL, 16) == 0) {
            match_self = 1;
        }
    }

    if (match_self) {
        if (ko->refcnt < 0xFFFFFFFFu) {
            ko->refcnt++;
        }

        *(u64 *)a[2] = a[0];
        return 0;
    }

    if (magic == AUD_MAGIC_DEV && memcmp(iid, K_IID_IMMENDPOINT, 16) == 0) {
        u64 ep = aud_create_endpoint();
        if (!ep) {
            return E_OUTOFMEMORY;
        }

        *(u64 *)a[2] = ep;
        return 0;
    }

    if (magic == AUD_MAGIC_ENDPT && memcmp(iid, K_IID_IMMDEVICE, 16) == 0) {
        u64 dev = aud_create_device();
        if (!dev) {
            return E_OUTOFMEMORY;
        }

        *(u64 *)a[2] = dev;
        return 0;
    }

    return E_NOINTERFACE;
}

u64 aud_addref(u64 *a)
{
    AudKernObj *ko = aud_lookup(a[0], NULL);
    if (!ko) {
        return 1;
    }

    if (ko->refcnt < 0xFFFFFFFFu) {
        ko->refcnt++;
    }

    return ko->refcnt;
}

static void aud_release_idx(int idx, int depth)
{
    if (depth > 1 || idx < 0 || idx >= MAX_AUD_OBJS) {
        return;
    }

    AudKernObj *ko = &s_aud_objs[idx];
    if (!ko->used || ko->owner != g_proc) {
        return;
    }

    if (ko->refcnt > 1) {
        ko->refcnt--;
        return;
    }

    u32 magic = ko->magic;
    u64 user_va = ko->user_va;
    int sid = ko->sid;
    u64 stage_va = ko->stage_va;
    int pidx = ko->parent_idx;
    u32 pgen = ko->parent_gen;
    Process *own = ko->owner;

    /* Clear kernel slot first so cycles or re-entry are impossible */
    memset(ko, 0, sizeof *ko);
    ko->parent_idx = -1;
    ko->sid = -1;

    if (magic == AUD_MAGIC_CLIENT) {
        if (sid >= 0) {
            audio_stream_close(own, sid);
        }

        if (stage_va) {
            heap_free(stage_va);
        }
    }

    if (user_va) {
        heap_free(user_va);
    }

    /* Follow parent ONLY via kernel parent_idx with strict depth bound of 1 */
    if (depth == 0 && pidx >= 0 && pidx < MAX_AUD_OBJS && pidx != idx) {
        AudKernObj *par = &s_aud_objs[pidx];
        if (par->used && par->gen == pgen && par->owner == own && par->magic == AUD_MAGIC_CLIENT) {
            aud_release_idx(pidx, depth + 1);
        }
    }
}

u64 aud_release(u64 *a)
{
    int idx = -1;

    AudKernObj *ko = aud_lookup(a[0], &idx);
    if (!ko) {
        return 0;
    }

    if (ko->refcnt > 1) {
        return --ko->refcnt;
    }

    aud_release_idx(idx, 0);
    return 0;
}

/* ----------------------------------------------------- Object Constructors */

static u64 aud_create_propstore(void)
{
    u64 mem = 0;

    AudComStub *o = NULL;
    if (!aud_alloc_obj(AUD_MAGIC_PROP, &mem, &o)) {
        return 0;
    }

    u64 f_ok = builtin_fn(-1, "_PetraMmOk");
    u64 f_ni = builtin_fn(-1, "_PetraShNotImpl");
    o->slots[3] = builtin_fn(-1, "_PetraAudPropCount");
    o->slots[4] = f_ni;
    o->slots[5] = builtin_fn(-1, "_PetraAudPropGet");
    o->slots[6] = f_ok;
    o->slots[7] = f_ok;
    return mem;
}

static u64 aud_create_client(void)
{
    u64 mem = 0;

    AudComStub *cl = NULL;
    if (!aud_alloc_obj(AUD_MAGIC_CLIENT, &mem, &cl)) {
        return 0;
    }

    u64 f_ok = builtin_fn(-1, "_PetraMmOk");
    cl->slots[3] = builtin_fn(-1, "_PetraAcInit");
    cl->slots[4] = builtin_fn(-1, "_PetraAcGetBufSz");
    cl->slots[5] = builtin_fn(-1, "_PetraAcGetLat");
    cl->slots[6] = builtin_fn(-1, "_PetraAcGetPad");
    cl->slots[7] = builtin_fn(-1, "_PetraAcIsFmtSup");
    cl->slots[8] = builtin_fn(-1, "_PetraAcGetMixFmt");
    cl->slots[9] = builtin_fn(-1, "_PetraAcGetPeriod");
    cl->slots[10] = builtin_fn(-1, "_PetraAcStart");
    cl->slots[11] = builtin_fn(-1, "_PetraAcStop");
    cl->slots[12] = builtin_fn(-1, "_PetraAcReset");
    cl->slots[13] = builtin_fn(-1, "_PetraAcSetEvent");
    cl->slots[14] = builtin_fn(-1, "_PetraAcGetSvc");
    /* IAudioClient2 */
    cl->slots[15] = builtin_fn(-1, "_PetraAcOffload");
    cl->slots[16] = f_ok; /* SetClientProperties */
    cl->slots[17] = builtin_fn(-1, "_PetraAcBufLim");
    /* IAudioClient3 */
    cl->slots[18] = builtin_fn(-1, "_PetraAcShPeriod");
    cl->slots[19] = builtin_fn(-1, "_PetraAcCurShPer");
    cl->slots[20] = builtin_fn(-1, "_PetraAcInitSh");
    return mem;
}

static u64 aud_create_epvol(void)
{
    u64 mem = 0;

    AudComStub *o = NULL;
    if (!aud_alloc_obj(AUD_MAGIC_EPVOL, &mem, &o)) {
        return 0;
    }

    u64 f_ok = builtin_fn(-1, "_PetraMmOk");
    o->slots[3] = f_ok; /* RegisterControlChangeNotify */
    o->slots[4] = f_ok; /* UnregisterControlChangeNotify */
    o->slots[5] = builtin_fn(-1, "_PetraAudChCnt");
    o->slots[6] = f_ok; /* SetMasterVolumeLevel */
    o->slots[7] = f_ok; /* SetMasterVolumeLevelScalar */
    o->slots[8] = builtin_fn(
        -1, "_PetraAudDevState"); /* GetMasterVolumeLevel (dB, dispatched on AUD_MAGIC_EPVOL) */
    o->slots[9] = builtin_fn(-1, "_PetraAudGetVolF"); /* GetMasterVolumeLevelScalar (0..1) */
    o->slots[10] = f_ok;                              /* SetChannelVolumeLevel */
    o->slots[11] = f_ok;                              /* SetChannelVolumeLevelScalar */
    o->slots[12] = builtin_fn(
        -1, "_PetraAudCollItem"); /* GetChannelVolumeLevel (dB, dispatched on AUD_MAGIC_EPVOL) */
    o->slots[13] = builtin_fn(-1, "_PetraAudGetChVol"); /* GetChannelVolumeLevelScalar (0..1) */
    o->slots[14] = builtin_fn(-1, "_PetraAudSetMute");
    o->slots[15] = builtin_fn(-1, "_PetraAudGetMute");
    o->slots[16] = builtin_fn(
        -1, "_PetraAudPropCount"); /* GetVolumeStepInfo (dispatched on AUD_MAGIC_EPVOL) */
    o->slots[17] = f_ok;           /* VolumeStepUp */
    o->slots[18] = f_ok;           /* VolumeStepDown */
    o->slots[19] = builtin_fn(-1, "_PetraAudHwSup"); /* QueryHardwareSupport */
    o->slots[20] =
        builtin_fn(-1, "_PetraAudPropGet"); /* GetVolumeRange (dispatched on AUD_MAGIC_EPVOL) */
    return mem;
}

static u64 aud_create_endpoint(void)
{
    u64 mem = 0;

    AudComStub *o = NULL;
    if (!aud_alloc_obj(AUD_MAGIC_ENDPT, &mem, &o)) {
        return 0;
    }

    o->slots[3] = builtin_fn(-1, "_PetraAudEndptFlow");
    return mem;
}

static u64 aud_create_device(void)
{
    u64 mem = 0;

    AudComStub *o = NULL;
    if (!aud_alloc_obj(AUD_MAGIC_DEV, &mem, &o)) {
        return 0;
    }

    o->slots[3] = builtin_fn(-1, "_PetraAudDevAct");
    o->slots[4] = builtin_fn(-1, "_PetraAudDevProp");
    o->slots[5] = builtin_fn(-1, "_PetraAudDevId");
    o->slots[6] = builtin_fn(-1, "_PetraAudDevState");
    return mem;
}

static u64 aud_create_collection(u32 count)
{
    u64 mem = 0;
    AudComStub *o = NULL;

    AudKernObj *ko = aud_alloc_obj(AUD_MAGIC_COLL, &mem, &o);
    if (!ko) {
        return 0;
    }

    ko->flag0 = count;
    o->slots[3] = builtin_fn(-1, "_PetraAudCollCnt");
    o->slots[4] = builtin_fn(-1, "_PetraAudCollItem");
    return mem;
}

/* Called by CoCreateInstance in win32_support.c */
int win32_co_create_audio(const u8 clsid[16], u64 ppv, u64 *out_hr)
{
    if (win32_co_create_xaudio2(clsid, ppv, out_hr)) {
        return 1;
    }

    if (memcmp(clsid, K_CLSID_MMDEV_ENUM, 16) != 0) {
        return 0;
    }

    u64 mem = 0;

    AudComStub *o = NULL;
    if (!aud_alloc_obj(AUD_MAGIC_ENUM, &mem, &o)) {
        *out_hr = E_OUTOFMEMORY;
        return 1;
    }

    u64 f_ok = builtin_fn(-1, "_PetraMmOk");
    o->slots[3] = builtin_fn(-1, "_PetraAudEnum");
    o->slots[4] = builtin_fn(-1, "_PetraAudDefault");
    o->slots[5] = builtin_fn(-1, "_PetraAudGetDev");
    o->slots[6] = f_ok;
    o->slots[7] = f_ok;
    *(u64 *)ppv = mem;
    *out_hr = 0;
    return 1;
}

/* ----------------------------------------------------- IMMDeviceEnumerator / Collection / Device
 */

u64 aud_enum_endpoints(u64 *a) /* (this, flow, mask, &ppDevices) */
{
    if (!a[3] || !uok(a[3], 8, 1)) {
        return E_POINTER;
    }

    u32 flow = (u32)a[1]; /* 0=eRender, 1=eCapture, 2=eAll */
    u32 cnt = ((flow == eRender || flow == eAll) && audio_has_device()) ? 1u : 0u;

    u64 coll = aud_create_collection(cnt);
    if (!coll) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[3] = coll;
    return 0;
}

u64 aud_get_default(u64 *a) /* (this, flow, role, &ppEndpoint) */
{
    if (!a[3] || !uok(a[3], 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)a[3] = 0;

    u32 flow = (u32)a[1];
    if (flow != eRender || !audio_has_device()) {
        return E_NOTFOUND;
    }

    u64 dev = aud_create_device();
    if (!dev) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[3] = dev;
    return 0;
}

u64 aud_get_device(u64 *a) /* (this, pwstrId, &ppDevice) */
{
    if (!a[2] || !uok(a[2], 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)a[2] = 0;

    if (!audio_has_device()) {
        return E_NOTFOUND;
    }

    u64 dev = aud_create_device();
    if (!dev) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[2] = dev;
    return 0;
}

u64 aud_coll_count(u64 *a) /* (this, &pcDevices) */
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    AudKernObj *ko = aud_lookup(a[0], NULL);
    if (!ko || ko->magic != AUD_MAGIC_COLL) {
        return E_INVALIDARG;
    }

    *(u32 *)a[1] = ko->flag0;
    return 0;
}

u64 aud_coll_item(u64 *a) /* (this, nDevice, &ppDevice) */
{
    AudKernObj *ko = aud_lookup(a[0], NULL);
    if (ko && ko->magic == AUD_MAGIC_EPVOL) {
        /* IAudioEndpointVolume::GetChannelVolumeLevel(this, UINT nChannel, float *pfLevelDB) */
        if (!a[2] || !uok(a[2], 4, 1)) {
            return E_POINTER;
        }

        *(u32 *)a[2] = 0x00000000u; /* 0.0f dB */
        return 0;
    }

    if (!a[2] || !uok(a[2], 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)a[2] = 0;

    if (!ko || ko->magic != AUD_MAGIC_COLL) {
        return E_INVALIDARG;
    }

    if ((u32)a[1] >= ko->flag0) {
        return E_INVALIDARG;
    }

    u64 dev = aud_create_device();
    if (!dev) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[2] = dev;
    return 0;
}

u64 aud_dev_activate(u64 *a) /* (this, iid, clsCtx, params, &ppInterface) */
{
    if (!a[1] || !uok(a[1], 16, 0) || !a[4] || !uok(a[4], 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)a[4] = 0;
    u8 iid[16];
    memcpy(iid, (const void *)a[1], 16);

    if (memcmp(iid, K_IID_IAUDIOCLIENT, 16) == 0 || memcmp(iid, K_IID_IAUDIOCLIENT2, 16) == 0 ||
        memcmp(iid, K_IID_IAUDIOCLIENT3, 16) == 0) {
        u64 cl = aud_create_client();
        if (!cl) {
            return E_OUTOFMEMORY;
        }

        *(u64 *)a[4] = cl;
        return 0;
    }

    if (memcmp(iid, K_IID_IENDPTVOL, 16) == 0) {
        u64 ev = aud_create_epvol();
        if (!ev) {
            return E_OUTOFMEMORY;
        }

        *(u64 *)a[4] = ev;
        return 0;
    }

    return E_NOINTERFACE;
}

u64 aud_dev_open_props(u64 *a) /* (this, stgmAccess, &ppProps) */
{
    if (!a[2] || !uok(a[2], 8, 1)) {
        return E_POINTER;
    }

    u64 ps = aud_create_propstore();
    if (!ps) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[2] = ps;
    return 0;
}

u64 aud_dev_get_id(u64 *a) /* (this, &ppstrId) */
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_POINTER;
    }

    u64 s = alloc_wstr_cotask("{0.0.0.00000000}.{petra-audio-0}");
    if (!s) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[1] = s;
    return 0;
}

u64 aud_dev_get_state(u64 *a) /* (this, &pdwState) */
{
    AudKernObj *ko = aud_lookup(a[0], NULL);
    if (ko && ko->magic == AUD_MAGIC_EPVOL) {
        /* IAudioEndpointVolume::GetMasterVolumeLevel(this, float *pfLevelDB) */
        if (!a[1] || !uok(a[1], 4, 1)) {
            return E_POINTER;
        }

        *(u32 *)a[1] = pct_to_db_f32_bits(audio_get_master_vol());
        return 0;
    }

    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    *(u32 *)a[1] = audio_has_device() ? DEVICE_STATE_ACTIVE : DEVICE_STATE_UNPLUGGED;
    return 0;
}

u64 aud_endpt_get_flow(u64 *a) /* IMMEndpoint::GetDataFlow(this, EDataFlow *pDataFlow) */
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    *(u32 *)a[1] = eRender;
    return 0;
}

/* ----------------------------------------------------- IPropertyStore */

u64 aud_prop_count(u64 *a)
{
    AudKernObj *ko = aud_lookup(a[0], NULL);
    if (ko && ko->magic == AUD_MAGIC_EPVOL) {
        /* IAudioEndpointVolume::GetVolumeStepInfo(this, UINT *pnStep, UINT *pnStepCount) */
        if (!a[1] || !uok(a[1], 4, 1) || !a[2] || !uok(a[2], 4, 1)) {
            return E_POINTER;
        }

        *(u32 *)a[1] = audio_get_master_vol();
        *(u32 *)a[2] = 101u; /* steps 0..100 */
        return 0;
    }

    if (!ko || ko->magic != AUD_MAGIC_PROP) {
        return E_INVALIDARG;
    }

    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    *(u32 *)a[1] = 2;
    return 0;
}

u64 aud_prop_get(u64 *a) /* (this, const PROPERTYKEY *key, PROPVARIANT *pv) */
{
    AudKernObj *ko = aud_lookup(a[0], NULL);
    if (ko && ko->magic == AUD_MAGIC_EPVOL) {
        /* IAudioEndpointVolume::GetVolumeRange(this, float *pMin, float *pMax, float *pInc) */
        if (!a[1] || !uok(a[1], 4, 1) || !a[2] || !uok(a[2], 4, 1) || !a[3] || !uok(a[3], 4, 1)) {
            return E_POINTER;
        }

        *(u32 *)a[1] = 0xC2C00000u; /* -96.0f dB */
        *(u32 *)a[2] = 0x00000000u; /*   0.0f dB */
        *(u32 *)a[3] = 0x3F800000u; /*   1.0f dB */
        return 0;
    }

    if (!ko || ko->magic != AUD_MAGIC_PROP) {
        return E_INVALIDARG;
    }

    if (!a[1] || !uok(a[1], sizeof(WinPropertyKey), 0) || !a[2] ||
        !uok(a[2], sizeof(WinPropVariant), 1)) {
        return E_POINTER;
    }

    u8 fmtid[16];
    memcpy(fmtid, (const void *)a[1], 16);
    u32 pid = *(const u32 *)(a[1] + WIN_OFF(WinPropertyKey, pid));
    memset((void *)a[2], 0, sizeof(WinPropVariant));

    if ((memcmp(fmtid, K_PKEY_DEV_FMTID, 16) == 0 &&
         (pid == PKEY_DEV_FRIENDLYNAME_PID || pid == PKEY_DEV_DEVICEDESC_PID)) ||
        (memcmp(fmtid, K_PKEY_IF_FMTID, 16) == 0 && pid == PKEY_DEVIF_FRIENDLYNAME_PID)) {
        AudioBackendInfo bi;
        const char *name = audio_get_active_backend(&bi) ? bi.name : "PetraOS Audio";

        u64 ws = alloc_wstr_cotask(name);
        if (!ws) {
            return E_OUTOFMEMORY;
        }

        *(u16 *)a[2] = VT_LPWSTR;
        *(u64 *)(a[2] + 8) = ws;
        return 0;
    }

    if (memcmp(fmtid, K_PKEY_AE_FMTID, 16) == 0 && pid == PKEY_AUDIOENGINE_DEVICEFORMAT_PID) {
        u64 blob = heap_alloc(sizeof(WfxExtensible), HEAP_ZERO_MEMORY);
        if (!blob) {
            return E_OUTOFMEMORY;
        }

        fill_mix_format_ext((WfxExtensible *)blob);
        *(u16 *)a[2] = VT_BLOB;
        *(u32 *)(a[2] + 8) = (u32)sizeof(WfxExtensible);
        *(u64 *)(a[2] + 16) = blob;
        return 0;
    }

    return S_OK; /* pv->vt == VT_EMPTY */
}

/* ----------------------------------------------------- IAudioClient / IAudioClient3 */

static AudKernObj *ac_obj(u64 va)
{
    AudKernObj *ko = aud_lookup(va, NULL);
    return (ko && ko->magic == AUD_MAGIC_CLIENT) ? ko : NULL;
}

static u64 ac_init_common(AudKernObj *cl, u32 buf_frames, u64 wfx_va)
{
    if (cl->sid >= 0) {
        return AUDCLNT_E_ALREADY_INIT;
    }

    AudioStreamFmt fmt;

    u32 ba = 0;
    if (!parse_wfx(wfx_va, &fmt, &ba)) {
        return AUDCLNT_E_UNSUPPORTED_FMT;
    }

    if (buf_frames == 0) {
        buf_frames = (u32)(((u64)fmt.rate * 40u) / 1000u); /* 40 ms default */
    }

    int sid = audio_stream_open(g_proc, &fmt, buf_frames);
    if (sid < 0) {
        return E_OUTOFMEMORY;
    }

    u32 actual_frames = audio_stream_buf_frames(g_proc, sid);

    u64 stage_bytes = (u64)actual_frames * (u64)ba;
    if (stage_bytes < 4096) {
        stage_bytes = 4096;
    }

    u64 stage_va = heap_alloc(stage_bytes, HEAP_ZERO_MEMORY);
    if (!stage_va) {
        audio_stream_close(g_proc, sid);
        return E_OUTOFMEMORY;
    }

    cl->sid = sid;
    cl->fmt = fmt;
    cl->buf_frames = actual_frames;
    cl->block_align = ba;
    cl->rate = fmt.rate;
    cl->stage_va = stage_va;
    cl->stage_bytes = stage_bytes;
    cl->locked_frames = 0;
    return 0;
}

u64 ac_initialize(u64 *a) /* (this, ShareMode, StreamFlags, hnsBufDur, hnsPer, pFormat, pGuid) */
{
    AudKernObj *cl = ac_obj(a[0]);
    if (!cl) {
        return E_INVALIDARG;
    }

    if ((u32)a[1] != AUDCLNT_SHAREMODE_SHARED) {
        return AUDCLNT_E_UNSUPPORTED_FMT; /* shared mode only */
    }

    AudioStreamFmt fmt;

    u32 ba = 0;
    if (!parse_wfx(a[5], &fmt, &ba)) {
        return AUDCLNT_E_UNSUPPORTED_FMT;
    }

    i64 hns = (i64)a[3];
    u32 frames = hns > 0 ? (u32)(((u64)hns * fmt.rate) / 10000000ull) : 0;
    return ac_init_common(cl, frames, a[5]);
}

u64 ac_init_shared(u64 *a) /* (this, StreamFlags, PeriodInFrames, pFormat, pGuid) */
{
    AudKernObj *cl = ac_obj(a[0]);
    if (!cl) {
        return E_INVALIDARG;
    }

    u32 per = (u32)a[2];
    return ac_init_common(cl, per ? per * 2u : 0, a[3]);
}

u64 ac_get_buf_size(u64 *a)
{
    AudKernObj *cl = ac_obj(a[0]);
    if (!cl) {
        return E_INVALIDARG;
    }

    if (cl->sid < 0) {
        return AUDCLNT_E_NOT_INITIALIZED;
    }

    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    *(u32 *)a[1] = cl->buf_frames;
    return 0;
}

u64 ac_get_latency(u64 *a)
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)a[1] = 100000ull; /* 10 ms */
    return 0;
}

u64 ac_get_padding(u64 *a)
{
    AudKernObj *cl = ac_obj(a[0]);
    if (!cl) {
        return E_INVALIDARG;
    }

    if (cl->sid < 0) {
        return AUDCLNT_E_NOT_INITIALIZED;
    }

    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    *(u32 *)a[1] = audio_stream_padding(g_proc, cl->sid);
    return 0;
}

u64 ac_is_fmt_supported(u64 *a) /* (this, ShareMode, pFormat, ppClosestMatch) */
{
    if (a[3] && uok(a[3], 8, 1)) {
        *(u64 *)a[3] = 0;
    }

    if ((u32)a[1] != AUDCLNT_SHAREMODE_SHARED) {
        return AUDCLNT_E_UNSUPPORTED_FMT; /* shared mode only */
    }

    AudioStreamFmt fmt;

    if (parse_wfx(a[2], &fmt, NULL)) {
        return S_OK;
    }

    if (a[3] && uok(a[3], 8, 1)) {
        u64 mem = heap_alloc(sizeof(WfxExtensible), HEAP_ZERO_MEMORY);
        if (!mem) {
            return E_OUTOFMEMORY;
        }

        fill_mix_format_ext((WfxExtensible *)mem);
        *(u64 *)a[3] = mem;
        return S_FALSE;
    }

    return AUDCLNT_E_UNSUPPORTED_FMT;
}

u64 ac_get_mix_format(u64 *a) /* (this, ppDeviceFormat) */
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_POINTER;
    }

    u64 mem = heap_alloc(sizeof(WfxExtensible), HEAP_ZERO_MEMORY);
    if (!mem) {
        return E_OUTOFMEMORY;
    }

    fill_mix_format_ext((WfxExtensible *)mem);
    *(u64 *)a[1] = mem;
    return 0;
}

u64 ac_get_period(u64 *a) /* (this, phnsDefault, phnsMin) */
{
    if (a[1] && uok(a[1], 8, 1)) {
        *(u64 *)a[1] = 100000ull; /* 10 ms */
    }

    if (a[2] && uok(a[2], 8, 1)) {
        *(u64 *)a[2] = 30000ull; /* 3 ms */
    }

    return 0;
}

u64 ac_start(u64 *a)
{
    AudKernObj *cl = ac_obj(a[0]);
    if (!cl || cl->sid < 0) {
        return AUDCLNT_E_NOT_INITIALIZED;
    }

    audio_stream_start(g_proc, cl->sid);
    return 0;
}

u64 ac_stop(u64 *a)
{
    AudKernObj *cl = ac_obj(a[0]);
    if (!cl || cl->sid < 0) {
        return AUDCLNT_E_NOT_INITIALIZED;
    }

    audio_stream_stop(g_proc, cl->sid);
    return 0;
}

u64 ac_reset(u64 *a)
{
    AudKernObj *cl = ac_obj(a[0]);
    if (!cl || cl->sid < 0) {
        return AUDCLNT_E_NOT_INITIALIZED;
    }

    audio_stream_reset(g_proc, cl->sid);
    return 0;
}

u64 ac_set_event(u64 *a)
{
    AudKernObj *cl = ac_obj(a[0]);
    if (!cl || cl->sid < 0) {
        return AUDCLNT_E_NOT_INITIALIZED;
    }

    audio_stream_set_event(g_proc, cl->sid, a[1]);
    return 0;
}

u64 ac_is_offload_capable(u64 *a)
{
    if (a[2] && uok(a[2], 4, 1)) {
        *(u32 *)a[2] = 0;
    }

    return 0;
}

u64 ac_get_buf_limits(u64 *a) /* (this, pFmt, bEvt, phnsMin, phnsMax) */
{
    (void)a;
    /* Standard Windows software audio engine returns AUDCLNT_E_OFFLOAD_MODE_ONLY */
    return AUDCLNT_E_OFFLOAD_ONLY;
}

u64 ac_get_shared_period(u64 *a) /* (this, pFmt, pDef, pFund, pMin, pMax) */
{
    AudioStreamFmt fmt;
    u32 rate = parse_wfx(a[1], &fmt, NULL) ? fmt.rate : AUDIO_MIX_RATE;
    u32 p10 = rate / 100u; /* 10 ms = 480 frames at 48 kHz */

    if (a[2] && uok(a[2], 4, 1)) {
        *(u32 *)a[2] = p10;
    }

    if (a[3] && uok(a[3], 4, 1)) {
        *(u32 *)a[3] = p10;
    }

    if (a[4] && uok(a[4], 4, 1)) {
        *(u32 *)a[4] = p10;
    }

    if (a[5] && uok(a[5], 4, 1)) {
        *(u32 *)a[5] = p10 * 4u;
    }

    return 0;
}

u64 ac_get_cur_shared_period(u64 *a) /* (this, ppFmt, pCurPeriod) */
{
    if (a[1] && uok(a[1], 8, 1)) {
        u64 mem = heap_alloc(sizeof(WfxExtensible), HEAP_ZERO_MEMORY);
        if (!mem) {
            return E_OUTOFMEMORY;
        }

        fill_mix_format_ext((WfxExtensible *)mem);
        *(u64 *)a[1] = mem;
    }

    if (a[2] && uok(a[2], 4, 1)) {
        *(u32 *)a[2] = AUDIO_PERIOD_FRAMES;
    }

    return 0;
}

u64 ac_get_service(u64 *a) /* (this, riid, &ppv) */
{
    int cl_idx = -1;

    AudKernObj *cl = aud_lookup(a[0], &cl_idx);
    if (!cl || cl->magic != AUD_MAGIC_CLIENT || cl->sid < 0) {
        return AUDCLNT_E_NOT_INITIALIZED;
    }

    if (!a[1] || !uok(a[1], 16, 0) || !a[2] || !uok(a[2], 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)a[2] = 0;

    u8 iid[16];
    memcpy(iid, (const void *)a[1], 16);

    u32 magic = 0;

    if (memcmp(iid, K_IID_IRENDERCLIENT, 16) == 0) {
        magic = AUD_MAGIC_RENDER;
    } else if (memcmp(iid, K_IID_IAUDIOCLOCK, 16) == 0) {
        magic = AUD_MAGIC_CLOCK;
    } else if (memcmp(iid, K_IID_ISIMPLEVOL, 16) == 0) {
        magic = AUD_MAGIC_VOL;
    } else if (memcmp(iid, K_IID_ISTREAMVOL, 16) == 0) {
        magic = AUD_MAGIC_SVOL;
    } else if (memcmp(iid, K_IID_ISESSIONCTL, 16) == 0) {
        magic = AUD_MAGIC_SESS;
    } else {
        return E_NOINTERFACE;
    }

    u64 mem = 0;
    AudComStub *o = NULL;

    AudKernObj *sub = aud_alloc_obj(magic, &mem, &o);
    if (!sub) {
        return E_OUTOFMEMORY;
    }

    sub->parent_idx = cl_idx;
    sub->parent_gen = cl->gen;

    if (cl->refcnt < 0xFFFFFFFFu) {
        cl->refcnt++;
    }

    u64 f_ok = builtin_fn(-1, "_PetraMmOk");

    if (magic == AUD_MAGIC_RENDER) {
        o->slots[3] = builtin_fn(-1, "_PetraArcGetBuf");
        o->slots[4] = builtin_fn(-1, "_PetraArcRelBuf");
    } else if (magic == AUD_MAGIC_CLOCK) {
        o->slots[3] = builtin_fn(-1, "_PetraClkGetFreq");
        o->slots[4] = builtin_fn(-1, "_PetraClkGetPos");
        o->slots[5] = builtin_fn(-1, "_PetraClkGetChar");
    } else if (magic == AUD_MAGIC_VOL) {
        o->slots[3] = f_ok; /* SetMasterVolume (float in XMM1; keep 1.0) */
        o->slots[4] = builtin_fn(-1, "_PetraAudGetVolF");
        o->slots[5] = builtin_fn(-1, "_PetraAudSetMute");
        o->slots[6] = builtin_fn(-1, "_PetraAudGetMute");
    } else if (magic == AUD_MAGIC_SVOL) {
        o->slots[3] = builtin_fn(-1, "_PetraAudChCnt");
        o->slots[4] = f_ok;
        o->slots[5] = builtin_fn(-1, "_PetraAudGetChVol");
        o->slots[6] = f_ok;
        o->slots[7] = builtin_fn(-1, "_PetraAudGetAllV");
    } else { /* AUD_MAGIC_SESS */
        for (int i = 3; i < 12; i++) {
            o->slots[i] = f_ok;
        }
    }

    *(u64 *)a[2] = mem;
    return 0;
}

/* ----------------------------------------------------- IAudioRenderClient / IAudioClock / Volume
 */

u64 arc_get_buffer(u64 *a) /* (this, NumFramesRequested, &ppData) */
{
    if (!a[2] || !uok(a[2], 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)a[2] = 0;

    AudKernObj *sub = aud_lookup(a[0], NULL);
    if (!sub || sub->magic != AUD_MAGIC_RENDER) {
        return E_INVALIDARG;
    }

    AudKernObj *cl = aud_parent_client(sub);
    if (!cl || cl->sid < 0) {
        return AUDCLNT_E_NOT_INITIALIZED;
    }

    u32 req = (u32)a[1];
    u32 pad = audio_stream_padding(g_proc, cl->sid);

    u32 avail = pad < cl->buf_frames ? (cl->buf_frames - pad) : 0;
    if (req > avail) {
        return AUDCLNT_E_BUFFER_TOO_LARGE;
    }

    if (cl->block_align == 0 || (u64)req * (u64)cl->block_align > cl->stage_bytes) {
        return AUDCLNT_E_BUFFER_TOO_LARGE;
    }

    cl->locked_frames = req;
    *(u64 *)a[2] = cl->stage_va;
    return 0;
}

u64 arc_release_buffer(u64 *a) /* (this, NumFramesWritten, dwFlags) */
{
    AudKernObj *sub = aud_lookup(a[0], NULL);
    if (!sub || sub->magic != AUD_MAGIC_RENDER) {
        return E_INVALIDARG;
    }

    AudKernObj *cl = aud_parent_client(sub);
    if (!cl || cl->sid < 0) {
        return AUDCLNT_E_NOT_INITIALIZED;
    }

    u32 written = (u32)a[1];
    u32 flags = (u32)a[2];

    if (written > cl->locked_frames) {
        return AUDCLNT_E_INVALID_SIZE;
    }

    cl->locked_frames = 0;

    if (written == 0) {
        return 0;
    }

    int sid = cl->sid;
    u32 ba = cl->block_align;
    u64 stage_va = cl->stage_va;
    u64 stage_bytes = cl->stage_bytes;

    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
        audio_stream_write(g_proc, sid, NULL, written);
        return 0;
    }

    if (ba == 0 || stage_va == 0) {
        return E_FAIL;
    }

    u64 bytes = (u64)written * (u64)ba;
    if (bytes == 0 || bytes > stage_bytes) {
        return AUDCLNT_E_INVALID_SIZE;
    }

    if (!uok(stage_va, bytes, 0)) {
        return E_FAIL;
    }

    audio_stream_write(g_proc, sid, (const void *)stage_va, written);
    return 0;
}

u64 clk_get_freq(u64 *a)
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_POINTER;
    }

    AudKernObj *sub = aud_lookup(a[0], NULL);
    if (!sub || sub->magic != AUD_MAGIC_CLOCK) {
        return E_INVALIDARG;
    }

    AudKernObj *cl = aud_parent_client(sub);
    *(u64 *)a[1] = cl ? (u64)cl->rate : (u64)AUDIO_MIX_RATE;
    return 0;
}

u64 clk_get_pos(u64 *a)
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_POINTER;
    }

    AudKernObj *sub = aud_lookup(a[0], NULL);
    if (!sub || sub->magic != AUD_MAGIC_CLOCK) {
        return E_INVALIDARG;
    }

    AudKernObj *cl = aud_parent_client(sub);
    *(u64 *)a[1] = (cl && cl->sid >= 0) ? audio_stream_frames_played(g_proc, cl->sid) : 0;

    if (a[2] && uok(a[2], 8, 1)) {
        *(u64 *)a[2] = (g_ticks * 10000000ull) / HZ;
    }

    return 0;
}

u64 clk_get_char(u64 *a)
{
    if (a[1] && uok(a[1], 4, 1)) {
        *(u32 *)a[1] = AUDIOCLOCK_CHARACTERISTIC_FIXED_FREQ;
    }

    return 0;
}

u64 aud_ch_count(u64 *a)
{
    if (a[1] && uok(a[1], 4, 1)) {
        *(u32 *)a[1] = 2u;
    }

    return 0;
}

u64 aud_get_vol_f(u64 *a)
{
    if (a[1] && uok(a[1], 4, 1)) {
        *(u32 *)a[1] = pct_to_f32_bits(audio_get_master_vol());
    }

    return 0;
}

u64 aud_get_ch_vol(u64 *a)
{
    if (a[2] && uok(a[2], 4, 1)) {
        *(u32 *)a[2] = 0x3F800000u; /* 1.0f */
    }

    return 0;
}

u64 aud_get_all_vols(u64 *a)
{
    u32 cnt = (u32)a[1];
    if (cnt > 8) {
        cnt = 8;
    }

    if (a[2] && uok(a[2], cnt * 4u, 1)) {
        for (u32 i = 0; i < cnt; i++) {
            ((u32 *)a[2])[i] = 0x3F800000u;
        }
    }

    return 0;
}

u64 aud_set_mute(u64 *a)
{
    AudKernObj *ko = aud_lookup(a[0], NULL);
    if (!ko) {
        return E_INVALIDARG;
    }

    int m = a[1] ? 1 : 0;

    if (ko->magic == AUD_MAGIC_EPVOL) {
        audio_set_master_mute(m);
    } else if (ko->magic == AUD_MAGIC_VOL) {
        AudKernObj *cl = aud_parent_client(ko);
        if (cl && cl->sid >= 0) {
            u32 vl = 65536u, vr = 65536u;
            audio_stream_get_volume(g_proc, cl->sid, &vl, &vr, NULL);
            audio_stream_set_volume(g_proc, cl->sid, vl, vr, m);
        }
    }

    return 0;
}

u64 aud_get_mute(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    AudKernObj *ko = aud_lookup(a[0], NULL);
    int m = audio_get_master_mute();

    if (ko && ko->magic == AUD_MAGIC_VOL) {
        AudKernObj *cl = aud_parent_client(ko);
        if (cl && cl->sid >= 0) {
            audio_stream_get_volume(g_proc, cl->sid, NULL, NULL, &m);
        }
    }

    *(u32 *)a[1] = m ? 1u : 0u;
    return 0;
}

u64 aud_hw_support(u64 *a)
{
    if (a[1] && uok(a[1], 4, 1)) {
        *(u32 *)a[1] = ENDPOINT_HARDWARE_SUPPORT_VOLUME | ENDPOINT_HARDWARE_SUPPORT_MUTE;
    }

    return 0;
}

/* ----------------------------------------------------- WinMM waveOut* */

#define MMSYSERR_ERROR       1u
#define MMSYSERR_BADDEVICEID 2u
#define MMSYSERR_INVALHANDLE 5u
#define MMSYSERR_NOMEM       7u
#define WAVERR_BADFORMAT     32u

#define CALLBACK_NULL 0x00000000u

#define WHDR_DONE     0x00000001u
#define WHDR_PREPARED 0x00000002u

#define WOM_OPEN  0x3BBu
#define WOM_CLOSE 0x3BCu
#define WOM_DONE  0x3BDu

typedef struct WaveHdr {
    u64 lpData;
    u32 dwBufferLength;
    u32 dwBytesRecorded;
    u64 dwUser;
    u32 dwFlags;
    u32 dwLoops;
    u64 lpNext;
    u64 reserved;
} WaveHdr;

typedef struct WaveHdr32 {
    u32 lpData;
    u32 dwBufferLength;
    u32 dwBytesRecorded;
    u32 dwUser;
    u32 dwFlags;
    u32 dwLoops;
    u32 lpNext;
    u32 reserved;
} WaveHdr32;

typedef struct WaveOutInst {
    int used;
    u32 gen; /* monotonic per-open generation (prevents close+reopen ABA) */
    Process *owner;
    int sid;
    u32 block_align;
    u32 rate;
    u32 cb_type;
    u64 cb_val;
    u64 cb_inst;
    u32 vol_packed; /* low16=L, high16=R */
} WaveOutInst;

#define MAX_WAVEOUT      128
#define MAX_PROC_WAVEOUT 4
static WaveOutInst s_wo[MAX_WAVEOUT];
static u32 s_wo_gen = 1;
static u64 s_wo_proc_lim_tick = 0;
static u64 s_wo_glob_lim_tick = 0;

static WaveOutInst *wo_from_h(u64 h)
{
    if (h < 0x4001u || h >= 0x4001u + MAX_WAVEOUT) {
        return NULL;
    }

    WaveOutInst *w = &s_wo[h - 0x4001u];
    return (w->used && w->owner == g_proc) ? w : NULL;
}

u64 waveOutGetNumDevs(u64 *a)
{
    (void)a;
    return audio_has_device() ? 1u : 0u;
}

u64 waveOutGetDevCapsA(u64 *a) /* (uDeviceID, pwoc, cbwoc) */
{
    if (!audio_has_device()) {
        return MMSYSERR_NODRIVER;
    }

    if (!a[1] || a[2] < sizeof(WinWaveOutCapsA) || !uok(a[1], a[2], 1)) {
        return MMSYSERR_INVALPARAM;
    }

    u8 *p = (u8 *)a[1];
    memset(p, 0, a[2]);
    *(u16 *)(p + 0) = 1;       /* wMid */
    *(u16 *)(p + 2) = 1;       /* wPid */
    *(u32 *)(p + 4) = 0x0100u; /* vDriverVersion */
    AudioBackendInfo bi;
    const char *name = audio_get_active_backend(&bi) ? bi.name : "PetraOS Audio";
    kstrlcpy((char *)(p + 8), name, MAXPNAMELEN);
    *(u32 *)(p + 40) = 0x00000FFFu; /* dwFormats */
    *(u16 *)(p + 44) = 2;           /* wChannels */
    *(u32 *)(p + 48) = WAVECAPS_VOLUME | WAVECAPS_LRVOLUME;
    return MMSYSERR_NOERROR;
}

u64 waveOutGetDevCapsW(u64 *a) /* (uDeviceID, pwoc, cbwoc) */
{
    if (!audio_has_device()) {
        return MMSYSERR_NODRIVER;
    }

    if (!a[1] || a[2] < sizeof(WinWaveOutCapsW) || !uok(a[1], a[2], 1)) {
        return MMSYSERR_INVALPARAM;
    }

    u8 *p = (u8 *)a[1];
    memset(p, 0, a[2]);
    *(u16 *)(p + 0) = 1;
    *(u16 *)(p + 2) = 1;
    *(u32 *)(p + 4) = 0x0100u;
    AudioBackendInfo bi;
    const char *name = audio_get_active_backend(&bi) ? bi.name : "PetraOS Audio";
    u16 *wp = (u16 *)(p + 8);

    usize n = kstrlen(name);
    if (n > MAXPNAMELEN - 1) {
        n = MAXPNAMELEN - 1;
    }

    for (usize i = 0; i < n; i++) {
        wp[i] = (u16)(u8)name[i];
    }
    wp[n] = 0;
    *(u32 *)(p + 72) = 0x00000FFFu;
    *(u16 *)(p + 76) = 2;
    *(u32 *)(p + 80) = WAVECAPS_VOLUME | WAVECAPS_LRVOLUME;
    return MMSYSERR_NOERROR;
}

u64 waveOutOpen(u64 *a) /* (phwo, uDeviceID, pwfx, dwCallback, dwInstance, fdwOpen) */
{
    if (!audio_has_device()) {
        return MMSYSERR_NODRIVER;
    }

    AudioStreamFmt fmt;

    u32 ba = 0;
    if (!parse_wfx(a[2], &fmt, &ba)) {
        return WAVERR_BADFORMAT;
    }

    u32 flags = (u32)a[5];
    if (flags & WAVE_FORMAT_QUERY) {
        return MMSYSERR_NOERROR;
    }

    if (!a[0] || !uok(a[0], 8, 1)) {
        return MMSYSERR_INVALPARAM;
    }

    int proc_wo = 0;
    int idx = -1;
    for (int i = 0; i < MAX_WAVEOUT; i++) {
        if (s_wo[i].used) {
            if (s_wo[i].owner == g_proc) {
                proc_wo++;
            }
        } else if (idx < 0) {
            idx = i;
        }
    }

    if (proc_wo >= MAX_PROC_WAVEOUT) {
        if (!s_wo_proc_lim_tick || g_ticks - s_wo_proc_lim_tick >= 5 * HZ) {
            s_wo_proc_lim_tick = g_ticks ? g_ticks : 1;
            kprintf("win32_audio: process %s reached waveOut limit (%d/%d)\n",
                    g_proc ? g_proc->name : "?", proc_wo, MAX_PROC_WAVEOUT);
        }

        return MMSYSERR_NOMEM;
    }

    if (idx < 0) {
        if (!s_wo_glob_lim_tick || g_ticks - s_wo_glob_lim_tick >= 5 * HZ) {
            s_wo_glob_lim_tick = g_ticks ? g_ticks : 1;
            kprintf("win32_audio: global waveOut table full (%d/%d)\n", MAX_WAVEOUT, MAX_WAVEOUT);
        }

        return MMSYSERR_NOMEM;
    }

    u32 buf_frames = (u32)(((u64)fmt.rate * 200u) / 1000u);

    int sid = audio_stream_open(g_proc, &fmt, buf_frames);
    if (sid < 0) {
        return MMSYSERR_NOMEM;
    }

    audio_stream_start(g_proc, sid);

    u32 gen = s_wo_gen++;

    if (s_wo_gen == 0) {
        s_wo_gen = 1;
    }

    WaveOutInst *w = &s_wo[idx];
    memset(w, 0, sizeof *w);
    w->used = 1;
    w->gen = gen;
    w->owner = g_proc;
    w->sid = sid;
    w->block_align = ba;
    w->rate = fmt.rate;
    w->cb_type = flags & CALLBACK_TYPEMASK;
    w->cb_val = a[3];
    w->cb_inst = a[4];
    w->vol_packed = 0xFFFFFFFFu;

    u64 h = 0x4001u + (u64)idx;
    *(u64 *)a[0] = h;

    if (w->cb_type == CALLBACK_EVENT && w->cb_val) {
        sync_event_set(g_proc, w->cb_val);
    } else if (w->cb_type == CALLBACK_FUNCTION && w->cb_val) {
        user_call(w->cb_val, h, WOM_OPEN, w->cb_inst, 0);
    }

    return MMSYSERR_NOERROR;
}

u64 waveOutClose(u64 *a)
{
    WaveOutInst *w = wo_from_h(a[0]);
    if (!w) {
        return MMSYSERR_INVALHANDLE;
    }

    u32 cb_type = w->cb_type;
    u64 cb_val = w->cb_val, cb_inst = w->cb_inst;
    audio_stream_close(g_proc, w->sid);
    memset(w, 0, sizeof *w);

    if (cb_type == CALLBACK_EVENT && cb_val) {
        sync_event_set(g_proc, cb_val);
    } else if (cb_type == CALLBACK_FUNCTION && cb_val) {
        user_call(cb_val, a[0], WOM_CLOSE, cb_inst, 0);
    }

    return MMSYSERR_NOERROR;
}

u64 waveOutPrepareHeader(u64 *a)
{
    if (!wo_from_h(a[0])) {
        return MMSYSERR_INVALHANDLE;
    }

    if (IS_WOW64) {
        if (!a[1] || a[2] < sizeof(WaveHdr32) || !uok(a[1], sizeof(WaveHdr32), 1)) {
            return MMSYSERR_INVALPARAM;
        }

        WaveHdr32 *wh = (WaveHdr32 *)a[1];
        wh->dwFlags = (wh->dwFlags | WHDR_PREPARED) & ~WHDR_DONE;
        return MMSYSERR_NOERROR;
    }

    if (!a[1] || a[2] < sizeof(WaveHdr) || !uok(a[1], sizeof(WaveHdr), 1)) {
        return MMSYSERR_INVALPARAM;
    }

    WaveHdr *wh = (WaveHdr *)a[1];
    wh->dwFlags = (wh->dwFlags | WHDR_PREPARED) & ~WHDR_DONE;
    return MMSYSERR_NOERROR;
}

u64 waveOutUnprepareHeader(u64 *a)
{
    if (!wo_from_h(a[0])) {
        return MMSYSERR_INVALHANDLE;
    }

    if (IS_WOW64) {
        if (!a[1] || a[2] < sizeof(WaveHdr32) || !uok(a[1], sizeof(WaveHdr32), 1)) {
            return MMSYSERR_INVALPARAM;
        }

        WaveHdr32 *wh = (WaveHdr32 *)a[1];
        wh->dwFlags &= ~WHDR_PREPARED;
        return MMSYSERR_NOERROR;
    }

    if (!a[1] || a[2] < sizeof(WaveHdr) || !uok(a[1], sizeof(WaveHdr), 1)) {
        return MMSYSERR_INVALPARAM;
    }

    WaveHdr *wh = (WaveHdr *)a[1];
    wh->dwFlags &= ~WHDR_PREPARED;
    return MMSYSERR_NOERROR;
}

u64 waveOutWrite(u64 *a)
{
    WaveOutInst *w = wo_from_h(a[0]);
    if (!w) {
        return MMSYSERR_INVALHANDLE;
    }

    /* Snapshot lpData and dwBufferLength ONCE into locals to prevent TOCTOU */
    u64 lp_data = 0;
    u32 bytes = 0;

    if (IS_WOW64) {
        if (!a[1] || a[2] < sizeof(WaveHdr32) || !uok(a[1], sizeof(WaveHdr32), 1)) {
            return MMSYSERR_INVALPARAM;
        }

        WaveHdr32 hdr32;
        memcpy(&hdr32, (const void *)a[1], sizeof hdr32);

        if (hdr32.lpData >= 0x10000u && hdr32.lpData < 0x7FFF0000u) {
            lp_data = WOW64_BASE + (u64)hdr32.lpData;
        }

        bytes = hdr32.dwBufferLength;
    } else {
        if (!a[1] || a[2] < sizeof(WaveHdr) || !uok(a[1], sizeof(WaveHdr), 1)) {
            return MMSYSERR_INVALPARAM;
        }

        WaveHdr hdr;
        memcpy(&hdr, (const void *)a[1], sizeof hdr);
        lp_data = hdr.lpData;
        bytes = hdr.dwBufferLength;
    }

    int orig_sid = w->sid;
    u32 orig_gen = w->gen;
    u32 orig_ba = w->block_align;
    int timed_out = 0;
    int aborted = 0;

    if (bytes > 0) {
        if (!lp_data || orig_ba == 0 || !uok(lp_data, bytes, 0)) {
            return MMSYSERR_INVALPARAM;
        }

        u32 total_frames = bytes / orig_ba;
        u32 done = 0;
        u64 deadline = g_ticks + 5 * HZ;
        while (done < total_frames) {
            if (!g_proc || g_proc->exiting || g_proc->killed) {
                aborted = 1;
                break;
            }

            w = wo_from_h(a[0]);
            if (!w || !w->used || w->sid != orig_sid || w->gen != orig_gen ||
                w->block_align != orig_ba) {
                return MMSYSERR_INVALHANDLE;
            }

            u64 cur_ptr = lp_data + (u64)done * (u64)orig_ba;

            u64 rem_bytes = (u64)(total_frames - done) * (u64)orig_ba;
            if (!uok(cur_ptr, rem_bytes, 0)) {
                aborted = 1;
                break;
            }

            u32 got =
                audio_stream_write(g_proc, orig_sid, (const void *)cur_ptr, total_frames - done);
            done += got;

            if (done < total_frames) {
                if (g_ticks > deadline) {
                    timed_out = 1;
                    break;
                }

                sched_sleep(&s_wo, 1);
            }
        }
    }

    if (!g_proc || g_proc->exiting || g_proc->killed || aborted) {
        return MMSYSERR_ERROR;
    }

    w = wo_from_h(a[0]);
    if (!w || !w->used || w->sid != orig_sid || w->gen != orig_gen || w->block_align != orig_ba) {
        return MMSYSERR_INVALHANDLE;
    }

    if (IS_WOW64) {
        if (uok(a[1], sizeof(WaveHdr32), 1)) {
            ((WaveHdr32 *)a[1])->dwFlags |= WHDR_DONE;
        }
    } else {
        if (uok(a[1], sizeof(WaveHdr), 1)) {
            ((WaveHdr *)a[1])->dwFlags |= WHDR_DONE;
        }
    }

    if (timed_out) {
        return MMSYSERR_ERROR;
    }

    u32 cb_type = w->cb_type;
    u64 cb_val = w->cb_val;
    u64 cb_inst = w->cb_inst;

    if (cb_type == CALLBACK_EVENT && cb_val) {
        sync_event_set(g_proc, cb_val);
    } else if (cb_type == CALLBACK_FUNCTION && cb_val) {
        user_call(cb_val, a[0], WOM_DONE, cb_inst, a[1]);
    }

    return MMSYSERR_NOERROR;
}

u64 waveOutPause(u64 *a)
{
    WaveOutInst *w = wo_from_h(a[0]);
    if (!w) {
        return MMSYSERR_INVALHANDLE;
    }

    audio_stream_stop(g_proc, w->sid);
    return MMSYSERR_NOERROR;
}

u64 waveOutRestart(u64 *a)
{
    WaveOutInst *w = wo_from_h(a[0]);
    if (!w) {
        return MMSYSERR_INVALHANDLE;
    }

    audio_stream_start(g_proc, w->sid);
    return MMSYSERR_NOERROR;
}

u64 waveOutReset(u64 *a)
{
    WaveOutInst *w = wo_from_h(a[0]);
    if (!w) {
        return MMSYSERR_INVALHANDLE;
    }

    audio_stream_reset(g_proc, w->sid);
    return MMSYSERR_NOERROR;
}

u64 waveOutGetPosition(u64 *a) /* (hwo, pmmt, cbmmt) */
{
    WaveOutInst *w = wo_from_h(a[0]);
    if (!w) {
        return MMSYSERR_INVALHANDLE;
    }

    if (!a[1] || a[2] < sizeof(WinMmTime) || !uok(a[1], sizeof(WinMmTime), 1)) {
        return MMSYSERR_INVALPARAM;
    }

    u32 wtype = *(u32 *)a[1];
    u64 frames = audio_stream_frames_played(g_proc, w->sid);

    if (wtype == TIME_SAMPLES) {
        *(u32 *)(a[1] + 4) = (u32)frames;
    } else if (wtype == TIME_MS) {
        *(u32 *)(a[1] + 4) = (u32)((frames * 1000ull) / (w->rate ? w->rate : AUDIO_MIX_RATE));
    } else {
        *(u32 *)(a[1] + 0) = TIME_BYTES;
        *(u32 *)(a[1] + 4) = (u32)(frames * w->block_align);
    }

    return MMSYSERR_NOERROR;
}

u64 waveOutSetVolume(u64 *a)
{
    WaveOutInst *w = wo_from_h(a[0]);
    if (!w) {
        return MMSYSERR_INVALHANDLE;
    }

    u32 v = (u32)a[1];
    w->vol_packed = v;
    audio_stream_set_volume(g_proc, w->sid, (v & 0xFFFFu), (v >> 16), -1);
    return MMSYSERR_NOERROR;
}

u64 waveOutGetVolume(u64 *a)
{
    WaveOutInst *w = wo_from_h(a[0]);
    if (!w) {
        return MMSYSERR_INVALHANDLE;
    }

    if (!a[1] || !uok(a[1], 4, 1)) {
        return MMSYSERR_INVALPARAM;
    }

    *(u32 *)a[1] = w->vol_packed;
    return MMSYSERR_NOERROR;
}

u64 waveOutMessage(u64 *a)
{
    (void)a;
    return MMSYSERR_NOERROR;
}

/* ----------------------------------------------------- XAudio 2.7 COM (x64 & WoW64) */

/* CLSID_XAudio2 = {5A508685-A254-4FBA-9B82-9A24B00306AF} */
static const u8 K_CLSID_XAUDIO2[16] = {0x85, 0x86, 0x50, 0x5A, 0x54, 0xA2, 0xBA, 0x4F,
                                       0x9B, 0x82, 0x9A, 0x24, 0xB0, 0x03, 0x06, 0xAF};
/* CLSID_XAudio2_Debug = {4C9B6DDA-32FD-4A46-A83D-48B1F8D9D045} */
static const u8 K_CLSID_XAUDIO2_DBG[16] = {0xDA, 0x6D, 0x9B, 0x4C, 0xFD, 0x32, 0x46, 0x4A,
                                           0xA8, 0x3D, 0x48, 0xB1, 0xF8, 0xD9, 0xD0, 0x45};

#define XA_KIND_ENGINE         1u
#define XA_KIND_MASTER         2u
#define XA_KIND_SOURCE         3u
#define XA_KIND_SUBMIX         4u
#define MAX_XA_OBJS            256
#define XA_MAX_QUEUED          64u /* XAUDIO2_MAX_QUEUED_BUFFERS */
#define XAUDIO2_E_INVALID_CALL 0x88960001ull

/* IID_IXAudio2 (2.7) = {8BCF1F58-9FE7-4583-8AC6-E2ADC465C8BB} */
static const u8 K_IID_IXAUDIO2[16] = {0x58, 0x1F, 0xCF, 0x8B, 0xE7, 0x9F, 0x83, 0x45,
                                      0x8A, 0xC6, 0xE2, 0xAD, 0xC4, 0x65, 0xC8, 0xBB};

typedef struct XaComObj64 {
    u64 vtbl;
    u32 idx;
    u32 gen;
    u64 slots[32];
} XaComObj64;

typedef struct XaComObj32 {
    u32 vtbl;
    u32 pad;
    u32 idx;
    u32 gen;
    u32 slots[32];
} XaComObj32;

/* A submitted buffer: `left` of its frames have not played yet, and the last
   `todo` of them, at `data`, have not been copied to the audio stream yet. */
typedef struct XaBuf {
    u64 ctx;
    u64 data;
    u32 left;
    u32 todo;
} XaBuf;

typedef struct XaKernObj {
    int used;
    u32 gen;
    Process *owner;
    u32 kind;
    u32 refcnt;
    u64 user_va;
    int sid;
    AudioStreamFmt fmt;
    u32 block_align;
    u32 avg_bps;
    u32 vol_f32; /* IEEE-754 float32 bits */
    u32 master_vol_q16;
    u32 freq_f32;
    XaBuf *q; /* source voice: XA_MAX_QUEUED entries, a ring (one page) */
    u32 qhead, qn;
    u64 clk_tick; /* g_ticks when the queue was last advanced */
    u64 clk_rem;  /* frames * HZ not yet played */
    u64 samples_played;
    int started;
} XaKernObj;

static XaKernObj s_xa_objs[MAX_XA_OBJS];
static u32 s_xa_gen = 1;

/* Pure integer IEEE-754 float32 bit-pattern -> [0, 65536] Q16 gain */
static u32 xa_f32_to_q16(u32 bits)
{
    if (bits & 0x80000000u) {
        return 0;
    }

    u32 exp = (bits >> 23) & 0xFFu;
    if (exp == 0) {
        return 0;
    }

    if (exp == 0xFFu) {
        return 65536u;
    }

    i32 e = (i32)exp - 127;
    if (e >= 0) {
        return 65536u;
    }

    if (e < -16) {
        return 0;
    }

    u32 mant = (1u << 23) | (bits & 0x7FFFFFu);

    u32 shift = (u32)(7 - e); /* mant is Q23 -> Q16 needs >> 7, then >> (-e) */
    if (shift >= 32) {
        return 0;
    }

    u32 q = mant >> shift;
    return q > 65536u ? 65536u : q;
}

static void xa_set_slot(u64 mem, int idx, u64 fn_va)
{
    if (IS_WOW64) {
        ((XaComObj32 *)mem)->slots[idx] = (u32)fn_va;
    } else {
        ((XaComObj64 *)mem)->slots[idx] = fn_va;
    }
}

static void xa_write_ptr(u64 dst, u64 val)
{
    if (IS_WOW64) {
        if (uok(dst, 4, 1)) {
            *(u32 *)dst = (u32)val;
        }
    } else {
        if (uok(dst, 8, 1)) {
            *(u64 *)dst = val;
        }
    }
}

static XaKernObj *xa_alloc(u32 kind, u64 *out_va)
{
    int slot = -1;
    for (int i = 0; i < MAX_XA_OBJS; i++) {
        if (!s_xa_objs[i].used) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        return NULL;
    }

    u64 sz = IS_WOW64 ? sizeof(XaComObj32) : sizeof(XaComObj64);

    u64 mem = heap_alloc(sz, HEAP_ZERO_MEMORY);
    if (!mem) {
        return NULL;
    }

    u32 gen = s_xa_gen++;

    if (!s_xa_gen) {
        s_xa_gen = 1;
    }

    XaKernObj *ko = &s_xa_objs[slot];
    memset(ko, 0, sizeof *ko);
    ko->used = 1;
    ko->gen = gen;
    ko->owner = g_proc;
    ko->kind = kind;
    ko->refcnt = 1;
    ko->user_va = mem;
    ko->sid = -1;
    ko->vol_f32 = 0x3F800000u; /* 1.0f */
    ko->master_vol_q16 = 65536u;
    ko->freq_f32 = 0x3F800000u; /* 1.0f */

    if (IS_WOW64) {
        XaComObj32 *o = (XaComObj32 *)mem;
        o->vtbl = (u32)(mem + 16);
        o->idx = (u32)slot;
        o->gen = gen;
    } else {
        XaComObj64 *o = (XaComObj64 *)mem;
        o->vtbl = mem + 16;
        o->idx = (u32)slot;
        o->gen = gen;
    }

    if (out_va) {
        *out_va = mem;
    }

    return ko;
}

static XaKernObj *xa_lookup(u64 va)
{
    if (!va || !uok(va, 16, 0)) {
        return NULL;
    }

    u32 idx = *(const u32 *)(va + 8);

    u32 gen = *(const u32 *)(va + 12);
    if (idx >= MAX_XA_OBJS || !gen) {
        return NULL;
    }

    XaKernObj *ko = &s_xa_objs[idx];
    if (!ko->used || ko->gen != gen || ko->owner != g_proc || ko->user_va != va) {
        return NULL;
    }

    return ko;
}

/* Releases the object: its stream, its queue, its slot and, if the process is
   still running, its memory. */
static void xa_free(XaKernObj *ko, int free_user)
{
    u64 va = ko->user_va;

    if (free_user && ko->sid >= 0) {
        audio_stream_close(g_proc, ko->sid);
    }

    if (ko->q) {
        pages_free(ko->q, 1);
    }

    memset(ko, 0, sizeof *ko);
    ko->sid = -1;

    if (free_user && va) {
        heap_free(va);
    }
}

/* Brings a source voice up to date: buffers whose time has passed leave the
   queue, and frames the stream had no room for before are copied to it. */
static void xa_advance(XaKernObj *ko)
{
    u64 now = g_ticks, dt = now - ko->clk_tick;
    ko->clk_tick = now;

    if (ko->started && ko->qn) {
        if (dt > 3600ull * HZ) {
            dt = 3600ull * HZ;
        }

        ko->clk_rem += dt * ko->fmt.rate;
        u64 frames = ko->clk_rem / HZ;
        ko->clk_rem %= HZ;
        while (frames && ko->qn) {
            XaBuf *b = &ko->q[ko->qhead];
            u32 n = frames < b->left ? (u32)frames : b->left;
            b->left -= n;
            frames -= n;
            ko->samples_played += n;

            if (b->left) {
                break;
            }

            ko->qhead = (ko->qhead + 1) % XA_MAX_QUEUED;
            ko->qn--;
        }

        if (!ko->qn) {
            ko->clk_rem = 0;
        }
    }

    for (u32 i = 0; ko->sid >= 0 && i < ko->qn; i++) {
        XaBuf *b = &ko->q[(ko->qhead + i) % XA_MAX_QUEUED];
        if (!b->todo) {
            continue;
        }

        if (!uok(b->data, (u64)b->todo * ko->block_align, 0)) {
            b->todo = 0; /* the caller freed it */
            continue;
        }

        u32 n = audio_stream_write(g_proc, ko->sid, (const void *)b->data, b->todo);
        b->data += (u64)n * ko->block_align;
        b->todo -= n;

        if (b->todo) {
            break; /* the stream is full */
        }
    }
}

static void xa_fill_voice_base(u64 mem)
{
    u64 ok2 = builtin_fn(-1, "_PetraXaOk2");
    u64 ok3 = builtin_fn(-1, "_PetraXaOk3");
    u64 ok4 = builtin_fn(-1, "_PetraXaOk4");
    u64 ok5 = builtin_fn(-1, "_PetraXaOk5");
    u64 ok6 = builtin_fn(-1, "_PetraXaOk6");

    xa_set_slot(mem, 0, builtin_fn(-1, "_PetraXaGetVDet"));   /* GetVoiceDetails(2) */
    xa_set_slot(mem, 1, ok2);                                 /* SetOutputVoices(2) */
    xa_set_slot(mem, 2, ok2);                                 /* SetEffectChain(2) */
    xa_set_slot(mem, 3, ok3);                                 /* EnableEffect(3) */
    xa_set_slot(mem, 4, ok3);                                 /* DisableEffect(3) */
    xa_set_slot(mem, 5, ok3);                                 /* GetEffectState(3) */
    xa_set_slot(mem, 6, ok5);                                 /* SetEffectParameters(5) */
    xa_set_slot(mem, 7, ok4);                                 /* GetEffectParameters(4) */
    xa_set_slot(mem, 8, ok3);                                 /* SetFilterParameters(3) */
    xa_set_slot(mem, 9, ok2);                                 /* GetFilterParameters(2) */
    xa_set_slot(mem, 10, ok4);                                /* SetOutputFilterParameters(4) */
    xa_set_slot(mem, 11, ok3);                                /* GetOutputFilterParameters(3) */
    xa_set_slot(mem, 12, builtin_fn(-1, "_PetraXaSetVol"));   /* SetVolume(3) */
    xa_set_slot(mem, 13, builtin_fn(-1, "_PetraXaGetVol"));   /* GetVolume(2) */
    xa_set_slot(mem, 14, ok4);                                /* SetChannelVolumes(4) */
    xa_set_slot(mem, 15, ok3);                                /* GetChannelVolumes(3) */
    xa_set_slot(mem, 16, ok6);                                /* SetOutputMatrix(6) */
    xa_set_slot(mem, 17, ok5);                                /* GetOutputMatrix(5) */
    xa_set_slot(mem, 18, builtin_fn(-1, "_PetraXaDestroyV")); /* DestroyVoice(1) */
}

static u32 xa_master_vol_for_proc(void)
{
    for (int i = 0; i < MAX_XA_OBJS; i++) {
        if (s_xa_objs[i].used && s_xa_objs[i].owner == g_proc &&
            s_xa_objs[i].kind == XA_KIND_MASTER) {
            return s_xa_objs[i].master_vol_q16;
        }
    }
    return 65536u;
}

static void xa_apply_volume(XaKernObj *ko)
{
    if (!ko || ko->sid < 0) {
        return;
    }

    u32 sv = xa_f32_to_q16(ko->vol_f32);
    u32 mv = xa_master_vol_for_proc();

    u32 eff = (u32)(((u64)sv * (u64)mv) >> 16);
    if (eff > 65536u) {
        eff = 65536u;
    }

    audio_stream_set_volume(g_proc, ko->sid, eff, eff, eff == 0 ? 1 : 0);
}

int win32_co_create_xaudio2(const u8 clsid[16], u64 ppv, u64 *out_hr)
{
    if (memcmp(clsid, K_CLSID_XAUDIO2, 16) != 0 && memcmp(clsid, K_CLSID_XAUDIO2_DBG, 16) != 0) {
        return 0;
    }

    u64 mem = 0;
    if (!xa_alloc(XA_KIND_ENGINE, &mem)) {
        *out_hr = E_OUTOFMEMORY;
        return 1;
    }

    u64 ok1 = builtin_fn(-1, "_PetraXaOk1");
    u64 ok2 = builtin_fn(-1, "_PetraXaOk2");
    u64 ok3 = builtin_fn(-1, "_PetraXaOk3");

    xa_set_slot(mem, 0, builtin_fn(-1, "_PetraXaQI"));
    xa_set_slot(mem, 1, builtin_fn(-1, "_PetraXaAddRef"));
    xa_set_slot(mem, 2, builtin_fn(-1, "_PetraXaRelease"));
    xa_set_slot(mem, 3, builtin_fn(-1, "_PetraXaGetDevCnt"));  /* GetDeviceCount(2) */
    xa_set_slot(mem, 4, builtin_fn(-1, "_PetraXaGetDevDet"));  /* GetDeviceDetails(3) */
    xa_set_slot(mem, 5, builtin_fn(-1, "_PetraXaInit"));       /* Initialize(3) */
    xa_set_slot(mem, 6, ok2);                                  /* RegisterForCallbacks(2) */
    xa_set_slot(mem, 7, ok2);                                  /* UnregisterForCallbacks(2) */
    xa_set_slot(mem, 8, builtin_fn(-1, "_PetraXaCreateSrc"));  /* CreateSourceVoice(8) */
    xa_set_slot(mem, 9, builtin_fn(-1, "_PetraXaCreateSub"));  /* CreateSubmixVoice(8) */
    xa_set_slot(mem, 10, builtin_fn(-1, "_PetraXaCreateMst")); /* CreateMasteringVoice(7) */
    xa_set_slot(mem, 11, ok1);                                 /* StartEngine(1) */
    xa_set_slot(mem, 12, ok1);                                 /* StopEngine(1) */
    xa_set_slot(mem, 13, ok2);                                 /* CommitChanges(2) */
    xa_set_slot(mem, 14, builtin_fn(-1, "_PetraXaGetPerf"));   /* GetPerformanceData(2) */
    xa_set_slot(mem, 15, ok3);                                 /* SetDebugConfiguration(3) */

    xa_write_ptr(ppv, mem);
    *out_hr = 0;
    return 1;
}

u64 xa_ok(u64 *a)
{
    (void)a;
    return 0;
}

u64 xa_qi(u64 *a) /* (this, riid, ppv) */
{
    if (!a[1] || !uok(a[1], 16, 0) || !a[2]) {
        return E_POINTER;
    }

    u8 iid[16];
    memcpy(iid, (const void *)a[1], 16);
    xa_write_ptr(a[2], 0);

    XaKernObj *ko = xa_lookup(a[0]);
    if (!ko || (memcmp(iid, K_IID_IUNKNOWN, 16) != 0 && memcmp(iid, K_IID_IXAUDIO2, 16) != 0)) {
        return E_NOINTERFACE;
    }

    ko->refcnt++;
    xa_write_ptr(a[2], ko->user_va);
    return 0;
}

u64 xa_addref(u64 *a)
{
    XaKernObj *ko = xa_lookup(a[0]);
    return ko ? ++ko->refcnt : 0;
}

u64 xa_release(u64 *a)
{
    XaKernObj *ko = xa_lookup(a[0]);
    if (!ko) {
        return 0;
    }

    if (ko->refcnt > 1) {
        return --ko->refcnt;
    }

    xa_free(ko, 1);
    return 0;
}

u64 xa_get_dev_count(u64 *a) /* (this, pCount) */
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    *(u32 *)a[1] = 1;
    return 0;
}

u64 xa_get_dev_details(u64 *a) /* (this, Index, pDeviceDetails) */
{
    if (!a[2] || !uok(a[2], sizeof(WinXAudio2DeviceDetails), 1)) {
        return E_POINTER;
    }

    memset((void *)a[2], 0, sizeof(WinXAudio2DeviceDetails));
    *(u32 *)(a[2] + WIN_OFF(WinXAudio2DeviceDetails, role)) = GlobalDefaultDevice;
    WfxExtensible w;
    fill_mix_format_ext(&w);
    memcpy((void *)(a[2] + WIN_OFF(WinXAudio2DeviceDetails, output_format)), &w, sizeof w);
    return 0;
}

u64 xa_initialize(u64 *a)
{
    (void)a;
    return 0;
}

u64 xa_create_mastering(u64 *a) /* (this, ppMaster, InputCh, InputRate, Flags, DevIdx, pFx) */
{
    if (!a[1]) {
        return E_POINTER;
    }

    xa_write_ptr(a[1], 0);
    u64 mem = 0;

    XaKernObj *mv = xa_alloc(XA_KIND_MASTER, &mem);
    if (!mv) {
        return E_OUTOFMEMORY;
    }

    mv->fmt.channels = a[2] ? (u16)a[2] : 2;
    mv->fmt.rate = a[3] ? (u32)a[3] : AUDIO_MIX_RATE;
    xa_fill_voice_base(mem);
    xa_write_ptr(a[1], mem);
    return 0;
}

u64 xa_create_submix(u64 *a) /* (this, ppSubmix, InputCh, InputRate, Flags, Stage, pSend, pFx) */
{
    if (!a[1]) {
        return E_POINTER;
    }

    xa_write_ptr(a[1], 0);
    u64 mem = 0;

    XaKernObj *sv = xa_alloc(XA_KIND_SUBMIX, &mem);
    if (!sv) {
        return E_OUTOFMEMORY;
    }

    sv->fmt.channels = a[2] ? (u16)a[2] : 2;
    sv->fmt.rate = a[3] ? (u32)a[3] : AUDIO_MIX_RATE;
    xa_fill_voice_base(mem);
    xa_write_ptr(a[1], mem);
    return 0;
}

u64 xa_create_source(u64 *a) /* (this, ppSrc, pWfx, Flags, MaxFreq, pCb, pSend, pFx) */
{
    if (!a[1]) {
        return E_POINTER;
    }

    xa_write_ptr(a[1], 0);

    AudioStreamFmt fmt;
    memset(&fmt, 0, sizeof fmt);
    u32 ba = 0, bps = 0;

    int fmt_ok = parse_wfx(a[2], &fmt, &ba);
    if (fmt_ok) {
        bps = fmt.rate * ba;
    } else {
        /* ADPCM, xWMA and other formats that are not decoded: the voice takes
           buffers and keeps time but makes no sound. */
        WfxHeader h;

        if (!a[2] || !uok(a[2], sizeof h, 0)) {
            return E_INVALIDARG;
        }

        memcpy(&h, (const void *)a[2], sizeof h);

        if (h.nSamplesPerSec < XAUDIO2_MIN_SAMPLE_RATE ||
            h.nSamplesPerSec > XAUDIO2_MAX_SAMPLE_RATE || !h.nChannels || !h.nAvgBytesPerSec) {
            return E_INVALIDARG;
        }

        fmt.rate = h.nSamplesPerSec;
        fmt.channels = h.nChannels;
        bps = h.nAvgBytesPerSec;
    }

    u64 mem = 0;

    XaKernObj *sv = xa_alloc(XA_KIND_SOURCE, &mem);
    if (!sv) {
        return E_OUTOFMEMORY;
    }

    sv->q = (XaBuf *)pages_alloc(1, 1);
    if (!sv->q) {
        xa_free(sv, 1);
        return E_OUTOFMEMORY;
    }

    sv->fmt = fmt;
    sv->block_align = ba;
    sv->avg_bps = bps;

    /* Open kernel audio stream if a slot is available; gracefully degrade to silent timing if full.
     */
    if (fmt_ok && audio_has_device()) {
        int sid = audio_stream_open(g_proc, &fmt, AUDIO_RING_FRAMES);
        if (sid >= 0) {
            sv->sid = sid;
            xa_apply_volume(sv);
        }
    }

    xa_fill_voice_base(mem);
    u64 ok1 = builtin_fn(-1, "_PetraXaOk1");
    u64 ok2 = builtin_fn(-1, "_PetraXaOk2");
    xa_set_slot(mem, 19, builtin_fn(-1, "_PetraXaStart"));    /* Start(3) */
    xa_set_slot(mem, 20, builtin_fn(-1, "_PetraXaStop"));     /* Stop(3) */
    xa_set_slot(mem, 21, builtin_fn(-1, "_PetraXaSubmit"));   /* SubmitSourceBuffer(3) */
    xa_set_slot(mem, 22, builtin_fn(-1, "_PetraXaFlush"));    /* FlushSourceBuffers(1) */
    xa_set_slot(mem, 23, ok1);                                /* Discontinuity(1) */
    xa_set_slot(mem, 24, ok2);                                /* ExitLoop(2) */
    xa_set_slot(mem, 25, builtin_fn(-1, "_PetraXaGetState")); /* GetState(2) */
    xa_set_slot(mem, 26, builtin_fn(-1, "_PetraXaSetFreq"));  /* SetFrequencyRatio(3) */
    xa_set_slot(mem, 27, builtin_fn(-1, "_PetraXaGetFreq"));  /* GetFrequencyRatio(2) */
    xa_set_slot(mem, 28, ok2);                                /* SetSourceSampleRate(2) */

    xa_write_ptr(a[1], mem);
    return 0;
}

u64 xa_get_perf(u64 *a) /* (this, pPerfData) */
{
    if (a[1] && uok(a[1], sizeof(WinXAudio2PerformanceData), 1)) {
        memset((void *)a[1], 0, sizeof(WinXAudio2PerformanceData));
    }

    return 0;
}

u64 xa_get_voice_details(u64 *a) /* (this, pDetails) */
{
    XaKernObj *ko = xa_lookup(a[0]);

    if (!a[1] || !uok(a[1], 12, 1)) {
        return 0;
    }

    *(u32 *)(a[1] + 0) = 0;
    *(u32 *)(a[1] + 4) = ko && ko->fmt.channels ? ko->fmt.channels : 2u;
    *(u32 *)(a[1] + 8) = ko && ko->fmt.rate ? ko->fmt.rate : AUDIO_MIX_RATE;
    return 0;
}

u64 xa_set_volume(u64 *a) /* (this, Volume_f32, OperationSet) */
{
    XaKernObj *ko = xa_lookup(a[0]);
    if (!ko) {
        return 0;
    }

    u32 bits = IS_WOW64 ? (u32)a[1] : 0x3F800000u;
    ko->vol_f32 = bits;

    if (ko->kind == XA_KIND_MASTER) {
        ko->master_vol_q16 = xa_f32_to_q16(bits);
        for (int i = 0; i < MAX_XA_OBJS; i++) {
            if (s_xa_objs[i].used && s_xa_objs[i].owner == g_proc &&
                s_xa_objs[i].kind == XA_KIND_SOURCE && s_xa_objs[i].sid >= 0) {
                xa_apply_volume(&s_xa_objs[i]);
            }
        }
    } else if (ko->kind == XA_KIND_SOURCE) {
        xa_apply_volume(ko);
    }

    return 0;
}

u64 xa_get_volume(u64 *a) /* (this, pVolume) */
{
    XaKernObj *ko = xa_lookup(a[0]);

    if (a[1] && uok(a[1], 4, 1)) {
        *(u32 *)a[1] = ko ? ko->vol_f32 : 0x3F800000u;
    }

    return 0;
}

u64 xa_destroy_voice(u64 *a) /* (this) */
{
    XaKernObj *ko = xa_lookup(a[0]);
    if (!ko) {
        return 0;
    }

    xa_free(ko, 1);
    return 0;
}

u64 xa_start(u64 *a) /* (this, Flags, OperationSet) */
{
    XaKernObj *ko = xa_lookup(a[0]);
    if (!ko || ko->kind != XA_KIND_SOURCE) {
        return 0;
    }

    xa_advance(ko);
    ko->started = 1;

    if (ko->sid >= 0) {
        audio_stream_start(g_proc, ko->sid);
    }

    return 0;
}

u64 xa_stop(u64 *a) /* (this, Flags, OperationSet) */
{
    XaKernObj *ko = xa_lookup(a[0]);
    if (!ko || ko->kind != XA_KIND_SOURCE) {
        return 0;
    }

    xa_advance(ko);
    ko->started = 0;

    if (ko->sid >= 0) {
        audio_stream_stop(g_proc, ko->sid);
    }

    return 0;
}

u64 xa_submit_buffer(u64 *a) /* (this, pBuffer, pBufferWMA) */
{
    XaKernObj *ko = xa_lookup(a[0]);
    if (!ko || ko->kind != XA_KIND_SOURCE || !a[1]) {
        return E_INVALIDARG;
    }

    u32 audio_bytes = 0;
    u64 data_va = 0;
    u64 ctx = 0;

    if (IS_WOW64) {
        if (!uok(a[1], 36, 0)) {
            return E_INVALIDARG;
        }

        audio_bytes = *(const u32 *)(a[1] + 4);
        u32 p32 = *(const u32 *)(a[1] + 8);
        u32 ctx32 = *(const u32 *)(a[1] + 32);

        if (p32 >= 0x10000u && p32 < 0x7FFF0000u) {
            data_va = WOW64_BASE + (u64)p32;
        }

        ctx = ctx32;
    } else {
        /* xaudio2.h packs its structures to 1 byte: pContext follows LoopCount at 36. */
        if (!uok(a[1], sizeof(WinXAudio2Buffer), 0)) {
            return E_INVALIDARG;
        }

        audio_bytes = *(const u32 *)(a[1] + 4);
        data_va = *(const u64 *)(a[1] + 8);
        memcpy(&ctx, (const void *)(a[1] + WIN_OFF(WinXAudio2Buffer, context)), 8);
    }

    if (!audio_bytes || !data_va || !uok(data_va, audio_bytes, 0)) {
        return E_INVALIDARG;
    }

    xa_advance(ko);

    if (ko->qn >= XA_MAX_QUEUED) {
        return XAUDIO2_E_INVALID_CALL;
    }

    u64 frames = ko->block_align ? audio_bytes / ko->block_align
                                 : (u64)audio_bytes * ko->fmt.rate / ko->avg_bps;
    if (!frames) {
        return E_INVALIDARG;
    }

    if (frames > 0xFFFFFFFFull) {
        frames = 0xFFFFFFFFull;
    }

    XaBuf *b = &ko->q[(ko->qhead + ko->qn) % XA_MAX_QUEUED];
    b->ctx = ctx;
    b->data = data_va;
    b->left = (u32)frames;
    b->todo = ko->sid >= 0 ? (u32)frames : 0;
    ko->qn++;
    xa_advance(ko);
    return 0;
}

u64 xa_flush_buffers(u64 *a) /* (this) */
{
    XaKernObj *ko = xa_lookup(a[0]);
    if (!ko || ko->kind != XA_KIND_SOURCE) {
        return 0;
    }

    xa_advance(ko);
    ko->qn = 0;
    ko->clk_rem = 0;

    if (ko->sid >= 0) {
        audio_stream_reset(g_proc, ko->sid);
    }

    return 0;
}

u64 xa_get_state(u64 *a) /* (this, pVoiceState) */
{
    XaKernObj *ko = xa_lookup(a[0]);

    if (!a[1]) {
        return 0;
    }

    u32 queued = 0;
    u64 played = 0;
    u64 ctx = 0;

    if (ko && ko->kind == XA_KIND_SOURCE) {
        xa_advance(ko);
        queued = ko->qn;
        played = ko->samples_played;
        ctx = queued ? ko->q[ko->qhead].ctx : 0;
    }

    if (IS_WOW64) {
        if (!uok(a[1], 16, 1)) {
            return 0;
        }

        *(u32 *)(a[1] + 0) = (u32)ctx;
        *(u32 *)(a[1] + 4) = queued;
        *(u64 *)(a[1] + 8) = played;
    } else {
        if (!uok(a[1], sizeof(WinXAudio2VoiceState), 1)) {
            return 0;
        }

        *(u64 *)(a[1] + 0) = ctx;
        *(u32 *)(a[1] + 8) = queued;
        memcpy((void *)(a[1] + WIN_OFF(WinXAudio2VoiceState, samples_played)), &played, 8);
    }

    return 0;
}

u64 xa_set_freq(u64 *a) /* (this, Ratio, OperationSet) */
{
    XaKernObj *ko = xa_lookup(a[0]);
    if (ko && IS_WOW64) {
        ko->freq_f32 = (u32)a[1];
    }

    return 0;
}

u64 xa_get_freq(u64 *a) /* (this, pRatio) */
{
    XaKernObj *ko = xa_lookup(a[0]);

    if (a[1] && uok(a[1], 4, 1)) {
        *(u32 *)a[1] = ko ? ko->freq_f32 : 0x3F800000u;
    }

    return 0;
}

void win32_audio_proc_exit(Process *p)
{
    for (int i = 0; i < MAX_AUD_OBJS; i++) {
        if (s_aud_objs[i].used && s_aud_objs[i].owner == p) {
            memset(&s_aud_objs[i], 0, sizeof s_aud_objs[i]);
            s_aud_objs[i].parent_idx = -1;
            s_aud_objs[i].sid = -1;
        }
    }
    for (int i = 0; i < MAX_XA_OBJS; i++) {
        if (s_xa_objs[i].used && s_xa_objs[i].owner == p) {
            xa_free(&s_xa_objs[i], 0); /* audio_proc_exit closes the stream */
        }
    }
    for (int i = 0; i < MAX_WAVEOUT; i++) {
        if (s_wo[i].used && s_wo[i].owner == p) {
            memset(&s_wo[i], 0, sizeof s_wo[i]);
        }
    }
    audio_proc_exit(p);
}

/* ----------------------------------------------------- PetraOS Audio & Device Manager APIs */

u64 PetraAudioQuery(u64 *a) /* (PetraAudioStateAbi *out, u32 out_bytes) -> 1 on success */
{
    if (!a[0] || a[1] < sizeof(PetraAudioStateAbi) || !uok(a[0], sizeof(PetraAudioStateAbi), 1)) {
        return 0;
    }

    PetraAudioStateAbi st;
    memset(&st, 0, sizeof st);
    st.version = 1;
    st.master_vol = audio_get_master_vol();
    st.master_mute = audio_get_master_mute() ? 1u : 0u;
    st.active_id = -1;
    st.active_streams = (u32)audio_active_stream_count();

    AudioBackendInfo list[AUDIO_MAX_BACKENDS];

    int n = audio_enum_backends(list, AUDIO_MAX_BACKENDS);
    if (n > PETRA_AUDIO_MAX_DEVS) {
        n = PETRA_AUDIO_MAX_DEVS;
    }

    st.ndevs = (u32)n;
    for (int i = 0; i < n; i++) {
        st.devs[i].id = list[i].id;
        st.devs[i].kind = (u32)list[i].kind;
        st.devs[i].rate = list[i].rate;
        st.devs[i].channels = list[i].channels;
        st.devs[i].bits = list[i].bits;
        st.devs[i].active = list[i].active ? 1u : 0u;
        kstrlcpy(st.devs[i].name, list[i].name, sizeof st.devs[i].name);

        if (list[i].active) {
            st.active_id = list[i].id;
        }
    }
    memcpy((void *)a[0], &st, sizeof st);
    return 1;
}

u64 PetraAudioControl(u64 *a) /* (u32 cmd, u32 arg1, u32 arg2) -> 1 on success */
{
    u32 cmd = (u32)a[0], arg1 = (u32)a[1], arg2 = (u32)a[2];
    switch (cmd) {
    case PETRA_AUDIO_CMD_VOL: audio_set_master_vol(arg1); return 1;
    case PETRA_AUDIO_CMD_MUTE: audio_set_master_mute(arg1 ? 1 : 0); return 1;
    case PETRA_AUDIO_CMD_SELECT: return audio_select_backend((int)arg1) ? 1ull : 0ull;
    case PETRA_AUDIO_CMD_BEEP:
        if (!audio_has_device()) {
            return 0;
        }

        audio_beep(arg1 ? arg1 : 440u, arg2 ? arg2 : 250u);
        return 1;
    default: return 0;
    }
}

typedef struct DevEnumCtx {
    PetraDeviceAbi *out;
    u32 cap;
    u32 count;
} DevEnumCtx;

static void dev_enum_push(DevEnumCtx *ctx, u32 cat, u32 flags, const char *name, const char *bus,
                          const char *detail, const char *status)
{
    if (ctx->count >= ctx->cap) {
        return;
    }

    PetraDeviceAbi d;
    memset(&d, 0, sizeof d);
    d.category = cat;
    d.flags = flags;
    kstrlcpy(d.name, name ? name : "", sizeof d.name);
    kstrlcpy(d.bus_info, bus ? bus : "", sizeof d.bus_info);
    kstrlcpy(d.detail, detail ? detail : "", sizeof d.detail);
    kstrlcpy(d.status, status ? status : "", sizeof d.status);
    memcpy(&ctx->out[ctx->count], &d, sizeof d);
    ctx->count++;
}

static void dev_enum_usb_cb(const char *name, const char *bus, const char *detail,
                            const char *status, int active, void *arg)
{
    dev_enum_push((DevEnumCtx *)arg, PETRA_DEV_USB,
                  active ? PETRA_DEV_FLAG_ACTIVE : PETRA_DEV_FLAG_WARN, name, bus, detail, status);
}

static void dev_enum_pci_cb(const PciDev *d, const char *cls_name, void *arg)
{
    char name[64], bus[32], detail[80];
    ksnprintf(name, sizeof name, "%s (%04x:%04x)", cls_name ? cls_name : "PCI Device", d->vendor,
              d->device);
    ksnprintf(bus, sizeof bus, "PCI %02x:%02x.%u", d->bus, d->dev, d->fn);

    u32 gen = 0, width = 0;
    if (pci_link_info(d, &gen, &width) && width > 0) {
        ksnprintf(detail, sizeof detail, "Class %02x/%02x/%02x, PCIe Gen%u x%u", d->class_code,
                  d->subclass, d->prog_if, gen, width);
    } else {
        ksnprintf(detail, sizeof detail, "Class %02x/%02x/%02x", d->class_code, d->subclass,
                  d->prog_if);
    }

    dev_enum_push((DevEnumCtx *)arg, PETRA_DEV_PCI, PETRA_DEV_FLAG_ACTIVE, name, bus, detail,
                  "Present");
}

u64 PetraEnumDevices(u64 *a) /* (PetraDeviceAbi *out, u32 max_count) -> count */
{
    u32 cap = (u32)a[1];
    if (cap > 128u) {
        cap = 128u;
    }

    if (!a[0] || cap == 0 || !uok(a[0], (u64)cap * sizeof(PetraDeviceAbi), 1)) {
        return 0;
    }

    DevEnumCtx ctx;
    ctx.out = (PetraDeviceAbi *)a[0];
    ctx.cap = cap;
    ctx.count = 0;

    /* 1. Display / GPU */
    {
        AmdGpuInfo gi;
        NvGpuInfo ni;
        char bus[32], det[80];

        if (amdgpu_probe(&gi) && gi.present) {
            ksnprintf(bus, sizeof bus, "PCI %02x:%02x.%u (%04x:%04x)", gi.pci.bus, gi.pci.dev,
                      gi.pci.fn, gi.pci.vendor, gi.pci.device);
            u64 vram_mb = gi.vram_size >> 20;

            if (gi.pcie_width) {
                ksnprintf(det, sizeof det, "%ux%u @ %u Hz, %llu MB BAR0, PCIe Gen%u x%u", g_scr_w,
                          g_scr_h, amdgpu_disp_hz(), vram_mb, gi.pcie_gen, gi.pcie_width);
            } else {
                ksnprintf(det, sizeof det, "%ux%u @ %u Hz, %llu MB BAR0", g_scr_w, g_scr_h,
                          amdgpu_disp_hz(), vram_mb);
            }

            dev_enum_push(&ctx, PETRA_DEV_DISPLAY, PETRA_DEV_FLAG_ACTIVE,
                          gi.name ? gi.name : "AMD Radeon GPU", bus, det, "Active");
        } else if (nvgpu_probe(&ni) && ni.present) {
            ksnprintf(bus, sizeof bus, "PCI %02x:%02x.%u (%04x:%04x)", ni.bus, ni.dev, ni.func,
                      ni.vendor, ni.device);
            u64 vram_mb = (ni.vram_size ? ni.vram_size : ni.bar1_size) >> 20;

            if (ni.pcie_width) {
                ksnprintf(det, sizeof det, "%ux%u @ %u Hz, %llu MB VRAM, PCIe Gen%u x%u", g_scr_w,
                          g_scr_h, nvgpu_disp_hz(), vram_mb, ni.pcie_gen, ni.pcie_width);
            } else {
                ksnprintf(det, sizeof det, "%ux%u @ %u Hz, %llu MB VRAM", g_scr_w, g_scr_h,
                          nvgpu_disp_hz(), vram_mb);
            }

            dev_enum_push(&ctx, PETRA_DEV_DISPLAY, PETRA_DEV_FLAG_ACTIVE,
                          ni.name[0] ? ni.name : "NVIDIA GeForce GPU", bus, det,
                          nvgpu_is_live() ? "Active (GSP-RM)" : "Detected");
        } else {
            ksnprintf(det, sizeof det, "%ux%u UEFI GOP Framebuffer", g_scr_w, g_scr_h);
            dev_enum_push(&ctx, PETRA_DEV_DISPLAY, PETRA_DEV_FLAG_ACTIVE, "UEFI GOP Display",
                          "Framebuffer", det, "Active");
        }
    }

    /* 2. Audio devices */
    {
        AudioBackendInfo ab[AUDIO_MAX_BACKENDS];
        int na = audio_enum_backends(ab, AUDIO_MAX_BACKENDS);
        for (int i = 0; i < na; i++) {
            char det[80];
            ksnprintf(det, sizeof det, "%u Hz, %u-ch, %u-bit PCM (%s)", ab[i].rate, ab[i].channels,
                      ab[i].bits,
                      ab[i].kind == AUDIO_BACK_USB    ? "USB Audio"
                      : ab[i].kind == AUDIO_BACK_HDMI ? "HDMI/DP Audio"
                                                      : "HD Audio");
            dev_enum_push(&ctx, PETRA_DEV_AUDIO, ab[i].active ? PETRA_DEV_FLAG_ACTIVE : 0u,
                          ab[i].name,
                          ab[i].kind == AUDIO_BACK_USB    ? "USB Audio"
                          : ab[i].kind == AUDIO_BACK_HDMI ? "HDMI/DP"
                                                          : "HD Audio",
                          det, ab[i].active ? "Active" : "Standby");
        }
    }

    /* 3. Network */
    {
        NetSummary ns;
        net_summary(&ns);
        char det[80];

        if (ns.state == NET_ST_UP) {
            ksnprintf(det, sizeof det, "%u Mbit/s, IP %u.%u.%u.%u", ns.speed_mbps,
                      (ns.ip >> 24) & 0xFF, (ns.ip >> 16) & 0xFF, (ns.ip >> 8) & 0xFF,
                      ns.ip & 0xFF);
            dev_enum_push(&ctx, PETRA_DEV_NETWORK, PETRA_DEV_FLAG_ACTIVE,
                          ns.model[0] ? ns.model : "Ethernet Adapter", ns.name, det, "Connected");
        } else if (ns.state == NET_ST_DHCP) {
            ksnprintf(det, sizeof det, "%u Mbit/s, acquiring DHCP...", ns.speed_mbps);
            dev_enum_push(&ctx, PETRA_DEV_NETWORK, PETRA_DEV_FLAG_ACTIVE,
                          ns.model[0] ? ns.model : "Ethernet Adapter", ns.name, det, "Connecting");
        } else if (ns.state == NET_ST_DOWN) {
            dev_enum_push(&ctx, PETRA_DEV_NETWORK, PETRA_DEV_FLAG_WARN,
                          ns.model[0] ? ns.model : "Ethernet Adapter", ns.name,
                          "Cable disconnected", "Link Down");
        } else {
            dev_enum_push(&ctx, PETRA_DEV_NETWORK, PETRA_DEV_FLAG_ACTIVE, "Loopback Interface",
                          "lo", "127.0.0.1/8", "Active");
        }
    }

    /* 4. Storage disks */
    {
        int nd = disk_count();
        for (int i = 0; i < nd; i++) {
            const DiskDev *dk = disk_get(i);
            if (!dk) {
                continue;
            }

            char bus[32], det[80];
            u64 mb = (dk->dev.nblocks * dk->dev.block_size) >> 20;
            ksnprintf(bus, sizeof bus, "%s (%s)", dk->name, dk->loc);

            if (mb >= 1024ull) {
                ksnprintf(det, sizeof det, "%llu.%u GB (%uB sectors)", mb / 1024ull,
                          (unsigned)((mb % 1024ull) * 10ull / 1024ull), dk->dev.block_size);
            } else {
                ksnprintf(det, sizeof det, "%llu MB (%uB sectors)", mb, dk->dev.block_size);
            }

            dev_enum_push(&ctx, PETRA_DEV_STORAGE,
                          dk->dev.present ? PETRA_DEV_FLAG_ACTIVE : PETRA_DEV_FLAG_WARN,
                          dk->dev.model[0] ? dk->dev.model : dk->name, bus, det,
                          dk->dev.present ? "Online" : "Offline");
        }
    }

    /* 5. USB controllers & attached devices */
    xhci_enum_devices(dev_enum_usb_cb, &ctx);

    /* 6. PCI bus devices */
    pci_enum_all(dev_enum_pci_cb, &ctx);

    return ctx.count;
}

u64 PetraDisplayQuery(u64 *a) /* (PetraDisplayStateAbi *out, u32 cb) -> 1/0 */
{
    u32 cb = (u32)a[1];
    if (!a[0] || cb < sizeof(PetraDisplayStateAbi) || !uok(a[0], sizeof(PetraDisplayStateAbi), 1)) {
        return 0;
    }

    PetraDisplayStateAbi st;
    wm_query_display(&st);
    memcpy((void *)a[0], &st, sizeof st);
    return 1;
}

u64 PetraDisplaySetMode(u64 *a) /* (u32 width, u32 height, u32 hz) -> 1/0 */
{
    return (u64)wm_set_display_mode((u32)a[0], (u32)a[1], (u32)a[2]);
}

u64 PetraWifiQuery(u64 *a) /* (PetraWifiStateAbi *out, u32 cb) -> 1/0 */
{
    u32 cb = (u32)a[1];
    if (!a[0] || cb < sizeof(PetraWifiStateAbi) || !uok(a[0], sizeof(PetraWifiStateAbi), 1)) {
        return 0;
    }

    u64 np = (sizeof(PetraWifiStateAbi) + PAGE_SIZE - 1) / PAGE_SIZE;

    PetraWifiStateAbi *st = (PetraWifiStateAbi *)pages_alloc(np, 0);
    if (!st) {
        return 0;
    }

    memset(st, 0, sizeof *st);
    wifi_query_abi(st);
    memcpy((void *)a[0], st, sizeof *st);
    pages_free(st, np);
    return 1;
}

u64 PetraWifiControl(u64 *a) /* (u32 cmd, u64 arg1, u64 arg2) -> 1/0 */
{
    u32 cmd = (u32)a[0];
    (void)a[2];

    if (g_proc && !proc_has_trust_cap(g_proc, TRUST_CAP_DISPLAY)) {
        return 0;
    }

    if (cmd == PETRA_WIFI_CMD_CONNECT) {
        if (!a[1] || !uok(a[1], sizeof(PetraWifiConnectAbi), 0)) {
            return 0;
        }

        PetraWifiConnectAbi req;
        memcpy(&req, (const void *)a[1], sizeof req);
        req.ssid[sizeof(req.ssid) - 1] = 0;
        req.pass[sizeof(req.pass) - 1] = 0;
        int ok = wifi_control_abi(cmd, &req);
        volatile u8 *vp = (volatile u8 *)&req;
        for (usize i = 0; i < sizeof req; i++) {
            vp[i] = 0;
        }
        return (u64)ok;
    }

    if (cmd != PETRA_WIFI_CMD_SCAN && cmd != PETRA_WIFI_CMD_DISCONNECT) {
        return 0;
    }

    return (u64)wifi_control_abi(cmd, NULL);
}

u64 PetraConfigReload(u64 *a) /* (u32 mask) -> 1 */
{
    u32 mask = (u32)a[0];
    if (mask & PETRA_CFG_RELOAD_ENV) {
        win32_env_reload_cfg();
    }

    if (mask & PETRA_CFG_RELOAD_TASKBAR) {
        desktop_reload_taskbar_cfg();
    }

    if (mask & PETRA_CFG_RELOAD_APPS) {
        desktop_reload_apps_cfg();
    }

    if (mask & PETRA_CFG_RELOAD_AUDIO) {
        audio_load_config();
    }

    if (mask & PETRA_CFG_RELOAD_PRIVACY) {
        if (!g_proc || proc_has_trust_cap(g_proc, TRUST_CAP_DISPLAY)) {
            privacy_reload_cfg();
        }
    }

    return 1;
}

/* ----------------------------------------------------- avrt.dll (MMCSS) */
/* Boosts low-latency multimedia/audio threads (e.g. Chromium WASAPI render)
   above normal user threads while keeping the WM compositor above all user code. */
#define AVRT_DUMMY_HANDLE 0x64200ull

static u64 avrt_set_chars(u64 *a, u32 idx_arg)
{
    if (!a[0]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (a[idx_arg]) {
        if (!uok(a[idx_arg], 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        if (*(u32 *)a[idx_arg] == 0u) {
            *(u32 *)a[idx_arg] = 1u;
        }
    }

    if (g_thread) {
        sched_set_prio(g_thread, 12); /* THREAD_PRIORITY_HIGHEST (< PRIO_HIGH) */
    }

    set_err(0);
    return AVRT_DUMMY_HANDLE;
}

u64 AvSetMmThreadCharacteristicsW(u64 *a) { return avrt_set_chars(a, 1); }
u64 AvSetMmThreadCharacteristicsA(u64 *a) { return avrt_set_chars(a, 1); }
u64 AvSetMmMaxThreadCharacteristicsW(u64 *a) { return avrt_set_chars(a, 2); }
u64 AvSetMmMaxThreadCharacteristicsA(u64 *a) { return avrt_set_chars(a, 2); }

u64 AvSetMmThreadPriority(u64 *a)
{
    if (!a[0]) {
        return fail(ERROR_INVALID_HANDLE);
    }

    i32 p = (i32)a[1]; /* AVRT_PRIORITY: -2..2 */

    int sp = PRIO_NORMAL + 4 + (p > 0 ? 1 : (p < 0 ? -2 : 0));
    if (sp < PRIO_NORMAL) {
        sp = PRIO_NORMAL;
    }

    if (sp > 14) {
        sp = 14;
    }

    if (g_thread) {
        sched_set_prio(g_thread, sp);
    }

    return 1;
}

u64 AvRevertMmThreadCharacteristics(u64 *a)
{
    if (!a[0]) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (g_thread) {
        sched_set_prio(g_thread, PRIO_NORMAL);
    }

    return 1;
}
