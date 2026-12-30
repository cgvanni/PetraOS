#!/usr/bin/env python3
"""Headless end-to-end test: run static source checks (tools/check_rules.py) and
the RDNA 2 shader simulator, boot PetraOS in QEMU, drive the shell over the
serial port (a local TCP socket) and check what the Windows programs print;
then drive the desktop with real (emulated PS/2) key presses and mouse movement
through the QEMU monitor, checking what the GUI programs report and what the
window manager says about its windows.

The machine is 4 CPUs of QEMU's "max" model (AVX2), 1 GB of RAM, an NVMe disk
with a fresh 6 GB exFAT volume (a sparse file, build\\test-disk.img) holding a
4.5 GB file, and a synthetic 32 MB read-only NTFS image (build\\test-ntfs.img)
mounted as W: on a second NVMe controller (with --no-disk: on an AHCI SATA
disk); after the run the exFAT volume is checked with tools/exfat_check.py and
the NTFS image SHA-256 is verified untouched.

    python tests/suite/test.py            run all tests
    python tests/suite/test.py -v         also echo the whole serial transcript
    python tests/suite/test.py --only TEXT [TEXT ...]
                                    only the console checks whose command contains a TEXT,
                                    host checks ("check_rules", "shaders"), and the desktop
                                    checks of that name (see GUI_PARTS; "desktop" is all)
    python tests/suite/test.py --shots d  save PNG screenshots of the desktop into directory d
    python tests/suite/test.py --no-gui   console tests only
    python tests/suite/test.py --no-ntfs  skip the synthetic read-only NTFS (W:) disk
    python tests/suite/test.py --no-shaders  skip the rdna2_asm.py Wave32 simulator checks
    python tests/suite/test.py --smp 1 --cpu qemu64 --no-disk     the smallest machine
    python tests/suite/test.py --mem 6G --bigmem 4500             use memory above 4 GB
"""
import argparse, os, re, shutil, socket, struct, subprocess, sys, time, zlib

from nethost import NetHost, drive_serve
from common import INFO, NIC_MODELS, PROMPT, QEMU_DIR, ROOT
from ntfs_image import file_sha256, make_ntfs_image, ntfs_big_content, ntfs_big_raw
from pictures import image_files
from console_checks import base_tests, image_tests, machine_tests, net_tests, tcc_tests
from machine import Monitor, Serial
from desktop_checks import GUI_PARTS, Gui
from dev_checks import run_dev_checks, run_kexec_checks


def run_shader_checks():
    """Run tools/rdna2_asm.py Wave32 simulator (and --check if supported)."""
    rdna2 = os.path.join(ROOT, "tools", "rdna2_asm.py")
    passed = 0
    failures = []
    if not os.path.exists(rdna2):
        return passed, failures
    with open(rdna2, encoding="utf-8", errors="ignore") as f:
        src = f.read()

    sim = subprocess.run([sys.executable, rdna2], capture_output=True, text=True)
    ok = sim.returncode == 0 and "PASS" in sim.stdout
    print(f"{'ok  ' if ok else 'FAIL'} RDNA 2 Wave32 shader simulator (tools/rdna2_asm.py)")
    if ok:
        passed += 1
    else:
        failures.append("rdna2_asm")
        print("     | " + (sim.stdout + sim.stderr).strip().replace("\n", "\n     | "))

    if "--check" in src:
        chk = subprocess.run([sys.executable, rdna2, "--check"], capture_output=True, text=True)
        ok_chk = chk.returncode == 0
        print(f"{'ok  ' if ok_chk else 'FAIL'} RDNA 2 shader binary drift check (tools/rdna2_asm.py --check)")
        if ok_chk:
            passed += 1
        else:
            failures.append("rdna2_asm --check")
            print("     | " + (chk.stdout + chk.stderr).strip().replace("\n", "\n     | "))
    return passed, failures


