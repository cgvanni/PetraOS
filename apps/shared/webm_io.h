/* webm_io.h -- Independently written WebM (.webm / Matroska EBML) muxer & demuxer
 * for royalty-free VP9 (V_VP9) + Opus (A_OPUS).
 *
 * Zero external dependencies; 64-bit offsets (> 4 GB safe); 1 MB buffered writes;
 * crash-safe streaming clusters (playable even if interrupted before finalize).
 */
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <vector>

namespace webm
{

/* ----------------------------------------------------- EBML Helpers */

static inline void w16_be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static inline void w32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
static inline void w64_be(uint8_t *p, uint64_t v)
{
    w32_be(p, (uint32_t)(v >> 32));
    w32_be(p + 4, (uint32_t)v);
}
static inline void w16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static inline void w32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
static inline uint16_t r16_be(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static inline uint16_t r16_le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

struct EbmlBuf {
    std::vector<uint8_t> d;

    void id(uint32_t eid)
    {
        if (eid > 0xFFFFFFu) {
            d.push_back((uint8_t)(eid >> 24));
            d.push_back((uint8_t)(eid >> 16));
            d.push_back((uint8_t)(eid >> 8));
            d.push_back((uint8_t)eid);
        } else if (eid > 0xFFFFu) {
            d.push_back((uint8_t)(eid >> 16));
            d.push_back((uint8_t)(eid >> 8));
            d.push_back((uint8_t)eid);
        } else if (eid > 0xFFu) {
            d.push_back((uint8_t)(eid >> 8));
            d.push_back((uint8_t)eid);
        } else {
            d.push_back((uint8_t)eid);
        }
    }

    void vint(uint64_t val)
    {
        if (val < 0x7Fu) {
            d.push_back((uint8_t)(0x80u | val));
        } else if (val < 0x3FFFu) {
            d.push_back((uint8_t)(0x40u | (val >> 8)));
            d.push_back((uint8_t)(val & 0xFFu));
        } else if (val < 0x1FFFFFu) {
            d.push_back((uint8_t)(0x20u | (val >> 16)));
            d.push_back((uint8_t)((val >> 8) & 0xFFu));
            d.push_back((uint8_t)(val & 0xFFu));
        } else if (val < 0x0FFFFFFFu) {
            d.push_back((uint8_t)(0x10u | (val >> 24)));
            d.push_back((uint8_t)((val >> 16) & 0xFFu));
            d.push_back((uint8_t)((val >> 8) & 0xFFu));
            d.push_back((uint8_t)(val & 0xFFu));
        } else {
            vint8(val);
        }
    }

    void vint8(uint64_t val)
    {
        uint8_t b[8];
        b[0] = 0x01u;
        for (int i = 1; i < 8; i++) {
            b[i] = (uint8_t)((val >> ((7 - i) * 8)) & 0xFFu);
        }
        d.insert(d.end(), b, b + 8);
    }

    void bytes(const void *p, size_t n)
    {
        const uint8_t *b = (const uint8_t *)p;
        d.insert(d.end(), b, b + n);
    }

    void elem_uint(uint32_t eid, uint64_t v)
    {
        id(eid);
        uint8_t b[8];
        int n = 0;
        do {
            b[7 - n] = (uint8_t)(v & 0xFFu);
            v >>= 8;
            n++;
        } while (v && n < 8);
        vint((uint64_t)n);
        bytes(b + 8 - n, (size_t)n);
    }

    void elem_double(uint32_t eid, double v)
    {
        id(eid);
        vint(8);
        uint64_t bits = 0;
        memcpy(&bits, &v, 8);
        uint8_t b[8];
        w64_be(b, bits);
        bytes(b, 8);
    }

    void elem_str(uint32_t eid, const char *s)
    {
        size_t n = strlen(s);
        id(eid);
        vint((uint64_t)n);
        bytes(s, n);
    }

    void elem_bin(uint32_t eid, const void *p, size_t n)
    {
        id(eid);
        vint((uint64_t)n);
        bytes(p, n);
    }

    void elem_master(uint32_t eid, const EbmlBuf &child)
    {
        id(eid);
        vint((uint64_t)child.d.size());
        bytes(child.d.data(), child.d.size());
    }
};

/* ===================================================== WebM Muxer */

class Muxer
{
  public:
    HANDLE fh_ = INVALID_HANDLE_VALUE;
    uint64_t file_pos_ = 0;
    uint64_t flushed_pos_ = 0;
    uint64_t seg_data_pos_ = 0;
    uint64_t seg_size_pos_ = 0;
    uint64_t dur_val_pos_ = 0;
    uint64_t cues_seek_pos_ = 0;
    uint64_t cluster_size_pos_ = 0;
    uint64_t cluster_data_pos_ = 0;
    uint64_t cluster_ts_ms_ = 0;
    bool cluster_open_ = false;
    uint64_t max_ts_ms_ = 0;

    uint32_t width_ = 0, height_ = 0;
    uint32_t audio_rate_ = 48000, audio_ch_ = 2;
    uint16_t opus_preskip_ = 312;
    bool has_audio_ = false;
    bool io_err_ = false;
    bool salvaged_ = false;
    DWORD last_err_ = 0;

    struct CueRec {
        uint64_t ts_ms;
        uint64_t cluster_rel_pos;
    };
    std::vector<CueRec> cues_;
    std::vector<uint8_t> wbuf_;

    static constexpr size_t WBUF_CAP = 1048576u;

    ~Muxer() { close_raw(); }

    bool open(const char *path, uint32_t w, uint32_t h, uint32_t audio_rate, uint32_t audio_ch,
              uint16_t opus_preskip, bool enable_audio, bool fail_if_exists = false)
    {
        close_raw();
        width_ = w;
        height_ = h;
        audio_rate_ = audio_rate ? audio_rate : 48000u;
        audio_ch_ = audio_ch ? audio_ch : 2u;
        opus_preskip_ = opus_preskip;
        has_audio_ = enable_audio;
        file_pos_ = 0;
        flushed_pos_ = 0;
        seg_data_pos_ = 0;
        seg_size_pos_ = 0;
        dur_val_pos_ = 0;
        cues_seek_pos_ = 0;
        cluster_size_pos_ = 0;
        cluster_data_pos_ = 0;
        cluster_ts_ms_ = 0;
        cluster_open_ = false;
        max_ts_ms_ = 0;
        io_err_ = false;
        salvaged_ = false;
        last_err_ = 0;
        cues_.clear();
        wbuf_.clear();
        wbuf_.reserve(WBUF_CAP);

        DWORD disp = fail_if_exists ? CREATE_NEW : CREATE_ALWAYS;

        fh_ = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, disp, FILE_ATTRIBUTE_NORMAL,
                          NULL);
        if (fh_ == INVALID_HANDLE_VALUE) {
            last_err_ = GetLastError();
            return false;
        }

        /* 1. EBML Header (WebM v4) */
        EbmlBuf hdr_body;
        hdr_body.elem_uint(0x4286u, 1);
        hdr_body.elem_uint(0x42F7u, 1);
        hdr_body.elem_uint(0x42F2u, 4);
        hdr_body.elem_uint(0x42F3u, 8);
        hdr_body.elem_str(0x4282u, "webm");
        hdr_body.elem_uint(0x4287u, 4);
        hdr_body.elem_uint(0x4285u, 2);
        EbmlBuf ebml;
        ebml.elem_master(0x1A45DFA3u, hdr_body);

        if (!write_buf(ebml.d.data(), ebml.d.size())) {
            close_raw();
            return false;
        }

        /* 2. Segment header with 8-byte unknown size (patched on finalize) */
        uint8_t seg_hdr[12] = {0x18, 0x53, 0x80, 0x67, 0x01, 0xFF,
                               0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        seg_size_pos_ = file_pos_ + 4u;

        if (!write_buf(seg_hdr, sizeof seg_hdr)) {
            close_raw();
            return false;
        }

        seg_data_pos_ = file_pos_;

        /* 3. Info (record exact offset of 8-byte Duration float for finalize patch) */
        EbmlBuf info_body;
        info_body.elem_uint(0x2AD7B1u, 1000000ull); /* TimestampScale = 1 ms */
        size_t dur_rel = info_body.d.size() + 3u;   /* 2B ID (0x4489) + 1B vint(8) */
        info_body.elem_double(0x4489u, 0.0);
        info_body.elem_str(0x4D80u, "PetraOS");
        info_body.elem_str(0x5741u, "PetraOS Recorder");
        EbmlBuf info;
        info.id(0x1549A966u);
        info.vint((uint64_t)info_body.d.size());
        size_t info_hdr_sz = info.d.size();
        info.bytes(info_body.d.data(), info_body.d.size());

        /* 4. Tracks */
        EbmlBuf tracks_body;
        {
            /* Video track 1: V_VP9 (8-bit I420, BT.601 studio range matching kernel capture) */
            EbmlBuf col;
            col.elem_uint(0x55B1u, 6u); /* MatrixCoefficients = BT.601 (SMPTE 170M) */
            col.elem_uint(0x55B9u, 1u); /* Range = broadcast / studio [16..235] */

            EbmlBuf vid;
            vid.elem_uint(0xB0u, width_);
            vid.elem_uint(0xBAu, height_);
            vid.elem_master(0x55B0u, col);

            EbmlBuf te;
            te.elem_uint(0xD7u, 1);   /* TrackNumber */
            te.elem_uint(0x73C5u, 1); /* TrackUID */
            te.elem_uint(0x83u, 1);   /* TrackType = video */
            te.elem_uint(0x9Cu, 0);   /* FlagLacing = 0 */
            te.elem_str(0x86u, "V_VP9");
            te.elem_master(0xE0u, vid);
            tracks_body.elem_master(0xAEu, te);
        }

        if (has_audio_) {
            /* RFC 7845 19-byte OpusHead */
            uint8_t opus_head[19];
            memset(opus_head, 0, sizeof opus_head);
            memcpy(opus_head, "OpusHead", 8);
            opus_head[8] = 1;                  /* version */
            opus_head[9] = (uint8_t)audio_ch_; /* channel count */
            w16_le(opus_head + 10, opus_preskip_);
            w32_le(opus_head + 12, audio_rate_);
            w16_le(opus_head + 16, 0); /* output gain */
            opus_head[18] = 0;         /* mapping family 0 */

            uint64_t codec_delay_ns = ((uint64_t)opus_preskip_ * 1000000000ull) / 48000ull;

            EbmlBuf aud;
            aud.elem_double(0xB5u, (double)audio_rate_);
            aud.elem_uint(0x9Fu, audio_ch_);
            aud.elem_uint(0x6264u, 16u);

            EbmlBuf te;
            te.elem_uint(0xD7u, 2);   /* TrackNumber */
            te.elem_uint(0x73C5u, 2); /* TrackUID */
            te.elem_uint(0x83u, 2);   /* TrackType = audio */
            te.elem_uint(0x9Cu, 0);   /* FlagLacing = 0 */
            te.elem_str(0x86u, "A_OPUS");
            te.elem_bin(0x63A2u, opus_head, sizeof opus_head);
            te.elem_uint(0x56AAu, codec_delay_ns);
            te.elem_uint(0x56BBu, 80000000ull); /* SeekPreRoll = 80 ms */
            te.elem_master(0xE1u, aud);
            tracks_body.elem_master(0xAEu, te);
        }

        EbmlBuf tracks;
        tracks.elem_master(0x1654AE6Bu, tracks_body);

        /* 5. SeekHead pointing to Info, Tracks, and Cues (8-byte SeekPosition patched on finalize)
         */
        auto make_seek = [](uint32_t target_id, uint64_t pos_val, size_t *pos_off_out) {
            EbmlBuf s;
            uint8_t idb[4];
            w32_be(idb, target_id);
            s.elem_bin(0x53ABu, idb, 4);
            s.id(0x53ACu);
            s.vint(8);

            if (pos_off_out) {
                *pos_off_out = s.d.size();
            }

            uint8_t pb[8];
            w64_be(pb, pos_val);
            s.bytes(pb, 8);
            return s;
        };

        EbmlBuf sh_tmp;
        sh_tmp.elem_master(0x4DBBu, make_seek(0x1549A966u, 0, NULL));
        sh_tmp.elem_master(0x4DBBu, make_seek(0x1654AE6Bu, 0, NULL));
        sh_tmp.elem_master(0x4DBBu, make_seek(0x1C53BB6Bu, 0, NULL));
        EbmlBuf sh_probe;
        sh_probe.elem_master(0x114D9B74u, sh_tmp);
        uint64_t info_rel_pos = (uint64_t)sh_probe.d.size();
        uint64_t tracks_rel_pos = info_rel_pos + (uint64_t)info.d.size();

        EbmlBuf sh_body;
        sh_body.elem_master(0x4DBBu, make_seek(0x1549A966u, info_rel_pos, NULL));
        sh_body.elem_master(0x4DBBu, make_seek(0x1654AE6Bu, tracks_rel_pos, NULL));
        size_t cues_pos_in_seek = 0;
        EbmlBuf s_cues = make_seek(0x1C53BB6Bu, 0, &cues_pos_in_seek);
        sh_body.id(0x4DBBu);
        sh_body.vint((uint64_t)s_cues.d.size());
        size_t cues_pos_in_sh_body = sh_body.d.size() + cues_pos_in_seek;
        sh_body.bytes(s_cues.d.data(), s_cues.d.size());

        EbmlBuf sh;
        sh.id(0x114D9B74u);
        sh.vint((uint64_t)sh_body.d.size());
        cues_seek_pos_ = file_pos_ + (uint64_t)sh.d.size() + (uint64_t)cues_pos_in_sh_body;
        sh.bytes(sh_body.d.data(), sh_body.d.size());

        if (!write_buf(sh.d.data(), sh.d.size())) {
            close_raw();
            return false;
        }

        dur_val_pos_ = file_pos_ + (uint64_t)info_hdr_sz + (uint64_t)dur_rel;

        if (!write_buf(info.d.data(), info.d.size())) {
            close_raw();
            return false;
        }

        if (!write_buf(tracks.d.data(), tracks.d.size())) {
            close_raw();
            return false;
        }

        return true;
    }

    bool write_video_vp9(const uint8_t *pkt, size_t len, uint64_t ts_ms, bool is_key)
    {
        if (io_err_ || !pkt || len == 0 || len > 0x0FFFFFF0u) {
            return false;
        }

        if (!ensure_cluster(ts_ms, true, is_key)) {
            return false;
        }

        return write_simple_block(1, ts_ms, pkt, len, is_key);
    }

    bool write_audio_opus(const uint8_t *pkt, size_t len, uint64_t ts_ms)
    {
        if (io_err_ || !has_audio_ || !pkt || len == 0 || len > 0x0FFFFFF0u) {
            return false;
        }

        if (!ensure_cluster(ts_ms, false, false)) {
            return false;
        }

        return write_simple_block(2, ts_ms, pkt, len, true);
    }

    bool finalize()
    {
        if (fh_ == INVALID_HANDLE_VALUE) {
            return false;
        }

        bool had_err = io_err_;

        if (!had_err) {
            if (!close_cluster()) {
                had_err = true;
            }

            /* Write Cues */
            uint64_t cues_rel_pos = file_pos_ - seg_data_pos_;

            if (!had_err && !cues_.empty()) {
                EbmlBuf cues_body;
                for (const auto &c : cues_) {
                    EbmlBuf tp;
                    tp.elem_uint(0xF7u, 1);
                    tp.elem_uint(0xF1u, c.cluster_rel_pos);
                    EbmlBuf cp;
                    cp.elem_uint(0xB3u, c.ts_ms);
                    cp.elem_master(0xB7u, tp);
                    cues_body.elem_master(0xBBu, cp);
                }
                EbmlBuf cues;
                cues.elem_master(0x1C53BB6Bu, cues_body);

                if (!write_buf(cues.d.data(), cues.d.size())) {
                    had_err = true;
                }
            }

            if (!had_err && !flush_buf()) {
                had_err = true;
            }

            if (!had_err) {
                uint64_t total_end = file_pos_;
                double dur_ms = (double)(max_ts_ms_ + 33u);
                uint64_t dbits = 0;
                memcpy(&dbits, &dur_ms, 8);
                uint8_t b8[8];
                w64_be(b8, dbits);

                if (!patch_at(dur_val_pos_, b8, 8)) {
                    had_err = true;
                }

                if (!had_err && !cues_.empty()) {
                    w64_be(b8, cues_rel_pos);

                    if (!patch_at(cues_seek_pos_, b8, 8)) {
                        had_err = true;
                    }
                }

                uint64_t seg_sz = total_end - seg_data_pos_;
                if (!had_err && seg_sz < 0x00FFFFFFFFFFFFFFull) {
                    b8[0] = 0x01u;
                    for (int i = 1; i < 8; i++) {
                        b8[i] = (uint8_t)((seg_sz >> ((7 - i) * 8)) & 0xFFu);
                    }

                    if (!patch_at(seg_size_pos_, b8, 8)) {
                        had_err = true;
                    }
                }
            }
        }

        if (had_err) {
            flush_buf();
            salvaged_ = !cues_.empty() && flushed_pos_ > seg_data_pos_;
        }

        close_raw();
        return !had_err;
    }

    uint64_t bytes_written() const { return file_pos_; }
    bool salvaged() const { return salvaged_; }

  private:
    bool ensure_cluster(uint64_t ts_ms, bool is_video, bool is_key)
    {
        bool need_new = !cluster_open_;

        if (cluster_open_) {
            if (ts_ms < cluster_ts_ms_) {
                if (cluster_ts_ms_ - ts_ms > 32768ull) {
                    need_new = true;
                }
            } else if (is_video && is_key && ts_ms > cluster_ts_ms_) {
                need_new = true;
            } else if (ts_ms - cluster_ts_ms_ >= 30000ull) {
                need_new = true;
            }
        }

        if (!need_new) {
            return true;
        }

        if (cluster_open_ && !close_cluster()) {
            return false;
        }

        if (is_video && is_key) {
            CueRec cr;
            cr.ts_ms = ts_ms;
            cr.cluster_rel_pos = file_pos_ - seg_data_pos_;
            cues_.push_back(cr);
        }

        uint8_t chdr[12] = {0x1F, 0x43, 0xB6, 0x75, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        cluster_size_pos_ = file_pos_ + 4u;

        if (!write_buf(chdr, sizeof chdr)) {
            return false;
        }

        cluster_data_pos_ = file_pos_;
        cluster_ts_ms_ = ts_ms;
        cluster_open_ = true;

        EbmlBuf ts_elem;
        ts_elem.elem_uint(0xE7u, ts_ms);
        return write_buf(ts_elem.d.data(), ts_elem.d.size());
    }

    bool close_cluster()
    {
        if (!cluster_open_) {
            return true;
        }

        cluster_open_ = false;

        if (!flush_buf()) {
            return false;
        }

        uint64_t csz = file_pos_ - cluster_data_pos_;
        if (csz < 0x00FFFFFFFFFFFFFFull) {
            uint8_t b8[8];
            b8[0] = 0x01u;
            for (int i = 1; i < 8; i++) {
                b8[i] = (uint8_t)((csz >> ((7 - i) * 8)) & 0xFFu);
            }

            if (!patch_at(cluster_size_pos_, b8, 8)) {
                return false;
            }
        }

        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)file_pos_;
        return SetFilePointerEx(fh_, li, NULL, FILE_BEGIN) != 0;
    }

    bool write_simple_block(uint8_t track_num, uint64_t ts_ms, const uint8_t *payload, size_t len,
                            bool keyframe)
    {
        if (ts_ms > max_ts_ms_) {
            max_ts_ms_ = ts_ms;
        }

        int64_t rel = (int64_t)ts_ms - (int64_t)cluster_ts_ms_;
        if (rel < -32768) {
            rel = -32768;
        }

        if (rel > 32767) {
            rel = 32767;
        }

        EbmlBuf hdr;
        hdr.id(0xA3u);
        hdr.vint((uint64_t)(4u + len));
        hdr.d.push_back((uint8_t)(0x80u | track_num));
        uint8_t r2[2];
        w16_be(r2, (uint16_t)(int16_t)rel);
        hdr.bytes(r2, 2);
        hdr.d.push_back(keyframe ? 0x80u : 0x00u);

        if (!write_buf(hdr.d.data(), hdr.d.size())) {
            return false;
        }

        return write_buf(payload, len);
    }

    bool write_raw(const void *p, size_t n)
    {
        const uint8_t *b = (const uint8_t *)p;
        while (n > 0) {
            DWORD chunk = (n > 0x40000000u) ? 0x40000000u : (DWORD)n;

            DWORD wr = 0;
            if (!WriteFile(fh_, b, chunk, &wr, NULL) || wr == 0) {
                last_err_ = GetLastError();
                io_err_ = true;
                return false;
            }

            b += wr;
            n -= wr;
        }
        return true;
    }

    bool flush_buf()
    {
        if (wbuf_.empty()) {
            return true;
        }

        size_t sz = wbuf_.size();
        bool ok = write_raw(wbuf_.data(), sz);
        wbuf_.clear();

        if (ok && file_pos_ > flushed_pos_) {
            flushed_pos_ = file_pos_;
        }

        return ok;
    }

    bool write_buf(const void *p, size_t n)
    {
        if (io_err_) {
            return false;
        }

        const uint8_t *b = (const uint8_t *)p;

        if (wbuf_.size() + n > WBUF_CAP) {
            if (!flush_buf()) {
                return false;
            }

            if (n >= WBUF_CAP) {
                if (!write_raw(b, n)) {
                    return false;
                }

                file_pos_ += n;

                if (file_pos_ > flushed_pos_) {
                    flushed_pos_ = file_pos_;
                }

                return true;
            }
        }

        wbuf_.insert(wbuf_.end(), b, b + n);
        file_pos_ += n;
        return true;
    }

    bool patch_at(uint64_t off, const void *p, size_t n)
    {
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)off;

        if (!SetFilePointerEx(fh_, li, NULL, FILE_BEGIN)) {
            return false;
        }

        return write_raw(p, n);
    }

    void close_raw()
    {
        if (fh_ != INVALID_HANDLE_VALUE) {
            CloseHandle(fh_);
            fh_ = INVALID_HANDLE_VALUE;
        }
    }
};

/* ===================================================== WebM Demuxer */

struct DemuxSample {
    uint64_t offset;
    uint32_t size;
    uint64_t pts_us;
    uint8_t keyframe;
};

struct VideoTrack {
    bool valid = false;
    uint32_t track_num = 0;
    uint32_t width = 0, height = 0;
    std::vector<DemuxSample> samples;
};

struct AudioTrack {
    bool valid = false;
    uint32_t track_num = 0;
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
    uint16_t preskip = 0;
    std::vector<DemuxSample> samples;
};

class Demuxer
{
  public:
    HANDLE fh_ = INVALID_HANDLE_VALUE;
    uint64_t file_size_ = 0;
    uint64_t ts_scale_ns_ = 1000000ull;
    uint64_t header_dur_us_ = 0;
    VideoTrack video;
    AudioTrack audio;

