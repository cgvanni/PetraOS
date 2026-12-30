/* player.cpp -- Built-in PetraOS Media Player for royalty-free VP9 + Opus .webm videos.
 *
 * Usage:
 *   player.exe <file.webm>    open and play the video
 *   player.exe                open the newest .webm in C:\Videos\
 *   player.exe --info <file>  headless verify: demux + decode video & audio, print summary
 *
 * Controls:
 *   Space          Play / Pause
 *   Left / Right   Seek -5s / +5s
 *   Click/drag bar Scrub to any timestamp
 *   M / Up / Down  Mute / Volume +-10%
 *   F / DblClick   Toggle Fullscreen (Esc exits fullscreen or closes)
 *   O              Open .webm file
 *   PgUp / PgDn    Previous / Next video in folder
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <commdlg.h>
#include <emmintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <string>
#include <vector>

#include "vpx/vpx_decoder.h"
#include "vpx/vp8dx.h"
#include "opus.h"
#include "webm_io.h"
#define UI_COLORS_ONLY
#include "ui.h"

/* ----------------------------------------------------- Fast SSE2 I420 -> BGRA32 */

static void i420_to_bgra_sse2(const uint8_t *y_p, int y_s, const uint8_t *u_p, int u_s,
                              const uint8_t *v_p, int v_s, uint32_t *dst, int w, int h)
{
    /* BT.601 studio range:
       C = Y - 16, D = U - 128, E = V - 128
       R = clamp((298*C + 409*E + 128) >> 8)
       G = clamp((298*C - 100*D - 208*E + 128) >> 8)
       B = clamp((298*C + 516*D + 128) >> 8)
       Using Q6 fixed point (>> 6):
       c_k = 75 (298/4), vr = 102, ug = -25, vg = -52, ub = 129, rnd = 32. */
    const __m128i zero = _mm_setzero_si128();
    const __m128i k16 = _mm_set1_epi16(16);
    const __m128i k128 = _mm_set1_epi16(128);
    const __m128i k_y = _mm_set1_epi16(75);
    const __m128i k_vr = _mm_set1_epi16(102);
    const __m128i k_ug = _mm_set1_epi16(-25);
    const __m128i k_vg = _mm_set1_epi16(-52);
    const __m128i k_ub = _mm_set1_epi16(129);
    const __m128i k_rnd = _mm_set1_epi16(32);
    const __m128i k_ff = _mm_set1_epi8((char)0xFF);

    for (int y = 0; y < h; y++) {
        const uint8_t *yr = y_p + (size_t)y * y_s;
        const uint8_t *ur = u_p + (size_t)(y >> 1) * u_s;
        const uint8_t *vr = v_p + (size_t)(y >> 1) * v_s;
        uint32_t *out = dst + (size_t)y * w;

        int x = 0;
        for (; x + 8 <= w; x += 8) {
            /* Load 8 Y bytes -> 8x i16 */
            __m128i y8 = _mm_loadl_epi64((const __m128i *)(yr + x));
            __m128i y16 = _mm_sub_epi16(_mm_unpacklo_epi8(y8, zero), k16);
            __m128i cy = _mm_add_epi16(_mm_mullo_epi16(y16, k_y), k_rnd);

            /* Load 4 U and 4 V bytes, duplicate each pair for 8 pixels */
            uint32_t u4_raw, v4_raw;
            memcpy(&u4_raw, ur + (x >> 1), 4);
            memcpy(&v4_raw, vr + (x >> 1), 4);
            __m128i u4 = _mm_cvtsi32_si128((int)u4_raw);
            __m128i v4 = _mm_cvtsi32_si128((int)v4_raw);
            __m128i u8 = _mm_unpacklo_epi8(u4, u4);
            __m128i v8 = _mm_unpacklo_epi8(v4, v4);
            __m128i d16 = _mm_sub_epi16(_mm_unpacklo_epi8(u8, zero), k128);
            __m128i e16 = _mm_sub_epi16(_mm_unpacklo_epi8(v8, zero), k128);

            __m128i r16 = _mm_srai_epi16(_mm_adds_epi16(cy, _mm_mullo_epi16(e16, k_vr)), 6);
            __m128i g16 =
                _mm_srai_epi16(_mm_adds_epi16(cy, _mm_adds_epi16(_mm_mullo_epi16(d16, k_ug),
                                                                 _mm_mullo_epi16(e16, k_vg))),
                               6);
            __m128i b16 = _mm_srai_epi16(_mm_adds_epi16(cy, _mm_mullo_epi16(d16, k_ub)), 6);

            __m128i r8 = _mm_packus_epi16(r16, zero);
            __m128i g8 = _mm_packus_epi16(g16, zero);
            __m128i b8 = _mm_packus_epi16(b16, zero);

            __m128i bg = _mm_unpacklo_epi8(b8, g8);
            __m128i ra = _mm_unpacklo_epi8(r8, k_ff);
            __m128i lo = _mm_unpacklo_epi16(bg, ra);
            __m128i hi = _mm_unpackhi_epi16(bg, ra);
            _mm_storeu_si128((__m128i *)(out + x), lo);
            _mm_storeu_si128((__m128i *)(out + x + 4), hi);
        }
        for (; x < w; x++) {
            int c = (int)yr[x] - 16;
            int d = (int)ur[x >> 1] - 128;
            int e = (int)vr[x >> 1] - 128;
            int r = (298 * c + 409 * e + 128) >> 8;
            int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            int b = (298 * c + 516 * d + 128) >> 8;

            if (r < 0) {
                r = 0;
            } else if (r > 255) {
                r = 255;
            }

            if (g < 0) {
                g = 0;
            } else if (g > 255) {
                g = 255;
            }

            if (b < 0) {
                b = 0;
            } else if (b > 255) {
                b = 255;
            }

            out[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
}

static void i420_to_bgra_scaled(const uint8_t *y_p, int y_s, const uint8_t *u_p, int u_s,
                                const uint8_t *v_p, int v_s, int sw, int sh, uint32_t *dst, int dw,
                                int dh, std::vector<int> &x_lut, int &lut_sw, int &lut_dw)
{
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) {
        return;
    }

    if (dw == sw && dh == sh) {
        i420_to_bgra_sse2(y_p, y_s, u_p, u_s, v_p, v_s, dst, dw, dh);
        return;
    }

    /* Store 24.8 fixed-point source-center X coordinates in x_lut. */
    if (lut_sw != sw || lut_dw != dw || (int)x_lut.size() != dw) {
        x_lut.resize((size_t)dw);
        int max_fx = (sw - 1) << 8;
        for (int dx = 0; dx < dw; dx++) {
            int fx = (int)((((int64_t)dx * 2 + 1) * sw * 128) / dw - 128);
            if (fx < 0) {
                fx = 0;
            } else if (fx > max_fx) {
                fx = max_fx;
            }

            x_lut[(size_t)dx] = fx;
        }
        lut_sw = sw;
        lut_dw = dw;
    }

    bool area_down = (dw * 2 <= sw && dh * 2 <= sh);
    if (area_down) {
        /* Area box filter for >= 2x downscale: prevents aliasing on small desktop text. */
        for (int dy = 0; dy < dh; dy++) {
            int sy0 = (int)((int64_t)dy * sh / dh);

            int sy1 = (int)((int64_t)(dy + 1) * sh / dh);
            if (sy1 <= sy0) {
                sy1 = sy0 + 1;
            }

            if (sy1 > sh) {
                sy1 = sh;
            }

            int sym = (sy0 + sy1) >> 1;
            const uint8_t *ur = u_p + (size_t)(sym >> 1) * u_s;
            const uint8_t *vr = v_p + (size_t)(sym >> 1) * v_s;
            uint32_t *out = dst + (size_t)dy * dw;
            for (int dx = 0; dx < dw; dx++) {
                int sx0 = (int)((int64_t)dx * sw / dw);

                int sx1 = (int)((int64_t)(dx + 1) * sw / dw);
                if (sx1 <= sx0) {
                    sx1 = sx0 + 1;
                }

                if (sx1 > sw) {
                    sx1 = sw;
                }

                int ysum = 0, cnt = (sy1 - sy0) * (sx1 - sx0);
                for (int sy = sy0; sy < sy1; sy++) {
                    const uint8_t *yr = y_p + (size_t)sy * y_s;
                    for (int sx = sx0; sx < sx1; sx++) {
                        ysum += yr[sx];
                    }
                }
                int sxm = (sx0 + sx1) >> 1;
                int c = (ysum + (cnt >> 1)) / cnt - 16;
                int d = (int)ur[sxm >> 1] - 128;
                int e = (int)vr[sxm >> 1] - 128;
                int r = (298 * c + 409 * e + 128) >> 8;
                int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
                int b = (298 * c + 516 * d + 128) >> 8;

                if (r < 0) {
                    r = 0;
                } else if (r > 255) {
                    r = 255;
                }

                if (g < 0) {
                    g = 0;
                } else if (g > 255) {
                    g = 255;
                }

                if (b < 0) {
                    b = 0;
                } else if (b > 255) {
                    b = 255;
                }

                out[dx] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            }
        }
        return;
    }

    /* Fixed-point bilinear luma interpolation for near-native scales (e.g. 3440x1440 -> 3306x1384).
     */
    int max_fy = (sh - 1) << 8;
    for (int dy = 0; dy < dh; dy++) {
        int fy = (int)((((int64_t)dy * 2 + 1) * sh * 128) / dh - 128);
        if (fy < 0) {
            fy = 0;
        } else if (fy > max_fy) {
            fy = max_fy;
        }

        int sy0 = fy >> 8;
        int wy = fy & 255;
        int wy0 = 256 - wy;
        int sy1 = (sy0 + 1 < sh) ? (sy0 + 1) : sy0;
        const uint8_t *yr0 = y_p + (size_t)sy0 * y_s;
        const uint8_t *yr1 = y_p + (size_t)sy1 * y_s;
        const uint8_t *ur = u_p + (size_t)(sy0 >> 1) * u_s;
        const uint8_t *vr = v_p + (size_t)(sy0 >> 1) * v_s;
        uint32_t *out = dst + (size_t)dy * dw;
        for (int dx = 0; dx < dw; dx++) {
            int fx = x_lut[(size_t)dx];
            int sx0 = fx >> 8;
            int wx = fx & 255;
            int wx0 = 256 - wx;
            int sx1 = (sx0 + 1 < sw) ? (sx0 + 1) : sx0;
            int y0 = yr0[sx0] * wx0 + yr0[sx1] * wx;
            int y1 = yr1[sx0] * wx0 + yr1[sx1] * wx;
            int yv = (y0 * wy0 + y1 * wy + 32768) >> 16;
            int c = yv - 16;
            int d = (int)ur[sx0 >> 1] - 128;
            int e = (int)vr[sx0 >> 1] - 128;
            int r = (298 * c + 409 * e + 128) >> 8;
            int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            int b = (298 * c + 516 * d + 128) >> 8;

            if (r < 0) {
                r = 0;
            } else if (r > 255) {
                r = 255;
            }

            if (g < 0) {
                g = 0;
            } else if (g > 255) {
                g = 255;
            }

            if (b < 0) {
                b = 0;
            } else if (b > 255) {
                b = 255;
            }

            out[dx] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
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

/* ----------------------------------------------------- Audio Output (WinMM) */

static constexpr int AUDIO_BUFS = 10;
static constexpr int AUDIO_BUF_FRAMES = 2048;

struct AudioOut {
    HWAVEOUT hwo = NULL;
    WAVEHDR hdr[AUDIO_BUFS] = {};
    int16_t pcm[AUDIO_BUFS][AUDIO_BUF_FRAMES * 2] = {};
    bool prepared[AUDIO_BUFS] = {};
    int next_slot = 0;
    uint32_t rate = 48000;
    uint32_t channels = 2;

    bool open(uint32_t sr, uint32_t ch)
    {
        close();
        rate = sr ? sr : 48000u;
        channels = (ch == 1 || ch == 2) ? ch : 2u;
        WAVEFORMATEX wf = {};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = (WORD)channels;
        wf.nSamplesPerSec = rate;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = (WORD)(channels * 2u);
        wf.nAvgBytesPerSec = rate * wf.nBlockAlign;

        if (waveOutOpen(&hwo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
            hwo = NULL;
            return false;
        }

        for (int i = 0; i < AUDIO_BUFS; i++) {
            memset(&hdr[i], 0, sizeof hdr[i]);
            hdr[i].lpData = (LPSTR)pcm[i];
            hdr[i].dwBufferLength = (DWORD)(AUDIO_BUF_FRAMES * channels * 2u);

            if (waveOutPrepareHeader(hwo, &hdr[i], sizeof hdr[i]) == MMSYSERR_NOERROR) {
                prepared[i] = true;
                hdr[i].dwFlags |= WHDR_DONE;
            }
        }
        next_slot = 0;
        return true;
    }

    void flush()
    {
        if (!hwo) {
            return;
        }

        waveOutReset(hwo);
        for (int i = 0; i < AUDIO_BUFS; i++) {
            hdr[i].dwFlags |= WHDR_DONE;
        }
        next_slot = 0;
    }

    void close()
    {
        if (!hwo) {
            return;
        }

        waveOutReset(hwo);
        for (int i = 0; i < AUDIO_BUFS; i++) {
            if (prepared[i]) {
                waveOutUnprepareHeader(hwo, &hdr[i], sizeof hdr[i]);
                prepared[i] = false;
            }
        }
        waveOutClose(hwo);
        hwo = NULL;
    }

    bool can_submit() const
    {
        if (!hwo || !prepared[next_slot]) {
            return false;
        }

        return (hdr[next_slot].dwFlags & WHDR_DONE) != 0;
    }

    bool submit(const int16_t *samples, size_t nframes, uint32_t in_channels, int vol_pct,
                bool muted)
    {
        if (!can_submit() || nframes == 0 || in_channels == 0) {
            return false;
        }

        if (nframes > AUDIO_BUF_FRAMES) {
            nframes = AUDIO_BUF_FRAMES;
        }

        size_t ns = nframes * channels;
        int16_t *dst = pcm[next_slot];

        if (muted || vol_pct <= 0) {
            memset(dst, 0, ns * sizeof(int16_t));
        } else if (in_channels == channels) {
            if (vol_pct >= 100) {
                memcpy(dst, samples, ns * sizeof(int16_t));
            } else {
                int g = (vol_pct * 256) / 100;
                for (size_t i = 0; i < ns; i++) {
                    dst[i] = (int16_t)(((int)samples[i] * g) >> 8);
                }
            }
        } else {
            int g = (vol_pct >= 100) ? 256 : (vol_pct * 256) / 100;
            for (size_t f = 0; f < nframes; f++) {
                const int16_t *sf = samples + f * in_channels;
                int16_t *df = dst + f * channels;

                if (channels == 2 && in_channels == 1) {
                    int16_t s = (int16_t)(((int)sf[0] * g) >> 8);
                    df[0] = s;
                    df[1] = s;
                } else if (channels == 1 && in_channels >= 2) {
                    int mix = ((int)sf[0] + (int)sf[1]) / 2;
                    df[0] = (int16_t)((mix * g) >> 8);
                } else {
                    for (uint32_t c = 0; c < channels; c++) {
                        int16_t s = (c < in_channels) ? sf[c] : 0;
                        df[c] = (int16_t)(((int)s * g) >> 8);
                    }
                }
            }
        }

        hdr[next_slot].dwBufferLength = (DWORD)(ns * sizeof(int16_t));
        hdr[next_slot].dwFlags &= ~WHDR_DONE;

        if (waveOutWrite(hwo, &hdr[next_slot], sizeof hdr[next_slot]) != MMSYSERR_NOERROR) {
            hdr[next_slot].dwFlags |= WHDR_DONE;
            return false;
        }

        next_slot = (next_slot + 1) % AUDIO_BUFS;
        return true;
    }
};

/* ----------------------------------------------------- Player State */

struct PlayerState {
    webm::Demuxer demux;
    vpx_codec_ctx_t vdec = {};
    bool vdec_init = false;
    OpusDecoder *adec = NULL;
    AudioOut aout;

    char path[MAX_PATH] = {};
    char err_msg[160] = {};
    std::vector<std::string> folder_files;
    int folder_idx = -1;

    bool loaded = false;
    bool playing = false;
    bool muted = false;
    int vol_pct = 90;

    size_t v_idx = 0;
    size_t a_idx = 0;
    uint64_t cur_pts_us = 0;
    uint64_t play_base_wall_us = 0;
    uint64_t play_base_pts_us = 0;

    /* Viewport-sized BGRA display DIB (rendered directly from I420) */
    HDC disp_dc = NULL;
    HBITMAP disp_bm = NULL;
    HGDIOBJ disp_old = NULL;
    uint32_t *disp_px = NULL;
    int disp_w = 0, disp_h = 0;
    int src_w = 0, src_h = 0;
    bool have_frame = false;
    std::vector<int> scale_x_lut;
    int scale_lut_sw = 0, scale_lut_dw = 0;

    /* Cached control-bar backbuffer DC/bitmap (recreated only on resize) */
    HDC bar_dc = NULL;
    HBITMAP bar_bm = NULL;
    HGDIOBJ bar_old = NULL;
    int bar_w = 0;
    uint64_t bar_last_sec = (uint64_t)-1;

    std::vector<uint8_t> v_pkt;
    std::vector<uint8_t> a_pkt;
    std::vector<int16_t> a_pcm;
    std::vector<int16_t> a_rem;
    size_t a_rem_pos = 0;
    uint32_t a_skip_frames = 0;
};

static PlayerState g_pl;
static int g_w = 960, g_h = 600;
static constexpr int BAR_H = 56;

static void compute_video_fit(int sw, int sh, int &dx, int &dy, int &dw, int &dh)
{
    int vw = g_w;
    int vh = g_h - BAR_H;

    if (vw < 1) {
        vw = 1;
    }

    if (vh < 1) {
        vh = 1;
    }

    if (sw <= 0 || sh <= 0) {
        dx = 0;
        dy = 0;
        dw = vw;
        dh = vh;
        return;
    }

    dw = vw;

    dh = (int)((int64_t)vw * sh / sw);
    if (dh > vh) {
        dh = vh;
        dw = (int)((int64_t)vh * sw / sh);
    }

    if (dw < 1) {
        dw = 1;
    }

    if (dh < 1) {
        dh = 1;
    }

    dx = (vw - dw) / 2;
    dy = (vh - dh) / 2;
}

static void free_bar_dib()
{
    if (g_pl.bar_dc) {
        if (g_pl.bar_old) {
            SelectObject(g_pl.bar_dc, g_pl.bar_old);
        }

        if (g_pl.bar_bm) {
            DeleteObject(g_pl.bar_bm);
        }

        DeleteDC(g_pl.bar_dc);
    }

    g_pl.bar_dc = NULL;
    g_pl.bar_bm = NULL;
    g_pl.bar_old = NULL;
    g_pl.bar_w = 0;
}

static bool ensure_bar_dib(HDC ref_dc, int w)
{
    if (w < 1) {
        return false;
    }

    if (g_pl.bar_dc && g_pl.bar_w == w) {
        return true;
    }

    free_bar_dib();

    g_pl.bar_dc = CreateCompatibleDC(ref_dc);
    if (!g_pl.bar_dc) {
        return false;
    }

    g_pl.bar_bm = CreateCompatibleBitmap(ref_dc, w, BAR_H);
    if (!g_pl.bar_bm) {
        free_bar_dib();
        return false;
    }

    g_pl.bar_old = SelectObject(g_pl.bar_dc, g_pl.bar_bm);
    g_pl.bar_w = w;
    return true;
}

static void free_disp_dib()
{
    if (g_pl.disp_dc) {
        if (g_pl.disp_old) {
            SelectObject(g_pl.disp_dc, g_pl.disp_old);
        }

        if (g_pl.disp_bm) {
            DeleteObject(g_pl.disp_bm);
        }

        DeleteDC(g_pl.disp_dc);
    }

    g_pl.disp_dc = NULL;
    g_pl.disp_bm = NULL;
    g_pl.disp_old = NULL;
    g_pl.disp_px = NULL;
    g_pl.disp_w = 0;
    g_pl.disp_h = 0;
    g_pl.have_frame = false;
}

static bool ensure_disp_dib(int w, int h)
{
    if (w < 1 || h < 1) {
        return false;
    }

    if (g_pl.disp_dc && g_pl.disp_w == w && g_pl.disp_h == h) {
        return true;
    }

    free_disp_dib();
    HDC scr = GetDC(NULL);
    g_pl.disp_dc = CreateCompatibleDC(scr);
    ReleaseDC(NULL, scr);

    if (!g_pl.disp_dc) {
        return false;
    }

    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;

    g_pl.disp_bm = CreateDIBSection(g_pl.disp_dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!g_pl.disp_bm || !bits) {
        free_disp_dib();
        return false;
    }

    g_pl.disp_old = SelectObject(g_pl.disp_dc, g_pl.disp_bm);
    g_pl.disp_px = (uint32_t *)bits;
    g_pl.disp_w = w;
    g_pl.disp_h = h;
    return true;
}

static void close_video()
{
    g_pl.aout.close();

    if (g_pl.adec) {
        opus_decoder_destroy(g_pl.adec);
        g_pl.adec = NULL;
    }

    if (g_pl.vdec_init) {
        vpx_codec_destroy(&g_pl.vdec);
        g_pl.vdec_init = false;
    }

    g_pl.demux.close();
    g_pl.loaded = false;
    g_pl.playing = false;
    g_pl.have_frame = false;
    g_pl.v_idx = 0;
    g_pl.a_idx = 0;
    g_pl.cur_pts_us = 0;
    g_pl.a_rem.clear();
    g_pl.a_rem_pos = 0;
    g_pl.a_skip_frames = 0;
}

static bool decode_one_video(size_t idx, bool render_dib, bool native_res = false)
{
    if (!g_pl.vdec_init || idx >= g_pl.demux.video.samples.size()) {
        return false;
    }

    if (!g_pl.demux.read_sample_raw(g_pl.demux.video.samples[idx], g_pl.v_pkt)) {
        return false;
    }

    if (vpx_codec_decode(&g_pl.vdec, g_pl.v_pkt.data(), (unsigned int)g_pl.v_pkt.size(), NULL, 0) !=
        VPX_CODEC_OK) {
        return false;
    }

    vpx_codec_iter_t iter = NULL;

    vpx_image_t *img = vpx_codec_get_frame(&g_pl.vdec, &iter);
    if (!img) {
        return false;
    }

    if (render_dib) {
        int sw = (int)img->d_w;

        int sh = (int)img->d_h;
        if (sw > 0 && sh > 0) {
            g_pl.src_w = sw;
            g_pl.src_h = sh;
            int dx = 0, dy = 0, dw = sw, dh = sh;

            if (!native_res) {
                compute_video_fit(sw, sh, dx, dy, dw, dh);
            }

            if (ensure_disp_dib(dw, dh)) {
                i420_to_bgra_scaled(img->planes[0], img->stride[0], img->planes[1], img->stride[1],
                                    img->planes[2], img->stride[2], sw, sh, g_pl.disp_px, dw, dh,
                                    g_pl.scale_x_lut, g_pl.scale_lut_sw, g_pl.scale_lut_dw);
                g_pl.have_frame = true;
            }
        }
    }

    return true;
}

static void resync_audio_to(uint64_t target_us)
{
    g_pl.aout.flush();
    g_pl.a_rem.clear();
    g_pl.a_rem_pos = 0;
    g_pl.a_skip_frames = 0;

    if (g_pl.adec) {
        opus_decoder_ctl(g_pl.adec, OPUS_RESET_STATE);
    }

    if (!g_pl.demux.audio.valid) {
        g_pl.a_idx = 0;
        return;
    }

    size_t target_idx = g_pl.demux.find_audio_sample(target_us);

    if (g_pl.adec && target_us > 0) {
        /* Opus 80 ms seek pre-roll to warm up MDCT overlap without audible glitches */
        uint64_t pre_us = (target_us > 80000ull) ? (target_us - 80000ull) : 0ull;
        size_t pre_idx = g_pl.demux.find_audio_sample(pre_us);

        if (g_pl.a_pcm.size() < 5760u * 2u) {
            g_pl.a_pcm.resize(5760u * 2u);
        }

        for (size_t i = pre_idx; i < target_idx; i++) {
            if (g_pl.demux.read_sample_raw(g_pl.demux.audio.samples[i], g_pl.a_pkt)) {
                opus_decode(g_pl.adec, g_pl.a_pkt.data(), (opus_int32)g_pl.a_pkt.size(),
                            g_pl.a_pcm.data(), 5760, 0);
            }
        }
    } else if (target_idx == 0) {
        g_pl.a_skip_frames = g_pl.demux.audio.preskip;
    }

    g_pl.a_idx = target_idx;
}

static void pump_audio(uint64_t target_us)
{
    if (!g_pl.playing || !g_pl.adec || !g_pl.demux.audio.valid) {
        return;
    }

    uint32_t dec_rate = g_pl.demux.audio.sample_rate;
    uint32_t dec_ch = g_pl.demux.audio.channels;
    uint32_t want_ch = (dec_ch == 1 || dec_ch == 2) ? dec_ch : 2u;

    /* If playback stalled (e.g., modal dialog), drop stale audio and jump to target_us. */
    if (g_pl.a_idx < g_pl.demux.audio.samples.size() &&
        g_pl.demux.audio.samples[g_pl.a_idx].pts_us + 150000ull < target_us) {
        resync_audio_to(target_us);
    }

    uint64_t horizon_us = target_us + 180000ull;
    int submitted = 0;

    if (g_pl.a_pcm.size() < 5760u * 2u) {
        g_pl.a_pcm.resize(5760u * 2u);
    }

    auto submit_pcm = [&](const int16_t *pcm, size_t nframes) {
        if (!g_pl.aout.hwo || g_pl.aout.rate != dec_rate || g_pl.aout.channels != want_ch) {
            if (!g_pl.aout.open(dec_rate, want_ch)) {
                return false;
            }
        }

        size_t off = 0;
        while (off < nframes && g_pl.aout.can_submit()) {
            size_t chunk = nframes - off;
            if (chunk > AUDIO_BUF_FRAMES) {
                chunk = AUDIO_BUF_FRAMES;
            }

            if (!g_pl.aout.submit(pcm + off * dec_ch, chunk, dec_ch, g_pl.vol_pct, g_pl.muted)) {
                break;
            }

            submitted++;
            off += chunk;
        }

        if (off < nframes) {
            size_t rem_samples = (nframes - off) * dec_ch;
            g_pl.a_rem.assign(pcm + off * dec_ch, pcm + off * dec_ch + rem_samples);
            g_pl.a_rem_pos = 0;
            return false;
        }

        return true;
    };

    /* Drain any leftover samples from a previous long Opus packet first */
    if (g_pl.a_rem_pos < g_pl.a_rem.size()) {
        size_t rem_frames = (g_pl.a_rem.size() - g_pl.a_rem_pos) / dec_ch;
        std::vector<int16_t> tmp(g_pl.a_rem.begin() + g_pl.a_rem_pos, g_pl.a_rem.end());
        g_pl.a_rem.clear();
        g_pl.a_rem_pos = 0;

        if (!submit_pcm(tmp.data(), rem_frames)) {
            return;
        }
    }

    while (submitted < 8 && g_pl.a_idx < g_pl.demux.audio.samples.size() &&
           g_pl.demux.audio.samples[g_pl.a_idx].pts_us <= horizon_us &&
           (!g_pl.aout.hwo || g_pl.aout.can_submit())) {
        if (!g_pl.demux.read_sample_raw(g_pl.demux.audio.samples[g_pl.a_idx], g_pl.a_pkt)) {
            g_pl.a_idx++;
            continue;
        }

        g_pl.a_idx++;

        int nframes = opus_decode(g_pl.adec, g_pl.a_pkt.data(), (opus_int32)g_pl.a_pkt.size(),
                                  g_pl.a_pcm.data(), 5760, 0);
        if (nframes <= 0) {
            continue;
        }

        size_t skip = 0;

        if (g_pl.a_skip_frames > 0) {
            skip = ((size_t)nframes < g_pl.a_skip_frames) ? (size_t)nframes
                                                          : (size_t)g_pl.a_skip_frames;
            g_pl.a_skip_frames -= (uint32_t)skip;
        }

        size_t avail = (size_t)nframes - skip;
        if (avail == 0) {
            continue;
        }

        if (!submit_pcm(g_pl.a_pcm.data() + skip * dec_ch, avail)) {
            break;
        }
    }
}

static void seek_to(uint64_t target_us, bool keyframe_only = false)
{
    if (!g_pl.loaded || g_pl.demux.video.samples.empty()) {
        return;
    }

    uint64_t dur = g_pl.demux.duration_us();
    if (target_us > dur) {
        target_us = dur;
    }

    size_t kf = g_pl.demux.find_video_keyframe(target_us);
    size_t cur = kf;

    if (!keyframe_only) {
        while (cur + 1 < g_pl.demux.video.samples.size() &&
               g_pl.demux.video.samples[cur].pts_us < target_us) {
            decode_one_video(cur, false);
            cur++;
        }
    }

    decode_one_video(cur, true);
    g_pl.v_idx = cur + 1;
    g_pl.cur_pts_us = keyframe_only ? target_us
                                    : ((cur < g_pl.demux.video.samples.size())
                                           ? g_pl.demux.video.samples[cur].pts_us
                                           : target_us);
    resync_audio_to(g_pl.cur_pts_us);
    g_pl.play_base_wall_us = now_us();
    g_pl.play_base_pts_us = g_pl.cur_pts_us;
}

static void scan_folder(const char *file_path)
{
    std::string target_path(file_path ? file_path : "");
    g_pl.folder_files.clear();
    g_pl.folder_idx = -1;

    if (target_path.empty()) {
        return;
    }

    size_t sl = target_path.find_last_of("\\/");
    std::string dir = (sl != std::string::npos) ? target_path.substr(0, sl) : ".";
    std::string pat = dir + "\\*.webm";
    WIN32_FIND_DATAA fd;

    HANDLE hf = FindFirstFileA(pat.c_str(), &fd);
    if (hf == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            g_pl.folder_files.push_back(dir + "\\" + fd.cFileName);
        }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
    std::sort(g_pl.folder_files.begin(), g_pl.folder_files.end());
    for (size_t i = 0; i < g_pl.folder_files.size(); i++) {
        if (_stricmp(g_pl.folder_files[i].c_str(), target_path.c_str()) == 0) {
            g_pl.folder_idx = (int)i;
            break;
        }
    }
}

static bool open_video(const char *path, bool autoplay)
{
    std::string target_path(path ? path : "");
    close_video();
    g_pl.err_msg[0] = 0;
    snprintf(g_pl.path, sizeof g_pl.path, "%s", target_path.c_str());

    if (!g_pl.demux.open(target_path.c_str())) {
        snprintf(g_pl.err_msg, sizeof g_pl.err_msg, "Cannot open WebM: %s", target_path.c_str());
        return false;
    }

    SYSTEM_INFO si;
    GetSystemInfo(&si);

    unsigned int threads = (si.dwNumberOfProcessors >= 4) ? 4u : si.dwNumberOfProcessors;
    if (threads < 1u) {
        threads = 1u;
    }

    vpx_codec_dec_cfg_t dcfg = {threads, 0, 0};
    if (vpx_codec_dec_init(&g_pl.vdec, vpx_codec_vp9_dx(), &dcfg, 0) != VPX_CODEC_OK) {
        snprintf(g_pl.err_msg, sizeof g_pl.err_msg, "VP9 decoder init failed");
        close_video();
        return false;
    }

    g_pl.vdec_init = true;

    if (g_pl.demux.audio.valid) {
        int oerr = 0;

        g_pl.adec = opus_decoder_create((opus_int32)g_pl.demux.audio.sample_rate,
                                        (int)g_pl.demux.audio.channels, &oerr);
        if (g_pl.adec && oerr == OPUS_OK) {
            g_pl.aout.open(g_pl.demux.audio.sample_rate, g_pl.demux.audio.channels);
        } else if (g_pl.adec) {
            opus_decoder_destroy(g_pl.adec);
            g_pl.adec = NULL;
        }
    }

    g_pl.loaded = true;
    scan_folder(target_path.c_str());
    seek_to(0);
    g_pl.playing = autoplay;
    g_pl.play_base_wall_us = now_us();
    g_pl.play_base_pts_us = 0;
    return true;
}

static bool find_newest_video(char *out, size_t cap)
{
    WIN32_FIND_DATAA fd;

    HANDLE hf = FindFirstFileA("C:\\Videos\\*.webm", &fd);
    if (hf == INVALID_HANDLE_VALUE) {
        return false;
    }

    std::string best;
    FILETIME best_ft = {};
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }

        if (best.empty() || CompareFileTime(&fd.ftLastWriteTime, &best_ft) > 0) {
            best = std::string("C:\\Videos\\") + fd.cFileName;
            best_ft = fd.ftLastWriteTime;
        }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);

    if (best.empty()) {
        return false;
    }

    snprintf(out, cap, "%s", best.c_str());
    return true;
}

/* ----------------------------------------------------- Headless --info Verification */

static int run_info_mode(const char *path)
{
    if (!open_video(path, false)) {
        fprintf(stderr, "player: FAIL %s\n", g_pl.err_msg);
        return 1;
    }

    size_t v_dec = 0, a_dec = 0;
    uint32_t cksum = 0;
    for (size_t i = 0; i < g_pl.demux.video.samples.size(); i++) {
        if (decode_one_video(i, i == 0, true)) {
            v_dec++;

            if (i == 0 && g_pl.have_frame && g_pl.disp_px && g_pl.disp_w > 0 && g_pl.disp_h > 0) {
                size_t total_px = (size_t)g_pl.disp_w * (size_t)g_pl.disp_h;
                for (size_t k = 0; k < total_px; k += 17) {
                    cksum = cksum * 33u + g_pl.disp_px[k];
                }
            }
        }
    }

    if (g_pl.adec && g_pl.demux.audio.valid) {
        g_pl.a_pcm.resize(5760u * 2u);
        for (size_t i = 0; i < g_pl.demux.audio.samples.size(); i++) {
            if (!g_pl.demux.read_sample_raw(g_pl.demux.audio.samples[i], g_pl.a_pkt)) {
                continue;
            }

            if (opus_decode(g_pl.adec, g_pl.a_pkt.data(), (opus_int32)g_pl.a_pkt.size(),
                            g_pl.a_pcm.data(), 5760, 0) > 0) {
                a_dec++;
            }
        }
    }

    printf("player: OK %ux%u dur=%.2fs video=%zu/%zu audio=%zu/%zu cksum=0x%08X\n",
           g_pl.demux.video.width, g_pl.demux.video.height,
           (double)g_pl.demux.duration_us() / 1000000.0, v_dec, g_pl.demux.video.samples.size(),
           a_dec, g_pl.demux.audio.samples.size(), cksum);
    close_video();
    free_disp_dib();
    free_bar_dib();
    return (v_dec > 0) ? 0 : 1;
}

/* ----------------------------------------------------- Catppuccin Mocha Player UI */

enum { PB_PLAY = 0, PB_BACK, PB_FWD, PB_OPEN, PB_MUTE, PB_FS, PB_COUNT };

static HWND g_hwnd;
static HFONT g_fnt, g_fnt_bold, g_fnt_sm;
static RECT g_pb[PB_COUNT];
static RECT g_scrub_rc;
static int g_hover = -1;
static bool g_scrubbing = false;
static bool g_fullscreen = false;
static RECT g_saved_rect = {};
static DWORD g_saved_style = 0;

static void update_title()
{
    char title[320];

    if (g_pl.loaded && g_pl.path[0]) {
        const char *base = strrchr(g_pl.path, '\\');
        base = base ? base + 1 : g_pl.path;
        snprintf(title, sizeof title, "Media Player - %s (%ux%u)", base, g_pl.demux.video.width,
                 g_pl.demux.video.height);
    } else {
        snprintf(title, sizeof title, "Media Player");
    }

    SetWindowTextA(g_hwnd, title);
}

static void layout_ui()
{
    int y0 = g_h - BAR_H;
    g_scrub_rc = {16, y0 + 6, g_w - 16, y0 + 18};
    int by = y0 + 23, bh = 27;
    g_pb[PB_PLAY] = {16, by, 90, by + bh};
    g_pb[PB_BACK] = {98, by, 142, by + bh};
    g_pb[PB_FWD] = {148, by, 192, by + bh};
    g_pb[PB_OPEN] = {202, by, 264, by + bh};

    g_pb[PB_FS] = {g_w - 64, by, g_w - 16, by + bh};
    g_pb[PB_MUTE] = {g_w - 154, by, g_w - 72, by + bh};
}

static void fill_rr(HDC dc, RECT r, int rad, COLORREF fill, COLORREF bd)
{
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pn = CreatePen(PS_SOLID, 1, bd);
    HGDIOBJ ob = SelectObject(dc, br);
    HGDIOBJ op = SelectObject(dc, pn);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, rad, rad);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(pn);
    DeleteObject(br);
}

static void fmt_time(uint64_t us, char *buf, size_t cap)
{
    uint64_t s = us / 1000000ull;
    snprintf(buf, cap, "%02llu:%02llu", (unsigned long long)(s / 60), (unsigned long long)(s % 60));
}

static void paint_player(HDC hdc, const RECT *paint_rc)
{
    int vw = g_w;

    int vh = g_h - BAR_H;
    if (vh < 1) {
        vh = 1;
    }

    /* 1. Video viewport */
    if (!paint_rc || paint_rc->top < vh) {
        RECT vrc = {0, 0, vw, vh};
        HBRUSH crust = CreateSolidBrush(C_CRUST);

        if (g_pl.have_frame && g_pl.disp_dc && g_pl.src_w > 0 && g_pl.src_h > 0) {
            int dx = 0, dy = 0, dw = 0, dh = 0;
            compute_video_fit(g_pl.src_w, g_pl.src_h, dx, dy, dw, dh);

            if (dy > 0) {
                RECT t = {0, 0, vw, dy};
                FillRect(hdc, &t, crust);
                RECT b = {0, dy + dh, vw, vh};
                FillRect(hdc, &b, crust);
            }

            if (dx > 0) {
                RECT l = {0, dy, dx, dy + dh};
                FillRect(hdc, &l, crust);
                RECT r = {dx + dw, dy, vw, dy + dh};
                FillRect(hdc, &r, crust);
            }

            if (dw == g_pl.disp_w && dh == g_pl.disp_h) {
                BitBlt(hdc, dx, dy, dw, dh, g_pl.disp_dc, 0, 0, SRCCOPY);
            } else {
                StretchBlt(hdc, dx, dy, dw, dh, g_pl.disp_dc, 0, 0, g_pl.disp_w, g_pl.disp_h,
                           SRCCOPY);
            }
        } else {
            FillRect(hdc, &vrc, crust);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, C_SUBTEXT);
            SelectObject(hdc, g_fnt);
            const char *msg =
                g_pl.err_msg[0]
                    ? g_pl.err_msg
                    : "No video open. Press O to open a WebM, or Alt+F9 to record the screen.";
            DrawTextA(hdc, msg, -1, &vrc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        DeleteObject(crust);
    }

    /* 2. Cached double-buffered control bar */
    if (paint_rc && paint_rc->bottom <= vh) {
        return;
    }

    if (!ensure_bar_dib(hdc, g_w)) {
        return;
    }

    HDC bdc = g_pl.bar_dc;

    RECT brc = {0, 0, g_w, BAR_H};
    HBRUSH bg = CreateSolidBrush(C_MANTLE);
    FillRect(bdc, &brc, bg);
    DeleteObject(bg);
    HBRUSH rim = CreateSolidBrush(C_SURFACE0);
    RECT rtop = {0, 0, g_w, 1};
    FillRect(bdc, &rtop, rim);
    DeleteObject(rim);

    /* Scrub track */
    RECT tr = {16, 9, g_w - 16, 15};
    fill_rr(bdc, tr, 6, C_SURFACE0, C_SURFACE1);

    uint64_t dur = g_pl.loaded ? g_pl.demux.duration_us() : 0;
    if (dur > 0) {
        double frac = (double)g_pl.cur_pts_us / (double)dur;
        if (frac < 0.0) {
            frac = 0.0;
        }

        if (frac > 1.0) {
            frac = 1.0;
        }

        int fw = (int)((double)(tr.right - tr.left) * frac);
        if (fw > 2) {
            RECT fr = {tr.left, tr.top, tr.left + fw, tr.bottom};
            fill_rr(bdc, fr, 6, C_BLUE, C_BLUE);
        }

        int kx = tr.left + fw;
        RECT kr = {kx - 5, 6, kx + 5, 18};
        fill_rr(bdc, kr, 10, C_TEXT, C_BLUE);
    }

    auto draw_pb = [&](int id, const char *txt, COLORREF accent, bool bold) {
        RECT r = g_pb[id];
        OffsetRect(&r, 0, -(g_h - BAR_H));
        bool hov = (g_hover == id);
        fill_rr(bdc, r, 8, hov ? C_SURFACE1 : C_SURFACE0, hov ? accent : C_SURFACE1);
        SetBkMode(bdc, TRANSPARENT);
        SetTextColor(bdc, hov ? accent : C_TEXT);
        SelectObject(bdc, bold ? g_fnt_bold : g_fnt_sm);
        DrawTextA(bdc, txt, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    };

    draw_pb(PB_PLAY, g_pl.playing ? "Pause" : "Play", C_GREEN, true);
    draw_pb(PB_BACK, "-5s", C_BLUE, false);
    draw_pb(PB_FWD, "+5s", C_BLUE, false);
    draw_pb(PB_OPEN, "Open", C_LAVENDER, false);

    char vtxt[24];

    if (g_pl.muted) {
        snprintf(vtxt, sizeof vtxt, "Muted");
    } else {
        snprintf(vtxt, sizeof vtxt, "Vol %d%%", g_pl.vol_pct);
    }

    draw_pb(PB_MUTE, vtxt, g_pl.muted ? C_RED : C_TEAL, false);
    draw_pb(PB_FS, g_fullscreen ? "Exit" : "Full", C_BLUE, false);

    /* Time display */
    char t1[16], t2[16], tstr[48];
    fmt_time(g_pl.cur_pts_us, t1, sizeof t1);
    fmt_time(dur, t2, sizeof t2);
    snprintf(tstr, sizeof tstr, "%s / %s", t1, t2);
    SetBkMode(bdc, TRANSPARENT);
    SetTextColor(bdc, C_SUBTEXT);
    SelectObject(bdc, g_fnt_sm);
    RECT tm = {276, 23, g_w - 166, 50};
    DrawTextA(bdc, tstr, -1, &tm, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    BitBlt(hdc, 0, g_h - BAR_H, g_w, BAR_H, bdc, 0, 0, SRCCOPY);
    g_pl.bar_last_sec = g_pl.cur_pts_us / 1000000ull;
}

static void toggle_fullscreen()
{
    if (!g_fullscreen) {
        g_saved_style = (DWORD)GetWindowLongPtrA(g_hwnd, GWL_STYLE);
        GetWindowRect(g_hwnd, &g_saved_rect);
        RECT wa = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0);
        SetWindowLongPtrA(g_hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(g_hwnd, HWND_TOP, wa.left, wa.top, wa.right - wa.left, wa.bottom - wa.top,
                     SWP_FRAMECHANGED);
        g_fullscreen = true;
    } else {
        SetWindowLongPtrA(g_hwnd, GWL_STYLE, g_saved_style);
        SetWindowPos(g_hwnd, HWND_NOTOPMOST, g_saved_rect.left, g_saved_rect.top,
                     g_saved_rect.right - g_saved_rect.left, g_saved_rect.bottom - g_saved_rect.top,
                     SWP_FRAMECHANGED);
        g_fullscreen = false;
    }
}

static void toggle_play()
{
    if (!g_pl.loaded) {
        return;
    }

    if (g_pl.playing) {
        g_pl.playing = false;
        g_pl.aout.flush();
    } else {
        if (g_pl.v_idx >= g_pl.demux.video.samples.size()) {
            seek_to(0);
        } else {
            resync_audio_to(g_pl.cur_pts_us);
        }

        g_pl.playing = true;
        g_pl.play_base_wall_us = now_us();
        g_pl.play_base_pts_us = g_pl.cur_pts_us;
    }
}

static void open_file_dialog()
{
    char file[MAX_PATH] = {};
    OPENFILENAMEA ofn = {};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = "WebM Videos (*.webm)\0*.webm\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = sizeof file;
    ofn.lpstrInitialDir = "C:\\Videos";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;

    if (GetOpenFileNameA(&ofn)) {
        open_video(file, true);
        update_title();
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

static bool g_scrub_was_playing = false;
static size_t g_scrub_last_kf = (size_t)-1;
static uint64_t g_scrub_last_preview_us = 0;

static uint64_t x_to_pts(int x)
{
    if (!g_pl.loaded || g_scrub_rc.right <= g_scrub_rc.left) {
        return 0;
    }

    double frac = (double)(x - g_scrub_rc.left) / (double)(g_scrub_rc.right - g_scrub_rc.left);
    if (frac < 0.0) {
        frac = 0.0;
    }

    if (frac > 1.0) {
        frac = 1.0;
    }

    return (uint64_t)((double)g_pl.demux.duration_us() * frac);
}

static void scrub_preview_at_x(int x, bool force_preview)
{
    if (!g_pl.loaded) {
        return;
    }

    uint64_t pts = x_to_pts(x);
    g_pl.cur_pts_us = pts;
    size_t kf = g_pl.demux.find_video_keyframe(pts);
    uint64_t now = now_us();

    /* While dragging, only decode 1 keyframe when crossing a new keyframe (throttled to ~20 Hz)
       so the scrubber knob tracks the cursor smoothly without decoding full GOPs on every pixel. */
    if (force_preview || (kf != g_scrub_last_kf && (now - g_scrub_last_preview_us) >= 50000ull)) {
        g_scrub_last_kf = kf;
        g_scrub_last_preview_us = now;
        seek_to(pts, true);
    }

    InvalidateRect(g_hwnd, NULL, FALSE);
}

static uint64_t step_playback()
{
    if (!g_pl.loaded || !g_pl.playing || g_scrubbing) {
        return 10000ull;
    }

    uint64_t target_us = g_pl.play_base_pts_us + (now_us() - g_pl.play_base_wall_us);
    pump_audio(target_us);

    const auto &vs = g_pl.demux.video.samples;

    /* If video fell >250 ms behind audio and a newer keyframe is already due,
       jump directly to that keyframe so A/V sync never drifts into slow-mo. */
    if (g_pl.v_idx < vs.size() && vs[g_pl.v_idx].pts_us + 250000ull < target_us) {
        size_t kf = g_pl.demux.find_video_keyframe(target_us);
        if (kf > g_pl.v_idx && kf < vs.size()) {
            g_pl.v_idx = kf;
        }
    }

    bool drew = false;
    int decoded_this_tick = 0;
    while (decoded_this_tick < 6 && g_pl.v_idx < vs.size() && vs[g_pl.v_idx].pts_us <= target_us) {
        bool last_due = (decoded_this_tick == 5 || g_pl.v_idx + 1 >= vs.size() ||
                         vs[g_pl.v_idx + 1].pts_us > target_us);
        decode_one_video(g_pl.v_idx, last_due);
        g_pl.cur_pts_us = vs[g_pl.v_idx].pts_us;
        g_pl.v_idx++;
        decoded_this_tick++;

        if (last_due) {
            drew = true;
            break;
        }
    }
    bool ended = false;

    if (g_pl.v_idx >= vs.size() && target_us >= g_pl.demux.duration_us()) {
        g_pl.playing = false;
        g_pl.cur_pts_us = g_pl.demux.duration_us();
        drew = true;
        ended = true;
    }

    if (drew) {
        uint64_t cur_sec = g_pl.cur_pts_us / 1000000ull;
        if (ended || cur_sec != g_pl.bar_last_sec) {
            InvalidateRect(g_hwnd, NULL, FALSE);
        } else {
            int vh = g_h - BAR_H;
            if (vh < 1) {
                vh = 1;
            }

            RECT vrc = {0, 0, g_w, vh};
            InvalidateRect(g_hwnd, &vrc, FALSE);
        }

        UpdateWindow(g_hwnd);
    }

    if (!g_pl.playing || g_pl.v_idx >= vs.size()) {
        return 10000ull;
    }

    uint64_t cur_target = g_pl.play_base_pts_us + (now_us() - g_pl.play_base_wall_us);
    if (vs[g_pl.v_idx].pts_us <= cur_target) {
        return 0;
    }

    return vs[g_pl.v_idx].pts_us - cur_target;
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        g_w = LOWORD(lp);
        g_h = HIWORD(lp);
        layout_ui();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        int mx = (short)LOWORD(lp), my = (short)HIWORD(lp);

        if (g_scrubbing) {
            scrub_preview_at_x(mx, false);
            return 0;
        }

        POINT pt = {mx, my};
        int h = -1;
        for (int i = 0; i < PB_COUNT; i++) {
            if (PtInRect(&g_pb[i], pt)) {
                h = i;
            }
        }

        if (h != g_hover) {
            g_hover = h;
            InvalidateRect(hwnd, NULL, FALSE);
        }

        return 0;
    }
    case WM_LBUTTONUP:
        if (g_scrubbing) {
            int mx = (short)LOWORD(lp);
            g_scrubbing = false;
            ReleaseCapture();
            uint64_t pts = x_to_pts(mx);
            seek_to(pts, false);
            g_pl.playing = g_scrub_was_playing && (g_pl.v_idx < g_pl.demux.video.samples.size());
            g_pl.play_base_wall_us = now_us();
            g_pl.play_base_pts_us = g_pl.cur_pts_us;
            InvalidateRect(hwnd, NULL, FALSE);
        }

        return 0;
    case WM_LBUTTONDBLCLK: {
        int my = (short)HIWORD(lp);
        if (my < g_h - BAR_H) {
            toggle_fullscreen();
        }

        return 0;
    }
    case WM_LBUTTONDOWN: {
        int mx = (short)LOWORD(lp), my = (short)HIWORD(lp);

        POINT pt = {mx, my};
        if (PtInRect(&g_scrub_rc, pt)) {
            g_scrubbing = true;
            g_scrub_was_playing = g_pl.playing;
            g_pl.playing = false;
            g_pl.aout.flush();
            g_scrub_last_kf = (size_t)-1;
            SetCapture(hwnd);
            scrub_preview_at_x(mx, true);
            return 0;
        }

        int h = -1;
        for (int i = 0; i < PB_COUNT; i++) {
            if (PtInRect(&g_pb[i], pt)) {
                h = i;
            }
        }

        if (h == PB_PLAY) {
            toggle_play();
        } else if (h == PB_BACK && g_pl.loaded) {
            seek_to(g_pl.cur_pts_us > 5000000ull ? g_pl.cur_pts_us - 5000000ull : 0);
        } else if (h == PB_FWD && g_pl.loaded) {
            seek_to(g_pl.cur_pts_us + 5000000ull);
        } else if (h == PB_OPEN) {
            open_file_dialog();
        } else if (h == PB_MUTE) {
            g_pl.muted = !g_pl.muted;
        } else if (h == PB_FS) {
            toggle_fullscreen();
        } else if (my < g_h - BAR_H) {
            toggle_play();
        }

        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int delta = (short)HIWORD(wp);
        g_pl.vol_pct += (delta > 0) ? 10 : -10;

        if (g_pl.vol_pct < 0) {
            g_pl.vol_pct = 0;
        }

        if (g_pl.vol_pct > 100) {
            g_pl.vol_pct = 100;
        }

        if (delta > 0) {
            g_pl.muted = false;
        }

        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_SPACE) {
            toggle_play();
        } else if (wp == VK_LEFT && g_pl.loaded) {
            seek_to(g_pl.cur_pts_us > 5000000ull ? g_pl.cur_pts_us - 5000000ull : 0);
        } else if (wp == VK_RIGHT && g_pl.loaded) {
            seek_to(g_pl.cur_pts_us + 5000000ull);
        } else if (wp == VK_UP) {
            g_pl.vol_pct = (g_pl.vol_pct + 10 > 100) ? 100 : g_pl.vol_pct + 10;
            g_pl.muted = false;
        } else if (wp == VK_DOWN) {
            g_pl.vol_pct = (g_pl.vol_pct - 10 < 0) ? 0 : g_pl.vol_pct - 10;
        } else if (wp == 'M') {
            g_pl.muted = !g_pl.muted;
        } else if (wp == 'F') {
            toggle_fullscreen();
        } else if (wp == 'O') {
            open_file_dialog();
        } else if (wp == VK_PRIOR && g_pl.folder_idx > 0) {
            open_video(g_pl.folder_files[g_pl.folder_idx - 1].c_str(), true);
            update_title();
        } else if (wp == VK_NEXT && g_pl.folder_idx >= 0 &&
                   (size_t)(g_pl.folder_idx + 1) < g_pl.folder_files.size()) {
            open_video(g_pl.folder_files[g_pl.folder_idx + 1].c_str(), true);
            update_title();
        } else if (wp == VK_ESCAPE) {
            if (g_fullscreen) {
                toggle_fullscreen();
            } else {
                PostMessageA(hwnd, WM_CLOSE, 0, 0);
            }
        }

        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        paint_player(dc, &ps.rcPaint);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CLOSE:
        close_video();
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void strip_quotes(const char *in, char *out, size_t cap)
{
    while (*in == ' ' || *in == '\t') {
        in++;
    }

    if (*in == '"') {
        in++;
        size_t i = 0;
        while (*in && *in != '"' && i + 1 < cap) {
            out[i++] = *in++;
        }
        out[i] = 0;
    } else {
        size_t i = 0;
        while (*in && i + 1 < cap) {
            out[i++] = *in++;
        }
        while (i > 0 && (out[i - 1] == ' ' || out[i - 1] == '\t')) {
            i--;
        }
        out[i] = 0;
    }
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE, LPSTR cmdline, int)
{
    char arg[MAX_PATH] = {};

    if (cmdline && cmdline[0]) {
        const char *p = cmdline;
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (_strnicmp(p, "--info", 6) == 0 && (p[6] == ' ' || p[6] == '\t')) {
            strip_quotes(p + 6, arg, sizeof arg);
            return run_info_mode(arg);
        }

        strip_quotes(p, arg, sizeof arg);
    }

    g_fnt = CreateFontA(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");
    g_fnt_bold =
        CreateFontA(-14, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");
    g_fnt_sm =
        CreateFontA(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");

    WNDCLASSA wc = {};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hi;
    wc.lpszClassName = "PetraMediaPlayerWnd";
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    RegisterClassA(&wc);

    RECT wr = {0, 0, g_w, g_h};
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
    g_hwnd = CreateWindowExA(0, wc.lpszClassName, "Media Player", WS_OVERLAPPEDWINDOW,
                             CW_USEDEFAULT, CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top,
                             NULL, NULL, hi, NULL);
    layout_ui();

    if (arg[0]) {
        open_video(arg, true);
    } else {
        char newest[MAX_PATH];

        if (find_newest_video(newest, sizeof newest)) {
            open_video(newest, true);
        }
    }

    update_title();
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    MSG msg;
    for (;;) {
        if (g_pl.loaded && g_pl.playing) {
            while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    goto done;
                }

                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }

            if (g_pl.loaded && g_pl.playing) {
                uint64_t wait_us = step_playback();
                if (wait_us >= 2000ull) {
                    DWORD ms = (DWORD)(wait_us / 1000ull);
                    if (ms > 8u) {
                        ms = 8u;
                    }

                    Sleep(ms);
                } else if (wait_us > 0) {
                    Sleep(0);
                }
            }
        } else {
            if (GetMessageA(&msg, NULL, 0, 0) <= 0) {
                goto done;
            }

            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    }

done:
    close_video();
    free_disp_dib();
    free_bar_dib();

    if (g_fnt) {
        DeleteObject(g_fnt);
    }

    if (g_fnt_bold) {
        DeleteObject(g_fnt_bold);
    }

    if (g_fnt_sm) {
        DeleteObject(g_fnt_sm);
    }

    return 0;
}
