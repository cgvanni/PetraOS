#!/usr/bin/env python3
"""nethost.py - host-side servers for the PetraOS network tests.

Serves tests/programs/nettest.c ("nettest host", "nettest serve", "nettest resolve") and
apps/programs/httpget.c. Python 3 standard library only. Every server binds to
127.0.0.1 on an ephemeral port; a QEMU guest with user-mode networking reaches
127.0.0.1:<port> of this machine as 10.0.2.2:<port>.

    from nethost import NetHost, drive_serve
    with NetHost(dns_records={"petra-test.example": "10.0.2.2"}) as h:
        h.tcp_port, h.udp_port, h.http_port, h.dns_port, h.closed_port
        h.http_expected("/data/7/1000")   -> (1000, "<sha256 hex>")
        h.errors                          -> server-side check failures (list of str)

    python tests/suite/nethost.py                  start all servers, print the ports, run until Ctrl+C
    python tests/suite/nethost.py --selftest       exercise every server from Python
    python tests/suite/nethost.py --drive-serve 127.0.0.1:5555 [-n 3] [--size N] [--udp-port P]
    python tests/suite/nethost.py --expect /chunked/3/100000

Test data ("pattern"): byte p of stream <seed> is T[(p + seed * 65537) mod 1048573],
where T is the byte sequence of the little-endian 64-bit outputs of splitmix64
started from state 0 (the same definition as in tests/programs/nettest.c).

TCP command server (one command line per connection, terminated by "\\n"):
    PORTS                  reply "PORTS <udp port> <closed tcp port>"
    ECHO                   echo everything until the client's end of stream, then close
    DOWN <seed> <n>        send n pattern bytes, then close
    UP <seed> <n>          read n bytes, reply "OK <n>" or "BAD <offset>"
    ABORT <seed> <n>       send n pattern bytes, then reset the connection (SO_LINGER 0)
    DELAY <ms>             wait <ms>, then reply "LATE"
    STALL <seed> <ms>      read nothing for <ms>, then read until end of stream and
                           reply "OK <count>" or "BAD <offset>"
UDP echo server: a datagram that starts with "E" is sent back unchanged; one
that starts with "R" is answered with "R" + its bytes 1..4 + "<length> <crc32 hex>".

HTTP paths: see HTTP_PATHS below. DNS: A records from dns_records, NXDOMAIN
for other names, per-name answer modes in dns_modes (see DNS_MODES).
"""

import argparse
import base64
import gzip
import hashlib
import html
import os
import random
import shutil
import socket
import ssl
import struct
import sys
import tempfile
import threading
import time
import zlib

PAT_P = 1048573
LOCAL = "127.0.0.1"

_table = None
_table_lock = threading.Lock()


def pattern_table():
    """T followed by T (2 * PAT_P bytes)."""
    global _table
    with _table_lock:
        if _table is None:
            mask = (1 << 64) - 1
            x = 0
            words = []
            for _ in range((PAT_P + 7) // 8):
                x = (x + 0x9E3779B97F4A7C15) & mask
                z = x
                z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & mask
                z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & mask
                words.append(z ^ (z >> 31))
            t = struct.pack("<%dQ" % len(words), *words)[:PAT_P]
            _table = t + t
        return _table


def _pat_off(seed, pos):
    return (pos % PAT_P + (seed % PAT_P) * 65537 % PAT_P) % PAT_P


def pattern_pieces(seed, pos, n, piece=PAT_P):
    """Yield the pattern bytes [pos, pos + n) of stream seed in pieces of at most `piece` bytes."""
    t = pattern_table()
    piece = min(piece, PAT_P)
    while n > 0:
        o = _pat_off(seed, pos)
        k = min(n, piece)
        yield t[o:o + k]
        pos += k
        n -= k


def pattern(seed, pos, n):
    return b"".join(pattern_pieces(seed, pos, n))


def pattern_mismatch(data, seed, pos):
    """Index of the first byte of `data` that differs from the pattern at pos, or -1."""
    done = 0
    for want in pattern_pieces(seed, pos, len(data)):
        got = data[done:done + len(want)]
        if got != want:
            for i in range(len(want)):
                if got[i] != want[i]:
                    return done + i
        done += len(want)
    return -1


def pattern_sha256(seed, n):
    h = hashlib.sha256()
    t = memoryview(pattern_table())
    pos = 0
    while pos < n:
        o = _pat_off(seed, pos)
        k = min(n - pos, PAT_P)
        h.update(t[o:o + k])
        pos += k
    return h.hexdigest()


def text_body(n):
    """n bytes of printable ASCII text lines (the body of /text/<n>)."""
    lines = []
    total = 0
    i = 0
    while total < n:
        s = "line %06d: PetraOS httpget text body\n" % i
        lines.append(s)
        total += len(s)
        i += 1
    return "".join(lines).encode("ascii")[:n]


# ----------------------------------------------------------------- utilities

class _Conn:
    """Socket with a read buffer, so that data sent right after a command line is kept."""

    def __init__(self, sock):
        self.sock = sock
        self.buf = b""

    def readline(self, limit=256):
        while b"\n" not in self.buf:
            if len(self.buf) > limit:
                raise ValueError("line longer than %d bytes" % limit)
            d = self.sock.recv(4096)
            if not d:
                raise EOFError("end of stream before end of line")
            self.buf += d
        line, self.buf = self.buf.split(b"\n", 1)
        if len(line) > limit:
            raise ValueError("line longer than %d bytes" % limit)
        return line.rstrip(b"\r").decode("latin-1")

    def recv(self, n):
        if self.buf:
            d, self.buf = self.buf[:n], self.buf[n:]
            return d
        return self.sock.recv(n)


def _reset(sock):
    """Close with SO_LINGER {1, 0}: the peer receives a TCP reset."""
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    finally:
        sock.close()


def _int(s, lo, hi):
    v = int(s, 10)
    if not lo <= v <= hi or not s.isdigit():
        raise ValueError("number %r outside %d..%d" % (s, lo, hi))
    return v


class _TcpServer:
    """Listening socket on 127.0.0.1 and one thread per connection."""

    def __init__(self, owner, name, handler, ssl_ctx=None):
        self.owner, self.name, self.handler, self.ssl_ctx = owner, name, handler, ssl_ctx
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.bind((LOCAL, 0))
        self.sock.listen(64)
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.conns = set()
        self.threads = set()
        self.lock = threading.Lock()
        self.thread = threading.Thread(target=self._accept_loop, name="nethost-" + name, daemon=True)

    def start(self):
        self.thread.start()

    def _accept_loop(self):
        while not self.owner._stop.is_set():
            try:
                c, _ = self.sock.accept()
            except (socket.timeout, TimeoutError):
                continue
            except OSError:
                break
            c.settimeout(self.owner.idle_timeout)
            t = threading.Thread(target=self._run, args=(c,), name="nethost-%s-conn" % self.name, daemon=True)
            with self.lock:
                self.conns.add(c)
                self.threads.add(t)
            t.start()

    def _run(self, c):
        s = c
        try:
            if self.ssl_ctx is not None:
                s = self.ssl_ctx.wrap_socket(c, server_side=True)
                with self.lock:
                    self.conns.add(s)
            self.handler(s)
        except Exception as e:          # a misbehaving client ends only its own connection
            self.owner._log("%s: connection ended: %s: %s" % (self.name, type(e).__name__, e))
        finally:
            for x in (s, c) if s is not c else (c,):
                try:
                    x.close()
                except OSError:
                    pass
            with self.lock:
                self.conns.discard(s)
                self.conns.discard(c)
                self.threads.discard(threading.current_thread())

    def stop(self):
        try:
            self.sock.close()
        except OSError:
            pass
        self.thread.join(5)
        with self.lock:
            conns = list(self.conns)
            threads = list(self.threads)
        for c in conns:
            try:
                c.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                c.close()
            except OSError:
                pass
        for t in threads:
            t.join(5)


# ----------------------------------------------------------------- X.509 / P-256

_P256_P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
_P256_A = _P256_P - 3
_P256_N = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
_P256_G = (
    0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296,
    0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5,
)

_OID_EC_PUBKEY = (1, 2, 840, 10045, 2, 1)
_OID_PRIME256V1 = (1, 2, 840, 10045, 3, 1, 7)
_OID_ECDSA_SHA256 = (1, 2, 840, 10045, 4, 3, 2)
_OID_CN = (2, 5, 4, 3)
_OID_SKI = (2, 5, 29, 14)
_OID_KEY_USAGE = (2, 5, 29, 15)
_OID_SAN = (2, 5, 29, 17)
_OID_BASIC_CONSTRAINTS = (2, 5, 29, 19)
_OID_AKI = (2, 5, 29, 35)
_OID_EXT_KEY_USAGE = (2, 5, 29, 37)
_OID_SERVER_AUTH = (1, 3, 6, 1, 5, 5, 7, 3, 1)


def _ec_add(p, q):
    if p is None:
        return q
    if q is None:
        return p
    x1, y1 = p
    x2, y2 = q
    if x1 == x2:
        if (y1 + y2) % _P256_P == 0:
            return None
        lam = (3 * x1 * x1 + _P256_A) * pow(2 * y1, -1, _P256_P) % _P256_P
    else:
        lam = (y2 - y1) * pow(x2 - x1, -1, _P256_P) % _P256_P
    x3 = (lam * lam - x1 - x2) % _P256_P
    y3 = (lam * (x1 - x3) - y1) % _P256_P
    return (x3, y3)


def _ec_mul(k, p=_P256_G):
    r = None
    a = p
    k %= _P256_N
    while k:
        if k & 1:
            r = _ec_add(r, a)
        a = _ec_add(a, a)
        k >>= 1
    return r


def _ec_keygen():
    d = 1 + (int.from_bytes(os.urandom(32), "big") % (_P256_N - 1))
    x, y = _ec_mul(d)
    return d, b"\x04" + x.to_bytes(32, "big") + y.to_bytes(32, "big")


def _der_len(n):
    if n < 0x80:
        return bytes([n])
    b = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(b)]) + b


def _der_tlv(tag, val):
    return bytes([tag]) + _der_len(len(val)) + val


