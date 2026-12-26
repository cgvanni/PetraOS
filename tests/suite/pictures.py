"""Makes the pictures that the image viewer is checked with."""
import base64, struct, zlib


# ------------------------------------------------- pictures for images.exe

def _png(w, h, ctype, depth, rows, interlace=0, plte=None, trns=None):
    """A PNG file. rows[y][x] = tuple of samples as stored (palette index for
    colour type 3). The five row filters are used in turn; the data is split
    into two IDAT chunks."""
    ch = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    bpp = max(1, ch * depth // 8)

    def pack(pix):
        if depth == 8:
            return bytes(v for p in pix for v in p)
        if depth == 16:
            return b"".join(struct.pack(">H", v) for p in pix for v in p)
        out = bytearray((len(pix) * depth + 7) // 8)
        for i, p in enumerate(pix):
            out[(i * depth) >> 3] |= p[0] << (8 - depth - ((i * depth) & 7))
        return bytes(out)

    def paeth(a, b, c):
        p = a + b - c
        pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
        return a if pa <= pb and pa <= pc else b if pb <= pc else c

    def filtered(lines):
        out, prev = bytearray(), None
        for n, r in enumerate(lines):
            ft, pr = n % 5, prev if prev is not None else bytes(len(r))
            out.append(ft)
            for i in range(len(r)):
                a, b, c = (r[i - bpp] if i >= bpp else 0), pr[i], (pr[i - bpp] if i >= bpp else 0)
                out.append((r[i] - [0, a, b, (a + b) >> 1, paeth(a, b, c)][ft]) & 255)
            prev = r
        return bytes(out)

    if interlace:
        raw = b""
        for x0, y0, dx, dy in [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)]:
            lines = [pack(rows[y][x0::dx]) for y in range(y0, h, dy)]
            if lines and rows[0][x0::dx]:
                raw += filtered(lines)
    else:
        raw = filtered([pack(r) for r in rows])

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    z = zlib.compress(raw, 9)
    out = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, depth, ctype, 0, 0, interlace))
    if plte:
        out += chunk(b"PLTE", bytes(v for c in plte for v in c))
    if trns:
        out += chunk(b"tRNS", trns)
    return out + chunk(b"IDAT", z[:len(z) // 2]) + chunk(b"IDAT", z[len(z) // 2:]) + chunk(b"IEND", b"")


def _gif(w, h, pal, idx, trans):
    """A GIF89a file with one picture: pal = 2**n colours, idx = w*h palette indexes."""
    mc = max(2, (len(pal) - 1).bit_length())
    clear, eoi = 1 << mc, (1 << mc) + 1
    bits, nbits, data = 0, 0, bytearray()

    def emit(code, size):
        nonlocal bits, nbits
        bits |= code << nbits
        nbits += size
        while nbits >= 8:
            data.append(bits & 255)
            bits >>= 8
            nbits -= 8
    table, nxt, size, cur = {bytes([i]): i for i in range(clear)}, eoi + 1, mc + 1, b""
    emit(clear, size)
    for p in idx:
        k = cur + bytes([p])
        if k in table:
            cur = k
            continue
        emit(table[cur], size)
        if nxt > (1 << size) - 1 and size < 12:
            size += 1
        table[k] = nxt
        nxt += 1
        cur = bytes([p])
    emit(table[cur], size)
    if nxt > (1 << size) - 1 and size < 12:
        size += 1
    emit(eoi, size)
    if nbits:
        data.append(bits & 255)
    blocks = b"".join(bytes([len(data[i:i + 255])]) + data[i:i + 255] for i in range(0, len(data), 255)) + b"\0"
    return (b"GIF89a" + struct.pack("<HHBBB", w, h, 0x80 | (mc - 1), 0, 0) + bytes(v for c in pal for v in c) +
            b"\x21\xF9\x04\x01\0\0" + bytes([trans]) + b"\0" +
            b"\x2C" + struct.pack("<HHHHB", 0, 0, w, h, 0) + bytes([mc]) + blocks + b"\x3B")


# Two JPEG files of the same 32x24 picture, written by libjpeg: f.jpg is
# baseline with 2x2 colour subsampling, g.jpg progressive without subsampling.
# The pixel check sums below are those of apps/shared/imgjpeg.h, taken after its
# output was compared with libjpeg's on Windows (no channel differs by more
# than 2 of 255).
_JPEG_F = """
/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAUDBAQEAwUEBAQFBQUGBwwIBwcHBw8LCwkMEQ8SEhEPERETFhwXExQaFRERGCEYGh0dHx8fExciJCIeJBweHx7/
2wBDAQUFBQcGBw4ICA4eFBEUHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh7/wAARCAAYACADASIAAhEBAxEB/8QA
HwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkK
FhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXG
x8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQEBAQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAEC
AxEEBSExBhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOE
hYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0tba3uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwD5rsNC6fJ+
ld7YaF0+T9K7Sw0Hp8n6U6w0Hp8n6V9Jis7/ANU+vtfa/wDbtuX/AMCvfm8tjych4i9vbW1ji7DQunyfpXe2GhdPk/SuzsNB6fJ+lPsNB6fJ+lfN4rO/9U+v
tfa/9u25f/Ar35vLY/ach4i9vbW1ipYaD0+T9K7yw0Hp8n6UUV8nwfi6v+0a/wAv/tx/GWVY6t7uo6w0Hp8n6V3thoPT5P0oor5zg/F1f9o1/l/9uP2nK8dW
93U//9k="""
_JPEG_G = """
/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAUDBAQEAwUEBAQFBQUGBwwIBwcHBw8LCwkMEQ8SEhEPERETFhwXExQaFRERGCEYGh0dHx8fExciJCIeJBweHx7/
2wBDAQUFBQcGBw4ICA4eFBEUHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh4eHh7/wgARCAAYACADAREAAhEBAxEB/8QA
GAAAAwEBAAAAAAAAAAAAAAAAAQMFAgf/xAAYAQADAQEAAAAAAAAAAAAAAAAFBgcCA//aAAwDAQACEAMQAAAB5rrnedyBmzJfdyCdxMzZkvPBDU2ZU7iV53IG
bMt93If/xAAWEAADAAAAAAAAAAAAAAAAAAAAAgP/2gAIAQEAAQUCSAkBICQEgJASAkBICQEgJA//xAAWEQADAAAAAAAAAAAAAAAAAAAAAwT/2gAIAQMBAT8B
RQIoEUCKBFAigRQIoEUCKBFAig//xAAWEQADAAAAAAAAAAAAAAAAAAAAAgP/2gAIAQIBAT8Baw1hrDWGuNca41xrDWGsNY//xAAUEAEAAAAAAAAAAAAAAAAA
AAAw/9oACAEBAAY/Ak//xAAVEAEBAAAAAAAAAAAAAAAAAAAAYf/aAAgBAQABPyGSSSSaaaaaaab/2gAMAwEAAgADAAAAEBK96LYv/8QAFhEAAwAAAAAAAAAA
AAAAAAAAACEx/9oACAEDAQE/EJsmybJsmybJsmybJsmybP/EABcRAQEBAQAAAAAAAAAAAAAAAGEAECD/2gAIAQIBAT8Qfffmqeeee//EABYQAAMAAAAAAAAA
AAAAAAAAAAAxwf/aAAgBAQABPxBci5FyLkVIqRUipFSKkVIqT//Z"""
_JPEG_F_SUM, _JPEG_G_SUM, _JPEG_F_O6_SUM = "E9FBA470", "A0962BFB", "594B0F24"


def image_files():
    """The pictures of the test disk's folder \\img: name -> (file contents, the
    text `images --info` prints after the name; None for a file that is no picture)."""
    def info(fmt, w, h, bits, px):
        """px: the w*h pixels (r, g, b, a) a correct decoder produces."""
        s = 2166136261                          # FNV-1a over the bytes B, G, R, A of each pixel
        for r, g, b, a in px:
            for v in (b, g, r, a):
                s = ((s ^ v) * 16777619) & 0xFFFFFFFF
        return f"{fmt} {w}x{h}, {bits} bits{', transparency' if any(p[3] != 255 for p in px) else ''}, pixels {s:08X}"
    files = {}

    # a.png: 8-bit RGBA with every row filter
    w, h = 40, 30
    rows = [[((x * 6) & 255, (y * 8) & 255, (x * y) & 255, 255 if x < 20 else (y * 9) & 255) for x in range(w)] for y in range(h)]
    files["a.png"] = (_png(w, h, 6, 8, rows), info("PNG", w, h, 32, [p for r in rows for p in r]))

    # b.png: 16-bit RGB, interlaced; the viewer keeps the upper 8 bits
    w, h = 23, 19
    rows = [[((x * 2851 + y * 97) & 65535, (y * 3371 + x) & 65535, (x * y * 419) & 65535) for x in range(w)] for y in range(h)]
    files["b.png"] = (_png(w, h, 2, 16, rows, interlace=1),
                      info("PNG", w, h, 48, [(r >> 8, g >> 8, b >> 8, 255) for row in rows for r, g, b in row]))

    # c.png: 16 colours, 4 bits per pixel, the first 8 colours partly transparent
    w, h = 17, 9
    pal = [((i * 17) & 255, (255 - i * 13) & 255, (i * 37) & 255) for i in range(16)]
    trns = bytes((i * 36) & 255 for i in range(8))
    rows = [[((x + y * 3) & 15,) for x in range(w)] for y in range(h)]
    files["c.png"] = (_png(w, h, 3, 4, rows, plte=pal, trns=trns),
                      info("PNG", w, h, 4, [pal[i] + (trns[i] if i < 8 else 255,) for row in rows for (i,) in row]))

    # d.bmp: 24 bits, bottom row first, rows padded to 4 bytes
    w, h = 13, 7
    rows = [[((x * 19) & 255, (y * 36) & 255, (x * 7 + y * 11) & 255) for x in range(w)] for y in range(h)]
    body = b"".join(b"".join(bytes((b, g, r)) for r, g, b in row) + b"\0" * ((-3 * w) % 4) for row in reversed(rows))
    files["d.bmp"] = (b"BM" + struct.pack("<IHHI", 54 + len(body), 0, 0, 54) +
                      struct.pack("<IiiHHIIiiII", 40, w, h, 1, 24, 0, len(body), 2835, 2835, 0, 0) + body,
                      info("BMP", w, h, 24, [p + (255,) for row in rows for p in row]))

    # e.gif: 8 colours, colour 3 is transparent
    w, h = 20, 10
    pal = [((i * 36) & 255, (i * 73) & 255, (255 - i * 30) & 255) for i in range(8)]
    idx = [(x // 3 + y // 2) & 7 for y in range(h) for x in range(w)]
    files["e.gif"] = (_gif(w, h, pal, idx, 3), info("GIF", w, h, 8, [(0, 0, 0, 0) if i == 3 else pal[i] + (255,) for i in idx]))

    f_bytes = base64.b64decode(_JPEG_F)
    files["f.jpg"] = (f_bytes, f"JPEG 32x24, 24 bits, pixels {_JPEG_F_SUM}")
    # f_o6.jpg: f.jpg with an Exif APP1 orientation=6 (90-degree clockwise) tag; hash from 38fec32 decoder.
    exif_o6 = b"Exif\x00\x00II" + struct.pack("<HIHHHI", 42, 8, 1, 0x0112, 3, 1) + struct.pack("<II", 6, 0)
    files["f_o6.jpg"] = (f_bytes[:2] + b"\xFF\xE1" + struct.pack(">H", len(exif_o6) + 2) + exif_o6 + f_bytes[2:],
                         f"JPEG 24x32, 24 bits, pixels {_JPEG_F_O6_SUM}")
    files["g.jpg"] = (base64.b64decode(_JPEG_G), f"JPEG 32x24, 24 bits, pixels {_JPEG_G_SUM}")

    # h.ppm: binary PPM with a comment in the header
    w, h = 5, 4
    px = [((i * 50) & 255, (i * 90) & 255, (i * 130) & 255) for i in range(w * h)]
    files["h.ppm"] = (b"P6\n# test\n5 4\n255\n" + bytes(v for p in px for v in p), info("PPM", w, h, 24, [p + (255,) for p in px]))

    files["bad.png"] = (b"\x89PNG\r\n\x1a\n", None)      # the signature and nothing else
    return files
