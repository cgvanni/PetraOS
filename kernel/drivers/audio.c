/* audio.c -- Kernel 48 kHz stereo software audio mixer, resampler, backend
 * registry, and test-tone generator for PetraOS.
 *
 * Pure integer / fixed-point implementation (ZERO floating point in kernel).
 */
#include "audio.h"
#include "disk.h"
#include "pe.h"

extern int sync_event_set(Process *p, u64 h);
extern void desktop_audio_changed(void);

/* 256-entry quarter-wave/full-wave sine table in Q15 (-32767..+32767) for audio beep */
static const i16 s_sine256[256] = {
    0,      804,    1608,   2410,   3212,   4011,   4808,   5602,   6393,   7179,   7962,   8739,
    9512,   10278,  11039,  11793,  12539,  13279,  14010,  14732,  15446,  16151,  16846,  17530,
    18204,  18868,  19519,  20159,  20787,  21403,  22005,  22594,  23170,  23731,  24279,  24811,
    25329,  25832,  26319,  26790,  27245,  27683,  28105,  28510,  28898,  29268,  29621,  29956,
    30273,  30571,  30852,  31113,  31356,  31580,  31785,  31971,  32137,  32285,  32412,  32521,
    32609,  32678,  32728,  32757,  32767,  32757,  32728,  32678,  32609,  32521,  32412,  32285,
    32137,  31971,  31785,  31580,  31356,  31113,  30852,  30571,  30273,  29956,  29621,  29268,
    28898,  28510,  28105,  27683,  27245,  26790,  26319,  25832,  25329,  24811,  24279,  23731,
    23170,  22594,  22005,  21403,  20787,  20159,  19519,  18868,  18204,  17530,  16846,  16151,
    15446,  14732,  14010,  13279,  12539,  11793,  11039,  10278,  9512,   8739,   7962,   7179,
    6393,   5602,   4808,   4011,   3212,   2410,   1608,   804,    0,      -804,   -1608,  -2410,
    -3212,  -4011,  -4808,  -5602,  -6393,  -7179,  -7962,  -8739,  -9512,  -10278, -11039, -11793,
    -12539, -13279, -14010, -14732, -15446, -16151, -16846, -17530, -18204, -18868, -19519, -20159,
    -20787, -21403, -22005, -22594, -23170, -23731, -24279, -24811, -25329, -25832, -26319, -26790,
    -27245, -27683, -28105, -28510, -28898, -29268, -29621, -29956, -30273, -30571, -30852, -31113,
    -31356, -31580, -31785, -31971, -32137, -32285, -32412, -32521, -32609, -32678, -32728, -32757,
    -32767, -32757, -32728, -32678, -32609, -32521, -32412, -32285, -32137, -31971, -31785, -31580,
    -31356, -31113, -30852, -30571, -30273, -29956, -29621, -29268, -28898, -28510, -28105, -27683,
    -27245, -26790, -26319, -25832, -25329, -24811, -24279, -23731, -23170, -22594, -22005, -21403,
    -20787, -20159, -19519, -18868, -18204, -17530, -16846, -16151, -15446, -14732, -14010, -13279,
    -12539, -11793, -11039, -10278, -9512,  -8739,  -7962,  -7179,  -6393,  -5602,  -4808,  -4011,
    -3212,  -2410,  -1608,  -804,
};

typedef struct AudioBackend {
    int used;
    AudioBackendKind kind;
    char name[64];
    u32 rate;
    u8 channels;
    u8 bits;
    AudioBackendOps ops;
    void *priv;
} AudioBackend;

typedef struct AudioStream {
    int used;
    Process *owner;
    AudioStreamFmt fmt;
    u32 client_buf_frames; /* requested buffer size in client-rate frames */
    u32 mix_buf_frames;    /* capped buffer size in 48 kHz frames */
    i16 *ring;             /* AUDIO_RING_FRAMES * 2 i16 samples */
    u64 rpos;              /* monotonic 48 kHz frames consumed */
    u64 wpos;              /* monotonic 48 kHz frames written */
    u64 frames_played;     /* monotonic 48 kHz frames actually mixed */
    u32 vol_l;             /* 0..65536 (Q16) */
    u32 vol_r;             /* 0..65536 (Q16) */
    int mute;
    int playing;
    u64 event_handle; /* Win32 Event handle for WASAPI EVENTCALLBACK */
    u32 event_accum;  /* frames consumed since last event signal */
    /* Linear resampler state (when fmt.rate != 48000) */
    u32 rs_phase; /* 16.16 fractional position in [0, 65536) */
    i16 rs_prev_l;
    i16 rs_prev_r;
    int rs_have_prev;
} AudioStream;

static AudioBackend s_backends[AUDIO_MAX_BACKENDS];
static int s_active_backend = -1;
static int s_backend_running = 0;

static AudioStream s_streams[AUDIO_MAX_STREAMS];
static u32 s_master_vol = 85; /* 0..100 */
static int s_master_mute = 0;

/* Built-in beep tone generator state */
static u32 s_beep_rem = 0;
static u32 s_beep_phase = 0; /* 8.24 fixed-point index into s_sine256 */
static u32 s_beep_step = 0;

/* Stats */
static u64 s_total_mixed_frames = 0;

/* Post-mix loopback ring buffer for built-in OS screen recorder (48 kHz stereo i16). */
#define AUDIO_LOOP_FRAMES 32768u /* 682 ms = 128 KB */
#define AUDIO_LOOP_PAGES  32u
static Process *s_loop_owner = NULL;
static i16 *s_loop_ring = NULL;
static u64 s_loop_rpos = 0;
static u64 s_loop_wpos = 0;