def _der_int(v):
    if v == 0:
        return _der_tlv(0x02, b"\x00")
    b = v.to_bytes((v.bit_length() + 7) // 8, "big")
    if b[0] & 0x80:
        b = b"\x00" + b
    return _der_tlv(0x02, b)


def _der_bitstr(b, unused=0):
    return _der_tlv(0x03, bytes([unused]) + b)


def _der_octets(b):
    return _der_tlv(0x04, b)


def _der_oid(nums):
    out = bytearray([40 * nums[0] + nums[1]])
    for x in nums[2:]:
        if x == 0:
            out.append(0)
            continue
        parts = []
        while x:
            parts.append(x & 0x7F)
            x >>= 7
        for i in range(len(parts) - 1, -1, -1):
            out.append(parts[i] | (0x80 if i else 0))
    return _der_tlv(0x06, bytes(out))


def _der_seq(b):
    return _der_tlv(0x30, b)


def _der_set(b):
    return _der_tlv(0x31, b)


def _der_ctx(n, b):
    return _der_tlv(0xA0 | n, b)


def _ec_sign_der(d, msg):
    z = int.from_bytes(hashlib.sha256(msg).digest(), "big")
    while True:
        k = 1 + (int.from_bytes(os.urandom(32), "big") % (_P256_N - 1))
        pt = _ec_mul(k)
        if pt is None:
            continue
        r = pt[0] % _P256_N
        if r == 0:
            continue
        s = pow(k, -1, _P256_N) * (z + r * d) % _P256_N
        if s == 0:
            continue
        return _der_seq(_der_int(r) + _der_int(s))


def _pem_encode(label, der):
    b64 = base64.b64encode(der).decode("ascii")
    lines = [b64[i:i + 64] for i in range(0, len(b64), 64)]
    return ("-----BEGIN %s-----\n%s\n-----END %s-----\n" % (label, "\n".join(lines), label)).encode("ascii")


def _ec_key_pem(d, pub):
    der = _der_seq(
        _der_int(1)
        + _der_octets(d.to_bytes(32, "big"))
        + _der_ctx(0, _der_oid(_OID_PRIME256V1))
        + _der_ctx(1, _der_bitstr(pub))
    )
    return _pem_encode("EC PRIVATE KEY", der)


def _x509_name(cn):
    atv = _der_seq(_der_oid(_OID_CN) + _der_tlv(0x0C, cn.encode("utf-8")))
    return _der_seq(_der_set(atv))


def _x509_ext(oid, val_der, critical=False):
    crit = b"\x01\x01\xff" if critical else b""
    return _der_seq(_der_oid(oid) + crit + _der_octets(val_der))


def _x509_cert_pem(subject_cn, subject_pub, issuer_cn, issuer_d, issuer_pub, is_ca=False, san_dns=(), san_ips=()):
    serial = (int.from_bytes(os.urandom(8), "big") & ((1 << 63) - 1)) | 1
    sig_alg = _der_seq(_der_oid(_OID_ECDSA_SHA256))
    validity = _der_seq(_der_tlv(0x17, b"200101000000Z") + _der_tlv(0x17, b"351231235959Z"))
    spki = _der_seq(_der_seq(_der_oid(_OID_EC_PUBKEY) + _der_oid(_OID_PRIME256V1)) + _der_bitstr(subject_pub))
    ski = hashlib.sha256(subject_pub).digest()[:20]
    aki = hashlib.sha256(issuer_pub).digest()[:20]
    exts = [
        _x509_ext(_OID_BASIC_CONSTRAINTS, _der_seq(b"\x01\x01\xff" if is_ca else b""), critical=True),
        _x509_ext(_OID_KEY_USAGE, _der_bitstr(b"\x06", 1) if is_ca else _der_bitstr(b"\x80", 7), critical=True),
        _x509_ext(_OID_SKI, _der_octets(ski)),
        _x509_ext(_OID_AKI, _der_seq(_der_tlv(0x80, aki))),
    ]
    if not is_ca:
        exts.append(_x509_ext(_OID_EXT_KEY_USAGE, _der_seq(_der_oid(_OID_SERVER_AUTH))))
    if san_dns or san_ips:
        names = b"".join(_der_tlv(0x82, n.encode("ascii")) for n in san_dns)
        names += b"".join(_der_tlv(0x87, socket.inet_aton(ip)) for ip in san_ips)
        exts.append(_x509_ext(_OID_SAN, _der_seq(names)))
    tbs = _der_seq(
        _der_ctx(0, _der_int(2))
        + _der_int(serial)
        + sig_alg
        + _x509_name(issuer_cn)
        + validity
        + _x509_name(subject_cn)
        + spki
        + _der_ctx(3, _der_seq(b"".join(exts)))
    )
    sig = _ec_sign_der(issuer_d, tbs)
    return _pem_encode("CERTIFICATE", _der_seq(tbs + sig_alg + _der_bitstr(sig)))


def _generate_test_certs(cert_dir):
    """Write ca.pem plus server, badhost, and untrusted cert/key pairs into cert_dir."""
    ca_cn = "Petra Test Root CA"
    ca_d, ca_pub = _ec_keygen()
    ca_pem = _x509_cert_pem(ca_cn, ca_pub, ca_cn, ca_d, ca_pub, is_ca=True)
    srv_d, srv_pub = _ec_keygen()
    srv_pem = _x509_cert_pem(
        "petra-tls.example", srv_pub, ca_cn, ca_d, ca_pub,
        san_dns=("petra-tls.example", "localhost"),
        san_ips=("10.0.2.2", "127.0.0.1"),
    )
    bad_d, bad_pub = _ec_keygen()
    bad_pem = _x509_cert_pem(
        "wrong-host.example", bad_pub, ca_cn, ca_d, ca_pub,
        san_dns=("wrong-host.example",),
    )
    unt_d, unt_pub = _ec_keygen()
    unt_pem = _x509_cert_pem(
        "petra-tls.example", unt_pub, "petra-tls.example", unt_d, unt_pub,
        san_dns=("petra-tls.example",),
        san_ips=("10.0.2.2", "127.0.0.1"),
    )
    files = {
        "ca.pem": ca_pem,
        "server.pem": srv_pem,
        "server.key": _ec_key_pem(srv_d, srv_pub),
        "badhost.pem": bad_pem,
        "badhost.key": _ec_key_pem(bad_d, bad_pub),
        "untrusted.pem": unt_pem,
        "untrusted.key": _ec_key_pem(unt_d, unt_pub),
    }
    paths = {}
    for name, data in files.items():
        p = os.path.join(cert_dir, name)
        with open(p, "wb") as f:
            f.write(data)
        paths[name] = p
    return paths


def _make_dot_png():
    """Return a 16x16 RGBA PNG with a teal/red 4x4 checkerboard."""
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    teal = b"\x00\xc8\xc8\xff"
    red = b"\xe6\x28\x28\xff"
    rows = []
    for y in range(16):
        row = bytearray(b"\x00")
        for x in range(16):
            row += teal if ((x // 4) + (y // 4)) % 2 == 0 else red
        rows.append(bytes(row))
    ihdr = struct.pack(">IIBBBBB", 16, 16, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(b"".join(rows))) + chunk(b"IEND", b"")


_DOT_PNG = _make_dot_png()


# ----------------------------------------------------------------- HTTP

def _long_page():
    """A page that takes browser.exe several seconds to build in QEMU."""
    words = "page thread window layout style image script network kernel memory".split()
    text = "".join("<p>%d " % i + " ".join("<a href='page2'>%s</a> %s" % (words[(i + k) % 10], words[(i * k) % 10])
                                            for k in range(12)) + "</p>\n" for i in range(2500))
    return "<!DOCTYPE html>\n<html><head><title>Long page</title></head><body>\n" + text + "</body></html>\n"


# Pages for apps/browser/browser.c. /html/index is sent with Content-Length, /html/page2 chunked.
HTML_PAGES = {
    "index": """<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>Petra  test
 page</title>
<style>body { color: red; } .x > p { margin: 0 }</style>
<script>if (1 < 2) document.write("<p>SCRIPT-TEXT</p>");</script>
</head><body>
<!-- COMMENT-TEXT <p>not shown</p> -->
<p><a href="page2">next page</a></p>
<h1>Browser test</h1>
<p>First paragraph with <b>bold</b>, <i>italic</i> and <code>code</code>; entities: &lt;tag&gt; &amp;
&quot;quoted&quot; &#65;&#x42; caf\u00e9 \u2013 dash\u2026 end.</p>
<p>alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu xi omicron pi rho sigma tau upsilon
phi chi psi omega: this sentence is longer than one line of 80 characters.</p>
<ul><li>one</li><li>two <a href="/data/1/10">root link</a></li></ul>
<ol><li>first</li><li>second</li></ol>
<pre>
  pre   keeps
    spaces
</pre>
<hr>
<p><a href="http://10.0.2.2:1/abs?q=1&amp;r=2#frag">absolute</a> <a href="../up/./x/../y">dots</a>
<a href="#top">fragment only</a> <a href="https://secure.example/">secure</a></p>
<img alt="a picture" src="x.png">
</body></html>
""",
    "page2": """<html><head><title>Second page</title></head><body>
<h2>Page two</h2><p>This page was sent with chunked transfer encoding. <a href="index">back to the first page</a></p>
</body></html>
""",
    "long": _long_page(),
    "select": """<!DOCTYPE html>
<html><head><title>Select test</title>
<style>body { margin: 0; padding: 0; } p { margin: 0; font-size: 32px; line-height: 60px; }</style>
</head><body><p><a href="page2">left</a>middle<b>right</b></p><p>second-line tail</p></body></html>
""",
    "modern": """<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>Modern HTML Test</title>
<style>
body { background-color: #f8f9fa; color: #222222; }
h1 { color: #004488; }
.hidden { display: none; }
table { border-collapse: collapse; background: #ffffff; }
th { background: #ddeeff; color: #112233; }
td { color: #222222; }
</style>
</head><body>
<h1>Modern HTML Fixture</h1>
<p><a href="#bottom">Jump to bottom</a></p>
<div class="hidden">HIDDEN-CSS-TEXT</div>
<span hidden>HIDDEN-ATTR-TEXT</span>
<p>Entities: &ldquo;quoted&rdquo; &mdash; &copy; 2026 &euro;10 &larr;&rarr;</p>
<table><thead><tr><th>Name</th><th>Value</th></tr></thead><tbody><tr><td>Alpha</td><td>100</td></tr><tr><td>Beta</td><td>200</td></tr></tbody></table>
<p><img src="/img/dot.png" alt="test-dot" width="32" height="32"></p>
<form method="post" action="/html/post-echo"><input type="hidden" name="tok" value="42"><input type="text" name="q" value="hello"><input type="submit" value="Send"></form>
<h2 id="bottom">Bottom Section</h2>
<p>End of modern test page.</p>
</body></html>
""",
    "js": """<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>JS Pending</title>
<style>
body { background: #1e1e2e; color: #cdd6f4; font-family: "Segoe UI", sans-serif; }
.cards { display: flex; gap: 12px; margin: 12px 0; }
.card { flex: 1; background: #313244; border: 1px solid #45475a; border-radius: 6px; padding: 12px; }
.ok { color: #a6e3a1; font-weight: bold; }
#btn { background: #89b4fa; color: #1e1e2e; border: 0; border-radius: 4px; padding: 6px 12px; }
</style>
</head><body>
<h1>CSS Flexbox + QuickJS Test</h1>
<div class="cards">
  <div class="card"><h3>DOM Mutation</h3><p id="dom-out">UNMODIFIED</p></div>
  <div class="card"><h3>Async &amp; Timers</h3><p id="async-out">WAITING</p></div>
  <div class="card"><h3>Interactive</h3><p id="clicks">Clicks: 0</p><button id="btn">Click me</button></div>
</div>
<div id="dyn-list"></div>
<script>
document.write('<p id="docwrite" class="ok">DOCWRITE-OK</p>');
var el = document.getElementById('dom-out');
el.textContent = 'JS-DOM-UPDATED';
el.classList.add('ok');
var li = document.createElement('p');
li.textContent = 'CREATED-NODE-OK';
document.getElementById('dyn-list').appendChild(li);
var n = 0;
document.getElementById('btn').addEventListener('click', function() {
  n++;
  document.getElementById('clicks').textContent = 'Clicks: ' + n;
});
Promise.resolve('PROMISE-OK').then(function(v) {
  setTimeout(function() {
    document.getElementById('async-out').textContent = v + '+TIMER-OK';
    document.title = 'JS Engine Test - OK';
  }, 0);
});
</script>
</body></html>
""",
}


def webp_solid(w, h, rgb):
    """A lossless WebP file of one colour: each of the five prefix codes has a single symbol,
    so the pixels need no bits."""
    bits = n = 0
    for value, count in ([(0x2F, 8), (w - 1, 14), (h - 1, 14), (0, 1), (0, 3), (0, 1), (0, 1), (0, 1)] +
                         [f for sym in (rgb[1], rgb[0], rgb[2], 255, 0)          # green, red, blue, alpha, distance
                          for f in ((1, 1), (0, 1), (1, 1), (sym, 8))]):         # simple code, one symbol of 8 bits
        bits |= value << n
        n += count
    data = bits.to_bytes((n + 7) // 8, "little")
    chunk = b"VP8L" + len(data).to_bytes(4, "little") + data + b"\0" * (len(data) & 1)
    return b"RIFF" + (4 + len(chunk)).to_bytes(4, "little") + b"WEBP" + chunk


# name -> (content type, body) of /keep/<name>, for the checks of apps/browser/browser.c.
# style.css colours .ext #00c864. In "flex", 18 flex containers are nested.
KEEP_FILES = {
    "page": ("text/html", b'<!DOCTYPE html><html><head><title>Keep-alive page</title><link rel="stylesheet" href="style.css">'
                          b'</head><body><p class="ext">styled</p><img src="dot.png" width="64" height="64"></body></html>'),
    "drop": ("text/html", b"<!DOCTYPE html><html><head><title>Dropped connections</title></head><body><p>drop</p></body></html>"),
    "flex": ("text/html", b"<!DOCTYPE html><html><head><title>Nested flex</title><style>.f { display: flex; } .g { flex: 1; }"
                          b"</style></head><body>" + b'<div class="f"><div class="g">a</div><div class="g">' * 18 + b"inner" +
                          b"</div></div>" * 18 + b"</body></html>"),
    # "media": a WebP and an SVG picture, and ten letters i at 80 px in a monospaced and a proportional font
    "media": ("text/html", b'<!DOCTYPE html><html><head><title>Media page</title><style>body { background: #fff; } '
                           b'p { font-size: 80px; margin: 0; }</style></head><body>'
                           b'<img src="solid.webp" width="64" height="64"><img src="rect.svg" width="64" height="64">'
                           b'<p style="font-family: monospace; color: #e000e0">iiiiiiiiii</p>'
                           b'<p style="font-family: sans-serif; color: #0000e0">iiiiiiiiii</p></body></html>'),
    "solid.webp": ("image/webp", webp_solid(64, 64, (0xC8, 0x64, 0))),
    "rect.svg": ("image/svg+xml", b'<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">'
                                  b'<rect width="64" height="64" fill="#6400c8"/></svg>'),
    "style.css": ("text/css", b".ext { margin: 0; height: 60px; background: #00c864; }"),
    "dot.png": ("image/png", _DOT_PNG),
}

HTTP_PATHS = """\
/data/<seed>/<n>                 200, Content-Length n, n pattern bytes
/chunked/<seed>/<n>              200, chunked (chunk sizes 1..65536, extensions, upper-case hex,
                                 leading zeros, a trailer), n pattern bytes
/close/<seed>/<n>                200, no length, body ends when the server closes
/text/<n>                        200, Content-Length n, text/plain lines
/html/<page>                     200, text/html, a page of HTML_PAGES (index, page2, long, select,
                                 modern, js)
/html/post-echo                  POST: 200, text/html, echoes escaped request body
/gzip/<rest>                     200, Content-Encoding: gzip of /html/<page> or /text/<n>
/img/dot.png                     200, image/png, 16x16 RGBA checkerboard PNG
/keep/<name>                     200, a file of KEEP_FILES; the connection stays open for more requests.
                                 After /keep/drop the server closes every connection opened so far
                                 when the next request arrives on it, without a reply
/limit/page                      200, a page with 8 images /limit/<n>.png
/limit/<other>                   429 with Retry-After: 60
/slow/<seed>/<n>/<ms>            200, Content-Length n, 1024-byte pieces with <ms> between them
/stall/<seed>/<n>/<s>            200, Content-Length n, sends n/2 bytes, waits <s> seconds, closes
/truncated/<seed>/<n>            200, Content-Length n, sends n/2 bytes, closes
/chunked-truncated/<seed>/<n>    200, chunked, sends about n/2 bytes, closes without the last chunk
/redirect/<code>/<k>/<path>      <code> (301 302 303 307 308), k redirects, then /<path>
/redirect-abs/<code>/<k>/<path>  the same with absolute Location URLs built from the Host header
/loop                            302 to /loop
/redirect-https                  302 to https://<Host>/data/1/10
/redirect-https-ok               302 to https://<127.0.0.1|10.0.2.2>:<https_port>/html/page2
/status/<code>                   status <code> (100..599 except 1xx/204/304) with a short text body
/endless-headers                 header lines without end (up to 64 MB or until the client closes)
/huge-header/<n>                 one header line with an n-byte value, then a 2-byte body
/bad/<kind>                      malformed responses; kind: status-garbage status-short
                                 cl-negative cl-overflow cl-conflict cl-garbage chunk-overflow
                                 chunk-garbage chunk-noterm te-unknown eof-in-headers empty
                                 nul-in-header
"""

BAD_KINDS = ("status-garbage", "status-short", "cl-negative", "cl-overflow", "cl-conflict", "cl-garbage",
             "chunk-overflow", "chunk-garbage", "chunk-noterm", "te-unknown", "eof-in-headers", "empty",
             "nul-in-header")
REDIRECT_CODES = (301, 302, 303, 307, 308)
MAX_BODY = 1 << 40


def _chunk_sizes(seed, n):
    r = random.Random(seed * 1000003 + n)
    out = []
    left = n
    while left > 0:
        k = min(left, r.randint(1, 65536))
        out.append(k)
        left -= k
    return out


def _chunk_header(i, k):
    if i % 7 == 3:
        return b"%x;name=value;flag\r\n" % k
    if i % 5 == 2:
        return b"000%X\r\n" % k
    if i % 3 == 1:
        return b"%X\r\n" % k
    return b"%x\r\n" % k


# ----------------------------------------------------------------- DNS

DNS_MODES = """\
compress    answer name as a pointer to the question name (default)
plain       no compression in the answer
cname       two CNAME records (alias names compressed into the question name), then the A record
wrongid     first a response with a different ID and address 192.0.2.1, after 0.1 s the correct one
truncated   the correct response with its last 7 bytes cut off
tc          a response with the TC bit set and no answers
servfail    RCODE 2 (server failure)
silent      no response
"""
DNS_MODE_NAMES = ("compress", "plain", "cname", "wrongid", "truncated", "tc", "servfail", "silent")


def _dns_name(name):
    out = b""
    for label in name.split("."):
        if label:
            out += bytes([len(label)]) + label.encode("ascii")
    return out + b"\0"


def _dns_parse_query(q):
    """(id, flags, name, qtype, question bytes) of a query, ValueError if malformed."""
    if len(q) < 12:
        raise ValueError("shorter than a header")
    qid, flags, qd, an, ns, ar = struct.unpack(">HHHHHH", q[:12])
    if flags & 0x8000 or qd != 1:
        raise ValueError("not a query with one question")
    p = 12
    labels = []
    while True:
        if p >= len(q):
            raise ValueError("name runs past the end")
        k = q[p]
        if k == 0:
            p += 1
            break
        if k > 63 or p + 1 + k > len(q):
            raise ValueError("bad label")
        labels.append(q[p + 1:p + 1 + k].decode("latin-1"))
        p += 1 + k
        if p - 12 > 255:
            raise ValueError("name longer than 255 bytes")
    if p + 4 > len(q):
        raise ValueError("question runs past the end")
    qtype, qclass = struct.unpack(">HH", q[p:p + 4])
    return qid, flags, ".".join(labels).lower(), qtype, q[12:p + 4]


def dns_query(name, qtype=1, qid=0x1234):
    """A DNS query packet (for tests)."""
    return struct.pack(">HHHHHH", qid, 0x0100, 1, 0, 0, 0) + _dns_name(name) + struct.pack(">HH", qtype, 1)


def dns_parse_response(r):
    """(id, rcode, flags, [(name, type, rdata)]) with name compression, ValueError if malformed."""
    def name_at(p, depth=0):
        labels = []
        while True:
            if p >= len(r) or depth > 16:
                raise ValueError("bad name")
            k = r[p]
            if k & 0xC0 == 0xC0:
                if p + 1 >= len(r):
                    raise ValueError("bad pointer")
                rest, _ = name_at(((k & 0x3F) << 8) | r[p + 1], depth + 1)
                return ".".join(labels + ([rest] if rest else [])), p + 2
            if k == 0:
                return ".".join(labels), p + 1
            if p + 1 + k > len(r):
                raise ValueError("bad label")
            labels.append(r[p + 1:p + 1 + k].decode("latin-1"))
            p += 1 + k

    if len(r) < 12:
        raise ValueError("shorter than a header")
    qid, flags, qd, an, ns, ar = struct.unpack(">HHHHHH", r[:12])
    p = 12
    for _ in range(qd):
        _, p = name_at(p)
        p += 4
    out = []
    for _ in range(an):
        nm, p = name_at(p)
        if p + 10 > len(r):
            raise ValueError("record runs past the end")
        typ, cls, ttl, rdlen = struct.unpack(">HHIH", r[p:p + 10])
        p += 10
        if p + rdlen > len(r):
            raise ValueError("rdata runs past the end")
        rd = r[p:p + rdlen]
        if typ == 5:
            rd = name_at(p)[0]
        elif typ == 1 and rdlen == 4:
            rd = socket.inet_ntoa(rd)
        out.append((nm, typ, rd))
        p += rdlen
    if p > len(r):
        raise ValueError("past the end")
    return qid, flags & 15, flags, out


# ----------------------------------------------------------------- NetHost

class NetHost:
    """All servers. start() binds them to 127.0.0.1 on ephemeral ports; stop() ends every thread."""

    def __init__(self, dns_records=None, dns_modes=None, verbose=False, idle_timeout=60.0):
        self.dns_records = dict(dns_records or {})     # name -> dotted quad
        self.dns_modes = dict(dns_modes or {})         # name -> one of DNS_MODE_NAMES
        self.verbose = verbose
        self.idle_timeout = idle_timeout
        self.errors = []        # server-side check failures (pattern mismatch in UP/STALL)
        self.log = []           # every connection that ended with an exception, and other events
        self.udp_log = []       # (mode, length, crc32) of each UDP datagram answered
        self.dns_log = []       # (name, qtype, mode) of each DNS query
        self.http_log = []      # (path, status) of each HTTP request
        self.keep_log = []      # (connection number, name) of each request for /keep/<name>; name "" = dropped
        self._keep_conns = 0    # connections that have asked for /keep/
        self._keep_dropped = 0  # those up to this number are closed at their next request
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self._servers = []
        self._threads = []
        self._cert_dir = None
        self.ca_pem_path = None
        self.https_port = None
        self.https12_port = None
        self.https_badhost_port = None
        self.https_untrusted_port = None
        self.started = False

    @staticmethod
    def _make_ssl_ctx(cert_path, key_path, max_version=None):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        if max_version is not None:
            ctx.maximum_version = max_version
        ctx.load_cert_chain(cert_path, key_path)
        return ctx

    # -- lifecycle
    def start(self):
        if self.started:
            return self
        pattern_table()
        self._stop.clear()
        self._cert_dir = tempfile.mkdtemp(prefix="petra-nethost-")
        try:
            certs = _generate_test_certs(self._cert_dir)
            self.ca_pem_path = certs["ca.pem"]
            ctx_https = self._make_ssl_ctx(certs["server.pem"], certs["server.key"])
            ctx_https12 = self._make_ssl_ctx(certs["server.pem"], certs["server.key"], ssl.TLSVersion.TLSv1_2)
            ctx_badhost = self._make_ssl_ctx(certs["badhost.pem"], certs["badhost.key"])
            ctx_untrusted = self._make_ssl_ctx(certs["untrusted.pem"], certs["untrusted.key"])
            self.tcp = _TcpServer(self, "tcp", self._tcp_handler)
            self.http = _TcpServer(self, "http", self._http_handler)
            self.https = _TcpServer(self, "https", self._http_handler, ctx_https)
            self.https12 = _TcpServer(self, "https12", self._http_handler, ctx_https12)
            self.https_badhost = _TcpServer(self, "https-badhost", self._http_handler, ctx_badhost)
            self.https_untrusted = _TcpServer(self, "https-untrusted", self._http_handler, ctx_untrusted)
            self._servers = [self.tcp, self.http, self.https, self.https12, self.https_badhost, self.https_untrusted]
            self.tcp_port = self.tcp.port
            self.http_port = self.http.port
            self.https_port = self.https.port
            self.https12_port = self.https12.port
            self.https_badhost_port = self.https_badhost.port
            self.https_untrusted_port = self.https_untrusted.port
        except Exception:
            shutil.rmtree(self._cert_dir, ignore_errors=True)
            self._cert_dir = None
            self.ca_pem_path = None
            raise
        self.udp_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp_sock.bind((LOCAL, 0))
        self.udp_sock.settimeout(0.2)
        self.udp_port = self.udp_sock.getsockname()[1]
        self.dns_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.dns_sock.bind((LOCAL, 0))
        self.dns_sock.settimeout(0.2)
        self.dns_port = self.dns_sock.getsockname()[1]
        # A TCP port that is bound but not listening: connections to it are refused.
        self._closed = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._closed.bind((LOCAL, 0))
        self.closed_port = self._closed.getsockname()[1]
        self._threads = [threading.Thread(target=self._udp_loop, name="nethost-udp", daemon=True),
                         threading.Thread(target=self._dns_loop, name="nethost-dns", daemon=True)]
        for s in self._servers:
            s.start()
        for t in self._threads:
            t.start()
        self.started = True
        return self

    def stop(self):
        if not self.started:
            return
        self._stop.set()
        for s in self._servers:
            s.stop()
        for t in self._threads:
            t.join(5)
        for s in (self.udp_sock, self.dns_sock, self._closed):
            s.close()
        if self._cert_dir:
            shutil.rmtree(self._cert_dir, ignore_errors=True)
            self._cert_dir = None
            self.ca_pem_path = None
        self.started = False

    def __enter__(self):
        return self.start()

    def __exit__(self, *exc):
        self.stop()

    def threads_alive(self):
        """Names of server threads that are still running (empty after stop())."""
        return [t.name for t in threading.enumerate() if t.name.startswith("nethost-") and t.is_alive()]

    def _log(self, msg):
        with self._lock:
            self.log.append(msg)
        if self.verbose:
            print("nethost: " + msg, flush=True)

    def _error(self, msg):
        with self._lock:
            self.errors.append(msg)
        self._log("ERROR " + msg)

    # -- helpers for the test suite
    def nettest_host_cmd(self, ip="10.0.2.2", options=""):
        return ("nettest host %s %d %s" % (ip, self.tcp_port, options)).strip()

    def url(self, path, host="10.0.2.2"):
        return "http://%s:%d%s" % (host, self.http_port, path)

    def https_url(self, path="/", host="10.0.2.2"):
        return "https://%s:%d%s" % (host, self.https_port, path)

    def https12_url(self, path="/", host="10.0.2.2"):
        return "https://%s:%d%s" % (host, self.https12_port, path)

    def https_badhost_url(self, path="/", host="10.0.2.2"):
        return "https://%s:%d%s" % (host, self.https_badhost_port, path)

    def https_untrusted_url(self, path="/", host="10.0.2.2"):
        return "https://%s:%d%s" % (host, self.https_untrusted_port, path)

    @staticmethod
    def http_expected(path):
        return http_expected(path)

    # -- TCP command server
    def _tcp_handler(self, sock):
        c = _Conn(sock)
        words = c.readline().split()
        if not words:
            raise ValueError("empty command")
        cmd, a = words[0], words[1:]
        if cmd == "PORTS" and not a:
            sock.sendall(b"PORTS %d %d\n" % (self.udp_port, self.closed_port))
        elif cmd == "ECHO" and not a:
            while True:
                d = c.recv(65536)
                if not d:
                    break
                sock.sendall(d)
            sock.shutdown(socket.SHUT_WR)
        elif cmd == "DOWN" and len(a) == 2:
            seed, n = _int(a[0], 0, 1 << 32), _int(a[1], 0, MAX_BODY)
            for piece in pattern_pieces(seed, 0, n, 262144):
                sock.sendall(piece)
            sock.shutdown(socket.SHUT_WR)
            self._drain(c)
        elif cmd == "UP" and len(a) == 2:
            seed, n = _int(a[0], 0, 1 << 32), _int(a[1], 0, MAX_BODY)
            got, bad = self._check_upload(c, seed, n, "UP")
            sock.sendall(b"OK %d\n" % got if bad < 0 else b"BAD %d\n" % bad)
        elif cmd == "HASHDOWN" and len(a) == 2:
            seed, n = _int(a[0], 0, 1 << 32), _int(a[1], 0, MAX_BODY)
            h = hashlib.sha256()
            for piece in pattern_pieces(seed, 0, n, 262144):
                h.update(piece)
            sock.sendall((h.hexdigest() + "\n").encode("ascii"))
            for piece in pattern_pieces(seed, 0, n, 262144):
                sock.sendall(piece)
            sock.shutdown(socket.SHUT_WR)
            self._drain(c)
        elif cmd == "HASHUP" and len(a) == 2:
            seed, n = _int(a[0], 0, 1 << 32), _int(a[1], 0, MAX_BODY)
            h = hashlib.sha256()
            got = 0
            while got < n:
                d = c.recv(min(262144, n - got))
                if not d:
                    break
                h.update(d)
                got += len(d)
            if got != n:
                self._error("HASHUP: got %d of %d bytes" % (got, n))
                sock.sendall(b"BAD %d\n" % got)
            else:
                sock.sendall(("OK %d %s\n" % (got, h.hexdigest())).encode("ascii"))
        elif cmd == "ABORT" and len(a) == 2:
            seed, n = _int(a[0], 0, 1 << 32), _int(a[1], 0, MAX_BODY)
            for piece in pattern_pieces(seed, 0, n, 262144):
                sock.sendall(piece)
            _reset(sock)
        elif cmd == "DELAY" and len(a) == 1:
            if self._stop.wait(_int(a[0], 0, 600000) / 1000.0):
                return
            sock.sendall(b"LATE\n")
            sock.shutdown(socket.SHUT_WR)
            self._drain(c)
        elif cmd == "STALL" and len(a) == 2:
            seed, ms = _int(a[0], 0, 1 << 32), _int(a[1], 0, 600000)
            if self._stop.wait(ms / 1000.0):
                return
            got, bad = self._check_upload(c, seed, None, "STALL")
            sock.sendall(b"OK %d\n" % got if bad < 0 else b"BAD %d\n" % bad)
        else:
            sock.sendall(b"ERR unknown command\n")
            raise ValueError("unknown command %r" % " ".join(words)[:80])

    def _drain(self, c, limit=1 << 20):
        """Read until the client closes (at most `limit` bytes)."""
        n = 0
        while n < limit:
            d = c.recv(65536)
            if not d:
                return
            n += len(d)

    def _check_upload(self, c, seed, n, what):
        """Read n bytes (or until end of stream if n is None); return (count, first bad offset or -1)."""
        got = 0
        bad = -1
        while n is None or got < n:
            d = c.recv(262144 if n is None else min(262144, n - got))
            if not d:
                if n is not None:
                    raise EOFError("%s: end of stream after %d of %d bytes" % (what, got, n))
                break
            if bad < 0:
                i = pattern_mismatch(d, seed, got)
                if i >= 0:
                    bad = got + i
                    self._error("%s seed %d: wrong byte at offset %d" % (what, seed, bad))
            got += len(d)
        return got, bad

    # -- UDP echo server
    def _udp_loop(self):
        s = self.udp_sock
        while not self._stop.is_set():
            try:
                d, addr = s.recvfrom(65535)
            except (socket.timeout, TimeoutError):
                continue
            except ConnectionResetError:     # ICMP port unreachable from an earlier reply (Windows)
                continue
            except OSError:
                if self._stop.is_set():
                    break
                continue
            try:
                if d[:1] == b"E":
                    s.sendto(d, addr)
                elif d[:1] == b"R" and len(d) >= 5:
                    crc = zlib.crc32(d) & 0xFFFFFFFF
                    s.sendto(b"R" + d[1:5] + b"%d %08x" % (len(d), crc), addr)
                else:
                    self._log("udp: ignored a datagram of %d bytes" % len(d))
                    continue
                with self._lock:
                    self.udp_log.append((d[:1].decode("latin-1"), len(d), zlib.crc32(d) & 0xFFFFFFFF))
                    del self.udp_log[:-1000]
            except OSError as e:
                self._log("udp: sendto failed: %s" % e)

    # -- DNS server
    def _dns_loop(self):
        s = self.dns_sock
        while not self._stop.is_set():
            try:
                q, addr = s.recvfrom(4096)
            except (socket.timeout, TimeoutError, ConnectionResetError):
                continue
            except OSError:
                if self._stop.is_set():
                    break
                continue
            try:
                for delay, pkt in self._dns_answer(q):
                    if delay and self._stop.wait(delay):
                        return
                    s.sendto(pkt, addr)
            except ValueError as e:
                self._log("dns: ignored a malformed query: %s" % e)
            except OSError as e:
                self._log("dns: sendto failed: %s" % e)

    def _dns_answer(self, q):
        """List of (delay in s, packet) to send for query q."""
        qid, qflags, name, qtype, question = _dns_parse_query(q)
        ip = self.dns_records.get(name)
        mode = self.dns_modes.get(name, "compress")
        with self._lock:
            self.dns_log.append((name, qtype, mode if ip else "nxdomain"))
            del self.dns_log[:-1000]
        rd = qflags & 0x0100

        def header(i, rcode, an, extra_flags=0):
            return struct.pack(">HHHHHH", i, 0x8000 | 0x0080 | rd | extra_flags | rcode, 1, an, 0, 0)

        if ip is None:
            return [(0, header(qid, 3, 0) + question)]
        if mode == "silent":
            return []
        if mode == "servfail":
            return [(0, header(qid, 2, 0) + question)]
        if mode == "tc":
            return [(0, header(qid, 0, 0, 0x0200) + question)]
        if qtype not in (1, 255):
            return [(0, header(qid, 0, 0) + question)]

        def a_record(owner, addr):
            return owner + struct.pack(">HHIH", 1, 1, 60, 4) + socket.inet_aton(addr)

        if mode == "plain":
            resp = header(qid, 0, 1) + question + a_record(_dns_name(name), ip)
        elif mode == "cname":
            # alias1.<name> and alias2.<name>; <name> is the pointer 0xC00C to the question.
            body = header(qid, 0, 3) + question
            rd1 = b"\x06alias1\xc0\x0c"
            off1 = len(body) + 2 + 10                  # where rd1 starts in the packet
            body += b"\xc0\x0c" + struct.pack(">HHIH", 5, 1, 60, len(rd1)) + rd1
            rd2 = b"\x06alias2\xc0\x0c"
            off2 = len(body) + 2 + 10
            body += struct.pack(">H", 0xC000 | off1) + struct.pack(">HHIH", 5, 1, 60, len(rd2)) + rd2
            resp = body + a_record(struct.pack(">H", 0xC000 | off2), ip)
        else:
            resp = header(qid, 0, 1) + question + a_record(b"\xc0\x0c", ip)
        if mode == "wrongid":
            wrong = header(qid ^ 0x5555, 0, 1) + question + a_record(b"\xc0\x0c", "192.0.2.1")
            return [(0, wrong), (0.1, resp)]
        if mode == "truncated":
            return [(0, resp[:-7])]
        return [(0, resp)]

    # -- HTTP server
    def _http_handler(self, sock):
        c = _Conn(sock)
        keep = self._http_request(c, sock, 0)
        while keep:
            keep = self._http_request(c, sock, keep)

    def _http_keep(self, sock, name, conn):
        """Answers /keep/<name> on the connection with the number conn (0: not numbered yet).
        Returns the number, or 0 if the connection must be closed."""
        with self._lock:
            if conn and conn <= self._keep_dropped:
                self.keep_log.append((conn, ""))
                return 0
            if not conn:
                self._keep_conns += 1
                conn = self._keep_conns
            if name == "drop":
                self._keep_dropped = self._keep_conns
            self.keep_log.append((conn, name))
        ctype, body = KEEP_FILES[name]
        sock.sendall(("HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %d\r\n\r\n"
                      % (ctype, len(body))).encode("latin-1") + body)
        return conn

    def _http_request(self, c, sock, conn):
        """Serves one request. Returns the number of the connection if it stays open, otherwise 0."""
        head = b""
        while b"\r\n\r\n" not in head:
            if len(head) > 16384:
                sock.sendall(b"HTTP/1.1 431 Request Header Fields Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                raise ValueError("request header section longer than 16384 bytes")
            d = c.recv(4096)
            if not d:
                if conn and not head:
                    return 0
                raise EOFError("end of stream in the request")
            head += d
        hdr_bytes, _, extra_body = head.partition(b"\r\n\r\n")
        lines = hdr_bytes.decode("latin-1").split("\r\n")
        parts = lines[0].split(" ")
        hosthdr = ""
        content_length = 0
        for ln in lines[1:]:
            k, _, v = ln.partition(":")
            kl = k.strip().lower()
            if kl == "host":
                hosthdr = v.strip()
            elif kl == "content-length":
                try:
                    content_length = _int(v.strip(), 0, 1 << 20)
                except ValueError:
                    self._http_simple(sock, 400, "Bad Request", "bad content-length\n")
                    return 0
        if len(parts) != 3 or parts[0] not in ("GET", "POST") or not parts[2].startswith("HTTP/1."):
            self._http_simple(sock, 400, "Bad Request", "bad request line\n")
            return 0
        method, path = parts[0], parts[1]
        if method == "GET" and path.startswith("/keep/") and path[6:] in KEEP_FILES:
            c.buf = extra_body
            return self._http_keep(sock, path[6:], conn)
        req_body = b""
        if method == "POST":
            buf = bytearray(extra_body[:content_length])
            while len(buf) < content_length:
                d = c.recv(min(65536, content_length - len(buf)))
                if not d:
                    break
                buf += d
            req_body = bytes(buf)
        status = self._http_route(sock, path, hosthdr, method, req_body)
        with self._lock:
            self.http_log.append((path, status))
            del self.http_log[:-1000]
        return 0

    def _http_simple(self, sock, code, reason, text, extra=""):
        body = text.encode("latin-1")
        sock.sendall(("HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n%sConnection: close\r\n\r\n"
                      % (code, reason, len(body), extra)).encode("latin-1") + body)

    def _send_pattern(self, sock, seed, pos, n, piece=262144):
        for p in pattern_pieces(seed, pos, n, piece):
            sock.sendall(p)

    def _http_route(self, sock, path, hosthdr, method="GET", req_body=b""):
        p = path.split("?", 1)[0].strip("/").split("/")
        head = lambda extra: sock.sendall(("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n%s"
                                           "Connection: close\r\n\r\n" % extra).encode("latin-1"))
        try:
            if method == "POST":
                if p == ["html", "post-echo"]:
                    escaped = html.escape(req_body.decode("utf-8", errors="replace"), quote=True)
                    body = ("<!DOCTYPE html><html><head><title>POST Echo</title></head><body>"
                            "<h1>POST Echo</h1><p>body: %s</p></body></html>\n" % escaped).encode("utf-8")
                    sock.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                                 b"Content-Length: %d\r\nConnection: close\r\n\r\n" % len(body) + body)
                    return 200
                self._http_simple(sock, 405, "Method Not Allowed", "method not allowed\n")
                return 405
            if p[0] == "data" and len(p) == 3:
                seed, n = _int(p[1], 0, 1 << 32), _int(p[2], 0, MAX_BODY)
                head("Content-Length: %d\r\n" % n)
                self._send_pattern(sock, seed, 0, n)
                return 200
            if p[0] == "chunked" and len(p) == 3:
                seed, n = _int(p[1], 0, 1 << 32), _int(p[2], 0, MAX_BODY)
                head("Transfer-Encoding: chunked\r\n")
                pos = 0
                for i, k in enumerate(_chunk_sizes(seed, n)):
                    sock.sendall(_chunk_header(i, k) + pattern(seed, pos, k) + b"\r\n")
                    pos += k
                sock.sendall(b"0\r\nX-Trailer: yes\r\n\r\n")
                return 200
            if p[0] == "close" and len(p) == 3:
                seed, n = _int(p[1], 0, 1 << 32), _int(p[2], 0, MAX_BODY)
                head("")
                self._send_pattern(sock, seed, 0, n)
                sock.shutdown(socket.SHUT_WR)
                return 200
            if p[0] == "html" and len(p) == 2 and p[1] in HTML_PAGES:
                body = HTML_PAGES[p[1]].encode("utf-8")
                if p[1] == "page2":
                    sock.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                                 b"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n")
                    for pos in range(0, len(body), 50):
                        piece = body[pos:pos + 50]
                        sock.sendall(b"%x\r\n" % len(piece) + piece + b"\r\n")
                    sock.sendall(b"0\r\n\r\n")
                else:
                    sock.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                                 b"Content-Length: %d\r\nConnection: close\r\n\r\n" % len(body) + body)
                return 200
            if p[0] == "limit" and len(p) == 2:
                if p[1] != "page":
                    self._http_simple(sock, 429, "Too Many Requests", "limit\n", "Retry-After: 60\r\n")
                    return 429
                body = (b"<html><head><title>Limited</title></head><body>" +
                        b"".join(b'<img src="%d.png">' % i for i in range(8)) + b"</body></html>")
                sock.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: %d\r\n"
                             b"Connection: close\r\n\r\n" % len(body) + body)
                return 200
            if p[0] == "text" and len(p) == 2:
                body = text_body(_int(p[1], 0, 1 << 26))
                sock.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n"
                             b"Connection: close\r\n\r\n" % len(body) + body)
                return 200
            if p[0] == "slow" and len(p) == 4:
                seed, n, ms = _int(p[1], 0, 1 << 32), _int(p[2], 0, 1 << 30), _int(p[3], 0, 60000)
                head("Content-Length: %d\r\n" % n)
                for pos in range(0, n, 1024):
                    sock.sendall(pattern(seed, pos, min(1024, n - pos)))
                    if self._stop.wait(ms / 1000.0):
                        break
                return 200
            if p[0] in ("stall", "truncated") and len(p) == (4 if p[0] == "stall" else 3):
                seed, n = _int(p[1], 0, 1 << 32), _int(p[2], 0, MAX_BODY)
                head("Content-Length: %d\r\n" % n)
                self._send_pattern(sock, seed, 0, n // 2)
                if p[0] == "stall":
                    self._stop.wait(_int(p[3], 0, 3600))
                return 200
            if p[0] == "chunked-truncated" and len(p) == 3:
                seed, n = _int(p[1], 0, 1 << 32), _int(p[2], 0, MAX_BODY)
                head("Transfer-Encoding: chunked\r\n")
                pos = 0
                for i, k in enumerate(_chunk_sizes(seed, n)):
                    if pos >= n // 2:
                        break
                    sock.sendall(_chunk_header(i, k) + pattern(seed, pos, k) + b"\r\n")
                    pos += k
                return 200
            if p[0] in ("redirect", "redirect-abs") and len(p) >= 4:
                code, k = _int(p[1], 300, 399), _int(p[2], 1, 100)
                if code not in REDIRECT_CODES:
                    raise ValueError("redirect code %d" % code)
                rest = "/".join(p[3:])
                target = "/%s/%d/%d/%s" % (p[0], code, k - 1, rest) if k > 1 else "/" + rest
                if p[0] == "redirect-abs":
                    target = "http://%s%s" % (hosthdr, target)
                self._http_simple(sock, code, "Redirect", "moved\n", "Location: %s\r\n" % target)
                return code
            if p == ["loop"]:
                self._http_simple(sock, 302, "Found", "loop\n", "Location: /loop\r\n")
                return 302
            if p == ["redirect-https"]:
                self._http_simple(sock, 302, "Found", "tls\n", "Location: https://%s/data/1/10\r\n" % hosthdr)
                return 302
            if p == ["redirect-https-ok"]:
                rhost = "127.0.0.1" if hosthdr.split(":", 1)[0] == "127.0.0.1" else "10.0.2.2"
                self._http_simple(sock, 302, "Found", "tls\n",
                                  "Location: https://%s:%d/html/page2\r\n" % (rhost, self.https_port))
                return 302
            if p == ["img", "dot.png"]:
                sock.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: image/png\r\n"
                             b"Content-Length: %d\r\nConnection: close\r\n\r\n" % len(_DOT_PNG) + _DOT_PNG)
                return 200
            if p[0] == "gzip" and len(p) >= 2:
                sub = p[1:]
                if sub[0] == "html" and len(sub) == 2 and sub[1] in HTML_PAGES:
                    raw = HTML_PAGES[sub[1]].encode("utf-8")
                    ctype = "text/html; charset=utf-8"
                elif sub[0] == "text" and len(sub) == 2:
                    raw = text_body(_int(sub[1], 0, 1 << 26))
                    ctype = "text/html; charset=utf-8"
                elif sub[0] == "data" and len(sub) == 3:
                    raw = pattern(_int(sub[1], 0, 1 << 32), 0, _int(sub[2], 0, 1 << 26))
                    ctype = "application/octet-stream"
                else:
                    self._http_simple(sock, 404, "Not Found", "no such path\n")
                    return 404
                body = gzip.compress(raw, mtime=0)
                sock.sendall(("HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Encoding: gzip\r\n"
                              "Content-Length: %d\r\nConnection: close\r\n\r\n"
                              % (ctype, len(body))).encode("latin-1") + body)
                return 200
            if p[0] == "status" and len(p) == 2:
                code = _int(p[1], 200, 599)
                if code in (204, 304):
                    raise ValueError("status %d has no body" % code)
                self._http_simple(sock, code, "Test Status", "status %d\n" % code)
                return code
            if p == ["endless-headers"]:
                sock.sendall(b"HTTP/1.1 200 OK\r\n")
                line = b"X-Filler: " + b"f" * 60 + b"\r\n"
                block = line * 64
                sent = 0
                while sent < (64 << 20) and not self._stop.is_set():
                    sock.sendall(block)
                    sent += len(block)
                return 200
            if p[0] == "huge-header" and len(p) == 2:
                n = _int(p[1], 1, 64 << 20)
                sock.sendall(b"HTTP/1.1 200 OK\r\nX-Huge: ")
                for i in range(0, n, 65536):
                    sock.sendall(b"h" * min(65536, n - i))
                sock.sendall(b"\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok")
                return 200
            if p[0] == "bad" and len(p) == 2 and p[1] in BAD_KINDS:
                sock.sendall(self._bad(p[1]))
                return 0
        except ValueError as e:
            self._http_simple(sock, 400, "Bad Request", "%s\n" % e)
            return 400
        self._http_simple(sock, 404, "Not Found", "no such path\n")
        return 404

    @staticmethod
    def _bad(kind):
        ok = b"HTTP/1.1 200 OK\r\nConnection: close\r\n"
        return {
            "status-garbage": b"HTTX/1.1 200 OK\r\nContent-Length: 4\r\n\r\nbody",
            "status-short": b"HTTP/1.1 2\r\nContent-Length: 4\r\n\r\nbody",
            "cl-negative": ok + b"Content-Length: -5\r\n\r\nbody",
            "cl-overflow": ok + b"Content-Length: 99999999999999999999999\r\n\r\nbody",
            "cl-conflict": ok + b"Content-Length: 4\r\nContent-Length: 5\r\n\r\nbody!",
            "cl-garbage": ok + b"Content-Length: 4x\r\n\r\nbody",
            "chunk-overflow": ok + b"Transfer-Encoding: chunked\r\n\r\n10000000000000004\r\nbody\r\n0\r\n\r\n",
            "chunk-garbage": ok + b"Transfer-Encoding: chunked\r\n\r\nxyz\r\nbody\r\n0\r\n\r\n",
            "chunk-noterm": ok + b"Transfer-Encoding: chunked\r\n\r\n4\r\nbodyXX0\r\n\r\n",
            "te-unknown": ok + b"Transfer-Encoding: gzip\r\n\r\nbody",
            "eof-in-headers": b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n",
            "empty": b"",
            "nul-in-header": ok + b"Content-Length: 4\r\nX-Bad: a\0b\r\n\r\nbody",
        }[kind]


