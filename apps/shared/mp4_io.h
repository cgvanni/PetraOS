/* mp4_io.h -- Clean-room ISO BMFF (.mp4) muxer & demuxer for H.264 (avc1) + AAC-LC (mp4a).
 * Zero external dependencies; 64-bit co64 offsets (> 4 GB safe); buffered sequential writes.
 */
#pragma once
#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

namespace mp4 {

/* ----------------------------------------------------- Big-endian helpers */

static inline void w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void w32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static inline void w64(uint8_t *p, uint64_t v) {
    w32(p, (uint32_t)(v >> 32));
    w32(p + 4, (uint32_t)v);
}
static inline uint16_t r16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static inline uint32_t r32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline uint64_t r64(const uint8_t *p) { return ((uint64_t)r32(p) << 32) | r32(p + 4); }
static inline uint32_t fourcc(char a, char b, char c, char d) {
    return ((uint32_t)(uint8_t)a << 24) | ((uint32_t)(uint8_t)b << 16) |
           ((uint32_t)(uint8_t)c << 8)  | (uint32_t)(uint8_t)d;
}

struct ByteBuf {
    std::vector<uint8_t> d;
    void u8(uint8_t v) { d.push_back(v); }
    void u16(uint16_t v) { uint8_t b[2]; w16(b, v); d.insert(d.end(), b, b + 2); }
    void u32(uint32_t v) { uint8_t b[4]; w32(b, v); d.insert(d.end(), b, b + 4); }
    void u64(uint64_t v) { uint8_t b[8]; w64(b, v); d.insert(d.end(), b, b + 8); }
    void bytes(const void *p, size_t n) {
        const uint8_t *b = (const uint8_t *)p;
        d.insert(d.end(), b, b + n);
    }
    void zeros(size_t n) { d.insert(d.end(), n, 0); }
    void tag(const char t[4]) { bytes(t, 4); }
    size_t begin_box(const char t[4]) {
        size_t pos = d.size();
        u32(0);
        tag(t);
        return pos;
    }
    size_t begin_fullbox(const char t[4], uint8_t ver, uint32_t flags) {
        size_t pos = begin_box(t);
        u32(((uint32_t)ver << 24) | (flags & 0xFFFFFFu));
        return pos;
    }
    void end_box(size_t pos) {
        uint32_t sz = (uint32_t)(d.size() - pos);
        w32(&d[pos], sz);
    }
};

/* ===================================================== MP4 Muxer */

struct SampleRec {
    uint64_t offset;
    uint32_t size;
    uint32_t dur;      /* in track timescale */
    uint8_t  keyframe;
};

class Muxer {
public:
    HANDLE   fh_ = INVALID_HANDLE_VALUE;
    uint64_t file_pos_ = 0;
    uint64_t disk_pos_ = 0;
    uint64_t mdat_pos_ = 0;
    uint32_t width_ = 0, height_ = 0;
    uint32_t audio_rate_ = 48000, audio_ch_ = 2;
    std::vector<uint8_t> sps_, pps_, asc_;
    std::vector<SampleRec> vsamps_, asamps_;
    std::vector<uint8_t> wbuf_;
    bool     io_err_ = false;
    bool     salvaged_ = false;
    DWORD    last_err_ = 0;

    static constexpr size_t WBUF_CAP = 1048576u; /* 1 MB sequential USB-friendly chunks */
    static constexpr uint32_t VIDEO_TS = 90000u;

    ~Muxer() { close_raw(); }

    bool open(const char *path, uint32_t w, uint32_t h, uint32_t audio_rate, uint32_t audio_ch,
              bool fail_if_exists = false) {
        close_raw();
        width_ = w; height_ = h;
        audio_rate_ = audio_rate ? audio_rate : 48000u;
        audio_ch_   = audio_ch ? audio_ch : 2u;
        sps_.clear(); pps_.clear(); asc_.clear();
        vsamps_.clear(); asamps_.clear();
        wbuf_.clear(); wbuf_.reserve(WBUF_CAP);
        file_pos_ = 0; disk_pos_ = 0; mdat_pos_ = 0; io_err_ = false; salvaged_ = false; last_err_ = 0;

        DWORD disp = fail_if_exists ? CREATE_NEW : CREATE_ALWAYS;
        fh_ = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, disp,
                          FILE_ATTRIBUTE_NORMAL, NULL);
        if (fh_ == INVALID_HANDLE_VALUE) {
            last_err_ = GetLastError();
            return false;
        }

        /* Write ftyp box */
        ByteBuf fb;
        size_t f = fb.begin_box("ftyp");
        fb.tag("isom"); fb.u32(512);
        fb.tag("isom"); fb.tag("iso2"); fb.tag("avc1"); fb.tag("mp41");
        fb.end_box(f);
        if (!write_buf(fb.d.data(), fb.d.size())) { close_raw(); return false; }

        /* Begin 64-bit extended mdat box (patched on finalize) */
        mdat_pos_ = file_pos_;
        uint8_t hdr[16];
        w32(hdr, 1u);
        memcpy(hdr + 4, "mdat", 4);
        w64(hdr + 8, 16ull);
        if (!write_buf(hdr, 16)) { close_raw(); return false; }
        return true;
    }

    void set_audio_config(const uint8_t *asc, size_t len) {
        if (asc && len > 0 && len <= 16)
            asc_.assign(asc, asc + len);
    }

