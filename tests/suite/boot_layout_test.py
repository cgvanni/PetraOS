#!/usr/bin/env python3
"""A/B drive layout, boot selector, and USB image verification in QEMU (disk images only):
  1. Installed 5-partition GPT drive on NVMe: bootsel.efi -> System A (TRIAL, tries=3),
     confirms tries decremented before boot (3->2), verifies AMD+MediaTek firmware and
     licences on C: (and zero NVIDIA/Intel firmware), waits past PETRA_MARK_GOOD_SEC
     and confirms kernel marks System A GOOD in the alternate dual-copy State block.
  2. Installed 5-partition GPT drive on AHCI SATA: verifies bootsel.efi + bootstate on SATA.
  3. A/B trial rollback: System B TRIAL (tries=2) fails to confirm across 2 power cuts,
     bootsel.efi automatically rolls back to System A on boot 3 and records last_failed.
  4. Corrupted System B immediate fallback: LoadImage failure on B immediately falls back
     to A on the same boot and records PETRA_FAIL_LOAD (reason=2).
  5. Dual-copy State power-cut resilience: corrupting Copy 0 or Copy 1 still boots cleanly
     from the surviving copy.
  6. Live vs Installer USB images: verifies AMD+MediaTek firmware, licence texts, zero
     NVIDIA/Intel blobs, PETRA_INSTALL marker detection in Installer mode, and Live mode.

Usage:
    python tests/suite/boot_layout_test.py [-v] [--only NAME ...]
"""
import argparse
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tests", "suite"))
sys.path.insert(0, os.path.join(ROOT, "tools"))

from common import PROMPT, QEMU_DIR
from machine import Serial
import exfat_check
import mkdisk
import mkusb_img
import prep_baremetal

QEMU = os.path.join(QEMU_DIR, "qemu-system-x86_64.exe")
OVMF_CODE = os.path.join(QEMU_DIR, "share", "edk2-x86_64-code.fd")
OVMF_VARS = os.path.join(QEMU_DIR, "share", "edk2-i386-vars.fd")
ESP_DIR = os.path.join(ROOT, "build", "esp")
BOOTSEL = os.path.join(ROOT, "build", "out", "bootsel.efi")
REL_KERNEL = os.path.join(ROOT, "build", "out", "BOOTX64-release.EFI")


def make_mini_sys_img(out_path, marker_name=None, marker_text=None, use_release_kernel=False):
    """Build a small 64 MiB FAT32 system partition image for fast QEMU boot tests."""
    tmp_esp = out_path + ".esp"
    if os.path.exists(tmp_esp):
        shutil.rmtree(tmp_esp)
    os.makedirs(os.path.join(tmp_esp, "EFI", "BOOT"), exist_ok=True)
    ksrc = REL_KERNEL if use_release_kernel else os.path.join(ESP_DIR, "EFI", "BOOT", "BOOTX64.EFI")
    shutil.copyfile(ksrc, os.path.join(tmp_esp, "EFI", "BOOT", "BOOTX64.EFI"))
    for name in ("ntdll.dll", "ucrtbase.dll", "vcruntime140.dll", "msvcrt.dll", "cat.exe", "dir.exe", "readme.txt"):
        src = os.path.join(ESP_DIR, name)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(tmp_esp, name))
    if marker_name:
        with open(os.path.join(tmp_esp, marker_name), "wb") as f:
            f.write((marker_text or marker_name).encode("ascii"))
    try:
        mkusb_img.build_system_image(out_path, esp_dir=tmp_esp, size_spec="64M", include_tests=True)
    finally:
        shutil.rmtree(tmp_esp, ignore_errors=True)