def run_rule_checks():
    """Run tools/check_rules.py self-tests and repository checks."""
    checker = os.path.join(ROOT, "tools", "check_rules.py")
    passed = 0
    failures = []
    if not os.path.exists(checker):
        print("FAIL source rule checker missing (tools/check_rules.py)")
        return 0, ["tools/check_rules.py missing"]
    for label, flag in (("source rule checker self-test (tools/check_rules.py --self-test)", ["--self-test"]),
                        ("source rule checks (tools/check_rules.py)", [])):
        res = subprocess.run([sys.executable, checker] + flag, capture_output=True, text=True)
        ok = res.returncode == 0
        print(f"{'ok  ' if ok else 'FAIL'} {label}")
        if ok:
            passed += 1
        else:
            failures.append(label)
            print("     | " + (res.stdout + res.stderr).strip().replace("\n", "\n     | "))
    return passed, failures


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--shots", metavar="DIR", help="save PNG screenshots of the desktop into DIR")
    ap.add_argument("--no-gui", action="store_true", help="skip the desktop tests")
    ap.add_argument("--only", nargs="+", metavar="TEXT", help="only the console checks whose command contains TEXT and "
                    "the desktop checks " + ", ".join(GUI_PARTS) + " or desktop (all of them). A check that "
                    "uses a file made by an earlier check needs that check too")
    ap.add_argument("--boot-timeout", type=float, default=90)
    ap.add_argument("--mem", default="1G", help="guest RAM (QEMU -m), default 1G")
    ap.add_argument("--smp", type=int, default=4, help="number of guest CPUs, default 4")
    ap.add_argument("--cpu", default="max", help="QEMU CPU model, default max (has AVX2); qemu64 has no AVX")
    ap.add_argument("--disk", metavar="IMG", help="use this raw disk image as the NVMe drive instead of a fresh one "
                                                  "(the disk tests need \\big.bin and \\bin from tools/mkdisk.py)")
    ap.add_argument("--no-disk", action="store_true", help="no exFAT NVMe drive, no exFAT tests (W: is then on SATA)")
    ap.add_argument("--no-ntfs", action="store_true", help="skip the synthetic read-only NTFS (W:) disk")
    ap.add_argument("--no-shaders", action="store_true", help="skip tools/rdna2_asm.py simulator checks")
    ap.add_argument("--usb", action="store_true", help="attach qemu-xhci + usb-kbd + usb-mouse and verify USB HID")
    ap.add_argument("--usb-disk", action="store_true", help="drive C: is a USB stick (usb-storage on qemu-xhci), not NVMe")
    ap.add_argument("--nic", default="e1000e", choices=sorted(NIC_MODELS),
                    help="emulated network card on QEMU's user-mode network, default e1000e")
    ap.add_argument("--no-net", action="store_true", help="no network card: only the loopback socket test runs")
    ap.add_argument("--bigmem", type=int, default=0, metavar="MB",
                    help="size of the bigmem test, default a quarter of --mem; above 4096 it checks memory above 4 GB")
    args = ap.parse_args()
    only = [t.lower() for t in args.only or []]
    gui_parts = [p for p in GUI_PARTS if p in only]
    if only:
        args.no_shaders = args.no_shaders or not any(t in "shaders rdna2_asm" for t in only)
        args.no_gui = args.no_gui or not (gui_parts or "desktop" in only)
    run_rules = (not only) or any(t in ("rules", "check_rules") for t in only)
    if not args.bigmem:
        m = re.fullmatch(r"(\d+)([MG]?)", args.mem.upper())
        args.bigmem = max(16, int(m.group(1)) * (1024 if m.group(2) == "G" else 1) // 4) if m else 64

    qemu = os.path.join(QEMU_DIR, "qemu-system-x86_64.exe")
    code = os.path.join(QEMU_DIR, "share", "edk2-x86_64-code.fd")
    vars_src = os.path.join(QEMU_DIR, "share", "edk2-i386-vars.fd")
    esp = os.path.join(ROOT, "build", "esp")
    if not os.path.exists(os.path.join(esp, "tcc", "libtcc.dll")):
        print("note: TinyCC is not on the boot volume (petra setup, then build.cmd): "
              "the checks of X: folders and of compiling C do not run")
    for p in (qemu, code, os.path.join(esp, "EFI", "BOOT", "BOOTX64.EFI")):
        if not os.path.exists(p):
            sys.exit(f"missing: {p}")

    passed = 0
    failures = []
    skipped = 0

    if run_rules:
        rp, rf = run_rule_checks()
        passed += rp
        failures += rf

    if not args.no_shaders:
        sp, sf = run_shader_checks()
        passed += sp
        failures += sf

    # Network: start NetHost before building the test disk so its ephemeral CA cert
    # (host.ca_pem_path) can be placed on C:\test-ca.pem for verified TLS checks.
    host = None
    dev_fwd_port = None
    net_args = ["-net", "none"]
    if not args.no_net:
        probe = socket.socket()
        probe.bind(("127.0.0.1", 0))
        fwd_port = probe.getsockname()[1]
        probe.close()
        probe2 = socket.socket()
        probe2.bind(("127.0.0.1", 0))
        dev_fwd_port = probe2.getsockname()[1]
        probe2.close()
        host = NetHost(dns_records={n: "10.0.2.2" for n in ("petra-test.example", "petra-tls.example",
                                                            "cname.example", "wrongid.example", "trunc.example")},
                       dns_modes={"petra-test.example": "plain", "petra-tls.example": "plain",
                                  "cname.example": "cname", "wrongid.example": "wrongid",
                                  "trunc.example": "truncated"}).start()
        net_args += ["-netdev", f"user,id=n0,hostfwd=tcp:127.0.0.1:{fwd_port}-:5555,hostfwd=udp:127.0.0.1:{fwd_port}-:5555,hostfwd=tcp:127.0.0.1:{dev_fwd_port}-:7777",
                     "-device", f"{args.nic},netdev=n0"]

    vars_fd = os.path.join(ROOT, "build", "vars-test.fd")
    shutil.copyfile(vars_src, vars_fd)    # fresh variable store every run
    disk = None if args.no_disk else args.disk and os.path.abspath(args.disk)
    if not args.no_disk and not disk:
        disk = os.path.join(ROOT, "build", "test-disk.img")
        if os.path.exists(disk):
            os.remove(disk)
        img_dir, img_args = os.path.join(ROOT, "build", "testimg"), []    # the pictures of image_files() -> C:\\img
        os.makedirs(img_dir, exist_ok=True)
        for name, (data, _) in image_files().items():
            with open(os.path.join(img_dir, name), "wb") as f:
                f.write(data)
            img_args += ["--add", os.path.join(img_dir, name) + "=\\img\\" + name]
        ca_disk_args = ["--add", host.ca_pem_path + "=\\test-ca.pem"] if (host and host.ca_pem_path) else []
        made = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "mkdisk.py"), disk, "--size", "6G",
                               "--add", os.path.join(ROOT, "assets", "boot", "readme.txt"), "--mkdir", "\\bin",
                               "--big", "\\big.bin=4500M",
                               "--add", os.path.join(ROOT, "tests", "programs", "tcctest.c") + "=\\tcctest.c",
                               "--mkdir", "\\cwdtest", "--add", os.path.join(esp, "dir.exe") + "=\\cwdtest\\dir.exe",
                               "--add", os.path.join(ROOT, "assets", "boot", "readme.txt") + "=\\cwdtest\\zz-cwd-marker.txt",
                               "--mkdir", "\\img"] + img_args + ca_disk_args, capture_output=True, text=True)
        if made.returncode:
            if host:
                host.stop()
            sys.exit("mkdisk.py failed:\n" + made.stdout + made.stderr)

    ntfs_img = None
    ntfs_sha_before = None
    ntfs_big = None
    if not args.no_ntfs:
        ntfs_img = os.path.join(ROOT, "build", "test-ntfs.img")
        big_raw = ntfs_big_raw()
        ntfs_big = ntfs_big_content(big_raw)
        ntfs_sha_before = make_ntfs_image(ntfs_img, big_raw)

    srv = socket.socket()
    srv.bind(("127.0.0.1", 0))
    srv.listen(1)
    port = srv.getsockname()[1]
    mon = socket.socket()
    mon.bind(("127.0.0.1", 0))
    mon.listen(1)
    mport = mon.getsockname()[1]

    cmd = [qemu, "-machine", "q35", "-m", args.mem, "-smp", str(args.smp)] + net_args + ["-display", "none", "-rtc", "base=localtime",
           "-audiodev", "none,id=snd0", "-device", "intel-hda", "-device", "hda-duplex,audiodev=snd0",
           "-drive", f"if=pflash,format=raw,readonly=on,file={code}",
           "-drive", f"if=pflash,format=raw,file={vars_fd}",
           "-drive", f"format=raw,file=fat:rw:{esp}",
           "-serial", f"tcp:127.0.0.1:{port}",
           "-monitor", f"tcp:127.0.0.1:{mport}"]
    if args.cpu:
        cmd += ["-cpu", args.cpu]
    if disk:
        cmd += ["-drive", f"file={disk},format=raw,if=none,id=nvm"]
        cmd += ["-device", "qemu-xhci,id=xhci0", "-device", "usb-storage,bus=xhci0.0,drive=nvm"] if args.usb_disk else \
               ["-device", "nvme,drive=nvm,serial=petra1"]
    if ntfs_img:
        cmd += ["-drive", f"file={ntfs_img},format=raw,if=none,id=ntfsd"]
        cmd += ["-device", "nvme,drive=ntfsd,serial=petra2"] if disk else ["-device", "ide-hd,drive=ntfsd,bus=ide.1"]
    if args.usb:
        cmd += ["-device", "qemu-xhci", "-device", "usb-kbd", "-device", "usb-mouse"]
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL)
    serial_ok = True
    try:
        srv.settimeout(30)
        conn, _ = srv.accept()
        mon.settimeout(30)
        mconn, _ = mon.accept()
        ser = Serial(conn, args.verbose)

        if ser.read_until(PROMPT, args.boot_timeout) is None:
            print("\nFAIL: no shell prompt after boot. Serial output so far:\n" + ser.buf)
            return 1
        print("boot: ok")

        def run(command, steps=(), timeout=30):
            ser.send(command.encode() + b"\r")
            out = ""
            for wait, data in steps:
                part = ser.read_until(wait, timeout)
                if part is None:
                    stale = ser.buf
                    ser.buf = ""
                    return out + stale, False
                out += part
                time.sleep(0.2)
                ser.send(data)
            rest = ser.read_until(PROMPT, timeout)
            if rest is None:
                stale = ser.buf
                ser.buf = ""
                return out + stale, False
            return out + rest, True

        def resync():
            """Attempt to recover the shell prompt after a timed-out command."""
            ser.drain(0.25)
            ser.send(b"\x03")
            if ser.read_until(PROMPT, 5) is not None:
                ser.drain(0.15)
                return True
            ser.send(b"\r")
            if ser.read_until(PROMPT, 3) is not None:
                ser.drain(0.15)
                return True
            ser.buf = ""
            return False

        if disk:
            _, x_ok = run("X:")                     # the shell starts on C: when there is a volume
            if not x_ok:
                print("FAIL X:  <- timed out switching to X:")
                failures.append("X:")
                serial_ok = resync()

        tests = [t + (30,) for t in base_tests(esp)] + \
                [(c, [], w, f, to) for c, w, f, to in machine_tests(args, disk, esp, has_ntfs=bool(ntfs_img), ntfs_big=ntfs_big)] + \
                [(c, [], w, f, to) for c, w, f, to in net_tests(args, host, disk)] + \
                [(c, [], w, f, to) for c, w, f, to in tcc_tests(esp, disk)] + \
                [(c, [], w, f, to) for c, w, f, to in image_tests(disk)]

        if only:
            tests = [t for t in tests if any(o in t[0].lower() for o in only)]
            run_dev = bool(host and dev_fwd_port and any(o in "dev" or o in "kexec" for o in only))
            if not tests and args.no_gui and args.no_shaders and not run_dev and not run_rules:
                print("FAIL --only: no check matches " + ", ".join(args.only))
                failures.append("--only")

        mem_before = ""
        if serial_ok:
            mem_before, mem_init_ok = run("mem")
            if not mem_init_ok:
                print("FAIL mem (initial)  <- timed out (no prompt)")
                failures.append("mem (initial)")
                serial_ok = False

        if not serial_ok:
            skipped += len(tests) + 1
        else:
            for idx, (command, steps, want, forbid, timeout) in enumerate(tests):
                out, finished = run(command, steps, timeout)
                problems = []
                if not finished:
                    problems.append("timed out (no prompt)")
                problems += [f"missing {w!r}" for w in want if w not in out]
                problems += [f"unexpected {f!r}" for f in forbid if f in out]
                label = command.replace("\x1b", "^[")
                print(f"{'ok  ' if not problems else 'FAIL'} {label}" +
                      ("" if not problems else "  <- " + "; ".join(problems)))
                if problems:
                    failures.append(command)
                    print("     | " + out.strip().replace("\n", "\n     | "))
                else:
                    passed += 1
                    if timeout > 30 or command in ("cpus", "disk"):
                        for line in out.splitlines()[1:]:
                            if INFO.search(line) or (command in ("cpus", "disk") and line.strip() and not PROMPT.search(line)):
                                print("     " + line.strip())
                def check_stub_log(check_name, must_once, must_zero, wrap_check=False):
                    nonlocal passed
                    probs = []
                    # Run "stubs" before "dmesg" so any accidental write-back into dmesg
                    # would duplicate lines and fail the dmesg count == 1 assertion.
                    for cmd_name in ("stubs", "dmesg"):
                        dout, dok = run(cmd_name, [], 30)
                        if not dok:
                            probs.append(f"{cmd_name} timed out")
                            continue
                        dlines = [ln.strip() for ln in dout.splitlines()]
                        for line in must_once:
                            cnt = dlines.count(line)
                            if cnt != 1:
                                probs.append(f"{cmd_name}: expected 1x {line!r}, got {cnt}")
                        for line in must_zero:
                            cnt = dlines.count(line)
                            if cnt != 0:
                                probs.append(f"{cmd_name}: unexpected {line!r} ({cnt}x)")
                    if wrap_check and not probs:
                        _, fok = run("compattest --fill-dmesg", [], 30)
                        if not fok:
                            probs.append("compattest --fill-dmesg timed out")
                        else:
                            dout, dok = run("dmesg", [], 30)
                            sout, sok = run("stubs", [], 30)
                            if not dok or not sok:
                                probs.append("post-wrap dmesg/stubs timed out")
                            else:
                                dlines = [ln.strip() for ln in dout.splitlines()]
                                slines = [ln.strip() for ln in sout.splitlines()]
                                if dlines.count(must_once[0]) != 0:
                                    probs.append(f"dmesg did not wrap ({must_once[0]!r} still present)")
                                for line in must_once:
                                    cnt = slines.count(line)
                                    if cnt != 1:
                                        probs.append(f"post-wrap stubs: expected 1x {line!r}, got {cnt}")
                    print(f"{'ok  ' if not probs else 'FAIL'} {check_name}" +
                          ("" if not probs else "  <- " + "; ".join(probs)))
                    if probs:
                        failures.append(check_name)
                    else:
                        passed += 1

                if finished and command == "compattest":
                    check_stub_log(
                        "stub-log",
                        (
                            "stub: compattest.exe: advapi32.dll!RevertToSelf",
                            "stub: compattest.exe: kernel32.dll!CreateJobObjectW",
                        ),
                        (
                            "stub: compattest.exe: advapi32.dll!InitializeSecurityDescriptor",
                            "stub: compattest.exe: advapi32.dll!RegCloseKey",
                            "stub: compattest.exe: kernel32.dll!IsDebuggerPresent",
                            "stub: compattest.exe: kernel32.dll!AreFileApisANSI",
                        ),
                        wrap_check=True,
                    )
                if finished and command == "wow64test":
                    check_stub_log(
                        "wow64-stub-log",
                        (
                            "stub: wow64test.exe: kernel32.dll!Beep",
                            "stub: wow64test.exe: kernel32.dll!GetConsoleWindow",
                            "stub: wow64test.exe: kernel32.dll!SetFileApisToOEM",
                        ),
                        (
                            "stub: wow64test.exe: kernel32.dll!SetConsoleCtrlHandler",
                            "stub: wow64test.exe: kernel32.dll!AreFileApisANSI",
                            "stub: wow64test.exe: kernel32.dll!IsDebuggerPresent",
                        ),
                    )
                if not finished:
                    # Drain/resync serial cleanly; if shell is wedged, abort remaining serial checks
                    # and count them as skipped (never passed!).
                    if not resync():
                        serial_ok = False
                        skipped += (len(tests) - idx - 1) + 1   # remaining console tests + mem check
                        print(f"FAIL serial-abort  <- prompt lost after {command!r}; skipping {skipped} remaining check(s)")
                        failures.append("serial-abort")
                        break

        if serial_ok and host and (not only or any(o in "nettest serve" for o in only)):
            # "nettest serve": the guest listens, the host connects through the forwarded port.
            ser.send(b"nettest serve 5555 3 -timeout 150\r")
            listening = ser.read_until("nettest: info listening", 60)
            drove, why = drive_serve("127.0.0.1", fwd_port, 3, size=262144, timeout=170) if listening is not None \
                else (False, "the guest did not print 'nettest: info listening'")
            rest = ser.read_until(PROMPT, 200)
            out = (listening or "") + (rest if rest is not None else ser.buf)
            serve_ok = drove and rest is not None and "nettest: PASS" in out and "FAIL" not in out
            print(f"{'ok  ' if serve_ok else 'FAIL'} nettest serve 5555 3 (driven from the host through hostfwd)" +
                  ("" if serve_ok else f"  <- host side: {why}"))
            if serve_ok:
                passed += 1
            else:
                failures.append("nettest serve")
                print("     | " + out.strip().replace("\n", "\n     | "))
                if rest is None and not resync():
                    serial_ok = False
                    skipped += 1
            host_ok = not host.errors
            print(f"{'ok  ' if host_ok else 'FAIL'} the host-side test servers saw no protocol error")
            if host_ok:
                passed += 1
            else:
                failures.append("nethost errors")
                print("     | " + "\n     | ".join(str(e) for e in host.errors[:20]))
            nx_cnt = sum(1 for nm, _, _ in host.dns_log if nm == "nosuch.example")
            nx_ok = nx_cnt == 1
            print(f"{'ok  ' if nx_ok else 'FAIL'} DNS negative cache (nosuch.example queried once)" +
                  ("" if nx_ok else f"  <- queried {nx_cnt} times"))
            if nx_ok:
                passed += 1
            else:
                failures.append("DNS negative cache")

        if serial_ok and host and dev_fwd_port and (not only or any(o in "dev" for o in only)):
            dp, df = run_dev_checks(run, dev_fwd_port, has_disk=bool(disk))
            passed += dp
            failures += df

        if serial_ok:
            shot_file = None
            if not args.no_gui:
                if args.shots:
                    os.makedirs(args.shots, exist_ok=True)
                gui = Gui(ser, Monitor(mconn), run, resync, args.shots and os.path.abspath(args.shots),
                          has_disk=bool(disk), host=host)
                gp, gf = gui.part(gui_parts) if only and "desktop" not in only else gui.all()
                shot_file = gui.shot_file
                passed += gp
                failures += gf
                if gui.serial_dead:
                    serial_ok = False
                    skipped += 1                                # mem check skipped
                elif args.usb:
                    usb_out, usb_fin = run("usb")
                    km = re.search(r"keyboard .*?, (\d+) packets", usb_out)
                    mm = re.search(r"mouse .*?, (\d+) packets", usb_out)
                    usb_ok = usb_fin and bool(km and int(km.group(1)) > 0 and mm and int(mm.group(1)) > 0)
                    print(f"{'ok  ' if usb_ok else 'FAIL'} usb: xHCI HID keyboard & mouse delivered events")
                    if usb_ok:
                        passed += 1
                    else:
                        failures.append("usb")
                        print("     | " + usb_out.strip().replace("\n", "\n     | "))

            if serial_ok:
                mem_after, mem_fin = run("mem")
                same = mem_fin and (
                    PROMPT.split(mem_before)[0].strip().splitlines()[-1:] ==
                    PROMPT.split(mem_after)[0].strip().splitlines()[-1:]
                )
                print(f"{'ok  ' if same else 'FAIL'} no memory leaked across all runs")
                if same:
                    passed += 1
                else:
                    failures.append("mem")
                    print("     | before: " + mem_before.strip() + "\n     | after:  " + mem_after.strip())

            # kexec hot-reload runs after the mem leak check (reboots kernel in RAM).
            if serial_ok and host and dev_fwd_port and disk and (not only or any(o in "kexec" or o in "dev" for o in only)):
                kp, kf = run_kexec_checks(run, dev_fwd_port, esp, ser=ser)
                passed += kp
                failures += kf
    finally:
        proc.kill()
        proc.wait()
        if host:
            host.stop()

    if ntfs_img:
        ntfs_sha_after = file_sha256(ntfs_img)
        ntfs_ok = (ntfs_sha_after == ntfs_sha_before)
        print(f"{'ok  ' if ntfs_ok else 'FAIL'} read-only NTFS image untouched bit-for-bit (SHA-256)")
        if ntfs_ok:
            passed += 1
        else:
            failures.append("ntfs_sha256")
            print(f"     | before: {ntfs_sha_before}\n     | after:  {ntfs_sha_after}")

    if disk and not failures:
        chk = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "exfat_check.py"), disk],
                             capture_output=True, text=True)
        ok = chk.returncode == 0
        print(f"{'ok  ' if ok else 'FAIL'} the volume is consistent after the run (tools/exfat_check.py)")
        if ok:
            passed += 1
        else:
            failures.append("exfat_check")
            print("     | " + (chk.stdout + chk.stderr).strip().replace("\n", "\n     | "))
        if ok and shot_file:
            tmp_png = os.path.join(ROOT, "build", "test-shot.png")
            ex = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "exfat_check.py"), disk,
                                 "--extract", "\\screenshots\\" + shot_file, tmp_png], capture_output=True, text=True)
            png_ok, png_msg = False, (ex.stdout + ex.stderr).strip()
            if ex.returncode == 0 and os.path.exists(tmp_png):
                try:
                    with open(tmp_png, "rb") as pf:
                        pd = pf.read()
                    assert pd[:8] == b"\x89PNG\r\n\x1a\n"
                    pos, idat, pw, ph = 8, bytearray(), 0, 0
                    while True:
                        ln = struct.unpack_from(">I", pd, pos)[0]
                        tag = pd[pos + 4:pos + 8]
                        body = pd[pos + 8:pos + 8 + ln]
                        crc = struct.unpack_from(">I", pd, pos + 8 + ln)[0]
                        assert (zlib.crc32(tag + body) & 0xFFFFFFFF) == crc
                        if tag == b"IHDR":
                            pw, ph = struct.unpack_from(">II", body, 0)
                        elif tag == b"IDAT":
                            idat += body
                        elif tag == b"IEND":
                            break
                        pos += 12 + ln
                    raw = zlib.decompress(bytes(idat))
                    assert pw > 0 and ph > 0 and len(raw) == ph * (1 + pw * 3)
                    png_ok = True
                    png_msg = f"{pw}x{ph}, {len(pd)} bytes"
                except Exception as exc:
                    png_msg = str(exc)
                os.remove(tmp_png)
            print(f"{'ok  ' if png_ok else 'FAIL'} screenshot: extracted PNG decodes cleanly ({png_msg})")
            if png_ok:
                passed += 1
            else:
                failures.append("screenshot_png")

    skip_msg = f", {skipped} skipped" if skipped else ""
    print(f"\n{passed} passed, {len(failures)} failed{skip_msg}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