    ~Demuxer() { close(); }

    void close()
    {
        if (fh_ != INVALID_HANDLE_VALUE) {
            CloseHandle(fh_);
            fh_ = INVALID_HANDLE_VALUE;
        }

        file_size_ = 0;
        ts_scale_ns_ = 1000000ull;
        header_dur_us_ = 0;
        rbuf_.clear();
        rbuf_off_ = 0;
        rbuf_len_ = 0;
        video = VideoTrack{};
        audio = AudioTrack{};
    }

    bool open(const char *path)
    {
        try {
            return open_impl(path);
        } catch (...) {
            close();
            return false;
        }
    }

  private:
    static constexpr size_t MAX_SAMPLES_PER_TRACK = 2000000u;
    static constexpr size_t RBUF_CAP = 65536u;

    mutable std::vector<uint8_t> rbuf_;
    mutable uint64_t rbuf_off_ = 0;
    mutable size_t rbuf_len_ = 0;

    bool open_impl(const char *path)
    {
        close();

        fh_ = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (fh_ == INVALID_HANDLE_VALUE) {
            return false;
        }

        LARGE_INTEGER li = {};
        if (!GetFileSizeEx(fh_, &li) || li.QuadPart < 16) {
            close();
            return false;
        }

        file_size_ = (uint64_t)li.QuadPart;

        uint64_t pos = 0;
        uint32_t eid = 0;
        uint64_t esz = 0;

        bool unknown = false;
        if (!read_elem_hdr(pos, file_size_, eid, esz, unknown) || eid != 0x1A45DFA3u) {
            close();
            return false;
        }

        if (unknown || esz > file_size_ - pos) {
            close();
            return false;
        }

        pos += esz;

        /* Find Segment (0x18538067) */
        uint64_t seg_end = file_size_;
        bool found_seg = false;
        while (pos < file_size_) {
            if (!read_elem_hdr(pos, file_size_, eid, esz, unknown)) {
                break;
            }

            uint64_t next =
                unknown ? file_size_ : ((esz <= file_size_ - pos) ? pos + esz : file_size_);

            if (eid == 0x18538067u) {
                seg_end = next;
                found_seg = true;
                break;
            }

            if (next <= pos) {
                break;
            }

            pos = next;
        }

        if (!found_seg) {
            close();
            return false;
        }

        while (pos < seg_end) {
            if (!read_elem_hdr(pos, seg_end, eid, esz, unknown)) {
                break;
            }

            uint64_t child_end = unknown ? seg_end : ((esz <= seg_end - pos) ? pos + esz : seg_end);

            if (eid == 0x1549A966u) {
                parse_info(pos, child_end);
            } else if (eid == 0x1654AE6Bu) {
                parse_tracks(pos, child_end);
            } else if (eid == 0x1F43B675u) {
                parse_cluster(pos, child_end, unknown);

                if (unknown) {
                    pos = cluster_stop_pos_;
                    continue;
                }
            }

            if (child_end <= pos) {
                break;
            }

            pos = child_end;
        }

        if (!video.valid || video.samples.empty()) {
            close();
            return false;
        }

        std::stable_sort(
            video.samples.begin(), video.samples.end(),
            [](const DemuxSample &a, const DemuxSample &b) { return a.pts_us < b.pts_us; });
        std::stable_sort(
            audio.samples.begin(), audio.samples.end(),
            [](const DemuxSample &a, const DemuxSample &b) { return a.pts_us < b.pts_us; });
        return true;
    }

