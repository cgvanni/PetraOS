#!/usr/bin/env python3
"""Internal-drive safety verification in QEMU (disk images only).

Exercises internal-drive safety on both NVMe and SATA (AHCI):
  1. Normal use + perf flush count and throughput (NVMe and SATA) + exfat_check.py
  2. Power cut during active writes (NVMe and SATA): kill QEMU mid-write, verify
     with exfat_check.py that zero structural corruption occurred (only VolumeDirty
     and harmless leaked-cluster bitmap entries are allowed), then re-boot and
     verify committed data survives intact.
  3. Slow drive (NVMe and SATA): QEMU write-throttled drive where a single write
     command takes > 5 s (exceeding the old 5 s timeout), verifying the new
     30 s I/O / 60 s flush limits keep the drive alive and exfat_check.py passes.
  4. Boot-disk selection for C: with two PETRAOS disks (GPT and MBR, in both
     orders), boot disk with no PETRAOS + 1 other (mounts the other), boot disk
     with no PETRAOS + 2 others (refuses), copied GPT/MBR sticks with duplicate
     partition IDs (refuses), and kexec preservation of boot partition ID.

Usage:
    python tests/suite/disk_safety_test.py [-v] [--only NAME ...]
"""
import argparse
import hashlib
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tests", "suite"))
sys.path.insert(0, os.path.join(ROOT, "tools"))

from common import PROMPT, QEMU_DIR
from machine import Serial
import exfat_check
import mkdisk
import mkusb_img

QEMU = os.path.join(QEMU_DIR, "qemu-system-x86_64.exe")
OVMF_CODE = os.path.join(QEMU_DIR, "share", "edk2-x86_64-code.fd")
OVMF_VARS = os.path.join(QEMU_DIR, "share", "edk2-i386-vars.fd")
ESP_DIR = os.path.join(ROOT, "build", "esp")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def make_mini_esp(dst):
    """Build a minimal ESP tree (~4 MB) for fast bootable GPT/MBR test disks."""
    if os.path.exists(dst):
        shutil.rmtree(dst)
    os.makedirs(os.path.join(dst, "EFI", "BOOT"), exist_ok=True)
    shutil.copyfile(
        os.path.join(ESP_DIR, "EFI", "BOOT", "BOOTX64.EFI"),
        os.path.join(dst, "EFI", "BOOT", "BOOTX64.EFI"),
    )
    for name in ("ntdll.dll", "ucrtbase.dll", "cat.exe", "dir.exe", "disktest.exe", "readme.txt"):
        src = os.path.join(ESP_DIR, name)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(dst, name))


def make_exfat_disk(path, size="128M", adds=()):
    """Create a GPT disk with one exFAT PETRAOS partition."""
    if os.path.exists(path):
        os.remove(path)
    cmd = [sys.executable, os.path.join(ROOT, "tools", "mkdisk.py"), path, "--size", size, "--label", "PETRAOS"]
    for spec in adds:
        cmd += ["--add", spec]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"mkdisk.py failed: {r.stdout}\n{r.stderr}")


