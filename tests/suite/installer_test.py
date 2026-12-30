#!/usr/bin/env python3
"""Installer verification in QEMU (disk images only):
  1. empty-drive-and-boot:
     Install from real Installer USB image onto an empty 2.5 GiB NVMe drive,
     verify C: with exfat_check.py, remove USB, and cold-boot the installed drive.
  2. windows-drive-and-boot:
     Target drive has GPT EFI + NTFS Windows + Recovery partitions; verify
     installer detects Windows, erases and installs, and boots with USB removed.
  3. too-small-and-safety:
     Verify too-small drive (512 MiB) refused without erasing, kernel refuses
     boot disk / mounted disk / changed sig_crc / OOB LBA / unclaimed writes,
     and Live USB (non-installer mode) refuses installer syscalls.
  4. drive-fail-midway:
     Inject a QEMU blkdebug write error inside System A; verify installer stops
     truthfully ("The drive was already erased..."), leaves drive unbootable,
     and saves C:\\PetraOS-install.log to the USB.
  5. powercut-midway:
     Hard-kill QEMU during System A copy; verify USB is untouched, target drive
     is not bootable, and retrying install succeeds and boots cleanly.

Usage:
    python tests/suite/installer_test.py [-v] [--only NAME ...]
"""
import argparse
import os
import re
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
BOOTSEL = os.path.join(ROOT, "build", "out", "bootsel.efi")
REL_KERNEL = os.path.join(ROOT, "build", "out", "BOOTX64-release.EFI")
INSTALLER_EXE = os.path.join(ROOT, "build", "esp", "installer.exe")

GUID_WIN_RE = uuid.UUID("DE94BBA4-06D1-4D40-A16A-BFD50179D6AC")


def _petra_version():
    with open(os.path.join(ROOT, "kernel", "core", "kernel.h"), encoding="utf-8") as f:
        m = re.search(r'#define\s+PETRA_VERSION\s+"([^"]+)"', f.read())
    if not m:
        raise RuntimeError("PETRA_VERSION not found in kernel/core/kernel.h")
    return m.group(1)


def make_empty_img(path, size_mb):
    if os.path.exists(path):
        os.remove(path)
    img = mkdisk.Image(path, size_mb << 20, 512)
    img.f.close()


def make_windows_img(path, size_mb=2560):
    """Create a GPT disk with EFI + NTFS Windows + Windows Recovery partitions."""
    if os.path.exists(path):
        os.remove(path)
    S = 512
    total_lbas = (size_mb << 20) // S
    efi_s, efi_e = 2048, 2048 + (100 << 20) // S - 1
    win_s = efi_e + 1
    win_e = total_lbas - (200 << 20) // S - 2048 - 1
    rec_s = win_e + 1
    rec_e = total_lbas - 2048 - 1

    img = mkdisk.Image(path, total_lbas * S, S)
    try:
        mkusb_img.write_gpt_multi(img, [
            (mkusb_img.GUID_EFI_SYSTEM, efi_s, efi_e, "EFI system partition"),
            (mkusb_img.GUID_BASIC_DATA, win_s, win_e, "Basic data partition"),
            (GUID_WIN_RE,               rec_s, rec_e, "Windows RE tools"),
        ])
        # Minimal valid NTFS boot sector signature at Windows partition start.
        ntfs_bs = bytearray(512)
        ntfs_bs[0:3] = b"\xEB\x52\x90"
        ntfs_bs[3:11] = b"NTFS    "
        struct.pack_into("<H", ntfs_bs, 11, 512)
        ntfs_bs[13] = 8
        ntfs_bs[510:512] = b"\x55\xAA"
        img.write(win_s * S, bytes(ntfs_bs))
    finally:
        img.f.close()


def build_mini_installer_usb(out_path, sys_img_path, workdir, mode="installer"):
    """Build a compact Installer (or Live) USB image containing installer.exe,
    a fast 64 MiB system image, bootsel.efi, and bundled AMD+MediaTek firmware."""
    tmp_esp = os.path.join(workdir, f"esp-{uuid.uuid4().hex[:8]}")
    os.makedirs(os.path.join(tmp_esp, "EFI", "BOOT"), exist_ok=True)
    shutil.copyfile(REL_KERNEL, os.path.join(tmp_esp, "EFI", "BOOT", "BOOTX64.EFI"))
    for name in ("ntdll.dll", "ucrtbase.dll", "vcruntime140.dll", "msvcrt.dll",
                 "installer.exe", "cat.exe", "dir.exe", "readme.txt"):
        src = os.path.join(ROOT, "build", "esp", name)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(tmp_esp, name))
    try:
        cmd = [
            sys.executable, os.path.join(ROOT, "tools", "mkusb_img.py"),
            out_path, "--mode", mode, "--esp", tmp_esp, "--kernel", REL_KERNEL,
            "--esp-size", "64M", "--data-size", "128M",
            "--system-img-file", sys_img_path, "--bootsel", BOOTSEL,
        ]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise AssertionError(f"mkusb_img ({mode}) failed:\n{r.stdout}\n{r.stderr}")
    finally:
        shutil.rmtree(tmp_esp, ignore_errors=True)