  public:
    uint64_t duration_us() const
    {
        uint64_t d = header_dur_us_;

        if (!video.samples.empty()) {
            uint64_t last_v = video.samples.back().pts_us + 33333ull;
            if (last_v > d) {
                d = last_v;
            }
        }

        if (!audio.samples.empty()) {
            uint64_t last_a = audio.samples.back().pts_us + 20000ull;
            if (last_a > d) {
                d = last_a;
            }
        }

        return d;
    }

    bool read_sample_raw(const DemuxSample &s, std::vector<uint8_t> &out) const
    {
        if (fh_ == INVALID_HANDLE_VALUE || s.size == 0 || s.offset > file_size_ ||
            s.size > file_size_ - s.offset || s.size > 64u * 1024u * 1024u) {
            return false;
        }

        out.resize(s.size);
        return read_at(s.offset, out.data(), s.size);
    }

    size_t find_video_keyframe(uint64_t target_us) const
    {
        if (video.samples.empty()) {
            return 0;
        }

        size_t lo = 0, hi = video.samples.size();
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (video.samples[mid].pts_us <= target_us) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        size_t idx = (lo > 0) ? (lo - 1) : 0;
        while (idx > 0 && !video.samples[idx].keyframe) {
            idx--;
        }
        return idx;
    }