def make_bootable_gpt(path, mini_esp, marker_text=None, include_petraos=True, extra_adds=(), esp_mb=48, data_mb=32):
    """Create a bootable GPT disk with Partition 1 = FAT32 ESP and optional Partition 2 = PETRAOS exFAT."""
    if os.path.exists(path):
        os.remove(path)
    S = 512
    align = (1 << 20) // S
    esp_lbas = (esp_mb << 20) // S
    data_lbas = (data_mb << 20) // S if include_petraos else 0
    esp_start = align
    esp_end = esp_start + esp_lbas - 1
    parts = [(mkusb_img.GUID_EFI_SYSTEM, esp_start, esp_end, "PETRABOOT")]
    if include_petraos:
        data_start = ((esp_end + 1 + align - 1) // align) * align
        data_end = data_start + data_lbas - 1
        total_lbas = data_end + 1 + align
        parts.append((mkusb_img.GUID_BASIC_DATA, data_start, data_end, "PETRAOS"))
    else:
        total_lbas = esp_end + 1 + align

    img = mkdisk.Image(path, total_lbas * S, S)
    tmp = None
    try:
        mkusb_img.write_fat32_volume(img, esp_start, esp_lbas, mini_esp, label="PETRABOOT")
        if include_petraos:
            adds = list(extra_adds)
            if marker_text is not None:
                tmp = path + ".marker"
                with open(tmp, "wb") as f:
                    f.write((marker_text + "\n").encode("ascii"))
                adds.append(f"{tmp}=\\which.txt")
            mkdisk.write_exfat_volume(img, data_start, data_lbas, label="PETRAOS", add=adds)
        mkusb_img.write_gpt_multi(img, parts)
    finally:
        img.f.close()
        if tmp and os.path.exists(tmp):
            os.remove(tmp)


def make_bootable_mbr(path, mini_esp, disk_sig, marker_text=None, include_petraos=True, esp_mb=48, data_mb=32):
    """Create a bootable MBR disk with a specific 32-bit disk signature at LBA 0 [440..443]."""
    if os.path.exists(path):
        os.remove(path)
    S = 512
    align = (1 << 20) // S
    esp_lbas = (esp_mb << 20) // S
    data_lbas = (data_mb << 20) // S if include_petraos else 0
    esp_start = align
    data_start = esp_start + esp_lbas
    total_lbas = data_start + data_lbas + align

    img = mkdisk.Image(path, total_lbas * S, S)
    tmp = None
    try:
        mkusb_img.write_fat32_volume(img, esp_start, esp_lbas, mini_esp, label="PETRABOOT")
        if include_petraos:
            adds = []
            if marker_text is not None:
                tmp = path + ".marker"
                with open(tmp, "wb") as f:
                    f.write((marker_text + "\n").encode("ascii"))
                adds.append(f"{tmp}=\\which.txt")
            mkdisk.write_exfat_volume(img, data_start, data_lbas, label="PETRAOS", add=adds)

        mbr = bytearray(S)
        struct.pack_into("<I", mbr, 440, disk_sig)
        # Partition 1: active FAT32 LBA (0x0C)
        mbr[446:462] = struct.pack("<B3sB3sII", 0x80, b"\xFE\xFF\xFF", 0x0C, b"\xFE\xFF\xFF", esp_start, esp_lbas)
        if include_petraos:
            # Partition 2: exFAT (0x07)
            mbr[462:478] = struct.pack("<B3sB3sII", 0x00, b"\xFE\xFF\xFF", 0x07, b"\xFE\xFF\xFF", data_start, data_lbas)
        mbr[510:512] = b"\x55\xAA"
        img.write(0, bytes(mbr))
    finally:
        img.f.close()
        if tmp and os.path.exists(tmp):
            os.remove(tmp)


class QemuSession:
    def __init__(self, extra_args, workdir, verbose=False, use_vvfat_esp=True, boot_timeout=90):
        self.verbose = verbose
        self.boot_timeout = boot_timeout
        self.vars_fd = os.path.join(workdir, f"vars-{uuid.uuid4().hex[:8]}.fd")
        shutil.copyfile(OVMF_VARS, self.vars_fd)
        self.srv = socket.socket()
        self.srv.bind(("127.0.0.1", 0))
        self.srv.listen(1)
        port = self.srv.getsockname()[1]

        cmd = [
            QEMU, "-machine", "q35", "-m", "512M", "-smp", "2", "-cpu", "max",
            "-net", "none", "-display", "none", "-rtc", "base=localtime",
            "-drive", f"if=pflash,format=raw,readonly=on,file={OVMF_CODE}",
            "-drive", f"if=pflash,format=raw,file={self.vars_fd}",
            "-serial", f"tcp:127.0.0.1:{port}",
        ]
        if use_vvfat_esp:
            cmd += ["-drive", f"format=raw,file=fat:rw:{ESP_DIR}"]
        cmd += extra_args
        self.proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL)
        self.conn = None
        self.ser = None

    def start(self):
        self.srv.settimeout(30)
        self.conn, _ = self.srv.accept()
        self.ser = Serial(self.conn, self.verbose)
        boot_log = self.ser.read_until(PROMPT, self.boot_timeout)
        if boot_log is None:
            raise RuntimeError("timed out waiting for shell prompt:\n" + self.ser.buf)
        return boot_log

    def run(self, command, timeout=60):
        self.ser.send(command.encode("ascii") + b"\r")
        out = self.ser.read_until(PROMPT, timeout)
        if out is None:
            raise RuntimeError(f"command {command!r} timed out:\n" + self.ser.buf)
        return out

    def kill_hard(self):
        """Abruptly terminate QEMU (simulating a hard power cut)."""
        self.proc.kill()
        self.proc.wait()

    def close(self):
        try:
            self.proc.terminate()
            self.proc.wait(timeout=5)
        except Exception:
            try:
                self.proc.kill()
                self.proc.wait(timeout=5)
            except Exception:
                pass
        for s in (self.conn, self.srv):
            if s:
                try:
                    s.close()
                except Exception:
                    pass
        if os.path.exists(self.vars_fd):
            try:
                os.remove(self.vars_fd)
            except Exception:
                pass


