#!/usr/bin/env python3
"""End-to-end A/B updater verification in QEMU (disk images only):
  1. sign-tool: host ECDSA P-256 keygen/pubkey/sign/verify and tamper detection.
  2. normal-update: download, ECDSA P-256 signature verify, SHA-256 verify, spare
     write + read-back, reboot into slot B (TRIAL -> GOOD after 20 s), slot A preserved.
  3. changed-image: valid signature with 1 tampered byte in image -> rejected & deleted,
     zero bytes written to spare partition or State.
  4. wrong-signature: manifest signed by a different key -> rejected before download,
     zero bytes written to spare partition or State.
  5. older-version: valid signed manifest for an older version -> refused.
  6. lost-connection: server drops connection mid-download -> temp file cleaned up,
     zero bytes written to spare partition or State.
  7. powercut-write: full download succeeds, power cut mid-write to spare slot ->
     reboot starts untouched slot A cleanly, C: passes exfat_check.
  8. bad-update-rollback: valid signed update whose kernel fails to boot ->
     boot selector rolls back to slot A and records last_failed for Settings.
  9. usb-refusal: running from a non-installed disk refuses updates.

Usage:
    python tests/suite/updater_test.py [-v] [--only NAME ...] [--shots DIR]
"""
import argparse
import hashlib
import http.server
import json
import os
import secrets
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import uuid

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tests", "suite"))
sys.path.insert(0, os.path.join(ROOT, "tools"))

from common import PROMPT, QEMU_DIR
from machine import Serial
import boot_layout_test as blt
import exfat_check
import mkusb_img
import ninja_gen
import sign_release

QEMU = os.path.join(QEMU_DIR, "qemu-system-x86_64.exe")
OVMF_CODE = os.path.join(QEMU_DIR, "share", "edk2-x86_64-code.fd")
OVMF_VARS = os.path.join(QEMU_DIR, "share", "edk2-i386-vars.fd")
ESP_DIR = os.path.join(ROOT, "build", "esp")
BOOTSEL = os.path.join(ROOT, "build", "out", "bootsel.efi")


def build_test_updater_exe(workdir, pub65):
    """Compile a throwaway updater.exe in workdir with an ephemeral test public key."""
    vs = ninja_gen.find_visual_studio()
    if not vs:
        raise RuntimeError("Visual Studio compiler not found")
    env = ninja_gen.compiler_environment(vs)

    hdr_path = os.path.join(workdir, "test_pubkey.h")
    with open(hdr_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(sign_release.format_pubkey_header(pub65, macro_guard=False))

    obj_path = os.path.join(workdir, "updater_test.obj")
    exe_path = os.path.join(workdir, "updater.exe")

    cl_exe = shutil.which("cl", path=env.get("PATH"))
    link_exe = shutil.which("link", path=env.get("PATH"))
    if not cl_exe or not link_exe:
        raise RuntimeError("cl.exe / link.exe not found in VS compiler environment")

    cc_cmd = [
        cl_exe, "/nologo", "/c", "/W3", "/we4013", "/we4034", "/O2", "/GS-", "/Gs1048576", "/Zl",
        f"/I{workdir}",
        f"/I{os.path.join(ROOT, 'apps', 'programs')}",
        f"/I{os.path.join(ROOT, 'apps', 'shared')}",
        f"/I{os.path.join(ROOT, 'kernel', 'gpu')}",
        '/DPETRA_UPDATE_TEST_PUBKEY_HEADER="test_pubkey.h"',
        f"/Fo{obj_path}",
        os.path.join(ROOT, "apps", "programs", "updater.c"),
    ]
    r = subprocess.run(cc_cmd, env=env, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"compile test updater.exe failed:\n{r.stdout}\n{r.stderr}")

    link_cmd = [
        link_exe, "/nologo", "/machine:x64", "/Brepro", "/incremental:no", "/manifest:no",
        "/nodefaultlib", "/entry:petra_mainCRTStartup", "/subsystem:console",
        f"/out:{exe_path}",
        obj_path,
        os.path.join(ROOT, "build", "obj", "apps", "tls_crypto.obj"),
        os.path.join(ROOT, "build", "obj", "apps", "tls.obj"),
        os.path.join(ROOT, "build", "obj", "crt", "petra_crt0_main.obj"),
        os.path.join(ROOT, "build", "obj", "crt", "petra_crt0.lib"),
        os.path.join(ROOT, "build", "obj", "system", "ucrtbase.lib"),
        os.path.join(ROOT, "build", "obj", "system", "vcruntime140.lib"),
        "kernel32.lib", "ws2_32.lib", "bcrypt.lib",
    ]
    r = subprocess.run(link_cmd, env=env, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"link test updater.exe failed:\n{r.stdout}\n{r.stderr}")
    return exe_path


def make_test_sys_img(out_path, test_updater_exe, marker_name=None, marker_text=None, corrupt_kernel=False):
    """Build a small 64 MiB FAT32 system partition image including the test updater.exe."""
    tmp_esp = out_path + ".esp"
    if os.path.exists(tmp_esp):
        shutil.rmtree(tmp_esp)
    os.makedirs(os.path.join(tmp_esp, "EFI", "BOOT"), exist_ok=True)
    kdst = os.path.join(tmp_esp, "EFI", "BOOT", "BOOTX64.EFI")
    if corrupt_kernel:
        with open(kdst, "wb") as f:
            f.write(b"NOT_A_VALID_PE_IMAGE_FOR_ROLLBACK_TEST" * 64)
    else:
        shutil.copyfile(os.path.join(ESP_DIR, "EFI", "BOOT", "BOOTX64.EFI"), kdst)

    for name in ("ntdll.dll", "ucrtbase.dll", "vcruntime140.dll", "msvcrt.dll",
                 "cat.exe", "dir.exe", "settings.exe", "readme.txt"):
        src = os.path.join(ESP_DIR, name)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(tmp_esp, name))
    shutil.copyfile(test_updater_exe, os.path.join(tmp_esp, "updater.exe"))
    if marker_name:
        with open(os.path.join(tmp_esp, marker_name), "wb") as f:
            f.write((marker_text or marker_name).encode("ascii"))
    try:
        mkusb_img.build_system_image(out_path, esp_dir=tmp_esp, size_spec="64M", include_tests=True)
    finally:
        shutil.rmtree(tmp_esp, ignore_errors=True)


