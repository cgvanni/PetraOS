/* recorder.cpp -- Built-in OS-level High-Def Screen Recorder for PetraOS.
 *
 * Captures the composited screen via PetraCaptureFrame (non-blocking MEC0
 * BGRA->I420 + SDMA0 on AMD GPU, or CPU fallback in QEMU) + system audio via
 * PetraCaptureAudio (48 kHz stereo post-mix kernel loopback), encodes H.264
 * (OpenH264 multi-threaded) + AAC-LC (FDK-AAC) into standard .mp4 files in
 * C:\Videos\.
 *
 * Hotkeys: Alt+F9 or Win+Shift+R (global OS toggle), or click taskbar REC icon.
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

#include "codec_api.h"
#include "aacenc_lib.h"
#include "mp4_io.h"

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

typedef BOOL  (WINAPI *PFN_CapStart)(DWORD, DWORD, PetraCapInfo *);
typedef BOOL  (WINAPI *PFN_CapFrame)(void *, DWORD, ULONGLONG *, DWORD *, DWORD *);
typedef BOOL  (WINAPI *PFN_CapAudio)(void *, DWORD, DWORD *);
typedef BOOL  (WINAPI *PFN_CapStop)(void);
typedef DWORD (WINAPI *PFN_CapSetState)(DWORD, DWORD);

static PFN_CapStart    g_pCapStart;
static PFN_CapFrame    g_pCapFrame;
static PFN_CapAudio    g_pCapAudio;
static PFN_CapStop     g_pCapStop;
static PFN_CapSetState g_pCapSetState;

static bool init_capture_api() {
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (!k32) return false;
    g_pCapStart    = (PFN_CapStart)GetProcAddress(k32, "PetraCaptureStart");
    g_pCapFrame    = (PFN_CapFrame)GetProcAddress(k32, "PetraCaptureFrame");
    g_pCapAudio    = (PFN_CapAudio)GetProcAddress(k32, "PetraCaptureAudio");
    g_pCapStop     = (PFN_CapStop)GetProcAddress(k32, "PetraCaptureStop");
    g_pCapSetState = (PFN_CapSetState)GetProcAddress(k32, "PetraCaptureSetState");
    return g_pCapStart && g_pCapFrame && g_pCapAudio && g_pCapStop && g_pCapSetState;
}

static uint64_t now_us() {
    static LARGE_INTEGER freq = {};
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    uint64_t f = freq.QuadPart ? (uint64_t)freq.QuadPart : 1000000ull;
    uint64_t c = (uint64_t)cnt.QuadPart;
    return (c / f) * 1000000ull + ((c % f) * 1000000ull) / f;
}

/* ----------------------------------------------------- Recording Engine */

static constexpr int RING_SLOTS = 6;
static constexpr size_t WRITE_Q_MAX_BYTES = 64u * 1024u * 1024u;

struct RawFrameSlot {
    std::vector<uint8_t> yuv;
    uint64_t ts_us = 0;
    uint32_t w = 0, h = 0;
    bool     ready = false;
};

struct WritePkt {
    std::vector<uint8_t> data;
    uint32_t dur = 0;
    uint32_t prev_dur = 0;
    bool     is_video = false;
    bool     is_key = false;
};

struct SessionCtrl {
    volatile LONG stop_req = 0;
    volatile LONG write_err = 0;
    volatile LONG refcnt = 0;
};

static void release_ctrl(SessionCtrl *c) {
    if (c && InterlockedDecrement(&c->refcnt) == 0)
        delete c;
}

struct RecSession {
    volatile LONG active = 0;
    volatile LONG frames_enc = 0;
    volatile LONG frames_drop = 0;
    volatile LONG elapsed_sec = 0;
    uint64_t      bytes_out = 0;
    uint64_t      cap_us_sum = 0, cap_cnt = 0;
    uint64_t      enc_us_sum = 0, enc_cnt = 0;
    uint64_t      aud_frames_got = 0, aud_pkts_out = 0;

    DWORD         scale_shift = 0; /* 0 = Native (3440x1440), 1 = HD half-res (1720x720) */
    DWORD         target_fps  = 30;
    bool          want_audio  = true;
    bool          auto_path   = true;
    bool          cap_started = false;
    PetraCapInfo  info = {};
    char          out_path[MAX_PATH] = {};
    char          err_msg[160] = {};

    CRITICAL_SECTION cs;
    HANDLE        ev_frame = NULL;
    RawFrameSlot  ring[RING_SLOTS];
    int           r_head = 0, r_tail = 0, r_cnt = 0;

    CRITICAL_SECTION w_cs;
    HANDLE        ev_write = NULL;
    HANDLE        ev_write_space = NULL;
    std::deque<WritePkt> write_q;
    size_t        write_q_bytes = 0;
    bool          write_eof = false;
    mp4::Muxer    mux;

    SessionCtrl  *cur_ctrl = NULL;
    HANDLE        th_cap = NULL;
    HANDLE        th_enc = NULL;
    HANDLE        th_wr  = NULL;
};

