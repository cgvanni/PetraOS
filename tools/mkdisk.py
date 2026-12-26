#!/usr/bin/env python3
"""Create a disk image holding one exFAT volume, and copy files into it.

    python tools/mkdisk.py OUT.img --size 6G [--label PETRAOS] [--no-gpt] [--cluster 32K]
           [--sector 512|4096] [--add HOSTFILE[=\\dest\\path]]... [--mkdir \\path]...
           [--big \\name=SIZE]...

By default the image has a protective MBR and a GPT (primary and backup)
with one "Microsoft basic data" partition from 1 MiB to the end; --no-gpt
puts the volume on the whole disk. The image is a sparse file: only the
metadata and the data of --add files are written.

--big \\name=SIZE makes a file of SIZE bytes whose data is never written
(it reads as zeros) except for markers: at every multiple o of 64 MiB with
o + 8 <= SIZE - 8, the 8 bytes at o hold the little-endian u64
o + 0x0123456789ABCDEF, and the last 8 bytes hold SIZE.

The layout follows Microsoft's exFAT file system specification: main and
backup boot regions (boot sector, 8 extended boot sectors, OEM parameters,
reserved sector, boot checksum), one FAT, the allocation bitmap, an up-case
table (compressed; ASCII and Latin-1 letters), the root directory. Files
and directories are contiguous (NoFatChain); the bitmap, up-case table and
root directory have FAT chains. Standard library only.
"""
import argparse, os, stat, struct, sys, time, uuid, zlib

MARK_STEP = 64 << 20
MARK_BASE = 0x0123456789ABCDEF
BAD_CHARS = set('"*/:<>?\\|')


def parse_size(s):
    s = s.strip().upper().rstrip("B")
    mult = {"K": 1 << 10, "M": 1 << 20, "G": 1 << 30, "T": 1 << 40}
    if s and s[-1] in mult:
        return int(float(s[:-1]) * mult[s[-1]])
    return int(s, 0)


def upcase(c):
    """The case mapping of our up-case table (code point -> code point)."""
    if 0x61 <= c <= 0x7A or (0xE0 <= c <= 0xFE and c != 0xF7):
        return c - 0x20
    return c


def upcase_table():
    """Compressed up-case table: 0xFFFF n means 'the next n characters map to
    themselves'. Covers all 65536 code points."""
    t = [0xFFFF, 0x61] + [upcase(c) for c in range(0x61, 0x7B)]
    t += [0xFFFF, 0xE0 - 0x7B] + [upcase(c) for c in range(0xE0, 0xFF)]
    t += [0xFFFF, 0x10000 - 0xFF]
    return struct.pack("<%dH" % len(t), *t)


def checksum32(data, skip=()):
    cs = 0
    for i, b in enumerate(data):
        if i in skip:
            continue
        cs = ((cs >> 1) | ((cs & 1) << 31)) + b & 0xFFFFFFFF
    return cs


def checksum16(data, skip=()):
    cs = 0
    for i, b in enumerate(data):
        if i in skip:
            continue
        cs = ((cs >> 1) | ((cs & 1) << 15)) + b & 0xFFFF
    return cs


def name_hash(name):
    data = b"".join(struct.pack("<H", upcase(ord(ch))) for ch in name)
    return checksum16(data)


def timestamp(t):
    lt = time.localtime(t)
    y = max(1980, min(2107, lt.tm_year))
    ts = (y - 1980) << 25 | lt.tm_mon << 21 | lt.tm_mday << 16 | lt.tm_hour << 11 | lt.tm_min << 5 | lt.tm_sec // 2
    return ts, (lt.tm_sec % 2) * 100


def check_name(name):
    if not name or len(name) > 255 or name in (".", ".."):
        sys.exit(f"mkdisk: bad name {name!r}")
    for ch in name:
        if ord(ch) < 0x20 or ch in BAD_CHARS or ord(ch) > 0xFFFF:
            sys.exit(f"mkdisk: bad character in name {name!r}")


def entry_set(name, attr, first, length, valid, contig, mtime):
    """File + Stream Extension + File Name entries, with SetChecksum."""
    ts, ms10 = timestamp(mtime)
    names = [name[i:i + 15] for i in range(0, len(name), 15)]
    e = struct.pack("<BBHHHIIIBBBBB7x", 0x85, 1 + len(names), 0, attr, 0, ts, ts, ts, ms10, ms10, 0, 0, 0)
    flags = 0x01 | (0x02 if contig and length else 0)
    e += struct.pack("<BBBBHHQIIQ", 0xC0, flags, 0, len(name), name_hash(name), 0, valid, 0, first, length)
    for part in names:
        e += struct.pack("<BB", 0xC1, 0) + part.encode("utf-16-le").ljust(30, b"\0")
    cs = checksum16(e, skip=(2, 3))
    return e[:2] + struct.pack("<H", cs) + e[4:]