    size_t find_audio_sample(uint64_t target_us) const
    {
        if (audio.samples.empty()) {
            return 0;
        }

        size_t lo = 0, hi = audio.samples.size();
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (audio.samples[mid].pts_us < target_us) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

  private:
    uint64_t cluster_stop_pos_ = 0;

    bool read_at(uint64_t off, void *dst, size_t n) const
    {
        if (off > file_size_ || n > file_size_ - off) {
            return false;
        }

        if (n == 0) {
            return true;
        }

        if (n <= RBUF_CAP) {
            if (off >= rbuf_off_ && off - rbuf_off_ + n <= rbuf_len_) {
                memcpy(dst, rbuf_.data() + (size_t)(off - rbuf_off_), n);
                return true;
            }

            if (rbuf_.size() < RBUF_CAP) {
                rbuf_.resize(RBUF_CAP);
            }

            LARGE_INTEGER li;
            li.QuadPart = (LONGLONG)off;

            if (!SetFilePointerEx(fh_, li, NULL, FILE_BEGIN)) {
                return false;
            }

            size_t want = (size_t)((file_size_ - off > RBUF_CAP) ? RBUF_CAP : (file_size_ - off));

            DWORD rd = 0;
            if (!ReadFile(fh_, rbuf_.data(), (DWORD)want, &rd, NULL) || rd < n) {
                rbuf_len_ = 0;
                return false;
            }

            rbuf_off_ = off;
            rbuf_len_ = (size_t)rd;
            memcpy(dst, rbuf_.data(), n);
            return true;
        }

        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)off;

        if (!SetFilePointerEx(fh_, li, NULL, FILE_BEGIN)) {
            return false;
        }

        uint8_t *p = (uint8_t *)dst;
        while (n > 0) {
            DWORD chunk = (n > 0x40000000u) ? 0x40000000u : (DWORD)n;

            DWORD rd = 0;
            if (!ReadFile(fh_, p, chunk, &rd, NULL) || rd == 0) {
                return false;
            }

            p += rd;
            n -= rd;
        }
        return true;
    }