static RecSession g_rec;
static HWND  g_hwnd = NULL;
static char  g_last_file[MAX_PATH] = {};
static DWORD g_last_toggle_seq = 0;
static constexpr UINT WM_REC_AUTOSTOP = WM_APP + 1;

static void set_err_msg(const char *msg) {
    EnterCriticalSection(&g_rec.cs);
    snprintf(g_rec.err_msg, sizeof g_rec.err_msg, "%s", msg ? msg : "");
    LeaveCriticalSection(&g_rec.cs);
}

static bool has_err_msg() {
    EnterCriticalSection(&g_rec.cs);
    bool has = g_rec.err_msg[0] != 0;
    LeaveCriticalSection(&g_rec.cs);
    return has;
}

static void on_enc_auto_stop(SessionCtrl *ctrl) {
    InterlockedExchange(&ctrl->stop_req, 1);
    SetEvent(g_rec.ev_frame);
    SetEvent(g_rec.ev_write);
    SetEvent(g_rec.ev_write_space);
    InterlockedExchange(&g_rec.active, 0);
    (void)g_pCapSetState(0, 0);
    if (g_hwnd)
        PostMessageA(g_hwnd, WM_REC_AUTOSTOP, 0, 0);
}

static void make_output_path(char *out, size_t cap) {
    CreateDirectoryA("C:\\Videos", NULL);
    SYSTEMTIME st;
    GetLocalTime(&st);
    snprintf(out, cap, "C:\\Videos\\petra-%04u%02u%02u-%02u%02u%02u.mp4",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
}

static bool open_mux_file(mp4::Muxer &mux, char *path_buf, size_t cap, bool create_new,
                          uint32_t w, uint32_t h, uint32_t rate, uint32_t ch) {
    if (!create_new)
        return mux.open(path_buf, w, h, rate, ch, false);
    if (mux.open(path_buf, w, h, rate, ch, true))
        return true;
    if (mux.last_err_ != ERROR_FILE_EXISTS)
        return false;

    char base[MAX_PATH];
    snprintf(base, sizeof base, "%s", path_buf);
    size_t blen = strlen(base);
    if (blen >= 4 && _stricmp(base + blen - 4, ".mp4") == 0)
        base[blen - 4] = '\0';

    for (int idx = 1; idx <= 99; idx++) {
        char cand[MAX_PATH];
        snprintf(cand, sizeof cand, "%s_%d.mp4", base, idx);
        if (mux.open(cand, w, h, rate, ch, true)) {
            snprintf(path_buf, cap, "%s", cand);
            return true;
        }
        if (mux.last_err_ != ERROR_FILE_EXISTS)
            return false;
    }
    return false;
}

static DWORD WINAPI capture_thread_fn(LPVOID arg) {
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
            if (ms > 0) Sleep(ms > 20 ? 20 : ms);
            else Sleep(0);
            continue;
        }
        next_us += period_us;
        if (cur > next_us + period_us * 2ull)
            next_us = cur + period_us;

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
        if (ow != g_rec.info.width || oh != g_rec.info.height)
            continue;

        EnterCriticalSection(&g_rec.cs);
        if (g_rec.r_cnt >= RING_SLOTS) {
            InterlockedIncrement(&g_rec.frames_drop);
        } else {
            RawFrameSlot &sl = g_rec.ring[g_rec.r_tail];
            sl.yuv.swap(scratch);
            sl.ts_us = ts ? (uint64_t)ts : now_us();
            sl.w = ow; sl.h = oh; sl.ready = true;
            g_rec.r_tail = (g_rec.r_tail + 1) % RING_SLOTS;
            g_rec.r_cnt++;
            SetEvent(g_rec.ev_frame);
        }
        LeaveCriticalSection(&g_rec.cs);
        if (scratch.size() < yuv_cap)
            scratch.resize(yuv_cap);
    }
    SetEvent(g_rec.ev_frame);
    release_ctrl(ctrl);
    return 0;
}