def http_expected(path):
    """(length, sha256 hex) of the body httpget must receive for `path`, following redirects."""
    p = path.split("?", 1)[0].strip("/").split("/")
    if p[0] in ("redirect", "redirect-abs") and len(p) >= 4:
        return http_expected("/" + "/".join(p[3:]))
    if p[0] in ("data", "chunked", "close") and len(p) == 3:
        seed, n = int(p[1]), int(p[2])
        return n, pattern_sha256(seed, n)
    if p[0] == "slow" and len(p) == 4:
        seed, n = int(p[1]), int(p[2])
        return n, pattern_sha256(seed, n)
    if p[0] == "text" and len(p) == 2:
        b = text_body(int(p[1]))
        return len(b), hashlib.sha256(b).hexdigest()
    raise ValueError("no complete body is defined for %s" % path)


# ----------------------------------------------------------------- drive_serve

def _recv_exact(s, n):
    out = bytearray()
    while len(out) < n:
        d = s.recv(min(262144, n - len(out)))
        if not d:
            raise EOFError("end of stream after %d of %d bytes" % (len(out), n))
        out += d
    return bytes(out)


def _recv_status(s):
    line = b""
    while not line.endswith(b"\n"):
        d = s.recv(1)
        if not d:
            raise EOFError("end of stream before the status line (got %r)" % line)
        line += d
        if len(line) > 100:
            raise ValueError("status line longer than 100 bytes")
    return line.strip().decode("latin-1")