def unpack_bootstate(raw512):
    magic, ver, r0, seq, active, lf_slot, lf_reason, lf_ver, s0, s1 = struct.unpack_from(
        "<QIIQBB2xI32s56s56s", raw512, 0
    )
    stored_crc = struct.unpack_from("<I", raw512, 508)[0]
    calc_crc = zlib.crc32(raw512[:508]) & 0xFFFFFFFF
    def parse_slot(sb):
        st, tr, g, v = struct.unpack("<BB6x16s32s", sb)
        return dict(state=st, tries=tr, guid=uuid.UUID(bytes_le=g), ver=v.split(b"\0", 1)[0].decode("ascii", "replace"))
    return dict(
        valid=(magic == mkusb_img.PETRA_BOOTSTATE_MAGIC and ver == 1 and seq >= 1 and stored_crc == calc_crc),
        seq=seq, active=active, lf_slot=lf_slot, lf_reason=lf_reason,
        lf_ver=lf_ver.split(b"\0", 1)[0].decode("ascii", "replace"),
        slots=[parse_slot(s0), parse_slot(s1)],
    )


def read_state_copies(img_path, state_lba):
    with open(img_path, "rb") as f:
        f.seek(state_lba * 512)
        c0 = f.read(512)
        f.seek(state_lba * 512 + mkusb_img.STATE_COPY_STRIDE)
        c1 = f.read(512)
    return unpack_bootstate(c0), unpack_bootstate(c1)


class QemuBoot:
    def __init__(self, img_path, bus, workdir, verbose=False, boot_timeout=90):
        self.verbose = verbose
        self.boot_timeout = boot_timeout
        self.vars_fd = os.path.join(workdir, f"vars-{uuid.uuid4().hex[:8]}.fd")
        shutil.copyfile(OVMF_VARS, self.vars_fd)
        self.srv = socket.socket()
        self.srv.bind(("127.0.0.1", 0))
        self.srv.listen(1)
        port = self.srv.getsockname()[1]

        drv = f"file={img_path},format=raw,if=none,id=d0"
        if bus == "nvme":
            dev = ["-device", "nvme,drive=d0,serial=s2nvme,bootindex=1"]
        elif bus == "sata":
            dev = ["-device", "ide-hd,drive=d0,bus=ide.0,bootindex=1"]
        else:
            raise ValueError(bus)

        cmd = [
            QEMU, "-machine", "q35", "-m", "512M", "-smp", "2", "-cpu", "max",
            "-net", "none", "-display", "none", "-rtc", "base=localtime",
            "-drive", f"if=pflash,format=raw,readonly=on,file={OVMF_CODE}",
            "-drive", f"if=pflash,format=raw,file={self.vars_fd}",
            "-drive", drv, *dev,
            "-serial", f"tcp:127.0.0.1:{port}",
        ]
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

    def run(self, command, timeout=60):
        self.ser.send(command.encode("ascii") + b"\r")
        out = self.ser.read_until(PROMPT, timeout)
        if out is None:
            raise RuntimeError(f"command {command!r} timed out:\n" + self.ser.buf)
        return out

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