static bool enqueue_write_pkt(SessionCtrl *ctrl, WritePkt &&pkt) {
    size_t sz = pkt.data.size();
    for (;;) {
        if (InterlockedCompareExchange(&ctrl->write_err, 0, 0))
            return false;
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

static DWORD WINAPI writer_thread_fn(LPVOID arg) {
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
            if (g_rec.write_q_bytes >= pkt.data.size())
                g_rec.write_q_bytes -= pkt.data.size();
            else
                g_rec.write_q_bytes = 0;
            have = true;
            SetEvent(g_rec.ev_write_space);
        } else if (g_rec.write_eof) {
            done = true;
        }
        LeaveCriticalSection(&g_rec.w_cs);

        if (!have) {
            if (done) break;
            WaitForSingleObject(g_rec.ev_write, 25);
            continue;
        }

        if (!write_failed) {
            bool ok = pkt.is_video
                ? g_rec.mux.write_video_annexb(pkt.data.data(), pkt.data.size(), pkt.dur, pkt.is_key, pkt.prev_dur)
                : g_rec.mux.write_audio_aac(pkt.data.data(), pkt.data.size(), pkt.dur);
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
        /* MEDIA-14: remove unplayable file if salvage failed so it does not stay on a full disk. */
        if (local_out_path[0])
            DeleteFileA(local_out_path);
        char tmp[160];
        snprintf(tmp, sizeof tmp, "Recording lost - failed to finalize %s", local_out_path);
        set_err_msg(tmp);
    }

    release_ctrl(ctrl);
    return write_failed ? 1 : 0;
}

static DWORD WINAPI encode_thread_fn(LPVOID arg) {
    SessionCtrl *ctrl = (SessionCtrl *)arg;
    ISVCEncoder *enc = NULL;
    HANDLE_AACENCODER aac = NULL;
    uint32_t w = g_rec.info.width;
    uint32_t h = g_rec.info.height;
    uint32_t fps = g_rec.target_fps ? g_rec.target_fps : 30u;
    uint32_t y_sz = w * h;
    uint32_t uv_sz = (w >> 1) * (h >> 1);

    if (WelsCreateSVCEncoder(&enc) != 0 || !enc) {
        set_err_msg("Failed to initialize OpenH264 encoder");
        on_enc_auto_stop(ctrl);
        release_ctrl(ctrl);
        return 1;
    }

    int log_lvl = WELS_LOG_QUIET;
    enc->SetOption(ENCODER_OPTION_TRACE_LEVEL, &log_lvl);

    SEncParamExt param;
    memset(&param, 0, sizeof param);
    enc->GetDefaultParams(&param);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int ncpu = (int)si.dwNumberOfProcessors;
    int threads = (ncpu >= 6) ? (ncpu - 2) : ncpu;
    if (threads > 10) threads = 10;
    if (threads < 1) threads = 1;

    param.iUsageType              = CAMERA_VIDEO_REAL_TIME;
    param.iPicWidth               = (int)w;
    param.iPicHeight              = (int)h;
    param.fMaxFrameRate           = (float)fps;
    param.iRCMode                 = RC_OFF_MODE; /* constant QP: crisp UI text, zero RC starvation */
    param.iMultipleThreadIdc      = (unsigned short)threads;
    param.uiIntraPeriod           = fps * 2u; /* keyframe every 2s: fast scrubbing, half the IDR spikes */
    param.eSpsPpsIdStrategy       = CONSTANT_ID;
    param.iEntropyCodingModeFlag  = 1; /* CABAC (High Profile) */
    param.iLoopFilterDisableIdc   = 2; /* deblock within slices; light offsets keep 1px text crisp */
    param.iLoopFilterAlphaC0Offset = -1;
    param.iLoopFilterBetaOffset    = -1;
    param.bEnableFrameSkip        = false;
    param.bEnableDenoise          = false;
    param.bEnableSceneChangeDetect = false;
    param.bEnableBackgroundDetection = false;
    param.bEnableAdaptiveQuant    = false;
    param.iComplexityMode         = (fps >= 60u && w >= 2560u) ? LOW_COMPLEXITY : MEDIUM_COMPLEXITY;
    param.iSpatialLayerNum        = 1;
    param.sSpatialLayers[0].iVideoWidth        = (int)w;
    param.sSpatialLayers[0].iVideoHeight       = (int)h;
    param.sSpatialLayers[0].fFrameRate         = (float)fps;
    param.sSpatialLayers[0].uiProfileIdc       = PRO_HIGH;
    param.sSpatialLayers[0].iDLayerQp          = 18;
    param.sSpatialLayers[0].sSliceArgument.uiSliceMode = SM_FIXEDSLCNUM_SLICE;
    param.sSpatialLayers[0].sSliceArgument.uiSliceNum  = (unsigned int)threads;

    if (enc->InitializeExt(&param) != cmResultSuccess) {
        char tmp[160];
        snprintf(tmp, sizeof tmp, "OpenH264 InitializeExt failed (%ux%u)", w, h);
        set_err_msg(tmp);
        WelsDestroySVCEncoder(enc);
        on_enc_auto_stop(ctrl);
        release_ctrl(ctrl);
        return 1;
    }

    int video_fmt = videoFormatI420;
    enc->SetOption(ENCODER_OPTION_DATAFORMAT, &video_fmt);

    bool audio_ready = false;
    uint32_t aac_frame_len = 1024;
    uint8_t aac_asc[16] = {};
    uint32_t aac_asc_len = 0;
    if (g_rec.want_audio && g_rec.info.audio_ok) {
        if (aacEncOpen(&aac, 0, 2) == AACENC_OK) {
            bool ok = true;
            ok = ok && aacEncoder_SetParam(aac, AACENC_AOT, AOT_AAC_LC) == AACENC_OK;
            ok = ok && aacEncoder_SetParam(aac, AACENC_SAMPLERATE, g_rec.info.audio_rate) == AACENC_OK;
            ok = ok && aacEncoder_SetParam(aac, AACENC_CHANNELMODE, MODE_2) == AACENC_OK;
            ok = ok && aacEncoder_SetParam(aac, AACENC_CHANNELORDER, 1) == AACENC_OK;
            ok = ok && aacEncoder_SetParam(aac, AACENC_BITRATE, 192000) == AACENC_OK;
            ok = ok && aacEncoder_SetParam(aac, AACENC_TRANSMUX, TT_MP4_RAW) == AACENC_OK;
            ok = ok && aacEncEncode(aac, NULL, NULL, NULL, NULL) == AACENC_OK;
            if (ok) {
                AACENC_InfoStruct ainfo;
                memset(&ainfo, 0, sizeof ainfo);
                if (aacEncInfo(aac, &ainfo) == AACENC_OK && ainfo.confSize > 0 && ainfo.confSize <= sizeof aac_asc) {
                    aac_frame_len = ainfo.frameLength ? ainfo.frameLength : 1024u;
                    memcpy(aac_asc, ainfo.confBuf, ainfo.confSize);
                    aac_asc_len = ainfo.confSize;
                    audio_ready = true;
                }
            }
            if (!audio_ready) { aacEncClose(&aac); aac = NULL; }
        }
    }

    char local_out_path[MAX_PATH];
    bool use_create_new = false;
    EnterCriticalSection(&g_rec.cs);
    snprintf(local_out_path, sizeof local_out_path, "%s", g_rec.out_path);
    use_create_new = g_rec.auto_path;
    LeaveCriticalSection(&g_rec.cs);

    if (!open_mux_file(g_rec.mux, local_out_path, sizeof local_out_path, use_create_new,
                       w, h, g_rec.info.audio_rate, g_rec.info.audio_channels)) {
        char tmp[160];
        snprintf(tmp, sizeof tmp, "Cannot create %s", local_out_path);
        set_err_msg(tmp);
        if (aac) aacEncClose(&aac);
        enc->Uninitialize();
        WelsDestroySVCEncoder(enc);
        on_enc_auto_stop(ctrl);
        release_ctrl(ctrl);
        return 1;
    }
    EnterCriticalSection(&g_rec.cs);
    snprintf(g_rec.out_path, sizeof g_rec.out_path, "%s", local_out_path);
    LeaveCriticalSection(&g_rec.cs);

    if (audio_ready && aac_asc_len > 0)
        g_rec.mux.set_audio_config(aac_asc, aac_asc_len);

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
        if (aac) aacEncClose(&aac);
        enc->Uninitialize();
        WelsDestroySVCEncoder(enc);
        on_enc_auto_stop(ctrl);
        release_ctrl(ctrl);
        return 1;
    }
    g_rec.th_wr = th_wr;

    std::vector<uint8_t> cur_yuv(g_rec.info.yuv_bytes);
    std::vector<int16_t> pcm_fifo;
    pcm_fifo.reserve(16384 * 2);
    std::vector<int16_t> pcm_tmp(4096 * 2);
    uint8_t aac_out[8192];

    uint64_t start_us = 0;
    uint64_t prev_ts_us = 0;
    uint32_t default_dur_90k = 90000u / fps;
    uint64_t total_audio_frames = 0;
    bool write_failed = false;

    auto drain_audio = [&](uint64_t cur_elapsed_us) -> bool {
        if (!audio_ready || write_failed) return !write_failed;
        DWORD got = 0;
        while (g_pCapAudio(pcm_tmp.data(), 4096, &got) && got > 0) {
            g_rec.aud_frames_got += got;
            pcm_fifo.insert(pcm_fifo.end(), pcm_tmp.begin(), pcm_tmp.begin() + (size_t)got * 2u);
            if (got < 4096) break;
        }
        /* If no audio hardware mixed frames (e.g., QEMU without HDA/USB audio), keep timeline silent-synced. */
        uint64_t expected_frames = (cur_elapsed_us * (uint64_t)g_rec.info.audio_rate) / 1000000ull;
        uint64_t queued_frames = pcm_fifo.size() / 2u;
        if (total_audio_frames + queued_frames + aac_frame_len * 4ull < expected_frames) {
            uint64_t pad = expected_frames - (total_audio_frames + queued_frames);
            if (pad > 48000ull) pad = 48000ull;
            pcm_fifo.insert(pcm_fifo.end(), (size_t)pad * 2u, 0);
        }
        size_t need_samples = (size_t)aac_frame_len * 2u;
        size_t rd_off = 0;
        while (pcm_fifo.size() - rd_off >= need_samples) {
            AACENC_BufDesc in_b = {}, out_b = {};
            AACENC_InArgs in_a = {};
            AACENC_OutArgs out_a = {};
            void *in_ptr = pcm_fifo.data() + rd_off;
            int in_id = IN_AUDIO_DATA;
            int in_sz = (int)(need_samples * sizeof(int16_t));
            int in_el = (int)sizeof(int16_t);
            in_b.numBufs = 1; in_b.bufs = &in_ptr; in_b.bufferIdentifiers = &in_id;
            in_b.bufSizes = &in_sz; in_b.bufElSizes = &in_el;

            void *out_ptr = aac_out;
            int out_id = OUT_BITSTREAM_DATA;
            int out_sz = (int)sizeof(aac_out);
            int out_el = 1;
            out_b.numBufs = 1; out_b.bufs = &out_ptr; out_b.bufferIdentifiers = &out_id;
            out_b.bufSizes = &out_sz; out_b.bufElSizes = &out_el;

            in_a.numInSamples = (INT)need_samples;
            if (aacEncEncode(aac, &in_b, &out_b, &in_a, &out_a) == AACENC_OK && out_a.numOutBytes > 0) {
                WritePkt pkt;
                pkt.data.assign(aac_out, aac_out + (size_t)out_a.numOutBytes);
                pkt.dur = aac_frame_len;
                pkt.is_video = false;
                if (!enqueue_write_pkt(ctrl, std::move(pkt))) {
                    write_failed = true;
                    break;
                }
                total_audio_frames += aac_frame_len;
                g_rec.aud_pkts_out++;
            }
            rd_off += need_samples;
        }
        if (rd_off > 0)
            pcm_fifo.erase(pcm_fifo.begin(), pcm_fifo.begin() + rd_off);
        return !write_failed;
    };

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
            if (InterlockedCompareExchange(&ctrl->stop_req, 0, 0))
                break;
            WaitForSingleObject(g_rec.ev_frame, 25);
            continue;
        }

        if (start_us == 0) { start_us = ts_us; }
        uint64_t elapsed_us = (ts_us >= start_us) ? (ts_us - start_us) : 0;
        /* MEDIA-16: ts_us - prev_ts_us is the duration of the PREVIOUS emitted frame,
           not the newly arriving frame (which gets default_dur_90k until the next frame). */
        uint32_t prev_dur_90k = 0;
        if (prev_ts_us != 0 && ts_us > prev_ts_us) {
            uint64_t dt_us = ts_us - prev_ts_us;
            if (dt_us >= 5000ull && dt_us <= 10000000ull)
                prev_dur_90k = (uint32_t)((dt_us * 90000ull) / 1000000ull);
            else
                prev_dur_90k = default_dur_90k;
        }

        SSourcePicture pic;
        memset(&pic, 0, sizeof pic);
        pic.iPicWidth    = (int)w;
        pic.iPicHeight   = (int)h;
        pic.iColorFormat = videoFormatI420;
        pic.iStride[0]   = (int)w;
        pic.iStride[1]   = (int)(w >> 1);
        pic.iStride[2]   = (int)(w >> 1);
        pic.pData[0]     = cur_yuv.data();
        pic.pData[1]     = cur_yuv.data() + y_sz;
        pic.pData[2]     = cur_yuv.data() + y_sz + uv_sz;
        pic.uiTimeStamp  = (long long)(elapsed_us / 1000ull);

        SFrameBSInfo bsi;
        memset(&bsi, 0, sizeof bsi);
        uint64_t et0 = now_us();
        int erc = enc->EncodeFrame(&pic, &bsi);
        g_rec.enc_us_sum += now_us() - et0;
        g_rec.enc_cnt++;
        if (erc == cmResultSuccess && bsi.eFrameType != videoFrameTypeSkip) {
            size_t total_au = 0;
            for (int l = 0; l < bsi.iLayerNum; l++) {
                const SLayerBSInfo &ly = bsi.sLayerInfo[l];
                for (int n = 0; n < ly.iNalCount; n++)
                    total_au += (size_t)ly.pNalLengthInByte[n];
            }
            if (total_au > 0) {
                WritePkt pkt;
                pkt.data.reserve(total_au);
                for (int l = 0; l < bsi.iLayerNum; l++) {
                    const SLayerBSInfo &ly = bsi.sLayerInfo[l];
                    size_t lbytes = 0;
                    for (int n = 0; n < ly.iNalCount; n++)
                        lbytes += (size_t)ly.pNalLengthInByte[n];
                    if (lbytes > 0)
                        pkt.data.insert(pkt.data.end(), ly.pBsBuf, ly.pBsBuf + lbytes);
                }
                pkt.dur = default_dur_90k;
                pkt.prev_dur = prev_dur_90k;
                pkt.is_video = true;
                pkt.is_key = (bsi.eFrameType == videoFrameTypeIDR || bsi.eFrameType == videoFrameTypeI);
                prev_ts_us = ts_us;
                if (!enqueue_write_pkt(ctrl, std::move(pkt))) {
                    write_failed = true;
                    break;
                }
                InterlockedIncrement(&g_rec.frames_enc);
            }
        }

        if (!drain_audio(elapsed_us))
            break;
        InterlockedExchange(&g_rec.elapsed_sec, (LONG)(elapsed_us / 1000000ull));
    }

    if (start_us && !write_failed)
        drain_audio(now_us() - start_us);

    EnterCriticalSection(&g_rec.w_cs);
    g_rec.write_eof = true;
    LeaveCriticalSection(&g_rec.w_cs);
    SetEvent(g_rec.ev_write);

    WaitForSingleObject(th_wr, INFINITE);
    CloseHandle(th_wr);
    g_rec.th_wr = NULL;

    if (aac) aacEncClose(&aac);
    enc->Uninitialize();
    WelsDestroySVCEncoder(enc);
    if (write_failed || InterlockedCompareExchange(&ctrl->write_err, 0, 0))
        on_enc_auto_stop(ctrl);
    release_ctrl(ctrl);
    return write_failed ? 1 : 0;
}