/* ----------------------------------------------------- Pure integer conversions */

i16 audio_f32_to_i16(u32 bits)
{
    u32 sign = bits >> 31;
    u32 exp = (bits >> 23) & 0xFFu;
    u32 frac = bits & 0x7FFFFFu;

    if (exp == 0xFFu) {
        if (frac != 0) {
            return 0; /* NaN */
        }

        return sign ? -32767 : 32767;
    }

    if (exp < 112u) { /* |x| < 2^-15 */
        return 0;
    }

    if (exp >= 127u) { /* |x| >= 1.0 */
        return sign ? -32767 : 32767;
    }

    /* 112 <= exp <= 126: val = (1.frac) * 2^(exp - 127)
     * Scale by 32767: shift mantissa (24-bit, bit 23 = 1.0) right by (127 - exp + 8)
     * Note: 2^23 >> 8 = 32768; multiply by 32767 / 32768 or clamp at 32767. */
    u32 mant = 0x800000u | frac;
    u32 shift = (127u - exp) + 8u; /* 9..23 */

    u32 mag = (mant + (1u << (shift - 1u))) >> shift;
    if (mag > 32767u) {
        mag = 32767u;
    }

    return sign ? (i16)(-(i32)mag) : (i16)mag;
}

static i16 decode_sample(const u8 *p, u16 bits, u8 is_float)
{
    if (is_float && bits == 32) {
        u32 v = (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
        return audio_f32_to_i16(v);
    }

    if (bits == 16) {
        return (i16)((u16)p[0] | ((u16)p[1] << 8));
    }

    if (bits == 24) {
        /* Little-endian 24-bit signed PCM: top 16 bits are p[1], p[2] */
        return (i16)((u16)p[1] | ((u16)p[2] << 8));
    }

    if (bits == 32) {
        /* Little-endian 32-bit signed PCM: top 16 bits are p[2], p[3] */
        return (i16)((u16)p[2] | ((u16)p[3] << 8));
    }

    if (bits == 8) {
        /* 8-bit PCM in Windows WAVE is unsigned (0..255, silence = 128) */
        return (i16)(((i32)p[0] - 128) << 8);
    }

    return 0;
}

static void decode_frame_lr(const u8 *p, const AudioStreamFmt *fmt, i16 *out_l, i16 *out_r)
{
    u32 bps = fmt->bits >> 3;
    if (bps == 0) {
        *out_l = 0;
        *out_r = 0;
        return;
    }

    i16 l = decode_sample(p, fmt->bits, fmt->is_float);
    i16 r = (fmt->channels >= 2) ? decode_sample(p + bps, fmt->bits, fmt->is_float) : l;
    *out_l = l;
    *out_r = r;
}

static i16 clamp_i16(i32 v)
{
    if (v > 32767) {
        return 32767;
    }

    if (v < -32768) {
        return -32768;
    }

    return (i16)v;
}

/* ----------------------------------------------------- Backend management */

static void backend_activate(int idx)
{
    if (s_active_backend == idx && s_backend_running) {
        return;
    }

    if (s_active_backend >= 0 && s_backend_running) {
        AudioBackend *old = &s_backends[s_active_backend];
        if (old->used && old->ops.stop) {
            old->ops.stop(old->priv);
        }

        s_backend_running = 0;
    }

    s_active_backend = idx;

    if (idx >= 0 && idx < AUDIO_MAX_BACKENDS && s_backends[idx].used) {
        AudioBackend *nb = &s_backends[idx];
        if (!nb->ops.start || nb->ops.start(nb->priv)) {
            s_backend_running = 1;
            kprintf("audio: active output [%d]: %s (%u Hz, %uch, %u-bit)\n", idx, nb->name,
                    nb->rate, nb->channels, nb->bits);
        } else {
            kprintf("audio: failed to start output [%d]: %s\n", idx, nb->name);
        }
    }
}

int audio_has_free_backend_slot(void)
{
    for (int i = 0; i < AUDIO_MAX_BACKENDS; i++) {
        if (!s_backends[i].used) {
            return 1;
        }
    }
    return 0;
}

static char s_pref_dev_name[64];

int audio_register_backend(AudioBackendKind kind, const char *name, u32 rate, u8 channels, u8 bits,
                           const AudioBackendOps *ops, void *priv)
{
    int slot = -1;
    for (int i = 0; i < AUDIO_MAX_BACKENDS; i++) {
        if (!s_backends[i].used) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        kprintf("audio: backend table full (%d/%d), cannot register \"%s\"\n", AUDIO_MAX_BACKENDS,
                AUDIO_MAX_BACKENDS, name ? name : "PetraOS Audio");
        return -1;
    }

    AudioBackend *b = &s_backends[slot];
    memset(b, 0, sizeof *b);
    b->used = 1;
    b->kind = kind;
    kstrlcpy(b->name, name ? name : "PetraOS Audio", sizeof b->name);
    b->rate = rate ? rate : AUDIO_MIX_RATE;
    b->channels = channels ? channels : 2;
    b->bits = bits ? bits : 16;

    if (ops) {
        b->ops = *ops;
    }

    b->priv = priv;

    /* Auto-activate: honor saved preferred output device name if set; otherwise
       prefer USB Audio over HDA (e.g. hotplugging a headset/DAC). */
    int pref_match = s_pref_dev_name[0] && !kstricmp(b->name, s_pref_dev_name);

    int cur_is_pref =
        (s_active_backend >= 0 && s_backends[s_active_backend].used && s_pref_dev_name[0] &&
         !kstricmp(s_backends[s_active_backend].name, s_pref_dev_name));
    if (s_active_backend < 0 || pref_match || (!cur_is_pref && kind == AUDIO_BACK_USB)) {
        backend_activate(slot);
    } else {
        kprintf("audio: registered standby output [%d]: %s (%u Hz, %uch, %u-bit)\n", slot, b->name,
                b->rate, b->channels, b->bits);
    }

    desktop_audio_changed();
    return slot;
}

void audio_load_config(void)
{
    if (!fs_mounted()) {
        return;
    }

    char buf[512];

    FsFile *f = NULL;
    if (fs_open("\\PetraOS\\config\\audio.cfg", 0, &f) != FS_OK || !f) {
        return;
    }

    i64 n = fs_read(f, 0, buf, sizeof(buf) - 1);
    fs_close(f);

    if (n <= 0) {
        return;
    }

    buf[n] = 0;

    char dev[64];
    dev[0] = 0;
    int has_vol = 0, has_mute = 0;
    u32 vol = 0;
    int mute = 0;

    const char *p = buf;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }
        const char *line = p;
        while (*p && *p != '\r' && *p != '\n') {
            p++;
        }
        usize len = (usize)(p - line);
        while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t')) {
            len--;
        }

        if (len == 0 || line[0] == '#') {
            continue;
        }

        if (len > 7 && kstrnicmp(line, "device=", 7) == 0) {
            usize dl = len - 7;
            if (dl >= sizeof dev) {
                dl = sizeof dev - 1;
            }

            memcpy(dev, line + 7, dl);
            dev[dl] = 0;
        } else if (len > 7 && kstrnicmp(line, "volume=", 7) == 0) {
            u32 v = 0;
            for (usize i = 7; i < len && line[i] >= '0' && line[i] <= '9'; i++) {
                v = v * 10u + (u32)(line[i] - '0');
            }

            if (v > 100u) {
                v = 100u;
            }

            vol = v;
            has_vol = 1;
        } else if (len > 5 && kstrnicmp(line, "mute=", 5) == 0) {
            mute = (line[5] == '1' || line[5] == 't' || line[5] == 'T' || line[5] == 'y' ||
                    line[5] == 'Y')
                       ? 1
                       : 0;
            has_mute = 1;
        }
    }

    if (has_vol) {
        s_master_vol = vol;
    }

    if (has_mute) {
        s_master_mute = mute;
    }

    if (dev[0]) {
        kstrlcpy(s_pref_dev_name, dev, sizeof s_pref_dev_name);
        for (int i = 0; i < AUDIO_MAX_BACKENDS; i++) {
            if (s_backends[i].used && !kstricmp(s_backends[i].name, dev)) {
                if (s_active_backend != i) {
                    backend_activate(i);
                }

                break;
            }
        }
    }

    desktop_audio_changed();
}