class Node:
    def __init__(self, name, is_dir, mtime=None):
        self.name, self.is_dir = name, is_dir
        self.children = {}              # upper-cased name -> Node, in insertion order
        self.host = None                # --add: host path
        self.big = None                 # --big: size
        self.size = 0
        self.mtime = mtime if mtime is not None else time.time()
        self.first = 0
        self.nclus = 0


class Image:
    def __init__(self, path, size, sector):
        self.f = open(path, "w+b")
        self.sparse = make_sparse(self.f)
        self.f.seek(size - 1)               # not truncate(): the MSVC CRT fills the extension with zeros
        self.f.write(b"\0")
        self.size, self.sector = size, sector

    def write(self, off, data):
        if off < 0 or off + len(data) > self.size:
            raise ValueError("write outside the image")
        self.f.seek(off)
        self.f.write(data)


def make_sparse(f):
    """Mark the file sparse on NTFS so that unwritten ranges take no space."""
    if os.name != "nt":
        return True                     # truncate() leaves holes on Unix file systems
    try:
        import ctypes, msvcrt
        from ctypes import wintypes
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
                                        wintypes.LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD),
                                        wintypes.LPVOID]
        k32.DeviceIoControl.restype = wintypes.BOOL
        got = wintypes.DWORD()
        FSCTL_SET_SPARSE = 0x900C4
        return bool(k32.DeviceIoControl(msvcrt.get_osfhandle(f.fileno()), FSCTL_SET_SPARSE,
                                        None, 0, None, 0, ctypes.byref(got), None))
    except Exception:
        return False