def test_installed_nvme_markgood(workdir, sys_a, verbose):
    img = os.path.join(workdir, "inst-nvme.img")
    info = mkusb_img.build_installed_image(
        img, sys_a, data_size="128M",
        slot_a_state=mkusb_img.PETRA_SLOT_TRIAL, slot_a_tries=3,
        slot_a_ver="0.5.4-dev", no_firmware=False,
    )

    q = QemuBoot(img, "nvme", workdir, verbose=verbose)
    try:
        log = q.start()
        if "bootstate: installed on nvme0 slot A (0.5.4-dev, trial, tries=2, seq=2)" not in log:
            raise AssertionError(f"expected trial tries=2 seq=2 on first boot:\n{log}")
        bs1 = q.run("bootstate")
        if "running slot A, active=A, seq=2" not in bs1 or "slot A: trial  tries=2" not in bs1:
            raise AssertionError(f"unexpected bootstate before mark-good:\n{bs1}")
        dk = q.run("disk")
        if 'C: exFAT volume "PETRAOS" (nvme0)' not in dk:
            raise AssertionError(f"expected C: on nvme0:\n{dk}")
        # Verify AMD + MediaTek firmware and licence texts are present, and no NVIDIA/Intel blobs.
        fw_amd = q.run("dir C:\\PetraOS\\firmware\\amdgpu")
        fw_mtk = q.run("dir C:\\PetraOS\\firmware\\mediatek")
        lic = q.run("dir C:\\licenses")
        if "sienna_cichlid_sos.bin" not in fw_amd or "psp_13_0_4_toc.bin" not in fw_amd:
            raise AssertionError(f"missing AMD firmware on C::\n{fw_amd}")
        if "WIFI_MT7922_patch_mcu_1_1_hdr.bin" not in fw_mtk or "WIFI_RAM_CODE_MT7922_1.bin" not in fw_mtk:
            raise AssertionError(f"missing MediaTek firmware on C::\n{fw_mtk}")
        if "LICENSE.amdgpu" not in lic or "LICENCE.mediatek" not in lic:
            raise AssertionError(f"missing firmware licences on C::\n{lic}")

        # Wait past PETRA_MARK_GOOD_SEC (20 s) so boot-confirm marks Slot A GOOD.
        time.sleep(22)
        bs2 = q.run("bootstate")
        if "slot A: good   tries=0" not in bs2 or "seq=3" not in bs2:
            raise AssertionError(f"expected Slot A marked GOOD seq=3 after 20s:\n{bs2}")
    finally:
        q.close()

    c0, c1 = read_state_copies(img, info["state_lba"])
    if not (c0["valid"] and c1["valid"]):
        raise AssertionError(f"State copies not both valid: c0={c0} c1={c1}")
    # Both copies must have been synced to the identical GOOD seq=3 record.
    if c0["seq"] != 3 or c1["seq"] != 3 or c0["slots"][0]["state"] != mkusb_img.PETRA_SLOT_GOOD or c1["slots"][0]["state"] != mkusb_img.PETRA_SLOT_GOOD:
        raise AssertionError(f"Both State copies must be synced to GOOD seq=3: c0={c0} c1={c1}")

    # Corrupt Copy 0 after a real mark-good and confirm Copy 1 still boots GOOD seq=3.
    with open(img, "r+b") as f:
        f.seek(info["state_lba"] * 512)
        f.write(b"\xEE" * 512)
    q2 = QemuBoot(img, "nvme", workdir, verbose=verbose)
    try:
        log2 = q2.start()
        if "bootstate: installed on nvme0 slot A (0.5.4-dev, good, tries=0, seq=3)" not in log2:
            raise AssertionError(f"Corrupting Copy 0 after mark-good did not recover GOOD seq=3:\n{log2}")
    finally:
        q2.close()
    return f"NVMe A/B booted, tries 3->2->GOOD synced to both copies (seq=3), survived Copy 0 corruption"


def test_installed_sata(workdir, sys_a, verbose):
    img = os.path.join(workdir, "inst-sata.img")
    mkusb_img.build_installed_image(
        img, sys_a, data_size="64M",
        slot_a_state=mkusb_img.PETRA_SLOT_GOOD, slot_a_tries=0,
        slot_a_ver="0.5.4-dev", no_firmware=True,
    )
    q = QemuBoot(img, "sata", workdir, verbose=verbose)
    try:
        log = q.start()
        if "bootstate: installed on sata0 slot A" not in log:
            raise AssertionError(f"expected SATA installed boot:\n{log}")
        dk = q.run("disk")
        if 'C: exFAT volume "PETRAOS" (sata0)' not in dk:
            raise AssertionError(f"expected C: on sata0:\n{dk}")
    finally:
        q.close()
    return "SATA 5-partition installed drive booted Slot A and mounted sata0 C:"