void audio_unregister_backend(int backend_id)
{
    if (backend_id < 0 || backend_id >= AUDIO_MAX_BACKENDS || !s_backends[backend_id].used) {
        return;
    }

    int was_active = (s_active_backend == backend_id);
    if (was_active && s_backend_running) {
        if (s_backends[backend_id].ops.stop) {
            s_backends[backend_id].ops.stop(s_backends[backend_id].priv);
        }

        s_backend_running = 0;
        s_active_backend = -1;
    }

    kprintf("audio: removed output [%d]: %s\n", backend_id, s_backends[backend_id].name);
    s_backends[backend_id].used = 0;

    if (was_active) {
        /* Prefer another USB audio device first, then HDA */
        int next = -1;
        for (int i = 0; i < AUDIO_MAX_BACKENDS; i++) {
            if (s_backends[i].used && s_backends[i].kind == AUDIO_BACK_USB) {
                next = i;
                break;
            }
        }

        if (next < 0) {
            for (int i = 0; i < AUDIO_MAX_BACKENDS; i++) {
                if (s_backends[i].used) {
                    next = i;
                    break;
                }
            }
        }

        if (next >= 0) {
            backend_activate(next);
        }
    }

    desktop_audio_changed();
}

int audio_has_device(void) { return s_active_backend >= 0 && s_backends[s_active_backend].used; }

int audio_get_active_backend(AudioBackendInfo *out)
{
    if (!audio_has_device()) {
        return 0;
    }

    if (out) {
        AudioBackend *b = &s_backends[s_active_backend];
        out->id = s_active_backend;
        out->kind = b->kind;
        kstrlcpy(out->name, b->name, sizeof out->name);
        out->rate = b->rate;
        out->channels = b->channels;
        out->bits = b->bits;
        out->active = s_backend_running;
    }

    return 1;
}

int audio_enum_backends(AudioBackendInfo *out, int max_count)
{
    int n = 0;
    for (int i = 0; i < AUDIO_MAX_BACKENDS; i++) {
        if (!s_backends[i].used) {
            continue;
        }

        if (out && n < max_count) {
            AudioBackend *b = &s_backends[i];
            out[n].id = i;
            out[n].kind = b->kind;
            kstrlcpy(out[n].name, b->name, sizeof out[n].name);
            out[n].rate = b->rate;
            out[n].channels = b->channels;
            out[n].bits = b->bits;
            out[n].active = (i == s_active_backend && s_backend_running) ? 1 : 0;
        }

        n++;
    }
    return n;
}

int audio_active_stream_count(void)
{
    int n = 0;
    for (int i = 0; i < AUDIO_MAX_STREAMS; i++) {
        if (s_streams[i].used) {
            n++;
        }
    }
    return n;
}