def make_mini_sys_img(out_path, workdir):
    tmp_esp = os.path.join(workdir, f"sys-{uuid.uuid4().hex[:8]}")
    os.makedirs(os.path.join(tmp_esp, "EFI", "BOOT"), exist_ok=True)
    shutil.copyfile(REL_KERNEL, os.path.join(tmp_esp, "EFI", "BOOT", "BOOTX64.EFI"))
    for name in ("ntdll.dll", "ucrtbase.dll", "vcruntime140.dll", "msvcrt.dll",
                 "installer.exe", "cat.exe", "dir.exe", "readme.txt"):
        src = os.path.join(ROOT, "build", "esp", name)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(tmp_esp, name))
    try:
        mkusb_img.build_system_image(out_path, esp_dir=tmp_esp, size_spec="64M",
                                     include_tests=False, kernel_override=REL_KERNEL)
    finally:
        shutil.rmtree(tmp_esp, ignore_errors=True)


class QemuInst:
    """QEMU runner supporting USB-stick boot + NVMe/SATA target drives (and blkdebug)."""
    def __init__(self, drives, workdir, verbose=False, boot_timeout=90):
        """drives: list of dicts with keys:
           path (or drive_opt), bus ('usb'|'nvme'|'sata'), boot (bool), serial (optional)"""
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
            "-device", "qemu-xhci,id=xhci",
        ]
        sata_bus = 0
        for i, d in enumerate(drives):
            did = f"d{i}"
            if "drive_opt" in d:
                cmd += ["-drive", f"{d['drive_opt']},if=none,id={did}"]
            else:
                cmd += ["-drive", f"file={d['path']},format=raw,if=none,id={did}"]
            bidx = ",bootindex=1" if d.get("boot") else ""
            bus = d["bus"]
            if bus == "usb":
                cmd += ["-device", f"usb-storage,drive={did},bus=xhci.0{bidx}"]
            elif bus == "nvme":
                ser = d.get("serial", f"s3nvme{i}")
                cmd += ["-device", f"nvme,drive={did},serial={ser}{bidx}"]
            elif bus == "sata":
                cmd += ["-device", f"ide-hd,drive={did},bus=ide.{sata_bus}{bidx}"]
                sata_bus += 1
            else:
                raise ValueError(bus)

        cmd += ["-serial", f"tcp:127.0.0.1:{port}"]
        self.proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL)
        self.conn = None
        self.ser = None

    def start(self):
        self.srv.settimeout(30)
        self.conn, _ = self.srv.accept()
        self.ser = Serial(self.conn, self.verbose)
        log = self.ser.read_until(PROMPT, self.boot_timeout)
        if log is None:
            raise RuntimeError("timed out waiting for shell prompt:\n" + self.ser.buf)
        return log

    def run(self, command, timeout=180):
        self.ser.send(command.encode("ascii") + b"\r")
        out = self.ser.read_until(PROMPT, timeout)
        if out is None:
            raise RuntimeError(f"command {command!r} timed out:\n" + self.ser.buf)
        return out

    def send_nowait(self, command):
        self.ser.send(command.encode("ascii") + b"\r")

    def kill_hard(self):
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


def parse_drives(out):
    drives = []
    for m in re.finditer(
        r"DRIVE idx=(\d+) name=(\S+) bus=(\d+) bs=(\d+) nblocks=(\d+) flags=0x([0-9a-fA-F]+) parts=(\d+) sig=0x([0-9a-fA-F]+)",
        out,
    ):
        drives.append(dict(
            idx=int(m.group(1)), name=m.group(2), bus=int(m.group(3)),
            bs=int(m.group(4)), nblocks=int(m.group(5)),
            flags=int(m.group(6), 16), parts=int(m.group(7)),
            sig=int(m.group(8), 16),
        ))
    return drives


