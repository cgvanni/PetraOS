#!/usr/bin/env python3
"""Pre-render PetraOS UI and monospace fonts into kernel/gui/fontdata.h.

Uses FreeType 2 via Pillow (true 8-bit 256-level analytic anti-aliasing, no
legacy GDI+ 16-level quantization) and emits exact gamma-1.8 sRGB/linear LUTs
for perceptually smooth light-on-dark and dark-on-light text blending.

Source fonts: Inter (SIL OFL 1.1) and JetBrains Mono (SIL OFL 1.1) in local/fonts/.

Usage:
    python tools/mkfont.py [--out kernel/gui/fontdata.h] [--font-dir local/fonts] [--preview out.png]
"""
import argparse
import math
import os
import struct
import sys
from PIL import Image, ImageFont

SPECS = [
    ("font_mono",    "JetBrainsMono-Regular.ttf", 14, True,  19, 14),
    ("font_bold",    "JetBrainsMono-Bold.ttf",    14, True,  19, 14),
    ("font_large",   "JetBrainsMono-Regular.ttf", 24, True,  32, 24),
    ("font_ui",      "Inter-Regular.ttf",         14, False, 17, 14),
    ("font_ui_bold", "Inter-SemiBold.ttf",        14, False, 17, 14),
    ("font_ui_sm",   "Inter-Medium.ttf",          12, False, 15, 12),
    ("font_ui_lg",   "Inter-SemiBold.ttf",        22, False, 27, 21),
]

# Glyph index: 32..126 -> 0..94, 160..255 -> 95..190 (Latin-1).
CODES = list(range(32, 127)) + list(range(160, 256))

# High-value Unicode codepoints (cp >= 0x100), sorted ascending.
def _build_ext_codes(include_braille: bool):
    cps = set()
    # Latin Extended-A
    cps.update(range(0x0100, 0x0180))
    # Greek
    cps.update(range(0x0391, 0x03A2))
    cps.update(range(0x03A3, 0x03AA))
    cps.update(range(0x03B1, 0x03CA))
    # Cyrillic basic
    cps.add(0x0401)
    cps.update(range(0x0410, 0x0450))
    cps.add(0x0451)
    # General Punctuation
    cps.update(range(0x2010, 0x2028))
    cps.update(range(0x2030, 0x203B))
    # Superscripts/Subscripts & Currency
    cps.add(0x2070)
    cps.update(range(0x2074, 0x2080))
    cps.update(range(0x2080, 0x208F))
    cps.update([0x20A3, 0x20A4, 0x20A7, 0x20AC, 0x20B9, 0x20BD, 0x2116, 0x2122])
    # Arrows
    cps.update(range(0x2190, 0x219A))
    cps.update(range(0x21B0, 0x21B6))
    cps.update(range(0x21D0, 0x21D6))
    # Math Operators
    cps.update(range(0x2200, 0x2266))
    cps.add(0x22C5)
    # Technical keys
    cps.update([0x2302, 0x2318, 0x2325, 0x232B, 0x23CE, 0x23CF])
    # Box Drawing
    cps.update(range(0x2500, 0x2580))
    # Block Elements
    cps.update(range(0x2580, 0x25A0))
    # Geometric Shapes
    cps.update(range(0x25A0, 0x25D0))
    cps.add(0x25E6)
    # Misc Symbols & Dingbats + Replacement Character
    cps.update([0x2605, 0x2606, 0x2610, 0x2611, 0x2612, 0x2665, 0x2699, 0x26A0])
    cps.update(range(0x2713, 0x2719))
    cps.update([0x2764, 0x279C, 0x27A4, 0xFFFD])
    # Braille Patterns (on primary mono/bold/ui fonts)
    if include_braille:
        cps.update(range(0x2800, 0x2900))
    return sorted(cps)


EXT_CODES_BASE = _build_ext_codes(False)
EXT_CODES_BRAILLE = _build_ext_codes(True)
BRAILLE_FONTS = {"font_mono", "font_bold", "font_ui"}

# Text blending gamma (1.8 matches DirectWrite / CoreText perceptual weight on dark & light UIs).
TEXT_GAMMA = 1.8