int audio_select_backend(int backend_id)
{
    if (backend_id < 0 || backend_id >= AUDIO_MAX_BACKENDS || !s_backends[backend_id].used) {
        return 0;
    }

    backend_activate(backend_id);
    desktop_audio_changed();
    return s_backend_running;
}

void audio_notify_hdmi_ready(void)
{
    int any_changed = 0;
    int first_plugged_hdmi = -1;
    int pref_match_hdmi = -1;

    for (int i = 0; i < AUDIO_MAX_BACKENDS; i++) {
        AudioBackend *b = &s_backends[i];
        if (!b->used || b->kind != AUDIO_BACK_HDMI || !b->ops.refresh) {
            continue;
        }

        char new_name[64];
        new_name[0] = 0;
        int plugged = b->ops.refresh(b->priv, new_name, sizeof new_name);

        if (new_name[0] && kstricmp(b->name, new_name) != 0) {
            kstrlcpy(b->name, new_name, sizeof b->name);
            any_changed = 1;
        }

        if (plugged > 0) {
            any_changed = 1;

            if (first_plugged_hdmi < 0) {
                first_plugged_hdmi = i;
            }

            if (s_pref_dev_name[0]) {
                if (!kstricmp(b->name, s_pref_dev_name) ||
                    (kstrnicmp(s_pref_dev_name, "NVIDIA HDMI/DP", 14) == 0 &&
                     kstrnicmp(b->name, "NVIDIA HDMI/DP", 14) == 0) ||
                    (kstrnicmp(s_pref_dev_name, "AMD HDMI/DP", 11) == 0 &&
                     kstrnicmp(b->name, "AMD HDMI/DP", 11) == 0)) {
                    pref_match_hdmi = i;
                }
            }
        }
    }

    if (pref_match_hdmi >= 0 && s_active_backend != pref_match_hdmi) {
        backend_activate(pref_match_hdmi);
        any_changed = 1;
    } else if (first_plugged_hdmi >= 0 && !s_pref_dev_name[0] &&
               s_active_backend != first_plugged_hdmi) {
        /* If no explicit output preference is saved and the current analog HDA
           device has no physical jack plugged in, switch to the active HDMI/DP monitor. */
        int cur_unplugged_analog = 0;

        if (s_active_backend >= 0 && s_backends[s_active_backend].used) {
            AudioBackend *cur = &s_backends[s_active_backend];
            if (cur->kind == AUDIO_BACK_HDA && cur->ops.is_plugged &&
                !cur->ops.is_plugged(cur->priv)) {
                cur_unplugged_analog = 1;
            }
        } else {
            cur_unplugged_analog = 1;
        }

        if (cur_unplugged_analog) {
            backend_activate(first_plugged_hdmi);
            any_changed = 1;
        }
    }

    if (any_changed) {
        desktop_audio_changed();
    }
}

u32 audio_get_master_vol(void) { return s_master_vol; }
void audio_set_master_vol(u32 v)
{
    s_master_vol = v > 100 ? 100 : v;
    desktop_audio_changed();
}
int audio_get_master_mute(void) { return s_master_mute; }
void audio_set_master_mute(int mute)
{
    s_master_mute = mute ? 1 : 0;
    desktop_audio_changed();
}

void audio_beep(u32 freq_hz, u32 duration_ms)
{
    if (freq_hz < 50) {
        freq_hz = 440;
    }

    if (freq_hz > 12000) {
        freq_hz = 12000;
    }

    if (duration_ms < 20) {
        duration_ms = 200;
    }

    if (duration_ms > 5000) {
        duration_ms = 5000;
    }

    /* step = (freq_hz * 256 * 2^24) / 48000 = (freq_hz << 32) / 48000 */
    s_beep_step = (u32)(((u64)freq_hz << 32) / AUDIO_MIX_RATE);
    s_beep_phase = 0;
    s_beep_rem = (u32)(((u64)duration_ms * AUDIO_MIX_RATE) / 1000u);
}

/* ----------------------------------------------------- Stream API */

static AudioStream *stream_for_caller(Process *caller, int sid)
{
    if (sid < 0 || sid >= AUDIO_MAX_STREAMS) {
        return NULL;
    }

    AudioStream *st = &s_streams[sid];
    if (!st->used || st->owner != caller) {
        return NULL;
    }

    return st;
}

static u64 s_stream_proc_lim_tick = 0;
static u64 s_stream_glob_lim_tick = 0;

