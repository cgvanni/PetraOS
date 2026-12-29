#!/usr/bin/env python3
"""Automated QEMU tests for browser certificate warning bypass (`about:allow-untrusted`).

Boots PetraOS in QEMU with local HTTP and self-signed HTTPS servers on the host
(reachable at 10.0.2.2) and runs `browser.exe --test-cert` to verify:
  1. Normal web page links and forms cannot use `about:allow-untrusted`.
  2. Scripts (`location.href = "about:allow-untrusted"` via QuickJS) cannot use it.
  3. Redirects (HTTP 302 `Location:` and `<meta http-equiv="refresh">`) cannot use it.
  4. Typing `about:allow-untrusted` in the address bar cannot use it (even on the warning page).
  5. Clicking `about:allow-untrusted` on our own certificate warning page succeeds ONLY
     for the specific `host:port` that triggered the warning, NOT for another untrusted
     site directly or via cross-site redirect, and is cleared once the warning is left.

Usage:
    python tests/suite/browser_cert_test.py [-v]
"""
import argparse
import base64
import hashlib
import http.server
import os
import secrets
import shutil
import socket
import ssl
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
import mkdisk
import sign_release as sr

QEMU = os.path.join(QEMU_DIR, "qemu-system-x86_64.exe")
OVMF_CODE = os.path.join(QEMU_DIR, "share", "edk2-x86_64-code.fd")
OVMF_VARS = os.path.join(QEMU_DIR, "share", "edk2-i386-vars.fd")
ESP_DIR = os.path.join(ROOT, "build", "esp")


