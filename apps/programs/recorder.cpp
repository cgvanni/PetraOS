/* recorder.cpp -- Built-in OS-level HD Screen Recorder for PetraOS.
 *
 * Captures the composited screen via PetraCaptureFrame (non-blocking MEC0
 * BGRA->I420 + SDMA0 on AMD GPU, or CPU fallback in QEMU) + system audio via
 * PetraCaptureAudio (48 kHz stereo post-mix kernel loopback), encodes royalty-free
 * VP9 (libvpx screen-content realtime + row-MT) + Opus (libopus 48 kHz stereo)
 * into standard .webm files in C:\Videos\.
 *
 * Hotkeys: Alt+F9 or Win+Shift+R (global OS toggle), or click taskbar REC icon.
 * Headless test: recorder.exe --selftest <out.webm>
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <deque>
#include <utility>
#include <vector>

#include "vpx/vpx_encoder.h"
#include "vpx/vp8cx.h"
#include "vpx/vpx_decoder.h"
#include "vpx/vp8dx.h"
#include "opus.h"
#include "webm_io.h"
#define UI_COLORS_ONLY
#include "ui.h"

/* ----------------------------------------------------- Kernel Capture ABI */

struct PetraCapInfo {
    DWORD width;
    DWORD height;
    DWORD yuv_bytes;
    DWORD audio_rate;
    DWORD audio_channels;
    DWORD gpu_accel;
    DWORD audio_ok;
    DWORD reserved;
};

typedef BOOL(WINAPI *PFN_CapStart)(DWORD, DWORD, PetraCapInfo *);
typedef BOOL(WINAPI *PFN_CapFrame)(void *, DWORD, ULONGLONG *, DWORD *, DWORD *);
typedef BOOL(WINAPI *PFN_CapAudio)(void *, DWORD, DWORD *);
typedef BOOL(WINAPI *PFN_CapStop)(void);
typedef DWORD(WINAPI *PFN_CapSetState)(DWORD, DWORD);

static PFN_CapStart g_pCapStart;
static PFN_CapFrame g_pCapFrame;
static PFN_CapAudio g_pCapAudio;
static PFN_CapStop g_pCapStop;
static PFN_CapSetState g_pCapSetState;

static bool init_capture_api()
{
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (!k32) {
        return false;
    }

    g_pCapStart = (PFN_CapStart)GetProcAddress(k32, "PetraCaptureStart");
    g_pCapFrame = (PFN_CapFrame)GetProcAddress(k32, "PetraCaptureFrame");
    g_pCapAudio = (PFN_CapAudio)GetProcAddress(k32, "PetraCaptureAudio");
    g_pCapStop = (PFN_CapStop)GetProcAddress(k32, "PetraCaptureStop");
    g_pCapSetState = (PFN_CapSetState)GetProcAddress(k32, "PetraCaptureSetState");
    return g_pCapStart && g_pCapFrame && g_pCapAudio && g_pCapStop && g_pCapSetState;
}

static uint64_t now_us()
{
    static LARGE_INTEGER freq = {};
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
    }

    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    uint64_t f = freq.QuadPart ? (uint64_t)freq.QuadPart : 1000000ull;
    uint64_t c = (uint64_t)cnt.QuadPart;
    return (c / f) * 1000000ull + ((c % f) * 1000000ull) / f;
}

/* ----------------------------------------------------- VP9 Encoder Setup */

static bool init_vp9_encoder(vpx_codec_ctx_t &enc, uint32_t w, uint32_t h, uint32_t fps,
                             int threads)
{
    vpx_codec_enc_cfg_t cfg;

    if (vpx_codec_enc_config_default(vpx_codec_vp9_cx(), &cfg, 0) != VPX_CODEC_OK) {
        return false;
    }

    cfg.g_w = w;
    cfg.g_h = h;
    cfg.g_timebase.num = 1;
    cfg.g_timebase.den = 1000;
    cfg.g_threads = (unsigned int)threads;
    cfg.g_pass = VPX_RC_ONE_PASS;
    cfg.g_lag_in_frames = 0;
    cfg.g_error_resilient = 0;
    cfg.rc_end_usage = VPX_CBR;
    cfg.rc_min_quantizer = 8;
    cfg.rc_max_quantizer = 32;
    cfg.rc_target_bitrate = (w >= 2560u) ? 20000u : 8000u;
    cfg.rc_undershoot_pct = 50;
    cfg.rc_overshoot_pct = 50;
    cfg.rc_buf_sz = 1000;
    cfg.rc_buf_initial_sz = 500;
    cfg.rc_buf_optimal_sz = 600;
    cfg.kf_mode = VPX_KF_AUTO;
    cfg.kf_min_dist = 0;
    cfg.kf_max_dist = fps * 5u;

    if (vpx_codec_enc_init(&enc, vpx_codec_vp9_cx(), &cfg, 0) != VPX_CODEC_OK) {
        return false;
    }

    int cpu_used = (fps >= 60u && w >= 2560u) ? 8 : 7;

    int tile_cols = (w >= 2560u) ? 3 : ((w >= 1024u) ? 2 : 1);
    if (vpx_codec_control(&enc, VP8E_SET_CPUUSED, cpu_used) != VPX_CODEC_OK ||
        vpx_codec_control(&enc, VP8E_SET_MAX_INTRA_BITRATE_PCT, 2000) != VPX_CODEC_OK ||
        vpx_codec_control(&enc, VP9E_SET_COLOR_SPACE, VPX_CS_BT_601) != VPX_CODEC_OK ||
        vpx_codec_control(&enc, VP9E_SET_TUNE_CONTENT, VP9E_CONTENT_SCREEN) != VPX_CODEC_OK ||
        vpx_codec_control(&enc, VP9E_SET_TILE_COLUMNS, tile_cols) != VPX_CODEC_OK ||
        vpx_codec_control(&enc, VP9E_SET_ROW_MT, 1) != VPX_CODEC_OK ||
        vpx_codec_control(&enc, VP9E_SET_FRAME_PARALLEL_DECODING, 1) != VPX_CODEC_OK ||
        vpx_codec_control(&enc, VP9E_SET_AQ_MODE, 3) != VPX_CODEC_OK) {
        vpx_codec_destroy(&enc);
        return false;
    }

    return true;
}

/* ----------------------------------------------------- Recording Engine */

static constexpr int RING_SLOTS = 6;
static constexpr size_t WRITE_Q_MAX_BYTES = 64u * 1024u * 1024u;
static constexpr uint32_t OPUS_FRAME_SAMPLES = 960u; /* 20 ms @ 48 kHz */

struct RawFrameSlot {
    std::vector<uint8_t> yuv;
    uint64_t ts_us = 0;
    uint32_t w = 0, h = 0;
    bool ready = false;
};

struct WritePkt {
    std::vector<uint8_t> data;
    uint64_t ts_ms = 0;
    bool is_video = false;
    bool is_key = false;
};

struct SessionCtrl {
    volatile LONG stop_req = 0;
    volatile LONG write_err = 0;
    volatile LONG refcnt = 0;
};