_CMAP_CACHE = {}


def load_ttf_cmap(ttf_path: str) -> set:
    """Parse TrueType/OpenType 'cmap' table directly to return exact mapped codepoints (gid != 0)."""
    cached = _CMAP_CACHE.get(ttf_path)
    if cached is not None:
        return cached
    with open(ttf_path, "rb") as f:
        buf = f.read()
    if len(buf) < 12:
        _CMAP_CACHE[ttf_path] = set()
        return _CMAP_CACHE[ttf_path]
    num_tables = struct.unpack_from(">H", buf, 4)[0]
    cmap_off = None
    for i in range(num_tables):
        rec = 12 + i * 16
        if rec + 16 > len(buf):
            break
        tag = buf[rec:rec + 4]
        if tag == b"cmap":
            cmap_off = struct.unpack_from(">I", buf, rec + 8)[0]
            break
    if cmap_off is None or cmap_off + 4 > len(buf):
        _CMAP_CACHE[ttf_path] = set()
        return _CMAP_CACHE[ttf_path]

    num_sub = struct.unpack_from(">H", buf, cmap_off + 2)[0]
    subtables = []
    for i in range(num_sub):
        rec = cmap_off + 4 + i * 8
        if rec + 8 > len(buf):
            break
        plat, enc, rel = struct.unpack_from(">HHI", buf, rec)
        sub = cmap_off + rel
        if sub + 4 > len(buf):
            continue
        fmt = struct.unpack_from(">H", buf, sub)[0]
        if plat in (0, 3) and fmt in (4, 12):
            subtables.append((fmt, plat, enc, sub))

    # Prefer format 12 (full Unicode), else format 4 (BMP); union matching Windows/Unicode tables.
    cps = set()
    fmt12 = [s for s in subtables if s[0] == 12]
    fmt4 = [s for s in subtables if s[0] == 4]
    use = fmt12 if fmt12 else fmt4

    for fmt, _plat, _enc, sub in use:
        if fmt == 12 and sub + 16 <= len(buf):
            num_groups = struct.unpack_from(">I", buf, sub + 12)[0]
            g_off = sub + 16
            for gi in range(num_groups):
                pos = g_off + gi * 12
                if pos + 12 > len(buf):
                    break
                start_cp, end_cp, start_gid = struct.unpack_from(">III", buf, pos)
                if start_cp > 0x10FFFF:
                    continue
                if end_cp > 0x10FFFF:
                    end_cp = 0x10FFFF
                for cp in range(start_cp, end_cp + 1):
                    if start_gid + (cp - start_cp) != 0:
                        cps.add(cp)
        elif fmt == 4 and sub + 14 <= len(buf):
            seg_count_x2 = struct.unpack_from(">H", buf, sub + 6)[0]
            seg_count = seg_count_x2 // 2
            end_off = sub + 14
            start_off = end_off + seg_count_x2 + 2
            delta_off = start_off + seg_count_x2
            range_off = delta_off + seg_count_x2
            if range_off + seg_count_x2 > len(buf):
                continue
            for si in range(seg_count):
                end_cp = struct.unpack_from(">H", buf, end_off + si * 2)[0]
                start_cp = struct.unpack_from(">H", buf, start_off + si * 2)[0]
                id_delta = struct.unpack_from(">h", buf, delta_off + si * 2)[0]
                id_ro = struct.unpack_from(">H", buf, range_off + si * 2)[0]
                if start_cp == 0xFFFF and end_cp == 0xFFFF:
                    continue
                for cp in range(start_cp, end_cp + 1):
                    if id_ro == 0:
                        gid = (cp + id_delta) & 0xFFFF
                    else:
                        addr = range_off + si * 2 + id_ro + (cp - start_cp) * 2
                        if addr + 2 > len(buf):
                            continue
                        raw_gid = struct.unpack_from(">H", buf, addr)[0]
                        gid = ((raw_gid + id_delta) & 0xFFFF) if raw_gid != 0 else 0
                    if gid != 0:
                        cps.add(cp)

    _CMAP_CACHE[ttf_path] = cps
    return cps