    static bool decode_vint_id(const uint8_t *b, size_t avail, uint32_t &eid, size_t &len)
    {
        if (avail == 0 || b[0] == 0) {
            return false;
        }

        uint8_t first = b[0];
        size_t l = 1;
        uint8_t mask = 0x80u;
        while (l <= 4 && !(first & mask)) {
            mask >>= 1;
            l++;
        }

        if (l > 4 || l > avail) {
            return false;
        }

        uint32_t v = 0;
        for (size_t i = 0; i < l; i++) {
            v = (v << 8) | b[i];
        }
        eid = v;
        len = l;
        return true;
    }

    static bool decode_vint_size(const uint8_t *b, size_t avail, uint64_t &val, size_t &len,
                                 bool &unknown)
    {
        if (avail == 0 || b[0] == 0) {
            return false;
        }

        uint8_t first = b[0];
        size_t l = 1;
        uint8_t mask = 0x80u;
        while (l <= 8 && !(first & mask)) {
            mask >>= 1;
            l++;
        }

        if (l > 8 || l > avail) {
            return false;
        }

        uint64_t v = (uint64_t)(first & (mask - 1u));
        uint64_t all_ones = (uint64_t)(mask - 1u);
        for (size_t i = 1; i < l; i++) {
            v = (v << 8) | b[i];
            all_ones = (all_ones << 8) | 0xFFu;
        }
        val = v;
        len = l;
        unknown = (v == all_ones);
        return true;
    }

