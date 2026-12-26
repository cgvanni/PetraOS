"""Makes the NTFS image of drive W: and the contents of its files."""
import hashlib, random, struct


NTFS_HELLO_TEXT = b"Hello from read-only NTFS W!\r\n"
NTFS_SCRIPT_TEXT = b"# NTFS batch test\r\nREM read-only script check\r\n@echo ntfs_script_ok\r\nver\r\n"
NTFS_FRAG_HEAD = b"NTFS_FRAG_HEAD\r\n"
NTFS_FRAG_TAIL = b"NTFS_FRAG_TAIL_OK\r\n"
# W:\big.bin: pseudo-random bytes in 4 runs of 4 KB clusters (count, LCN or None
# = sparse), out of order on the disk; the last 5000 bytes lie beyond
# ValidDataLength (they read as zeros although the clusters hold other bytes).
NTFS_BIG_SIZE = 24 * 2**20 + 12345
NTFS_BIG_INIT = NTFS_BIG_SIZE - 5000
NTFS_BIG_RUNS = [(1500, 3000), (16, None), (2000, 200), (2632, 5000)]
NTFS_WOF_XPRESS_SIZE = 10000
NTFS_WOF_LZX_SIZE = 36000


class _WofBitWriter:
    """16-bit little-endian MSB-first bitstream writer for MS-XCA and WOF LZX."""
    def __init__(self):
        self.out = bytearray()
        self.word = 0
        self.nbits = 0

    def put(self, val, n):
        for i in range(n - 1, -1, -1):
            self.word = (self.word << 1) | ((val >> i) & 1)
            self.nbits += 1
            if self.nbits == 16:
                self.out += struct.pack("<H", self.word)
                self.word = 0
                self.nbits = 0

    def flush_word(self):
        if self.nbits > 0:
            self.word <<= (16 - self.nbits)
            self.out += struct.pack("<H", self.word)
            self.word = 0
            self.nbits = 0

    def finish(self):
        self.flush_word()
        return bytes(self.out)


def _wof_encode_xpress4k_chunk(data):
    """Encode a <= 4096 byte chunk with valid MS-XCA XPRESS Huffman (9-bit uniform tree)."""
    # 512 symbols all with code length 9 (Kraft sum = 512 * 2^-9 = 1.0): code(s) == s.
    hdr = bytes([0x99] * 256)
    bw = _WofBitWriter()
    i, n = 0, len(data)
    while i < n:
        # Emit a real LZ77 match when an earlier identical run of 4..16 bytes is nearby.
        best_off, best_len = 0, 0
        if i >= 4:
            lo = max(0, i - 128)
            for p in range(i - 1, lo - 1, -1):
                if data[p] == data[i] and data[p:p + 4] == data[i:i + 4]:
                    ml = 4
                    lim = min(17, n - i)
                    while ml < lim and data[p + ml] == data[i + ml]:
                        ml += 1
                    if ml > best_len:
                        best_off, best_len = i - p, ml
                        if ml == 17:
                            break
        if best_len >= 4:
            obits = best_off.bit_length() - 1
            extra = best_off - (1 << obits)
            sym = 256 + (obits << 4) + (best_len - 3)
            bw.put(sym, 9)
            if obits:
                bw.put(extra, obits)
            i += best_len
        else:
            bw.put(data[i], 9)
            i += 1
    bw.put(256, 9)                              # end-of-chunk symbol
    comp = hdr + bw.finish()
    return comp if len(comp) < len(data) else bytes(data)