def write_gpt(img, part_start, part_end):
    """Protective MBR, primary GPT at LBA 1, backup GPT at the end."""
    lbs = img.sector
    nlba = img.size // lbs
    ent_lbas = 128 * 128 // lbs
    mbr = bytearray(lbs)
    mbr[446:462] = struct.pack("<B3sB3sII", 0, b"\x00\x02\x00", 0xEE, b"\xff\xff\xff", 1,
                               min(nlba - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xaa"
    img.write(0, bytes(mbr))
    ent = bytearray(128 * 128)
    ent[0:128] = (uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7").bytes_le + uuid.uuid4().bytes_le +
                  struct.pack("<QQQ", part_start, part_end, 0) + "PETRAOS".encode("utf-16-le").ljust(72, b"\0"))
    ent = bytes(ent)
    ent_crc = zlib.crc32(ent)
    disk_guid = uuid.uuid4().bytes_le
    first_usable, last_usable = 2 + ent_lbas, nlba - 2 - ent_lbas

    def header(my, alt, ent_lba):
        h = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x00010000, 92, 0, 0, my, alt, first_usable,
                        last_usable, disk_guid, ent_lba, 128, 128, ent_crc)
        h = h[:16] + struct.pack("<I", zlib.crc32(h)) + h[20:]
        return h.ljust(lbs, b"\0")
    img.write(1 * lbs, header(1, nlba - 1, 2))
    img.write(2 * lbs, ent)
    img.write((nlba - 1 - ent_lbas) * lbs, ent)
    img.write((nlba - 1) * lbs, header(nlba - 1, 1, nlba - 1 - ent_lbas))
    return first_usable, last_usable


def check_safe_output_path(path):
    """Reject raw/physical device paths so mkdisk.py can never overwrite a real disk."""
    norm = path.strip()
    low = norm.lower().replace("/", "\\")
    if (low.startswith("\\\\.\\") or low.startswith("\\\\?\\") or
            low.startswith("\\device\\") or "physicaldrive" in low or
            norm.lower().startswith("/dev/")):
        sys.exit(f"mkdisk: refusing to write to raw/device path {path!r}")
    try:
        real = os.path.realpath(path)
        if real.lower().startswith("/dev/"):
            sys.exit(f"mkdisk: refusing to write to raw/device path {path!r}")
        if os.path.exists(path):
            st = os.stat(path)
            if stat.S_ISBLK(st.st_mode) or stat.S_ISCHR(st.st_mode):
                sys.exit(f"mkdisk: refusing to write to device node {path!r}")
    except OSError:
        pass


def write_exfat_volume(img, vol_start, vol_len, label="PETRAOS", cluster=None,
                       add=(), mkdir=(), big=()):
    """Write a complete exFAT volume into `img` at LBA range [vol_start, vol_start + vol_len)."""
    S = img.sector
    vol_bytes = vol_len * S
    C = parse_size(cluster) if cluster else (4096 if vol_bytes <= 256 << 20 else
                                             32768 if vol_bytes <= 32 << 30 else 131072)
    if C < S or C & (C - 1) or C > 32 << 20:
        sys.exit("mkdisk: bad cluster size")
    spc = C // S
    fat_off = max(24, spc)                                  # keep the heap cluster aligned
    fat_off = (fat_off + spc - 1) // spc * spc
    cc = (vol_len - fat_off) // spc
    fat_len = ((cc + 2) * 4 + S - 1) // S
    heap = (fat_off + fat_len + spc - 1) // spc * spc
    cc = min((vol_len - heap) // spc, 0xFFFFFFF5)
    if cc < 16:
        sys.exit("mkdisk: volume too small")

    # ---- the tree
    root = Node("", True)

    def lookup_dir(path, create):
        node = root
        for comp in [c for c in path.replace("/", "\\").split("\\") if c]:
            check_name(comp)
            key = "".join(chr(upcase(ord(ch))) for ch in comp)
            child = node.children.get(key)
            if child is None:
                if not create:
                    sys.exit(f"mkdisk: no directory {path}")
                child = node.children[key] = Node(comp, True)
            if not child.is_dir:
                sys.exit(f"mkdisk: {comp} in {path} is a file")
            node = child
        return node

    def add_file(dest, **kw):
        dest = dest.replace("/", "\\")
        parent, _, name = dest.rpartition("\\")
        check_name(name)
        d = lookup_dir(parent, True)
        key = "".join(chr(upcase(ord(ch))) for ch in name)
        if key in d.children:
            sys.exit(f"mkdisk: {dest} given twice")
        n = d.children[key] = Node(name, False, kw.get("mtime"))
        n.host, n.big, n.size = kw.get("host"), kw.get("big"), kw["size"]

    for p in mkdir:
        lookup_dir(p, True)
    for spec in add:
        host, eq, dest = spec.partition("=")
        if not eq:
            dest = "\\" + os.path.basename(host)
        st = os.stat(host)
        add_file(dest, host=host, size=st.st_size, mtime=st.st_mtime)
    for spec in big:
        dest, eq, sz = spec.rpartition("=")
        if not eq:
            sys.exit("mkdisk: --big wants \\name=SIZE")
        n = parse_size(sz)
        if n < 16:
            sys.exit("mkdisk: --big size must be at least 16 bytes")
        add_file(dest, big=n, size=n)

    # ---- allocation: everything contiguous, in order
    upc = upcase_table()
    upc_sum = checksum32(upc)
    nxt = [2]

    def alloc(nbytes):
        n = (nbytes + C - 1) // C
        first = nxt[0] if n else 0
        nxt[0] += n
        if nxt[0] - 2 > cc:
            sys.exit("mkdisk: the files do not fit on the volume")
        return first, n

    bm_first, bm_n = alloc((cc + 7) // 8)
    up_first, up_n = alloc(len(upc))

    def dir_bytes(node, is_root):
        n = (3 if is_root else 0) * 32
        for ch in node.children.values():
            n += (2 + (len(ch.name) + 14) // 15) * 32
        return max(C, (n + C - 1) // C * C)
    root.first, root.nclus = alloc(dir_bytes(root, True))

    def layout(node):
        for ch in node.children.values():
            if ch.is_dir:
                ch.size = dir_bytes(ch, False)
            ch.first, ch.nclus = alloc(ch.size)
        for ch in node.children.values():
            if ch.is_dir:
                layout(ch)
    layout(root)
    used = nxt[0] - 2

    def heap_off(c):
        return (vol_start + heap + (c - 2) * spc) * S

    # ---- boot regions
    serial = int(time.time()) & 0xFFFFFFFF
    bs = bytearray(S)
    bs[0:3] = b"\xEB\x76\x90"
    bs[3:11] = b"EXFAT   "
    struct.pack_into("<QQIIIIIIHHBBBBB", bs, 64, vol_start, vol_len, fat_off, fat_len, heap, cc,
                     root.first, serial, 0x0100, 0, S.bit_length() - 1, spc.bit_length() - 1, 1, 0x80,
                     used * 100 // cc)
    bs[510:512] = b"\x55\xaa"
    region = bytes(bs)
    ext = bytearray(S)
    ext[S - 4:] = b"\x00\x00\x55\xaa"
    region += bytes(ext) * 8 + bytes(S) * 2
    cs = checksum32(region, skip=(106, 107, 112))
    region += struct.pack("<I", cs) * (S // 4)
    img.write(vol_start * S, region)
    img.write((vol_start + 12) * S, region)

    # ---- FAT: chains for the bitmap, up-case table and root directory
    fat = [0xFFFFFFF8, 0xFFFFFFFF] + [0] * (nxt[0] - 2)
    for first, n in ((bm_first, bm_n), (up_first, up_n), (root.first, root.nclus)):
        for i in range(n):
            fat[first + i] = first + i + 1 if i < n - 1 else 0xFFFFFFFF
    img.write((vol_start + fat_off) * S, struct.pack("<%dI" % len(fat), *fat))

    # ---- bitmap: clusters 2 .. nxt-1 in use
    bm = bytearray((cc + 7) // 8)
    bm[:used // 8] = b"\xff" * (used // 8)
    if used % 8:
        bm[used // 8] = (1 << (used % 8)) - 1
    img.write(heap_off(bm_first), bytes(bm))
    img.write(heap_off(up_first), upc)

    # ---- directories and files
    def write_dir(node, is_root):
        data = b""
        if is_root:
            vol_lab = label[:11]
            data += struct.pack("<BB22s8x", 0x83, len(vol_lab), vol_lab.encode("utf-16-le").ljust(22, b"\0"))
            data += struct.pack("<BB18xIQ", 0x81, 0, bm_first, (cc + 7) // 8)
            data += struct.pack("<B3xI12xIQ", 0x82, upc_sum, up_first, len(upc))
        for ch in node.children.values():
            attr = 0x10 if ch.is_dir else 0x20
            data += entry_set(ch.name, attr, ch.first, ch.size, ch.size, True, ch.mtime)
        img.write(heap_off(node.first), data)
        for ch in node.children.values():
            if ch.is_dir:
                write_dir(ch, False)
            elif ch.host:
                with open(ch.host, "rb") as src:
                    off = heap_off(ch.first)
                    while True:
                        chunk = src.read(1 << 22)
                        if not chunk:
                            break
                        img.write(off, chunk)
                        off += len(chunk)
            elif ch.big:
                base = heap_off(ch.first)
                o = 0
                while o + 8 <= ch.big - 8:
                    img.write(base + o, struct.pack("<Q", o + MARK_BASE))
                    o += MARK_STEP
                img.write(base + ch.big - 8, struct.pack("<Q", ch.big))
    write_dir(root, True)
    return dict(vol_bytes=vol_bytes, cluster=C, clusters=cc, used=used)


def build(args):
    check_safe_output_path(args.out)
    S = args.sector
    size = parse_size(args.size) // S * S
    if size < 8 << 20:
        sys.exit("mkdisk: the image must be at least 8 MB")
    img = Image(args.out, size, S)
    if args.no_gpt:
        vol_start, vol_len = 0, size // S
    else:
        nlba = size // S
        vol_start = (1 << 20) // S
        last_usable = nlba - 2 - 128 * 128 // S
        write_gpt(img, vol_start, last_usable)
        vol_len = last_usable - vol_start + 1

    info = write_exfat_volume(img, vol_start, vol_len, label=args.label,
                              cluster=args.cluster, add=args.add, mkdir=args.mkdir, big=args.big)
    img.f.close()
    print(f"{args.out}: {size >> 20} MB, {'whole disk' if args.no_gpt else 'GPT'}, {S}-byte sectors, "
          f"exFAT \"{args.label[:11]}\" {info['vol_bytes'] >> 20} MB, {info['cluster'] // 1024} KB clusters, "
          f"{info['clusters']} clusters ({info['used']} used){'' if img.sparse else ' (not sparse)'}")


def main():
    ap = argparse.ArgumentParser(description="Create a disk image with an exFAT volume.")
    ap.add_argument("out")
    ap.add_argument("--size", required=True, help="image size, e.g. 64M, 6G")
    ap.add_argument("--label", default="PETRAOS")
    ap.add_argument("--no-gpt", action="store_true", help="volume on the whole disk, no partition table")
    ap.add_argument("--cluster", help="cluster size, e.g. 4K, 32K (default: by volume size)")
    ap.add_argument("--sector", type=int, default=512, choices=(512, 4096), help="bytes per sector")
    ap.add_argument("--add", action="append", default=[], metavar="HOSTFILE[=\\dest\\path]")
    ap.add_argument("--mkdir", action="append", default=[], metavar="\\path")
    ap.add_argument("--big", action="append", default=[], metavar="\\name=SIZE")
    args = ap.parse_args()
    check_safe_output_path(args.out)
    if os.path.exists(args.out):
        os.remove(args.out)
    build(args)


if __name__ == "__main__":
    main()
