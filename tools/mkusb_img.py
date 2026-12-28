#!/usr/bin/env python3
"""Build a flashable dual-partition GPT USB disk image for PetraOS.

Layout:
  Partition 1: FAT32 EFI System Partition ("PETRABOOT", default 320 MiB)
               populated from build\\esp (EFI\\BOOT\\BOOTX64.EFI + system files)
  Partition 2: exFAT Microsoft Basic Data ("PETRAOS", default 3 GiB)
               pre-created with PetraOS\\firmware\\*, Apps, Home

Usage:
    python tools/mkusb_img.py local\\PetraOS-0.5.4-dev-usb.img --zip
    python tools/mkusb_img.py out.img --esp-size 320M --data-size 3G
    python tools/mkusb_img.py out.img --add-dir local\\fw=\\PetraOS\\firmware

Flash the resulting .img to a USB drive with Rufus (Windows), balenaEtcher, or dd.
Standard library only.
"""
import argparse
import hashlib
import os
import struct
import sys
import time
import uuid
import zipfile
import zlib

import mkdisk
import targets

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_ESP = os.path.join(ROOT, "build", "esp")
DEFAULT_RELEASE_KERNEL = os.path.join(ROOT, "build", "out", "BOOTX64-release.EFI")

SECTOR_SIZE = 512
ALIGN_LBAS = (1 << 20) // SECTOR_SIZE  # 1 MiB alignment
GUID_EFI_SYSTEM = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
GUID_BASIC_DATA = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")

FAT_VALID_SHORT = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789$%'-_@~`!(){}^#&")

DEFAULT_DATA_DIRS = (
    "\\PetraOS\\firmware\\amdgpu",
    "\\PetraOS\\firmware\\nvidia\\ga102\\gsp",
    "\\PetraOS\\firmware\\iwlwifi",
    "\\PetraOS\\firmware\\mediatek",
    "\\PetraOS\\config",
    "\\Apps",
    "\\Home",
)