int audio_stream_open(Process *owner, const AudioStreamFmt *fmt, u32 client_buf_frames)
{
    if (!fmt || fmt->rate < 8000 || fmt->rate > 192000 || fmt->channels == 0 || fmt->channels > 8) {
        return -1;
    }

    if (fmt->bits != 8 && fmt->bits != 16 && fmt->bits != 24 && fmt->bits != 32) {
        return -1;
    }

    int proc_cnt = 0;
    int sid = -1;
    for (int i = 0; i < AUDIO_MAX_STREAMS; i++) {
        if (s_streams[i].used) {
            if (owner && s_streams[i].owner == owner) {
                proc_cnt++;
            }
        } else if (sid < 0) {
            sid = i;
        }
    }

    if (owner && proc_cnt >= AUDIO_MAX_PROC_STREAMS) {
        if (!s_stream_proc_lim_tick || g_ticks - s_stream_proc_lim_tick >= 5 * HZ) {
            s_stream_proc_lim_tick = g_ticks ? g_ticks : 1;
            kprintf("audio: process %s reached stream limit (%d/%d)\n", owner->name, proc_cnt,
                    AUDIO_MAX_PROC_STREAMS);
        }

        return -1;
    }

    if (sid < 0) {
        if (!s_stream_glob_lim_tick || g_ticks - s_stream_glob_lim_tick >= 5 * HZ) {
            s_stream_glob_lim_tick = g_ticks ? g_ticks : 1;
            kprintf("audio: global stream table full (%d/%d)\n", AUDIO_MAX_STREAMS,
                    AUDIO_MAX_STREAMS);
        }

        return -1;
    }

    i16 *ring = (i16 *)pages_alloc(AUDIO_RING_PAGES, 1);
    if (!ring) {
        return -1;
    }

    AudioStream *st = &s_streams[sid];
    memset(st, 0, sizeof *st);
    st->used = 1;
    st->owner = owner;
    st->fmt = *fmt;

    /* Ensure the client buffer holds at least two 10 ms periods (one HDA/WASAPI
       segment refill plus one active period) so low-latency clients never starve. */
    const u32 min_mix_frames = 2u * AUDIO_PERIOD_FRAMES;
    u32 min_client_frames =
        (u32)(((u64)min_mix_frames * (u64)fmt->rate + (AUDIO_MIX_RATE - 1u)) / AUDIO_MIX_RATE);

    if (client_buf_frames == 0) {
        client_buf_frames = (u32)(((u64)fmt->rate * 40u) / 1000u);
    }

    if (client_buf_frames < min_client_frames) {
        client_buf_frames = min_client_frames;
    }

    u64 mix_frames = ((u64)client_buf_frames * AUDIO_MIX_RATE + fmt->rate - 1u) / fmt->rate;
    if (mix_frames < min_mix_frames) {
        mix_frames = min_mix_frames;
    }

    if (mix_frames > AUDIO_RING_FRAMES - 64) {
        mix_frames = AUDIO_RING_FRAMES - 64;
        client_buf_frames = (u32)((mix_frames * fmt->rate) / AUDIO_MIX_RATE);
    }

    st->client_buf_frames = client_buf_frames;
    st->mix_buf_frames = (u32)mix_frames;
    st->ring = ring;
    st->vol_l = 65536u;
    st->vol_r = 65536u;
    return sid;
}

void audio_stream_close(Process *caller, int sid)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st) {
        return;
    }

    i16 *ring = st->ring;
    memset(st, 0, sizeof *st);

    if (ring) {
        pages_free(ring, AUDIO_RING_PAGES);
    }
}

void audio_proc_exit(Process *p)
{
    if (!p) {
        return;
    }

    if (s_loop_owner == p) {
        audio_loopback_stop(p);
    }

    for (int i = 0; i < AUDIO_MAX_STREAMS; i++) {
        if (s_streams[i].used && s_streams[i].owner == p) {
            audio_stream_close(p, i);
        }
    }
}

int audio_loopback_start(Process *owner)
{
    if (!owner) {
        return 0;
    }

    if (s_loop_owner && s_loop_owner != owner) {
        return 0; /* already owned by another recorder */
    }

    if (!s_loop_ring) {
        s_loop_ring = (i16 *)pages_alloc(AUDIO_LOOP_PAGES, 1);
        if (!s_loop_ring) {
            return 0;
        }
    }

    s_loop_owner = owner;
    s_loop_rpos = 0;
    s_loop_wpos = 0;
    return 1;
}

void audio_loopback_stop(Process *owner)
{
    if (!s_loop_owner) {
        return;
    }

    if (owner && s_loop_owner != owner) {
        return;
    }

    s_loop_owner = NULL;
    s_loop_rpos = 0;
    s_loop_wpos = 0;

    if (s_loop_ring) {
        pages_free(s_loop_ring, AUDIO_LOOP_PAGES);
        s_loop_ring = NULL;
    }
}

u32 audio_loopback_read(Process *caller, i16 *out_lr, u32 max_frames)
{
    if (!caller || caller != s_loop_owner || !s_loop_ring || !out_lr || !max_frames) {
        return 0;
    }

    u64 avail = s_loop_wpos - s_loop_rpos;
    if (avail > AUDIO_LOOP_FRAMES) {
        s_loop_rpos = s_loop_wpos - AUDIO_LOOP_FRAMES;
        avail = AUDIO_LOOP_FRAMES;
    }

    u32 n = (avail < (u64)max_frames) ? (u32)avail : max_frames;
    u32 mask = AUDIO_LOOP_FRAMES - 1u;
    for (u32 i = 0; i < n; i++) {
        u32 idx = (u32)((s_loop_rpos + i) & mask) * 2u;
        out_lr[i * 2u + 0u] = s_loop_ring[idx + 0u];
        out_lr[i * 2u + 1u] = s_loop_ring[idx + 1u];
    }
    s_loop_rpos += n;
    return n;
}

int audio_stream_start(Process *caller, int sid)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st) {
        return 0;
    }

    st->playing = 1;

    if (st->event_handle && st->owner) {
        sync_event_set(st->owner, st->event_handle);
    }

    return 1;
}

int audio_stream_stop(Process *caller, int sid)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st) {
        return 0;
    }

    st->playing = 0;
    return 1;
}

int audio_stream_reset(Process *caller, int sid)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st) {
        return 0;
    }

    st->rpos = st->wpos;
    st->frames_played = 0;
    st->rs_phase = 0;
    st->rs_have_prev = 0;
    st->event_accum = 0;
    return 1;
}

int audio_stream_set_event(Process *caller, int sid, u64 event_handle)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st) {
        return 0;
    }

    st->event_handle = event_handle;
    return 1;
}