    /* Accepts Annex-B H.264 access unit (one or more start-code delimited NALs).
       Extracts SPS/PPS automatically and writes length-prefixed AVCC sample to mdat. */
    bool write_video_annexb(const uint8_t *data, size_t len, uint32_t dur_90k, bool is_key,
                            uint32_t prev_dur_90k = 0) {
        if (fh_ == INVALID_HANDLE_VALUE || io_err_ || !data || !len) return false;
        uint64_t sample_off = file_pos_;
        uint32_t sample_sz = 0;
        bool saw_idr = is_key;

        size_t i = 0;
        while (i < len) {
            /* Find start code 00 00 01 or 00 00 00 01 */
            while (i + 2 < len && !(data[i] == 0 && data[i + 1] == 0 &&
                   (data[i + 2] == 1 || (i + 3 < len && data[i + 2] == 0 && data[i + 3] == 1))))
                i++;
            if (i + 2 >= len) break;
            size_t sc_len = (data[i + 2] == 1) ? 3 : 4;
            size_t nal_start = i + sc_len;
            size_t j = nal_start;
            while (j + 2 < len) {
                if (data[j] == 0 && data[j + 1] == 0 &&
                    (data[j + 2] == 1 || (j + 3 < len && data[j + 2] == 0 && data[j + 3] == 1)))
                    break;
                j++;
            }
            if (j + 2 >= len) j = len;
            while (j > nal_start && data[j - 1] == 0) j--; /* strip trailing zero padding */
            size_t nal_len = j - nal_start;
            i = j;
            if (nal_len == 0) continue;

            uint8_t ntype = data[nal_start] & 0x1Fu;
            if (ntype == 7) {
                if (sps_.empty()) sps_.assign(data + nal_start, data + nal_start + nal_len);
                continue; /* stored in avcC */
            }
            if (ntype == 8) {
                if (pps_.empty()) pps_.assign(data + nal_start, data + nal_start + nal_len);
                continue; /* stored in avcC */
            }
            if (ntype == 5) saw_idr = true;

            uint8_t len4[4];
            w32(len4, (uint32_t)nal_len);
            if (!write_buf(len4, 4) || !write_buf(data + nal_start, nal_len))
                return false;
            sample_sz += 4u + (uint32_t)nal_len;
        }
        if (sample_sz == 0) return true;
        if (prev_dur_90k > 0 && !vsamps_.empty())
            vsamps_.back().dur = prev_dur_90k;
        SampleRec rec;
        rec.offset   = sample_off;
        rec.size     = sample_sz;
        rec.dur      = dur_90k ? dur_90k : 3000u;
        rec.keyframe = saw_idr ? 1u : 0u;
        vsamps_.push_back(rec);
        return true;
    }

    bool write_audio_aac(const uint8_t *data, size_t len, uint32_t sample_frames) {
        if (fh_ == INVALID_HANDLE_VALUE || io_err_ || !data || !len) return false;
        uint64_t off = file_pos_;
        if (!write_buf(data, len)) return false;
        SampleRec rec;
        rec.offset   = off;
        rec.size     = (uint32_t)len;
        rec.dur      = sample_frames ? sample_frames : 1024u;
        rec.keyframe = 1;
        asamps_.push_back(rec);
        return true;
    }

    uint64_t bytes_written() const { return file_pos_; }
    bool     salvaged() const { return salvaged_; }

    bool finalize() {
        if (fh_ == INVALID_HANDLE_VALUE) return false;
        salvaged_ = false;
        bool had_io_err = io_err_;
        if (!had_io_err && !flush_buf())
            had_io_err = true;

        auto drop_samples_past = [&](uint64_t limit) {
            while (!vsamps_.empty() &&
                   (vsamps_.back().size > limit || vsamps_.back().offset > limit - vsamps_.back().size))
                vsamps_.pop_back();
            while (!asamps_.empty() &&
                   (asamps_.back().size > limit || asamps_.back().offset > limit - asamps_.back().size))
                asamps_.pop_back();
        };

        if (had_io_err) {
            wbuf_.clear();
            file_pos_ = disk_pos_;
            if (file_pos_ < mdat_pos_ + 16ull) {
                close_raw();
                return false;
            }
            drop_samples_past(file_pos_);
            LARGE_INTEGER trunc_li;
            trunc_li.QuadPart = (LONGLONG)file_pos_;
            if (!SetFilePointerEx(fh_, trunc_li, NULL, FILE_BEGIN) || !SetEndOfFile(fh_)) {
                close_raw();
                return false;
            }
        }

        /* MEDIA-14: if writing moov fails (e.g., ENOSPC on a full volume), iteratively drop
           tail samples and truncate further to free whole clusters, then retry. */
        bool moov_ok = false;
        for (int attempt = 0; attempt < 32; attempt++) {
            uint64_t mdat_end = file_pos_;
            if (mdat_end < mdat_pos_ + 16ull) break;
            if (attempt > 0 && vsamps_.empty() && asamps_.empty()) break;

            ByteBuf moov;
            build_moov(moov);
            LARGE_INTEGER seek_li;
            seek_li.QuadPart = (LONGLONG)mdat_end;
            disk_pos_ = mdat_end;
            if (SetFilePointerEx(fh_, seek_li, NULL, FILE_BEGIN) &&
                write_raw(moov.d.data(), moov.d.size())) {
                file_pos_ = disk_pos_;
                uint64_t mdat_sz = mdat_end - mdat_pos_;
                LARGE_INTEGER li;
                li.QuadPart = (LONGLONG)(mdat_pos_ + 8ull);
                uint8_t sz8[8];
                w64(sz8, mdat_sz);
                DWORD wr = 0;
                if (SetFilePointerEx(fh_, li, NULL, FILE_BEGIN) &&
                    WriteFile(fh_, sz8, 8, &wr, NULL) && wr == 8) {
                    FlushFileBuffers(fh_);
                    moov_ok = true;
                    break;
                }
            }

            had_io_err = true;
            uint64_t extra = (256ull << 10) * (1ull << (attempt < 4 ? attempt : 4));
            uint64_t shrink = (uint64_t)moov.d.size() + extra;
            uint64_t min_end = mdat_pos_ + 16ull;
            if (mdat_end <= min_end + shrink) {
                if (!vsamps_.empty() &&
                    vsamps_[0].size <= mdat_end &&
                    vsamps_[0].offset <= mdat_end - vsamps_[0].size) {
                    uint64_t first_end = vsamps_[0].offset + vsamps_[0].size;
                    if (first_end < mdat_end && mdat_end - first_end >= (uint64_t)moov.d.size() + (128ull << 10))
                        file_pos_ = first_end;
                    else
                        break;
                } else {
                    break;
                }
            } else {
                file_pos_ = mdat_end - shrink;
            }
            drop_samples_past(file_pos_);
            uint64_t last_end = min_end;
            if (!vsamps_.empty()) {
                uint64_t ve = vsamps_.back().offset + vsamps_.back().size;
                if (ve > last_end) last_end = ve;
            }
            if (!asamps_.empty()) {
                uint64_t ae = asamps_.back().offset + asamps_.back().size;
                if (ae > last_end) last_end = ae;
            }
            if (last_end >= mdat_end) break;
            file_pos_ = last_end;
            disk_pos_ = file_pos_;
            LARGE_INTEGER trunc_li;
            trunc_li.QuadPart = (LONGLONG)file_pos_;
            if (!SetFilePointerEx(fh_, trunc_li, NULL, FILE_BEGIN) || !SetEndOfFile(fh_))
                break;
            FlushFileBuffers(fh_);
        }

        close_raw();
        if (moov_ok && had_io_err)
            salvaged_ = true;
        return moov_ok && !had_io_err;
    }

private:
    void close_raw() {
        if (fh_ != INVALID_HANDLE_VALUE) {
            CloseHandle(fh_);
            fh_ = INVALID_HANDLE_VALUE;
        }
    }
    bool write_raw(const void *p, size_t n) {
        const uint8_t *b = (const uint8_t *)p;
        while (n > 0) {
            DWORD chunk = (n > (1u << 20)) ? (1u << 20) : (DWORD)n;
            DWORD wr = 0;
            if (!WriteFile(fh_, b, chunk, &wr, NULL) || wr == 0) {
                last_err_ = GetLastError();
                io_err_ = true;
                return false;
            }
            disk_pos_ += wr;
            b += wr;
            n -= wr;
        }
        return true;
    }
    bool flush_buf() {
        if (wbuf_.empty()) return true;
        bool ok = write_raw(wbuf_.data(), wbuf_.size());
        wbuf_.clear();
        if (!ok) file_pos_ = disk_pos_;
        return ok;
    }
    bool write_buf(const void *p, size_t n) {
        if (io_err_) return false;
        const uint8_t *b = (const uint8_t *)p;
        if (wbuf_.size() + n >= WBUF_CAP) {
            if (!flush_buf()) return false;
            if (n >= WBUF_CAP) {
                if (!write_raw(b, n)) {
                    file_pos_ = disk_pos_;
                    return false;
                }
                file_pos_ = disk_pos_;
                return true;
            }
        }
        wbuf_.insert(wbuf_.end(), b, b + n);
        file_pos_ += n;
        return true;
    }