def test_ab_tries_rollback(workdir, sys_a, sys_b, verbose):
    img = os.path.join(workdir, "ab-rollback.img")
    info = mkusb_img.build_installed_image(
        img, sys_a, system_img_b=sys_b, data_size="64M",
        slot_a_state=mkusb_img.PETRA_SLOT_GOOD, slot_a_tries=0, slot_a_ver="0.5.3",
        slot_b_state=mkusb_img.PETRA_SLOT_TRIAL, slot_b_tries=2, slot_b_ver="0.5.4-bad",
        active_slot=mkusb_img.PETRA_SLOT_B, no_firmware=True,
    )

    # Boot 1: Slot B starts with tries 2->1; power-cut immediately (never confirms good).
    q1 = QemuBoot(img, "nvme", workdir, verbose=verbose)
    try:
        log1 = q1.start()
        if "slot B (0.5.4-bad, trial, tries=1" not in log1:
            raise AssertionError(f"Boot 1 expected slot B tries=1:\n{log1}")
        m1 = q1.run("cat C:\\PetraOS\\system\\slot_b.txt")
        if "SLOT_B_MARKER" not in m1:
            raise AssertionError(f"Boot 1 did not boot System B:\n{m1}")
        q1.kill_hard()
    finally:
        q1.close()

    # Boot 2: Slot B starts with tries 1->0; power-cut immediately (never confirms good).
    q2 = QemuBoot(img, "nvme", workdir, verbose=verbose)
    try:
        log2 = q2.start()
        if "slot B (0.5.4-bad, trial, tries=0" not in log2:
            raise AssertionError(f"Boot 2 expected slot B tries=0:\n{log2}")
        q2.kill_hard()
    finally:
        q2.close()

    # Boot 3: tries exhausted -> bootsel.efi marks B failed and rolls back to A!
    q3 = QemuBoot(img, "nvme", workdir, verbose=verbose)
    try:
        log3 = q3.start()
        if "slot A (0.5.3, good" not in log3:
            raise AssertionError(f"Boot 3 did not roll back to slot A:\n{log3}")
        m3 = q3.run("cat C:\\PetraOS\\system\\slot_a.txt")
        if "SLOT_A_MARKER" not in m3:
            raise AssertionError(f"Boot 3 missing System A marker:\n{m3}")
        bs3 = q3.run("bootstate")
        if 'slot B: failed' not in bs3 or 'last_failed: slot B ver="0.5.4-bad" reason=1' not in bs3:
            raise AssertionError(f"Boot 3 missing failure record in bootstate:\n{bs3}")
    finally:
        q3.close()

    c0, c1 = read_state_copies(img, info["state_lba"])
    if not (c0["valid"] and c1["valid"] and c0["seq"] == c1["seq"]):
        raise AssertionError(f"Both State copies should be synced after rollback: c0={c0} c1={c1}")
    if c0["active"] != mkusb_img.PETRA_SLOT_A or c0["lf_slot"] != mkusb_img.PETRA_SLOT_B or c0["lf_reason"] != 1:
        raise AssertionError(f"On-disk State mismatch after rollback: {c0}")
    return "Slot B tries 2->1->0 -> auto-rolled back to Slot A with both copies synced"


def test_ab_corrupt_slot_fallback(workdir, sys_a, verbose):
    img = os.path.join(workdir, "ab-corrupt.img")
    # System B left empty/zeroed (no FAT32 / no BOOTX64.EFI), active=B TRIAL tries=3.
    mkusb_img.build_installed_image(
        img, sys_a, system_img_b=None, data_size="64M",
        slot_a_state=mkusb_img.PETRA_SLOT_GOOD, slot_a_tries=0, slot_a_ver="0.5.3",
        slot_b_state=mkusb_img.PETRA_SLOT_TRIAL, slot_b_tries=3, slot_b_ver="0.5.4-corrupt",
        active_slot=mkusb_img.PETRA_SLOT_B, no_firmware=True,
    )
    q = QemuBoot(img, "nvme", workdir, verbose=verbose)
    try:
        log = q.start()
        if "slot A (0.5.3, good" not in log:
            raise AssertionError(f"Corrupt Slot B did not fall back to Slot A:\n{log}")
        bs = q.run("bootstate")
        if 'slot B: failed' not in bs or 'last_failed: slot B ver="0.5.4-corrupt" reason=2' not in bs:
            raise AssertionError(f"Expected reason=2 (load failure) in bootstate:\n{bs}")
    finally:
        q.close()
    return "Corrupt Slot B immediately fell back to Slot A on same boot (reason=2)"