    bool read_elem_hdr(uint64_t &pos, uint64_t end, uint32_t &eid, uint64_t &esz,
                       bool &unknown) const
    {
        if (pos >= end) {
            return false;
        }

        size_t avail = (size_t)((end - pos > 12u) ? 12u : (end - pos));
        uint8_t b[12];

        if (!read_at(pos, b, avail)) {
            return false;
        }

        size_t id_len = 0, sz_len = 0;
        if (!decode_vint_id(b, avail, eid, id_len)) {
            return false;
        }

        if (!decode_vint_size(b + id_len, avail - id_len, esz, sz_len, unknown)) {
            return false;
        }

        pos += id_len + sz_len;
        return true;
    }

    static uint64_t parse_uint_be(const uint8_t *p, size_t n)
    {
        uint64_t v = 0;

        if (n > 8) {
            n = 8;
        }

        for (size_t i = 0; i < n; i++) {
            v = (v << 8) | p[i];
        }
        return v;
    }

    static double parse_float_be(const uint8_t *p, size_t n)
    {
        if (n == 4) {
            uint32_t u = (uint32_t)parse_uint_be(p, 4);
            float f = 0.0f;
            memcpy(&f, &u, 4);
            return (double)f;
        }

        if (n == 8) {
            uint64_t u = parse_uint_be(p, 8);
            double d = 0.0;
            memcpy(&d, &u, 8);
            return d;
        }

        return 0.0;
    }