def _send_thread(s, seed, pos, n, errs):
    def run():
        try:
            for piece in pattern_pieces(seed, pos, n, 65536):
                s.sendall(piece)
        except Exception as e:
            errs.append("send: %s: %s" % (type(e).__name__, e))
    t = threading.Thread(target=run, daemon=True)
    t.start()
    return t


def _check_recv(s, seed, pos, n, what):
    got = 0
    while got < n:
        d = s.recv(min(262144, n - got))
        if not d:
            raise EOFError("%s: end of stream after %d of %d bytes" % (what, got, n))
        i = pattern_mismatch(d, seed, pos + got)
        if i >= 0:
            raise ValueError("%s: wrong byte at offset %d" % (what, got + i))
        got += len(d)


def drive_serve(host, port, n=3, size=1 << 20, udp_port=None, timeout=120.0):
    """Client side of "nettest serve <port> [n]". Returns (True, summary) or (False, reason).

    host:port is the guest's forwarded TCP port (QEMU: -nic user,hostfwd=tcp:127.0.0.1:<port>-:<guest port>,
    hostfwd=udp:127.0.0.1:<udp_port>-:<guest port>); udp_port defaults to port. Connection 1 (ECHO of
    `size` bytes) stays open while connection 2 (BULK, `size` bytes each way) runs, so the guest must
    serve two connections at the same time; connections 3..n alternate ECHO and BULK."""
    deadline = time.monotonic() + timeout
    socks = []

    def left():
        t = deadline - time.monotonic()
        if t <= 0:
            raise TimeoutError("drive_serve: time limit of %.0f s reached" % timeout)
        return t

    def opened():
        # QEMU accepts the host-side connection before the guest does; a guest that is not
        # listening yet shows up as an immediate end of stream or reset: try again.
        last = None
        while True:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.settimeout(min(30.0, left()))
            try:
                s.connect((host, port))
                if _recv_exact(s, 14) == b"NETTEST SERVE\n":
                    s.settimeout(max(1.0, min(120.0, left())))
                    socks.append(s)
                    return s
                last = "wrong greeting"
            except (OSError, EOFError) as e:
                last = "%s: %s" % (type(e).__name__, e)
            s.close()
            if deadline - time.monotonic() < 1:
                raise TimeoutError("no greeting from %s:%d (%s)" % (host, port, last))
            time.sleep(0.5)

    def echo(s, seed, pos, k):
        errs = []
        t = _send_thread(s, seed, pos, k, errs)
        _check_recv(s, seed, pos, k, "echo")
        t.join(left())
        if errs:
            raise IOError(errs[0])

    def bulk(seed):
        s = opened()
        s.sendall(b"BULK %d %d %d\n" % (seed, size, size))
        errs = []
        t = _send_thread(s, seed, 0, size, errs)
        _check_recv(s, seed + 1, 0, size, "bulk download")
        t.join(left())
        if errs:
            raise IOError(errs[0])
        st = _recv_status(s)
        if st != "OK":
            raise ValueError("bulk status %r" % st)
        s.close()

    try:
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        socks.append(u)
        msg = b"NETTEST UDP " + pattern(77, 0, 1000)
        u.settimeout(1.0)
        while True:
            u.sendto(msg, (host, udp_port or port))
            try:
                d, _ = u.recvfrom(4096)
                if d == msg:
                    break
            except (socket.timeout, TimeoutError, ConnectionResetError):
                pass
            left()
        half = size // 2
        c1 = opened()
        c1.sendall(b"ECHO 11 %d\n" % size)
        echo(c1, 11, 0, half)
        conns = 1
        if n >= 2:
            bulk(12)
            conns += 1
        echo(c1, 11, half, size - half)
        st = _recv_status(c1)
        if st != "OK":
            raise ValueError("echo status %r" % st)
        c1.close()
        for i in range(conns, n):
            if i % 2 == 0:
                s = opened()
                s.sendall(b"ECHO %d %d\n" % (20 + i, size))
                echo(s, 20 + i, 0, size)
                st = _recv_status(s)
                if st != "OK":
                    raise ValueError("echo status %r" % st)
                s.close()
            else:
                bulk(20 + i)
        return True, "%d connections (2 at the same time), %d bytes each way, 1 udp exchange" % (n, size)
    except Exception as e:
        return False, "%s: %s" % (type(e).__name__, e)
    finally:
        for s in socks:
            try:
                s.close()
            except OSError:
                pass