static void release_ctrl(SessionCtrl *c)
{
    if (c && InterlockedDecrement(&c->refcnt) == 0) {
        delete c;
    }
}

struct RecSession {
    volatile LONG active = 0;
    volatile LONG frames_enc = 0;
    volatile LONG frames_drop = 0;
    volatile LONG elapsed_sec = 0;
    uint64_t bytes_out = 0;
    uint64_t cap_us_sum = 0, cap_cnt = 0;
    uint64_t enc_us_sum = 0, enc_cnt = 0;
    uint64_t aud_frames_got = 0, aud_pkts_out = 0;

    DWORD scale_shift = 0; /* 0 = Native, 1 = HD half-res */
    DWORD target_fps = 30;
    bool want_audio = true;
    bool auto_path = true;
    bool cap_started = false;
    PetraCapInfo info = {};
    char out_path[MAX_PATH] = {};
    char err_msg[160] = {};

    CRITICAL_SECTION cs;
    HANDLE ev_frame = NULL;
    RawFrameSlot ring[RING_SLOTS];
    int r_head = 0, r_tail = 0, r_cnt = 0;

    CRITICAL_SECTION w_cs;
    HANDLE ev_write = NULL;
    HANDLE ev_write_space = NULL;
    std::deque<WritePkt> write_q;
    size_t write_q_bytes = 0;
    bool write_eof = false;
    webm::Muxer mux;

    SessionCtrl *cur_ctrl = NULL;
    HANDLE th_cap = NULL;
    HANDLE th_enc = NULL;
    HANDLE th_wr = NULL;
};

static RecSession g_rec;
static HWND g_hwnd = NULL;
static char g_last_file[MAX_PATH] = {};
static DWORD g_last_toggle_seq = 0;
static constexpr UINT WM_REC_AUTOSTOP = WM_APP + 1;

static void set_err_msg(const char *msg)
{
    EnterCriticalSection(&g_rec.cs);
    snprintf(g_rec.err_msg, sizeof g_rec.err_msg, "%s", msg ? msg : "");
    LeaveCriticalSection(&g_rec.cs);
}

static void on_enc_auto_stop(SessionCtrl *ctrl)
{
    InterlockedExchange(&ctrl->stop_req, 1);
    SetEvent(g_rec.ev_frame);
    SetEvent(g_rec.ev_write);
    SetEvent(g_rec.ev_write_space);
    InterlockedExchange(&g_rec.active, 0);
    (void)g_pCapSetState(0, 0);

    if (g_hwnd) {
        PostMessageA(g_hwnd, WM_REC_AUTOSTOP, 0, 0);
    }
}

static void make_output_path(char *out, size_t cap)
{
    CreateDirectoryA("C:\\Videos", NULL);
    SYSTEMTIME st;
    GetLocalTime(&st);
    snprintf(out, cap, "C:\\Videos\\petra-%04u%02u%02u-%02u%02u%02u.webm", st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond);
}

static bool open_mux_file(webm::Muxer &mux, char *path_buf, size_t cap, bool create_new, uint32_t w,
                          uint32_t h, uint32_t rate, uint32_t ch, uint16_t preskip, bool audio_en)
{
    if (!create_new) {
        return mux.open(path_buf, w, h, rate, ch, preskip, audio_en, false);
    }

    if (mux.open(path_buf, w, h, rate, ch, preskip, audio_en, true)) {
        return true;
    }

    if (mux.last_err_ != ERROR_FILE_EXISTS) {
        return false;
    }

    char base[MAX_PATH];
    snprintf(base, sizeof base, "%s", path_buf);

    size_t blen = strlen(base);
    if (blen >= 5 && _stricmp(base + blen - 5, ".webm") == 0) {
        base[blen - 5] = '\0';
    }

    for (int idx = 1; idx <= 99; idx++) {
        char cand[MAX_PATH];
        snprintf(cand, sizeof cand, "%s_%d.webm", base, idx);

        if (mux.open(cand, w, h, rate, ch, preskip, audio_en, true)) {
            snprintf(path_buf, cap, "%s", cand);
            return true;
        }

        if (mux.last_err_ != ERROR_FILE_EXISTS) {
            return false;
        }
    }
    return false;
}

static DWORD WINAPI capture_thread_fn(LPVOID arg)
{
    SessionCtrl *ctrl = (SessionCtrl *)arg;
    uint32_t yuv_cap = g_rec.info.yuv_bytes;
    std::vector<uint8_t> scratch(yuv_cap);
    uint64_t period_us = 1000000ull / (g_rec.target_fps ? g_rec.target_fps : 30u);
    uint64_t next_us = now_us();

    while (!InterlockedCompareExchange(&ctrl->stop_req, 0, 0)) {
        uint64_t cur = now_us();
        if (cur < next_us) {
            uint64_t wait_us = next_us - cur;

            DWORD ms = (DWORD)(wait_us / 1000ull);
            if (ms > 0) {
                Sleep(ms > 20 ? 20 : ms);
            } else {
                Sleep(0);
            }

            continue;
        }

        next_us += period_us;

        if (cur > next_us + period_us * 2ull) {
            next_us = cur + period_us;
        }

        ULONGLONG ts = 0;
        DWORD ow = 0, oh = 0;
        uint64_t ct0 = now_us();
        BOOL ok_f = g_pCapFrame(scratch.data(), yuv_cap, &ts, &ow, &oh);
        g_rec.cap_us_sum += now_us() - ct0;
        g_rec.cap_cnt++;

        if (!ok_f) {
            Sleep(2);
            continue;
        }

        if (ow != g_rec.info.width || oh != g_rec.info.height) {
            continue;
        }

        EnterCriticalSection(&g_rec.cs);

        if (g_rec.r_cnt >= RING_SLOTS) {
            InterlockedIncrement(&g_rec.frames_drop);
        } else {
            RawFrameSlot &sl = g_rec.ring[g_rec.r_tail];
            sl.yuv.swap(scratch);
            sl.ts_us = ts ? (uint64_t)ts : now_us();
            sl.w = ow;
            sl.h = oh;
            sl.ready = true;
            g_rec.r_tail = (g_rec.r_tail + 1) % RING_SLOTS;
            g_rec.r_cnt++;
            SetEvent(g_rec.ev_frame);
        }

        LeaveCriticalSection(&g_rec.cs);

        if (scratch.size() < yuv_cap) {
            scratch.resize(yuv_cap);
        }
    }
    SetEvent(g_rec.ev_frame);
    release_ctrl(ctrl);
    return 0;
}