def _wof_encode_lzx_mixed_chunk(data):
    """Encode a 32768-byte chunk as a 2-block WOF LZX stream:
    block 0 (30720 bytes) verbatim Huffman + LZ77, block 1 (2048 bytes) uncompressed (btype=3)."""
    assert len(data) == 32768
    b0_len = 30720
    bw = _WofBitWriter()
    bw.put(1, 3)                                # btype = 1 (verbatim)
    bw.put(0, 1)                                # is_def = 0
    bw.put(b0_len, 16)                          # explicit 16-bit block size
    # Pretree: sym 0 -> len 1 (code 0: delta 0), sym 8 -> len 1 (code 1: delta 8 => len 9).
    def write_pretree():
        for s in range(20):
            bw.put(1 if s in (0, 8) else 0, 4)

    write_pretree()
    for _ in range(256):                        # main_lens[0..255] = 9
        bw.put(1, 1)
    write_pretree()
    for _ in range(240):                        # main_lens[256..495] = 9
        bw.put(1, 1)
    write_pretree()
    for _ in range(249):                        # len_lens[0..248] = 0 (no matches >= 9)
        bw.put(0, 1)

    i = 0
    r0 = 1
    while i < b0_len:
        if i >= r0 and i + 5 <= b0_len and data[i:i + 5] == data[i - r0:i - r0 + 5]:
            bw.put(256 + (0 << 3) + (5 - 2), 9)
            i += 5
            continue
        matched = False
        for off in (16, 32, 64):
            if i >= off and i + 8 <= b0_len and data[i:i + 8] == data[i - off:i - off + 8]:
                fmt = off + 2
                pos_base = (0, 1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128)
                extra_bits = (0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6)
                pslot = 3
                while pslot + 1 < len(pos_base) and pos_base[pslot + 1] <= fmt:
                    pslot += 1
                bw.put(256 + (pslot << 3) + (8 - 2), 9)
                eb = extra_bits[pslot]
                if eb:
                    bw.put(fmt - pos_base[pslot], eb)
                r0 = off
                i += 8
                matched = True
                break
        if not matched:
            bw.put(data[i], 9)
            i += 1

    # Block 1: uncompressed block (btype=3) for the remaining 2048 bytes.
    b1 = data[b0_len:]
    bw.put(3, 3)                                # btype = 3 (uncompressed)
    bw.put(0, 1)                                # is_def = 0
    bw.put(len(b1), 16)
    # Per MS-LZX: align to next 16-bit word boundary (consuming 1..16 bits).
    if bw.nbits == 0:
        bw.put(0, 16)
    else:
        bw.flush_word()
    out = bytearray(bw.out)
    out += struct.pack("<III", 1, 1, 1)         # r0, r1, r2
    out += b1
    return bytes(out)


def _wof_reparse_attr(alg):
    """Build a resident NTFS $REPARSE_POINT (0xC0) attribute for WOF file provider v1."""
    val = struct.pack("<IHHIIII", 0x80000017, 16, 0, 1, 2, 1, alg)
    return _ntfs_attr_res(0xC0, "", val)


def _wof_build_stream(chunks):
    """Assemble WofCompressedData: (nchunks-1) u32 end-offsets followed by chunk blobs."""
    n = len(chunks)
    offs = []
    pos = 0
    for c in chunks[:-1]:
        pos += len(c)
        offs.append(pos)
    tbl = struct.pack(f"<{len(offs)}I", *offs) if offs else b""
    return tbl + b"".join(chunks)


def ntfs_wof_xpress_content():
    """Expected 10000-byte payload of W:\\wof_xpress.bin (3 chunks: 2 compressed + 1 raw)."""
    p0 = (b"PetraOS WOF XPRESS4K test chunk0! " * 128)[:4096]
    p1 = (b"CompactOS read-only NTFS verify-- " * 128)[:4096]
    p2 = random.Random(20261219).randbytes(NTFS_WOF_XPRESS_SIZE - 8192)
    return p0 + p1 + p2