# ----------------------------------------------------------------- self-test

def _http_get(port, path, limit=1 << 22):
    """Raw GET; returns (status line, header bytes, body bytes read until close or limit)."""
    s = socket.create_connection((LOCAL, port), timeout=10)
    s.sendall(("GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nConnection: close\r\n\r\n" % (path, port)).encode())
    data = b""
    try:
        while len(data) < limit:
            d = s.recv(65536)
            if not d:
                break
            data += d
    except ConnectionResetError:
        pass
    s.close()
    head, _, body = data.partition(b"\r\n\r\n")
    return head.split(b"\r\n", 1)[0].decode("latin-1"), head, body


def _dechunk(body):
    out = b""
    while True:
        line, _, body = body.partition(b"\r\n")
        k = int(line.split(b";")[0], 16)
        if k == 0:
            return out, body
        out += body[:k]
        if body[k:k + 2] != b"\r\n":
            raise ValueError("chunk not followed by CRLF")
        body = body[k + 2:]


def _fake_guest(port, n, results):
    """Python stand-in for "nettest serve" used by the self-test of drive_serve()."""
    l = socket.socket()
    l.bind((LOCAL, port))
    l.listen(8)
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.bind((LOCAL, port))
    u.settimeout(10)
    active = [0, 0]
    lock = threading.Lock()

    def conn(s):
        with lock:
            active[0] += 1
            active[1] = max(active[1], active[0])
        s.sendall(b"NETTEST SERVE\n")
        c = _Conn(s)
        w = c.readline().split()
        if w[0] == "ECHO":
            seed, k = int(w[1]), int(w[2])
            got = 0
            while got < k:
                d = c.recv(min(65536, k - got))
                if pattern_mismatch(d, seed, got) >= 0:
                    results.append("echo mismatch")
                s.sendall(d)
                got += len(d)
        else:
            seed, down, up = int(w[1]), int(w[2]), int(w[3])
            t = _send_thread(s, seed + 1, 0, down, results)
            got = 0
            while got < up:
                d = c.recv(min(65536, up - got))
                if not d or pattern_mismatch(d, seed, got) >= 0:
                    results.append("bulk mismatch")
                    break
                got += len(d)
            t.join()
        s.sendall(b"OK\n")
        s.shutdown(socket.SHUT_WR)
        s.recv(1)
        s.close()
        with lock:
            active[0] -= 1

    d, a = u.recvfrom(4096)
    u.sendto(d, a)
    ts = []
    for _ in range(n):
        s, _ = l.accept()
        t = threading.Thread(target=conn, args=(s,), daemon=True)
        t.start()
        ts.append(t)
    for t in ts:
        t.join(30)
    results.append("max_active=%d" % active[1])
    l.close()
    u.close()