def hash_region(path, offset, length):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        f.seek(offset)
        rem = length
        while rem > 0:
            b = f.read(min(rem, 1 << 20))
            if not b:
                break
            h.update(b)
            rem -= len(b)
    return h.hexdigest()


class MockFeedServer:
    """Local HTTP server mimicking GitHub's /releases/latest + manifest + asset endpoints."""

    def __init__(self, manifest_bytes, image_path, tamper_byte=False, drop_after=None,
                 asset_name="petraos-system.img", long_csp_len=5000, bad_location_len=0):
        self.manifest_bytes = manifest_bytes
        self.image_path = image_path
        self.tamper_byte = tamper_byte
        self.drop_after = drop_after
        self.asset_name = asset_name
        self.long_csp_len = long_csp_len
        self.bad_location_len = bad_location_len
        self.image_requests = 0

        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                pass

            def do_GET(self):
                if self.path == "/releases/latest":
                    port = parent.port
                    body = json.dumps({
                        "tag_name": "v-test",
                        "assets": [
                            {
                                "name": "petraos-update.manifest",
                                "uploader": {"login": "petra", "id": 1},
                                "browser_download_url": f"http://10.0.2.2:{port}/dl/manifest",
                            },
                            {
                                "name": parent.asset_name,
                                "uploader": {"login": "petra", "id": 1},
                                "browser_download_url": f"http://10.0.2.2:{port}/dl/redirect",
                            },
                        ],
                    }).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.send_header("Connection", "close")
                    self.end_headers()
                    self.wfile.write(body)
                elif self.path == "/dl/manifest":
                    self.send_response(302)
                    if parent.bad_location_len > 0:
                        self.send_header("Location", f"http://10.0.2.2:{parent.port}/dl/" + ("a" * parent.bad_location_len))
                    else:
                        self.send_header("Location", f"http://10.0.2.2:{parent.port}/dl/manifest-body")
                    if parent.long_csp_len > 0:
                        self.send_header("Content-Security-Policy", "default-src 'none'; " + ("x" * parent.long_csp_len))
                    self.send_header("Content-Length", "0")
                    self.send_header("Connection", "close")
                    self.end_headers()
                elif self.path == "/dl/manifest-body":
                    b = parent.manifest_bytes
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(b)))
                    self.send_header("Connection", "close")
                    self.end_headers()
                    self.wfile.write(b)
                elif self.path == "/dl/redirect":
                    self.send_response(302)
                    self.send_header("Location", f"http://10.0.2.2:{parent.port}/dl/image")
                    if parent.long_csp_len > 0:
                        self.send_header("Content-Security-Policy", "default-src 'none'; " + ("y" * parent.long_csp_len))
                    self.send_header("Content-Length", "0")
                    self.send_header("Connection", "close")
                    self.end_headers()
                elif self.path == "/dl/image":
                    parent.image_requests += 1
                    sz = os.path.getsize(parent.image_path)
                    self.send_response(200)
                    self.send_header("Content-Length", str(sz))
                    self.send_header("Connection", "close")
                    self.end_headers()
                    sent = 0
                    with open(parent.image_path, "rb") as f:
                        while True:
                            chunk = f.read(65536)
                            if not chunk:
                                break
                            if parent.tamper_byte and sent == 0 and len(chunk) > 1024:
                                ba = bytearray(chunk)
                                ba[1024] ^= 0x01
                                chunk = bytes(ba)
                            if parent.drop_after is not None and sent + len(chunk) >= parent.drop_after:
                                take = max(0, parent.drop_after - sent)
                                if take:
                                    self.wfile.write(chunk[:take])
                                    self.wfile.flush()
                                return  # abrupt close before Content-Length
                            self.wfile.write(chunk)
                            sent += len(chunk)
                else:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.send_header("Connection", "close")
                    self.end_headers()

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    @property
    def feed_url(self):
        return f"http://10.0.2.2:{self.port}/releases/latest"

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


