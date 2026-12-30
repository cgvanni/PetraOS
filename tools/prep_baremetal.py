#!/usr/bin/env python3
"""Bare-metal USB boot stick, GPU/Wi-Fi firmware, and portable app (Brave/VS Code) setup helper.

Usage:
    python tools/prep_baremetal.py                                         # verify build\\esp readiness
    python tools/prep_baremetal.py --copy-usb D:\\                         # copy build\\esp\\* to FAT32 boot partition
    python tools/prep_baremetal.py --data-drive E:\\ --gpu ga102 --wifi --brave --vscode
    python tools/prep_baremetal.py --data-drive E:\\ --gpu navi21 --wifi --brave --vscode
    python tools/prep_baremetal.py --fetch-fw <path> --gpu navi21          # download & validate GPU firmware only
    python tools/prep_baremetal.py --fw-dir <path> --gpu navi21            # validate GPU firmware blobs in DIR
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import sys
import tempfile
import urllib.request
import zipfile

import targets

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ESP = os.path.join(ROOT, "build", "esp")
RELEASE_KERNEL = os.path.join(ROOT, "build", "out", "BOOTX64-release.EFI")
BRAVE_CMD_ASSET = os.path.join(ROOT, "assets", "boot", "brave.cmd")
VSCODE_CMD_ASSET = os.path.join(ROOT, "assets", "boot", "vscode.cmd")

LINUX_FW_REV = "9a2a3333228a853a6e1f0fbb4ce0176335c337df"
LINUX_AMD_FW_BASE = f"https://gitlab.com/kernel-firmware/linux-firmware/-/raw/{LINUX_FW_REV}/amdgpu/"
LINUX_NV_FW_BASE = f"https://gitlab.com/kernel-firmware/linux-firmware/-/raw/{LINUX_FW_REV}/nvidia/ga102/gsp/"
LINUX_IWL_FW_BASE = f"https://gitlab.com/kernel-firmware/linux-firmware/-/raw/{LINUX_FW_REV}/intel/iwlwifi/"
LINUX_MTK_FW_BASE = f"https://gitlab.com/kernel-firmware/linux-firmware/-/raw/{LINUX_FW_REV}/mediatek/"
BUNDLED_FW_DIR = os.path.join(ROOT, "third_party", "firmware")

# Pinned SHA-256 digests of the unmodified AMD + MediaTek firmware blobs from
# linux-firmware commit LINUX_FW_REV (cached files are verified against these).
BUNDLED_FW_SHA256 = {
    "amdgpu/dcn_3_1_4_dmcub.bin":             "454d3eb73045d0a46f9014c42c76df9e65ae9e5da45b8c331584443fe49a8516",
    "amdgpu/gc_11_0_1_imu.bin":               "ac71f4eec713fc35b4a1fe27531e3eb04edd81eeac2cef64df01ac50d8510805",
    "amdgpu/gc_11_0_1_me.bin":                "62c5e749ad848941e5d8b85f66eeb2b969ee82919724dfd94dbf6e354be8befc",
    "amdgpu/gc_11_0_1_mec.bin":               "b0a4006b3934adc1d7996e6d901206dea37203b4839debe4a5ed4e393a615cbb",
    "amdgpu/gc_11_0_1_pfp.bin":               "449c72cae1c57838185197ad4003aeee7ccbdba892a28bb2624d9e85f57a2df1",
    "amdgpu/gc_11_0_1_rlc.bin":               "5f07dc1f0a75ecd9cb56d805ea869184a50ed9e43d811ebf833b8906534650ef",
    "amdgpu/gc_11_0_4_imu.bin":               "ac71f4eec713fc35b4a1fe27531e3eb04edd81eeac2cef64df01ac50d8510805",
    "amdgpu/gc_11_0_4_me.bin":                "e310c7293da21f8042fb60b867cc97107191e21104e1a73523fa7bc3f1176e5f",
    "amdgpu/gc_11_0_4_mec.bin":               "9b73415db92b185450ff769db4f66636794343e9f968335d62fea6c8142f5e38",
    "amdgpu/gc_11_0_4_pfp.bin":               "e475f7e1afd6d475c164f109446bdb76c37bb02db45b945fe17ceb7a80cd984f",
    "amdgpu/gc_11_0_4_rlc.bin":               "257ced82d7bec41249b06592ee0c44fb8f9262de2c6af9c52dc6f6a8a702063e",
    "amdgpu/psp_13_0_11_ta.bin":              "f4a2687e1cd940b016e308bc87b9b840f845526d9ef21147416d89c1c72a7944",
    "amdgpu/psp_13_0_11_toc.bin":             "11e3529d748e2b6b204681183360a6ead80665b8deda996dfcf35973f789fc3d",
    "amdgpu/psp_13_0_4_ta.bin":               "f4a2687e1cd940b016e308bc87b9b840f845526d9ef21147416d89c1c72a7944",
    "amdgpu/psp_13_0_4_toc.bin":              "11e3529d748e2b6b204681183360a6ead80665b8deda996dfcf35973f789fc3d",
    "amdgpu/sdma_6_0_1.bin":                  "708c2c2c45262c98ebe8e34e32c3f1ce8eb5b007bab560c9ea9b576a8e4d6768",
    "amdgpu/sienna_cichlid_ce.bin":           "156769265ed26c8cb14902a13e14871732245daeffb793bdf394c1bd3de76f00",
    "amdgpu/sienna_cichlid_me.bin":           "fbdf0e27e1c232e5b0a69f52efd5692a1803ec2a0d77201ea678dc8bc6407116",
    "amdgpu/sienna_cichlid_mec.bin":          "ce7442ce45828e5726bb7b05d1fba7f228dd184f5c0a9daf6647a025540d7d39",
    "amdgpu/sienna_cichlid_mec2.bin":         "ce7442ce45828e5726bb7b05d1fba7f228dd184f5c0a9daf6647a025540d7d39",
    "amdgpu/sienna_cichlid_pfp.bin":          "fa904ab1609ab090d90edc0d11132fc9821a05800466b04a193c62d5a5c2d5ae",
    "amdgpu/sienna_cichlid_rlc.bin":          "19d19bce396b6dc725acb87cdf419e6151a1b2961ff43d6e026e17ecf20c83d0",
    "amdgpu/sienna_cichlid_sdma.bin":         "1aad9d95e1205d4a0c8da01670aa9fc6f77010ac04a321d8c644f581ada6c7ce",
    "amdgpu/sienna_cichlid_smc.bin":          "0eb99764288f764fd853d6973693ffa52419cc7ba62074aee85df4a3e8d0286d",
    "amdgpu/sienna_cichlid_sos.bin":          "67706b9e1545bf68850bf9cea97660af5972574ecb0ca30041174efbb59fac37",
    "amdgpu/sienna_cichlid_ta.bin":           "dc28d6a9abc3e3a1e9e8c4f787fc179a3e02bd1d5d6a72f178f88b1ad5e61569",
    "mediatek/WIFI_MT7922_patch_mcu_1_1_hdr.bin": "88170a049a9447da71597d4130517a696936c70b58f1b3075aadfd0bc9483397",
    "mediatek/WIFI_RAM_CODE_MT7922_1.bin":    "c9ec89b9c819998d1a90542ca8d4ef623edcf73404eb250744f71cea438cef85",
}
BRAVE_RELEASES_API = "https://api.github.com/repos/brave/brave-browser/releases/latest"
VSCODE_RELEASES_API = "https://update.code.visualstudio.com/api/update/win32-x64-archive/stable/latest"
USER_AGENT = "petra-prep/1.0"

MAX_BOOT_FILES = 128
MAX_BOOT_FILE_SIZE = 64 << 20
IWL_TLV_UCODE_MAGIC = 0x0A4C5749

BRAVE_CMD_DEFAULT = (
    "rem Launch Brave Browser on PetraOS (requires portable Brave in C:\\Brave).\r\n"
    "rem Install from your host PC: python tools\\prep_baremetal.py --data-drive E: --brave\r\n"
    "cd \"C:\\Brave\"\r\n"
    "brave.exe --no-sandbox --use-gl=angle --use-angle=vulkan "
    "--ignore-gpu-blocklist --disable-gpu-vsync --no-first-run "
    "--disable-features=OptimizationGuideModelExecution,OnDeviceModelExecution,"
    "OnDeviceModelPerformanceParams,OnDeviceModelService,OptimizationGuideOnDeviceModel "
    "--user-data-dir=C:\\BraveData\r\n"
)

VSCODE_CMD_DEFAULT = (
    "rem Launch Visual Studio Code on PetraOS (requires portable VS Code in C:\\VSCode).\r\n"
    "rem Install from your host PC: python tools\\prep_baremetal.py --data-drive E: --vscode\r\n"
    "cd \"C:\\VSCode\"\r\n"
    "Code.exe --no-sandbox --disable-gpu "
    "--user-data-dir=C:\\VSCodeData --extensions-dir=C:\\VSCodeData\\extensions\r\n"
)

SIENNA_CICHLID_FW = [
    ("sienna_cichlid_sos.bin",  "PSP Secure OS (required)"),
    ("sienna_cichlid_ta.bin",   "PSP Trusted Applications (required)"),
    ("sienna_cichlid_smc.bin",  "SMU / Power Management (required)"),
    ("sienna_cichlid_rlc.bin",  "RLC RunList Controller (required)"),
    ("sienna_cichlid_sdma.bin", "SDMA 5.2 DMA Engine (required)"),
    ("sienna_cichlid_mec.bin",  "MEC Compute Engine 1 (required)"),
    ("sienna_cichlid_mec2.bin", "MEC Compute Engine 2 (required)"),
    ("sienna_cichlid_pfp.bin",  "GFX Prefetch Parser (optional for compute-only)"),
    ("sienna_cichlid_me.bin",   "GFX MicroEngine (optional for compute-only)"),
    ("sienna_cichlid_ce.bin",   "GFX Constant Engine (optional for compute-only)"),
]

PHOENIX_780M_FW = [
    ("psp_13_0_4_toc.bin",      "PSP 13.0.4 Table of Contents (required)"),
    ("psp_13_0_4_ta.bin",       "PSP 13.0.4 Trusted Applications (optional)"),
    ("gc_11_0_1_imu.bin",       "GC 11.0.1 Integrated Management Unit (required)"),
    ("gc_11_0_1_rlc.bin",       "GC 11.0.1 RLC RunList Controller (required)"),
    ("gc_11_0_1_pfp.bin",       "GC 11.0.1 RS64 Prefetch Parser (required)"),
    ("gc_11_0_1_me.bin",        "GC 11.0.1 RS64 MicroEngine (required)"),
    ("gc_11_0_1_mec.bin",       "GC 11.0.1 RS64 Compute Engine (required)"),
    ("sdma_6_0_1.bin",          "SDMA 6.0.1 DMA Engine (required)"),
    ("dcn_3_1_4_dmcub.bin",     "DCN 3.1.4 Display MCU (optional)"),
]

PHOENIX2_740M_FW = [
    ("psp_13_0_11_toc.bin",     "PSP 13.0.11 Table of Contents (required)"),
    ("psp_13_0_11_ta.bin",      "PSP 13.0.11 Trusted Applications (optional)"),
    ("gc_11_0_4_imu.bin",       "GC 11.0.4 Integrated Management Unit (required)"),
    ("gc_11_0_4_rlc.bin",       "GC 11.0.4 RLC RunList Controller (required)"),
    ("gc_11_0_4_pfp.bin",       "GC 11.0.4 RS64 Prefetch Parser (required)"),
    ("gc_11_0_4_me.bin",        "GC 11.0.4 RS64 MicroEngine (required)"),
    ("gc_11_0_4_mec.bin",       "GC 11.0.4 RS64 Compute Engine (required)"),
    ("sdma_6_0_1.bin",          "SDMA 6.0.1 DMA Engine (required)"),
    ("dcn_3_1_4_dmcub.bin",     "DCN 3.1.4 Display MCU (optional)"),
]

GA102_RTX3080_FW = [
    ("booter_load-535.113.01.bin",   "SEC2 HS GSP Booter Load (required)"),
    ("booter_unload-535.113.01.bin", "SEC2 HS GSP Booter Unload (required)"),
    ("bootloader-535.113.01.bin",    "GSP RISC-V Bootloader (required)"),
    ("gsp-535.113.01.bin",           "GSP-RM 535.113.01 ELF Firmware (required)"),
]

IWL_WIFI_FW = [
    ("iwlwifi-cc-a0-77.ucode",       "Intel Wi-Fi 6 AX200 (API-77)"),
    ("iwlwifi-Qu-b0-hr-b0-77.ucode", "Intel Wi-Fi 6 AX201 Qu-B0 (API-77)"),
    ("iwlwifi-Qu-c0-hr-b0-77.ucode", "Intel Wi-Fi 6 AX201 Qu-C0 (API-77)"),
    ("iwlwifi-QuZ-a0-hr-b0-77.ucode", "Intel Wi-Fi 6 AX201 QuZ-A0 HR (API-77)"),
    ("iwlwifi-QuZ-a0-jf-b0-77.ucode", "Intel Wi-Fi 6 AX201 QuZ-A0 JF (API-77)"),
]

MTK_WIFI_FW = [
    ("WIFI_MT7922_patch_mcu_1_1_hdr.bin", "MediaTek MT7922 / AMD RZ616 ROM patch"),
    ("WIFI_RAM_CODE_MT7922_1.bin",        "MediaTek MT7922 / AMD RZ616 WM RAM firmware"),
]

FW_SETS = {
    "navi21":   ("RX 6900 XT (Sienna Cichlid / Navi 21)", SIENNA_CICHLID_FW, "amdgpu"),
    "phoenix":  ("Radeon 780M / 760M (Phoenix / Hawk Point GC 11.0.1)", PHOENIX_780M_FW, "amdgpu"),
    "phoenix2": ("Radeon 740M (Phoenix 2 / Hawk Point 2 GC 11.0.4)", PHOENIX2_740M_FW, "amdgpu"),
    "ga102":    ("RTX 3080 / 3080 Ti / 3090 (Ampere / GA102 GSP-RM 535.113.01)", GA102_RTX3080_FW, "nvidia"),
}


def normalize_drive(path):
    if len(path) == 2 and path[1] == ":":
        return path + os.sep
    return os.path.abspath(path)


def http_get_bytes(url, timeout=60):
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read()


def http_download_file(url, dst_path, label=None, timeout=120):
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        total = int(r.headers.get("Content-Length") or 0)
        got = 0
        last_pct = -1
        with open(dst_path, "wb") as f:
            while True:
                chunk = r.read(1 << 18)
                if not chunk:
                    break
                f.write(chunk)
                got += len(chunk)
                if label and total > 0:
                    pct = got * 100 // total
                    if pct != last_pct and (pct % 5 == 0 or pct == 100):
                        last_pct = pct
                        print(f"\r  get  {label} ... {got / (1 << 20):6.1f} / {total / (1 << 20):.1f} MB ({pct:3d}%)",
                              end="", flush=True)
    if label:
        if total > 0:
            print()
        else:
            print(f"  get  {label} ... {got:,} B")
    return got


def check_esp():
    print(f"Checking boot image directory: {ESP}")
    efi = os.path.join(ESP, "EFI", "BOOT", "BOOTX64.EFI")
    if not os.path.exists(efi):
        print(f"  FAIL: missing {efi} (run build.cmd first)")
        return False
    print(f"  ok  EFI\\BOOT\\BOOTX64.EFI ({os.path.getsize(efi):,} bytes)")

    root_files = [f for f in sorted(os.listdir(ESP))
                  if os.path.isfile(os.path.join(ESP, f)) and f != "NvVars"]
    ok = True
    if len(root_files) > MAX_BOOT_FILES:
        print(f"  FAIL: {len(root_files)} root files exceeds boot.c MAX_FILES={MAX_BOOT_FILES}")
        ok = False
    else:
        print(f"  ok  {len(root_files)}/{MAX_BOOT_FILES} root boot files")
    for req in ("ntdll.dll", "hello.exe", "files.exe", "edit.exe", "monitor.exe"):
        if req not in root_files:
            print(f"  FAIL: missing required boot file {req}")
            ok = False
    for f in root_files:
        sz = os.path.getsize(os.path.join(ESP, f))
        if sz > MAX_BOOT_FILE_SIZE:
            print(f"  FAIL: {f} ({sz:,} B) exceeds 64 MB boot ramdisk limit")
            ok = False
    return ok


def selected_fw_sets(gpu):
    if gpu == "all":
        return [FW_SETS["navi21"], FW_SETS["phoenix"], FW_SETS["phoenix2"], FW_SETS["ga102"]]
    return [FW_SETS[gpu]]


def check_nv_blob(name, data):
    if name.startswith("gsp-"):
        if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2:
            return False, "invalid ELF64"
        return True, f"ELF64 ({len(data):,} B)"
    if len(data) < 24:
        return False, f"too small ({len(data)} B)"
    magic, ver, sz, hoff, doff, dsz = struct.unpack_from("<IIIIII", data, 0)
    valid = (magic == 0x10DE and hoff >= 24 and doff >= hoff and doff + dsz <= len(data))
    return valid, f"nvfw v{ver} hdr=0x{hoff:x} data={dsz:,} B"


def check_iwl_blob(data):
    if len(data) < 88:
        return False, f"too small ({len(data)} B)"
    zero, magic = struct.unpack_from("<II", data, 0)
    if zero != 0 or magic != IWL_TLV_UCODE_MAGIC:
        return False, f"bad header (0x{zero:08x}, 0x{magic:08x})"
    human = data[8:72].split(b"\0", 1)[0].decode("ascii", errors="replace").strip()
    return True, f"TLV ({human or 'ok'})"


def check_mtk_blob(name, data):
    if "patch" in name:
        if len(data) < 96:
            return False, f"too small ({len(data)} B)"
        build = data[0:16].split(b"\0", 1)[0].decode("ascii", errors="replace").strip()
        n_region = struct.unpack_from(">I", data, 44)[0]
        if n_region == 0 or 96 + n_region * 64 > len(data):
            return False, f"bad patch header (regions={n_region})"
        for i in range(n_region):
            stype, offs, _, _, slen = struct.unpack_from(">IIIII", data, 96 + i * 64)
            if (stype & 0xFFFF) != 2 or offs + slen > len(data):
                return False, f"bad patch section {i} (type=0x{stype:x} offs=0x{offs:x} len={slen})"
        return True, f"patch ({build or 'ok'}, {n_region} region(s))"
    if len(data) < 36:
        return False, f"too small ({len(data)} B)"
    n_region = data[-34]
    if n_region == 0 or 36 + n_region * 40 > len(data):
        return False, f"bad RAM trailer (regions={n_region})"
    ver = data[-29:-19].split(b"\0", 1)[0].decode("ascii", errors="replace").strip()
    return True, f"WM RAM ({ver or 'ok'}, {n_region} region(s))"


def check_firmware_dir(fw_dir, gpu="navi21"):
    ok = True
    for label, fw_list, kind in selected_fw_sets(gpu):
        print(f"\nChecking {label} firmware in: {fw_dir}")
        for name, desc in fw_list:
            p = os.path.join(fw_dir, name)
            if not os.path.exists(p):
                tag = "MISS" if "required" in desc else "opt "
                print(f"  {tag} {name:<30} -- {desc}")
                if "required" in desc:
                    ok = False
                continue
            with open(p, "rb") as f:
                data = f.read()
            if kind == "nvidia":
                valid, info = check_nv_blob(name, data)
                status = "ok  " if valid else "BAD "
                if not valid:
                    ok = False
                print(f"  {status} {name:<30} {len(data):>10,} B  {info}")
                continue
            if len(data) < 32:
                print(f"  BAD  {name:<30} -- too small ({len(data)} B)")
                ok = False
                continue
            sz, hsz, hmaj, hmin, imaj, imin, uver, usz, uoff, crc = struct.unpack_from("<IIHHHHIIII", data, 0)
            valid = (sz == len(data) and hsz >= 32 and uoff >= hsz and uoff + usz <= sz)
            status = "ok  " if valid else "BAD "
            if not valid:
                ok = False
            print(f"  {status} {name:<30} {len(data):>10,} B  hdr v{hmaj}.{hmin}  ip v{imaj}.{imin}  ucode 0x{uver:x}")
    return ok


def _sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _atomic_write_bytes(dst, data):
    tmp = dst + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, dst)


def fetch_firmware_dir(fw_dir, gpu="navi21"):
    os.makedirs(fw_dir, exist_ok=True)
    seen = set()
    for label, fw_list, kind in selected_fw_sets(gpu):
        base_url = LINUX_NV_FW_BASE if kind == "nvidia" else LINUX_AMD_FW_BASE
        print(f"\nDownloading {label} firmware into: {fw_dir}")
        for name, _ in fw_list:
            if name in seen:
                continue
            seen.add(name)
            dst = os.path.join(fw_dir, name)
            expect_sha = BUNDLED_FW_SHA256.get(f"amdgpu/{name}") if kind != "nvidia" else None
            if os.path.exists(dst) and os.path.getsize(dst) >= 32:
                if not expect_sha or _sha256_file(dst) == expect_sha:
                    print(f"  skip {name:<30} (verified, {os.path.getsize(dst):,} B)")
                    continue
                print(f"  redo {name:<30} (cached SHA-256 mismatch, re-downloading)")
            url = base_url + name
            print(f"  get  {name:<30} ... ", end="", flush=True)
            data = http_get_bytes(url, timeout=60)
            if expect_sha and _sha256_bytes(data) != expect_sha:
                sys.exit(f"\nprep_baremetal: SHA-256 mismatch for {url}: got {_sha256_bytes(data)}, expected {expect_sha}")
            _atomic_write_bytes(dst, data)
            print(f"{len(data):,} B")
    return check_firmware_dir(fw_dir, gpu=gpu)


def check_wifi_dir(wifi_dir):
    print(f"\nChecking Intel Wi-Fi 6 (AX200/AX201) firmware in: {wifi_dir}")
    ok = True
    for name, desc in IWL_WIFI_FW:
        p = os.path.join(wifi_dir, name)
        if not os.path.exists(p):
            print(f"  MISS {name:<32} -- {desc}")
            ok = False
            continue
        with open(p, "rb") as f:
            data = f.read()
        valid, info = check_iwl_blob(data)
        status = "ok  " if valid else "BAD "
        if not valid:
            ok = False
        print(f"  {status} {name:<32} {len(data):>10,} B  {info}")
    return ok


def fetch_wifi_dir(wifi_dir):
    os.makedirs(wifi_dir, exist_ok=True)
    print(f"\nDownloading Intel Wi-Fi 6 (AX200/AX201) firmware into: {wifi_dir}")
    for name, _ in IWL_WIFI_FW:
        dst = os.path.join(wifi_dir, name)
        if os.path.exists(dst) and os.path.getsize(dst) >= 88:
            print(f"  skip {name:<32} (already exists, {os.path.getsize(dst):,} B)")
            continue
        url = LINUX_IWL_FW_BASE + name
        print(f"  get  {name:<32} ... ", end="", flush=True)
        data = http_get_bytes(url, timeout=60)
        with open(dst, "wb") as f:
            f.write(data)
        print(f"{len(data):,} B")
    return check_wifi_dir(wifi_dir)


def check_mtk_wifi_dir(mtk_dir):
    print(f"\nChecking MediaTek Wi-Fi 6E (MT7922 / RZ616) firmware in: {mtk_dir}")
    ok = True
    for name, desc in MTK_WIFI_FW:
        p = os.path.join(mtk_dir, name)
        if not os.path.exists(p):
            print(f"  MISS {name:<36} -- {desc}")
            ok = False
            continue
        with open(p, "rb") as f:
            data = f.read()
        valid, info = check_mtk_blob(name, data)
        status = "ok  " if valid else "BAD "
        if not valid:
            ok = False
        print(f"  {status} {name:<36} {len(data):>10,} B  {info}")
    return ok


def fetch_mtk_wifi_dir(mtk_dir):
    os.makedirs(mtk_dir, exist_ok=True)
    print(f"\nDownloading MediaTek Wi-Fi 6E (MT7922 / RZ616) firmware into: {mtk_dir}")
    for name, _ in MTK_WIFI_FW:
        dst = os.path.join(mtk_dir, name)
        expect_sha = BUNDLED_FW_SHA256.get(f"mediatek/{name}")
        if os.path.exists(dst):
            with open(dst, "rb") as f:
                raw = f.read()
            valid, _ = check_mtk_blob(name, raw)
            if valid and (not expect_sha or _sha256_bytes(raw) == expect_sha):
                print(f"  skip {name:<36} (verified, {len(raw):,} B)")
                continue
            print(f"  redo {name:<36} (cached file invalid/hash mismatch, re-downloading)")
        url = LINUX_MTK_FW_BASE + name
        print(f"  get  {name:<36} ... ", end="", flush=True)
        data = http_get_bytes(url, timeout=60)
        if expect_sha and _sha256_bytes(data) != expect_sha:
            sys.exit(f"\nprep_baremetal: SHA-256 mismatch for {url}: got {_sha256_bytes(data)}, expected {expect_sha}")
        _atomic_write_bytes(dst, data)
        print(f"{len(data):,} B")
    return check_mtk_wifi_dir(mtk_dir)


def fetch_bundled_firmware(dst_root=BUNDLED_FW_DIR):
    """Fetch and validate ONLY unmodified AMD (navi21/phoenix/phoenix2) and
    MediaTek (mt7922) firmware from linux-firmware for Live/Installer images.
    Never downloads or returns NVIDIA or Intel firmware."""
    amd_dir = os.path.join(dst_root, "amdgpu")
    mtk_dir = os.path.join(dst_root, "mediatek")
    for gpu_key in ("navi21", "phoenix", "phoenix2"):
        if not fetch_firmware_dir(amd_dir, gpu=gpu_key):
            sys.exit(f"prep_baremetal: failed to fetch/validate AMD {gpu_key} firmware")
    if not fetch_mtk_wifi_dir(mtk_dir):
        sys.exit("prep_baremetal: failed to fetch/validate MediaTek MT7922 firmware")
    return amd_dir, mtk_dir


def _safe_extract_zip(zf, dest_dir):
    dest_real = os.path.realpath(dest_dir)
    for info in zf.infolist():
        target = os.path.realpath(os.path.join(dest_real, info.filename))
        if target != dest_real and not target.startswith(dest_real + os.sep):
            raise RuntimeError(f"Refusing unsafe zip member path: {info.filename!r}")
    zf.extractall(dest_real)


def _write_brave_cmd(brave_dir):
    dst = os.path.join(brave_dir, "brave.cmd")
    if os.path.exists(BRAVE_CMD_ASSET):
        shutil.copy2(BRAVE_CMD_ASSET, dst)
    else:
        with open(dst, "wb") as f:
            f.write(BRAVE_CMD_DEFAULT.encode("utf-8"))


def install_brave(data_root, force=False):
    brave_dir = os.path.join(data_root, "Brave")
    brave_data = os.path.join(data_root, "BraveData")
    brave_exe = os.path.join(brave_dir, "brave.exe")
    os.makedirs(brave_data, exist_ok=True)

    if os.path.exists(brave_exe) and not force:
        os.makedirs(brave_dir, exist_ok=True)
        _write_brave_cmd(brave_dir)
        print(f"\nBrave already installed at {brave_exe} (use --force to reinstall).")
        print(f"  ok  wrote launcher {os.path.join(brave_dir, 'brave.cmd')}")
        return True

    print("\nFetching latest official Brave portable release info from GitHub...")
    rel = json.loads(http_get_bytes(BRAVE_RELEASES_API, timeout=30).decode("utf-8"))
    assets = {a["name"]: a["browser_download_url"] for a in rel.get("assets", [])}
    zip_name = next((n for n in sorted(assets) if re.fullmatch(r"brave-v[\d.]+-win32-x64\.zip", n)), None)
    if not zip_name:
        print("  FAIL: could not find brave-v*-win32-x64.zip in latest Brave GitHub release")
        return False
    sha_name = zip_name + ".sha256"
    if sha_name not in assets:
        print(f"  FAIL: missing checksum asset {sha_name} in Brave release")
        return False

    print(f"  release {rel.get('tag_name', '?')} -> {zip_name}")
    sha_text = http_get_bytes(assets[sha_name], timeout=30).decode("utf-8", errors="replace").strip()
    expected_sha = sha_text.split()[0].lower()
    if not re.fullmatch(r"[0-9a-f]{64}", expected_sha):
        print(f"  FAIL: unexpected SHA-256 format in {sha_name}: {sha_text!r}")
        return False

    with tempfile.TemporaryDirectory(prefix="petra-brave-") as tmp:
        zip_path = os.path.join(tmp, zip_name)
        http_download_file(assets[zip_name], zip_path, label=zip_name, timeout=300)

        h = hashlib.sha256()
        with open(zip_path, "rb") as f:
            while True:
                chunk = f.read(1 << 20)
                if not chunk:
                    break
                h.update(chunk)
        got_sha = h.hexdigest().lower()
        if got_sha != expected_sha:
            print(f"  FAIL: SHA-256 mismatch for {zip_name}\n    expected {expected_sha}\n    got      {got_sha}")
            return False
        print(f"  ok  SHA-256 verified ({got_sha[:16]}...)")

        if os.path.isdir(brave_dir):
            shutil.rmtree(brave_dir)
        os.makedirs(brave_dir, exist_ok=True)
        print(f"  extracting to {brave_dir} ...")
        with zipfile.ZipFile(zip_path, "r") as zf:
            _safe_extract_zip(zf, brave_dir)

    if not os.path.exists(brave_exe):
        print(f"  FAIL: extracted archive did not contain {brave_exe}")
        return False
    _write_brave_cmd(brave_dir)
    print(f"  ok  installed Brave to {brave_dir} (launch in PetraOS by typing 'brave')")
    return True


def _write_vscode_cmd(vscode_dir):
    dst = os.path.join(vscode_dir, "vscode.cmd")
    if os.path.exists(VSCODE_CMD_ASSET):
        shutil.copy2(VSCODE_CMD_ASSET, dst)
    else:
        with open(dst, "wb") as f:
            f.write(VSCODE_CMD_DEFAULT.encode("utf-8"))


def _seed_vscode_settings(vscode_data):
    user_dir = os.path.join(vscode_data, "User")
    os.makedirs(user_dir, exist_ok=True)
    settings_path = os.path.join(user_dir, "settings.json")
    if not os.path.exists(settings_path):
        with open(settings_path, "w", encoding="utf-8") as f:
            json.dump({"terminal.integrated.defaultProfile.windows": "Command Prompt"}, f, indent=4)
            f.write("\n")


def install_vscode(data_root, force=False):
    vscode_dir = os.path.join(data_root, "VSCode")
    vscode_data = os.path.join(data_root, "VSCodeData")
    vscode_exe = os.path.join(vscode_dir, "Code.exe")
    os.makedirs(os.path.join(vscode_data, "extensions"), exist_ok=True)
    _seed_vscode_settings(vscode_data)

    if os.path.exists(vscode_exe) and not force:
        os.makedirs(vscode_dir, exist_ok=True)
        _write_vscode_cmd(vscode_dir)
        print(f"\nVS Code already installed at {vscode_exe} (use --force to reinstall).")
        print(f"  ok  wrote launcher {os.path.join(vscode_dir, 'vscode.cmd')}")
        return True

    print("\nFetching latest official VS Code portable release info from Microsoft...")
    rel = json.loads(http_get_bytes(VSCODE_RELEASES_API, timeout=30).decode("utf-8"))
    url = rel.get("url")
    expected_sha = (rel.get("sha256hash") or "").strip().lower()
    ver = rel.get("productVersion") or rel.get("name") or "?"
    if not url or not re.fullmatch(r"[0-9a-f]{64}", expected_sha):
        print("  FAIL: unexpected response from VS Code release API")
        return False

    zip_name = os.path.basename(url.split("?", 1)[0]) or f"VSCode-win32-x64-{ver}.zip"
    print(f"  release {ver} -> {zip_name}")

    with tempfile.TemporaryDirectory(prefix="petra-vscode-") as tmp:
        zip_path = os.path.join(tmp, zip_name)
        http_download_file(url, zip_path, label=zip_name, timeout=300)

        h = hashlib.sha256()
        with open(zip_path, "rb") as f:
            while True:
                chunk = f.read(1 << 20)
                if not chunk:
                    break
                h.update(chunk)
        got_sha = h.hexdigest().lower()
        if got_sha != expected_sha:
            print(f"  FAIL: SHA-256 mismatch for {zip_name}\n    expected {expected_sha}\n    got      {got_sha}")
            return False
        print(f"  ok  SHA-256 verified ({got_sha[:16]}...)")

        if os.path.isdir(vscode_dir):
            shutil.rmtree(vscode_dir)
        os.makedirs(vscode_dir, exist_ok=True)
        print(f"  extracting to {vscode_dir} ...")
        with zipfile.ZipFile(zip_path, "r") as zf:
            _safe_extract_zip(zf, vscode_dir)

    if not os.path.exists(vscode_exe):
        print(f"  FAIL: extracted archive did not contain {vscode_exe}")
        return False
    _write_vscode_cmd(vscode_dir)
    print(f"  ok  installed VS Code to {vscode_dir} (launch in PetraOS by typing 'vscode')")
    return True


def setup_data_drive(data_drive, gpu=None, wifi=False, brave=False, vscode=False, force=False):
    root = normalize_drive(data_drive)
    if not os.path.isdir(root):
        sys.exit(f"Data drive does not exist or is not a directory: {root}")
    for rel in ("PetraOS\\firmware\\amdgpu", "PetraOS\\firmware\\nvidia\\ga102\\gsp",
                "PetraOS\\firmware\\iwlwifi", "PetraOS\\firmware\\mediatek", "Apps", "Home"):
        os.makedirs(os.path.join(root, rel), exist_ok=True)

    ok = True
    if gpu:
        if gpu == "all":
            amd_dir = os.path.join(root, "PetraOS", "firmware", "amdgpu")
            nv_dir = os.path.join(root, "PetraOS", "firmware", "nvidia", "ga102", "gsp")
            for g in ("navi21", "phoenix", "phoenix2"):
                ok = fetch_firmware_dir(amd_dir, gpu=g) and ok
            ok = fetch_firmware_dir(nv_dir, gpu="ga102") and ok
        elif gpu == "ga102":
            nv_dir = os.path.join(root, "PetraOS", "firmware", "nvidia", "ga102", "gsp")
            ok = fetch_firmware_dir(nv_dir, gpu="ga102") and ok
        else:
            amd_dir = os.path.join(root, "PetraOS", "firmware", "amdgpu")
            ok = fetch_firmware_dir(amd_dir, gpu=gpu) and ok
    if wifi:
        wifi_dir = os.path.join(root, "PetraOS", "firmware", "iwlwifi")
        ok = fetch_wifi_dir(wifi_dir) and ok
        mtk_dir = os.path.join(root, "PetraOS", "firmware", "mediatek")
        ok = fetch_mtk_wifi_dir(mtk_dir) and ok
    if brave:
        ok = install_brave(root, force=force) and ok
    if vscode:
        ok = install_vscode(root, force=force) and ok
    if not (gpu or wifi or brave or vscode):
        print(f"\nPrepared PetraOS directory layout on {root}.")
        print("  Pass --gpu <navi21|phoenix|phoenix2|ga102|all>, --wifi, --brave, and/or --vscode to populate it.")
    return ok


def copy_to_usb(dest, petra_dir=False, include_tests=False):
    dest = normalize_drive(dest)
    if not os.path.isdir(dest):
        sys.exit(f"Destination does not exist or is not a directory: {dest}")
    skip = set() if include_tests else targets.test_only_files()
    kernel_src = os.path.join(ESP, "EFI", "BOOT", "BOOTX64.EFI") if include_tests else RELEASE_KERNEL
    if not os.path.isfile(kernel_src):
        sys.exit(f"Missing kernel {kernel_src} (run build.cmd first)")
    efi_dst = os.path.join(dest, "EFI", "BOOT")
    os.makedirs(efi_dst, exist_ok=True)
    shutil.copy2(kernel_src, os.path.join(efi_dst, "BOOTX64.EFI"))
    files_dst = os.path.join(dest, "PETRAOS") if petra_dir else dest
    os.makedirs(files_dst, exist_ok=True)
    n = 1
    skipped = 0
    for f in sorted(os.listdir(ESP)):
        if f == "NvVars":
            continue
        src = os.path.join(ESP, f)
        if os.path.isfile(src):
            if f.lower() in skip:
                skipped += 1
                stale = os.path.join(files_dst, f)
                if os.path.isfile(stale):
                    os.remove(stale)
                continue
            shutil.copy2(src, os.path.join(files_dst, f))
            n += 1
        elif f.upper() != "EFI":
            dst = os.path.join(files_dst, f)
            if os.path.isdir(dst):
                shutil.rmtree(dst)
            shutil.copytree(src, dst)
            n += sum(len(files) for _, _, files in os.walk(dst))
    loc = f"{dest} (boot files in \\PETRAOS\\)" if petra_dir else dest
    tag = "dev/test build" if include_tests else f"release build, skipped {skipped} test-only files"
    print(f"\nCopied {n} files to {loc} ({tag}; ready for UEFI boot with Secure Boot & IOMMU disabled).")


def main():
    ap = argparse.ArgumentParser(
        description="Verify PetraOS boot image and install GPU/Wi-Fi firmware and portable Brave onto a USB drive."
    )
    ap.add_argument("--gpu", choices=("navi21", "phoenix", "phoenix2", "ga102", "all"), default=None,
                    help="GPU firmware set (navi21, phoenix, phoenix2, ga102, or all)")
    ap.add_argument("--wifi", action="store_true",
                    help="download & validate Intel AX200/AX201 and MediaTek MT7922 Wi-Fi firmware onto <data-drive>")
    ap.add_argument("--brave", action="store_true",
                    help="download, verify SHA-256, and extract official portable Brave into <data-drive>\\Brave\\")
    ap.add_argument("--vscode", action="store_true",
                    help="download, verify SHA-256, and extract official portable VS Code into <data-drive>\\VSCode\\")
    ap.add_argument("--force", action="store_true",
                    help="reinstall Brave/VS Code even if already present")
    ap.add_argument("--data-drive", metavar="DRIVE",
                    help="mounted PETRAOS exFAT data partition root (e.g. E:\\) for --gpu, --wifi, --brave, --vscode")
    ap.add_argument("--fw-dir", metavar="DIR", help="validate GPU firmware blobs in DIR")
    ap.add_argument("--fetch-fw", metavar="DIR", help="download & validate GPU firmware blobs into DIR")
    ap.add_argument("--copy-usb", metavar="DEST", help="copy release boot files to mounted FAT32 boot partition root")
    ap.add_argument("--include-tests", action="store_true",
                    help="with --copy-usb, include test-only programs and test kernel")
    ap.add_argument("--petra-dir", action="store_true", help="with --copy-usb, place boot files in \\PETRAOS\\ subfolder")
    args = ap.parse_args()

    if (args.wifi or args.brave or args.vscode) and not args.data_drive:
        ap.error("--wifi, --brave, and --vscode require --data-drive <DRIVE> (e.g. --data-drive E:\\)")

    need_esp = bool(args.copy_usb) or not (args.data_drive or args.fetch_fw or args.fw_dir)
    ok = check_esp() if need_esp else True

    if args.data_drive:
        ok = setup_data_drive(args.data_drive, gpu=args.gpu, wifi=args.wifi,
                              brave=args.brave, vscode=args.vscode, force=args.force) and ok

    fw_gpu = args.gpu or "navi21"
    if args.fetch_fw:
        ok = fetch_firmware_dir(args.fetch_fw, gpu=fw_gpu) and ok
    elif args.fw_dir:
        ok = check_firmware_dir(args.fw_dir, gpu=fw_gpu) and ok
    elif not args.data_drive:
        for label, fw_list, kind in selected_fw_sets(fw_gpu):
            dest_hint = "C:\\PetraOS\\firmware\\nvidia\\ga102\\gsp\\" if kind == "nvidia" else "C:\\PetraOS\\firmware\\amdgpu\\"
            print(f"\n{label} firmware checklist (place on {dest_hint}):")
            for name, desc in fw_list:
                print(f"  - {name:<30} {desc}")

    if args.copy_usb:
        if not ok:
            sys.exit("Refusing to copy because checks failed.")
        copy_to_usb(args.copy_usb, petra_dir=args.petra_dir, include_tests=args.include_tests)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