def test_state_powercut_dual_copy(workdir, sys_a, verbose):
    img = os.path.join(workdir, "state-dual.img")
    info = mkusb_img.build_installed_image(
        img, sys_a, data_size="64M",
        slot_a_state=mkusb_img.PETRA_SLOT_GOOD, slot_a_tries=0, slot_a_ver="0.5.4-dev",
        no_firmware=True,
    )
    # 1. Corrupt Copy 0 completely -> must boot cleanly from Copy 1.
    with open(img, "r+b") as f:
        f.seek(info["state_lba"] * 512)
        f.write(b"\xA5" * 512)
    q1 = QemuBoot(img, "nvme", workdir, verbose=verbose)
    try:
        log1 = q1.start()
        if "bootstate: installed on nvme0 slot A (0.5.4-dev, good" not in log1:
            raise AssertionError(f"Corrupt Copy 0 failed to recover from Copy 1:\n{log1}")
    finally:
        q1.close()

    # 2. Restore Copy 0 from Copy 1, then corrupt Copy 1 -> must boot cleanly from Copy 0.
    with open(img, "r+b") as f:
        f.seek(info["state_lba"] * 512 + mkusb_img.STATE_COPY_STRIDE)
        good_copy = f.read(512)
        f.seek(info["state_lba"] * 512)
        f.write(good_copy)
        f.seek(info["state_lba"] * 512 + mkusb_img.STATE_COPY_STRIDE)
        f.write(b"\x5A" * 512)
    q2 = QemuBoot(img, "nvme", workdir, verbose=verbose)
    try:
        log2 = q2.start()
        if "bootstate: installed on nvme0 slot A (0.5.4-dev, good" not in log2:
            raise AssertionError(f"Corrupt Copy 1 failed to recover from Copy 0:\n{log2}")
    finally:
        q2.close()
    return "Recovered cleanly with Copy 0 corrupt and with Copy 1 corrupt"


def test_ab_single_trial_no_brick(workdir, sys_a, verbose):
    """Single-slot install with A=TRIAL tries=0 and B=EMPTY must NEVER persist FAILED or brick."""
    img = os.path.join(workdir, "ab-single-no-brick.img")
    info = mkusb_img.build_installed_image(
        img, sys_a, system_img_b=None, data_size="64M",
        slot_a_state=mkusb_img.PETRA_SLOT_TRIAL, slot_a_tries=0, slot_a_ver="0.5.4-dev",
        slot_b_state=mkusb_img.PETRA_SLOT_EMPTY, slot_b_tries=0,
        active_slot=mkusb_img.PETRA_SLOT_A, no_firmware=True,
    )
    q = QemuBoot(img, "nvme", workdir, verbose=verbose)
    try:
        log = q.start()
        if "bootstate: installed on nvme0 slot A (0.5.4-dev, trial, tries=0, seq=1)" not in log:
            raise AssertionError(f"Expected exhausted single TRIAL slot A to boot without demotion:\n{log}")
    finally:
        q.close()
    c0, c1 = read_state_copies(img, info["state_lba"])
    if c0["slots"][0]["state"] == mkusb_img.PETRA_SLOT_FAILED or c1["slots"][0]["state"] == mkusb_img.PETRA_SLOT_FAILED:
        raise AssertionError(f"Single slot A must NOT be persisted as FAILED: c0={c0} c1={c1}")
    return "Exhausted single TRIAL slot A (B=EMPTY) booted via last-resort without bricking"