def verify_installed_boot(target_img, bus, workdir, verbose):
    """Cold-boot ONLY the installed target drive (USB removed) and verify PetraOS starts."""
    ck = exfat_check.Checker(target_img)
    if not ck.run():
        raise AssertionError(f"exfat_check failed on installed drive: {ck.problems[:10]}")
    files_upper = set(ck.files.keys())
    for req in (
        "\\LICENSE",
        "\\THIRD_PARTY_NOTICES.MD",
        "\\LICENSES\\LICENSE.AMDGPU",
        "\\LICENSES\\LICENCE.MEDIATEK",
        "\\PETRAOS\\FIRMWARE\\AMDGPU\\SIENNA_CICHLID_SOS.BIN",
        "\\PETRAOS\\FIRMWARE\\AMDGPU\\PSP_13_0_4_TOC.BIN",
        "\\PETRAOS\\FIRMWARE\\MEDIATEK\\WIFI_MT7922_PATCH_MCU_1_1_HDR.BIN",
    ):
        if req not in files_upper:
            raise AssertionError(f"installed drive missing {req}")

    q = QemuInst([dict(path=target_img, bus=bus, boot=True)], workdir, verbose=verbose)
    try:
        log = q.start()
        if "PETRA_INSTALL" in log:
            raise AssertionError(f"installed drive unexpectedly booted in installer mode:\n{log}")
        want_slot = f"slot A ({_petra_version()}, good, tries=0, seq=1)"
        if "bootstate: installed on " not in log or want_slot not in log:
            raise AssertionError(f"installed drive missing GOOD slot A bootstate:\n{log}")
        dk = q.run("disk")
        if 'C: exFAT volume "PETRAOS"' not in dk:
            raise AssertionError(f"installed drive did not mount C::\n{dk}")
        fw = q.run("dir C:\\PetraOS\\firmware\\amdgpu")
        if "psp_13_0_4_toc.bin" not in fw:
            raise AssertionError(f"installed drive missing AMD firmware on C::\n{fw}")
    finally:
        q.close()


def test_empty_drive_and_boot(workdir, inst_usb, verbose):
    usb = os.path.join(workdir, "usb-empty.img")
    shutil.copyfile(inst_usb, usb)
    tgt = os.path.join(workdir, "empty-nvme.img")
    make_empty_img(tgt, 2560)

    q = QemuInst([
        dict(path=usb, bus="usb", boot=True),
        dict(path=tgt, bus="nvme", boot=False),
    ], workdir, verbose=verbose)
    try:
        log = q.start()
        if "PetraOS: installer mode (PETRA_INSTALL marker present)" not in log:
            raise AssertionError(f"did not enter installer mode:\n{log}")
        ls = q.run("C:\\PetraOS\\system\\installer.exe --headless --list")
        drvs = parse_drives(ls)
        nvme = [d for d in drvs if d["name"] == "nvme0"]
        usb_d = [d for d in drvs if d["name"].startswith("usb")]
        if not nvme or nvme[0]["parts"] != 0 or nvme[0]["flags"] != 0:
            raise AssertionError(f"unexpected nvme0 entry in list:\n{ls}")
        if not usb_d or not (usb_d[0]["flags"] & 0x3):
            raise AssertionError(f"USB boot drive not flagged BOOT_DISK/MOUNTED:\n{ls}")

        res = q.run("C:\\PetraOS\\system\\installer.exe --headless --install nvme0", timeout=240)
        if "INSTALL_OK drive=nvme0" not in res or "exited with code 0" not in res:
            raise AssertionError(f"install onto empty nvme0 failed:\n{res}")
    finally:
        q.close()

    verify_installed_boot(tgt, "nvme", workdir, verbose)
    return "Installed onto empty NVMe, exfat_check OK, booted cleanly with USB removed"


def test_windows_drive_and_boot(workdir, inst_usb, verbose):
    usb = os.path.join(workdir, "usb-win.img")
    shutil.copyfile(inst_usb, usb)
    tgt = os.path.join(workdir, "win-sata.img")
    make_windows_img(tgt, 2560)

    q = QemuInst([
        dict(path=usb, bus="usb", boot=True),
        dict(path=tgt, bus="sata", boot=False),
    ], workdir, verbose=verbose)
    try:
        q.start()
        ls = q.run("C:\\PetraOS\\system\\installer.exe --headless --list")
        drvs = parse_drives(ls)
        sata = [d for d in drvs if d["name"] == "sata0"]
        if not sata or sata[0]["parts"] != 3 or not (sata[0]["flags"] & 0x4):
            raise AssertionError(f"Windows partitions not detected on sata0:\n{ls}")
        res = q.run("C:\\PetraOS\\system\\installer.exe --headless --install sata0", timeout=240)
        if "INSTALL_OK drive=sata0" not in res or "exited with code 0" not in res:
            raise AssertionError(f"install onto Windows SATA drive failed:\n{res}")
    finally:
        q.close()

    verify_installed_boot(tgt, "sata", workdir, verbose)
    return "Detected Windows (3 parts), erased & installed on SATA, booted with USB removed"