    static void write_stts(ByteBuf &o, const std::vector<SampleRec> &s) {
        std::vector<std::pair<uint32_t, uint32_t>> runs;
        for (size_t i = 0; i < s.size(); i++) {
            if (!runs.empty() && runs.back().second == s[i].dur)
                runs.back().first++;
            else
                runs.push_back({ 1u, s[i].dur });
        }
        size_t b = o.begin_fullbox("stts", 0, 0);
        o.u32((uint32_t)runs.size());
        for (auto &r : runs) { o.u32(r.first); o.u32(r.second); }
        o.end_box(b);
    }

    static void write_common_stbl(ByteBuf &o, const std::vector<SampleRec> &s, bool write_sync) {
        write_stts(o, s);
        if (write_sync) {
            std::vector<uint32_t> keys;
            for (size_t i = 0; i < s.size(); i++)
                if (s[i].keyframe) keys.push_back((uint32_t)(i + 1));
            if (!keys.empty()) {
                size_t b = o.begin_fullbox("stss", 0, 0);
                o.u32((uint32_t)keys.size());
                for (uint32_t k : keys) o.u32(k);
                o.end_box(b);
            }
        }
        /* stsc: 1 sample per chunk */
        {
            size_t b = o.begin_fullbox("stsc", 0, 0);
            o.u32(1);
            o.u32(1); o.u32(1); o.u32(1);
            o.end_box(b);
        }
        /* stsz */
        {
            size_t b = o.begin_fullbox("stsz", 0, 0);
            o.u32(0);
            o.u32((uint32_t)s.size());
            for (auto &rec : s) o.u32(rec.size);
            o.end_box(b);
        }
        /* co64 */
        {
            size_t b = o.begin_fullbox("co64", 0, 0);
            o.u32((uint32_t)s.size());
            for (auto &rec : s) o.u64(rec.offset);
            o.end_box(b);
        }
    }

    static void write_identity_matrix(ByteBuf &o) {
        o.u32(0x00010000u); o.u32(0); o.u32(0);
        o.u32(0); o.u32(0x00010000u); o.u32(0);
        o.u32(0); o.u32(0); o.u32(0x40000000u);
    }

    static void write_dinf(ByteBuf &o) {
        size_t dinf = o.begin_box("dinf");
        size_t dref = o.begin_fullbox("dref", 0, 0);
        o.u32(1);
        size_t url = o.begin_fullbox("url ", 0, 1); /* self-contained */
        o.end_box(url);
        o.end_box(dref);
        o.end_box(dinf);
    }