    void parse_info(uint64_t pos, uint64_t end)
    {
        if (end <= pos || end - pos > 1048576u) {
            return;
        }

        std::vector<uint8_t> buf((size_t)(end - pos));

        if (!read_at(pos, buf.data(), buf.size())) {
            return;
        }

        size_t p = 0, n = buf.size();
        double raw_dur = 0.0;
        while (p < n) {
            uint32_t eid = 0;
            uint64_t esz = 0;
            size_t l1 = 0, l2 = 0;
            bool unk = false;

            if (!decode_vint_id(buf.data() + p, n - p, eid, l1)) {
                break;
            }

            p += l1;

            if (!decode_vint_size(buf.data() + p, n - p, esz, l2, unk) || unk || esz > n - p - l2) {
                break;
            }

            p += l2;
            const uint8_t *v = buf.data() + p;

            if (eid == 0x2AD7B1u) {
                uint64_t s = parse_uint_be(v, (size_t)esz);
                if (s > 0 && s <= 1000000000ull) {
                    ts_scale_ns_ = s;
                }
            } else if (eid == 0x4489u) {
                raw_dur = parse_float_be(v, (size_t)esz);
            }

            p += (size_t)esz;
        }

        if (isfinite(raw_dur) && raw_dur > 0.0) {
            double dur_us = raw_dur * ((double)ts_scale_ns_ / 1000.0);
            if (isfinite(dur_us) && dur_us > 0.0 && dur_us < 1e15) {
                header_dur_us_ = (uint64_t)dur_us;
            }
        }
    }

    void parse_tracks(uint64_t pos, uint64_t end)
    {
        if (end <= pos || end - pos > 4u * 1024u * 1024u) {
            return;
        }

        std::vector<uint8_t> buf((size_t)(end - pos));

        if (!read_at(pos, buf.data(), buf.size())) {
            return;
        }

        size_t p = 0, n = buf.size();
        while (p < n) {
            uint32_t eid = 0;
            uint64_t esz = 0;
            size_t l1 = 0, l2 = 0;
            bool unk = false;

            if (!decode_vint_id(buf.data() + p, n - p, eid, l1)) {
                break;
            }

            p += l1;

            if (!decode_vint_size(buf.data() + p, n - p, esz, l2, unk) || unk || esz > n - p - l2) {
                break;
            }

            p += l2;

            if (eid == 0xAEu) {
                parse_track_entry(buf.data() + p, (size_t)esz);
            }

            p += (size_t)esz;
        }
    }

    void parse_track_entry(const uint8_t *buf, size_t n)
    {
        uint32_t tnum = 0, ttype = 0, vw = 0, vh = 0, ach = 2;
        double arate = 48000.0;
        char codec_id[64] = {};
        std::vector<uint8_t> cpriv;

        size_t p = 0;
        while (p < n) {
            uint32_t eid = 0;
            uint64_t esz = 0;
            size_t l1 = 0, l2 = 0;
            bool unk = false;

            if (!decode_vint_id(buf + p, n - p, eid, l1)) {
                break;
            }

            p += l1;

            if (!decode_vint_size(buf + p, n - p, esz, l2, unk) || unk || esz > n - p - l2) {
                break;
            }

            p += l2;
            const uint8_t *v = buf + p;
            size_t sz = (size_t)esz;

            if (eid == 0xD7u) {
                tnum = (uint32_t)parse_uint_be(v, sz);
            } else if (eid == 0x83u) {
                ttype = (uint32_t)parse_uint_be(v, sz);
            } else if (eid == 0x86u) {
                size_t cp = (sz < sizeof codec_id - 1) ? sz : (sizeof codec_id - 1);
                memcpy(codec_id, v, cp);
                codec_id[cp] = 0;
            } else if (eid == 0x63A2u && sz <= 65536u) {
                cpriv.assign(v, v + sz);
            } else if (eid == 0xE0u) {
                size_t q = 0;
                while (q < sz) {
                    uint32_t se = 0;
                    uint64_t ss = 0;
                    size_t sl1 = 0, sl2 = 0;
                    bool su = false;

                    if (!decode_vint_id(v + q, sz - q, se, sl1)) {
                        break;
                    }

                    q += sl1;

                    if (!decode_vint_size(v + q, sz - q, ss, sl2, su) || su || ss > sz - q - sl2) {
                        break;
                    }

                    q += sl2;

                    if (se == 0xB0u) {
                        vw = (uint32_t)parse_uint_be(v + q, (size_t)ss);
                    } else if (se == 0xBAu) {
                        vh = (uint32_t)parse_uint_be(v + q, (size_t)ss);
                    }

                    q += (size_t)ss;
                }
            } else if (eid == 0xE1u) {
                size_t q = 0;
                while (q < sz) {
                    uint32_t se = 0;
                    uint64_t ss = 0;
                    size_t sl1 = 0, sl2 = 0;
                    bool su = false;

                    if (!decode_vint_id(v + q, sz - q, se, sl1)) {
                        break;
                    }

                    q += sl1;

                    if (!decode_vint_size(v + q, sz - q, ss, sl2, su) || su || ss > sz - q - sl2) {
                        break;
                    }

                    q += sl2;

                    if (se == 0xB5u) {
                        arate = parse_float_be(v + q, (size_t)ss);
                    } else if (se == 0x9Fu) {
                        ach = (uint32_t)parse_uint_be(v + q, (size_t)ss);
                    }

                    q += (size_t)ss;
                }
            }

            p += sz;
        }

        if (ttype == 1 && !video.valid && tnum > 0 && strcmp(codec_id, "V_VP9") == 0) {
            video.valid = true;
            video.track_num = tnum;
            video.width = vw;
            video.height = vh;
        } else if (ttype == 2 && !audio.valid && tnum > 0 && strcmp(codec_id, "A_OPUS") == 0) {
            uint16_t preskip = 0;

            if (cpriv.size() >= 19u && memcmp(cpriv.data(), "OpusHead", 8) == 0) {
                if (cpriv[9] >= 1 && cpriv[9] <= 2) {
                    ach = cpriv[9];
                }

                preskip = r16_le(cpriv.data() + 10);
            }

            if (ach >= 1 && ach <= 2) {
                audio.valid = true;
                audio.track_num = tnum;
                audio.sample_rate = 48000u; /* Opus always decodes at 48 kHz */
                audio.channels = ach;
                audio.preskip = preskip;
            }

            (void)arate;
        }
    }