def ntfs_wof_lzx_content():
    """Expected 36000-byte payload of W:\\wof_lzx.bin (2 chunks: verbatim LZX + uncompressed LZX)."""
    pat = b"PetraOS-LZX-WOF-block-0123456789" * 2
    p0 = (pat * (32768 // len(pat)))[:32768]
    p1 = random.Random(20261220).randbytes(NTFS_WOF_LZX_SIZE - 32768)
    return p0 + p1


def _ntfs_encode_runs(runs):
    """Encode a list of (cluster_count, lcn_or_None) runs for NTFS $DATA."""
    out = bytearray()
    prev_lcn = 0
    for rlen, lcn in runs:
        ln = 1
        while rlen >= (1 << (ln * 8)):
            ln += 1
        lb = rlen.to_bytes(ln, "little", signed=False)
        if lcn is None:
            ob = b""
        else:
            delta = lcn - prev_lcn
            prev_lcn = lcn
            on = 1
            while not (-(1 << (on * 8 - 1)) <= delta < (1 << (on * 8 - 1))):
                on += 1
            ob = delta.to_bytes(on, "little", signed=True)
        out.append((len(ob) << 4) | len(lb))
        out += lb + ob
    out.append(0)
    return bytes(out)


def _ntfs_attr_res(atype, name, value):
    nb = name.encode("utf-16le")
    voff = (24 + len(nb) + 7) & ~7
    alen = (voff + len(value) + 7) & ~7
    buf = bytearray(alen)
    struct.pack_into("<IIBBHHHIH", buf, 0, atype, alen, 0, len(name), 24, 0, 0, len(value), voff)
    buf[24:24 + len(nb)] = nb
    buf[voff:voff + len(value)] = value
    return bytes(buf)


def _ntfs_attr_nonres(atype, name, runs_bytes, alloc_sz, data_sz, init_sz, highest_vcn):
    nb = name.encode("utf-16le")
    roff = (64 + len(nb) + 7) & ~7
    alen = (roff + len(runs_bytes) + 7) & ~7
    buf = bytearray(alen)
    struct.pack_into("<IIBBHHHQQH6xQQQ", buf, 0,
                     atype, alen, 1, len(name), 64, 0, 0,
                     0, highest_vcn, roff, alloc_sz, data_sz, init_sz)
    buf[64:64 + len(nb)] = nb
    buf[roff:roff + len(runs_bytes)] = runs_bytes
    return bytes(buf)


def _ntfs_index_entry(mref, parent, name, is_dir, size, sub_vcn=None):
    wn = name.encode("utf-16le")
    fn = bytearray(66 + len(wn))
    struct.pack_into("<Q", fn, 0, parent)
    alloc = 0 if is_dir else ((size + 4095) // 4096) * 4096
    struct.pack_into("<QQI", fn, 40, alloc, 0 if is_dir else size, 0x10000000 if is_dir else 0x20)
    fn[64] = len(name)
    fn[65] = 3                              # Win32 + DOS namespace
    fn[66:] = wn
    elen = (16 + len(fn) + 7) & ~7
    eflg = 0
    if sub_vcn is not None:
        elen += 8
        eflg = 1                            # INDEX_ENTRY_NODE
    ent = bytearray(elen)
    struct.pack_into("<QHHI", ent, 0, mref, elen, len(fn), eflg)
    ent[16:16 + len(fn)] = fn
    if sub_vcn is not None:
        struct.pack_into("<Q", ent, elen - 8, sub_vcn)
    return bytes(ent)


def _ntfs_index_end(sub_vcn=None):
    if sub_vcn is not None:
        return struct.pack("<QHHIQ", 0, 24, 0, 3, sub_vcn)  # INDEX_ENTRY_NODE | INDEX_ENTRY_END
    return struct.pack("<QHHI", 0, 16, 0, 2)                # INDEX_ENTRY_END


def _ntfs_index_root(entries, end_sub_vcn=None):
    """Build a resident $INDEX_ROOT (0x90, "$I30") attribute.
    Each element of `entries` is (mref, parent, name, is_dir, size[, sub_vcn])."""
    blob = bytearray()
    has_child = end_sub_vcn is not None
    for item in entries:
        sub = item[5] if len(item) > 5 else None
        if sub is not None:
            has_child = True
        blob += _ntfs_index_entry(item[0], item[1], item[2], item[3], item[4], sub)
    blob += _ntfs_index_end(end_sub_vcn)
    node_hdr = struct.pack("<IIII", 16, 16 + len(blob), 16 + len(blob), 1 if has_child else 0)
    root_hdr = struct.pack("<IIIB3x", 0x30, 1, 4096, 1)
    return _ntfs_attr_res(0x90, "$I30", root_hdr + node_hdr + bytes(blob))


def _ntfs_indx_block(vcn, entries, end_sub_vcn=None):
    """Build one 4096-byte INDX allocation block with USA fixups."""
    blk = bytearray(4096)
    blk[0:4] = b"INDX"
    struct.pack_into("<HHQQ", blk, 4, 40, 9, 0, vcn)        # usa_off=40, usa_cnt=9 (1 seq + 8 sectors)
    blob = bytearray()
    has_child = end_sub_vcn is not None
    for item in entries:
        sub = item[5] if len(item) > 5 else None
        if sub is not None:
            has_child = True
        blob += _ntfs_index_entry(item[0], item[1], item[2], item[3], item[4], sub)
    blob += _ntfs_index_end(end_sub_vcn)
    # Entries start at byte 64 (node-relative offset 40), past USA bytes 40..57.
    struct.pack_into("<IIII", blk, 24, 40, 40 + len(blob), 4096 - 24, 1 if has_child else 0)
    blk[64:64 + len(blob)] = blob
    seq = 1
    struct.pack_into("<H", blk, 40, seq)
    for i in range(8):
        tail = (i + 1) * 512 - 2
        orig = struct.unpack_from("<H", blk, tail)[0]
        struct.pack_into("<H", blk, 40 + 2 + i * 2, orig)
        struct.pack_into("<H", blk, tail, seq)
    return bytes(blk)


def _ntfs_mft_record(flags, attrs):
    rec = bytearray(1024)
    rec[0:4] = b"FILE"
    struct.pack_into("<HH", rec, 4, 48, 3)      # usa_off=48, usa_cnt=3 (1 seq + 2 sectors)
    struct.pack_into("<HH", rec, 20, 56, flags) # first_attr_off=56, flags (1=file, 3=dir)
    off = 56
    for a in attrs:
        rec[off:off + len(a)] = a
        off += len(a)
    struct.pack_into("<I", rec, off, 0xFFFFFFFF)
    off += 4
    struct.pack_into("<II", rec, 24, off, 1024)
    # Apply Update Sequence Array (USA) fixups across both 512-byte sectors.
    seq = 1
    struct.pack_into("<H", rec, 48, seq)
    for i in range(2):
        tail = (i + 1) * 512 - 2
        orig = struct.unpack_from("<H", rec, tail)[0]
        struct.pack_into("<H", rec, 48 + 2 + i * 2, orig)
        struct.pack_into("<H", rec, tail, seq)
    return bytes(rec)


def ntfs_big_raw():
    """The bytes stored in the clusters of W:\\big.bin, in file order."""
    nclus = sum(n for n, _ in NTFS_BIG_RUNS)
    return random.Random(20261215).randbytes(nclus * 4096)


def ntfs_big_content(raw):
    """What reading W:\\big.bin must return: sparse clusters and the bytes
    beyond ValidDataLength read as zeros."""
    data = bytearray(raw[:NTFS_BIG_SIZE])
    vcn = 0
    for n, lcn in NTFS_BIG_RUNS:
        if lcn is None:
            data[vcn * 4096:(vcn + n) * 4096] = bytes(n * 4096)
        vcn += n
    data[NTFS_BIG_INIT:] = bytes(NTFS_BIG_SIZE - NTFS_BIG_INIT)
    return bytes(data)


def make_ntfs_image(path, big_raw):
    """Create a synthetic 32 MB NTFS image for read-only W: verification.
    Returns the SHA-256 hex digest of the freshly written image."""
    clus = 4096
    nclus = 8192                                # 32 MB total
    img = bytearray(nclus * clus)

    # Boot sector (whole-disk NTFS volume)
    img[3:11] = b"NTFS    "
    struct.pack_into("<HB", img, 11, 512, 8)    # 512 B/sec, 8 sec/clus (4096 B)
    struct.pack_into("<QQ", img, 40, nclus * 8, 4)  # total_sectors, mft_lcn=4
    struct.pack_into("<b3xb", img, 64, -10, 1)  # mft_rec_size=1024, indx_rec_size=4096
    struct.pack_into("<H", img, 510, 0xAA55)

    # Cluster payload for fragmented file W:\sub\nested.txt (LCN 30 -> LCN 20, negative delta)
    c0_body = NTFS_FRAG_HEAD + (b"." * 62 + b"\r\n") * 63
    c0 = c0_body + b"." * (clus - len(c0_body) - 2) + b"\r\n"
    assert len(c0) == clus
    frag_size = clus + len(NTFS_FRAG_TAIL)
    img[30 * clus:30 * clus + clus] = c0
    img[20 * clus:20 * clus + len(NTFS_FRAG_TAIL)] = NTFS_FRAG_TAIL

    def put_mft(rec_no, data):
        # $MFT runs: (8, 4) for records 0..31, (32, 40) for records 32..159.
        if rec_no < 32:
            base = 4 * clus + rec_no * 1024
        else:
            base = 40 * clus + (rec_no - 32) * 1024
        img[base:base + 1024] = data

    # Record 0: $MFT (40 clusters across 2 runs = 160 records)
    put_mft(0, _ntfs_mft_record(1, [
        _ntfs_attr_nonres(0x80, "", _ntfs_encode_runs([(8, 4), (32, 40)]),
                          40 * clus, 40 * clus, 40 * clus, 39)
    ]))
    # Record 3: $Volume (volume label "PetraNTFS")
    put_mft(3, _ntfs_mft_record(1, [
        _ntfs_attr_res(0x60, "", "PetraNTFS".encode("utf-16le"))
    ]))
    # Record 5: Root directory "." (entries sorted by COLLATION_FILENAME)
    put_mft(5, _ntfs_mft_record(3, [
        _ntfs_index_root([
            (20, 5, "big.bin", False, NTFS_BIG_SIZE),
            (16, 5, "hello.txt", False, len(NTFS_HELLO_TEXT)),
            (21, 5, "many", True, 0),
            (17, 5, "sub", True, 0),
            (19, 5, "test.cmd", False, len(NTFS_SCRIPT_TEXT)),
            (143, 5, "wof_lzx.bin", False, NTFS_WOF_LZX_SIZE),
            (144, 5, "wof_xpress.bin", False, NTFS_WOF_XPRESS_SIZE),
        ])
    ]))
    # Record 16: W:\hello.txt (resident)
    put_mft(16, _ntfs_mft_record(1, [_ntfs_attr_res(0x80, "", NTFS_HELLO_TEXT)]))
    # Record 17: W:\sub (directory)
    put_mft(17, _ntfs_mft_record(3, [
        _ntfs_index_root([(18, 17, "nested.txt", False, frag_size)])
    ]))
    # Record 18: W:\sub\nested.txt (non-resident, 2 fragmented runs with negative LCN delta)
    put_mft(18, _ntfs_mft_record(1, [
        _ntfs_attr_nonres(0x80, "", _ntfs_encode_runs([(1, 30), (1, 20)]),
                          2 * clus, frag_size, frag_size, 1)
    ]))
    # Record 19: W:\test.cmd (resident batch script)
    put_mft(19, _ntfs_mft_record(1, [_ntfs_attr_res(0x80, "", NTFS_SCRIPT_TEXT)]))
    # Record 20: W:\big.bin (non-resident, fragmented, one sparse run, zero tail)
    big_clus = sum(n for n, _ in NTFS_BIG_RUNS)
    put_mft(20, _ntfs_mft_record(1, [
        _ntfs_attr_nonres(0x80, "", _ntfs_encode_runs(NTFS_BIG_RUNS), big_clus * clus,
                          NTFS_BIG_SIZE, NTFS_BIG_INIT, big_clus - 1)
    ]))
    # Record 21: W:\many (3-level $I30 B+ tree: $INDEX_ROOT -> 2 internal INDX -> 6 leaf INDX,
    # plus 1 freed INDX block masked off by $BITMAP, 120 files f000.txt..f119.txt)
    def many_ent(i, sub_vcn=None):
        body = f"many-file-{i:03d}\r\n".encode()
        return (22 + i, 21, f"f{i:03d}.txt", False, len(body), sub_vcn)

    for i in range(120):
        put_mft(22 + i, _ntfs_mft_record(1, [_ntfs_attr_res(0x80, "", f"many-file-{i:03d}\r\n".encode())]))
    put_mft(142, _ntfs_mft_record(1, [_ntfs_attr_res(0x80, "", b"ghost\r\n")]))

    indx_blocks = [
        _ntfs_indx_block(0, [many_ent(19, 2), many_ent(39, 3)], end_sub_vcn=4),
        _ntfs_indx_block(1, [many_ent(79, 5), many_ent(99, 6)], end_sub_vcn=7),
        _ntfs_indx_block(2, [many_ent(i) for i in range(0, 19)]),
        _ntfs_indx_block(3, [many_ent(i) for i in range(20, 39)]),
        _ntfs_indx_block(4, [many_ent(i) for i in range(40, 59)]),
        _ntfs_indx_block(5, [many_ent(i) for i in range(60, 79)]),
        _ntfs_indx_block(6, [many_ent(i) for i in range(80, 99)]),
        _ntfs_indx_block(7, [many_ent(i) for i in range(100, 120)]),
        _ntfs_indx_block(8, [(142, 21, "ghost.txt", False, 7)]),
    ]
    for bidx, blk in enumerate(indx_blocks):
        img[(80 + bidx) * clus:(80 + bidx + 1) * clus] = blk

    put_mft(21, _ntfs_mft_record(3, [
        _ntfs_index_root([many_ent(59, 0)], end_sub_vcn=1),
        _ntfs_attr_nonres(0xA0, "$I30", _ntfs_encode_runs([(9, 80)]),
                          9 * clus, 9 * clus, 9 * clus, 8),
        _ntfs_attr_res(0xB0, "$I30", bytes([0xFF, 0x00])),  # blocks 0..7 in use, block 8 freed
    ]))

    # Record 143: W:\wof_lzx.bin (WOF LZX: sparse unnamed $DATA + $REPARSE_POINT + WofCompressedData)
    lzx_plain = ntfs_wof_lzx_content()
    lzx_c0 = _wof_encode_lzx_mixed_chunk(lzx_plain[:32768])
    lzx_c1 = bytes(lzx_plain[32768:])           # raw tail chunk (clen == uncomp_len)
    assert len(lzx_c0) < 32768
    lzx_ads = _wof_build_stream([lzx_c0, lzx_c1])
    lzx_ads_clus = (len(lzx_ads) + clus - 1) // clus
    img[110 * clus:110 * clus + len(lzx_ads)] = lzx_ads
    lzx_plain_clus = (NTFS_WOF_LZX_SIZE + clus - 1) // clus
    put_mft(143, _ntfs_mft_record(1, [
        _ntfs_attr_nonres(0x80, "", _ntfs_encode_runs([(lzx_plain_clus, None)]),
                          lzx_plain_clus * clus, NTFS_WOF_LZX_SIZE, 0, lzx_plain_clus - 1),
        _ntfs_attr_nonres(0x80, "WofCompressedData", _ntfs_encode_runs([(lzx_ads_clus, 110)]),
                          lzx_ads_clus * clus, len(lzx_ads), len(lzx_ads), lzx_ads_clus - 1),
        _wof_reparse_attr(1),                   # WOF_ALG_LZX
    ]))

    # Record 144: W:\wof_xpress.bin (WOF XPRESS4K: 2 compressed chunks + 1 raw chunk)
    xp_plain = ntfs_wof_xpress_content()
    xp_c0 = _wof_encode_xpress4k_chunk(xp_plain[0:4096])
    xp_c1 = _wof_encode_xpress4k_chunk(xp_plain[4096:8192])
    xp_c2 = _wof_encode_xpress4k_chunk(xp_plain[8192:])
    assert len(xp_c0) < 4096 and len(xp_c1) < 4096 and len(xp_c2) == len(xp_plain) - 8192
    xp_ads = _wof_build_stream([xp_c0, xp_c1, xp_c2])
    xp_ads_clus = (len(xp_ads) + clus - 1) // clus
    img[100 * clus:100 * clus + len(xp_ads)] = xp_ads
    xp_plain_clus = (NTFS_WOF_XPRESS_SIZE + clus - 1) // clus
    put_mft(144, _ntfs_mft_record(1, [
        _ntfs_attr_nonres(0x80, "", _ntfs_encode_runs([(xp_plain_clus, None)]),
                          xp_plain_clus * clus, NTFS_WOF_XPRESS_SIZE, 0, xp_plain_clus - 1),
        _ntfs_attr_nonres(0x80, "WofCompressedData", _ntfs_encode_runs([(xp_ads_clus, 100)]),
                          xp_ads_clus * clus, len(xp_ads), len(xp_ads), xp_ads_clus - 1),
        _wof_reparse_attr(0),                   # WOF_ALG_XPRESS4K
    ]))
    vcn = 0
    for n, lcn in NTFS_BIG_RUNS:
        if lcn is not None:
            img[lcn * clus:(lcn + n) * clus] = big_raw[vcn * clus:(vcn + n) * clus]
        vcn += n

    with open(path, "wb") as f:
        f.write(img)
    return hashlib.sha256(img).hexdigest()


def file_sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()