int audio_stream_set_volume(Process *caller, int sid, u32 vol_l_q16, u32 vol_r_q16, int mute)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st) {
        return 0;
    }

    st->vol_l = vol_l_q16 > 65536u ? 65536u : vol_l_q16;
    st->vol_r = vol_r_q16 > 65536u ? 65536u : vol_r_q16;

    if (mute >= 0) {
        st->mute = mute ? 1 : 0;
    }

    return 1;
}

int audio_stream_get_volume(Process *caller, int sid, u32 *vol_l_q16, u32 *vol_r_q16, int *mute)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st) {
        return 0;
    }

    if (vol_l_q16) {
        *vol_l_q16 = st->vol_l;
    }

    if (vol_r_q16) {
        *vol_r_q16 = st->vol_r;
    }

    if (mute) {
        *mute = st->mute;
    }

    return 1;
}

u32 audio_stream_write(Process *caller, int sid, const void *data, u32 src_frames)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st || src_frames == 0) {
        return 0;
    }

    u64 queued = st->wpos - st->rpos;

    u32 free_mix = queued < AUDIO_RING_FRAMES ? (u32)(AUDIO_RING_FRAMES - queued) : 0;
    if (free_mix == 0) {
        return 0;
    }

    /* Fast path: native 48 kHz */
    if (st->fmt.rate == AUDIO_MIX_RATE) {
        u32 n = src_frames < free_mix ? src_frames : free_mix;
        u32 w = (u32)(st->wpos & (AUDIO_RING_FRAMES - 1u));

        if (!data) {
            for (u32 i = 0; i < n; i++) {
                u32 idx = (w + i) & (AUDIO_RING_FRAMES - 1u);
                st->ring[idx * 2] = 0;
                st->ring[idx * 2 + 1] = 0;
            }
        } else if (st->fmt.channels == 2 && st->fmt.bits == 16 && !st->fmt.is_float) {
            const i16 *src = (const i16 *)data;

            u32 first = AUDIO_RING_FRAMES - w;
            if (first > n) {
                first = n;
            }

            memcpy(&st->ring[w * 2], src, (usize)first * 4u);

            if (n > first) {
                memcpy(&st->ring[0], src + first * 2, (usize)(n - first) * 4u);
            }
        } else if (st->fmt.channels == 2 && st->fmt.bits == 32 && st->fmt.is_float) {
            const u32 *src = (const u32 *)data;
            for (u32 i = 0; i < n; i++) {
                u32 idx = (w + i) & (AUDIO_RING_FRAMES - 1u);
                st->ring[idx * 2] = audio_f32_to_i16(src[i * 2]);
                st->ring[idx * 2 + 1] = audio_f32_to_i16(src[i * 2 + 1]);
            }
        } else {
            const u8 *src = (const u8 *)data;
            u32 stride = (u32)st->fmt.channels * (st->fmt.bits >> 3);
            for (u32 i = 0; i < n; i++) {
                i16 l, r;
                decode_frame_lr(src + (usize)i * stride, &st->fmt, &l, &r);
                u32 idx = (w + i) & (AUDIO_RING_FRAMES - 1u);
                st->ring[idx * 2] = l;
                st->ring[idx * 2 + 1] = r;
            }
        }

        st->wpos += n;
        return n;
    }

    /* Resampled path: 16.16 fixed-point linear interpolation from fmt.rate -> 48000 Hz */
    u32 step = (u32)(((u64)st->fmt.rate << 16) / AUDIO_MIX_RATE);
    if (step == 0) {
        step = 1;
    }

    const u8 *src = (const u8 *)data;
    u32 stride = (u32)st->fmt.channels * (st->fmt.bits >> 3);
    u64 phase = (u64)st->rs_phase;
    u32 out_written = 0;

    while (out_written < free_mix) {
        u64 si64 = phase >> 16;
        if (si64 >= (u64)src_frames) {
            break;
        }

        u32 si = (u32)si64;
        u32 frac = (u32)(phase & 0xFFFFu);

        i16 l0, r0, l1, r1;

        if (!src) {
            l0 = r0 = l1 = r1 = 0;
        } else {
            if (si == 0 && st->rs_have_prev) {
                l0 = st->rs_prev_l;
                r0 = st->rs_prev_r;
            } else {
                u32 idx0 = si > 0 ? si - 1u : 0u;
                decode_frame_lr(src + (usize)idx0 * stride, &st->fmt, &l0, &r0);
            }

            decode_frame_lr(src + (usize)si * stride, &st->fmt, &l1, &r1);
        }

        i16 ol = (i16)((i32)l0 + (i32)(((i64)((i32)l1 - (i32)l0) * (i64)frac) >> 16));
        i16 or_ = (i16)((i32)r0 + (i32)(((i64)((i32)r1 - (i32)r0) * (i64)frac) >> 16));

        u32 idx = (u32)((st->wpos + out_written) & (AUDIO_RING_FRAMES - 1u));
        st->ring[idx * 2] = ol;
        st->ring[idx * 2 + 1] = or_;
        out_written++;
        phase += (u64)step;
    }

    u64 consumed64 = phase >> 16;

    u32 consumed_src = consumed64 > (u64)src_frames ? src_frames : (u32)consumed64;
    if (consumed_src > 0) {
        if (src) {
            decode_frame_lr(src + (usize)(consumed_src - 1u) * stride, &st->fmt, &st->rs_prev_l,
                            &st->rs_prev_r);
        } else {
            st->rs_prev_l = 0;
            st->rs_prev_r = 0;
        }

        st->rs_have_prev = 1;
    }

    st->rs_phase = (u32)(phase - ((u64)consumed_src << 16));
    st->wpos += out_written;
    return consumed_src;
}

