"""End-to-end QEMU checks for Dev Mode (kernel/core/dev.c + tools/dev_client.py)."""
import os
import re
import socket
import struct
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))

from dev_client import (
    DevClient,
    DevError,
    KEY_ACTION_DOWN,
    KEY_ACTION_TAP,
    KEY_ACTION_UP,
    OP_ABORT,
    OP_ERR,
    OP_EXEC,
    OP_EXEC_DONE,
    OP_OUTPUT,
    wait_reconnect,
)

VK_MENU = 0x12
VK_F = 0x46
VK_F10 = 0x79
MENU_REPEAT_SETTLE_SECONDS = 0.2
MENU_REPEAT_TIMEOUT_SECONDS = 10.0


def _wait_menu_repeat_window(client, expect_present):
    deadline = time.monotonic() + MENU_REPEAT_TIMEOUT_SECONDS

    while time.monotonic() < deadline:
        windows = client.wm()["windows"]
        found = any(window_info["title"] == "MenuRepeatTest" and
                    (not expect_present or window_info.get("focus"))
                    for window_info in windows)

        if found == expect_present:
            return True

        time.sleep(MENU_REPEAT_SETTLE_SECONDS)

    return False


def _read_menu_repeat_report(client):
    report_bytes = b""
    deadline = time.monotonic() + MENU_REPEAT_TIMEOUT_SECONDS

    while time.monotonic() < deadline:
        _, report_bytes = client.exec_cmd("cat C:\\menu_repeat.txt",
                                          timeout=MENU_REPEAT_TIMEOUT_SECONDS)

        if b"menu-repeat:" in report_bytes:
            return report_bytes

        time.sleep(MENU_REPEAT_SETTLE_SECONDS)

    return report_bytes


def _send_key_and_settle(client, vk, character, action):
    client.send_key(vk, character, action, 0)
    time.sleep(MENU_REPEAT_SETTLE_SECONDS)


def _send_combo_and_settle(client, combo):
    client.key_combo(combo)
    time.sleep(MENU_REPEAT_SETTLE_SECONDS)


def _check_menu_key_repeat(client, run, check):
    client.exec_cmd("del C:\\menu_repeat.txt", timeout=MENU_REPEAT_TIMEOUT_SECONDS)
    run("compattest --menu-repeat C:\\menu_repeat.txt &")

    if not _wait_menu_repeat_window(client, True):
        check("dev INPUT menu repeat: held F10 and Alt repeats handled cleanly",
              False, "MenuRepeatTest window did not appear")
        return

    # 1. Open File with Alt+F, close with held F10 + repeat F10 down + F10 up.
    _send_combo_and_settle(client, "alt+f")
    _send_key_and_settle(client, VK_F10, 0, KEY_ACTION_DOWN)
    _send_key_and_settle(client, VK_F10, 0, KEY_ACTION_DOWN)
    _send_key_and_settle(client, VK_F10, 0, KEY_ACTION_UP)

    # 2. Open File with Alt+F, close with held Alt + repeat Alt down + Alt up.
    _send_combo_and_settle(client, "alt+f")
    _send_key_and_settle(client, VK_MENU, 0, KEY_ACTION_DOWN)
    _send_key_and_settle(client, VK_MENU, 0, KEY_ACTION_DOWN)
    _send_key_and_settle(client, VK_MENU, 0, KEY_ACTION_UP)

    # 3. Repeated Alt inside an open drop-down must not close it.
    _send_key_and_settle(client, VK_MENU, 0, KEY_ACTION_DOWN)
    _send_key_and_settle(client, VK_F, ord("f"), KEY_ACTION_TAP)
    _send_key_and_settle(client, VK_MENU, 0, KEY_ACTION_DOWN)
    _send_key_and_settle(client, VK_MENU, 0, KEY_ACTION_UP)
    _send_combo_and_settle(client, "down")
    _send_combo_and_settle(client, "enter")

    # 4. Repeated Alt while bar-only mode (depth == 0 on '&Action') is active must not close it.
    _send_key_and_settle(client, VK_MENU, 0, KEY_ACTION_DOWN)
    _send_key_and_settle(client, VK_F, ord("f"), KEY_ACTION_TAP)
    _send_combo_and_settle(client, "right")
    _send_key_and_settle(client, VK_MENU, 0, KEY_ACTION_DOWN)
    _send_key_and_settle(client, VK_MENU, 0, KEY_ACTION_UP)
    _send_combo_and_settle(client, "left")
    _send_combo_and_settle(client, "down")
    _send_combo_and_settle(client, "enter")

    client.key_combo("alt+f4")
    _wait_menu_repeat_window(client, False)
    repeat_output = _read_menu_repeat_report(client)
    client.exec_cmd("del C:\\menu_repeat.txt", timeout=MENU_REPEAT_TIMEOUT_SECONDS)
    check("dev INPUT menu repeat: held F10 and Alt repeats handled cleanly",
          b"menu-repeat: PASS" in repeat_output,
          repeat_output.decode("utf-8", "replace").strip())