def _der_int(n):
    b = n.to_bytes((n.bit_length() + 7) // 8 or 1, "big")
    if b[0] & 0x80:
        b = b"\x00" + b
    return sr._der_tlv(0x02, b)


def _der_oid(raw_bytes):
    return sr._der_tlv(0x06, raw_bytes)


def _make_self_signed_p256_pem(cn, cert_path, key_path):
    """Build a minimal valid X.509 v3 self-signed ECDSA P-256 cert + key PEM (stdlib only)."""
    d = secrets.randbelow(sr.P256_N - 1) + 1
    pub65 = sr.pubkey_from_priv(d)

    oid_ecdsa_sha256 = _der_oid(bytes([0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x02]))
    oid_ec_pubkey    = _der_oid(bytes([0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01]))
    oid_cn           = _der_oid(bytes([0x55, 0x04, 0x03]))

    alg_id = sr._der_tlv(0x30, oid_ecdsa_sha256)
    name = sr._der_tlv(0x30, sr._der_tlv(0x31, sr._der_tlv(0x30, oid_cn + sr._der_tlv(0x0C, cn.encode("ascii")))))
    validity = sr._der_tlv(
        0x30,
        sr._der_tlv(0x17, b"250101000000Z") + sr._der_tlv(0x17, b"350101000000Z"),
    )
    spki = sr._der_tlv(
        0x30,
        sr._der_tlv(0x30, oid_ec_pubkey + sr.OID_P256_DER) + sr._der_tlv(0x03, b"\x00" + pub65),
    )
    tbs = sr._der_tlv(
        0x30,
        sr._der_tlv(0xA0, _der_int(2))
        + _der_int(secrets.randbits(63) | 1)
        + alg_id
        + name
        + validity
        + name
        + spki,
    )
    sig64 = sr.ecdsa_sign_p256(d, hashlib.sha256(tbs).digest())
    r_int = int.from_bytes(sig64[:32], "big")
    s_int = int.from_bytes(sig64[32:], "big")
    sig_der = sr._der_tlv(0x30, _der_int(r_int) + _der_int(s_int))
    cert_der = sr._der_tlv(0x30, tbs + alg_id + sr._der_tlv(0x03, b"\x00" + sig_der))

    b64 = base64.b64encode(cert_der).decode("ascii")
    cert_pem = "-----BEGIN CERTIFICATE-----\n" + "\n".join(b64[i:i + 64] for i in range(0, len(b64), 64)) + "\n-----END CERTIFICATE-----\n"
    with open(cert_path, "w", encoding="ascii", newline="\n") as f:
        f.write(cert_pem)
    with open(key_path, "w", encoding="ascii", newline="\n") as f:
        f.write(sr.encode_sec1_pem(d))


def start_https_server(cert_path, key_path, redir_target_fn=None):
    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/to-b" and redir_target_fn:
                self.send_response(302)
                self.send_header("Location", redir_target_fn())
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                return
            body = b"<html><body><h1>Untrusted HTTPS OK</h1></body></html>"
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(certfile=cert_path, keyfile=key_path)
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    th = threading.Thread(target=srv.serve_forever, daemon=True)
    th.start()
    return srv


def start_http_attack_server():
    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/redir":
                self.send_response(302)
                self.send_header("Location", "about:allow-untrusted")
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
            elif self.path == "/meta":
                body = b'<html><head><meta http-equiv="refresh" content="0;url=about:allow-untrusted"></head><body>meta</body></html>'
                self.send_response(200)
                self.send_header("Content-Type", "text/html")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(body)
            elif self.path == "/meta-hash":
                body = b'<html><head><meta http-equiv="refresh" content="0;url=#"></head><body>ok</body></html>'
                self.send_response(200)
                self.send_header("Content-Type", "text/html")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(body)
            elif self.path == "/js":
                body = b'<html><body><script>location.href = "about:allow-untrusted";</script></body></html>'
                self.send_response(200)
                self.send_header("Content-Type", "text/html")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(body)
            else:
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
    th = threading.Thread(target=srv.serve_forever, daemon=True)
    th.start()
    return srv


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    for p in (QEMU, OVMF_CODE, OVMF_VARS, os.path.join(ESP_DIR, "browser.exe")):
        if not os.path.exists(p):
            sys.exit(f"missing: {p}")

    td = tempfile.mkdtemp(prefix="petra-bcert-", dir=os.path.join(ROOT, "build"))
    srv_a = srv_b = srv_http = None
    proc = conn = srv_ser = None
    try:
        ca_cert = os.path.join(td, "dummy_ca.crt")
        ca_key  = os.path.join(td, "dummy_ca.key")
        a_cert  = os.path.join(td, "site_a.crt")
        a_key   = os.path.join(td, "site_a.key")
        b_cert  = os.path.join(td, "site_b.crt")
        b_key   = os.path.join(td, "site_b.key")

        _make_self_signed_p256_pem("dummy-ca.invalid", ca_cert, ca_key)
        _make_self_signed_p256_pem("site-a.invalid", a_cert, a_key)
        _make_self_signed_p256_pem("site-b.invalid", b_cert, b_key)

        srv_b = start_https_server(b_cert, b_key)
        port_b = srv_b.server_address[1]
        srv_a = start_https_server(a_cert, a_key, redir_target_fn=lambda: f"https://10.0.2.2:{port_b}/")
        port_a = srv_a.server_address[1]
        srv_http = start_http_attack_server()
        port_h = srv_http.server_address[1]

        # Build small data disk holding dummy_ca.crt so PetraOS browser loads an unrelated CA bundle.
        data_img = os.path.join(td, "data.img")
        subprocess.run([
            sys.executable, os.path.join(ROOT, "tools", "mkdisk.py"),
            data_img, "--size", "32M", "--label", "PETRAOS",
            "--add", f"{ca_cert}=\\dummy_ca.crt",
        ], check=True, stdout=subprocess.DEVNULL)

        vars_fd = os.path.join(td, f"vars-{uuid.uuid4().hex[:8]}.fd")
        shutil.copyfile(OVMF_VARS, vars_fd)
        srv_ser = socket.socket()
        srv_ser.bind(("127.0.0.1", 0))
        srv_ser.listen(1)
        ser_port = srv_ser.getsockname()[1]

        qcmd = [
            QEMU, "-machine", "q35", "-m", "512M", "-smp", "2", "-cpu", "max",
            "-netdev", "user,id=n0", "-device", "e1000,netdev=n0",
            "-display", "none", "-rtc", "base=localtime",
            "-drive", f"if=pflash,format=raw,readonly=on,file={OVMF_CODE}",
            "-drive", f"if=pflash,format=raw,file={vars_fd}",
            "-drive", f"format=raw,file=fat:rw:{ESP_DIR}",
            "-drive", f"file={data_img},format=raw,if=none,id=d0",
            "-device", "nvme,drive=d0,serial=bcert",
            "-serial", f"tcp:127.0.0.1:{ser_port}",
        ]
        proc = subprocess.Popen(qcmd, stdin=subprocess.DEVNULL)
        srv_ser.settimeout(30)
        conn, _ = srv_ser.accept()
        ser = Serial(conn, args.verbose)
        if ser.read_until(PROMPT, 90) is None:
            raise RuntimeError("timed out waiting for PetraOS shell prompt:\n" + ser.buf)

        # Wait for SLIRP DHCP
        for _ in range(15):
            ser.send(b"net\r")
            nout = ser.read_until(PROMPT, 15) or ""
            if "10.0.2." in nout:
                break
            time.sleep(0.5)

        bcmd = (
            f"C:\\PetraOS\\system\\browser.exe --ca C:\\dummy_ca.crt --test-cert "
            f"https://10.0.2.2:{port_a}/ "
            f"https://10.0.2.2:{port_b}/ "
            f"http://10.0.2.2:{port_h}/redir "
            f"http://10.0.2.2:{port_h}/meta "
            f"http://10.0.2.2:{port_h}/js "
            f"https://10.0.2.2:{port_a}/to-b "
            f"http://10.0.2.2:{port_h}/meta-hash\r"
        )
        ser.send(bcmd.encode("ascii"))
        out = ser.read_until(PROMPT, 60)
        if out is None:
            raise RuntimeError("timed out waiting for browser --test-cert:\n" + ser.buf)

        for ln in out.splitlines():
            s = ln.strip()
            if s.startswith(("PASS ", "FAIL ", "cert-selftest:")):
                print(s)

        expected = [
            "PASS page-link:",
            "PASS page-form:",
            "PASS typed-address:",
            "PASS script-on-warn:",
            "PASS form-on-warn:",
            "PASS fragment-variant:",
            "PASS script-live:",
            "PASS redirect-302:",
            "PASS redirect-meta:",
            "PASS meta-hash-ok:",
            "PASS warn-html-escape:",
            "PASS ctrl-click-block:",
            "PASS warn-click-site-a:",
            "PASS site-scope-direct:",
            "PASS site-scope-redirect:",
            "PASS warn-click-navigate:",
            "PASS single-use:",
            "PASS fragment-keeps-origin:",
            "PASS warn-cleared:",
            "cert-selftest: PASS (0 failed)",
        ]
        missing = [e for e in expected if e not in out]
        if missing:
            print("Missing expected test lines:", missing)
            print("--- raw output ---\n" + out)
            return 1
        return 0
    finally:
        if proc and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
        for s in (conn, srv_ser):
            if s:
                try:
                    s.close()
                except OSError:
                    pass
        for s in (srv_a, srv_b, srv_http):
            if s:
                try:
                    s.shutdown()
                    s.server_close()
                except OSError:
                    pass
        shutil.rmtree(td, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