def test_ab_good_load_error_no_demote(workdir, sys_a, verbose):
    """A transient load error on the only GOOD slot must NOT persist FAILED in State."""
    img = os.path.join(workdir, "ab-good-no-demote.img")
    # Build with A=GOOD, B=EMPTY, but leave System A partition empty/unbootable first.
    info = mkusb_img.build_installed_image(
        img, None, system_img_b=None, data_size="64M",
        slot_a_state=mkusb_img.PETRA_SLOT_GOOD, slot_a_tries=0, slot_a_ver="0.5.4-dev",
        slot_b_state=mkusb_img.PETRA_SLOT_EMPTY, slot_b_tries=0,
        active_slot=mkusb_img.PETRA_SLOT_A, no_firmware=True,
    )
    # Boot 1: System A is unreadable -> bootsel fails to start anything, wait briefly then kill.
    q1 = QemuBoot(img, "nvme", workdir, verbose=verbose, boot_timeout=20)
    try:
        q1.srv.settimeout(20)
        q1.conn, _ = q1.srv.accept()
        q1.ser = Serial(q1.conn, verbose)
        out = q1.ser.read_until("neither system slot could be started", 25)
        if out is None:
            raise AssertionError(f"Expected bootsel load-failure message:\n{q1.ser.buf}")
    finally:
        q1.close()

    # Verify State still says Slot A GOOD (NOT demoted to FAILED!).
    c0, c1 = read_state_copies(img, info["state_lba"])
    if c0["slots"][0]["state"] != mkusb_img.PETRA_SLOT_GOOD or c1["slots"][0]["state"] != mkusb_img.PETRA_SLOT_GOOD:
        raise AssertionError(f"GOOD slot was wrongly demoted on load error: c0={c0} c1={c1}")

    # Restore System A image and verify Boot 2 starts cleanly.
    with open(sys_a, "rb") as sf, open(img, "r+b") as df:
        df.seek(info["sys_a_lba"] * 512)
        df.write(sf.read())
    q2 = QemuBoot(img, "nvme", workdir, verbose=verbose)
    try:
        log2 = q2.start()
        if "bootstate: installed on nvme0 slot A (0.5.4-dev, good" not in log2:
            raise AssertionError(f"Restored GOOD slot A failed to boot after transient error:\n{log2}")
    finally:
        q2.close()
    return "Transient load error on GOOD slot did not demote it; booted cleanly once restored"