    void parse_cluster(uint64_t pos, uint64_t end, bool unknown_size)
    {
        uint64_t cluster_ts = 0;
        cluster_stop_pos_ = end;

        while (pos < end) {
            uint64_t elem_start = pos;
            uint32_t eid = 0;
            uint64_t esz = 0;

            bool unk = false;
            if (!read_elem_hdr(pos, end, eid, esz, unk)) {
                break;
            }

            if (unknown_size && (eid == 0x1F43B675u || eid == 0x1C53BB6Bu || eid == 0x1549A966u ||
                                 eid == 0x1654AE6Bu || eid == 0x114D9B74u || eid == 0x1254C367u)) {
                cluster_stop_pos_ = elem_start;
                return;
            }

            if (unk || esz > end - pos) {
                break;
            }

            if (eid == 0xE7u && esz <= 8u) {
                uint8_t tb[8];

                if (read_at(pos, tb, (size_t)esz)) {
                    cluster_ts = parse_uint_be(tb, (size_t)esz);
                }
            } else if (eid == 0xA3u && esz >= 4u) {
                parse_block_ref(pos, esz, cluster_ts, true);
            } else if (eid == 0xA0u) {
                uint64_t bp = pos, bend = pos + esz;
                bool has_ref = false;
                uint64_t b_off = 0, b_sz = 0;
                while (bp < bend) {
                    uint32_t beid = 0;
                    uint64_t besz = 0;

                    bool bunk = false;
                    if (!read_elem_hdr(bp, bend, beid, besz, bunk) || bunk || besz > bend - bp) {
                        break;
                    }

                    if (beid == 0xA1u && besz >= 4u) {
                        b_off = bp;
                        b_sz = besz;
                    } else if (beid == 0xFBu) {
                        has_ref = true;
                    }

                    bp += besz;
                }

                if (b_sz >= 4u) {
                    parse_block_ref(b_off, b_sz, cluster_ts, false, !has_ref);
                }
            }

            pos += esz;
        }
        cluster_stop_pos_ = pos;
    }

    void parse_block_ref(uint64_t block_pos, uint64_t block_sz, uint64_t cluster_ts, bool is_simple,
                         bool bg_key = false)
    {
        size_t hdr_read = (size_t)((block_sz > 12u) ? 12u : block_sz);
        uint8_t hb[12];

        if (!read_at(block_pos, hb, hdr_read)) {
            return;
        }

        uint64_t tnum = 0;
        size_t tlen = 0;

        bool unk = false;
        if (!decode_vint_size(hb, hdr_read, tnum, tlen, unk) || unk) {
            return;
        }

        if (tlen + 3u > hdr_read || tlen + 3u >= block_sz) {
            return;
        }

        int16_t rel_ts = (int16_t)r16_be(hb + tlen);
        uint8_t flags = hb[tlen + 2u];

        int lacing = (flags >> 1) & 3;
        if (lacing != 0) {
            return;
        }

        int64_t abs_ts = (cluster_ts > 0x3FFFFFFFFFFFFFFFull)
                             ? 0x3FFFFFFFFFFFFFFFll
                             : (int64_t)cluster_ts + (int64_t)rel_ts;
        if (abs_ts < 0) {
            abs_ts = 0;
        }

        uint64_t u_ts = (uint64_t)abs_ts;
        uint64_t pts_us =
            (u_ts / 1000ull) * ts_scale_ns_ + ((u_ts % 1000ull) * ts_scale_ns_) / 1000ull;

        DemuxSample s;
        s.offset = block_pos + tlen + 3u;
        s.size = (uint32_t)(block_sz - tlen - 3u);
        s.pts_us = pts_us;
        s.keyframe = is_simple ? ((flags & 0x80u) ? 1u : 0u) : (bg_key ? 1u : 0u);

        if (video.valid && tnum == video.track_num) {
            if (video.samples.size() < MAX_SAMPLES_PER_TRACK) {
                video.samples.push_back(s);
            }
        } else if (audio.valid && tnum == audio.track_num) {
            if (audio.samples.size() < MAX_SAMPLES_PER_TRACK) {
                audio.samples.push_back(s);
            }
        }
    }
};

} /* namespace webm */