class NetQemuBoot:
    """QEMU boot of an installed A/B NVMe image with SLIRP networking (e1000)."""

    def __init__(self, img_path, workdir, verbose=False, boot_timeout=90, extra_args=()):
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
            "-netdev", "user,id=n0", "-device", "e1000,netdev=n0",
            "-display", "none", "-rtc", "base=localtime",
            "-drive", f"if=pflash,format=raw,readonly=on,file={OVMF_CODE}",
            "-drive", f"if=pflash,format=raw,file={self.vars_fd}",
            "-drive", f"file={img_path},format=raw,if=none,id=d0",
            "-device", "nvme,drive=d0,serial=updtest,bootindex=1",
            "-serial", f"tcp:127.0.0.1:{port}",
            *extra_args,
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

    def run(self, command, timeout=120):
        self.ser.send(command.encode("ascii") + b"\r")
        out = self.ser.read_until(PROMPT, timeout)
        if out is None:
            raise RuntimeError(f"timed out on {command!r}:\n" + self.ser.buf)
        return out

    def wait_net(self):
        # Ensure DHCP has completed before hitting 10.0.2.2.
        for _ in range(15):
            out = self.run("net", timeout=15)
            if "10.0.2." in out:
                return
            time.sleep(0.5)
        raise RuntimeError("DHCP did not assign 10.0.2.x address")

    def kill_hard(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait(timeout=10)

    def close(self):
        try:
            if self.proc.poll() is None:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=5)
        finally:
            for s in (self.conn, self.srv):
                try:
                    if s:
                        s.close()
                except OSError:
                    pass


def make_installed_base(workdir, sys_a_img, ver_a="0.5.4"):
    img = os.path.join(workdir, f"inst-{uuid.uuid4().hex[:6]}.img")
    info = mkusb_img.build_installed_image(
        img,
        bootsel_path=BOOTSEL,
        system_img_a=sys_a_img,
        system_img_b=None,
        data_size="256M",
        slot_a_state=2,  # GOOD
        slot_a_tries=0,
        slot_a_ver=ver_a,
        slot_b_state=0,  # EMPTY
        slot_b_tries=0,
        slot_b_ver="",
        active_slot=0,
        no_firmware=True,
    )
    return img, info


# ------------------------------------------------------------------ Test cases