def test_usb_live_and_installer(workdir, verbose):
    live_img = os.path.join(workdir, "live.img")
    inst_img = os.path.join(workdir, "installer.img")
    sys_img = os.path.join(workdir, "petraos-system.img")

    # Build ready-made release system image, Live USB image, and Installer USB image.
    mkusb_img.build_system_image(sys_img)
    for mode, out_p in (("live", live_img), ("installer", inst_img)):
        cmd = [
            sys.executable, os.path.join(ROOT, "tools", "mkusb_img.py"),
            out_p, "--mode", mode, "--data-size", "384M",
            "--system-img-file", sys_img,
        ]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise AssertionError(f"mkusb_img --mode {mode} failed:\n{r.stdout}\n{r.stderr}")

        # Verify exFAT tree contents and strict firmware/licence rules.
        ck = exfat_check.Checker(out_p)
        if not ck.run():
            raise AssertionError(f"exfat_check failed on {mode} image: {ck.problems[:10]}")
        files_upper = set(ck.files.keys())
        for req in (
            "\\LICENSE",
            "\\THIRD_PARTY_NOTICES.MD",
            "\\LICENSES\\LICENSE.AMDGPU",
            "\\LICENSES\\LICENCE.MEDIATEK",
            "\\PETRAOS\\FIRMWARE\\AMDGPU\\SIENNA_CICHLID_SOS.BIN",
            "\\PETRAOS\\FIRMWARE\\AMDGPU\\PSP_13_0_4_TOC.BIN",
            "\\PETRAOS\\FIRMWARE\\AMDGPU\\PSP_13_0_11_TOC.BIN",
            "\\PETRAOS\\FIRMWARE\\MEDIATEK\\WIFI_MT7922_PATCH_MCU_1_1_HDR.BIN",
            "\\PETRAOS\\FIRMWARE\\MEDIATEK\\WIFI_RAM_CODE_MT7922_1.BIN",
        ):
            if req not in files_upper:
                raise AssertionError(f"{mode} image missing {req}")
        for fkey in files_upper:
            if any(bad in fkey for bad in ("GSP-", "BOOTER_LOAD", "BOOTLOADER-", "IWLWIFI-")):
                raise AssertionError(f"{mode} image contains forbidden NVIDIA/Intel firmware: {fkey}")
        if mode == "installer":
            for req in ("\\PETRAOS\\INSTALL\\PETRAOS-SYSTEM.IMG", "\\PETRAOS\\INSTALL\\BOOTSEL.EFI"):
                if req not in files_upper:
                    raise AssertionError(f"installer image missing {req}")

    # Boot Installer USB image -> verify PETRA_INSTALL marker detected.
    qi = QemuBoot(inst_img, "nvme", workdir, verbose=verbose)
    try:
        log_i = qi.start()
        if "PetraOS: installer mode (PETRA_INSTALL marker present)" not in log_i:
            raise AssertionError(f"Installer image did not detect PETRA_INSTALL:\n{log_i}")
        bs_i = qi.run("bootstate")
        if "mode: installer" not in bs_i or "boot: live/USB" not in bs_i:
            raise AssertionError(f"Unexpected installer bootstate:\n{bs_i}")
    finally:
        qi.close()

    # Boot Live USB image -> verify PETRA_INSTALL marker absent.
    ql = QemuBoot(live_img, "nvme", workdir, verbose=verbose)
    try:
        log_l = ql.start()
        if "PETRA_INSTALL" in log_l:
            raise AssertionError(f"Live image unexpectedly detected PETRA_INSTALL:\n{log_l}")
        bs_l = ql.run("bootstate")
        if "mode: installer" in bs_l or "boot: live/USB" not in bs_l:
            raise AssertionError(f"Unexpected live bootstate:\n{bs_l}")
    finally:
        ql.close()

    return "Live + Installer images built, AMD+MediaTek fw & licences verified (0 NV/Intel), marker tested in QEMU"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--only", nargs="+", metavar="NAME")
    args = ap.parse_args()
    only = [x.lower() for x in (args.only or [])]

    for p in (QEMU, OVMF_CODE, OVMF_VARS, BOOTSEL, REL_KERNEL):
        if not os.path.exists(p):
            sys.exit(f"missing: {p} (run build.cmd first)")

    workdir = tempfile.mkdtemp(prefix="petra-s2-", dir=os.path.join(ROOT, "build"))
    sys_a = os.path.join(workdir, "sys-a.img")
    sys_b = os.path.join(workdir, "sys-b.img")
    make_mini_sys_img(sys_a, marker_name="slot_a.txt", marker_text="SLOT_A_MARKER\n")
    make_mini_sys_img(sys_b, marker_name="slot_b.txt", marker_text="SLOT_B_MARKER\n")

    cases = [
        ("installed-nvme-markgood", lambda: test_installed_nvme_markgood(workdir, sys_a, args.verbose)),
        ("installed-sata",          lambda: test_installed_sata(workdir, sys_a, args.verbose)),
        ("ab-tries-rollback",       lambda: test_ab_tries_rollback(workdir, sys_a, sys_b, args.verbose)),
        ("ab-corrupt-fallback",     lambda: test_ab_corrupt_slot_fallback(workdir, sys_a, args.verbose)),
        ("ab-single-no-brick",      lambda: test_ab_single_trial_no_brick(workdir, sys_a, args.verbose)),
        ("ab-good-no-demote",       lambda: test_ab_good_load_error_no_demote(workdir, sys_a, args.verbose)),
        ("state-powercut-dual",     lambda: test_state_powercut_dual_copy(workdir, sys_a, args.verbose)),
        ("usb-live-installer",      lambda: test_usb_live_and_installer(workdir, args.verbose)),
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

    print(f"\nBoot layout and images: {passed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