    void build_moov(ByteBuf &o) {
        uint64_t v_dur_90k = 0;
        for (auto &r : vsamps_) v_dur_90k += r.dur;
        uint64_t a_dur_sr = 0;
        for (auto &r : asamps_) a_dur_sr += r.dur;
        uint64_t v_ms = (v_dur_90k * 1000ull) / VIDEO_TS;
        uint64_t a_ms = audio_rate_ ? (a_dur_sr * 1000ull) / audio_rate_ : 0;
        uint64_t movie_ms = v_ms > a_ms ? v_ms : a_ms;
        bool has_audio = !asamps_.empty() && !asc_.empty();

        size_t moov = o.begin_box("moov");

        /* mvhd v1 */
        {
            size_t b = o.begin_fullbox("mvhd", 1, 0);
            o.u64(0); o.u64(0);
            o.u32(1000u);
            o.u64(movie_ms);
            o.u32(0x00010000u); o.u16(0x0100u); o.zeros(10);
            write_identity_matrix(o);
            o.zeros(24);
            o.u32(has_audio ? 3u : 2u);
            o.end_box(b);
        }

        /* Video track */
        if (!vsamps_.empty() && !sps_.empty() && !pps_.empty()) {
            size_t trak = o.begin_box("trak");
            {
                size_t b = o.begin_fullbox("tkhd", 1, 3);
                o.u64(0); o.u64(0);
                o.u32(1u); o.u32(0);
                o.u64(v_ms);
                o.zeros(8); o.u16(0); o.u16(0); o.u16(0); o.u16(0);
                write_identity_matrix(o);
                o.u32(width_ << 16);
                o.u32(height_ << 16);
                o.end_box(b);
            }
            size_t mdia = o.begin_box("mdia");
            {
                size_t b = o.begin_fullbox("mdhd", 1, 0);
                o.u64(0); o.u64(0);
                o.u32(VIDEO_TS);
                o.u64(v_dur_90k);
                o.u16(0x55C4u); o.u16(0);
                o.end_box(b);
            }
            {
                size_t b = o.begin_fullbox("hdlr", 0, 0);
                o.u32(0); o.tag("vide"); o.zeros(12);
                o.bytes("VideoHandler\0", 13);
                o.end_box(b);
            }
            size_t minf = o.begin_box("minf");
            {
                size_t b = o.begin_fullbox("vmhd", 0, 1);
                o.u16(0); o.zeros(6);
                o.end_box(b);
            }
            write_dinf(o);
            size_t stbl = o.begin_box("stbl");
            {
                size_t stsd = o.begin_fullbox("stsd", 0, 0);
                o.u32(1);
                size_t avc1 = o.begin_box("avc1");
                o.zeros(6); o.u16(1); o.zeros(16);
                o.u16((uint16_t)width_); o.u16((uint16_t)height_);
                o.u32(0x00480000u); o.u32(0x00480000u);
                o.u32(0); o.u16(1); o.zeros(32);
                o.u16(0x0018u); o.u16(0xFFFFu);
                size_t avcc = o.begin_box("avcC");
                o.u8(1);
                o.u8(sps_.size() > 1 ? sps_[1] : 0x42);
                o.u8(sps_.size() > 2 ? sps_[2] : 0xC0);
                o.u8(sps_.size() > 3 ? sps_[3] : 0x29);
                o.u8(0xFFu); /* 4-byte NAL length size */
                o.u8(0xE1u); /* 1 SPS */
                o.u16((uint16_t)sps_.size());
                o.bytes(sps_.data(), sps_.size());
                o.u8(1u);    /* 1 PPS */
                o.u16((uint16_t)pps_.size());
                o.bytes(pps_.data(), pps_.size());
                o.end_box(avcc);
                o.end_box(avc1);
                o.end_box(stsd);
            }
            write_common_stbl(o, vsamps_, true);
            o.end_box(stbl);
            o.end_box(minf);
            o.end_box(mdia);
            o.end_box(trak);
        }

        /* Audio track (AAC-LC) */
        if (has_audio) {
            size_t trak = o.begin_box("trak");
            {
                size_t b = o.begin_fullbox("tkhd", 1, 3);
                o.u64(0); o.u64(0);
                o.u32(2u); o.u32(0);
                o.u64(a_ms);
                o.zeros(8); o.u16(0); o.u16(0); o.u16(0x0100u); o.u16(0);
                write_identity_matrix(o);
                o.u32(0); o.u32(0);
                o.end_box(b);
            }
            size_t mdia = o.begin_box("mdia");
            {
                size_t b = o.begin_fullbox("mdhd", 1, 0);
                o.u64(0); o.u64(0);
                o.u32(audio_rate_);
                o.u64(a_dur_sr);
                o.u16(0x55C4u); o.u16(0);
                o.end_box(b);
            }
            {
                size_t b = o.begin_fullbox("hdlr", 0, 0);
                o.u32(0); o.tag("soun"); o.zeros(12);
                o.bytes("SoundHandler\0", 13);
                o.end_box(b);
            }
            size_t minf = o.begin_box("minf");
            {
                size_t b = o.begin_fullbox("smhd", 0, 0);
                o.u16(0); o.u16(0);
                o.end_box(b);
            }
            write_dinf(o);
            size_t stbl = o.begin_box("stbl");
            {
                size_t stsd = o.begin_fullbox("stsd", 0, 0);
                o.u32(1);
                size_t mp4a = o.begin_box("mp4a");
                o.zeros(6); o.u16(1); o.zeros(8);
                o.u16((uint16_t)audio_ch_); o.u16(16);
                o.u16(0); o.u16(0);
                o.u32(audio_rate_ << 16);
                /* esds */
                size_t esds = o.begin_fullbox("esds", 0, 0);
                uint8_t asc_n = (uint8_t)asc_.size();
                o.u8(0x03); o.u8((uint8_t)(23 + asc_n));
                o.u16(2); o.u8(0);
                o.u8(0x04); o.u8((uint8_t)(15 + asc_n));
                o.u8(0x40); /* MPEG-4 Audio */
                o.u8(0x15); /* AudioStream */
                o.u8(0); o.u8(0); o.u8(0);
                o.u32(192000u); o.u32(192000u);
                o.u8(0x05); o.u8(asc_n);
                o.bytes(asc_.data(), asc_n);
                o.u8(0x06); o.u8(1); o.u8(2);
                o.end_box(esds);
                o.end_box(mp4a);
                o.end_box(stsd);
            }
            write_common_stbl(o, asamps_, false);
            o.end_box(stbl);
            o.end_box(minf);
            o.end_box(mdia);
            o.end_box(trak);
        }

        o.end_box(moov);
    }
};

/* ===================================================== MP4 Demuxer */

struct DemuxSample {
    uint64_t offset;
    uint32_t size;
    uint64_t pts_us;
    uint32_t dur_us;
    bool     keyframe;
};

struct DemuxTrack {
    bool     valid = false;
    uint32_t timescale = 0;
    uint32_t width = 0, height = 0;
    uint32_t sample_rate = 0, channels = 0;
    uint8_t  nal_len_size = 4;
    std::vector<uint8_t> annexb_hdr; /* SPS + PPS in Annex-B format */
    std::vector<uint8_t> asc;        /* AAC AudioSpecificConfig */
    std::vector<DemuxSample> samples;
    uint64_t duration_us = 0;
};

