#!/usr/bin/env python3
"""Independent consistency check of an exFAT volume in a disk image.

    python tools/exfat_check.py IMAGE [--list] [--extract \\path OUTFILE]

Finds the volume (whole disk, GPT, or MBR partition of type 0x07), then
verifies, following Microsoft's exFAT file system specification:
  - the GPT headers and entry arrays (CRC32), when there is a GPT;
  - main and backup boot regions: boot sector fields, extended boot
    signatures, boot checksum;
  - the FAT media entries, the up-case table checksum;
  - every directory entry set in the tree: SetChecksum, NameHash, entry
    order and counts, names, timestamps, stream fields;
  - every cluster chain (in range, no loop, exactly as long as the data
    length, NoFatChain runs in range) and that no cluster belongs to two
    owners;
  - that the allocation bitmap marks exactly the clusters in use.
Prints "OK" or the list of problems; exit code 0 or 1.
--list prints the tree with sizes (and how each stream is allocated);
--extract copies one file's data out.
"""
import argparse, struct, sys, zlib

BAD_CHARS = set('"*/:<>?\\|')
EOC = 0xFFFFFFFF


class Checker:
    def __init__(self, path):
        self.f = open(path, "rb")
        self.f.seek(0, 2)
        self.disk_size = self.f.tell()
        self.problems = []

    def bad(self, msg):
        self.problems.append(msg)

    def pread(self, off, n):
        self.f.seek(off)
        data = self.f.read(n)
        if len(data) != n:
            raise IOError(f"read beyond the end of the image at {off:#x}")
        return data

    # ------------------------------------------------------------ locating
    def find_volume(self):
        """Byte offset and byte length (None = rest of the disk) of the volume."""
        s0 = self.pread(0, 512)
        if s0[3:11] == b"EXFAT   ":
            return 0, None
        if s0[510:512] != b"\x55\xaa":
            raise IOError("no exFAT boot sector, no MBR")
        parts = [struct.unpack_from("<B3xB3xII", s0, 446 + 16 * i) for i in range(4)]
        if any(p[1] == 0xEE for p in parts):
            return self.find_gpt()
        for _, ptype, start, count in parts:
            if ptype == 0x07 and count and self.pread(start * 512 + 3, 8) == b"EXFAT   ":
                return start * 512, count * 512
        raise IOError("no exFAT partition in the MBR")

    def gpt_header(self, lbs, lba, what):
        h = self.pread(lba * lbs, lbs)
        if h[:8] != b"EFI PART":
            self.bad(f"GPT: {what} header missing")
            return None
        hsize = struct.unpack_from("<I", h, 12)[0]
        if not 92 <= hsize <= lbs:
            self.bad(f"GPT: {what} header size {hsize}")
            return None
        crc = struct.unpack_from("<I", h, 16)[0]
        if zlib.crc32(h[:16] + b"\0\0\0\0" + h[20:hsize]) != crc:
            self.bad(f"GPT: {what} header CRC32 wrong")
        my, alt, first, last = struct.unpack_from("<QQQQ", h, 24)
        ent_lba, nent, esize, ecrc = struct.unpack_from("<QIII", h, 72)
        if my != lba:
            self.bad(f"GPT: {what} header MyLBA {my} != {lba}")
        if esize < 128 or esize % 8 or nent > 4096:
            self.bad(f"GPT: {what} header entry size/count {esize}/{nent}")
            return None
        ents = self.pread(ent_lba * lbs, nent * esize)
        if zlib.crc32(ents) != ecrc:
            self.bad(f"GPT: {what} partition entry array CRC32 wrong")
        return dict(alt=alt, first=first, last=last, ents=ents, nent=nent, esize=esize)

    def find_gpt(self):
        for lbs in (512, 4096):
            if self.pread(lbs, 8) == b"EFI PART":
                break
        else:
            raise IOError("protective MBR but no GPT header")
        self.gpt_lbs = lbs
        prim = self.gpt_header(lbs, 1, "primary")
        if prim is None:
            raise IOError("unusable GPT")
        nlba = self.disk_size // lbs
        if prim["alt"] != nlba - 1:
            self.bad(f"GPT: AlternateLBA {prim['alt']} is not the last LBA {nlba - 1}")
        back = self.gpt_header(lbs, prim["alt"], "backup") if prim["alt"] < nlba else None
        if back and back["ents"] != prim["ents"]:
            self.bad("GPT: backup partition entries differ from the primary ones")
        for i in range(prim["nent"]):
            e = prim["ents"][i * prim["esize"]:(i + 1) * prim["esize"]]
            if e[:16] == bytes(16):
                continue
            first, last = struct.unpack_from("<QQ", e, 32)
            if first < prim["first"] or last > prim["last"] or last < first:
                self.bad(f"GPT: partition {i + 1} outside the usable LBAs")
                continue
            if self.pread(first * lbs + 3, 8) == b"EXFAT   ":
                return first * lbs, (last - first + 1) * lbs
        raise IOError("no exFAT partition in the GPT")

    # ------------------------------------------------------------ boot region
    def check_boot(self, base, part_len):
        bs = self.pread(base, 512)
        shift = bs[108]
        if not 9 <= shift <= 12:
            raise IOError(f"BytesPerSectorShift {shift} out of range")
        S = 1 << shift
        self.S = S
        main = self.pread(base, 12 * S)
        backup = self.pread(base + 12 * S, 12 * S)
        for name, reg in (("main", main), ("backup", backup)):
            b = reg[:S]
            if b[0:3] != b"\xEB\x76\x90":
                self.bad(f"{name} boot sector: JumpBoot {b[0:3].hex()}")
            if b[3:11] != b"EXFAT   ":
                self.bad(f"{name} boot sector: FileSystemName {b[3:11]!r}")
            if any(b[11:64]):
                self.bad(f"{name} boot sector: MustBeZero field not zero")
            if b[510:512] != b"\x55\xaa":
                self.bad(f"{name} boot sector: BootSignature missing")
            for i in range(1, 9):
                if reg[(i + 1) * S - 4:(i + 1) * S] != b"\x00\x00\x55\xaa":
                    self.bad(f"{name} boot region: extended boot sector {i} signature missing")
            cs = 0
            for i, x in enumerate(reg[:11 * S]):
                if i in (106, 107, 112):
                    continue
                cs = ((cs >> 1) | ((cs & 1) << 31)) + x & 0xFFFFFFFF
            stored = struct.unpack_from("<%dI" % (S // 4), reg, 11 * S)
            if any(v != cs for v in stored):
                self.bad(f"{name} boot region: boot checksum wrong (computed {cs:#010x}, stored {stored[0]:#010x})")
        if main[:S] != backup[:S]:
            self.bad("main and backup boot sectors differ")

        (self.part_off, self.vol_len, self.fat_off, self.fat_len, self.heap, self.cc, self.root_first,
         _serial, rev, self.vflags, _bps, spcs, self.nfats, _drive, _pct) = struct.unpack_from(
            "<QQIIIIIIHHBBBBB", main, 64)
        if spcs > 25 - shift:
            raise IOError(f"SectorsPerClusterShift {spcs} too large")
        self.C = S << spcs
        self.spc = 1 << spcs
        if rev >> 8 != 1:
            self.bad(f"FileSystemRevision {rev >> 8}.{rev & 0xFF}")
        if self.nfats not in (1, 2):
            raise IOError(f"NumberOfFats {self.nfats}")
        if self.vflags & 2:
            self.bad("VolumeDirty flag is set")
        if self.vflags & 4:
            self.bad("MediaFailure flag is set")
        if self.vol_len < (1 << 20) // S:
            self.bad(f"VolumeLength {self.vol_len} below 1 MB")
        if part_len is not None and self.vol_len * S > part_len:
            self.bad(f"VolumeLength {self.vol_len} sectors exceeds the partition")
        if base + self.vol_len * S > self.disk_size:
            self.bad("the volume extends beyond the end of the image")
        if self.fat_off < 24:
            self.bad(f"FatOffset {self.fat_off} < 24")
        if self.fat_len * S < (self.cc + 2) * 4:
            raise IOError(f"FatLength {self.fat_len} too small for {self.cc} clusters")
        if self.heap < self.fat_off + self.fat_len * self.nfats:
            raise IOError("ClusterHeapOffset overlaps the FAT region")
        if self.cc == 0 or self.cc > min((self.vol_len - self.heap) >> spcs, 0xFFFFFFF5):
            raise IOError(f"ClusterCount {self.cc} does not fit the volume")
        if not 2 <= self.root_first <= self.cc + 1:
            raise IOError(f"FirstClusterOfRootDirectory {self.root_first} out of range")

    # ------------------------------------------------------------ clusters
    def coff(self, c):
        return self.base + (self.heap + (c - 2) * self.spc) * self.S

    def chain(self, first, length, nofat, what):
        """Clusters of a stream. length None: follow the FAT to its end (root
        directory, bitmap, up-case table)."""
        if length == 0:
            if first != 0:
                self.bad(f"{what}: DataLength 0 but FirstCluster {first}")
            return []
        if not 2 <= first <= self.cc + 1:
            self.bad(f"{what}: FirstCluster {first} out of range")
            return []
        n = None if length is None else (length + self.C - 1) // self.C
        if nofat:
            if first + n - 1 > self.cc + 1:
                self.bad(f"{what}: contiguous run {first}+{n} beyond the cluster heap")
                return []
            return list(range(first, first + n))
        out, seen, c = [], set(), first
        while True:
            if c in seen:
                self.bad(f"{what}: FAT chain loops at cluster {c}")
                return out
            seen.add(c)
            out.append(c)
            nxt = self.fat[c]
            if n is not None and len(out) == n:
                if nxt != EOC:
                    self.bad(f"{what}: FAT chain continues past its {n} clusters (entry {c} = {nxt:#x})")
                return out
            if nxt == EOC:
                if n is not None:
                    self.bad(f"{what}: FAT chain ends after {len(out)} of {n} clusters")
                return out
            if not 2 <= nxt <= self.cc + 1:
                self.bad(f"{what}: FAT entry of cluster {c} is {nxt:#x}")
                return out
            c = nxt

    def claim(self, clusters, what):
        for c in clusters:
            if self.owner[c]:
                self.bad(f"cluster {c} used twice: {self.names[self.owner[c]]} and {what}")
            else:
                self.owner[c] = len(self.names)
        self.names.append(what)

    def read_stream(self, clusters, length):
        out = bytearray()
        i = 0
        while i < len(clusters) and len(out) < length:
            j = i                                       # merge contiguous clusters into one read
            while j + 1 < len(clusters) and clusters[j + 1] == clusters[j] + 1:
                j += 1
            out += self.pread(self.coff(clusters[i]), (j - i + 1) * self.C)
            i = j + 1
        return bytes(out[:length])

    # ------------------------------------------------------------ directories
    def up(self, ch):
        return self.upcase[ch] if ch < len(self.upcase) else ch

    def check_ts(self, ts, ms10, what):
        sec2, mi, hr = ts & 31, ts >> 5 & 63, ts >> 11 & 31
        day, mon = ts >> 16 & 31, ts >> 21 & 15
        if sec2 > 29 or mi > 59 or hr > 23 or not 1 <= day <= 31 or not 1 <= mon <= 12 or ms10 > 199:
            self.bad(f"{what}: invalid timestamp {ts:#010x}/{ms10}")

    def parse_dir(self, data, path, is_root):
        """Yield (name, attr, first, length, valid, nofat) of every file entry set."""
        n = len(data) // 32
        ents = [data[i * 32:(i + 1) * 32] for i in range(n)]
        names_seen = set()
        i, end = 0, False
        while i < n:
            e = ents[i]
            t = e[0]
            if end:
                if t != 0:
                    self.bad(f"{path}: entry {i} (type {t:#04x}) after the end-of-directory marker")
                i += 1
                continue
            if t == 0:
                end = True
                i += 1
                continue
            if not t & 0x80:
                i += 1
                continue
            if t == 0x85:
                sc = e[1]
                if not 2 <= sc <= 18 or i + sc >= n:
                    self.bad(f"{path}: entry {i}: file entry with SecondaryCount {sc}")
                    i += 1
                    continue
                setb = b"".join(ents[i:i + sc + 1])
                cs = 0
                for k, x in enumerate(setb):
                    if k in (2, 3):
                        continue
                    cs = ((cs >> 1) | ((cs & 1) << 15)) + x & 0xFFFF
                if cs != struct.unpack_from("<H", e, 2)[0]:
                    self.bad(f"{path}: entry {i}: SetChecksum wrong")
                attr = struct.unpack_from("<H", e, 4)[0]
                ts = struct.unpack_from("<III", e, 8)
                for k, what in ((0, "create"), (1, "modify")):
                    self.check_ts(ts[k], e[20 + k], f"{path}: entry {i} {what}")
                self.check_ts(ts[2], 0, f"{path}: entry {i} access")
                st = ents[i + 1]
                if st[0] != 0xC0:
                    self.bad(f"{path}: entry {i}: no stream extension after the file entry")
                    i += 1
                    continue
                flags, nlen, nhash = st[1], st[3], struct.unpack_from("<H", st, 4)[0]
                valid, first, length = struct.unpack_from("<Q4xIQ", st, 8)
                nn = (nlen + 14) // 15
                if nlen == 0 or nn > sc - 1:
                    self.bad(f"{path}: entry {i}: NameLength {nlen} with SecondaryCount {sc}")
                    i += 1 + sc
                    continue
                chars = []
                for k in range(nn):
                    ne = ents[i + 2 + k]
                    if ne[0] != 0xC1:
                        self.bad(f"{path}: entry {i}: file name entry {k} has type {ne[0]:#04x}")
                    chars += struct.unpack_from("<15H", ne, 2)
                chars = chars[:nlen]
                name = "".join(chr(c) for c in chars)
                for k in range(i + 2 + nn, i + 1 + sc):
                    tt = ents[k][0]
                    if tt & 0xC0 != 0xC0 or not tt & 0x20:
                        self.bad(f"{path}: entry {i}: unexpected secondary entry {tt:#04x}")
                    elif tt == 0xE1:                    # vendor allocation: owns clusters
                        vf, vfirst, vlen = ents[k][1], *struct.unpack_from("<IQ", ents[k], 20)
                        self.claim(self.chain(vfirst, vlen, bool(vf & 2), f"{path}\\{name} vendor"),
                                   f"{path}\\{name} vendor")
                if any(c < 0x20 or chr(c) in BAD_CHARS for c in chars) or name in (".", ".."):
                    self.bad(f"{path}: invalid file name {name!r}")
                h = 0
                for c in chars:
                    u = self.up(c)
                    for x in (u & 0xFF, u >> 8):
                        h = ((h >> 1) | ((h & 1) << 15)) + x & 0xFFFF
                if h != nhash:
                    self.bad(f"{path}\\{name}: NameHash {nhash:#06x}, expected {h:#06x}")
                key = tuple(self.up(c) for c in chars)
                if key in names_seen:
                    self.bad(f"{path}\\{name}: duplicate name")
                names_seen.add(key)
                if not flags & 1 and (first or length):
                    self.bad(f"{path}\\{name}: AllocationPossible clear but clusters given")
                if valid > length:
                    self.bad(f"{path}\\{name}: ValidDataLength {valid} > DataLength {length}")
                if attr & 0x10:
                    if length % self.C or valid != length or length > 256 << 20:
                        self.bad(f"{path}\\{name}: directory DataLength {length} / ValidDataLength {valid}")
                yield name, attr, first, length, valid, bool(flags & 2)
                i += 1 + sc
                continue
            if t in (0x81, 0x82, 0x83, 0xA0) and is_root:
                i += 1
                continue
            if 0xA0 <= t <= 0xBF:                       # benign primary: skip it and its secondaries
                i += 1 + e[1]
                continue
            self.bad(f"{path}: entry {i}: unexpected entry type {t:#04x}")
            i += 1

    # ------------------------------------------------------------ main
    def run(self, list_tree=False, extract=None):
        self.base, part_len = self.find_volume()
        self.check_boot(self.base, part_len)
        S = self.S
        active = (self.vflags & 1) if self.nfats == 2 else 0
        fat_bytes = self.pread(self.base + (self.fat_off + active * self.fat_len) * S, (self.cc + 2) * 4)
        self.fat = struct.unpack("<%dI" % (self.cc + 2), fat_bytes)
        if self.fat[0] != 0xFFFFFFF8:
            self.bad(f"FAT[0] = {self.fat[0]:#x}, expected 0xfffffff8")
        if self.fat[1] != 0xFFFFFFFF:
            self.bad(f"FAT[1] = {self.fat[1]:#x}, expected 0xffffffff")
        self.owner = [0] * (self.cc + 2)
        self.names = ["(none)"]
        self.free = 0

        root_cl = self.chain(self.root_first, None, False, "root directory")
        self.claim(root_cl, "root directory")
        root = self.read_stream(root_cl, len(root_cl) * self.C)
        bitmaps, upc, labels = [], [], []
        for i in range(len(root) // 32):
            e = root[i * 32:(i + 1) * 32]
            if e[0] == 0:
                break
            if e[0] == 0x81:
                bitmaps.append(e)
            elif e[0] == 0x82:
                upc.append(e)
            elif e[0] == 0x83:
                labels.append(e)
        if len(bitmaps) != self.nfats:
            raise IOError(f"{len(bitmaps)} allocation bitmap entries for {self.nfats} FAT(s)")
        if len(upc) != 1:
            raise IOError(f"{len(upc)} up-case table entries")
        if len(labels) > 1:
            self.bad(f"{len(labels)} volume label entries")
        self.label = ""
        if labels:
            cnt = labels[0][1]
            if cnt > 11:
                self.bad(f"volume label length {cnt}")
            self.label = labels[0][2:2 + 2 * min(cnt, 11)].decode("utf-16-le", "replace")

        bm = None
        for e in bitmaps:
            bflags, first, length = e[1], *struct.unpack_from("<IQ", e, 20)
            cl = self.chain(first, None, False, "allocation bitmap")
            self.claim(cl, "allocation bitmap")
            if length != (self.cc + 7) // 8:
                self.bad(f"allocation bitmap DataLength {length}, expected {(self.cc + 7) // 8}")
            if len(cl) != (length + self.C - 1) // self.C:
                self.bad(f"allocation bitmap: {len(cl)} clusters for {length} bytes")
            if (bflags & 1) == active and len(cl) * self.C >= (self.cc + 7) // 8:
                bm = self.read_stream(cl, (self.cc + 7) // 8)
        csum, first, length = struct.unpack_from("<I12xIQ", upc[0], 4)
        cl = self.chain(first, None, False, "up-case table")
        self.claim(cl, "up-case table")
        if len(cl) != (length + self.C - 1) // self.C:
            self.bad(f"up-case table: {len(cl)} clusters for {length} bytes")
        if length > 0x20000:
            self.bad(f"up-case table DataLength {length}")
        table = self.read_stream(cl, min(length, 0x20000))
        length = len(table)
        cs = 0
        for x in table:
            cs = ((cs >> 1) | ((cs & 1) << 31)) + x & 0xFFFFFFFF
        if cs != csum:
            self.bad(f"up-case table checksum {cs:#010x}, entry says {csum:#010x}")
        self.upcase = []
        vals = struct.unpack("<%dH" % (length // 2), table[:length // 2 * 2])
        k = 0
        while k < len(vals) and len(self.upcase) < 0x10000:
            if vals[k] == 0xFFFF and k + 1 < len(vals):
                start = len(self.upcase)
                self.upcase += range(start, min(0x10000, start + vals[k + 1]))
                k += 2
            else:
                self.upcase.append(vals[k])
                k += 1

        # the tree, depth first
        files = self.files = {}
        stack = [("", root, True)]
        while stack:
            path, data, is_root = stack.pop()
            for name, attr, first, length, valid, nofat in self.parse_dir(data, path or "\\", is_root):
                full = path + "\\" + name
                cl = self.chain(first, length, nofat, full)
                self.claim(cl, full)
                files[full.upper()] = (full, attr, length, valid, cl, nofat)
                if attr & 0x10:
                    stack.append((full, self.read_stream(cl, length), False))

        # bitmap against the clusters in use
        if bm is not None:
            mism = 0
            for c in range(2, self.cc + 2):
                inuse = bool(bm[(c - 2) >> 3] >> ((c - 2) & 7) & 1)
                if inuse != bool(self.owner[c]):
                    mism += 1
                    if mism <= 20:
                        self.bad(f"cluster {c}: bitmap says {'used' if inuse else 'free'}, "
                                 f"{'owned by ' + self.names[self.owner[c]] if self.owner[c] else 'not used by anything'}")
            if mism > 20:
                self.bad(f"... {mism} bitmap mismatches in all")
            self.free = sum(1 for c in range(2, self.cc + 2) if not self.owner[c])

        if list_tree:
            print(f'volume "{self.label}": {self.cc} clusters of {self.C} bytes, {self.free} free')
            for key in sorted(files):
                full, attr, length, valid, cl, nofat = files[key]
                runs = 1 + sum(1 for a, b in zip(cl, cl[1:]) if b != a + 1)
                how = "" if not cl else "  [contiguous]" if nofat else f"  [FAT chain, {runs} run{'s' if runs > 1 else ''}]"
                print(f"{'<DIR>' if attr & 0x10 else length:>14}  {full}{how}")
        if extract:
            src, out = extract
            ent = files.get(("\\" + src.replace("/", "\\").strip("\\")).upper())
            if not ent or ent[1] & 0x10:
                raise IOError(f"--extract: no file {src}")
            full, attr, length, valid, cl, _ = ent
            data = self.read_stream(cl, min(valid, length)) if valid else b""
            with open(out, "wb") as f:
                f.write(data)
                if length > len(data):
                    f.seek(length - 1)
                    f.write(b"\0")
        return not self.problems


def main():
    ap = argparse.ArgumentParser(description="Check an exFAT volume in a disk image.")
    ap.add_argument("image")
    ap.add_argument("--list", action="store_true", help="print the tree with sizes")
    ap.add_argument("--extract", nargs=2, metavar=("PATH", "OUTFILE"))
    args = ap.parse_args()
    sys.stdout.reconfigure(errors="backslashreplace")      # names may hold any UTF-16 character
    ck = Checker(args.image)
    try:
        ok = ck.run(args.list, args.extract)
    except IOError as e:
        ck.bad(f"fatal: {e}")
        ok = False
    except (IndexError, KeyError, ValueError, struct.error, OverflowError, MemoryError) as e:
        ck.bad(f"fatal: the volume is too damaged to go on ({e!r})")
        ok = False
    if ok:
        print("OK")
        return 0
    for p in ck.problems[:200]:
        print(p)
    if len(ck.problems) > 200:
        print(f"... {len(ck.problems)} problems in all")
    return 1


if __name__ == "__main__":
    sys.exit(main())