def selftest(verbose=False):
    checks = []

    def check(cond, what):
        checks.append(what)
        if not cond:
            raise AssertionError(what)
        if verbose:
            print("ok   " + what, flush=True)

    t0 = time.time()
    base_threads = set(threading.enumerate())
    h = NetHost(dns_records={"petra-test.example": "10.0.2.2", "cname.example": "10.9.8.7",
                             "plain.example": "10.1.1.1", "wrongid.example": "10.2.2.2",
                             "trunc.example": "10.3.3.3", "tc.example": "10.4.4.4",
                             "silent.example": "10.5.5.5", "fail.example": "10.6.6.6"},
                dns_modes={"cname.example": "cname", "plain.example": "plain", "wrongid.example": "wrongid",
                           "trunc.example": "truncated", "tc.example": "tc", "silent.example": "silent",
                           "fail.example": "servfail"},
                verbose=verbose, idle_timeout=10)
    h.start()
    try:
        def tcp(cmd):
            s = socket.create_connection((LOCAL, h.tcp_port), timeout=10)
            s.sendall(cmd)
            return s

        def readall(s):
            out = b""
            while True:
                d = s.recv(65536)
                if not d:
                    return out
                out += d

        # pattern
        check(len(pattern_table()) == 2 * PAT_P, "pattern table size")
        check(pattern(3, PAT_P - 5, 20) == pattern(3, PAT_P - 5, 10) + pattern(3, PAT_P + 5, 10), "pattern wraps")
        check(pattern_sha256(5, 3000000) == hashlib.sha256(pattern(5, 0, 3000000)).hexdigest(), "pattern_sha256")

        # TCP command server
        s = tcp(b"PORTS\n")
        check(readall(s) == b"PORTS %d %d\n" % (h.udp_port, h.closed_port), "tcp PORTS")
        s.close()
        s = tcp(b"ECHO\nhello")
        check(_recv_exact(s, 5) == b"hello", "tcp ECHO data sent with the command line")
        s.sendall(b"x" * 100000)
        check(_recv_exact(s, 100000) == b"x" * 100000, "tcp ECHO 100000 bytes")
        s.shutdown(socket.SHUT_WR)
        check(readall(s) == b"", "tcp ECHO end of stream")
        s.close()
        s = tcp(b"DOWN 9 3000000\n")
        check(readall(s) == pattern(9, 0, 3000000), "tcp DOWN 3000000 bytes")
        s.close()
        s = tcp(b"UP 4 2000000\n" + pattern(4, 0, 2000000))
        check(readall(s) == b"OK 2000000\n", "tcp UP 2000000 bytes")
        s.close()
        bad = bytearray(pattern(4, 0, 5000))
        bad[1234] ^= 1
        s = tcp(b"UP 4 5000\n" + bytes(bad))
        check(readall(s) == b"BAD 1234\n", "tcp UP reports the offset of a wrong byte")
        s.close()
        check(len(h.errors) == 1, "server records the wrong byte in errors")
        h.errors.clear()
        s = tcp(b"ABORT 2 100000\n")
        try:
            readall(s)
            reset = False
        except ConnectionResetError:
            reset = True
        check(reset, "tcp ABORT resets the connection")
        s.close()
        s = tcp(b"DELAY 300\n")
        t = time.time()
        check(readall(s) == b"LATE\n" and time.time() - t >= 0.25, "tcp DELAY 300")
        s.close()
        s = tcp(b"STALL 6 500\n")
        s.setblocking(False)
        sent = 0
        while True:
            try:
                sent += s.send(pattern(6, sent, 65536))
            except BlockingIOError:
                break
            if sent > 512 << 20:
                break
        check(sent < 512 << 20, "tcp STALL: client send buffer fills (%d bytes)" % sent)
        s.setblocking(True)
        s.settimeout(30)
        s.sendall(pattern(6, sent, 100000))
        sent += 100000
        s.shutdown(socket.SHUT_WR)
        check(readall(s) == b"OK %d\n" % sent, "tcp STALL then reads everything")
        s.close()
        # misbehaving clients
        s = tcp(b"NONSENSE 1 2\n")
        check(readall(s).startswith(b"ERR"), "tcp unknown command answered with ERR")
        s.close()
        s = tcp(b"Z" * 5000)
        try:
            readall(s)
        except ConnectionResetError:
            pass
        s.close()
        s = tcp(b"UP 1 100000\n" + pattern(1, 0, 10))
        s.close()
        s = socket.create_connection((LOCAL, h.tcp_port), timeout=10)
        s.close()
        s = tcp(b"DOWN 1 99999999999999999999\n")
        readall(s)
        s.close()
        s = tcp(b"ECHO\n")
        s.sendall(b"still alive")
        check(_recv_exact(s, 11) == b"still alive", "tcp server works after misbehaving clients")
        s.close()
        c = socket.socket()
        check(c.connect_ex((LOCAL, h.closed_port)) != 0, "closed_port refuses connections")
        c.close()

        # UDP
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        u.settimeout(5)
        for n in (5, 1400, 8000, 60000):
            d = b"E" + pattern(n, 0, n - 1)
            u.sendto(d, (LOCAL, h.udp_port))
            check(u.recvfrom(65535)[0] == d, "udp E echo of %d bytes" % n)
            d = b"R" + pattern(n, 0, n - 1)
            u.sendto(d, (LOCAL, h.udp_port))
            check(u.recvfrom(65535)[0] == b"R" + d[1:5] + b"%d %08x" % (n, zlib.crc32(d)), "udp R report of %d bytes" % n)
        u.sendto(b"?junk", (LOCAL, h.udp_port))
        u.close()
        g = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        g.sendto(b"Egone", (LOCAL, h.udp_port))
        g.close()                                   # the reply hits a closed port
        time.sleep(0.1)
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        u.settimeout(5)
        u.sendto(b"Eafter", (LOCAL, h.udp_port))
        check(u.recvfrom(100)[0] == b"Eafter", "udp server works after a reply to a closed port")
        u.close()

        # HTTP
        for path in ("/data/3/0", "/data/3/1", "/data/3/1048573", "/data/3/3000000", "/text/5000",
                     "/redirect/302/3/data/2/777", "/redirect-abs/308/2/text/100", "/slow/3/5000/5"):
            st, head, body = _http_get(h.http_port, path)
            if path.startswith("/redirect"):
                check(st.startswith("HTTP/1.1 30") and b"Location: " in head, "http %s redirects" % path)
                continue
            n, sha = http_expected(path)
            check(st == "HTTP/1.1 200 OK" and len(body) == n and hashlib.sha256(body).hexdigest() == sha,
                  "http %s body and http_expected()" % path)
        st, head, body = _http_get(h.http_port, "/redirect-abs/308/2/text/100")
        check(b"Location: http://127.0.0.1:%d/redirect-abs/308/1/text/100" % h.http_port in head,
              "http absolute Location from the Host header")
        st, head, body = _http_get(h.http_port, "/redirect/301/1/data/1/5")
        check(b"Location: /data/1/5\r\n" in head, "http last redirect points to the target")
        for path in ("/chunked/7/0", "/chunked/7/1", "/chunked/7/300000"):
            st, head, body = _http_get(h.http_port, path)
            data, trailer = _dechunk(body)
            n, sha = http_expected(path)
            check(b"Transfer-Encoding: chunked" in head and len(data) == n and hashlib.sha256(data).hexdigest() == sha
                  and trailer == b"X-Trailer: yes\r\n\r\n", "http %s" % path)
        st, head, body = _http_get(h.http_port, "/close/8/200000")
        check(b"Content-Length" not in head and body == pattern(8, 0, 200000), "http /close/8/200000")
        st, head, body = _http_get(h.http_port, "/truncated/8/200000")
        check(b"Content-Length: 200000" in head and len(body) == 100000, "http /truncated sends half")
        st, head, body = _http_get(h.http_port, "/chunked-truncated/8/300000")
        check(not body.endswith(b"0\r\n\r\n") and len(body) > 100000, "http /chunked-truncated")
        t = time.time()
        st, head, body = _http_get(h.http_port, "/stall/8/2000/1")
        check(len(body) == 1000 and time.time() - t >= 0.9, "http /stall sends half and waits")
        st, head, body = _http_get(h.http_port, "/loop")
        check(st.startswith("HTTP/1.1 302") and b"Location: /loop" in head, "http /loop")
        st, head, body = _http_get(h.http_port, "/redirect-https")
        check(b"Location: https://" in head, "http /redirect-https")
        for code in (400, 403, 404, 410, 500, 503):
            st, head, body = _http_get(h.http_port, "/status/%d" % code)
            check(st.startswith("HTTP/1.1 %d" % code), "http /status/%d" % code)
        st, head, body = _http_get(h.http_port, "/no/such/path")
        check(st.startswith("HTTP/1.1 404"), "http unknown path 404")
        st, head, body = _http_get(h.http_port, "/endless-headers", limit=1 << 20)
        check(st == "HTTP/1.1 200 OK" and len(head) >= 1 << 20, "http /endless-headers (client stops after 1 MB)")
        st, head, body = _http_get(h.http_port, "/huge-header/200000")
        check(len(head) > 200000 and body == b"ok", "http /huge-header/200000")
        for kind in BAD_KINDS:
            _http_get(h.http_port, "/bad/" + kind)
        s = socket.create_connection((LOCAL, h.http_port), timeout=10)
        s.sendall(b"GET /" + b"a" * 20000)
        try:
            readall(s)
        except ConnectionResetError:
            pass
        s.close()
        st, head, body = _http_get(h.http_port, "/data/1/10")
        check(body == pattern(1, 0, 10), "http server works after malformed requests")

        # DNS
        def dns(name, qtype=1, qid=0x4321, wait=2.0, count=1):
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.settimeout(wait)
            s.sendto(dns_query(name, qtype, qid), (LOCAL, h.dns_port))
            out = []
            try:
                for _ in range(count):
                    out.append(s.recvfrom(4096)[0])
            except (socket.timeout, TimeoutError):
                pass
            s.close()
            return out

        r = dns("petra-test.example")
        qid, rcode, fl, ans = dns_parse_response(r[0])
        check(qid == 0x4321 and rcode == 0 and ans == [("petra-test.example", 1, "10.0.2.2")] and r[0][-16:-14] == b"\xc0\x0c",
              "dns A record with a compressed name")
        r = dns("PETRA-TEST.example.")
        check(dns_parse_response(r[0])[3][0][2] == "10.0.2.2", "dns name is case-insensitive")
        r = dns("nosuch.example")
        check(dns_parse_response(r[0])[1] == 3, "dns NXDOMAIN")
        r = dns("petra-test.example", qtype=28)
        check(dns_parse_response(r[0])[1] == 0 and dns_parse_response(r[0])[3] == [], "dns AAAA: no answers")
        r = dns("plain.example")
        check(dns_parse_response(r[0])[3] == [("plain.example", 1, "10.1.1.1")] and b"\xc0" not in r[0][12:], "dns plain")
        r = dns("cname.example")
        ans = dns_parse_response(r[0])[3]
        check(ans == [("cname.example", 5, "alias1.cname.example"), ("alias1.cname.example", 5, "alias2.cname.example"),
                      ("alias2.cname.example", 1, "10.9.8.7")], "dns cname chain")
        r = dns("wrongid.example", count=2)
        check(len(r) == 2 and dns_parse_response(r[0])[0] != 0x4321 and dns_parse_response(r[1])[0] == 0x4321
              and dns_parse_response(r[1])[3][0][2] == "10.2.2.2", "dns wrong ID first, then the right one")
        r = dns("trunc.example")
        try:
            dns_parse_response(r[0])
            trunc = False
        except ValueError:
            trunc = True
        check(trunc, "dns truncated packet does not parse")
        r = dns("tc.example")
        check(dns_parse_response(r[0])[2] & 0x0200 and not dns_parse_response(r[0])[3], "dns TC bit")
        r = dns("fail.example")
        check(dns_parse_response(r[0])[1] == 2, "dns SERVFAIL")
        check(dns("silent.example", wait=0.5) == [], "dns silent")
        js = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        js.sendto(b"\x00\x01garbage", (LOCAL, h.dns_port))
        js.close()
        check(dns_parse_response(dns("petra-test.example")[0])[3][0][2] == "10.0.2.2", "dns works after a malformed query")

        # drive_serve against a Python stand-in for the guest
        tmp = socket.socket()
        tmp.bind((LOCAL, 0))
        gport = tmp.getsockname()[1]
        tmp.close()
        res = []
        g = threading.Thread(target=_fake_guest, args=(gport, 4, res), daemon=True)
        g.start()
        ok, why = drive_serve(LOCAL, gport, 4, size=300000, timeout=30)
        g.join(30)
        check(ok and "max_active=2" in res and len(res) == 1, "drive_serve against a stand-in guest: %s %s" % (why, res))
        ok, why = drive_serve(LOCAL, h.closed_port, 1, timeout=3)
        check(not ok, "drive_serve reports failure without a guest: %s" % why)

        # HTTPS and modern HTTP fixtures
        ca_path = h.ca_pem_path
        cert_dir = os.path.dirname(ca_path)
        check(os.path.isfile(ca_path), "ca.pem generated")
        ctx = ssl.create_default_context(cafile=ca_path)
        with socket.create_connection((LOCAL, h.https_port), timeout=10) as raw:
            with ctx.wrap_socket(raw, server_hostname=LOCAL) as ss:
                check(ss.version() == "TLSv1.3", "https_port negotiates TLSv1.3 (%s)" % ss.version())
                ss.sendall(b"GET /data/1/16 HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")
                resp = readall(ss)
                check(resp.endswith(pattern(1, 0, 16)), "https_port serves /data/1/16")
        with socket.create_connection((LOCAL, h.https12_port), timeout=10) as raw:
            with ctx.wrap_socket(raw, server_hostname=LOCAL) as ss:
                check(ss.version() == "TLSv1.2", "https12_port negotiates TLSv1.2 (%s)" % ss.version())
                ss.sendall(b"GET /html/index HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")
                check(b"Browser test" in readall(ss), "https12_port serves /html/index")
        bad_err = False
        try:
            with socket.create_connection((LOCAL, h.https_badhost_port), timeout=10) as raw:
                with ctx.wrap_socket(raw, server_hostname=LOCAL):
                    pass
        except ssl.SSLCertVerificationError:
            bad_err = True
        check(bad_err, "https_badhost_port fails hostname verification")
        unt_err = False
        try:
            with socket.create_connection((LOCAL, h.https_untrusted_port), timeout=10) as raw:
                with ctx.wrap_socket(raw, server_hostname=LOCAL):
                    pass
        except ssl.SSLCertVerificationError:
            unt_err = True
        check(unt_err, "https_untrusted_port fails CA verification")
        st, head, body = _http_get(h.http_port, "/gzip/html/page2")
        check(st == "HTTP/1.1 200 OK" and b"Content-Encoding: gzip" in head
              and gzip.decompress(body) == HTML_PAGES["page2"].encode("utf-8"), "http /gzip/html/page2")
        st, head, body = _http_get(h.http_port, "/redirect-https-ok")
        check(st.startswith("HTTP/1.1 302") and ("Location: https://127.0.0.1:%d/html/page2" % h.https_port).encode() in head,
              "http /redirect-https-ok")
        st, head, body = _http_get(h.http_port, "/img/dot.png")
        check(st == "HTTP/1.1 200 OK" and b"Content-Type: image/png" in head and body.startswith(b"\x89PNG\r\n\x1a\n"),
              "http /img/dot.png")
        st, head, body = _http_get(h.http_port, "/html/modern")
        check(st == "HTTP/1.1 200 OK" and b"HIDDEN-CSS-TEXT" in body and b"/html/post-echo" in body, "http /html/modern")
        ps = socket.create_connection((LOCAL, h.http_port), timeout=10)
        pbody = b"tok=42&q=hello<world>"
        ps.sendall(("POST /html/post-echo HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nContent-Length: %d\r\n"
                    "Connection: close\r\n\r\n" % (h.http_port, len(pbody))).encode("latin-1") + pbody)
        presp = readall(ps)
        ps.close()
        check(b"HTTP/1.1 200 OK" in presp and b"body: tok=42&amp;q=hello&lt;world&gt;" in presp, "http POST /html/post-echo")
        st, head, body = _http_get(h.http_port, "/limit/0.png")
        check(st.startswith("HTTP/1.1 429") and b"Retry-After: 60" in head, "http /limit/0.png")
        ks = socket.create_connection((LOCAL, h.http_port), timeout=10)
        kr = []
        for name in ("style.css", "drop", "page"):
            ks.sendall(b"GET /keep/%s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n" % name.encode())
            want = KEEP_FILES.get(name)[1]
            got = b""
            while not got.endswith(want):
                d = ks.recv(65536)
                if not d:
                    break
                got += d
            kr.append(got.endswith(want))
        ks.close()
        check(kr == [True, True, False] and h.keep_log == [(1, "style.css"), (1, "drop"), (1, "")],
              "http /keep/: two replies on one connection, then dropped: %s %s" % (kr, h.keep_log))

        check(not h.errors, "no server-side errors: %s" % h.errors)
    finally:
        h.stop()
    check(not os.path.exists(cert_dir), "temp cert directory removed on stop()")
    alive = [t.name for t in threading.enumerate() if t not in base_threads and t.name.startswith("nethost-")]
    check(not alive, "all server threads stopped: %s" % alive)
    print("nethost selftest: %d checks passed in %.1f s" % (len(checks), time.time() - t0))
    return 0