def _port_closed(port, timeout=2.0):
    """Return True if connecting to 127.0.0.1:port fails or does not yield a PDEV challenge."""
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    except OSError:
        return True
    try:
        s.settimeout(timeout)
        data = s.recv(16)
        return len(data) == 0 or data[:4] != b"PDEV"
    except OSError:
        return True
    finally:
        s.close()


def run_dev_checks(run, dev_port, has_disk=True):
    """Run Dev Mode checks over QEMU hostfwd. Returns (passed, failures)."""
    passed = 0
    failures = []

    def check(name, ok, detail=""):
        nonlocal passed
        print(f"{'ok  ' if ok else 'FAIL'} {name}" + ("" if ok or not detail else f"  <- {detail}"))
        if ok:
            passed += 1
        else:
            failures.append(name)

    # 1. Off by default
    st_out, st_fin = run("dev status")
    off_ok = st_fin and "Off" in st_out and _port_closed(dev_port)
    check("dev mode off by default (status Off, port closed)", off_ok, st_out.strip())
    if not off_ok:
        return passed, failures

    # 2. Start Dev Mode and parse ephemeral session token
    on_out, on_fin = run("dev on")
    m = re.search(r"token:\s*([0-9A-Fa-f-]+)", on_out)
    token = m.group(1) if m else ""
    check("dev on starts listener and prints session token", on_fin and bool(token), on_out.strip())
    if not token:
        run("dev off")
        return passed, failures

    try:
        # 3. Wrong key must be rejected
        bad_rejected = False
        bad_why = ""
        try:
            with DevClient("127.0.0.1", dev_port, key="WRONG-KEY-0000", timeout=10.0):
                bad_why = "wrong key was accepted"
        except DevError as e:
            bad_rejected = True
            bad_why = str(e)
        except OSError as e:
            bad_why = f"socket error: {e}"
        check("dev rejects bad HMAC key", bad_rejected, bad_why)

        # 4. Authenticated session: PING, EXEC, safety policy, PUT/GET, WM, INPUT, SCREEN
        with DevClient("127.0.0.1", dev_port, key=token, timeout=30.0) as cli:
            # PING
            info = cli.ping()
            ping_ok = (info.get("port") == "7777" and info.get("allow_hw") == "0" and
                       "version" in info and "screen" in info)
            check("dev PING returns status fields", ping_ok, str(info))

            # EXEC builtin & program
            code_v, out_v = cli.exec_cmd("ver", timeout=30.0)
            check("dev EXEC builtin (ver)", code_v == 0 and b"PetraOS" in out_v,
                  f"code={code_v} out={out_v!r}")

            code_h, out_h = cli.exec_cmd("hello", timeout=30.0)
            check("dev EXEC program (hello.exe)", code_h == 0 and b"Hello" in out_h,
                  f"code={code_h} out={out_h!r}")

            # Safety policy: hardware-modifying & dev commands blocked without --allow-hw
            blocked_ok = True
            blocked_why = ""
            for forbidden in ("reboot", "shutdown", "gpu boost", "dev off", "gpu freq 2400", "gpu guard 80",
                              "GPU  Boost fclk", "reload", "gpu pspboot", "gpu fwfree", "nvgpu init"):
                try:
                    cli.exec_cmd(forbidden, timeout=10.0)
                    blocked_ok = False
                    blocked_why = f"{forbidden!r} was not rejected"
                    break
                except DevError:
                    pass
            check("dev EXEC blocks reboot/shutdown/dev/reload and every gpu command that can change the card",
                  blocked_ok, blocked_why)

            # The gpu commands that only read stay allowed
            ro_ok, ro_why = True, ""
            for allowed in ("gpu", "gpu clocks", "gpu info", "nvgpu", "nvgpu info"):
                try:
                    cli.exec_cmd(allowed, timeout=20.0)
                except DevError as e:
                    ro_ok, ro_why = False, f"{allowed!r} was rejected: {e}"
                    break
            check("dev EXEC allows the read-only gpu commands", ro_ok, ro_why)

            # A script that the client uploaded: the shell checks each of its lines
            if has_disk:
                script = (b"echo script-first-line\r\ngpu freq 2400\r\nreboot\r\ndev off\r\n"
                          b"reload\r\necho script-last-line\r\n")
                cli.put_bytes(script, "C:\\devblk.cmd")
                s_code, s_out = cli.exec_cmd("devblk.cmd", timeout=30.0)
                alive = cli.ping().get("port") == "7777"
                check("dev EXEC of a script: its hardware, dev and reload lines are blocked, the others run",
                      alive and s_code == 126 and s_out.count(b"dev: blocked:") == 4 and
                      b"script-first-line" in s_out and b"script-last-line" in s_out,
                      f"alive={alive} code={s_code} out={s_out!r}")
                cli.exec_cmd("del C:\\devblk.cmd", timeout=15.0)

            # GET read-only file from C:\PetraOS\system\
            readme_bytes, _ = cli.get("C:\\PetraOS\\system\\readme.txt")
            check("dev GET read-only C:\\PetraOS\\system\\readme.txt", len(readme_bytes) > 10, f"len={len(readme_bytes)}")

            # SEC-5: GET C:\PetraOS\dev.key must be blocked without --allow-hw
            key_get_blocked = False
            try:
                cli.get("C:\\PetraOS\\dev.key")
            except DevError:
                key_get_blocked = True
            check("dev GET refuses C:\\PetraOS\\dev.key without --allow-hw", key_get_blocked)

            # PUT safety & round-trip on C:
            if has_disk:
                ro_blocked = True
                ro_why = ""
                for bad_dst in ("W:\\dev_forbidden.bin", "X:\\dev_forbidden.bin"):
                    try:
                        cli.put_bytes(b"nope", bad_dst)
                        ro_blocked = False
                        ro_why = f"PUT to {bad_dst} succeeded"
                        break
                    except DevError:
                        pass
                check("dev PUT refuses writes outside C:\\ (W:, X:)", ro_blocked, ro_why)

                hw_put_blocked = True
                hw_put_why = ""
                for bad_hw in ("C:\\test_blocked.efi", "C:\\PetraOS\\kexec\\blocked.txt",
                               "C:\\PetraOS\\system\\blocked.txt", "C:\\PetraOS\\dev.key",
                               "C:\\PetraOS\\config\\privacy.cfg", "C:\\PetraOS\\config\\ntfs.cfg"):
                    try:
                        cli.put_bytes(b"blocked", bad_hw)
                        hw_put_blocked = False
                        hw_put_why = f"PUT to {bad_hw} succeeded without --allow-hw"
                        break
                    except DevError:
                        pass
                check("dev PUT refuses *.efi, system, kexec, dev.key, and security configs without --allow-hw",
                      hw_put_blocked, hw_put_why)

                # SEC-3 / H1 / H2: dmesg save, screenshot, ren bare-target, and copy src/dst protection
                rel_blocked = True
                rel_why = ""
                for bad_cmd in ("dmesg save C:PetraOS\\dev.key", "screenshot PetraOS\\system\\shot.bmp",
                                "copy C:\\PetraOS\\dev.key C:\\dev_leak.txt",
                                "ren C:\\PetraOS\\dev.key dev_moved.key"):
                    try:
                        rc_b, out_b = cli.exec_cmd(bad_cmd, timeout=15.0)
                        if rc_b != 126 and b"dev: blocked:" not in out_b:
                            rel_blocked = False
                            rel_why = f"{bad_cmd!r} returned code={rc_b} out={out_b!r}"
                            break
                    except DevError:
                        pass
                check("dev EXEC blocks protected/private paths in dmesg save, screenshot, copy, and ren",
                      rel_blocked, rel_why)

                payload = bytes((i * 37 + 11) & 0xFF for i in range(98304))  # 96 KB (3 frames)
                sz, sha_put = cli.put_bytes(payload, "C:\\devtest\\payload.bin")
                got_bytes, sha_get = cli.get("C:\\devtest\\payload.bin")
                rt_ok = sz == len(payload) and got_bytes == payload and sha_put == sha_get
                check("dev PUT + GET 96 KB round-trip on C: with SHA-256", rt_ok,
                      f"sz={sz} got={len(got_bytes)} sha_match={sha_put == sha_get}")

                # Clean up test file/dir
                cli.exec_cmd("del C:\\devtest\\payload.bin", timeout=15.0)
                cli.exec_cmd("rmdir C:\\devtest", timeout=15.0)

            # RELOAD must be rejected without --allow-hw
            reload_blocked = False
            reload_why = ""
            try:
                cli.reload("C:\\BOOTX64.EFI", keep_dev=True, overlay_boot=False)
                reload_why = "RELOAD succeeded without --allow-hw"
            except DevError:
                reload_blocked = True
            reload_alive = cli.ping().get("port") == "7777"
            check("dev RELOAD refuses hot reload without --allow-hw",
                  reload_blocked and reload_alive, reload_why)

            # WM + INPUT + SCREEN
            wm0 = cli.wm()
            wm_ok = wm0["gui"] and wm0["screen"][0] > 0 and wm0["screen"][1] > 0 and len(wm0["windows"]) >= 2
            check("dev WM returns screen, cursor, and windows", wm_ok,
                  f"gui={wm0['gui']} screen={wm0['screen']} nwin={len(wm0['windows'])}")

            cli.mouse_move(123, 87)
            time.sleep(0.15)
            wm1 = cli.wm()
            check("dev INPUT mouse_move updates cursor position", wm1["cursor"] == (123, 87),
                  f"cursor={wm1['cursor']}")

            cli.key_combo("esc")
            check("dev INPUT key_combo sends key without client error", True)

            if has_disk:
                _check_menu_key_repeat(cli, run, check)

            # A line that the client types at a local terminal runs under the same policy.
            # Super+Enter opens "Terminal 2" (console 2 of "term"), so the serial console stays clean.
            cli.key_combo("super+enter")
            time.sleep(1.0)
            t2 = [w for w in cli.wm()["windows"] if w["title"] == "Terminal 2" and w.get("focus")]
            if t2:
                for typed in ("gpu freq 2400", "dev on 7778 --allow-hw", "echo typed-line-ran"):
                    cli.text(typed)
                    cli.key_combo("enter")
                    time.sleep(0.7)
                _, t_out = cli.exec_cmd("term 2", timeout=15.0)
                still = cli.ping()
                cli.key_combo("alt+f4")
                time.sleep(0.5)
                check("dev INPUT typed at a terminal: gpu freq and dev on are blocked, echo runs",
                      t_out.count(b"dev: blocked:") == 2 and b"typed-line-ran" in t_out and
                      still.get("allow_hw") == "0" and still.get("port") == "7777",
                      f"allow_hw={still.get('allow_hw')} term={t_out[-600:]!r}")
            else:
                check("dev INPUT typed at a terminal: gpu freq and dev on are blocked, echo runs", False,
                      "Super+Enter did not open a focused 'Terminal 2': " + cli.wm()["raw"][:600])

            w, h, png, _ = cli.screen()
            png_ok = (len(png) > 64 and png[:8] == b"\x89PNG\r\n\x1a\n" and
                      png[12:16] == b"IHDR" and struct.unpack(">II", png[16:24]) == (w, h) and
                      (w, h) == wm0["screen"])
            check("dev SCREEN streams valid desktop PNG over LAN", png_ok,
                  f"{w}x{h} bytes={len(png)}")

            # ABORT (Ctrl+C) interrupts a running command promptly
            t0 = time.monotonic()
            cli._send_frame(OP_EXEC, b"ping 10.0.2.2 20")
            time.sleep(0.35)
            cli._send_frame(OP_ABORT)
            aborted_done = False
            while time.monotonic() - t0 < 8.0:
                op, _, _, _ = cli._recv_frame()
                if op == OP_EXEC_DONE:
                    aborted_done = True
                    break
                if op == OP_ERR:
                    break
            dt_abort = time.monotonic() - t0
            check("dev EXEC ABORT interrupts running command", aborted_done and dt_abort < 6.0,
                  f"done={aborted_done} dt={dt_abort:.2f}s")

        # Pre-shared key file C:\PetraOS\dev.key written via local 'dev key set' (SEC-6)
        if has_disk:
            psk = "petra-test-preshared-key-2026"
            run("dev off")
            set_out, set_fin = run(f"dev key set {psk}")
            psk_out, psk_fin = run("dev on")
            psk_loaded = set_fin and "saved pre-shared key" in set_out and psk_fin and "key: C:\\PetraOS\\dev.key" in psk_out
            psk_auth_ok = False
            psk_del_blocked = False
            if psk_loaded:
                with DevClient("127.0.0.1", dev_port, key=psk, timeout=15.0) as c2:
                    p2 = c2.ping()
                    psk_auth_ok = p2.get("port") == "7777"
                    try:
                        rc_del, out_del = c2.exec_cmd("del C:\\PetraOS\\dev.key", timeout=15.0)
                        psk_del_blocked = (rc_del == 126 or b"dev: blocked:" in out_del)
                    except DevError:
                        psk_del_blocked = True
            run("dev off")
            run("del C:\\PetraOS\\dev.key")
            check("dev key set writes C:\\PetraOS\\dev.key and dev on loads it (remote del blocked)",
                  psk_loaded and psk_auth_ok and psk_del_blocked,
                  f"set={set_out.strip()!r} on={psk_out.strip()!r} auth={psk_auth_ok} del_blk={psk_del_blocked}")
    except Exception as e:
        check("dev session execution", False, f"{type(e).__name__}: {e}")
    finally:
        # 5. Clean teardown
        off_out, off_fin = run("dev off")
        st2_out, st2_fin = run("dev status")
        down_ok = off_fin and st2_fin and "Off" in st2_out and _port_closed(dev_port)
        check("dev off stops listener cleanly", down_ok, (off_out + st2_out).strip())

    return passed, failures