static bool enqueue_write_pkt(SessionCtrl *ctrl, WritePkt &&pkt)
{
    size_t sz = pkt.data.size();
    for (;;) {
        if (InterlockedCompareExchange(&ctrl->write_err, 0, 0)) {
            return false;
        }

        EnterCriticalSection(&g_rec.w_cs);

        if (g_rec.write_q_bytes + sz <= WRITE_Q_MAX_BYTES || g_rec.write_q.empty()) {
            g_rec.write_q_bytes += sz;
            g_rec.write_q.push_back(std::move(pkt));
            LeaveCriticalSection(&g_rec.w_cs);
            SetEvent(g_rec.ev_write);
            return true;
        }

        LeaveCriticalSection(&g_rec.w_cs);
        WaitForSingleObject(g_rec.ev_write_space, 25);
    }
}

static DWORD WINAPI writer_thread_fn(LPVOID arg)
{
    SessionCtrl *ctrl = (SessionCtrl *)arg;
    bool write_failed = false;

    for (;;) {
        WritePkt pkt;
        bool have = false;
        bool done = false;
        EnterCriticalSection(&g_rec.w_cs);

        if (!g_rec.write_q.empty()) {
            pkt = std::move(g_rec.write_q.front());
            g_rec.write_q.pop_front();

            if (g_rec.write_q_bytes >= pkt.data.size()) {
                g_rec.write_q_bytes -= pkt.data.size();
            } else {
                g_rec.write_q_bytes = 0;
            }

            have = true;
            SetEvent(g_rec.ev_write_space);
        } else if (g_rec.write_eof) {
            done = true;
        }

        LeaveCriticalSection(&g_rec.w_cs);

        if (!have) {
            if (done) {
                break;
            }

            WaitForSingleObject(g_rec.ev_write, 25);
            continue;
        }

        if (!write_failed) {
            bool ok = pkt.is_video
                          ? g_rec.mux.write_video_vp9(pkt.data.data(), pkt.data.size(), pkt.ts_ms,
                                                      pkt.is_key)
                          : g_rec.mux.write_audio_opus(pkt.data.data(), pkt.data.size(), pkt.ts_ms);
            g_rec.bytes_out = g_rec.mux.bytes_written();

            if (!ok) {
                write_failed = true;
                InterlockedExchange(&ctrl->write_err, 1);
                set_err_msg("Disk full or write error - stopping recording");
                on_enc_auto_stop(ctrl);
            }
        }
    }

    bool fin_ok = g_rec.mux.finalize();
    bool salvaged = g_rec.mux.salvaged();
    g_rec.bytes_out = g_rec.mux.bytes_written();
    char local_out_path[MAX_PATH];
    EnterCriticalSection(&g_rec.cs);
    snprintf(local_out_path, sizeof local_out_path, "%s", g_rec.out_path);
    LeaveCriticalSection(&g_rec.cs);

    if (fin_ok && !write_failed) {
        EnterCriticalSection(&g_rec.cs);
        snprintf(g_last_file, sizeof g_last_file, "%s", local_out_path);
        LeaveCriticalSection(&g_rec.cs);
    } else if (salvaged) {
        EnterCriticalSection(&g_rec.cs);
        snprintf(g_last_file, sizeof g_last_file, "%s", local_out_path);
        LeaveCriticalSection(&g_rec.cs);
        char tmp[160];
        snprintf(tmp, sizeof tmp, "Disk full - saved partial recording to %s", local_out_path);
        set_err_msg(tmp);
    } else {
        if (local_out_path[0]) {
            DeleteFileA(local_out_path);
        }

        char tmp[160];
        snprintf(tmp, sizeof tmp, "Recording lost - failed to finalize %s", local_out_path);
        set_err_msg(tmp);
    }

    release_ctrl(ctrl);
    return write_failed ? 1 : 0;
}