def main():
    ap = argparse.ArgumentParser(description="Host-side servers for the PetraOS network tests.")
    ap.add_argument("--selftest", action="store_true", help="exercise every server from Python")
    ap.add_argument("--verbose", "-v", action="store_true")
    ap.add_argument("--dns", action="append", default=[], metavar="NAME=IP", help="DNS A record")
    ap.add_argument("--dns-mode", action="append", default=[], metavar="NAME=MODE", help="DNS answer mode: " + " ".join(DNS_MODE_NAMES))
    ap.add_argument("--drive-serve", metavar="HOST:PORT", help="play the client of 'nettest serve'")
    ap.add_argument("-n", type=int, default=3, help="connections for --drive-serve")
    ap.add_argument("--size", type=int, default=1 << 20, help="bytes per direction for --drive-serve")
    ap.add_argument("--udp-port", type=int, help="UDP port for --drive-serve (default: the TCP port)")
    ap.add_argument("--timeout", type=float, default=120.0, help="time limit for --drive-serve in s")
    ap.add_argument("--expect", metavar="PATH", help="print the length and SHA-256 of an HTTP path's body")
    a = ap.parse_args()
    if a.selftest:
        return selftest(a.verbose)
    if a.expect:
        try:
            n, sha = http_expected(a.expect)
        except ValueError as e:
            print("nethost: %s" % e)
            return 2
        print("%d %s" % (n, sha))
        return 0
    if a.drive_serve:
        host, _, port = a.drive_serve.rpartition(":")
        ok, why = drive_serve(host, int(port), a.n, a.size, a.udp_port, a.timeout)
        print("drive_serve: %s: %s" % ("PASS" if ok else "FAIL", why))
        return 0 if ok else 1
    recs = dict(x.split("=", 1) for x in a.dns)
    modes = dict(x.split("=", 1) for x in a.dns_mode)
    for m in modes.values():
        if m not in DNS_MODE_NAMES:
            ap.error("unknown DNS mode %r" % m)
    h = NetHost(dns_records=recs, dns_modes=modes, verbose=a.verbose).start()
    print("nethost: tcp %d  udp %d  http %d  dns %d  closed %d  (all on %s)"
          % (h.tcp_port, h.udp_port, h.http_port, h.dns_port, h.closed_port, LOCAL))
    print("  https %d  https12 %d  badhost %d  untrusted %d  ca %s"
          % (h.https_port, h.https12_port, h.https_badhost_port, h.https_untrusted_port, h.ca_pem_path))
    print("  nettest host 127.0.0.1 %d          (guest: nettest host 10.0.2.2 %d)" % (h.tcp_port, h.tcp_port))
    print("  httpget http://127.0.0.1:%d/data/1/1000000" % h.http_port)
    print("HTTP paths:\n" + HTTP_PATHS + "DNS modes:\n" + DNS_MODES, flush=True)
    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        pass
    h.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