def run_exfat_check_strict(img_path):
    ck = exfat_check.Checker(img_path)
    ok = ck.run()
    return ok, ck.problems


def run_exfat_check_powercut(img_path):
    """Verify a power-cut exFAT image has ZERO structural corruption.

    On a power cut while VolumeDirty == 1, the ONLY benign findings allowed by
    exFAT write ordering are:
      - VolumeDirty flag is set
      - main and backup boot sectors differ (solely because VolumeDirty is set)
      - leaked clusters (bitmap says used, not used by anything)
    Any dangling cluster (bitmap says free, owned by ...), cross-linked cluster
    (used twice), bad FAT chain, bad SetChecksum/NameHash, or fatal error FAILS.
    """
    ck = exfat_check.Checker(img_path)
    try:
        ck.run()
    except Exception as e:
        return False, [f"fatal: {e}"], []

    benign = []
    fatal = []
    for p in ck.problems:
        if p in ("VolumeDirty flag is set", "main and backup boot sectors differ"):
            benign.append(p)
        elif "bitmap says used, not used by anything" in p:
            benign.append(p)
        elif p.startswith("... ") and p.endswith(" bitmap mismatches in all"):
            benign.append(p)
        else:
            fatal.append(p)

    # Double-check ALL bitmap clusters directly (Checker caps printed mismatches at 20).
    if not fatal and hasattr(ck, "owner"):
        base, _ = ck.find_volume()
        S = ck.S
        active = (ck.vflags & 1) if ck.nfats == 2 else 0
        root_cl = ck.chain(ck.root_first, None, False, "root")
        root = ck.read_stream(root_cl, len(root_cl) * ck.C)
        bm = None
        for i in range(len(root) // 32):
            e = root[i * 32:(i + 1) * 32]
            if e[0] == 0:
                break
            if e[0] == 0x81 and (e[1] & 1) == active:
                first, length = struct.unpack_from("<IQ", e, 20)
                cl = ck.chain(first, None, False, "bitmap")
                bm = ck.read_stream(cl, (ck.cc + 7) // 8)
                break
        if bm is not None:
            for c in range(2, ck.cc + 2):
                inuse = bool(bm[(c - 2) >> 3] >> ((c - 2) & 7) & 1)
                if ck.owner[c] and not inuse:
                    fatal.append(f"cluster {c}: bitmap says free, owned by {ck.names[ck.owner[c]]}")
                    break

    return len(fatal) == 0, fatal, benign


def bus_device_args(bus, drive_id, img_path, extra_drive="", bootindex=None):
    drv = f"file={img_path},format=raw,if=none,id={drive_id}" + ("," + extra_drive if extra_drive else "")
    bi = f",bootindex={bootindex}" if bootindex is not None else ""
    if bus == "nvme":
        return ["-drive", drv, "-device", f"nvme,drive={drive_id},serial={drive_id}{bi}"]
    if bus == "sata":
        # Q35 ICH9 AHCI: ide.0 is used by fat:rw when vvfat is present, so pick ide.1 or ide.2.
        unit = "ide.1" if drive_id.endswith("0") or drive_id == "d0" else "ide.2"
        return ["-drive", drv, "-device", f"ide-hd,drive={drive_id},bus={unit}{bi}"]
    raise ValueError(bus)


def test_normal(workdir, bus, verbose):
    img = os.path.join(workdir, f"normal-{bus}.img")
    make_exfat_disk(img, size="128M")
    args = bus_device_args(bus, "d0", img)
    q = QemuSession(args, workdir, verbose=verbose)
    try:
        boot_log = q.start()
        want_dev = "nvme0" if bus == "nvme" else "sata1"
        if want_dev not in boot_log and ("nvme" if bus == "nvme" else "sata") not in boot_log:
            raise AssertionError(f"expected {bus} mount in boot log:\n{boot_log}")
        q.run("perf start")
        out = q.run("disktest C:\\test", timeout=240)
        if "disktest: PASS" not in out or "FAIL" in out or "PANIC" in out:
            raise AssertionError(f"disktest failed on {bus}:\n{out}")
        perf_out = q.run("perf stop")
    finally:
        q.close()

    ok, probs = run_exfat_check_strict(img)
    if not ok:
        raise AssertionError(f"exfat_check failed on {bus}: {probs[:10]}")

    rate_line = next((l.strip() for l in out.splitlines() if "wrote 9 MB" in l), "")
    disk_line = next((l.strip() for l in perf_out.splitlines() if l.strip().startswith("Disk")), "")
    flush_line = next((l.strip() for l in perf_out.splitlines() if "flushes," in l), "")
    return f"{rate_line}; {disk_line} {flush_line}"


def test_powercut(workdir, bus, verbose):
    img = os.path.join(workdir, f"powercut-{bus}.img")
    marker = os.path.join(workdir, "committed.txt")
    with open(marker, "wb") as f:
        f.write(b"COMMITTED_BEFORE_POWER_CUT_OK\n")
    make_exfat_disk(img, size="128M", adds=[f"{marker}=\\committed.txt"])

    # Phase 1: run continuous active writes (`disktest -loop`) and cut power mid-write.
    args = bus_device_args(bus, "d0", img)
    q = QemuSession(args, workdir, verbose=verbose)
    try:
        q.start()
        q.ser.send(b"disktest -loop C:\\loop.bin\r")
        time.sleep(2.5)
        q.kill_hard()
    finally:
        q.close()

    # Phase 2: structural check with tools/exfat_check.py.
    ok, fatal, benign = run_exfat_check_powercut(img)
    if not ok:
        raise AssertionError(f"power-cut corruption on {bus}: {fatal[:10]}")

    # Phase 3: reboot with the same image and verify committed file survives intact.
    q2 = QemuSession(args, workdir, verbose=verbose)
    try:
        boot_log = q2.start()
        out = q2.run("cat C:\\committed.txt")
        if "COMMITTED_BEFORE_POWER_CUT_OK" not in out or "PANIC" in out:
            raise AssertionError(f"post-powercut read failed on {bus}:\n{boot_log}\n{out}")
        dir_out = q2.run("dir C:\\")
        if "committed.txt" not in dir_out or "PANIC" in dir_out:
            raise AssertionError(f"post-powercut dir failed on {bus}:\n{dir_out}")
    finally:
        q2.close()

    return f"0 structural errors ({len(benign)} benign crash findings: {', '.join(benign[:3]) or 'clean'})"


def test_slow_drive(workdir, bus, verbose):
    """Throttle write bandwidth so a single 64 KB write takes ~8 s (> old 5 s timeout)."""
    img = os.path.join(workdir, f"slow-{bus}.img")
    src = os.path.join(workdir, "slow_src.bin")
    payload = bytes((i * 37 + 11) & 0xFF for i in range(65536))
    with open(src, "wb") as f:
        f.write(payload)
    make_exfat_disk(img, size="64M", adds=[f"{src}=\\src.bin"])

    # 8 KB/s write cap: one 64 KB write command takes ~8 seconds (> old 5 s limit).
    throttle = "throttling.bps-write=8192,throttling.bps-write-max=8192"
    args = bus_device_args(bus, "d0", img, extra_drive=throttle)
    q = QemuSession(args, workdir, verbose=verbose)
    try:
        q.start()
        t0 = time.time()
        out = q.run("copy C:\\src.bin C:\\dst.bin", timeout=90)
        dt = time.time() - t0
        if "65536 bytes copied" not in out or "disabled" in out or "PANIC" in out:
            raise AssertionError(f"slow-drive copy failed on {bus} ({dt:.1f}s):\n{out}")
        dmesg = q.run("dmesg")
        if "controller disabled" in dmesg or "port disabled" in dmesg:
            raise AssertionError(f"slow drive was wrongly disabled on {bus}:\n{dmesg}")
        dir_out = q.run("dir C:\\dst.bin")
        if "65536 bytes" not in dir_out:
            raise AssertionError(f"slow-drive dst.bin missing on {bus}:\n{dir_out}")
    finally:
        q.close()

    ok, probs = run_exfat_check_strict(img)
    if not ok:
        raise AssertionError(f"slow-drive exfat_check failed on {bus}: {probs[:10]}")
    # Verify extracted bytes match byte-for-byte.
    out_bin = os.path.join(workdir, f"slow-out-{bus}.bin")
    ck = exfat_check.Checker(img)
    ck.run(extract=("\\dst.bin", out_bin))
    with open(out_bin, "rb") as f:
        if f.read() != payload:
            raise AssertionError(f"slow-drive payload mismatch on {bus}")
    return f"64 KB write completed in {dt:.1f}s (>5s old limit), drive stayed healthy, bytes verified"


def test_boot_disk_selection(workdir, mini_esp, verbose):
    results = []

    # --- 1. Two GPT PETRAOS disks: boot from NVMe (NVMe=boot, SATA=other) + kexec preservation ---
    efi_src = os.path.join(ESP_DIR, "EFI", "BOOT", "BOOTX64.EFI")
    gpt_nvme = os.path.join(workdir, "gpt-nvme.img")
    gpt_sata = os.path.join(workdir, "gpt-sata.img")
    make_bootable_gpt(gpt_nvme, mini_esp, marker_text="DISK_GPT_NVME", include_petraos=True,
                      extra_adds=[f"{efi_src}=\\BOOTX64.EFI"])
    make_bootable_gpt(gpt_sata, mini_esp, marker_text="DISK_GPT_SATA", include_petraos=True)
    sata_sha0 = sha256_file(gpt_sata)

    args = (
        bus_device_args("nvme", "d0", gpt_nvme, bootindex=1)
        + bus_device_args("sata", "d1", gpt_sata, bootindex=2)
    )
    q = QemuSession(args, workdir, verbose=verbose, use_vvfat_esp=False)
    try:
        boot_log = q.start()
        out = q.run("cat C:\\which.txt")
        if "DISK_GPT_NVME" not in out:
            raise AssertionError(f"GPT boot=NVMe mounted wrong disk:\n{boot_log}\n{out}")
        # Hot-reload via kexec and verify boot partition ID is preserved across kexec.
        q.ser.send(b"reload C:\\BOOTX64.EFI\r")
        klog = q.ser.read_until(PROMPT, 90)
        if klog is None:
            raise AssertionError(f"kexec reload timed out:\n{q.ser.buf}")
        out2 = q.run("cat C:\\which.txt")
        if "DISK_GPT_NVME" not in out2:
            raise AssertionError(f"post-kexec mounted wrong disk:\n{klog}\n{out2}")
    finally:
        q.close()
    if sha256_file(gpt_sata) != sata_sha0:
        raise AssertionError("GPT boot=NVMe (+kexec) modified non-boot SATA disk!")
    results.append("GPT boot=NVMe + kexec -> mounted NVMe, SATA untouched")

    # --- 2. Two GPT PETRAOS disks, reverse order: boot from SATA (SATA=boot, NVMe=other) ---
    nvme_sha0 = sha256_file(gpt_nvme)
    args = (
        bus_device_args("nvme", "d0", gpt_nvme, bootindex=2)
        + bus_device_args("sata", "d1", gpt_sata, bootindex=1)
    )
    q = QemuSession(args, workdir, verbose=verbose, use_vvfat_esp=False)
    try:
        boot_log = q.start()
        out = q.run("cat C:\\which.txt")
        if "DISK_GPT_SATA" not in out:
            raise AssertionError(f"GPT boot=SATA mounted wrong disk:\n{boot_log}\n{out}")
    finally:
        q.close()
    if sha256_file(gpt_nvme) != nvme_sha0:
        raise AssertionError("GPT boot=SATA modified non-boot NVMe disk!")
    results.append("GPT boot=SATA -> mounted SATA, NVMe untouched")

    # --- 3. Boot disk has NO PETRAOS + 1 other PETRAOS disk -> mounts the only other one ---
    gpt_esponly = os.path.join(workdir, "gpt-esponly.img")
    make_bootable_gpt(gpt_esponly, mini_esp, include_petraos=False)
    args = (
        bus_device_args("nvme", "d0", gpt_esponly, bootindex=1)
        + bus_device_args("sata", "d1", gpt_sata, bootindex=2)
    )
    q = QemuSession(args, workdir, verbose=verbose, use_vvfat_esp=False)
    try:
        boot_log = q.start()
        out = q.run("cat C:\\which.txt")
        if "DISK_GPT_SATA" not in out:
            raise AssertionError(f"GPT ESP-only + 1 other did not mount the single other:\n{boot_log}\n{out}")
    finally:
        q.close()
    results.append("GPT ESP-only + 1 other -> mounted only other")

    # --- 4. Boot disk has NO PETRAOS + 2 other PETRAOS disks -> refuses to mount any ---
    nvme_sha1 = sha256_file(gpt_nvme)
    sata_sha1 = sha256_file(gpt_sata)
    args = (
        bus_device_args("nvme", "d0", gpt_esponly, bootindex=1)
        + bus_device_args("sata", "d1", gpt_sata, bootindex=2)
        + ["-drive", f"file={gpt_nvme},format=raw,if=none,id=d2", "-device", "nvme,drive=d2,serial=d2,bootindex=3"]
    )
    q = QemuSession(args, workdir, verbose=verbose, use_vvfat_esp=False)
    try:
        boot_log = q.start()
        if "REFUSING to mount any" not in boot_log or "boot disk has no PETRAOS volume" not in boot_log:
            raise AssertionError(f"ESP-only + 2 others should refuse:\n{boot_log}")
        out = q.run("dir C:\\")
        if "which.txt" in out:
            raise AssertionError(f"C: should not be mounted:\n{out}")
    finally:
        q.close()
    if sha256_file(gpt_nvme) != nvme_sha1 or sha256_file(gpt_sata) != sata_sha1:
        raise AssertionError("ESP-only + 2 others modified a disk!")
    results.append("GPT ESP-only + 2 others -> refused to mount")

    # --- 5. Copied GPT sticks (identical boot partition GUID, both PETRAOS) -> refuses ---
    gpt_clone = os.path.join(workdir, "gpt-clone.img")
    shutil.copyfile(gpt_nvme, gpt_clone)
    clone_sha0 = sha256_file(gpt_clone)
    args = (
        bus_device_args("nvme", "d0", gpt_nvme, bootindex=1)
        + bus_device_args("sata", "d1", gpt_clone, bootindex=2)
    )
    q = QemuSession(args, workdir, verbose=verbose, use_vvfat_esp=False)
    try:
        boot_log = q.start()
        if "duplicate boot partition ID across disks" not in boot_log or "REFUSING to mount any" not in boot_log:
            raise AssertionError(f"Copied GPT sticks should refuse:\n{boot_log}")
        out = q.run("dir C:\\")
        if "which.txt" in out:
            raise AssertionError(f"Copied GPT sticks mounted C:!\n{out}")
    finally:
        q.close()
    if sha256_file(gpt_nvme) != nvme_sha1 or sha256_file(gpt_clone) != clone_sha0:
        raise AssertionError("Copied GPT sticks modified a disk!")
    results.append("Copied GPT sticks -> refused (duplicate ID)")

    # --- 6. Two MBR PETRAOS disks in both orders ---
    mbr_a = os.path.join(workdir, "mbr-a.img")
    mbr_b = os.path.join(workdir, "mbr-b.img")
    make_bootable_mbr(mbr_a, mini_esp, 0xA1B2C3D4, marker_text="DISK_MBR_A")
    make_bootable_mbr(mbr_b, mini_esp, 0x11223344, marker_text="DISK_MBR_B")
    mbr_b_sha0 = sha256_file(mbr_b)

    args = (
        bus_device_args("nvme", "d0", mbr_a, bootindex=1)
        + bus_device_args("sata", "d1", mbr_b, bootindex=2)
    )
    q = QemuSession(args, workdir, verbose=verbose, use_vvfat_esp=False)
    try:
        boot_log = q.start()
        out = q.run("cat C:\\which.txt")
        if "DISK_MBR_A" not in out:
            raise AssertionError(f"MBR boot=A mounted wrong disk:\n{boot_log}\n{out}")
    finally:
        q.close()
    if sha256_file(mbr_b) != mbr_b_sha0:
        raise AssertionError("MBR boot=A modified disk B!")

    mbr_a_sha0 = sha256_file(mbr_a)
    args = (
        bus_device_args("nvme", "d0", mbr_a, bootindex=2)
        + bus_device_args("sata", "d1", mbr_b, bootindex=1)
    )
    q = QemuSession(args, workdir, verbose=verbose, use_vvfat_esp=False)
    try:
        boot_log = q.start()
        out = q.run("cat C:\\which.txt")
        if "DISK_MBR_B" not in out:
            raise AssertionError(f"MBR boot=B mounted wrong disk:\n{boot_log}\n{out}")
    finally:
        q.close()
    if sha256_file(mbr_a) != mbr_a_sha0:
        raise AssertionError("MBR boot=B modified disk A!")
    results.append("MBR both orders -> mounted boot disk, other untouched")

    # --- 7. Copied MBR sticks (same disk signature + partition range) -> refuses ---
    mbr_clone = os.path.join(workdir, "mbr-clone.img")
    shutil.copyfile(mbr_a, mbr_clone)
    args = (
        bus_device_args("nvme", "d0", mbr_a, bootindex=1)
        + bus_device_args("sata", "d1", mbr_clone, bootindex=2)
    )
    q = QemuSession(args, workdir, verbose=verbose, use_vvfat_esp=False)
    try:
        boot_log = q.start()
        if "duplicate boot partition ID across disks" not in boot_log or "REFUSING to mount any" not in boot_log:
            raise AssertionError(f"Copied MBR sticks should refuse:\n{boot_log}")
    finally:
        q.close()
    results.append("Copied MBR sticks -> refused (duplicate ID)")

    # --- 8. Boot disk has corrupt exFAT partition + 1 healthy other PETRAOS -> refuses fallback ---
    gpt_corrupt = os.path.join(workdir, "gpt-corrupt.img")
    shutil.copyfile(gpt_nvme, gpt_corrupt)
    # Flip bytes in the exFAT boot checksum sector (sector 11 of partition 2 at LBA 100352).
    p2_off = 100352 * 512
    with open(gpt_corrupt, "r+b") as f:
        f.seek(p2_off + 11 * 512)
        b = bytearray(f.read(4))
        b[0] ^= 0xFF
        f.seek(p2_off + 11 * 512)
        f.write(b)
    sata_sha2 = sha256_file(gpt_sata)
    args = (
        bus_device_args("nvme", "d0", gpt_corrupt, bootindex=1)
        + bus_device_args("sata", "d1", gpt_sata, bootindex=2)
    )
    q = QemuSession(args, workdir, verbose=verbose, use_vvfat_esp=False)
    try:
        boot_log = q.start()
        if "boot disk scan had I/O or exFAT error" not in boot_log or "REFUSING to mount any" not in boot_log:
            raise AssertionError(f"Corrupt boot exFAT should refuse fallback:\n{boot_log}")
        out = q.run("dir C:\\")
        if "which.txt" in out:
            raise AssertionError(f"Corrupt boot exFAT wrongly mounted SATA:\n{out}")
    finally:
        q.close()
    if sha256_file(gpt_sata) != sata_sha2:
        raise AssertionError("Corrupt boot exFAT modified non-boot SATA disk!")
    results.append("Corrupt boot exFAT -> refused fallback, SATA untouched")

    return "; ".join(results)


def test_external_exfat_ro(workdir, verbose):
    c_img = os.path.join(workdir, "exro-c.img")
    d_img = os.path.join(workdir, "exro-d.img")
    hello = os.path.join(workdir, "exro-hello.txt")
    deep = os.path.join(workdir, "exro-deep.txt")
    big = os.path.join(workdir, "exro-big.bin")
    with open(hello, "wb") as f:
        f.write(b"EXTERNAL_EXFAT_HELLO_OK\n")
    with open(deep, "wb") as f:
        f.write(b"EXTERNAL_EXFAT_SUBDIR_OK\n")
    payload = bytes(((i * 73 + 19) ^ (i >> 7)) & 0xFF for i in range(131072))
    with open(big, "wb") as f:
        f.write(payload)

    make_exfat_disk(c_img, size="64M")
    subprocess.run(
        [
            sys.executable, os.path.join(ROOT, "tools", "mkdisk.py"),
            d_img, "--size", "64M", "--label", "EXTERNAL",
            "--add", f"{hello}=\\hello.txt",
            "--add", f"{deep}=\\sub\\deep.txt",
            "--add", f"{big}=\\big.bin",
        ],
        check=True, stdout=subprocess.DEVNULL,
    )
    d_sha0 = sha256_file(d_img)

    args = bus_device_args("nvme", "d0", c_img) + bus_device_args("sata", "d1", d_img)
    q = QemuSession(args, workdir, verbose=verbose)
    try:
        q.start()
        disk_out = q.run("disk")
        if 'D: exFAT volume "EXTERNAL"' not in disk_out or "read-only" not in disk_out:
            raise AssertionError(f"external exFAT missing from disk:\n{disk_out}")
        if "EXTERNAL_EXFAT_HELLO_OK" not in q.run("cat D:\\hello.txt"):
            raise AssertionError("failed reading D:\\hello.txt")
        if "EXTERNAL_EXFAT_SUBDIR_OK" not in q.run("cat D:\\sub\\deep.txt"):
            raise AssertionError("failed reading D:\\sub\\deep.txt")
        cp = q.run("copy D:\\big.bin C:\\exro_copy.bin", timeout=60)
        if "131072 bytes copied" not in cp:
            raise AssertionError(f"copy from D: failed:\n{cp}")
        for ro_cmd in ("mkdir D:\\nope", "del D:\\hello.txt", "copy C:\\exro_copy.bin D:\\nope.bin", "ren D:\\hello.txt renamed.txt"):
            ro_out = q.run(ro_cmd)
            if "read-only" not in ro_out.lower():
                raise AssertionError(f"expected read-only rejection for {ro_cmd}:\n{ro_out}")
        cmd_out = q.run("cmd /c dir D:\\", timeout=30)
        if "hello.txt" not in cmd_out or "big.bin" not in cmd_out:
            raise AssertionError(f"cmd.exe dir D:\\ failed:\n{cmd_out}")
    finally:
        q.close()

    if sha256_file(d_img) != d_sha0:
        raise AssertionError("external exFAT image was modified!")
    out_bin = os.path.join(workdir, "exro-extracted.bin")
    ck = exfat_check.Checker(c_img)
    try:
        ck.run(extract=("\\exro_copy.bin", out_bin))
    finally:
        ck.f.close()
    with open(out_bin, "rb") as f:
        if f.read() != payload:
            raise AssertionError("copied external exFAT file mismatch")
    return "D: mounted read-only, 128 KB copy verified, writes refused, external image untouched"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--only", nargs="+", metavar="NAME")
    args = ap.parse_args()
    only = [x.lower() for x in (args.only or [])]

    for p in (QEMU, OVMF_CODE, OVMF_VARS, os.path.join(ESP_DIR, "EFI", "BOOT", "BOOTX64.EFI")):
        if not os.path.exists(p):
            sys.exit(f"missing: {p}")

    workdir = tempfile.mkdtemp(prefix="petra-s1-", dir=os.path.join(ROOT, "build"))
    mini_esp = os.path.join(workdir, "mini-esp")
    make_mini_esp(mini_esp)

    cases = [
        ("nvme-normal", lambda: test_normal(workdir, "nvme", args.verbose)),
        ("sata-normal", lambda: test_normal(workdir, "sata", args.verbose)),
        ("nvme-powercut", lambda: test_powercut(workdir, "nvme", args.verbose)),
        ("sata-powercut", lambda: test_powercut(workdir, "sata", args.verbose)),
        ("nvme-slow", lambda: test_slow_drive(workdir, "nvme", args.verbose)),
        ("sata-slow", lambda: test_slow_drive(workdir, "sata", args.verbose)),
        ("boot-disk-select", lambda: test_boot_disk_selection(workdir, mini_esp, args.verbose)),
        ("external-exfat-ro", lambda: test_external_exfat_ro(workdir, args.verbose)),
    ]
    if only:
        cases = [(n, fn) for n, fn in cases if any(o in n for o in only)]

    passed = 0
    failed = 0
    try:
        for name, fn in cases:
            t0 = time.time()
            try:
                info = fn()
                print(f"ok   {name:<18s} ({time.time() - t0:5.1f}s)  {info}")
                passed += 1
            except Exception as e:
                print(f"FAIL {name:<18s} ({time.time() - t0:5.1f}s)  {e}")
                failed += 1
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    print(f"\nDisk safety: {passed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