u32 audio_stream_padding(Process *caller, int sid)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st) {
        return 0;
    }

    u64 q = st->wpos - st->rpos;

    if (st->fmt.rate == AUDIO_MIX_RATE) {
        return q > st->client_buf_frames ? st->client_buf_frames : (u32)q;
    }

    u64 cp = (q * st->fmt.rate) / AUDIO_MIX_RATE;
    return cp > st->client_buf_frames ? st->client_buf_frames : (u32)cp;
}

u32 audio_stream_buf_frames(Process *caller, int sid)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st) {
        return 0;
    }

    return st->client_buf_frames;
}

u64 audio_stream_frames_played(Process *caller, int sid)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st) {
        return 0;
    }

    if (st->fmt.rate == AUDIO_MIX_RATE) {
        return st->frames_played;
    }

    return (st->frames_played * st->fmt.rate) / AUDIO_MIX_RATE;
}

u32 audio_stream_rate(Process *caller, int sid)
{
    AudioStream *st = stream_for_caller(caller, sid);
    if (!st) {
        return AUDIO_MIX_RATE;
    }

    return st->fmt.rate;
}

/* ----------------------------------------------------- Software Mixer */

void audio_mix_frames(i16 *out_lr, u32 nframes)
{
    if (!out_lr || nframes == 0) {
        return;
    }

    s_total_mixed_frames += nframes;

    /* Check if anything is active to avoid unnecessary work */
    int any = (s_beep_rem > 0);
    for (int i = 0; !any && i < AUDIO_MAX_STREAMS; i++) {
        if (s_streams[i].used && s_streams[i].playing) {
            any = 1;
        }
    }

    if (!any) {
        memset(out_lr, 0, (usize)nframes * 4u);

        if (s_loop_owner && s_loop_ring) {
            u32 mask = AUDIO_LOOP_FRAMES - 1u;
            for (u32 i = 0; i < nframes; i++) {
                u32 idx = (u32)((s_loop_wpos + i) & mask) * 2u;
                s_loop_ring[idx + 0u] = 0;
                s_loop_ring[idx + 1u] = 0;
            }
            s_loop_wpos += nframes;

            if (s_loop_wpos - s_loop_rpos > AUDIO_LOOP_FRAMES) {
                s_loop_rpos = s_loop_wpos - AUDIO_LOOP_FRAMES;
            }
        }

        return;
    }

    /* Master gain in Q16 (0..65536) */
    i32 mgain = s_master_mute ? 0 : (i32)((s_master_vol * 65536u) / 100u);

    /* Mix in chunks of 64 frames to keep kernel stack usage tiny (512 bytes) */
    i32 acc[128]; /* 64 stereo frames */
    u32 done = 0;
    while (done < nframes) {
        u32 chunk = nframes - done;
        if (chunk > 64u) {
            chunk = 64u;
        }

        memset(acc, 0, (usize)chunk * 8u);

        for (int s = 0; s < AUDIO_MAX_STREAMS; s++) {
            AudioStream *st = &s_streams[s];
            if (!st->used || !st->playing) {
                continue;
            }

            u64 avail = st->wpos - st->rpos;

            u32 take = avail < chunk ? (u32)avail : chunk;
            if (take > 0) {
                if (!st->mute && mgain > 0) {
                    i32 gl = (i32)(((u64)st->vol_l * (u64)mgain) >> 16);
                    i32 gr = (i32)(((u64)st->vol_r * (u64)mgain) >> 16);
                    u32 r = (u32)(st->rpos & (AUDIO_RING_FRAMES - 1u));
                    for (u32 i = 0; i < take; i++) {
                        u32 idx = (r + i) & (AUDIO_RING_FRAMES - 1u);
                        acc[i * 2] += ((i32)st->ring[idx * 2] * gl) >> 16;
                        acc[i * 2 + 1] += ((i32)st->ring[idx * 2 + 1] * gr) >> 16;
                    }
                }

                st->rpos += take;
            }

            st->frames_played += chunk;
            st->event_accum += chunk;
        }

        if (s_beep_rem > 0) {
            u32 btake = s_beep_rem < chunk ? s_beep_rem : chunk;
            /* Beep at ~35% amplitude * master volume */
            i32 bgain = (mgain * 35) / 100;
            for (u32 i = 0; i < btake; i++) {
                i32 sample = ((i32)s_sine256[s_beep_phase >> 24] * bgain) >> 16;
                acc[i * 2] += sample;
                acc[i * 2 + 1] += sample;
                s_beep_phase += s_beep_step;
            }
            s_beep_rem -= btake;
        }

        i16 *dst = out_lr + done * 2;
        for (u32 i = 0; i < chunk * 2; i++) {
            dst[i] = clamp_i16(acc[i]);
        }

        if (s_loop_owner && s_loop_ring) {
            u32 mask = AUDIO_LOOP_FRAMES - 1u;
            for (u32 i = 0; i < chunk; i++) {
                u32 idx = (u32)((s_loop_wpos + i) & mask) * 2u;
                s_loop_ring[idx + 0u] = dst[i * 2u + 0u];
                s_loop_ring[idx + 1u] = dst[i * 2u + 1u];
            }
            s_loop_wpos += chunk;

            if (s_loop_wpos - s_loop_rpos > AUDIO_LOOP_FRAMES) {
                s_loop_rpos = s_loop_wpos - AUDIO_LOOP_FRAMES;
            }
        }

        done += chunk;
    }

    /* Signal event-driven WASAPI clients when a period has elapsed or buffer has room */
    for (int s = 0; s < AUDIO_MAX_STREAMS; s++) {
        AudioStream *st = &s_streams[s];
        if (!st->used || !st->playing || !st->event_handle || !st->owner) {
            continue;
        }

        u32 period = st->mix_buf_frames / 2;
        if (period > AUDIO_PERIOD_FRAMES) {
            period = AUDIO_PERIOD_FRAMES;
        }

        if (period < 128) {
            period = 128;
        }

        if (st->event_accum >= period) {
            st->event_accum -= period;

            if (st->event_accum > period) {
                st->event_accum = period;
            }

            sync_event_set(st->owner, st->event_handle);
        }
    }
}