static DWORD WINAPI encode_thread_fn(LPVOID arg)
{
    SessionCtrl *ctrl = (SessionCtrl *)arg;
    uint32_t w = g_rec.info.width;
    uint32_t h = g_rec.info.height;
    uint32_t fps = g_rec.target_fps ? g_rec.target_fps : 30u;
    uint32_t aud_rate = g_rec.info.audio_rate ? g_rec.info.audio_rate : 48000u;
    uint32_t aud_ch = g_rec.info.audio_channels ? g_rec.info.audio_channels : 2u;

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int ncpu = (int)si.dwNumberOfProcessors;

    int threads = (ncpu >= 6) ? (ncpu - 2) : ncpu;
    if (threads > 8) {
        threads = 8;
    }

    if (threads < 1) {
        threads = 1;
    }

    vpx_codec_ctx_t vpx_enc;
    memset(&vpx_enc, 0, sizeof vpx_enc);

    if (!init_vp9_encoder(vpx_enc, w, h, fps, threads)) {
        char tmp[160];
        snprintf(tmp, sizeof tmp, "VP9 encoder init failed (%ux%u)", w, h);
        set_err_msg(tmp);
        on_enc_auto_stop(ctrl);
        release_ctrl(ctrl);
        return 1;
    }

    OpusEncoder *opus = NULL;
    uint16_t opus_preskip = 312;
    bool audio_ready = false;

    if (g_rec.want_audio && g_rec.info.audio_ok && aud_rate == 48000u &&
        (aud_ch == 1u || aud_ch == 2u)) {
        int oerr = 0;

        opus =
            opus_encoder_create((opus_int32)aud_rate, (int)aud_ch, OPUS_APPLICATION_AUDIO, &oerr);
        if (opus && oerr == OPUS_OK) {
            opus_encoder_ctl(opus, OPUS_SET_BITRATE(128000));
            opus_encoder_ctl(opus, OPUS_SET_COMPLEXITY(5));

            opus_int32 la = 312;
            if (opus_encoder_ctl(opus, OPUS_GET_LOOKAHEAD(&la)) == OPUS_OK && la >= 0 &&
                la <= 65535) {
                opus_preskip = (uint16_t)la;
            }

            audio_ready = true;
        } else if (opus) {
            opus_encoder_destroy(opus);
            opus = NULL;
        }
    }

    char local_out_path[MAX_PATH];
    bool use_create_new = false;
    EnterCriticalSection(&g_rec.cs);
    snprintf(local_out_path, sizeof local_out_path, "%s", g_rec.out_path);
    use_create_new = g_rec.auto_path;
    LeaveCriticalSection(&g_rec.cs);

    if (!open_mux_file(g_rec.mux, local_out_path, sizeof local_out_path, use_create_new, w, h,
                       aud_rate, aud_ch, opus_preskip, audio_ready)) {
        char tmp[160];
        snprintf(tmp, sizeof tmp, "Cannot create %s", local_out_path);
        set_err_msg(tmp);

        if (opus) {
            opus_encoder_destroy(opus);
        }

        vpx_codec_destroy(&vpx_enc);
        on_enc_auto_stop(ctrl);
        release_ctrl(ctrl);
        return 1;
    }

    EnterCriticalSection(&g_rec.cs);
    snprintf(g_rec.out_path, sizeof g_rec.out_path, "%s", local_out_path);
    LeaveCriticalSection(&g_rec.cs);

    EnterCriticalSection(&g_rec.w_cs);
    g_rec.write_q.clear();
    g_rec.write_q_bytes = 0;
    g_rec.write_eof = false;
    LeaveCriticalSection(&g_rec.w_cs);
    ResetEvent(g_rec.ev_write);
    SetEvent(g_rec.ev_write_space);

    InterlockedIncrement(&ctrl->refcnt);

    HANDLE th_wr = CreateThread(NULL, 512u << 10, writer_thread_fn, ctrl, 0, NULL);
    if (!th_wr) {
        release_ctrl(ctrl);
        g_rec.mux.finalize();
        set_err_msg("Failed to start disk writer thread");

        if (opus) {
            opus_encoder_destroy(opus);
        }

        vpx_codec_destroy(&vpx_enc);
        on_enc_auto_stop(ctrl);
        release_ctrl(ctrl);
        return 1;
    }

    g_rec.th_wr = th_wr;

    std::vector<uint8_t> cur_yuv(g_rec.info.yuv_bytes);
    std::vector<int16_t> pcm_fifo;
    pcm_fifo.reserve(16384 * 2);
    std::vector<int16_t> pcm_tmp(4096 * 2);
    uint8_t opus_out[4096];

    uint64_t start_us = 0;
    uint64_t total_audio_frames = 0;
    uint32_t frame_dur_ms = 1000u / fps;
    bool write_failed = false;

    auto drain_audio = [&](uint64_t cur_elapsed_us) -> bool {
        if (!audio_ready || write_failed) {
            return !write_failed;
        }

        DWORD got = 0;
        while (g_pCapAudio(pcm_tmp.data(), 4096, &got) && got > 0) {
            g_rec.aud_frames_got += got;
            pcm_fifo.insert(pcm_fifo.end(), pcm_tmp.begin(),
                            pcm_tmp.begin() + (size_t)got * aud_ch);

            if (got < 4096) {
                break;
            }
        }
        uint64_t expected_frames = (cur_elapsed_us * (uint64_t)aud_rate) / 1000000ull;

        uint64_t queued_frames = pcm_fifo.size() / aud_ch;
        if (total_audio_frames + queued_frames + OPUS_FRAME_SAMPLES * 4ull < expected_frames) {
            uint64_t pad = expected_frames - (total_audio_frames + queued_frames);
            if (pad > aud_rate) {
                pad = aud_rate;
            }

            pcm_fifo.insert(pcm_fifo.end(), (size_t)pad * aud_ch, 0);
        }

        size_t need_samples = (size_t)OPUS_FRAME_SAMPLES * aud_ch;
        size_t rd_off = 0;
        while (pcm_fifo.size() - rd_off >= need_samples) {
            opus_int32 nbytes = opus_encode(opus, pcm_fifo.data() + rd_off, (int)OPUS_FRAME_SAMPLES,
                                            opus_out, (opus_int32)sizeof opus_out);
            if (nbytes > 0) {
                WritePkt pkt;
                pkt.data.assign(opus_out, opus_out + (size_t)nbytes);
                pkt.ts_ms = (total_audio_frames * 1000ull) / aud_rate;
                pkt.is_video = false;
                pkt.is_key = true;

                if (!enqueue_write_pkt(ctrl, std::move(pkt))) {
                    write_failed = true;
                    break;
                }

                g_rec.aud_pkts_out++;
            }

            total_audio_frames += OPUS_FRAME_SAMPLES;
            rd_off += need_samples;
        }

        if (rd_off > 0) {
            pcm_fifo.erase(pcm_fifo.begin(), pcm_fifo.begin() + rd_off);
        }

        return !write_failed;
    };

    auto drain_vpx_packets = [&]() -> bool {
        vpx_codec_iter_t iter = NULL;
        const vpx_codec_cx_pkt_t *cp;
        while ((cp = vpx_codec_get_cx_data(&vpx_enc, &iter)) != NULL) {
            if (cp->kind != VPX_CODEC_CX_FRAME_PKT || !cp->data.frame.buf ||
                cp->data.frame.sz == 0) {
                continue;
            }

            WritePkt pkt;
            const uint8_t *b = (const uint8_t *)cp->data.frame.buf;
            pkt.data.assign(b, b + cp->data.frame.sz);
            pkt.ts_ms = (cp->data.frame.pts >= 0) ? (uint64_t)cp->data.frame.pts : 0;
            pkt.is_video = true;
            pkt.is_key = (cp->data.frame.flags & VPX_FRAME_IS_KEY) != 0;

            if (!enqueue_write_pkt(ctrl, std::move(pkt))) {
                write_failed = true;
                return false;
            }

            InterlockedIncrement(&g_rec.frames_enc);
        }
        return true;
    };

    int enc_err_streak = 0;
    for (;;) {
        bool have = false;
        uint64_t ts_us = 0;
        EnterCriticalSection(&g_rec.cs);

        if (g_rec.r_cnt > 0) {
            RawFrameSlot &sl = g_rec.ring[g_rec.r_head];
            cur_yuv.swap(sl.yuv);
            ts_us = sl.ts_us;
            sl.ready = false;
            g_rec.r_head = (g_rec.r_head + 1) % RING_SLOTS;
            g_rec.r_cnt--;
            have = true;
        }

        LeaveCriticalSection(&g_rec.cs);

        if (!have) {
            if (InterlockedCompareExchange(&ctrl->stop_req, 0, 0)) {
                break;
            }

            WaitForSingleObject(g_rec.ev_frame, 25);
            continue;
        }

        if (start_us == 0) {
            start_us = ts_us;
        }

        uint64_t elapsed_us = (ts_us >= start_us) ? (ts_us - start_us) : 0;
        uint64_t pts_ms = elapsed_us / 1000ull;

        vpx_image_t vimg;
        vpx_img_wrap(&vimg, VPX_IMG_FMT_I420, w, h, 1, cur_yuv.data());
        uint64_t et0 = now_us();
        vpx_codec_err_t rc = vpx_codec_encode(&vpx_enc, &vimg, (vpx_codec_pts_t)pts_ms,
                                              frame_dur_ms, 0, VPX_DL_REALTIME);
        g_rec.enc_us_sum += now_us() - et0;
        g_rec.enc_cnt++;

        if (rc == VPX_CODEC_OK) {
            enc_err_streak = 0;

            if (!drain_vpx_packets()) {
                break;
            }
        } else if (++enc_err_streak >= 5) {
            set_err_msg("VP9 encoder failed repeatedly - stopping recording");
            on_enc_auto_stop(ctrl);
            break;
        }

        if (!drain_audio(elapsed_us)) {
            break;
        }

        InterlockedExchange(&g_rec.elapsed_sec, (LONG)(elapsed_us / 1000000ull));
    }

    if (!write_failed) {
        if (vpx_codec_encode(&vpx_enc, NULL, -1, 0, 0, VPX_DL_REALTIME) == VPX_CODEC_OK) {
            drain_vpx_packets();
        }

        if (start_us) {
            drain_audio(now_us() - start_us);
        }
    }

    EnterCriticalSection(&g_rec.w_cs);
    g_rec.write_eof = true;
    LeaveCriticalSection(&g_rec.w_cs);
    SetEvent(g_rec.ev_write);

    WaitForSingleObject(th_wr, INFINITE);
    CloseHandle(th_wr);
    g_rec.th_wr = NULL;

    if (opus) {
        opus_encoder_destroy(opus);
    }

    vpx_codec_destroy(&vpx_enc);

    if (write_failed || InterlockedCompareExchange(&ctrl->write_err, 0, 0)) {
        on_enc_auto_stop(ctrl);
    }

    release_ctrl(ctrl);
    return write_failed ? 1 : 0;
}