def build_gamma_luts(gamma: float):
    s2l = [int(round(((i / 255.0) ** gamma) * 65535.0)) for i in range(256)]
    s2l[0] = 0
    s2l[255] = 65535
    inv = 1.0 / gamma
    l2s = [int(round(((i / 4095.0) ** inv) * 255.0)) for i in range(4096)]
    l2s[0] = 0
    l2s[4095] = 255
    return s2l, l2s


def render_font(ttf_path: str, px: int, mono: bool, height: int, ascent: int,
                fallback_paths: list, ext_codes: list):
    font = ImageFont.truetype(ttf_path, size=px)
    primary_cmap = load_ttf_cmap(ttf_path)
    fallbacks = []
    for fp in fallback_paths:
        if os.path.isfile(fp):
            fallbacks.append((ImageFont.truetype(fp, size=px), load_ttf_cmap(fp)))

    cell_adv = max(1, int(round(font.getlength("M"))))
    if mono:
        avg_adv = cell_adv
    else:
        avg_adv = max(1, int(round(font.getlength("abcdefghijklmnopqrstuvwxyz") / 26.0)))

    advs = {}
    max_dig = 0
    for c in CODES:
        if mono:
            a = cell_adv
        else:
            a = max(2, int(round(font.getlength(chr(c)))))
        advs[c] = a
        if not mono and 48 <= c <= 57 and a > max_dig:
            max_dig = a

    data = bytearray()
    glyphs = []
    ext_glyphs = []
    uniq_levels = set()

    for c in CODES:
        ch = chr(c)
        orig_adv = advs[c]
        use_adv = orig_adv
        dx_nudge = 0
        if not mono and 48 <= c <= 57 and max_dig > orig_adv:
            use_adv = max_dig
            dx_nudge = (max_dig - orig_adv) // 2

        mask, offset = font.getmask2(ch, mode="L", anchor="ls")
        mw, mh = mask.size
        ox, oy = offset

        if mw == 0 or mh == 0:
            glyphs.append((0, 0, 0, 0, use_adv, len(data)))
            continue

        raw = bytes(mask)
        # Tight bounding box around any non-zero alpha pixel (no > 8 clipping).
        x0, y0, x1, y1 = mw, mh, -1, -1
        for y in range(mh):
            row = y * mw
            for x in range(mw):
                v = raw[row + x]
                if v > 0:
                    if x < x0: x0 = x
                    if x > x1: x1 = x
                    if y < y0: y0 = y
                    if y > y1: y1 = y

        if x1 < 0:
            glyphs.append((0, 0, 0, 0, use_adv, len(data)))
            continue

        w = x1 - x0 + 1
        h = y1 - y0 + 1
        dx = ox + x0 + dx_nudge
        dy = ascent + oy + y0
        if w > 127 or h > 127 or dx < -128 or dx > 127 or dy < -128 or dy > 127:
            raise ValueError(f"glyph U+{c:04X} out of i8/u8 bounds: w={w} h={h} dx={dx} dy={dy}")

        glyphs.append((w, h, dx, dy, use_adv, len(data)))
        for y in range(y0, y1 + 1):
            row = y * mw
            for x in range(x0, x1 + 1):
                v = raw[row + x]
                data.append(v)
                uniq_levels.add(v)

    ext_primary = 0
    ext_fallback = 0
    for c in ext_codes:
        src_font = None
        if c in primary_cmap:
            src_font = font
            ext_primary += 1
        else:
            for fb_font, fb_cmap in fallbacks:
                if c in fb_cmap:
                    src_font = fb_font
                    ext_fallback += 1
                    break
        if src_font is None:
            continue

        ch = chr(c)
        if mono:
            use_adv = min(255, max(1, cell_adv))
        else:
            use_adv = min(255, max(2, int(round(src_font.getlength(ch)))))

        mask, offset = src_font.getmask2(ch, mode="L", anchor="ls")
        mw, mh = mask.size
        ox, oy = offset

        if mw == 0 or mh == 0:
            ext_glyphs.append((c, 0, 0, 0, 0, use_adv, len(data)))
            continue

        raw = bytes(mask)
        x0, y0, x1, y1 = mw, mh, -1, -1
        for y in range(mh):
            row = y * mw
            for x in range(mw):
                v = raw[row + x]
                if v > 0:
                    if x < x0: x0 = x
                    if x > x1: x1 = x
                    if y < y0: y0 = y
                    if y > y1: y1 = y

        if x1 < 0:
            ext_glyphs.append((c, 0, 0, 0, 0, use_adv, len(data)))
            continue

        w = x1 - x0 + 1
        h = y1 - y0 + 1
        if w > 127 or h > 127:
            continue
        dx = max(-128, min(127, ox + x0))
        dy = max(-128, min(127, ascent + oy + y0))

        ext_glyphs.append((c, w, h, dx, dy, use_adv, len(data)))
        for y in range(y0, y1 + 1):
            row = y * mw
            for x in range(x0, x1 + 1):
                v = raw[row + x]
                data.append(v)
                uniq_levels.add(v)

    return {
        "height": height,
        "ascent": ascent,
        "avg_adv": avg_adv,
        "glyphs": glyphs,
        "ext_glyphs": ext_glyphs,
        "data": data,
        "levels": len(uniq_levels),
        "ext_primary": ext_primary,
        "ext_fallback": ext_fallback,
    }