def test_too_small_and_safety(workdir, inst_usb, live_usb, verbose):
    usb = os.path.join(workdir, "usb-safe.img")
    shutil.copyfile(inst_usb, usb)
    small = os.path.join(workdir, "small-sata.img")
    ok_drv = os.path.join(workdir, "ok-nvme.img")
    make_empty_img(small, 512)
    make_empty_img(ok_drv, 2560)

    q = QemuInst([
        dict(path=usb, bus="usb", boot=True),
        dict(path=ok_drv, bus="nvme", boot=False),
        dict(path=small, bus="sata", boot=False),
    ], workdir, verbose=verbose)
    try:
        q.start()
        ls = q.run("C:\\PetraOS\\system\\installer.exe --headless --list")
        drvs = parse_drives(ls)
        sm = [d for d in drvs if d["name"] == "sata0"]
        if not sm or not (sm[0]["flags"] & 0x8):
            raise AssertionError(f"512 MiB drive not flagged TOO_SMALL:\n{ls}")

        # Installing onto too-small drive must fail BEFORE erasing anything (erased=0).
        fail_out = q.run("C:\\PetraOS\\system\\installer.exe --headless --install sata0")
        if "INSTALL_FAIL" not in fail_out or "erased=0" not in fail_out:
            raise AssertionError(f"expected non-destructive TOO_SMALL refusal:\n{fail_out}")

        # Run kernel safety test suite (unclaimed write, boot disk, too-small, changed sig_crc, OOB).
        safe = q.run("C:\\PetraOS\\system\\installer.exe --headless --test-safety")
        if "SAFETY_OK" not in safe or "exited with code 0" not in safe:
            raise AssertionError(f"kernel installer safety checks failed:\n{safe}")
    finally:
        q.close()

    # Verify Live USB (no PETRA_INSTALL) refuses installer syscalls completely.
    q2 = QemuInst([dict(path=live_usb, bus="usb", boot=True)], workdir, verbose=verbose)
    try:
        q2.start()
        live_out = q2.run("C:\\PetraOS\\system\\installer.exe --headless --test-safety")
        if "SAFETY_DENIED list=-1 claim=1 write=1 flush=1" not in live_out or "exited with code 5" not in live_out:
            raise AssertionError(f"Live USB must deny all installer syscalls:\n{live_out}")
    finally:
        q2.close()
    return "Too-small refused (erased=0), boot/changed/OOB/unclaimed refused, Live USB denied"


def test_drive_fail_midway(workdir, inst_usb, verbose):
    usb = os.path.join(workdir, "usb-fail.img")
    shutil.copyfile(inst_usb, usb)
    tgt = os.path.join(workdir, "fail-nvme.img")
    make_empty_img(tgt, 2560)

    # Inject a permanent write I/O error inside System A (LBA 536576 + 24576 = 12 MiB into System A).
    # Wrap blkdebug beneath the raw format layer so QEMU triggers write_aio on the exact sector.
    fail_sector = 536576 + 24576
    tgt_q = tgt.replace("\\", "/")
    drive_opt = (
        f"driver=raw,file.driver=blkdebug,"
        f"file.inject-error.0.event=write_aio,file.inject-error.0.errno=5,"
        f"file.inject-error.0.sector={fail_sector},file.inject-error.0.once=off,"
        f"file.image.driver=file,file.image.filename={tgt_q}"
    )

    q = QemuInst([
        dict(path=usb, bus="usb", boot=True),
        dict(drive_opt=drive_opt, bus="nvme", boot=False),
    ], workdir, verbose=verbose)
    try:
        q.start()
        out = q.run("C:\\PetraOS\\system\\installer.exe --headless --install nvme0 --save-log-on-fail", timeout=240)
        if "INSTALL_FAIL" not in out or "step=1" not in out or "erased=1" not in out:
            raise AssertionError(f"expected truthful mid-copy failure at step=1 erased=1:\n{out}")
        if "already erased" not in out:
            raise AssertionError(f"missing truthful erased-state explanation:\n{out}")
        if "SAVE_LOG ok=1 path=C:\\PetraOS-install.log" not in out:
            raise AssertionError(f"failed to save install log to USB:\n{out}")
        log_cat = q.run("cat C:\\PetraOS-install.log")
        if "PetraOS Installer Log" not in log_cat or "Kernel dmesg" not in log_cat:
            raise AssertionError(f"saved install log missing expected sections:\n{log_cat}")
    finally:
        q.close()

    # Target drive must NOT have a bootable MBR/GPT (Make the drive bootable last).
    with open(tgt, "rb") as f:
        head = f.read(1024)
    if head != b"\x00" * 1024:
        raise AssertionError("failed mid-install drive unexpectedly has non-zero LBA 0..1")
    ck = exfat_check.Checker(usb)
    if not ck.run():
        raise AssertionError(f"USB exFAT damaged after saving log: {ck.problems[:10]}")
    return "Mid-copy NVMe fault stopped truthfully (erased=1), drive left unbootable, log saved to USB"