static void stop_recording();

static bool start_recording(const char *override_path)
{
    if (InterlockedCompareExchange(&g_rec.active, 0, 0)) {
        return true;
    }

    if (g_rec.th_cap || g_rec.th_enc || g_rec.cap_started || g_rec.cur_ctrl) {
        if (g_rec.th_enc && WaitForSingleObject(g_rec.th_enc, 0) != WAIT_OBJECT_0) {
            set_err_msg("Previous recording is still finalizing");
            return false;
        }

        stop_recording();

        if (g_rec.th_cap || g_rec.th_enc) {
            return false;
        }
    }

    set_err_msg("");
    CreateDirectoryA("C:\\Videos", NULL);
    EnterCriticalSection(&g_rec.cs);

    if (override_path && override_path[0]) {
        g_rec.auto_path = false;
        snprintf(g_rec.out_path, sizeof g_rec.out_path, "%s", override_path);
    } else {
        g_rec.auto_path = true;
        make_output_path(g_rec.out_path, sizeof g_rec.out_path);
    }

    LeaveCriticalSection(&g_rec.cs);

    memset(&g_rec.info, 0, sizeof g_rec.info);

    if (!g_pCapStart(g_rec.scale_shift, g_rec.want_audio ? 1u : 0u, &g_rec.info)) {
        char tmp[160];
        snprintf(tmp, sizeof tmp, "Kernel capture start failed (err %lu)", GetLastError());
        set_err_msg(tmp);
        return false;
    }

    g_rec.cap_started = true;

    g_rec.r_head = g_rec.r_tail = g_rec.r_cnt = 0;
    InterlockedExchange(&g_rec.frames_enc, 0);
    InterlockedExchange(&g_rec.frames_drop, 0);
    InterlockedExchange(&g_rec.elapsed_sec, 0);
    g_rec.bytes_out = 0;
    g_rec.cap_us_sum = g_rec.cap_cnt = 0;
    g_rec.enc_us_sum = g_rec.enc_cnt = 0;
    g_rec.aud_frames_got = g_rec.aud_pkts_out = 0;
    ResetEvent(g_rec.ev_frame);

    SessionCtrl *ctrl = new SessionCtrl();
    ctrl->stop_req = 0;
    ctrl->refcnt = 3; /* main + th_enc + th_cap */
    g_rec.cur_ctrl = ctrl;

    InterlockedExchange(&g_rec.active, 1);
    g_last_toggle_seq = g_pCapSetState(1, 0);

    g_rec.th_enc = CreateThread(NULL, 1u << 20, encode_thread_fn, ctrl, 0, NULL);
    if (!g_rec.th_enc) {
        release_ctrl(ctrl);
    }

    g_rec.th_cap = CreateThread(NULL, 512u << 10, capture_thread_fn, ctrl, 0, NULL);
    if (!g_rec.th_cap) {
        release_ctrl(ctrl);
    }

    if (!g_rec.th_enc || !g_rec.th_cap) {
        set_err_msg("Failed to start recorder threads");
        stop_recording();
        return false;
    }

    return true;
}

static void stop_recording()
{
    if (!g_rec.th_cap && !g_rec.th_enc && !g_rec.cap_started && !g_rec.cur_ctrl &&
        !InterlockedCompareExchange(&g_rec.active, 0, 0)) {
        return;
    }

    if (g_rec.cur_ctrl) {
        InterlockedExchange(&g_rec.cur_ctrl->stop_req, 1);
    }

    SetEvent(g_rec.ev_frame);

    if (g_rec.th_cap) {
        WaitForSingleObject(g_rec.th_cap, INFINITE);
        CloseHandle(g_rec.th_cap);
        g_rec.th_cap = NULL;
    }

    if (g_rec.th_enc) {
        WaitForSingleObject(g_rec.th_enc, INFINITE);
        CloseHandle(g_rec.th_enc);
        g_rec.th_enc = NULL;
    }

    for (int i = 0; i < RING_SLOTS; i++) {
        std::vector<uint8_t>().swap(g_rec.ring[i].yuv);
        g_rec.ring[i].ready = false;
    }

    if (g_rec.cap_started) {
        g_pCapStop();
        g_rec.cap_started = false;
    }

    if (g_rec.cur_ctrl) {
        release_ctrl(g_rec.cur_ctrl);
        g_rec.cur_ctrl = NULL;
    }

    InterlockedExchange(&g_rec.active, 0);
    g_last_toggle_seq = g_pCapSetState(0, 0);
}