def _dos_datetime(mtime):
    lt = time.localtime(mtime)
    y = max(1980, min(2107, lt.tm_year))
    d = ((y - 1980) << 9) | (lt.tm_mon << 5) | lt.tm_mday
    t = (lt.tm_hour << 11) | (lt.tm_min << 5) | (lt.tm_sec // 2)
    tenth = (lt.tm_sec % 2) * 100
    return d, t, tenth


def _lfn_checksum(short11):
    s = 0
    for b in short11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def _is_pure_83(name):
    if not name or name in (".", "..") or name.startswith(".") or name.endswith("."):
        return False
    parts = name.split(".")
    if len(parts) > 2:
        return False
    stem = parts[0]
    ext = parts[1] if len(parts) == 2 else ""
    if not (1 <= len(stem) <= 8) or len(ext) > 3:
        return False
    if any(ch not in FAT_VALID_SHORT for ch in stem + ext):
        return False
    return True


def _make_short_name(name, used_shorts):
    """Return (short11_bytes, needs_lfn) unique within a directory."""
    if _is_pure_83(name):
        parts = name.split(".")
        stem = parts[0].ljust(8)
        ext = (parts[1] if len(parts) == 2 else "").ljust(3)
        short11 = (stem + ext).encode("ascii")
        if short11 not in used_shorts:
            used_shorts.add(short11)
            return short11, False

    up = name.upper()
    if "." in up:
        base_raw, _, ext_raw = up.rpartition(".")
        if not base_raw:
            base_raw, ext_raw = ext_raw, ""
    else:
        base_raw, ext_raw = up, ""
    stem_clean = "".join(ch for ch in base_raw if ch in FAT_VALID_SHORT) or "FILE"
    ext_clean = "".join(ch for ch in ext_raw if ch in FAT_VALID_SHORT)[:3]

    for n in range(1, 1000000):
        suffix = f"~{n}"
        head = stem_clean[: 8 - len(suffix)]
        short11 = ((head + suffix).ljust(8) + ext_clean.ljust(3)).encode("ascii")
        if short11 not in used_shorts:
            used_shorts.add(short11)
            return short11, True
    raise RuntimeError(f"Cannot generate unique 8.3 short name for {name!r}")


def _lfn_entries(name, short11):
    raw = name.encode("utf-16-le")
    units = list(struct.unpack(f"<{len(raw) // 2}H", raw))
    chunks = [units[i : i + 13] for i in range(0, len(units), 13)]
    if len(chunks[-1]) < 13:
        chunks[-1] = chunks[-1] + [0x0000] + [0xFFFF] * (12 - len(chunks[-1]))
    csum = _lfn_checksum(short11)
    out = bytearray()
    for idx in range(len(chunks), 0, -1):
        seq = idx | (0x40 if idx == len(chunks) else 0)
        part = chunks[idx - 1]
        out += struct.pack(
            "<B5HBBB6HH2H",
            seq,
            part[0], part[1], part[2], part[3], part[4],
            0x0F, 0, csum,
            part[5], part[6], part[7], part[8], part[9], part[10],
            0,
            part[11], part[12],
        )
    return bytes(out)


def _dir_entry_83(short11, attr, first_clus, size, mtime):
    d, t, tenth = _dos_datetime(mtime)
    return struct.pack(
        "<11sBBBHHHHHHHI",
        short11,
        attr,
        0,
        tenth,
        t,
        d,
        d,
        (first_clus >> 16) & 0xFFFF,
        t,
        d,
        first_clus & 0xFFFF,
        size,
    )


class _FatNode:
    def __init__(self, name, is_dir, host=None, size=0, mtime=None):
        self.name = name
        self.is_dir = is_dir
        self.host = host
        self.size = size
        self.mtime = mtime if mtime is not None else time.time()
        self.children = []
        self.short11 = b""
        self.needs_lfn = False
        self.first = 0
        self.nclus = 0


def _user_path_needles():
    """Return case-folded byte needles for C:\\Users\\<current account> read from the environment."""
    user = (os.environ.get("USERNAME") or os.environ.get("USER") or "").strip()
    if not user:
        home = os.path.expanduser("~")
        if home and home != "~":
            user = os.path.basename(os.path.normpath(home))
    if not user:
        return []
    u = user.lower()
    raw = (f"c:\\users\\{u}", f"c:/users/{u}")
    needles = []
    for s in raw:
        needles.append(s.encode("ascii", errors="ignore"))
        needles.append(s.encode("utf-16-le", errors="ignore"))
    return [n for n in needles if n]


def _check_no_user_path_leak(host_path, rel_name, needles):
    if not needles:
        return
    with open(host_path, "rb") as f:
        data = f.read().lower()
    for n in needles:
        if n in data:
            sys.exit(
                f"mkusb_img: refusing to package {rel_name} ({host_path}): "
                "file contains host C:\\Users\\<USERNAME> path"
            )


def _scan_esp_tree(esp_dir, skip_root=None, kernel_override=None, leak_needles=None):
    root = _FatNode("", True)
    skip = skip_root or set()
    skipped = []

    def walk(host_dir, node, is_root, rel_prefix):
        used_shorts = set()
        entries = sorted(os.listdir(host_dir), key=lambda s: (not os.path.isdir(os.path.join(host_dir, s)), s.lower()))
        for name in entries:
            if is_root and name == "NvVars":
                continue
            full = os.path.join(host_dir, name)
            rel = name if not rel_prefix else f"{rel_prefix}/{name}"
            if is_root and os.path.isfile(full) and name.lower() in skip:
                skipped.append(name)
                continue
            if kernel_override and rel.upper() == "EFI/BOOT/BOOTX64.EFI":
                full = kernel_override
            st = os.stat(full)
            if os.path.isdir(full):
                ch = _FatNode(name, True, host=full, mtime=st.st_mtime)
                ch.short11, ch.needs_lfn = _make_short_name(name, used_shorts)
                walk(full, ch, False, rel)
                node.children.append(ch)
            elif os.path.isfile(full):
                if st.st_size >= (1 << 32):
                    sys.exit(f"mkusb_img: file too large for FAT32: {full}")
                _check_no_user_path_leak(full, rel, leak_needles)
                ch = _FatNode(name, False, host=full, size=st.st_size, mtime=st.st_mtime)
                ch.short11, ch.needs_lfn = _make_short_name(name, used_shorts)
                node.children.append(ch)

    walk(esp_dir, root, True, "")
    return root, skipped


def _fat_entry_count(node, is_root):
    n = 1 if is_root else 2  # volume label for root; "." and ".." for subdirs
    for ch in node.children:
        if ch.needs_lfn:
            units = len(ch.name.encode("utf-16-le")) // 2
            n += (units + 12) // 13
        n += 1
    return n


def write_fat32_volume(img, part_start, part_lbas, esp_dir, label="PETRABOOT",
                       skip_root=None, kernel_override=None, leak_needles=None):
    """Format a FAT32 EFI System Partition and copy `esp_dir` into it."""
    S = img.sector
    rsvd = 32
    num_fats = 2

    spc = None
    fat_sz = 0
    cc = 0
    for cand_spc in (8, 4, 2, 1):
        fsz = 1
        while True:
            data_sec = part_lbas - rsvd - num_fats * fsz
            if data_sec <= 0:
                c = 0
                break
            c = data_sec // cand_spc
            need = ((c + 2) * 4 + S - 1) // S
            if need == fsz:
                break
            fsz = need
        if 65525 <= c < 0x0FFFFFF5:
            spc, fat_sz, cc = cand_spc, fsz, c
            break
    if spc is None:
        sys.exit(f"mkusb_img: ESP partition size ({part_lbas * S >> 20} MiB) cannot be formatted as FAT32")

    C = spc * S
    data_start = part_start + rsvd + num_fats * fat_sz
    root, skipped = _scan_esp_tree(esp_dir, skip_root=skip_root, kernel_override=kernel_override,
                                   leak_needles=leak_needles)

    nxt = [2]
    fat = [0x0FFFFFF8, 0x0FFFFFFF]

    def alloc(nbytes):
        n = (nbytes + C - 1) // C
        if n == 0:
            return 0, 0
        first = nxt[0]
        nxt[0] += n
        if nxt[0] - 2 > cc:
            sys.exit(
                f"mkusb_img: {esp_dir} does not fit in {part_lbas * S >> 20} MiB FAT32 ESP "
                f"(try a larger --esp-size)"
            )
        for i in range(n):
            fat.append(first + i + 1 if i < n - 1 else 0x0FFFFFFF)
        return first, n

    def layout_dir(node, is_root):
        dir_sz = max(C, ((_fat_entry_count(node, is_root) * 32) + C - 1) // C * C)
        node.first, node.nclus = alloc(dir_sz)
        for ch in node.children:
            if not ch.is_dir:
                ch.first, ch.nclus = alloc(ch.size)
        for ch in node.children:
            if ch.is_dir:
                layout_dir(ch, False)

    layout_dir(root, True)
    used = nxt[0] - 2
    free_clus = cc - used
    next_free = nxt[0] if nxt[0] < cc + 2 else 0xFFFFFFFF

    def clus_off(c):
        return (data_start + (c - 2) * spc) * S

    vol_lab = label.upper()[:11].ljust(11).encode("ascii")
    serial = int(time.time()) & 0xFFFFFFFF

    # Boot sector (sector 0 and backup at sector 6)
    bs = bytearray(S)
    bs[0:3] = b"\xEB\x58\x90"
    bs[3:11] = b"MSWIN4.1"
    struct.pack_into("<HBHBHHBHHHII", bs, 11, S, spc, rsvd, num_fats, 0, 0, 0xF8, 0, 63, 255, part_start, part_lbas)
    struct.pack_into("<IHHIHH12xBBBI11s8s", bs, 36, fat_sz, 0, 0, 2, 1, 6, 0x80, 0, 0x29, serial, vol_lab, b"FAT32   ")
    bs[510:512] = b"\x55\xAA"

    # FSInfo (sector 1 and backup at sector 7)
    fsi = bytearray(S)
    struct.pack_into("<I", fsi, 0, 0x41615252)
    struct.pack_into("<III", fsi, 484, 0x61417272, free_clus, next_free)
    struct.pack_into("<I", fsi, 508, 0xAA550000)

    img.write(part_start * S, bytes(bs))
    img.write((part_start + 1) * S, bytes(fsi))
    img.write((part_start + 6) * S, bytes(bs))
    img.write((part_start + 7) * S, bytes(fsi))

    # Write both FAT copies
    fat_bytes = struct.pack(f"<{len(fat)}I", *fat)
    img.write((part_start + rsvd) * S, fat_bytes)
    img.write((part_start + rsvd + fat_sz) * S, fat_bytes)

    file_count = [0]

    def write_dir(node, parent_clus, is_root):
        buf = bytearray()
        if is_root:
            buf += _dir_entry_83(vol_lab, 0x08, 0, 0, node.mtime)
        else:
            buf += _dir_entry_83(b".          ", 0x10, node.first, 0, node.mtime)
            buf += _dir_entry_83(b"..         ", 0x10, parent_clus, 0, node.mtime)
        for ch in node.children:
            if ch.needs_lfn:
                buf += _lfn_entries(ch.name, ch.short11)
            attr = 0x10 if ch.is_dir else 0x20
            buf += _dir_entry_83(ch.short11, attr, ch.first, 0 if ch.is_dir else ch.size, ch.mtime)
        img.write(clus_off(node.first), bytes(buf))

        for ch in node.children:
            if ch.is_dir:
                write_dir(ch, 0 if is_root else node.first, False)
            else:
                file_count[0] += 1
                if ch.size > 0:
                    with open(ch.host, "rb") as src:
                        off = clus_off(ch.first)
                        while True:
                            chunk = src.read(1 << 22)
                            if not chunk:
                                break
                            img.write(off, chunk)
                            off += len(chunk)

    write_dir(root, 0, True)
    return dict(files=file_count[0], cluster=C, clusters=cc, used=used, fat_sz=fat_sz, skipped=skipped)


def write_gpt_multi(img, partitions):
    """Write protective MBR + primary and backup GPT for a list of (type_guid, start_lba, end_lba, name)."""
    lbs = img.sector
    nlba = img.size // lbs
    ent_lbas = 128 * 128 // lbs
    first_usable = 2 + ent_lbas
    last_usable = nlba - 2 - ent_lbas

    mbr = bytearray(lbs)
    mbr[446:462] = struct.pack(
        "<B3sB3sII", 0, b"\x00\x02\x00", 0xEE, b"\xFF\xFF\xFF", 1, min(nlba - 1, 0xFFFFFFFF)
    )
    mbr[510:512] = b"\x55\xAA"
    img.write(0, bytes(mbr))

    ent = bytearray(128 * 128)
    for i, (tguid, start_lba, end_lba, name) in enumerate(partitions):
        if start_lba < first_usable or end_lba > last_usable or start_lba > end_lba:
            raise ValueError(f"Partition {name!r} LBA range [{start_lba}, {end_lba}] out of bounds")
        ent[i * 128 : (i + 1) * 128] = (
            tguid.bytes_le
            + uuid.uuid4().bytes_le
            + struct.pack("<QQQ", start_lba, end_lba, 0)
            + name[:36].encode("utf-16-le").ljust(72, b"\0")
        )
    ent_bytes = bytes(ent)
    ent_crc = zlib.crc32(ent_bytes)
    disk_guid = uuid.uuid4().bytes_le

    def header(my, alt, ent_lba):
        h = struct.pack(
            "<8sIIIIQQQQ16sQIII",
            b"EFI PART", 0x00010000, 92, 0, 0, my, alt, first_usable, last_usable,
            disk_guid, ent_lba, 128, 128, ent_crc,
        )
        h = h[:16] + struct.pack("<I", zlib.crc32(h)) + h[20:]
        return h.ljust(lbs, b"\0")

    img.write(1 * lbs, header(1, nlba - 1, 2))
    img.write(2 * lbs, ent_bytes)
    img.write((nlba - 1 - ent_lbas) * lbs, ent_bytes)
    img.write((nlba - 1) * lbs, header(nlba - 1, 1, nlba - 1 - ent_lbas))


def collect_dir_adds(specs):
    out = []
    for spec in specs:
        host_dir, eq, dest_root = spec.partition("=")
        if not eq:
            dest_root = "\\" + os.path.basename(os.path.normpath(host_dir))
        if not os.path.isdir(host_dir):
            sys.exit(f"mkusb_img: --add-dir not a directory: {host_dir}")
        dest_root = dest_root.replace("/", "\\").rstrip("\\")
        for cur, _, names in os.walk(host_dir):
            rel = os.path.relpath(cur, host_dir)
            for n in sorted(names):
                host_file = os.path.join(cur, n)
                if rel == ".":
                    dest = f"{dest_root}\\{n}"
                else:
                    dest = f"{dest_root}\\{rel}\\{n}"
                out.append(f"{host_file}={dest}")
    return out


def _verify_release_kernel(kernel_path):
    if not os.path.isfile(kernel_path):
        sys.exit(f"mkusb_img: missing release kernel {kernel_path} (run build.cmd first)")
    with open(kernel_path, "rb") as f:
        data = f.read().lower()
    for bad in (b"gpu3dprobe.exe", b"ggufbench.exe"):
        if bad in data:
            sys.exit(f"mkusb_img: release kernel {kernel_path} still references {bad.decode()}")


def build_usb_image(args):
    mkdisk.check_safe_output_path(args.out)
    esp_dir = os.path.abspath(args.esp)
    efi_boot = os.path.join(esp_dir, "EFI", "BOOT", "BOOTX64.EFI")
    if not os.path.exists(efi_boot):
        sys.exit(f"mkusb_img: missing {efi_boot} (run build.cmd first)")

    if args.include_tests:
        skip_root = set()
        kernel_override = None
    else:
        skip_root = targets.test_only_files()
        kernel_override = os.path.abspath(args.kernel) if args.kernel else DEFAULT_RELEASE_KERNEL
        _verify_release_kernel(kernel_override)

    S = SECTOR_SIZE
    esp_bytes = mkdisk.parse_size(args.esp_size)
    data_bytes = mkdisk.parse_size(args.data_size)
    esp_bytes = ((esp_bytes + (1 << 20) - 1) >> 20) << 20
    data_bytes = ((data_bytes + (1 << 20) - 1) >> 20) << 20
    if esp_bytes < (64 << 20):
        sys.exit("mkusb_img: --esp-size must be at least 64M")
    if data_bytes < (64 << 20):
        sys.exit("mkusb_img: --data-size must be at least 64M")

    esp_lbas = esp_bytes // S
    data_lbas = data_bytes // S
    tail_lbas = ALIGN_LBAS  # room for backup GPT + clean 1 MiB total multiple
    total_lbas = ALIGN_LBAS + esp_lbas + data_lbas + tail_lbas
    total_bytes = total_lbas * S

    esp_start = ALIGN_LBAS
    esp_end = esp_start + esp_lbas - 1
    data_start = esp_end + 1
    data_end = data_start + data_lbas - 1

    out_dir = os.path.dirname(os.path.abspath(args.out))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    if os.path.exists(args.out):
        os.remove(args.out)

    img = mkdisk.Image(args.out, total_bytes, S)
    write_gpt_multi(
        img,
        [
            (GUID_EFI_SYSTEM, esp_start, esp_end, "PETRABOOT"),
            (GUID_BASIC_DATA, data_start, data_end, args.label[:11]),
        ],
    )

    leak_needles = _user_path_needles()
    fat_info = write_fat32_volume(img, esp_start, esp_lbas, esp_dir, label="PETRABOOT",
                                  skip_root=skip_root, kernel_override=kernel_override,
                                  leak_needles=leak_needles)

    adds = list(args.add) + collect_dir_adds(args.add_dir)
    for fn in ("LICENSE", "THIRD_PARTY_NOTICES.md"):
        p = os.path.join(ROOT, fn)
        if not os.path.isfile(p):
            sys.exit(f"error: required license file missing: {p}")
        adds.append(f"{p}=\\{fn}")
    lic_dir = os.path.join(ROOT, "licenses")
    if not os.path.isdir(lic_dir) or not os.listdir(lic_dir):
        sys.exit(f"error: required licenses directory missing or empty: {lic_dir}")
    adds += collect_dir_adds([f"{lic_dir}=\\licenses"])
    for spec in adds:
        host_p, _, dest_p = spec.partition("=")
        if os.path.isfile(host_p):
            _check_no_user_path_leak(host_p, dest_p or host_p, leak_needles)
    mkdirs = list(DEFAULT_DATA_DIRS) + list(args.mkdir)
    exfat_info = mkdisk.write_exfat_volume(
        img, data_start, data_lbas, label=args.label, add=adds, mkdir=mkdirs
    )
    img.f.close()

    mode = "test/dev (includes test programs)" if args.include_tests else (
        f"release (release kernel, excluded {len(fat_info['skipped'])} test-only files)")
    print(f"{args.out}: {total_bytes >> 20} MiB GPT raw image [{mode}]")
    print(f"  Partition 1: FAT32 ESP \"PETRABOOT\" {esp_bytes >> 20} MiB "
          f"({fat_info['files']} files, {fat_info['cluster'] // 1024} KB clusters, "
          f"{fat_info['used']}/{fat_info['clusters']} clusters used)")
    print(f"  Partition 2: exFAT     \"{args.label[:11]}\" {data_bytes >> 20} MiB "
          f"({exfat_info['cluster'] // 1024} KB clusters, "
          f"{exfat_info['used']}/{exfat_info['clusters']} clusters used)")

    if args.zip is not None:
        zip_path = args.zip if args.zip else args.out + ".zip"
        mkdisk.check_safe_output_path(zip_path)
        print(f"Compressing {zip_path} ...")
        with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
            zf.write(args.out, arcname=os.path.basename(args.out))
            for fn in ("LICENSE", "THIRD_PARTY_NOTICES.md"):
                p = os.path.join(ROOT, fn)
                if not os.path.isfile(p):
                    sys.exit(f"error: required license file missing: {p}")
                zf.write(p, arcname=fn)
            lic_dir = os.path.join(ROOT, "licenses")
            if not os.path.isdir(lic_dir) or not os.listdir(lic_dir):
                sys.exit(f"error: required licenses directory missing or empty: {lic_dir}")
            for fn in sorted(os.listdir(lic_dir)):
                p = os.path.join(lic_dir, fn)
                if os.path.isfile(p):
                    zf.write(p, arcname=f"licenses/{fn}")
        h = hashlib.sha256()
        with open(zip_path, "rb") as f:
            while True:
                chunk = f.read(1 << 20)
                if not chunk:
                    break
                h.update(chunk)
        zsz = os.path.getsize(zip_path)
        print(f"  ok  {zip_path} ({zsz / (1 << 20):.2f} MiB, SHA-256 {h.hexdigest()})")
        if not args.keep_img:
            pass  # keep .img by default unless user deletes it


def main():
    ap = argparse.ArgumentParser(description="Build a flashable dual-partition GPT USB image for PetraOS.")
    ap.add_argument("out", help="output .img path (e.g. local\\PetraOS-0.5.4-dev-usb.img)")
    ap.add_argument("--esp", default=DEFAULT_ESP, help="source ESP folder (default: build\\esp)")
    ap.add_argument("--esp-size", default="320M", help="FAT32 boot partition size (default: 320M)")
    ap.add_argument("--data-size", default="3G", help="exFAT PETRAOS data partition size (default: 3G)")
    ap.add_argument("--label", default="PETRAOS", help="exFAT data partition volume label (default: PETRAOS)")
    ap.add_argument("--add", action="append", default=[], metavar="HOSTFILE[=\\dest\\path]",
                    help="copy a host file into the PETRAOS exFAT partition")
    ap.add_argument("--add-dir", action="append", default=[], metavar="HOSTDIR[=\\dest]",
                    help="recursively copy a host directory into the PETRAOS exFAT partition")
    ap.add_argument("--mkdir", action="append", default=[], metavar="\\path",
                    help="create an extra directory on the PETRAOS exFAT partition")
    ap.add_argument("--zip", nargs="?", const="", default=None, metavar="OUT.zip",
                    help="also write a compressed .zip release archive (default: <out>.zip)")
    ap.add_argument("--include-tests", action="store_true",
                    help="include test-only programs and test kernel (default: release packaging)")
    ap.add_argument("--kernel", default=None, metavar="EFI",
                    help="override release BOOTX64.EFI path (default: build\\out\\BOOTX64-release.EFI)")
    ap.add_argument("--keep-img", action="store_true", help=argparse.SUPPRESS)
    args = ap.parse_args()
    build_usb_image(args)


if __name__ == "__main__":
    main()