def run_kexec_checks(run, dev_port, esp_dir, ser=None):
    """End-to-end QEMU check for kexec hot kernel reload + C:\\boot overlay + Dev Mode continuity."""
    passed = 0
    failures = []

    def check(name, ok, detail=""):
        nonlocal passed
        print(f"{'ok  ' if ok else 'FAIL'} {name}" + ("" if ok or not detail else f"  <- {detail}"))
        if ok:
            passed += 1
        else:
            failures.append(name)

    on_out, on_fin = run("dev on --allow-hw")
    m = re.search(r"token:\s*([0-9A-Fa-f-]+)", on_out)
    token = m.group(1) if m else ""
    if not (on_fin and token):
        check("kexec: dev on before reload", False, on_out.strip())
        return passed, failures

    opts = {"host": "127.0.0.1", "port": dev_port, "key": token, "timeout": 30.0}
    efi_path = os.path.join(esp_dir, "EFI", "BOOT", "BOOTX64.EFI")
    marker = b"kexec-overlay-marker-v1\n"

    try:
        with DevClient(**opts) as cli:
            # 1. Corrupt/non-PE image must be rejected cleanly without disturbing the running OS
            cli.put_bytes(b"not a valid PE image", "C:\\bad_kernel.efi")
            bad_rejected = False
            try:
                cli.reload("C:\\bad_kernel.efi", keep_dev=True, overlay_boot=False)
            except DevError:
                bad_rejected = True
            still_alive = cli.ping().get("port") == "7777"
            check("kexec rejects invalid PE image cleanly", bad_rejected and still_alive)

            # 2. Push real BOOTX64.EFI + C:\PetraOS\kexec overlay file and hot-reload
            cli.put(efi_path, "C:\\BOOTX64.EFI")
            cli.put_bytes(marker, "C:\\PetraOS\\kexec\\kexec_marker.txt")
            # A program writes to a file on C: without end while the kernel reloads. The reload must
            # leave the volume closed: the new kernel logs a line if the volume's dirty flag is set.
            run("disktest -loop C:\\kexec_wr.bin &")
            time.sleep(1.5)
            kb, nov = cli.reload("C:\\BOOTX64.EFI", keep_dev=True, overlay_boot=True)
            check("kexec prepares reload and returns OK before jump", kb > 100 and nov >= 1,
                  f"kb={kb} nov={nov}")

        # 3. Wait for reloaded kernel to boot and automatically re-arm Dev Mode with same token
        info, dt = wait_reconnect(opts, timeout=20.0)
        check("kexec hot-reloads kernel and resumes Dev Mode with same token",
              info.get("port") == "7777" and info.get("c_mounted") == "1" and info.get("gui") == "1",
              f"dt={dt:.2f}s info={info}")

        # 4. Verify C:\PetraOS\system overlay, SMP AP bring-up, and program execution on the reloaded kernel
        with DevClient(**opts) as cli2:
            got, _ = cli2.get("C:\\PetraOS\\system\\kexec_marker.txt")
            check("kexec overlays C:\\PetraOS\\kexec files onto C:\\PetraOS\\system RAM disk", got == marker, f"got={got!r}")

            c_code, c_out = cli2.exec_cmd("cpus", timeout=20.0)
            check("kexec brings up SMP APs cleanly", c_code == 0 and b"CPUs," in c_out,
                  c_out.decode("utf-8", "replace").strip())

            h_code, h_out = cli2.exec_cmd("hello", timeout=20.0)
            check("kexec runs Win32 programs after reload", h_code == 0 and b"Hello" in h_out,
                  f"code={h_code} out={h_out!r}")

            _, d_out = cli2.exec_cmd("dmesg", timeout=20.0)
            _, l_out = cli2.exec_cmd("dir C:\\kexec_wr.bin", timeout=20.0)
            check("kexec with a program writing to C:: the volume is closed and the file is there",
                  b"exfat: the volume was not closed" not in d_out and len(d_out) > 200 and
                  b"kexec_wr.bin" in l_out.lower(),
                  f"dir={l_out!r} dmesg={[l for l in d_out.splitlines() if b'exfat' in l.lower() or b'disk:' in l]!r}")
            cli2.exec_cmd("del C:\\kexec_wr.bin", timeout=30.0)

            # 5. Second consecutive kexec reload: verify C:\PetraOS\kexec replacement and KEXEC_ATTR reclamation
            marker2 = b"kexec-overlay-marker-v2\n"
            cli2.put_bytes(marker2, "C:\\PetraOS\\kexec\\kexec_marker.txt")
            cli2.reload("C:\\BOOTX64.EFI", keep_dev=True, overlay_boot=True)

        info2, dt2 = wait_reconnect(opts, timeout=20.0)
        tot1, tot2 = int(info.get("total_kb", "0")), int(info2.get("total_kb", "1"))
        with DevClient(**opts) as cli3:
            got2, _ = cli3.get("C:\\PetraOS\\system\\kexec_marker.txt")
            check("second kexec updates overlay and reclaims prior kexec pages",
                  got2 == marker2 and tot1 == tot2,
                  f"dt={dt2:.2f}s tot1={tot1} tot2={tot2} got2={got2!r}")

            # Clean up pushed files so exfat_check sees a tidy volume
            cli3.exec_cmd("del C:\\BOOTX64.EFI", timeout=15.0)
            cli3.exec_cmd("del C:\\bad_kernel.efi", timeout=15.0)
            cli3.exec_cmd("del C:\\PetraOS\\kexec\\kexec_marker.txt", timeout=15.0)
            cli3.exec_cmd("rmdir C:\\PetraOS\\kexec", timeout=15.0)
    except Exception as e:
        tail = ""
        if ser is not None:
            ser.read_until("___NEVER___", 0.5)
            tail = "\n     | SERIAL HEAD:\n     | " + ser.buf[:2000].replace("\n", "\n     | ")
        check("kexec hot-reload sequence", False, f"{type(e).__name__}: {e}{tail}")

    return passed, failures