static void launch_player(const char *path)
{
    if (!path || !path[0]) {
        return;
    }

    char cmd[MAX_PATH + 48];
    snprintf(cmd, sizeof cmd, "\"C:\\PetraOS\\system\\player.exe\" \"%s\"", path);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;

    if (CreateProcessA("C:\\PetraOS\\system\\player.exe", cmd, NULL, NULL, FALSE, 0, NULL, NULL,
                       &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

/* ----------------------------------------------------- Headless Selftest */

static int run_selftest(const char *out_path)
{
    const uint32_t w = 320, h = 180;
    const uint32_t y_sz = w * h;
    const uint32_t uv_sz = (w / 2) * (h / 2);
    const int nframes = 12;

    vpx_codec_ctx_t enc, dec;
    memset(&enc, 0, sizeof enc);
    memset(&dec, 0, sizeof dec);

    if (!init_vp9_encoder(enc, w, h, 30, 4)) {
        fprintf(stderr, "recorder: FAIL init VP9 encoder\n");
        return 1;
    }

    vpx_codec_dec_cfg_t dcfg = {2, 0, 0};
    if (vpx_codec_dec_init(&dec, vpx_codec_vp9_dx(), &dcfg, 0) != VPX_CODEC_OK) {
        vpx_codec_destroy(&enc);
        fprintf(stderr, "recorder: FAIL init VP9 decoder\n");
        return 1;
    }

    int oerr = 0;

    OpusEncoder *oenc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &oerr);
    if (!oenc || oerr != OPUS_OK) {
        vpx_codec_destroy(&dec);
        vpx_codec_destroy(&enc);
        fprintf(stderr, "recorder: FAIL init Opus encoder (%d)\n", oerr);
        return 1;
    }

    opus_encoder_ctl(oenc, OPUS_SET_BITRATE(128000));
    opus_int32 la = 312;
    opus_encoder_ctl(oenc, OPUS_GET_LOOKAHEAD(&la));

    webm::Muxer mux;

    if (!mux.open(out_path, w, h, 48000u, 2u, (uint16_t)la, true, false)) {
        opus_encoder_destroy(oenc);
        vpx_codec_destroy(&dec);
        vpx_codec_destroy(&enc);
        fprintf(stderr, "recorder: FAIL cannot create %s\n", out_path);
        return 1;
    }

    std::vector<uint8_t> yuv(y_sz + 2u * uv_sz);
    std::vector<int16_t> pcm(OPUS_FRAME_SAMPLES * 2);
    uint8_t opus_pkt[4096];
    uint64_t total_abs_err = 0, total_px = 0;
    int v_out = 0, a_out = 0;

    for (int f = 0; f < nframes; f++) {
        uint8_t *yp = yuv.data();
        uint8_t *up = yuv.data() + y_sz;
        uint8_t *vp = yuv.data() + y_sz + uv_sz;
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                yp[y * w + x] = (uint8_t)(24 + (((x + (uint32_t)f * 11u) % w) * 200u) / w);
            }
        }
        for (uint32_t y = 0; y < h / 2; y++) {
            for (uint32_t x = 0; x < w / 2; x++) {
                up[y * (w / 2) + x] = (uint8_t)(64 + (y * 128u) / (h / 2));
                vp[y * (w / 2) + x] = (uint8_t)(192 - (x * 128u) / (w / 2));
            }
        }

        vpx_image_t vimg;
        vpx_img_wrap(&vimg, VPX_IMG_FMT_I420, w, h, 1, yuv.data());

        if (vpx_codec_encode(&enc, &vimg, (vpx_codec_pts_t)(f * 33), 33, 0, VPX_DL_REALTIME) !=
            VPX_CODEC_OK) {
            fprintf(stderr, "recorder: FAIL VP9 encode frame %d\n", f);
            mux.finalize();
            opus_encoder_destroy(oenc);
            vpx_codec_destroy(&dec);
            vpx_codec_destroy(&enc);
            return 1;
        }

        vpx_codec_iter_t iter = NULL;
        const vpx_codec_cx_pkt_t *cp;
        while ((cp = vpx_codec_get_cx_data(&enc, &iter)) != NULL) {
            if (cp->kind != VPX_CODEC_CX_FRAME_PKT) {
                continue;
            }

            bool is_key = (cp->data.frame.flags & VPX_FRAME_IS_KEY) != 0;
            if (!mux.write_video_vp9((const uint8_t *)cp->data.frame.buf, cp->data.frame.sz,
                                     (uint64_t)cp->data.frame.pts, is_key)) {
                fprintf(stderr, "recorder: FAIL mux VP9 frame %d\n", f);
                mux.finalize();
                opus_encoder_destroy(oenc);
                vpx_codec_destroy(&dec);
                vpx_codec_destroy(&enc);
                return 1;
            }

            v_out++;

            if (vpx_codec_decode(&dec, (const uint8_t *)cp->data.frame.buf,
                                 (unsigned int)cp->data.frame.sz, NULL, 0) == VPX_CODEC_OK) {
                vpx_codec_iter_t diter = NULL;

                vpx_image_t *di = vpx_codec_get_frame(&dec, &diter);
                if (di && di->d_w == w && di->d_h == h) {
                    for (uint32_t y = 0; y < h; y++) {
                        for (uint32_t x = 0; x < w; x++) {
                            int d = (int)di->planes[0][y * (uint32_t)di->stride[0] + x] -
                                    (int)yp[y * w + x];
                            total_abs_err += (uint64_t)(d < 0 ? -d : d);
                            total_px++;
                        }
                    }
                }
            }
        }

        for (uint32_t s = 0; s < OPUS_FRAME_SAMPLES; s++) {
            int16_t val = (int16_t)((((uint32_t)f * OPUS_FRAME_SAMPLES + s) & 63u) * 256 - 8192);
            pcm[s * 2] = val;
            pcm[s * 2 + 1] = (int16_t)-val;
        }

        opus_int32 nb = opus_encode(oenc, pcm.data(), (int)OPUS_FRAME_SAMPLES, opus_pkt,
                                    (opus_int32)sizeof opus_pkt);
        if (nb <= 0 || !mux.write_audio_opus(opus_pkt, (size_t)nb, (uint64_t)f * 20ull)) {
            fprintf(stderr, "recorder: FAIL Opus encode/mux %d (nb=%d)\n", f, (int)nb);
            mux.finalize();
            opus_encoder_destroy(oenc);
            vpx_codec_destroy(&dec);
            vpx_codec_destroy(&enc);
            return 1;
        }

        a_out++;
    }

    bool fin_ok = mux.finalize();
    opus_encoder_destroy(oenc);
    vpx_codec_destroy(&dec);
    vpx_codec_destroy(&enc);

    if (!fin_ok || v_out != nframes || a_out != nframes) {
        fprintf(stderr, "recorder: FAIL finalize=%d v=%d a=%d\n", fin_ok ? 1 : 0, v_out, a_out);
        return 1;
    }

    double mae = total_px ? ((double)total_abs_err / (double)total_px) : 999.0;
    if (mae > 8.0) {
        fprintf(stderr, "recorder: FAIL VP9 round-trip Y MAE=%.2f (> 8.0)\n", mae);
        return 1;
    }

    printf("recorder: OK %s (%ux%u, %d VP9 + %d Opus, %llu bytes, Y MAE=%.2f)\n", out_path,
           (unsigned)w, (unsigned)h, v_out, a_out, (unsigned long long)mux.bytes_written(), mae);
    return 0;
}

/* ----------------------------------------------------- Catppuccin UI */

enum { BTN_RECORD = 0, BTN_RES = 1, BTN_FPS = 2, BTN_AUDIO = 3, BTN_PLAY = 4, BTN_COUNT = 5 };

static HFONT g_fnt, g_fnt_bold, g_fnt_sm;
static RECT g_btn[BTN_COUNT];
static int g_hover = -1;
static int g_w = 480, g_h = 188;

static COLORREF c_bg = C_BASE;
static COLORREF c_mantle = C_MANTLE;
static COLORREF c_surf0 = C_SURFACE0;
static COLORREF c_surf1 = C_SURFACE1;
static COLORREF c_text = C_TEXT;
static COLORREF c_sub = C_SUBTEXT;
static COLORREF c_red = C_RED;
static COLORREF c_red_bg = RGB(0x4A, 0x1D, 0x28);
static COLORREF c_green = C_GREEN;
static COLORREF c_blue = C_BLUE;

static void fill_rrect(HDC dc, RECT r, int rad, COLORREF fill, COLORREF border)
{
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pn = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ ob = SelectObject(dc, br);
    HGDIOBJ op = SelectObject(dc, pn);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, rad, rad);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(pn);
    DeleteObject(br);
}