/* ----------------------------------------------------- Init & Shell Command */

void audio_init(void)
{
    memset(s_backends, 0, sizeof s_backends);
    memset(s_streams, 0, sizeof s_streams);
    s_active_backend = -1;
    s_backend_running = 0;
    s_master_vol = 85;
    s_master_mute = 0;
    s_total_mixed_frames = 0;
    hda_init();
}

void audio_kexec_quiesce(void)
{
    if (s_active_backend >= 0 && s_backend_running) {
        AudioBackend *b = &s_backends[s_active_backend];
        if (b->used && b->ops.stop) {
            b->ops.stop(b->priv);
        }

        s_backend_running = 0;
    }

    for (int i = 0; i < AUDIO_MAX_BACKENDS; i++) {
        if (s_backends[i].used && s_backends[i].ops.quiesce) {
            s_backends[i].ops.quiesce(s_backends[i].priv);
        }
    }
}

static u32 parse_u32_simple(const char *s, const char **end_out)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    u32 v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (u32)(*s - '0');
        s++;
    }

    if (end_out) {
        *end_out = s;
    }

    return v;
}

void audio_cmd(const char *args)
{
    while (args && (*args == ' ' || *args == '\t')) {
        args++;
    }

    if (args && kstrnicmp(args, "beep", 4) == 0 && (args[4] == 0 || args[4] == ' ')) {
        const char *p = args + 4;
        u32 hz = parse_u32_simple(p, &p);
        u32 ms = parse_u32_simple(p, &p);

        if (hz == 0) {
            hz = 440;
        }

        if (ms == 0) {
            ms = 300;
        }

        if (!audio_has_device()) {
            kprintf("audio: no output device active\n");
            return;
        }

        audio_beep(hz, ms);
        kprintf("audio: beep %u Hz for %u ms\n", hz, ms);
        return;
    }

    if (args && kstrnicmp(args, "vol", 3) == 0 && (args[3] == 0 || args[3] == ' ')) {
        const char *p = args + 3;
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (*p == 0) {
            kprintf("audio: volume %u%% (%s)\n", s_master_vol, s_master_mute ? "muted" : "unmuted");
            return;
        }

        if (kstricmp(p, "mute") == 0) {
            s_master_mute = 1;
            kprintf("audio: muted\n");
            return;
        }

        if (kstricmp(p, "unmute") == 0) {
            s_master_mute = 0;
            kprintf("audio: unmuted\n");
            return;
        }

        u32 v = parse_u32_simple(p, NULL);
        audio_set_master_vol(v);
        s_master_mute = 0;
        kprintf("audio: volume set to %u%%\n", s_master_vol);
        return;
    }

    if (args && kstricmp(args, "diag") == 0) {
        int any = 0;
        for (int i = 0; i < AUDIO_MAX_BACKENDS; i++) {
            if (!s_backends[i].used) {
                continue;
            }

            any = 1;

            if (s_backends[i].ops.diag) {
                s_backends[i].ops.diag(s_backends[i].priv);
            } else if (s_backends[i].ops.dump) {
                s_backends[i].ops.dump(s_backends[i].priv);
            }
        }

        if (!any) {
            kprintf("audio diag: no audio output backends registered\n");
        }

        return;
    }

    if (args && kstrnicmp(args, "dev", 3) == 0 && args[3] == ' ') {
        u32 id = parse_u32_simple(args + 4, NULL);
        if (!audio_select_backend((int)id)) {
            kprintf("audio: invalid device index %u\n", id);
        }

        return;
    }

    kprintf("PetraOS Audio: mix 48000 Hz stereo 16-bit, volume %u%%%s, mixed %llu frames\n",
            s_master_vol, s_master_mute ? " (MUTED)" : "", s_total_mixed_frames);
    int found = 0;
    for (int i = 0; i < AUDIO_MAX_BACKENDS; i++) {
        if (!s_backends[i].used) {
            continue;
        }

        found++;
        AudioBackend *b = &s_backends[i];
        kprintf("  [%d] %s %s (%u Hz, %uch, %u-bit)\n", i, (i == s_active_backend) ? "*" : " ",
                b->name, b->rate, b->channels, b->bits);

        if (b->ops.dump) {
            b->ops.dump(b->priv);
        }
    }

    if (!found) {
        kprintf("  (no audio output hardware detected)\n");
    }

    int active_streams = 0;
    for (int i = 0; i < AUDIO_MAX_STREAMS; i++) {
        if (!s_streams[i].used) {
            continue;
        }

        active_streams++;
        AudioStream *st = &s_streams[i];
        kprintf("  stream %d: %s %u Hz %uch %u-bit%s %s queued=%llu played=%llu\n", i,
                st->owner ? st->owner->name : "kernel", st->fmt.rate, st->fmt.channels,
                st->fmt.bits, st->fmt.is_float ? "f" : "", st->playing ? "PLAY" : "STOP",
                st->wpos - st->rpos, st->frames_played);
    }

    if (active_streams == 0) {
        kprintf("  (0 active streams)\n");
    }
}