def draw_preview(rendered: dict, s2l, l2s, out_path: str):
    w, h = 820, 240
    img = Image.new("RGB", (w, h), (30, 30, 46))
    px = img.load()

    def mix_gamma(fg, bg, a):
        if a == 255:
            return fg
        if a == 0:
            return bg
        ia = 255 - a
        r = l2s[((s2l[fg[0]] * a + s2l[bg[0]] * ia + 127) // 255) >> 4]
        g = l2s[((s2l[fg[1]] * a + s2l[bg[1]] * ia + 127) // 255) >> 4]
        b = l2s[((s2l[fg[2]] * a + s2l[bg[2]] * ia + 127) // 255) >> 4]
        return (r, g, b)

    def draw_str(x, y, fname, text, color):
        f = rendered[fname]
        glist = f["glyphs"]
        gext = {cp: (gw, gh, dx, dy, adv, off) for (cp, gw, gh, dx, dy, adv, off) in f["ext_glyphs"]}
        gdata = f["data"]
        for ch in text:
            o = ord(ch)
            if 32 <= o < 127:
                gw, gh, dx, dy, adv, off = glist[o - 32]
            elif 160 <= o <= 255:
                gw, gh, dx, dy, adv, off = glist[o - 65]
            elif o in gext:
                gw, gh, dx, dy, adv, off = gext[o]
            elif 0xFFFD in gext:
                gw, gh, dx, dy, adv, off = gext[0xFFFD]
            else:
                gw, gh, dx, dy, adv, off = glist[ord("?") - 32]
            for gy in range(gh):
                py = y + dy + gy
                if py < 0 or py >= h:
                    continue
                for gx in range(gw):
                    px_x = x + dx + gx
                    if px_x < 0 or px_x >= w:
                        continue
                    a = gdata[off + gy * gw + gx]
                    if a:
                        px[px_x, py] = mix_gamma(color, px[px_x, py], a)
            x += adv

    c_text = (205, 214, 244)
    c_sub  = (166, 173, 200)
    draw_str(16, 14,  "font_ui_lg",   "PetraOS Desktop - Inter SemiBold 22px Heading", c_text)
    draw_str(16, 54,  "font_ui_bold", "Applications   Terminal   Resource Monitor   Settings   21:18:05", c_text)
    draw_str(16, 82,  "font_ui",      "Inter Regular 14px: The quick brown fox jumps over the lazy dog 0123456789", c_text)
    draw_str(16, 108, "font_ui_sm",   "Inter Medium 12px: 12 CPUs (AVX2) | Radeon RX 6900 XT | 716 MB / 31.5 GB", c_sub)
    draw_str(16, 134, "font_mono",    "JetBrains Mono 14px: C:\\> {}[]()<>|/\\ iIl1 oO0 0x00001400  612 MB  65 MB", c_text)
    draw_str(16, 162, "font_bold",    "JetBrains Mono Bold 14px: GPU VRAM 246 MB / 15.9 GB (15.7 GB free) 100%", c_text)
    draw_str(16, 192, "font_large",   "0123456789  24px Clock & Counters", c_text)
    img.save(out_path)


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(root, "kernel", "gui", "fontdata.h"))
    ap.add_argument("--font-dir", default=os.path.join(root, "local", "fonts"))
    ap.add_argument("--preview", default="")
    args = ap.parse_args()

    s2l, l2s = build_gamma_luts(TEXT_GAMMA)
    lines = [
        "/* Generated by tools/mkfont.py from Inter & JetBrains Mono (SIL OFL 1.1) via FreeType 2 -- do not edit. */",
        "",
        "/* Gamma-1.8 sRGB <-> linear LUTs for perceptually smooth text alpha blending. */",
        "static const u16 s_text_srgb_to_lin[256] = {",
    ]
    for i in range(0, 256, 16):
        lines.append(",".join(str(v) for v in s2l[i:i + 16]) + ",")
    lines.append("};")
    lines.append("static const u8 s_text_lin_to_srgb[4096] = {")
    for i in range(0, 4096, 32):
        lines.append(",".join(str(v) for v in l2s[i:i + 32]) + ",")
    lines.append("};")

    fb_mono = [
        os.path.join(root, "third_party", "dejavu-fonts", "ttf", "DejaVuSansMono.ttf"),
        os.path.join(root, "third_party", "dejavu-fonts", "ttf", "DejaVuSans.ttf"),
        os.path.join(root, "third_party", "noto-symbols2", "NotoSansSymbols2-Regular.ttf"),
    ]
    fb_prop = [
        os.path.join(root, "third_party", "dejavu-fonts", "ttf", "DejaVuSans.ttf"),
        os.path.join(root, "third_party", "noto-symbols2", "NotoSansSymbols2-Regular.ttf"),
    ]

    rendered = {}
    for name, fname, px, mono, height, ascent in SPECS:
        ttf = os.path.join(args.font_dir, fname)
        if not os.path.isfile(ttf):
            sys.exit(f"missing font file: {ttf}")
        ext_codes = EXT_CODES_BRAILLE if name in BRAILLE_FONTS else EXT_CODES_BASE
        info = render_font(ttf, px, mono, height, ascent, fb_mono if mono else fb_prop, ext_codes)
        rendered[name] = info
        gdata = info["data"]
        glist = info["glyphs"]
        elist = info["ext_glyphs"]

        lines.append(f"static const u8 {name}_data[{len(gdata)}] = {{")
        for i in range(0, len(gdata), 32):
            lines.append(",".join(str(b) for b in gdata[i:i + 32]) + ",")
        lines.append("};")
        lines.append(f"static const Glyph {name}_glyphs[{len(glist)}] = {{")
        for i in range(0, len(glist), 8):
            chunk = glist[i:i + 8]
            lines.append(",".join(f"{{{w},{h},{dx},{dy},{adv},{off}}}" for (w, h, dx, dy, adv, off) in chunk) + ",")
        lines.append("};")
        lines.append(f"static const ExtGlyph {name}_ext[{len(elist)}] = {{")
        for i in range(0, len(elist), 6):
            chunk = elist[i:i + 6]
            lines.append(",".join(f"{{0x{cp:X}u,{{{w},{h},{dx},{dy},{adv},{off}}}}}" for (cp, w, h, dx, dy, adv, off) in chunk) + ",")
        lines.append("};")
        lines.append(
            f"const Font {name} = {{ {height}, {ascent}, {info['avg_adv']}, "
            f"{name}_glyphs, {name}_data, {name}_ext, {len(elist)}u }};"
        )
        print(
            f"{name}: {fname} {px}px, adv={info['avg_adv']} h={height} asc={ascent}, "
            f"{len(gdata)} bytes, ext={len(elist)} (pri={info['ext_primary']}, fb={info['ext_fallback']}), "
            f"{info['levels']} gray levels"
        )

    with open(args.out, "w", encoding="ascii", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print(f"wrote {args.out}")

    if args.preview:
        draw_preview(rendered, s2l, l2s, args.preview)
        print(f"wrote preview {args.preview}")


if __name__ == "__main__":
    main()