static void draw_btn(HDC dc, int id, const char *label, COLORREF fill, COLORREF border,
                     COLORREF txt, bool bold)
{
    fill_rrect(dc, g_btn[id], 10, fill, border);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, txt);
    SelectObject(dc, bold ? g_fnt_bold : g_fnt);
    DrawTextA(dc, label, -1, &g_btn[id], DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

static void layout_btns()
{
    int pad = 16;
    int bw3 = (g_w - pad * 2 - 16) / 3;
    int y2 = 56, h2 = 34;
    g_btn[BTN_RES] = {pad, y2, pad + bw3, y2 + h2};
    g_btn[BTN_FPS] = {pad + bw3 + 8, y2, pad + bw3 * 2 + 8, y2 + h2};
    g_btn[BTN_AUDIO] = {pad + bw3 * 2 + 16, y2, g_w - pad, y2 + h2};

    int y3 = 104, h3 = 40;
    int play_w = 132;
    g_btn[BTN_RECORD] = {pad, y3, g_w - pad - play_w - 10, y3 + h3};
    g_btn[BTN_PLAY] = {g_w - pad - play_w, y3, g_w - pad, y3 + h3};
}

static void paint_ui(HDC hdc)
{
    RECT rc = {0, 0, g_w, g_h};
    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bm = CreateCompatibleBitmap(hdc, g_w, g_h);
    HGDIOBJ obm = SelectObject(mem, bm);

    HBRUSH bg = CreateSolidBrush(c_bg);
    FillRect(mem, &rc, bg);
    DeleteObject(bg);

    RECT top = {0, 0, g_w, 44};
    HBRUSH mb = CreateSolidBrush(c_mantle);
    FillRect(mem, &top, mb);
    DeleteObject(mb);

    bool rec = InterlockedCompareExchange(&g_rec.active, 0, 0) != 0;
    LONG sec = InterlockedCompareExchange(&g_rec.elapsed_sec, 0, 0);
    LONG fenc = InterlockedCompareExchange(&g_rec.frames_enc, 0, 0);
    LONG fdrp = InterlockedCompareExchange(&g_rec.frames_drop, 0, 0);

    RECT dot = {16, 16, 28, 28};
    fill_rrect(mem, dot, 12, rec ? c_red : c_green, rec ? c_red : c_green);

    SetBkMode(mem, TRANSPARENT);
    SelectObject(mem, g_fnt_bold);
    SetTextColor(mem, rec ? c_red : c_text);
    char hdr[64];

    if (rec) {
        snprintf(hdr, sizeof hdr, "RECORDING   %02ld:%02ld", sec / 60, sec % 60);
    } else {
        snprintf(hdr, sizeof hdr, "READY TO RECORD");
    }

    RECT tr = {36, 0, 260, 44};
    DrawTextA(mem, hdr, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    SelectObject(mem, g_fnt_sm);
    SetTextColor(mem, c_sub);
    char stat[96];

    if (rec) {
        double mb = (double)g_rec.bytes_out / (1024.0 * 1024.0);
        snprintf(stat, sizeof stat, "%ux%u  %ld f (%ld drop)  %.1f MB%s", g_rec.info.width,
                 g_rec.info.height, fenc, fdrp, mb, g_rec.info.gpu_accel ? "  [GPU]" : "");
    } else {
        int sw = GetSystemMetrics(SM_CXSCREEN);
        int sh = GetSystemMetrics(SM_CYSCREEN);
        int ow = (sw >> g_rec.scale_shift) & ~7;
        int oh = (sh >> g_rec.scale_shift) & ~1;
        snprintf(stat, sizeof stat, "%dx%d  @ %lu fps  VP9+Opus", ow, oh, g_rec.target_fps);
    }

    RECT sr = {210, 0, g_w - 16, 44};
    DrawTextA(mem, stat, -1, &sr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    char lbl_res[32], lbl_fps[24], lbl_aud[24];
    snprintf(lbl_res, sizeof lbl_res, "Res: %s", g_rec.scale_shift ? "HD (Half)" : "Native");
    snprintf(lbl_fps, sizeof lbl_fps, "FPS: %lu", g_rec.target_fps);
    snprintf(lbl_aud, sizeof lbl_aud, "Audio: %s", g_rec.want_audio ? "On" : "Off");

    COLORREF dis_txt = C_OVERLAY0;
    draw_btn(mem, BTN_RES, lbl_res, (!rec && g_hover == BTN_RES) ? c_surf1 : c_surf0,
             (!rec && g_hover == BTN_RES) ? c_blue : c_surf1, rec ? dis_txt : c_text, false);
    draw_btn(mem, BTN_FPS, lbl_fps, (!rec && g_hover == BTN_FPS) ? c_surf1 : c_surf0,
             (!rec && g_hover == BTN_FPS) ? c_blue : c_surf1, rec ? dis_txt : c_text, false);
    draw_btn(mem, BTN_AUDIO, lbl_aud, (!rec && g_hover == BTN_AUDIO) ? c_surf1 : c_surf0,
             (!rec && g_hover == BTN_AUDIO) ? c_blue : c_surf1,
             rec ? dis_txt : (g_rec.want_audio ? c_green : c_sub), false);

    if (rec) {
        draw_btn(mem, BTN_RECORD, "Stop Recording  (Alt+F9)",
                 g_hover == BTN_RECORD ? RGB(0x64, 0x24, 0x34) : c_red_bg, c_red, c_text, true);
    } else {
        draw_btn(mem, BTN_RECORD, "Start Recording  (Alt+F9)",
                 g_hover == BTN_RECORD ? RGB(0x52, 0x24, 0x34) : RGB(0x3B, 0x1D, 0x2A), c_red,
                 c_red, true);
    }

    char err_copy[160];
    char out_copy[MAX_PATH];
    char last_copy[MAX_PATH];
    EnterCriticalSection(&g_rec.cs);
    snprintf(err_copy, sizeof err_copy, "%s", g_rec.err_msg);
    snprintf(out_copy, sizeof out_copy, "%s", g_rec.out_path);
    snprintf(last_copy, sizeof last_copy, "%s", g_last_file);
    LeaveCriticalSection(&g_rec.cs);

    bool can_play = !rec && last_copy[0] != 0;
    draw_btn(mem, BTN_PLAY, "Play Last", (can_play && g_hover == BTN_PLAY) ? c_surf1 : c_surf0,
             (can_play && g_hover == BTN_PLAY) ? c_green : c_surf1, can_play ? c_green : dis_txt,
             true);

    SelectObject(mem, g_fnt_sm);
    SetTextColor(mem, err_copy[0] ? c_red : c_sub);
    char foot[320];

    if (err_copy[0]) {
        snprintf(foot, sizeof foot, "%s", err_copy);
    } else if (rec) {
        snprintf(foot, sizeof foot, "Saving to %s", out_copy);
    } else if (last_copy[0]) {
        snprintf(foot, sizeof foot, "Saved: %s", last_copy);
    } else {
        snprintf(foot, sizeof foot, "Saves VP9+Opus WebM to C:\\Videos\\  (Alt+F9 or Win+Shift+R)");
    }

    RECT fr = {16, 152, g_w - 16, g_h - 6};
    DrawTextA(mem, foot, -1, &fr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    BitBlt(hdc, 0, 0, g_w, g_h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, obm);
    DeleteObject(bm);
    DeleteDC(mem);
}

static int hit_btn(int x, int y)
{
    POINT pt = {x, y};
    for (int i = 0; i < BTN_COUNT; i++) {
        if (PtInRect(&g_btn[i], pt)) {
            return i;
        }
    }
    return -1;
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        g_w = LOWORD(lp);
        g_h = HIWORD(lp);
        layout_btns();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        int h = hit_btn((short)LOWORD(lp), (short)HIWORD(lp));
        if (h != g_hover) {
            g_hover = h;
            InvalidateRect(hwnd, NULL, FALSE);
        }

        return 0;
    }
    case WM_LBUTTONDOWN: {
        int h = hit_btn((short)LOWORD(lp), (short)HIWORD(lp));
        bool rec = InterlockedCompareExchange(&g_rec.active, 0, 0) != 0;

        if (h == BTN_RECORD) {
            if (rec) {
                stop_recording();
            } else {
                start_recording(NULL);
            }

            InvalidateRect(hwnd, NULL, FALSE);
        } else if (!rec && h == BTN_RES) {
            g_rec.scale_shift = g_rec.scale_shift ? 0 : 1;
            InvalidateRect(hwnd, NULL, FALSE);
        } else if (!rec && h == BTN_FPS) {
            g_rec.target_fps = (g_rec.target_fps == 30) ? 60 : 30;
            InvalidateRect(hwnd, NULL, FALSE);
        } else if (!rec && h == BTN_AUDIO) {
            g_rec.want_audio = !g_rec.want_audio;
            InvalidateRect(hwnd, NULL, FALSE);
        } else if (!rec && h == BTN_PLAY && g_last_file[0]) {
            launch_player(g_last_file);
        }

        return 0;
    }
    case WM_REC_AUTOSTOP:
        if (!InterlockedCompareExchange(&g_rec.active, 0, 0)) {
            stop_recording();
        }

        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_TIMER: {
        if ((g_rec.th_enc || g_rec.th_cap || g_rec.cap_started) &&
            !InterlockedCompareExchange(&g_rec.active, 0, 0)) {
            stop_recording();
        }

        bool rec = InterlockedCompareExchange(&g_rec.active, 0, 0) != 0;
        LONG sec = InterlockedCompareExchange(&g_rec.elapsed_sec, 0, 0);

        DWORD seq = g_pCapSetState(rec ? 1u : 0u, (DWORD)sec);
        if (seq != g_last_toggle_seq) {
            g_last_toggle_seq = seq;

            if (rec) {
                stop_recording();
            } else {
                start_recording(NULL);
            }
        }

        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        paint_ui(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CLOSE:
        stop_recording();
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

/* ----------------------------------------------------- Entry Point */

int WINAPI WinMain(HINSTANCE hi, HINSTANCE, LPSTR cmdline, int)
{
    /* Headless selftest: recorder.exe --selftest <out.webm> */
    if (cmdline && cmdline[0]) {
        const char *p = cmdline;
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (_strnicmp(p, "--selftest", 10) == 0 &&
            (p[10] == ' ' || p[10] == '\t' || p[10] == '\0')) {
            p += 10;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            char path[MAX_PATH] = {};

            if (*p == '"') {
                p++;
                size_t i = 0;
                while (*p && *p != '"' && i + 1 < sizeof path) {
                    path[i++] = *p++;
                }
            } else if (*p) {
                snprintf(path, sizeof path, "%s", p);
                size_t n = strlen(path);
                while (n > 0 && (path[n - 1] == ' ' || path[n - 1] == '\t')) {
                    path[--n] = 0;
                }
            } else {
                snprintf(path, sizeof path, "C:\\rec_selftest.webm");
            }

            return run_selftest(path);
        }
    }

    if (!init_capture_api()) {
        MessageBoxA(NULL, "PetraCapture kernel API unavailable.", "Screen Recorder", MB_OK);
        return 1;
    }

    InitializeCriticalSection(&g_rec.cs);
    InitializeCriticalSection(&g_rec.w_cs);
    g_rec.ev_frame = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_rec.ev_write = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_rec.ev_write_space = CreateEventA(NULL, FALSE, TRUE, NULL);
    g_last_toggle_seq = g_pCapSetState(0, 0);

    bool autostart = false;

    if (cmdline && cmdline[0]) {
        char copy[512];
        snprintf(copy, sizeof copy, "%s", cmdline);
        char *ctx = NULL;
        char *tok = strtok_s(copy, " \t", &ctx);
        while (tok) {
            if (_stricmp(tok, "--autostart") == 0) {
                autostart = true;
            } else if (_stricmp(tok, "--native") == 0) {
                g_rec.scale_shift = 0;
            } else if (_stricmp(tok, "--no-audio") == 0) {
                g_rec.want_audio = false;
            } else if (_stricmp(tok, "--fps") == 0) {
                char *v = strtok_s(NULL, " \t", &ctx);
                if (v) {
                    int f = atoi(v);
                    if (f == 30 || f == 60) {
                        g_rec.target_fps = (DWORD)f;
                    }
                }
            }

            tok = strtok_s(NULL, " \t", &ctx);
        }
    }

    g_fnt = CreateFontA(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");
    g_fnt_bold =
        CreateFontA(-14, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");
    g_fnt_sm =
        CreateFontA(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");

    WNDCLASSA wc = {};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hi;
    wc.lpszClassName = "PetraRecorderWnd";
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    RegisterClassA(&wc);

    RECT wr = {0, 0, g_w, g_h};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&wr, style, FALSE);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    int sx = GetSystemMetrics(SM_CXSCREEN);
    int sy = GetSystemMetrics(SM_CYSCREEN);
    int wx = sx - ww - 24;
    int wy = sy - wh - 64;

    if (wx < 20) {
        wx = 20;
    }

    if (wy < 20) {
        wy = 20;
    }

    g_hwnd = CreateWindowExA(0, wc.lpszClassName, "Screen Recorder", style, wx, wy, ww, wh, NULL,
                             NULL, hi, NULL);
    layout_btns();
    ShowWindow(g_hwnd, autostart ? SW_SHOWMINIMIZED : SW_SHOW);
    UpdateWindow(g_hwnd);
    SetTimer(g_hwnd, 1, 200, NULL);

    if (autostart) {
        start_recording(NULL);
    }

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    stop_recording();
    KillTimer(g_hwnd, 1);

    if (g_fnt) {
        DeleteObject(g_fnt);
    }

    if (g_fnt_bold) {
        DeleteObject(g_fnt_bold);
    }

    if (g_fnt_sm) {
        DeleteObject(g_fnt_sm);
    }

    CloseHandle(g_rec.ev_frame);
    CloseHandle(g_rec.ev_write);
    CloseHandle(g_rec.ev_write_space);
    DeleteCriticalSection(&g_rec.w_cs);
    DeleteCriticalSection(&g_rec.cs);
    return 0;
}
