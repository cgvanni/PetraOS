/* audio.h -- Kernel audio mixer, pluggable output backends (USB Audio UAC1/UAC2
 * and Intel HD Audio), and stream interface for Win32 WASAPI / WinMM.
 *
 * Internal mix format is fixed at 48,000 Hz, 2-channel stereo, signed 16-bit PCM.
 * All kernel mixing, volume scaling, resampling, and IEEE-754 float32 conversion
 * use pure integer / fixed-point arithmetic (no FPU/SSE in kernel code).
 */
#pragma once
#include "kernel.h"

struct Process;

#define AUDIO_MIX_RATE          48000u
#define AUDIO_MIX_CHANNELS      2u
#define AUDIO_MAX_STREAMS       128
#define AUDIO_MAX_PROC_STREAMS  6
#define AUDIO_MAX_BACKENDS      4
#define AUDIO_RING_FRAMES    16384u  /* 16384 stereo i16 frames = 64 KB = 341.3 ms */
#define AUDIO_RING_PAGES     16u     /* 16 * 4096 = 65536 bytes */
#define AUDIO_PERIOD_FRAMES  480u    /* 10 ms default WASAPI period at 48 kHz */

typedef enum AudioBackendKind {
    AUDIO_BACK_NONE = 0,
    AUDIO_BACK_HDA  = 1,
    AUDIO_BACK_USB  = 2,
    AUDIO_BACK_HDMI = 3,
} AudioBackendKind;

typedef struct AudioBackendOps {
    int  (*start)(void *priv);
    void (*stop)(void *priv);
    void (*dump)(void *priv);
    void (*diag)(void *priv);
    void (*quiesce)(void *priv);
    int  (*refresh)(void *priv, char *name_out, usize name_cap);
    int  (*is_plugged)(void *priv);
} AudioBackendOps;

typedef struct AudioBackendInfo {
    int              id;
    AudioBackendKind kind;
    char             name[64];
    u32              rate;
    u8               channels;
    u8               bits;
    int              active;
} AudioBackendInfo;

/* Sample format submitted by a stream client (WASAPI / WinMM). */
typedef struct AudioStreamFmt {
    u32 rate;           /* e.g. 48000, 44100, 22050, 96000 */
    u16 channels;       /* 1 or 2 (or >2, downmixed to stereo) */
    u16 bits;           /* 8, 16, 24, or 32 */
    u8  is_float;       /* 1 = IEEE-754 float32, 0 = signed PCM (or unsigned 8-bit) */
} AudioStreamFmt;

/* Initialization, lifecycle, and shell diagnostics. */
void audio_init(void);
void audio_load_config(void);
void audio_proc_exit(struct Process *p);
void audio_cmd(const char *args);
void audio_kexec_quiesce(void);

/* Backend registration (called by hda.c and xhci_audio.inl). */
int  audio_has_free_backend_slot(void);
int  audio_register_backend(AudioBackendKind kind, const char *name,
                            u32 rate, u8 channels, u8 bits,
                            const AudioBackendOps *ops, void *priv);
void audio_unregister_backend(int backend_id);
int  audio_has_device(void);
int  audio_get_active_backend(AudioBackendInfo *out);
int  audio_enum_backends(AudioBackendInfo *out, int max_count);
int  audio_active_stream_count(void);
int  audio_select_backend(int backend_id);
void audio_notify_hdmi_ready(void);

/* Master volume (0..100) and mute (0/1). */
u32  audio_get_master_vol(void);
void audio_set_master_vol(u32 vol_0_100);
int  audio_get_master_mute(void);
void audio_set_master_mute(int mute);

/* Built-in test tone (non-blocking, mixed into output stream). */
void audio_beep(u32 freq_hz, u32 duration_ms);

/* Called by active hardware backend (HDA or USB Audio) to fill `nframes` stereo i16 frames. */
void audio_mix_frames(i16 *out_lr, u32 nframes);

/* System audio loopback tap (post-mix 48 kHz stereo i16 PCM for screen recorder). */
int  audio_loopback_start(struct Process *owner);
void audio_loopback_stop(struct Process *owner);
u32  audio_loopback_read(struct Process *caller, i16 *out_lr, u32 max_frames);

/* Pure integer IEEE-754 float32 bit-pattern -> i16 PCM conversion. */
i16  audio_f32_to_i16(u32 bits);

/* Stream management (used by win32_audio.c for WASAPI and WinMM). */
int  audio_stream_open(struct Process *owner, const AudioStreamFmt *fmt, u32 client_buf_frames);
void audio_stream_close(struct Process *caller, int sid);
int  audio_stream_start(struct Process *caller, int sid);
int  audio_stream_stop(struct Process *caller, int sid);
int  audio_stream_reset(struct Process *caller, int sid);
int  audio_stream_set_event(struct Process *caller, int sid, u64 event_handle);
int  audio_stream_set_volume(struct Process *caller, int sid, u32 vol_l_q16, u32 vol_r_q16, int mute);
int  audio_stream_get_volume(struct Process *caller, int sid, u32 *vol_l_q16, u32 *vol_r_q16, int *mute);

/* Write `src_frames` in stream's native format (or silence if `data == NULL`) into stream ring.
 * Returns number of source frames accepted. */
u32  audio_stream_write(struct Process *caller, int sid, const void *data, u32 src_frames);

/* Query stream buffer state in client-rate frames. */
u32  audio_stream_padding(struct Process *caller, int sid);
u32  audio_stream_buf_frames(struct Process *caller, int sid);
u64  audio_stream_frames_played(struct Process *caller, int sid);
u32  audio_stream_rate(struct Process *caller, int sid);

/* HDA bus controller driver registration hook (hda.c). */
void hda_init(void);