def test_sign_tool(workdir):
    key_path = os.path.join(workdir, "ephemeral-sign-test.pem")
    hdr_path = os.path.join(workdir, "ephemeral-pub.h")
    img_path = os.path.join(workdir, "dummy.img")
    man_path = os.path.join(workdir, "dummy.manifest")
    with open(img_path, "wb") as f:
        f.write(b"PETRA_SIGN_TEST_DATA" * 4096)

    tool = os.path.join(ROOT, "tools", "sign_release.py")
    subprocess.run([sys.executable, tool, "keygen", "--out", key_path], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([sys.executable, tool, "pubkey", "--key", key_path, "--header", hdr_path], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([
        sys.executable, tool, "sign", "--key", key_path, "--image", img_path,
        "--version", "0.5.5", "--notes", "First fix", "--out", man_path,
    ], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([
        sys.executable, tool, "verify", "--pubkey", hdr_path, "--manifest", man_path, "--image", img_path,
    ], check=True, stdout=subprocess.DEVNULL)

    # Flip 1 byte in manifest -> verify must fail.
    bad_man = os.path.join(workdir, "bad.manifest")
    raw = bytearray(open(man_path, "rb").read())
    raw[10] ^= 0x01
    open(bad_man, "wb").write(raw)
    r = subprocess.run([sys.executable, tool, "verify", "--pubkey", hdr_path, "--manifest", bad_man], capture_output=True)
    if r.returncode == 0:
        raise AssertionError("sign_release verify accepted tampered manifest")
    return "keygen/pubkey/sign/verify OK, tampered manifest rejected"


def test_normal_update(workdir, priv_d, sys_a, sys_b, verbose):
    img, info = make_installed_base(workdir, sys_a, ver_a="0.5.4")
    sz_b, sha_b = sign_release.sha256_file(sys_b)
    man = sign_release.build_signed_manifest(
        priv_d, "0.5.5", sz_b, sha_b, date_str="2026-12-29",
        notes=["New version 0.5.5 for updater test."],
    )
    srv = MockFeedServer(man, sys_b)
    try:
        q = NetQemuBoot(img, workdir, verbose=verbose)
        try:
            q.start()
            q.wait_net()
            chk = q.run(f"C:\\PetraOS\\system\\updater.exe check --current 0.5.4 --feed {srv.feed_url}", timeout=60)
            if "FOUND_VER 0.5.5" not in chk or "FOUND_DONE" not in chk:
                raise AssertionError(f"updater check failed:\n{chk}")
            inst = q.run(f"C:\\PetraOS\\system\\updater.exe install --current 0.5.4 --feed {srv.feed_url}", timeout=180)
            if "READY 0.5.5" not in inst or "PHASE copy" not in inst:
                raise AssertionError(f"updater install failed:\n{inst}")
            # Temp file must be deleted after install.
            dir_tmp = q.run("dir C:\\Home\\.petra")
            if "update.tmp" in dir_tmp:
                raise AssertionError(f"update.tmp was not deleted:\n{dir_tmp}")
        finally:
            q.close()
    finally:
        srv.close()

    # Reboot and verify slot B (0.5.5) boots and confirms GOOD after 20 s.
    q2 = NetQemuBoot(img, workdir, verbose=verbose)
    try:
        q2.start()
        marker = q2.run("cat C:\\PetraOS\\system\\slot_marker.txt")
        if "SLOT_B_055" not in marker:
            raise AssertionError(f"reboot did not boot new slot B:\n{marker}")
        time.sleep(22)
        bs_out = q2.run("bootstate")
        if "running slot B" not in bs_out or "slot B: good" not in bs_out or "0.5.5" not in bs_out:
            raise AssertionError(f"slot B did not confirm GOOD:\n{bs_out}")
        if "slot A: good" not in bs_out or "0.5.4" not in bs_out:
            raise AssertionError(f"slot A was not preserved:\n{bs_out}")
    finally:
        q2.close()
    return "0.5.4 -> 0.5.5 verified, booted slot B, confirmed GOOD, slot A preserved"


def test_changed_image(workdir, priv_d, sys_a, sys_b, verbose):
    img, info = make_installed_base(workdir, sys_a, ver_a="0.5.4")
    spare_off = info["sys_b_lba"] * 512
    spare_len = mkusb_img.SYS_PART_MB << 20
    spare_sha0 = hash_region(img, spare_off, spare_len)
    c0_before, c1_before = blt.read_state_copies(img, info["state_lba"])

    sz_b, sha_b = sign_release.sha256_file(sys_b)
    man = sign_release.build_signed_manifest(priv_d, "0.5.5", sz_b, sha_b)
    srv = MockFeedServer(man, sys_b, tamper_byte=True)
    try:
        q = NetQemuBoot(img, workdir, verbose=verbose)
        try:
            q.start()
            q.wait_net()
            out = q.run(f"C:\\PetraOS\\system\\updater.exe install --current 0.5.4 --feed {srv.feed_url}", timeout=180)
            if "ERROR hash" not in out:
                raise AssertionError(f"expected ERROR hash on tampered image:\n{out}")
            if "update.tmp" in q.run("dir C:\\Home\\.petra"):
                raise AssertionError("update.tmp was not deleted after hash mismatch")
        finally:
            q.close()
    finally:
        srv.close()

    if hash_region(img, spare_off, spare_len) != spare_sha0:
        raise AssertionError("spare partition was modified despite hash failure!")
    c0_after, c1_after = blt.read_state_copies(img, info["state_lba"])
    if c0_after["seq"] != c0_before["seq"] or c1_after["seq"] != c1_before["seq"]:
        raise AssertionError("State partition changed despite hash failure!")
    return "tampered image rejected (ERROR hash), temp deleted, spare & State untouched"


def test_wrong_signature(workdir, sys_a, sys_b, verbose):
    img, info = make_installed_base(workdir, sys_a, ver_a="0.5.4")
    spare_off = info["sys_b_lba"] * 512
    spare_len = mkusb_img.SYS_PART_MB << 20
    spare_sha0 = hash_region(img, spare_off, spare_len)
    c0_before, _ = blt.read_state_copies(img, info["state_lba"])

    wrong_d = secrets.randbelow(sign_release.P256_N - 1) + 1
    sz_b, sha_b = sign_release.sha256_file(sys_b)
    man = sign_release.build_signed_manifest(wrong_d, "0.5.5", sz_b, sha_b)
    srv = MockFeedServer(man, sys_b)
    try:
        q = NetQemuBoot(img, workdir, verbose=verbose)
        try:
            q.start()
            q.wait_net()
            out = q.run(f"C:\\PetraOS\\system\\updater.exe install --current 0.5.4 --feed {srv.feed_url}", timeout=60)
            if "ERROR untrusted" not in out:
                raise AssertionError(f"expected ERROR untrusted on wrong signature:\n{out}")
            if srv.image_requests != 0:
                raise AssertionError(f"image should never be downloaded on bad signature (reqs={srv.image_requests})")
        finally:
            q.close()
    finally:
        srv.close()

    if hash_region(img, spare_off, spare_len) != spare_sha0:
        raise AssertionError("spare partition modified on wrong signature!")
    c0_after, _ = blt.read_state_copies(img, info["state_lba"])
    if c0_after["seq"] != c0_before["seq"]:
        raise AssertionError("State modified on wrong signature!")
    return "wrong signature rejected (ERROR untrusted) before download, drive untouched"


def test_older_version(workdir, priv_d, sys_a, sys_b, verbose):
    img, info = make_installed_base(workdir, sys_a, ver_a="0.5.4")
    sz_b, sha_b = sign_release.sha256_file(sys_b)
    man = sign_release.build_signed_manifest(priv_d, "0.5.3", sz_b, sha_b)
    srv = MockFeedServer(man, sys_b)
    try:
        q = NetQemuBoot(img, workdir, verbose=verbose)
        try:
            q.start()
            q.wait_net()
            chk = q.run(f"C:\\PetraOS\\system\\updater.exe check --current 0.5.4 --feed {srv.feed_url}", timeout=60)
            if "UPTODATE" not in chk:
                raise AssertionError(f"older version should report UPTODATE:\n{chk}")
            inst = q.run(f"C:\\PetraOS\\system\\updater.exe install --current 0.5.4 --feed {srv.feed_url}", timeout=60)
            if "ERROR older" not in inst:
                raise AssertionError(f"older version install should report ERROR older:\n{inst}")
            if srv.image_requests != 0:
                raise AssertionError("older version should not download image")
        finally:
            q.close()
    finally:
        srv.close()
    return "older version 0.5.3 refused while running 0.5.4"


def test_lost_connection(workdir, priv_d, sys_a, sys_b, verbose):
    img, info = make_installed_base(workdir, sys_a, ver_a="0.5.4")
    spare_off = info["sys_b_lba"] * 512
    spare_len = mkusb_img.SYS_PART_MB << 20
    spare_sha0 = hash_region(img, spare_off, spare_len)
    c0_before, _ = blt.read_state_copies(img, info["state_lba"])

    sz_b, sha_b = sign_release.sha256_file(sys_b)
    man = sign_release.build_signed_manifest(priv_d, "0.5.5", sz_b, sha_b)
    srv = MockFeedServer(man, sys_b, drop_after=sz_b // 4)
    try:
        q = NetQemuBoot(img, workdir, verbose=verbose)
        try:
            q.start()
            q.wait_net()
            out = q.run(f"C:\\PetraOS\\system\\updater.exe install --current 0.5.4 --feed {srv.feed_url}", timeout=120)
            if "ERROR network" not in out:
                raise AssertionError(f"expected ERROR network on dropped connection:\n{out}")
            if "update.tmp" in q.run("dir C:\\Home\\.petra"):
                raise AssertionError("update.tmp not cleaned up after connection drop")
        finally:
            q.close()
    finally:
        srv.close()

    if hash_region(img, spare_off, spare_len) != spare_sha0:
        raise AssertionError("spare partition modified after dropped download!")
    c0_after, _ = blt.read_state_copies(img, info["state_lba"])
    if c0_after["seq"] != c0_before["seq"]:
        raise AssertionError("State modified after dropped download!")
    return "dropped connection handled cleanly (ERROR network), temp deleted, drive untouched"


def test_powercut_write(workdir, priv_d, sys_a, sys_b, verbose):
    img, info = make_installed_base(workdir, sys_a, ver_a="0.5.4")
    sz_b, sha_b = sign_release.sha256_file(sys_b)
    man = sign_release.build_signed_manifest(priv_d, "0.5.5", sz_b, sha_b)
    srv = MockFeedServer(man, sys_b)
    try:
        q = NetQemuBoot(img, workdir, verbose=verbose)
        try:
            q.start()
            q.wait_net()
            cmd = f"C:\\PetraOS\\system\\updater.exe install --current 0.5.4 --feed {srv.feed_url}\r"
            q.ser.send(cmd.encode("ascii"))
            # Wait until download + verification finish and spare-partition writing starts.
            got = q.ser.read_until("PHASE copy", 120)
            if got is None:
                raise AssertionError("never reached PHASE copy:\n" + q.ser.buf)
            time.sleep(0.15)
            q.kill_hard()
        finally:
            q.close()
    finally:
        srv.close()

    # Reboot: untouched slot A (0.5.4) must boot cleanly, slot B must NOT be active!
    q2 = NetQemuBoot(img, workdir, verbose=verbose)
    try:
        q2.start()
        marker = q2.run("cat C:\\PetraOS\\system\\slot_marker.txt")
        if "SLOT_A_054" not in marker:
            raise AssertionError(f"power cut mid-write broke slot A boot:\n{marker}")
        bs_out = q2.run("bootstate")
        if "running slot A" not in bs_out or "active=A" not in bs_out:
            raise AssertionError(f"unexpected bootstate after mid-write power cut:\n{bs_out}")
    finally:
        q2.close()
    return "power cut mid-write left slot A intact and active"


def test_bad_update_rollback(workdir, priv_d, sys_a, sys_bad, verbose, shots_dir=None):
    img, info = make_installed_base(workdir, sys_a, ver_a="0.5.4")
    sz_bad, sha_bad = sign_release.sha256_file(sys_bad)
    man = sign_release.build_signed_manifest(priv_d, "0.5.6", sz_bad, sha_bad)
    srv = MockFeedServer(man, sys_bad)
    try:
        q = NetQemuBoot(img, workdir, verbose=verbose)
        try:
            q.start()
            q.wait_net()
            out = q.run(f"C:\\PetraOS\\system\\updater.exe install --current 0.5.4 --feed {srv.feed_url}", timeout=180)
            if "READY 0.5.6" not in out:
                raise AssertionError(f"expected READY 0.5.6:\n{out}")
        finally:
            q.close()
    finally:
        srv.close()

    # Reboot: bootsel tries slot B (0.5.6), LoadImage fails -> immediately falls back to slot A (0.5.4)
    # and records last_failed_slot = B, last_failed_ver = "0.5.6".
    q2 = NetQemuBoot(img, workdir, verbose=verbose)
    try:
        q2.start()
        marker = q2.run("cat C:\\PetraOS\\system\\slot_marker.txt")
        if "SLOT_A_054" not in marker:
            raise AssertionError(f"rollback did not return to slot A:\n{marker}")
        bs_out = q2.run("bootstate")
        if "running slot A" not in bs_out or "0.5.6" not in bs_out or "failed" not in bs_out.lower():
            raise AssertionError(f"rollback did not record failed 0.5.6:\n{bs_out}")
        if shots_dir:
            os.makedirs(shots_dir, exist_ok=True)
            q2.run("C:\\PetraOS\\system\\settings.exe --updates &", timeout=30)
            time.sleep(2.0)
            q2.run("screenshot C:\\upd_rollback.png", timeout=30)
    finally:
        q2.close()

    if shots_dir:
        out_png = os.path.join(shots_dir, "upd_rollback.png")
        ck = exfat_check.Checker(img)
        try:
            ck.run(extract=("\\upd_rollback.png", out_png))
        finally:
            ck.f.close()
    return "unbootable 0.5.6 rolled back to 0.5.4 and recorded failure"


def test_usb_refusal(workdir, test_updater_exe, verbose, shots_dir=None):
    # Boot a standard Live USB-style image (no State partition) -> updater must refuse with ERROR usb.
    usb_img = os.path.join(workdir, "live-usb.img")
    tmp_esp = os.path.join(workdir, "usb-esp")
    if os.path.exists(tmp_esp):
        shutil.rmtree(tmp_esp)
    os.makedirs(os.path.join(tmp_esp, "EFI", "BOOT"), exist_ok=True)
    shutil.copyfile(os.path.join(ESP_DIR, "EFI", "BOOT", "BOOTX64.EFI"),
                    os.path.join(tmp_esp, "EFI", "BOOT", "BOOTX64.EFI"))
    for name in ("ntdll.dll", "ucrtbase.dll", "vcruntime140.dll", "msvcrt.dll", "settings.exe"):
        shutil.copyfile(os.path.join(ESP_DIR, name), os.path.join(tmp_esp, name))
    shutil.copyfile(test_updater_exe, os.path.join(tmp_esp, "updater.exe"))

    subprocess.run([
        sys.executable, os.path.join(ROOT, "tools", "mkusb_img.py"),
        usb_img, "--esp", tmp_esp, "--esp-size", "64M", "--data-size", "64M",
        "--include-tests", "--no-firmware",
    ], check=True, stdout=subprocess.DEVNULL)

    q = NetQemuBoot(usb_img, workdir, verbose=verbose)
    try:
        q.start()
        out = q.run("C:\\PetraOS\\system\\updater.exe check --current 0.5.4", timeout=30)
        if "ERROR usb" not in out:
            raise AssertionError(f"USB boot should report ERROR usb:\n{out}")
        if shots_dir:
            os.makedirs(shots_dir, exist_ok=True)
            q.run("C:\\PetraOS\\system\\settings.exe --updates &", timeout=30)
            time.sleep(2.0)
            q.run("screenshot C:\\upd_usb.png", timeout=30)
    finally:
        q.close()

    if shots_dir:
        out_png = os.path.join(shots_dir, "upd_usb.png")
        ck = exfat_check.Checker(usb_img)
        try:
            ck.run(extract=("\\upd_usb.png", out_png))
        finally:
            ck.f.close()
    return "USB boot cleanly refused updates (ERROR usb)"


def test_long_headers(workdir, priv_d, sys_a, sys_b, verbose):
    img, _ = make_installed_base(workdir, sys_a, ver_a="0.5.4")
    sz_b, sha_b = sign_release.sha256_file(sys_b)
    manifest = sign_release.build_signed_manifest(priv_d, "0.5.5", sz_b, sha_b,
                                                  date_str="2026-12-29", notes=["Long header check"])

    # 1) 12 KB ignored header (larger than the 8 KB line buffer) must drain cleanly and pass.
    srv_ok = MockFeedServer(manifest, sys_b, long_csp_len=12000)
    # 2) Oversized Location header (> 4 KB MAX_URL, inside 8 KB line buffer) must fail closed.
    srv_bad4 = MockFeedServer(manifest, sys_b, long_csp_len=0, bad_location_len=4200)
    # 3) Oversized Location header (> 8 KB line buffer, truncated path) must also fail closed.
    srv_bad9 = MockFeedServer(manifest, sys_b, long_csp_len=0, bad_location_len=9000)
    q = NetQemuBoot(img, workdir, verbose=verbose)
    try:
        q.start()
        q.wait_net()
        out_ok = q.run(f"C:\\PetraOS\\system\\updater.exe check --feed {srv_ok.feed_url} --current 0.5.4", timeout=45)
        if "FOUND_VER 0.5.5" not in out_ok:
            raise AssertionError(f"12 KB ignored CSP header failed check:\n{out_ok}")
        out_bad4 = q.run(f"C:\\PetraOS\\system\\updater.exe check --feed {srv_bad4.feed_url} --current 0.5.4", timeout=45)
        if "ERROR network" not in out_bad4 or "redirect URL too long" not in out_bad4:
            raise AssertionError(f"4.2 KB Location header should fail with redirect URL too long:\n{out_bad4}")
        out_bad9 = q.run(f"C:\\PetraOS\\system\\updater.exe check --feed {srv_bad9.feed_url} --current 0.5.4", timeout=45)
        if "ERROR network" not in out_bad9 or "redirect URL too long" not in out_bad9:
            raise AssertionError(f"9 KB truncated Location header should fail with redirect URL too long:\n{out_bad9}")
    finally:
        q.close()
        srv_ok.close()
        srv_bad4.close()
        srv_bad9.close()
    return "12 KB ignored CSP header drained cleanly; 4.2 KB & 9 KB Locations rejected"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--only", nargs="+", metavar="NAME")
    ap.add_argument("--shots", default=None, help="Directory to save UI screenshots")
    args = ap.parse_args()
    only = [x.lower() for x in (args.only or [])]

    for p in (QEMU, OVMF_CODE, OVMF_VARS, BOOTSEL, os.path.join(ESP_DIR, "EFI", "BOOT", "BOOTX64.EFI")):
        if not os.path.exists(p):
            sys.exit(f"missing: {p}")

    workdir = tempfile.mkdtemp(prefix="petra-upd-", dir=os.path.join(ROOT, "build"))
    try:
        # Ephemeral throwaway keypair in memory only (never committed or saved to repo).
        priv_d = secrets.randbelow(sign_release.P256_N - 1) + 1
        pub65 = sign_release.pubkey_from_priv(priv_d)
        test_updater = build_test_updater_exe(workdir, pub65)

        sys_a = os.path.join(workdir, "sys_a_054.img")
        sys_b = os.path.join(workdir, "sys_b_055.img")
        sys_bad = os.path.join(workdir, "sys_bad_056.img")
        make_test_sys_img(sys_a, test_updater, marker_name="slot_marker.txt", marker_text="SLOT_A_054\n")
        make_test_sys_img(sys_b, test_updater, marker_name="slot_marker.txt", marker_text="SLOT_B_055\n")
        make_test_sys_img(sys_bad, test_updater, corrupt_kernel=True)

        cases = [
            ("sign-tool", lambda: test_sign_tool(workdir)),
            ("normal-update", lambda: test_normal_update(workdir, priv_d, sys_a, sys_b, args.verbose)),
            ("changed-image", lambda: test_changed_image(workdir, priv_d, sys_a, sys_b, args.verbose)),
            ("wrong-signature", lambda: test_wrong_signature(workdir, sys_a, sys_b, args.verbose)),
            ("older-version", lambda: test_older_version(workdir, priv_d, sys_a, sys_b, args.verbose)),
            ("lost-connection", lambda: test_lost_connection(workdir, priv_d, sys_a, sys_b, args.verbose)),
            ("powercut-write", lambda: test_powercut_write(workdir, priv_d, sys_a, sys_b, args.verbose)),
            ("bad-update-rollback", lambda: test_bad_update_rollback(workdir, priv_d, sys_a, sys_bad, args.verbose, args.shots)),
            ("usb-refusal", lambda: test_usb_refusal(workdir, test_updater, args.verbose, args.shots)),
            ("long-headers", lambda: test_long_headers(workdir, priv_d, sys_a, sys_b, args.verbose)),
        ]
        if only:
            cases = [(n, fn) for n, fn in cases if any(o in n for o in only)]

        passed = 0
        failed = 0
        for name, fn in cases:
            t0 = time.time()
            try:
                info = fn()
                print(f"ok   {name:<20s} ({time.time() - t0:5.1f}s)  {info}", flush=True)
                passed += 1
            except Exception as e:
                print(f"FAIL {name:<20s} ({time.time() - t0:5.1f}s)  {e}", flush=True)
                failed += 1

        print(f"\nUpdater: {passed} passed, {failed} failed")
        return 1 if failed else 0
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