class Demuxer {
public:
    HANDLE     fh_ = INVALID_HANDLE_VALUE;
    uint64_t   file_size_ = 0;
    DemuxTrack video;
    DemuxTrack audio;

    ~Demuxer() { close(); }

    void close() {
        if (fh_ != INVALID_HANDLE_VALUE) { CloseHandle(fh_); fh_ = INVALID_HANDLE_VALUE; }
        video = DemuxTrack();
        audio = DemuxTrack();
        file_size_ = 0;
        rbuf_off_ = 0;
        rbuf_len_ = 0;
    }

    bool open(const char *path) {
        close();
        fh_ = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (fh_ == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(fh_, &sz) || sz.QuadPart < 16) { close(); return false; }
        file_size_ = (uint64_t)sz.QuadPart;

        /* Scan top-level boxes for moov */
        uint64_t pos = 0;
        bool found_moov = false;
        while (pos <= file_size_ && file_size_ - pos >= 8) {
            uint8_t hdr[16];
            if (!read_at(pos, hdr, 8)) break;
            uint64_t bsz = r32(hdr);
            uint32_t typ = r32(hdr + 4);
            uint64_t hlen = 8;
            if (bsz == 1) {
                if (file_size_ - pos < 16 || !read_at(pos + 8, hdr + 8, 8)) break;
                bsz = r64(hdr + 8);
                hlen = 16;
            } else if (bsz == 0) {
                bsz = file_size_ - pos;
            }
            if (bsz < hlen || bsz > file_size_ - pos) break;
            if (typ == fourcc('m','o','o','v')) {
                if (bsz - hlen > (64ull << 20)) { close(); return false; }
                std::vector<uint8_t> moov((size_t)(bsz - hlen));
                if (!read_at(pos + hlen, moov.data(), moov.size())) { close(); return false; }
                parse_moov(moov.data(), moov.size());
                found_moov = true;
                break;
            }
            pos += bsz;
        }
        if (!found_moov || !video.valid) { close(); return false; }
        return true;
    }

    bool read_sample_raw(const DemuxSample &s, std::vector<uint8_t> &out) {
        if (fh_ == INVALID_HANDLE_VALUE || s.size > file_size_ || s.offset > file_size_ - s.size)
            return false;
        out.resize(s.size);
        return s.size == 0 || read_at(s.offset, out.data(), s.size);
    }

    /* Reads a video sample and converts AVCC length-prefixed NALs to Annex-B. */
    bool read_video_annexb(size_t idx, std::vector<uint8_t> &out, bool prepend_sps_pps) {
        if (idx >= video.samples.size()) return false;
        const DemuxSample &s = video.samples[idx];
        std::vector<uint8_t> raw;
        if (!read_sample_raw(s, raw)) return false;
        out.clear();
        if (prepend_sps_pps && !video.annexb_hdr.empty())
            out.insert(out.end(), video.annexb_hdr.begin(), video.annexb_hdr.end());
        size_t pos = 0, ls = video.nal_len_size ? video.nal_len_size : 4;
        static const uint8_t sc[4] = { 0, 0, 0, 1 };
        while (pos <= raw.size() && ls <= raw.size() - pos) {
            uint32_t nlen = 0;
            for (size_t k = 0; k < ls; k++) nlen = (nlen << 8) | raw[pos + k];
            pos += ls;
            if (nlen == 0 || nlen > raw.size() - pos) break;
            out.insert(out.end(), sc, sc + 4);
            out.insert(out.end(), raw.begin() + pos, raw.begin() + pos + nlen);
            pos += nlen;
        }
        return !out.empty();
    }

    uint64_t duration_us() const {
        return video.duration_us > audio.duration_us ? video.duration_us : audio.duration_us;
    }

    /* Finds the closest keyframe sample index at or before target_us. */
    size_t find_video_keyframe(uint64_t target_us) const {
        size_t best = 0;
        for (size_t i = 0; i < video.samples.size(); i++) {
            if (video.samples[i].pts_us > target_us) break;
            if (video.samples[i].keyframe) best = i;
        }
        return best;
    }

    size_t find_audio_sample(uint64_t target_us) const {
        size_t lo = 0, hi = audio.samples.size();
        while (lo < hi) {
            size_t mid = (lo + hi) >> 1;
            if (audio.samples[mid].pts_us < target_us) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }

private:
    static constexpr size_t RBUF_CAP = 262144u; /* 256 KB USB-friendly read-ahead cache */
    std::vector<uint8_t> rbuf_;
    uint64_t rbuf_off_ = 0;
    size_t   rbuf_len_ = 0;

    bool read_raw_at(uint64_t off, void *dst, size_t n) {
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)off;
        if (!SetFilePointerEx(fh_, li, NULL, FILE_BEGIN)) return false;
        uint8_t *b = (uint8_t *)dst;
        while (n > 0) {
            DWORD chunk = (n > (1u << 20)) ? (1u << 20) : (DWORD)n;
            DWORD rd = 0;
            if (!ReadFile(fh_, b, chunk, &rd, NULL) || rd == 0) return false;
            b += rd; n -= rd;
        }
        return true;
    }