static void stop_recording();

static bool start_recording(const char *override_path) {
    if (InterlockedCompareExchange(&g_rec.active, 0, 0)) return true;
    if (g_rec.th_cap || g_rec.th_enc || g_rec.cap_started || g_rec.cur_ctrl) {
        if (g_rec.th_enc && WaitForSingleObject(g_rec.th_enc, 0) != WAIT_OBJECT_0) {
            set_err_msg("Previous recording is still finalizing");
            return false;
        }
        stop_recording();
        if (g_rec.th_cap || g_rec.th_enc) return false;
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
    if (!g_rec.th_enc) release_ctrl(ctrl);
    g_rec.th_cap = CreateThread(NULL, 512u << 10, capture_thread_fn, ctrl, 0, NULL);
    if (!g_rec.th_cap) release_ctrl(ctrl);
    if (!g_rec.th_enc || !g_rec.th_cap) {
        set_err_msg("Failed to start recorder threads");
        stop_recording();
        return false;
    }
    return true;
}

static void stop_recording() {
    if (!g_rec.th_cap && !g_rec.th_enc && !g_rec.cap_started && !g_rec.cur_ctrl &&
        !InterlockedCompareExchange(&g_rec.active, 0, 0))
        return;
    if (g_rec.cur_ctrl)
        InterlockedExchange(&g_rec.cur_ctrl->stop_req, 1);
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

static void launch_player(const char *path) {
    if (!path || !path[0]) return;
    char cmd[MAX_PATH + 48];
    snprintf(cmd, sizeof cmd, "\"C:\\PetraOS\\system\\player.exe\" \"%s\"", path);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    if (CreateProcessA("C:\\PetraOS\\system\\player.exe", cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

/* ----------------------------------------------------- Catppuccin UI */

enum {
    BTN_RECORD = 0,
    BTN_RES    = 1,
    BTN_FPS    = 2,
    BTN_AUDIO  = 3,
    BTN_PLAY   = 4,
    BTN_COUNT  = 5
};

static HFONT g_fnt, g_fnt_bold, g_fnt_sm;
static RECT  g_btn[BTN_COUNT];
static int   g_hover = -1;
static int   g_w = 480, g_h = 188;

static COLORREF c_bg      = RGB(0x1E, 0x1E, 0x2E);
static COLORREF c_mantle  = RGB(0x18, 0x18, 0x25);
static COLORREF c_surf0   = RGB(0x31, 0x32, 0x44);
static COLORREF c_surf1   = RGB(0x45, 0x47, 0x5A);
static COLORREF c_text    = RGB(0xCD, 0xD6, 0xF4);
static COLORREF c_sub     = RGB(0xA6, 0xAD, 0xC8);
static COLORREF c_red     = RGB(0xF3, 0x8B, 0xA8);
static COLORREF c_red_bg  = RGB(0x4A, 0x1D, 0x28);
static COLORREF c_green   = RGB(0xA6, 0xE3, 0xA1);
static COLORREF c_blue    = RGB(0x89, 0xB4, 0xFA);

static void fill_rrect(HDC dc, RECT r, int rad, COLORREF fill, COLORREF border) {
    HBRUSH br = CreateSolidBrush(fill);
    HPEN   pn = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ ob = SelectObject(dc, br);
    HGDIOBJ op = SelectObject(dc, pn);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, rad, rad);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(pn);
    DeleteObject(br);
}

static void draw_btn(HDC dc, int id, const char *label, COLORREF fill, COLORREF border, COLORREF txt, bool bold) {
    fill_rrect(dc, g_btn[id], 10, fill, border);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, txt);
    SelectObject(dc, bold ? g_fnt_bold : g_fnt);
    DrawTextA(dc, label, -1, &g_btn[id], DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

static void layout_btns() {
    int pad = 16;
    int bw3 = (g_w - pad * 2 - 16) / 3;
    int y2 = 56, h2 = 34;
    g_btn[BTN_RES]   = { pad,                 y2, pad + bw3,             y2 + h2 };
    g_btn[BTN_FPS]   = { pad + bw3 + 8,       y2, pad + bw3 * 2 + 8,     y2 + h2 };
    g_btn[BTN_AUDIO] = { pad + bw3 * 2 + 16,  y2, g_w - pad,             y2 + h2 };

    int y3 = 104, h3 = 40;
    int play_w = 132;
    g_btn[BTN_RECORD] = { pad,                  y3, g_w - pad - play_w - 10, y3 + h3 };
    g_btn[BTN_PLAY]   = { g_w - pad - play_w,   y3, g_w - pad,               y3 + h3 };
}

static void paint_ui(HDC hdc) {
    RECT rc = { 0, 0, g_w, g_h };
    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bm = CreateCompatibleBitmap(hdc, g_w, g_h);
    HGDIOBJ obm = SelectObject(mem, bm);

    HBRUSH bg = CreateSolidBrush(c_bg);
    FillRect(mem, &rc, bg);
    DeleteObject(bg);

    /* Top status strip */
    RECT top = { 0, 0, g_w, 44 };
    HBRUSH mb = CreateSolidBrush(c_mantle);
    FillRect(mem, &top, mb);
    DeleteObject(mb);

    bool rec = InterlockedCompareExchange(&g_rec.active, 0, 0) != 0;
    LONG sec = InterlockedCompareExchange(&g_rec.elapsed_sec, 0, 0);
    LONG fenc = InterlockedCompareExchange(&g_rec.frames_enc, 0, 0);
    LONG fdrp = InterlockedCompareExchange(&g_rec.frames_drop, 0, 0);

    /* Status dot */
    RECT dot = { 16, 16, 28, 28 };
    fill_rrect(mem, dot, 12, rec ? c_red : c_green, rec ? c_red : c_green);

    SetBkMode(mem, TRANSPARENT);
    SelectObject(mem, g_fnt_bold);
    SetTextColor(mem, rec ? c_red : c_text);
    char hdr[64];
    if (rec)
        snprintf(hdr, sizeof hdr, "RECORDING   %02ld:%02ld", sec / 60, sec % 60);
    else
        snprintf(hdr, sizeof hdr, "READY TO RECORD");
    RECT tr = { 36, 0, 260, 44 };
    DrawTextA(mem, hdr, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    /* Right telemetry */
    SelectObject(mem, g_fnt_sm);
    SetTextColor(mem, c_sub);
    char stat[96];
    if (rec) {
        double mb = (double)g_rec.bytes_out / (1024.0 * 1024.0);
        snprintf(stat, sizeof stat, "%ux%u  %ld f (%ld drop)  %.1f MB%s",
                 g_rec.info.width, g_rec.info.height, fenc, fdrp, mb,
                 g_rec.info.gpu_accel ? "  [GPU]" : "");
    } else {
        int sw = GetSystemMetrics(SM_CXSCREEN);
        int sh = GetSystemMetrics(SM_CYSCREEN);
        int ow = (sw >> g_rec.scale_shift) & ~7;
        int oh = (sh >> g_rec.scale_shift) & ~1;
        snprintf(stat, sizeof stat, "%dx%d  @ %lu fps  H.264+AAC", ow, oh, g_rec.target_fps);
    }
    RECT sr = { 210, 0, g_w - 16, 44 };
    DrawTextA(mem, stat, -1, &sr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    /* Settings pills */
    char lbl_res[32], lbl_fps[24], lbl_aud[24];
    snprintf(lbl_res, sizeof lbl_res, "Res: %s", g_rec.scale_shift ? "HD (Half)" : "Native");
    snprintf(lbl_fps, sizeof lbl_fps, "FPS: %lu", g_rec.target_fps);
    snprintf(lbl_aud, sizeof lbl_aud, "Audio: %s", g_rec.want_audio ? "On" : "Off");

    COLORREF dis_txt = RGB(0x6C, 0x70, 0x86);
    draw_btn(mem, BTN_RES,   lbl_res, (!rec && g_hover == BTN_RES)   ? c_surf1 : c_surf0, (!rec && g_hover == BTN_RES)   ? c_blue : c_surf1, rec ? dis_txt : c_text, false);
    draw_btn(mem, BTN_FPS,   lbl_fps, (!rec && g_hover == BTN_FPS)   ? c_surf1 : c_surf0, (!rec && g_hover == BTN_FPS)   ? c_blue : c_surf1, rec ? dis_txt : c_text, false);
    draw_btn(mem, BTN_AUDIO, lbl_aud, (!rec && g_hover == BTN_AUDIO) ? c_surf1 : c_surf0, (!rec && g_hover == BTN_AUDIO) ? c_blue : c_surf1, rec ? dis_txt : (g_rec.want_audio ? c_green : c_sub), false);

    /* Record / Stop primary button */
    if (rec) {
        draw_btn(mem, BTN_RECORD, "Stop Recording  (Alt+F9)",
                 g_hover == BTN_RECORD ? RGB(0x64, 0x24, 0x34) : c_red_bg, c_red, c_text, true);
    } else {
        draw_btn(mem, BTN_RECORD, "Start Recording  (Alt+F9)",
                 g_hover == BTN_RECORD ? RGB(0x52, 0x24, 0x34) : RGB(0x3B, 0x1D, 0x2A), c_red, c_red, true);
    }

    char err_copy[160];
    char out_copy[MAX_PATH];
    char last_copy[MAX_PATH];
    EnterCriticalSection(&g_rec.cs);
    snprintf(err_copy, sizeof err_copy, "%s", g_rec.err_msg);
    snprintf(out_copy, sizeof out_copy, "%s", g_rec.out_path);
    snprintf(last_copy, sizeof last_copy, "%s", g_last_file);
    LeaveCriticalSection(&g_rec.cs);

    /* Play Last button */
    bool can_play = !rec && last_copy[0] != 0;
    draw_btn(mem, BTN_PLAY, "Play Last",
             (can_play && g_hover == BTN_PLAY) ? c_surf1 : c_surf0,
             (can_play && g_hover == BTN_PLAY) ? c_green : c_surf1,
             can_play ? c_green : dis_txt, true);

    /* Footer */
    SelectObject(mem, g_fnt_sm);
    SetTextColor(mem, err_copy[0] ? c_red : c_sub);
    char foot[320];
    if (err_copy[0])
        snprintf(foot, sizeof foot, "%s", err_copy);
    else if (rec)
        snprintf(foot, sizeof foot, "Saving to %s", out_copy);
    else if (last_copy[0])
        snprintf(foot, sizeof foot, "Saved: %s", last_copy);
    else
        snprintf(foot, sizeof foot, "Saves H.264+AAC MP4 to C:\\Videos\\  (Alt+F9 or Win+Shift+R)");
    RECT fr = { 16, 152, g_w - 16, g_h - 6 };
    DrawTextA(mem, foot, -1, &fr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    BitBlt(hdc, 0, 0, g_w, g_h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, obm);
    DeleteObject(bm);
    DeleteDC(mem);
}

static int hit_btn(int x, int y) {
    POINT pt = { x, y };
    for (int i = 0; i < BTN_COUNT; i++)
        if (PtInRect(&g_btn[i], pt)) return i;
    return -1;
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE:
        g_w = LOWORD(lp); g_h = HIWORD(lp);
        layout_btns();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        int h = hit_btn((short)LOWORD(lp), (short)HIWORD(lp));
        if (h != g_hover) { g_hover = h; InvalidateRect(hwnd, NULL, FALSE); }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        int h = hit_btn((short)LOWORD(lp), (short)HIWORD(lp));
        bool rec = InterlockedCompareExchange(&g_rec.active, 0, 0) != 0;
        if (h == BTN_RECORD) {
            if (rec) stop_recording();
            else     start_recording(NULL);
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
        if (!InterlockedCompareExchange(&g_rec.active, 0, 0))
            stop_recording();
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
            if (rec) stop_recording();
            else     start_recording(NULL);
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
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

/* ----------------------------------------------------- Entry Point */

int WINAPI WinMain(HINSTANCE hi, HINSTANCE, LPSTR cmdline, int) {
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

    /* Parse optional CLI arguments: --autostart, --native, --fps 60, --no-audio */
    bool autostart = false;
    if (cmdline && cmdline[0]) {
        char copy[512];
        snprintf(copy, sizeof copy, "%s", cmdline);
        char *ctx = NULL;
        char *tok = strtok_s(copy, " \t", &ctx);
        while (tok) {
            if (_stricmp(tok, "--autostart") == 0) autostart = true;
            else if (_stricmp(tok, "--native") == 0) g_rec.scale_shift = 0;
            else if (_stricmp(tok, "--no-audio") == 0) g_rec.want_audio = false;
            else if (_stricmp(tok, "--fps") == 0) {
                char *v = strtok_s(NULL, " \t", &ctx);
                if (v) { int f = atoi(v); if (f == 30 || f == 60) g_rec.target_fps = (DWORD)f; }
            }
            tok = strtok_s(NULL, " \t", &ctx);
        }
    }

    g_fnt      = CreateFontA(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");
    g_fnt_bold = CreateFontA(-14, 0, 0, 0, FW_BOLD,   0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");
    g_fnt_sm   = CreateFontA(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");

    WNDCLASSA wc = {};
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = hi;
    wc.lpszClassName = "PetraRecorderWnd";
    wc.hCursor       = LoadCursorA(NULL, IDC_ARROW);
    RegisterClassA(&wc);

    RECT wr = { 0, 0, g_w, g_h };
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&wr, style, FALSE);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    int sx = GetSystemMetrics(SM_CXSCREEN);
    int sy = GetSystemMetrics(SM_CYSCREEN);
    int wx = sx - ww - 24;
    int wy = sy - wh - 64;
    if (wx < 20) wx = 20;
    if (wy < 20) wy = 20;

    g_hwnd = CreateWindowExA(0, wc.lpszClassName, "Screen Recorder", style,
                             wx, wy, ww, wh, NULL, NULL, hi, NULL);
    layout_btns();
    ShowWindow(g_hwnd, autostart ? SW_SHOWMINIMIZED : SW_SHOW);
    UpdateWindow(g_hwnd);
    SetTimer(g_hwnd, 1, 200, NULL);

    if (autostart)
        start_recording(NULL);

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    stop_recording();
    KillTimer(g_hwnd, 1);
    if (g_fnt) DeleteObject(g_fnt);
    if (g_fnt_bold) DeleteObject(g_fnt_bold);
    if (g_fnt_sm) DeleteObject(g_fnt_sm);
    CloseHandle(g_rec.ev_frame);
    CloseHandle(g_rec.ev_write);
    CloseHandle(g_rec.ev_write_space);
    DeleteCriticalSection(&g_rec.w_cs);
    DeleteCriticalSection(&g_rec.cs);
    return 0;
}