def test_powercut_midway(workdir, inst_usb, verbose):
    usb = os.path.join(workdir, "usb-pwr.img")
    shutil.copyfile(inst_usb, usb)
    tgt = os.path.join(workdir, "pwr-nvme.img")
    make_empty_img(tgt, 2560)

    # 1. Start install and hard-kill QEMU right after target drive is claimed & erase/copy begins.
    q1 = QemuInst([
        dict(path=usb, bus="usb", boot=True),
        dict(path=tgt, bus="nvme", boot=False),
    ], workdir, verbose=verbose)
    try:
        q1.start()
        q1.send_nowait("C:\\PetraOS\\system\\installer.exe --headless --install nvme0")
        got = q1.ser.read_until("install: claimed nvme0", 60)
        if got is None:
            raise AssertionError(f"never saw drive claim before powercut:\n{q1.ser.buf}")
        time.sleep(0.5)
        q1.kill_hard()
    finally:
        q1.close()

    # USB must remain clean and target drive must NOT be bootable yet.
    ck = exfat_check.Checker(usb)
    if not ck.run():
        raise AssertionError(f"USB exFAT corrupted by powercut during install: {ck.problems[:10]}")
    with open(tgt, "rb") as f:
        head = f.read(1024)
    if head != b"\x00" * 1024:
        raise AssertionError("power-cut target drive unexpectedly bootable before Step 5")

    # 2. Reboot Installer USB and retry install onto the same drive -> must succeed and boot.
    q2 = QemuInst([
        dict(path=usb, bus="usb", boot=True),
        dict(path=tgt, bus="nvme", boot=False),
    ], workdir, verbose=verbose)
    try:
        q2.start()
        res = q2.run("C:\\PetraOS\\system\\installer.exe --headless --install nvme0", timeout=240)
        if "INSTALL_OK drive=nvme0" not in res or "exited with code 0" not in res:
            raise AssertionError(f"retry install after powercut failed:\n{res}")
    finally:
        q2.close()

    verify_installed_boot(tgt, "nvme", workdir, verbose)
    return "Power cut left USB intact & target unbootable; retry succeeded and booted without USB"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--only", nargs="+", metavar="NAME")
    args = ap.parse_args()
    only = [x.lower() for x in (args.only or [])]

    for p in (QEMU, OVMF_CODE, OVMF_VARS, BOOTSEL, REL_KERNEL, INSTALLER_EXE):
        if not os.path.exists(p):
            sys.exit(f"missing: {p} (run build.cmd first)")

    workdir = tempfile.mkdtemp(prefix="petra-s3-", dir=os.path.join(ROOT, "build"))
    sys_img = os.path.join(workdir, "sys-mini.img")
    inst_usb = os.path.join(workdir, "installer-usb.img")
    live_usb = os.path.join(workdir, "live-usb.img")
    make_mini_sys_img(sys_img, workdir)
    build_mini_installer_usb(inst_usb, sys_img, workdir, mode="installer")
    build_mini_installer_usb(live_usb, sys_img, workdir, mode="live")

    cases = [
        ("empty-drive-and-boot",   lambda: test_empty_drive_and_boot(workdir, inst_usb, args.verbose)),
        ("windows-drive-and-boot", lambda: test_windows_drive_and_boot(workdir, inst_usb, args.verbose)),
        ("too-small-and-safety",   lambda: test_too_small_and_safety(workdir, inst_usb, live_usb, args.verbose)),
        ("drive-fail-midway",      lambda: test_drive_fail_midway(workdir, inst_usb, args.verbose)),
        ("powercut-midway",        lambda: test_powercut_midway(workdir, inst_usb, args.verbose)),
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
                print(f"ok   {name:<24s} ({time.time() - t0:5.1f}s)  {info}")
                passed += 1
            except Exception as e:
                print(f"FAIL {name:<24s} ({time.time() - t0:5.1f}s)  {e}")
                failed += 1
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    print(f"\nInstaller suite: {passed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