    bool read_at(uint64_t off, void *dst, size_t n) {
        if (n == 0) return true;
        if (n > file_size_ || off > file_size_ - n) return false;
        /* Serve from 256 KB read-ahead cache when possible; bypass for huge reads (e.g. moov). */
        if (n >= RBUF_CAP) return read_raw_at(off, dst, n);
        if (off >= rbuf_off_ && (off - rbuf_off_) <= rbuf_len_ && n <= rbuf_len_ - (size_t)(off - rbuf_off_)) {
            memcpy(dst, rbuf_.data() + (size_t)(off - rbuf_off_), n);
            return true;
        }
        if (rbuf_.size() < RBUF_CAP) rbuf_.resize(RBUF_CAP);
        uint64_t avail = file_size_ - off;
        size_t to_read = (avail < (uint64_t)RBUF_CAP) ? (size_t)avail : RBUF_CAP;
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)off;
        if (!SetFilePointerEx(fh_, li, NULL, FILE_BEGIN)) return false;
        DWORD rd = 0;
        if (!ReadFile(fh_, rbuf_.data(), (DWORD)to_read, &rd, NULL) || rd < n) {
            rbuf_len_ = 0;
            return false;
        }
        rbuf_off_ = off;
        rbuf_len_ = rd;
        memcpy(dst, rbuf_.data(), n);
        return true;
    }

    struct RawStbl {
        uint32_t hdlr = 0;
        uint32_t timescale = 0;
        uint32_t width = 0, height = 0;
        uint32_t sample_rate = 0, channels = 0;
        uint8_t  nal_len_size = 4;
        bool     is_avc = false, is_aac = false;
        std::vector<uint8_t> annexb_hdr, asc;
        std::vector<std::pair<uint32_t, uint32_t>> stts;
        std::vector<std::pair<uint32_t, int32_t>> ctts;
        std::vector<uint32_t> stss;
        struct Stsc { uint32_t first, spc, sdi; };
        std::vector<Stsc> stsc;
        uint32_t stsz_const = 0, stsz_count = 0;
        std::vector<uint32_t> stsz;
        std::vector<uint64_t> chunks;
    };

    static void parse_avcc(const uint8_t *p, size_t n, RawStbl &t) {
        if (n < 7) return;
        t.nal_len_size = (uint8_t)((p[4] & 3u) + 1u);
        size_t pos = 5;
        static const uint8_t sc[4] = { 0, 0, 0, 1 };
        uint8_t nsps = p[pos++] & 0x1Fu;
        for (uint8_t i = 0; i < nsps && n - pos >= 2; i++) {
            uint16_t len = r16(p + pos); pos += 2;
            if (len > n - pos) return;
            t.annexb_hdr.insert(t.annexb_hdr.end(), sc, sc + 4);
            t.annexb_hdr.insert(t.annexb_hdr.end(), p + pos, p + pos + len);
            pos += len;
        }
        if (pos >= n) return;
        uint8_t npps = p[pos++];
        for (uint8_t i = 0; i < npps && n - pos >= 2; i++) {
            uint16_t len = r16(p + pos); pos += 2;
            if (len > n - pos) return;
            t.annexb_hdr.insert(t.annexb_hdr.end(), sc, sc + 4);
            t.annexb_hdr.insert(t.annexb_hdr.end(), p + pos, p + pos + len);
            pos += len;
        }
        t.is_avc = !t.annexb_hdr.empty();
    }

    static uint32_t read_mp4_desc_len(const uint8_t *p, size_t n, size_t &pos) {
        uint32_t len = 0;
        for (int i = 0; i < 4 && pos < n; i++) {
            uint8_t b = p[pos++];
            len = (len << 7) | (b & 0x7Fu);
            if (!(b & 0x80u)) break;
        }
        return len;
    }

    static void parse_esds(const uint8_t *p, size_t n, RawStbl &t) {
        if (n < 4) return;
        size_t pos = 4; /* fullbox ver/flags */
        while (pos <= n && n - pos >= 2) {
            uint8_t tag = p[pos++];
            uint32_t len = read_mp4_desc_len(p, n, pos);
            if (len > n - pos) break;
            if (tag == 0x03) { /* ES_DescrTag */
                if (len < 3) break;
                uint8_t fl = p[pos + 2];
                pos += 3;
                if (fl & 0x80u) { if (n - pos < 2) break; pos += 2; }
                if (fl & 0x40u) {
                    if (pos >= n) break;
                    size_t ulen = 1u + p[pos];
                    if (ulen > n - pos) break;
                    pos += ulen;
                }
                if (fl & 0x20u) { if (n - pos < 2) break; pos += 2; }
            } else if (tag == 0x04) { /* DecoderConfigDescrTag */
                if (len < 13) break;
                uint8_t oti = p[pos];
                pos += 13;
                if (oti == 0x40) t.is_aac = true;
            } else if (tag == 0x05) { /* DecSpecificInfoTag */
                if (len > 0 && len <= 16)
                    t.asc.assign(p + pos, p + pos + len);
                pos += len;
            } else {
                pos += len;
            }
        }
    }

    static void parse_stsd(const uint8_t *p, size_t n, RawStbl &t) {
        if (n < 8) return;
        uint32_t cnt = r32(p + 4);
        size_t pos = 8;
        for (uint32_t i = 0; i < cnt && pos <= n && n - pos >= 8; i++) {
            uint32_t esz = r32(p + pos);
            uint32_t etyp = r32(p + pos + 4);
            if (esz < 8 || esz > n - pos) break;
            const uint8_t *ep = p + pos;
            if ((etyp == fourcc('a','v','c','1') || etyp == fourcc('a','v','c','3')) && esz >= 86) {
                t.width  = r16(ep + 32);
                t.height = r16(ep + 34);
                size_t cp = 86;
                while (cp <= esz && esz - cp >= 8) {
                    uint32_t csz = r32(ep + cp), ctyp = r32(ep + cp + 4);
                    if (csz < 8 || csz > esz - cp) break;
                    if (ctyp == fourcc('a','v','c','C')) parse_avcc(ep + cp + 8, csz - 8, t);
                    cp += csz;
                }
            } else if (etyp == fourcc('m','p','4','a') && esz >= 36) {
                t.channels    = r16(ep + 24);
                t.sample_rate = r32(ep + 32) >> 16;
                size_t cp = 36;
                while (cp <= esz && esz - cp >= 8) {
                    uint32_t csz = r32(ep + cp), ctyp = r32(ep + cp + 4);
                    if (csz < 8 || csz > esz - cp) break;
                    if (ctyp == fourcc('e','s','d','s')) parse_esds(ep + cp + 8, csz - 8, t);
                    cp += csz;
                }
            }
            pos += esz;
        }
    }

    void parse_box_tree(const uint8_t *p, size_t n, RawStbl &t, int depth = 0) {
        if (depth > 16) return;
        size_t pos = 0;
        while (pos <= n && n - pos >= 8) {
            uint64_t bsz = r32(p + pos);
            uint32_t typ = r32(p + pos + 4);
            size_t hlen = 8;
            if (bsz == 1) {
                if (n - pos < 16) break;
                bsz = r64(p + pos + 8);
                hlen = 16;
            } else if (bsz == 0) {
                bsz = n - pos;
            }
            if (bsz < hlen || bsz > (uint64_t)(n - pos)) break;
            const uint8_t *body = p + pos + hlen;
            size_t blen = (size_t)(bsz - hlen);

            if (typ == fourcc('m','d','i','a') || typ == fourcc('m','i','n','f') ||
                typ == fourcc('s','t','b','l')) {
                parse_box_tree(body, blen, t, depth + 1);
            } else if (typ == fourcc('m','d','h','d') && blen >= 20) {
                uint8_t ver = body[0];
                if (ver == 0 && blen >= 20) t.timescale = r32(body + 12);
                else if (ver == 1 && blen >= 28) t.timescale = r32(body + 20);
            } else if (typ == fourcc('h','d','l','r') && blen >= 12) {
                t.hdlr = r32(body + 8);
            } else if (typ == fourcc('s','t','s','d')) {
                parse_stsd(body, blen, t);
            } else if (typ == fourcc('s','t','t','s') && blen >= 8) {
                uint32_t cnt = r32(body + 4);
                size_t max_cnt = (blen - 8) / 8;
                if (cnt > max_cnt) cnt = (uint32_t)max_cnt;
                t.stts.clear();
                t.stts.reserve(cnt);
                for (uint32_t i = 0; i < cnt; i++)
                    t.stts.push_back({ r32(body + 8 + (size_t)i * 8), r32(body + 12 + (size_t)i * 8) });
            } else if (typ == fourcc('c','t','t','s') && blen >= 8) {
                uint32_t cnt = r32(body + 4);
                size_t max_cnt = (blen - 8) / 8;
                if (cnt > max_cnt) cnt = (uint32_t)max_cnt;
                t.ctts.clear();
                t.ctts.reserve(cnt);
                for (uint32_t i = 0; i < cnt; i++)
                    t.ctts.push_back({ r32(body + 8 + (size_t)i * 8), (int32_t)r32(body + 12 + (size_t)i * 8) });
            } else if (typ == fourcc('s','t','s','s') && blen >= 8) {
                uint32_t cnt = r32(body + 4);
                size_t max_cnt = (blen - 8) / 4;
                if (cnt > max_cnt) cnt = (uint32_t)max_cnt;
                t.stss.clear();
                t.stss.reserve(cnt);
                for (uint32_t i = 0; i < cnt; i++)
                    t.stss.push_back(r32(body + 8 + (size_t)i * 4));
            } else if (typ == fourcc('s','t','s','c') && blen >= 8) {
                uint32_t cnt = r32(body + 4);
                size_t max_cnt = (blen - 8) / 12;
                if (cnt > max_cnt) cnt = (uint32_t)max_cnt;
                t.stsc.clear();
                t.stsc.reserve(cnt);
                for (uint32_t i = 0; i < cnt; i++) {
                    RawStbl::Stsc s;
                    s.first = r32(body + 8 + (size_t)i * 12);
                    s.spc   = r32(body + 12 + (size_t)i * 12);
                    s.sdi   = r32(body + 16 + (size_t)i * 12);
                    t.stsc.push_back(s);
                }
            } else if (typ == fourcc('s','t','s','z') && blen >= 12) {
                t.stsz_const = r32(body + 4);
                t.stsz_count = r32(body + 8);
                t.stsz.clear();
                if (t.stsz_const == 0) {
                    size_t max_cnt = (blen - 12) / 4;
                    uint32_t cnt = (t.stsz_count > max_cnt) ? (uint32_t)max_cnt : t.stsz_count;
                    t.stsz.reserve(cnt);
                    for (uint32_t i = 0; i < cnt; i++)
                        t.stsz.push_back(r32(body + 12 + (size_t)i * 4));
                    t.stsz_count = cnt;
                }
            } else if (typ == fourcc('s','t','c','o') && blen >= 8) {
                uint32_t cnt = r32(body + 4);
                size_t max_cnt = (blen - 8) / 4;
                if (cnt > max_cnt) cnt = (uint32_t)max_cnt;
                t.chunks.clear();
                t.chunks.reserve(cnt);
                for (uint32_t i = 0; i < cnt; i++)
                    t.chunks.push_back(r32(body + 8 + (size_t)i * 4));
            } else if (typ == fourcc('c','o','6','4') && blen >= 8) {
                uint32_t cnt = r32(body + 4);
                size_t max_cnt = (blen - 8) / 8;
                if (cnt > max_cnt) cnt = (uint32_t)max_cnt;
                t.chunks.clear();
                t.chunks.reserve(cnt);
                for (uint32_t i = 0; i < cnt; i++)
                    t.chunks.push_back(r64(body + 8 + (size_t)i * 8));
            }
            pos += (size_t)bsz;
        }
    }

    void finalize_track(const RawStbl &r, DemuxTrack &out, size_t &total_budget) const {
        if (!r.timescale || r.stsz_count == 0 || r.chunks.empty() || r.stsc.empty() || total_budget == 0) return;
        size_t ns = r.stsz_const ? (size_t)r.stsz_count : r.stsz.size();
        if (ns > total_budget) ns = total_budget;
        if (r.stsz_const > 0) {
            /* MEDIA-15: real AVC/AAC samples are >= 8 bytes; prevent 1-byte stsz_const amplification. */
            uint64_t eff_sz = r.stsz_const < 8u ? 8ull : (uint64_t)r.stsz_const;
            uint64_t max_by_file = file_size_ / eff_sz;
            if ((uint64_t)ns > max_by_file) ns = (size_t)max_by_file;
        }
        if (ns == 0) return;

        /* Find last stsc entry with spc > 0 for early exit */
        size_t last_nz_stsc = 0;
        bool any_nz = false;
        for (size_t k = 0; k < r.stsc.size(); k++) {
            if (r.stsc[k].spc > 0) { last_nz_stsc = k; any_nz = true; }
        }
        if (!any_nz) return;

        /* Cap ns by total chunk/stsc capacity in O(stsc.size()) before allocating out.samples */
        uint64_t chunk_cap = 0;
        size_t nchunks = r.chunks.size();
        size_t ci_cap = 0;
        size_t stsc_i = 0;
        while (ci_cap < nchunks && chunk_cap < (uint64_t)ns) {
            uint32_t chunk_1 = (uint32_t)(ci_cap + 1);
            while (stsc_i + 1 < r.stsc.size() && r.stsc[stsc_i + 1].first <= chunk_1)
                stsc_i++;
            uint32_t spc = r.stsc[stsc_i].spc;
            size_t end_chunk = nchunks;
            if (stsc_i + 1 < r.stsc.size() && r.stsc[stsc_i + 1].first > chunk_1) {
                size_t next_ci = (size_t)(r.stsc[stsc_i + 1].first - 1);
                if (next_ci < end_chunk) end_chunk = next_ci;
            }
            size_t run_chunks = end_chunk - ci_cap;
            if (spc > 0) {
                uint64_t max_add = (uint64_t)ns - chunk_cap;
                uint64_t run_samples = (run_chunks > max_add / spc) ? max_add : (uint64_t)run_chunks * (uint64_t)spc;
                chunk_cap += run_samples;
            } else if (stsc_i >= last_nz_stsc) {
                break;
            }
            ci_cap = end_chunk;
        }
        if (chunk_cap < (uint64_t)ns) ns = (size_t)chunk_cap;
        if (ns == 0) return;

        out.valid        = true;
        out.timescale    = r.timescale;
        out.width        = r.width;
        out.height       = r.height;
        out.sample_rate  = r.sample_rate;
        out.channels     = r.channels;
        out.nal_len_size = r.nal_len_size;
        out.annexb_hdr   = r.annexb_hdr;
        out.asc          = r.asc;
        out.samples.resize(ns);

        /* Assign sample sizes and file offsets via stsc + chunks in O(chunks + stsc) */
        size_t si = 0;
        size_t si_stsc = 0;
        for (size_t ci = 0; ci < r.chunks.size() && si < ns; ci++) {
            uint32_t chunk_1 = (uint32_t)(ci + 1);
            while (si_stsc + 1 < r.stsc.size() && r.stsc[si_stsc + 1].first <= chunk_1)
                si_stsc++;
            uint32_t spc = r.stsc[si_stsc].spc;
            if (spc == 0) {
                if (si_stsc >= last_nz_stsc) break;
                if (si_stsc + 1 < r.stsc.size() && r.stsc[si_stsc + 1].first > chunk_1)
                    ci = (size_t)(r.stsc[si_stsc + 1].first - 2);
                continue;
            }
            uint64_t off = r.chunks[ci];
            for (uint32_t j = 0; j < spc && si < ns; j++, si++) {
                uint32_t sz = r.stsz_const ? r.stsz_const : r.stsz[si];
                out.samples[si].offset   = off;
                out.samples[si].size     = sz;
                out.samples[si].keyframe = r.stss.empty();
                off += sz;
            }
        }
        out.samples.resize(si);
        if (out.samples.empty()) { out.valid = false; return; }
        total_budget = (si < total_budget) ? (total_budget - si) : 0;

        /* Mark keyframes from stss */
        for (uint32_t k1 : r.stss) {
            if (k1 >= 1 && (size_t)(k1 - 1) < out.samples.size())
                out.samples[k1 - 1].keyframe = true;
        }
        if (!out.samples.empty()) out.samples[0].keyframe = true;

        /* Assign timestamps from stts (+ optional ctts) */
        uint64_t dts = 0;
        size_t ti = 0;
        for (auto &run : r.stts) {
            if (ti >= out.samples.size()) break;
            for (uint32_t k = 0; k < run.first && ti < out.samples.size(); k++, ti++) {
                out.samples[ti].pts_us = (dts * 1000000ull) / r.timescale;
                out.samples[ti].dur_us = (uint32_t)(((uint64_t)run.second * 1000000ull) / r.timescale);
                dts += run.second;
            }
        }
        if (!r.ctts.empty()) {
            size_t ci = 0;
            for (auto &run : r.ctts) {
                if (ci >= out.samples.size()) break;
                for (uint32_t k = 0; k < run.first && ci < out.samples.size(); k++, ci++) {
                    int64_t add_us = ((int64_t)run.second * 1000000ll) / (int64_t)r.timescale;
                    int64_t p = (int64_t)out.samples[ci].pts_us + add_us;
                    out.samples[ci].pts_us = p > 0 ? (uint64_t)p : 0ull;
                }
            }
        }
        out.duration_us = (dts * 1000000ull) / r.timescale;
    }

    void parse_moov(const uint8_t *p, size_t n) {
        size_t pos = 0;
        /* MEDIA-15: shared total sample budget across video + audio (7M covers >24h @ 30fps + 48kHz AAC). */
        size_t total_budget = 7u * 1024u * 1024u;
        while (pos <= n && n - pos >= 8) {
            uint64_t bsz = r32(p + pos);
            uint32_t typ = r32(p + pos + 4);
            size_t hlen = 8;
            if (bsz == 1) {
                if (n - pos < 16) break;
                bsz = r64(p + pos + 8);
                hlen = 16;
            } else if (bsz == 0) {
                bsz = n - pos;
            }
            if (bsz < hlen || bsz > (uint64_t)(n - pos)) break;
            if (typ == fourcc('t','r','a','k')) {
                RawStbl r;
                parse_box_tree(p + pos + hlen, (size_t)(bsz - hlen), r, 0);
                if (r.hdlr == fourcc('v','i','d','e') && r.is_avc && !video.valid)
                    finalize_track(r, video, total_budget);
                else if (r.hdlr == fourcc('s','o','u','n') && r.is_aac && !r.asc.empty() && !audio.valid)
                    finalize_track(r, audio, total_budget);
            }
            pos += (size_t)bsz;
        }
    }
};

} /* namespace mp4 */
