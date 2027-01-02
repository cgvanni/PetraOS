"""Host-side client for PetraOS Dev Mode (kernel/core/dev.h, kernel/core/dev.c).

Used by tools/petra.py (petra ping, push, pull, exec, screen, wm, input) and by
the QEMU test suite (tests/suite/). Uses only the Python standard library.
"""
import hashlib
import hmac
import json
import os
import select
import socket
import struct
import sys
import time

DEV_DEFAULT_PORT = 7777
DEV_PROTO_VER = 1
DEV_MAGIC = 0x56454450  # "PDEV" little-endian
DEV_MAX_FRAME = 32768
HDR_FMT = "<IHHII"
HDR_SIZE = 16

OP_CHALLENGE = 0x01
OP_AUTH = 0x02
OP_OK = 0x03
OP_ERR = 0x04
OP_DATA = 0x05

OP_PING = 0x10
OP_PUT_BEGIN = 0x11
OP_PUT_END = 0x12
OP_GET = 0x13

OP_EXEC = 0x20
OP_ABORT = 0x21
OP_OUTPUT = 0x22
OP_EXEC_DONE = 0x23

OP_SCREEN = 0x30
OP_WM = 0x31
OP_INPUT = 0x32

OP_RELOAD = 0x40

RELOAD_KEEP_DEV = 0x01
RELOAD_OVERLAY_BOOT = 0x02

IN_MOUSE_MOVE = 1
IN_MOUSE_CLICK = 2
IN_MOUSE_BTN = 3
IN_MOUSE_WHEEL = 4
IN_KEY = 5
IN_TEXT = 6

KEY_ACTION_UP = 0
KEY_ACTION_DOWN = 1
KEY_ACTION_TAP = 2

MOD_SHIFT = 1
MOD_CTRL = 2
MOD_ALT = 4
MOD_WIN = 8

VK_NAMES = {
    "backspace": (0x08, 0x08), "bs": (0x08, 0x08),
    "tab": (0x09, 0x09),
    "enter": (0x0D, 0x0D), "return": (0x0D, 0x0D),
    "esc": (0x1B, 0x1B), "escape": (0x1B, 0x1B),
    "space": (0x20, 0x20),
    "pgup": (0x21, 0), "pageup": (0x21, 0),
    "pgdn": (0x22, 0), "pagedown": (0x22, 0),
    "end": (0x23, 0), "home": (0x24, 0),
    "left": (0x25, 0), "up": (0x26, 0), "right": (0x27, 0), "down": (0x28, 0),
    "insert": (0x2D, 0), "ins": (0x2D, 0),
    "delete": (0x2E, 0), "del": (0x2E, 0),
    "super": (0x5B, 0), "win": (0x5B, 0),
    "f1": (0x70, 0), "f2": (0x71, 0), "f3": (0x72, 0), "f4": (0x73, 0),
    "f5": (0x74, 0), "f6": (0x75, 0), "f7": (0x76, 0), "f8": (0x77, 0),
    "f9": (0x78, 0), "f10": (0x79, 0), "f11": (0x7A, 0), "f12": (0x7B, 0),
}


class DevError(Exception):
    pass


def parse_key_combo(spec):
    """Parse a key spec like 'enter', 'ctrl+c', 'alt+f4', 'super+enter' -> (vk, ch, mods)."""
    parts = [p.strip().lower() for p in spec.split("+") if p.strip()]
    if not parts:
        raise DevError("empty key specification")
    mods = 0
    for m in parts[:-1]:
        if m in ("ctrl", "control"):
            mods |= MOD_CTRL
        elif m == "shift":
            mods |= MOD_SHIFT
        elif m == "alt":
            mods |= MOD_ALT
        elif m in ("win", "super", "meta"):
            mods |= MOD_WIN
        else:
            raise DevError("unknown modifier: %s" % m)
    key = parts[-1]
    if key in VK_NAMES:
        vk, ch = VK_NAMES[key]
        return vk, ch, mods
    if len(key) == 1:
        c = ord(key)
        if ord("a") <= c <= ord("z"):
            ch = c - 32 if (mods & MOD_SHIFT) else c
            return ord(key.upper()), ch, mods
        if ord("0") <= c <= ord("9"):
            return c, c, mods
    if key.startswith("0x"):
        vk = int(key, 16)
        if 1 <= vk <= 255:
            return vk, 0, mods
    raise DevError("unknown key: %s" % key)


class DevClient:
    def __init__(self, host, port=DEV_DEFAULT_PORT, key="", timeout=15.0):
        self.host = host
        self.port = int(port)
        self.key = key.encode("utf-8") if isinstance(key, str) else bytes(key)
        self.timeout = float(timeout)
        self.sock = None
        self._seq = 0

    def __enter__(self):
        self.connect()
        return self

    def __exit__(self, exc_type, exc, tb):
        self.close()

    def connect(self):
        s = socket.create_connection((self.host, self.port), timeout=self.timeout)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.settimeout(self.timeout)
        self.sock = s
        try:
            op, flags, _seq, payload = self._recv_frame()
            if op != OP_CHALLENGE or len(payload) != 16:
                raise DevError("unexpected handshake frame (op=%d, len=%d)" % (op, len(payload)))
            if flags != DEV_PROTO_VER:
                raise DevError("protocol version mismatch: server=%d client=%d" % (flags, DEV_PROTO_VER))
            mac = hmac.new(self.key, payload, hashlib.sha256).digest()
            seq = self._send_frame(OP_AUTH, mac)
            op, _fl, _rseq, resp = self._recv_frame()
            if op == OP_ERR:
                raise DevError(resp.decode("utf-8", "replace"))
            if op != OP_OK:
                raise DevError("authentication failed (op=%d)" % op)
            _ = seq
        except Exception:
            self.close()
            raise

    def close(self):
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None

    def _recv_exact(self, n):
        buf = bytearray()
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise DevError("connection closed by peer")
            buf.extend(chunk)
        return bytes(buf)

    def _send_frame(self, op, payload=b"", flags=0, seq=None):
        if len(payload) > DEV_MAX_FRAME:
            raise DevError("payload exceeds frame limit (%d > %d)" % (len(payload), DEV_MAX_FRAME))
        if seq is None:
            self._seq += 1
            seq = self._seq
        hdr = struct.pack(HDR_FMT, DEV_MAGIC, op, flags, seq, len(payload))
        self.sock.sendall(hdr + payload)
        return seq

    def _recv_frame(self):
        hdr = self._recv_exact(HDR_SIZE)
        magic, op, flags, seq, length = struct.unpack(HDR_FMT, hdr)
        if magic != DEV_MAGIC:
            raise DevError("bad frame magic 0x%08X" % magic)
        if length > DEV_MAX_FRAME:
            raise DevError("frame length %d exceeds limit %d" % (length, DEV_MAX_FRAME))
        payload = self._recv_exact(length) if length else b""
        return op, flags, seq, payload

    def _expect_ok(self):
        op, flags, seq, payload = self._recv_frame()
        if op == OP_ERR:
            raise DevError(payload.decode("utf-8", "replace"))
        if op != OP_OK:
            raise DevError("expected OK, got op=0x%02X" % op)
        return flags, seq, payload

    def ping(self):
        self._send_frame(OP_PING)
        _, _, payload = self._expect_ok()
        out = {}
        for line in payload.decode("utf-8", "replace").splitlines():
            k, sep, v = line.partition("=")
            if sep:
                out[k.strip()] = v.strip()
        return out

    def put_bytes(self, data, remote_path):
        old_to = self.sock.gettimeout()
        self.sock.settimeout(max(old_to or 0, 120.0))
        try:
            sha = hashlib.sha256(data).digest()
            path_b = remote_path.encode("utf-8") + b"\x00"
            self._send_frame(OP_PUT_BEGIN, struct.pack("<Q", len(data)) + sha + path_b)
            self._expect_ok()
            for off in range(0, len(data), DEV_MAX_FRAME):
                self._send_frame(OP_DATA, data[off:off + DEV_MAX_FRAME])
            self._send_frame(OP_PUT_END)
            self._expect_ok()
            return len(data), sha.hex()
        finally:
            if self.sock is not None:
                self.sock.settimeout(old_to)

    def put(self, local_path, remote_path, progress_cb=None):
        size = os.path.getsize(local_path)
        h = hashlib.sha256()
        with open(local_path, "rb") as f:
            while True:
                b = f.read(65536)
                if not b:
                    break
                h.update(b)
        sha = h.digest()
        path_b = remote_path.encode("utf-8") + b"\x00"
        old_to = self.sock.gettimeout()
        self.sock.settimeout(max(old_to or 0, 120.0))
        try:
            self._send_frame(OP_PUT_BEGIN, struct.pack("<Q", size) + sha + path_b)
            self._expect_ok()
            sent = 0
            with open(local_path, "rb") as f:
                while True:
                    chunk = f.read(DEV_MAX_FRAME)
                    if not chunk:
                        break
                    self._send_frame(OP_DATA, chunk)
                    sent += len(chunk)
                    if progress_cb:
                        progress_cb(sent, size)
            self._send_frame(OP_PUT_END)
            self._expect_ok()
            return size, sha.hex()
        finally:
            if self.sock is not None:
                self.sock.settimeout(old_to)

    def get(self, remote_path, local_path=None):
        old_to = self.sock.gettimeout()
        self.sock.settimeout(max(old_to or 0, 60.0))
        self._send_frame(OP_GET, remote_path.encode("utf-8") + b"\x00")
        h = hashlib.sha256()
        chunks = [] if local_path is None else None
        out_f = open(local_path, "wb") if local_path is not None else None
        total = 0
        try:
            while True:
                op, _fl, _seq, payload = self._recv_frame()
                if op == OP_DATA:
                    h.update(payload)
                    total += len(payload)
                    if out_f is not None:
                        out_f.write(payload)
                    else:
                        chunks.append(payload)
                elif op == OP_OK:
                    if len(payload) != 40:
                        raise DevError("malformed GET OK payload")
                    exp_size = struct.unpack("<Q", payload[:8])[0]
                    exp_sha = payload[8:40]
                    if total != exp_size:
                        raise DevError("GET size mismatch (%d != %d)" % (total, exp_size))
                    if h.digest() != exp_sha:
                        raise DevError("GET SHA-256 mismatch")
                    break
                elif op == OP_ERR:
                    raise DevError(payload.decode("utf-8", "replace"))
                else:
                    raise DevError("unexpected op 0x%02X during GET" % op)
        except Exception:
            if out_f is not None:
                out_f.close()
                try:
                    os.remove(local_path)
                except OSError:
                    pass
            raise
        finally:
            if self.sock is not None:
                self.sock.settimeout(old_to)
        if out_f is not None:
            out_f.close()
            return total, h.hexdigest()
        return b"".join(chunks), h.hexdigest()

    def exec_cmd(self, cmd, on_output=None, timeout=None):
        old_to = self.sock.gettimeout()
        self.sock.settimeout(0.25)
        self._send_frame(OP_EXEC, cmd.encode("utf-8"))
        out = bytearray()
        deadline = time.monotonic() + timeout if timeout is not None else None
        aborted = False
        try:
            while True:
                if deadline is not None and time.monotonic() > deadline:
                    if not aborted:
                        aborted = True
                        self._send_frame(OP_ABORT)
                    raise DevError("EXEC timed out after %.1f s" % timeout)
                try:
                    r, _, _ = select.select([self.sock], [], [], 0.2)
                except KeyboardInterrupt:
                    if not aborted:
                        aborted = True
                        self._send_frame(OP_ABORT)
                        if on_output:
                            on_output(b"\n[dev: sending Ctrl+C...]\n")
                    continue
                if not r:
                    continue
                self.sock.settimeout(30.0)
                op, _fl, _seq, payload = self._recv_frame()
                self.sock.settimeout(0.25)
                if op == OP_OUTPUT:
                    out.extend(payload)
                    if on_output:
                        on_output(payload)
                elif op == OP_EXEC_DONE:
                    if len(payload) < 4:
                        raise DevError("malformed EXEC_DONE")
                    code = struct.unpack("<I", payload[:4])[0]
                    return code, bytes(out)
                elif op == OP_ERR:
                    raise DevError(payload.decode("utf-8", "replace"))
                else:
                    raise DevError("unexpected op 0x%02X during EXEC" % op)
        finally:
            if self.sock is not None:
                self.sock.settimeout(old_to)

    def screen(self, local_path=None):
        old_to = self.sock.gettimeout()
        self.sock.settimeout(max(old_to or 0, 60.0))
        try:
            self._send_frame(OP_SCREEN)
            h = hashlib.sha256()
            buf = bytearray()
            while True:
                op, _fl, _seq, payload = self._recv_frame()
                if op == OP_DATA:
                    h.update(payload)
                    buf.extend(payload)
                elif op == OP_OK:
                    if len(payload) != 48:
                        raise DevError("malformed SCREEN OK payload")
                    w, hh, exp_size = struct.unpack("<IIQ", payload[:16])
                    exp_sha = payload[16:48]
                    if len(buf) != exp_size or h.digest() != exp_sha:
                        raise DevError("SCREEN integrity check failed")
                    data = bytes(buf)
                    if local_path is not None:
                        d = os.path.dirname(os.path.abspath(local_path))
                        if d:
                            os.makedirs(d, exist_ok=True)
                        with open(local_path, "wb") as f:
                            f.write(data)
                    return w, hh, data, h.hexdigest()
                elif op == OP_ERR:
                    raise DevError(payload.decode("utf-8", "replace"))
                else:
                    raise DevError("unexpected op 0x%02X during SCREEN" % op)
        finally:
            if self.sock is not None:
                self.sock.settimeout(old_to)

    def wm(self):
        self._send_frame(OP_WM)
        _, _, payload = self._expect_ok()
        text = payload.decode("utf-8", "replace")
        info = {"screen": (0, 0), "cursor": (0, 0), "gui": False, "windows": [], "raw": text}
        for line in text.splitlines():
            if line.startswith("screen="):
                for tok in line.split():
                    k, _, v = tok.partition("=")
                    if k == "screen" and "x" in v:
                        a, b = v.split("x", 1)
                        info["screen"] = (int(a), int(b))
                    elif k == "cursor" and "," in v:
                        a, b = v.split(",", 1)
                        info["cursor"] = (int(a), int(b))
                    elif k == "gui":
                        info["gui"] = v == "1"
            elif line.startswith("win "):
                head, _, title = line.partition(" title=")
                w = {"title": title}
                for tok in head.split()[1:]:
                    k, _, v = tok.partition("=")
                    if k in ("idx", "pid"):
                        w[k] = int(v)
                    elif k in ("visible", "min", "max", "focus"):
                        w[k] = v == "1"
                    elif k in ("rect", "client"):
                        w[k] = tuple(int(x) for x in v.split(","))
                    elif k == "flags":
                        w[k] = int(v, 16)
                info["windows"].append(w)
        return info

    def mouse_move(self, x, y):
        self._send_frame(OP_INPUT, struct.pack("<Bii", IN_MOUSE_MOVE, int(x), int(y)))
        self._expect_ok()

    def mouse_click(self, x, y, button=0, count=1):
        self._send_frame(OP_INPUT, struct.pack("<BiiBB", IN_MOUSE_CLICK, int(x), int(y), int(button), int(count)))
        self._expect_ok()

    def mouse_btn(self, x, y, buttons_mask):
        self._send_frame(OP_INPUT, struct.pack("<BiiB", IN_MOUSE_BTN, int(x), int(y), int(buttons_mask)))
        self._expect_ok()

    def mouse_wheel(self, x, y, delta):
        self._send_frame(OP_INPUT, struct.pack("<Biih", IN_MOUSE_WHEEL, int(x), int(y), int(delta)))
        self._expect_ok()

    def send_key(self, vk, ch=0, action=2, mods=0):
        self._send_frame(OP_INPUT, struct.pack("<BBBBB", IN_KEY, int(vk), int(ch), int(action), int(mods)))
        self._expect_ok()

    def key_combo(self, spec):
        vk, ch, mods = parse_key_combo(spec)
        self.send_key(vk, ch, 2, mods)

    def text(self, s):
        raw = s.encode("ascii", "ignore")
        for off in range(0, len(raw), 1024):
            part = raw[off:off + 1024]
            self._send_frame(OP_INPUT, struct.pack("<BH", IN_TEXT, len(part)) + part)
            self._expect_ok()

    def reload(self, remote_path="C:\\BOOTX64.EFI", keep_dev=True, overlay_boot=True):
        flags = (RELOAD_KEEP_DEV if keep_dev else 0) | (RELOAD_OVERLAY_BOOT if overlay_boot else 0)
        payload = remote_path.encode("utf-8") + b"\x00" if remote_path else b""
        old_to = self.sock.gettimeout()
        self.sock.settimeout(max(old_to or 0, 60.0))
        try:
            self._send_frame(OP_RELOAD, payload, flags=flags)
            _, _, resp = self._expect_ok()
            kb, nov = struct.unpack("<II", resp[:8]) if len(resp) >= 8 else (0, 0)
            self.close()
            return kb, nov
        finally:
            if self.sock is not None:
                self.sock.settimeout(old_to)


def wait_reconnect(opts, timeout=30.0):
    """Poll PING until the reloaded kernel comes back online; returns (ping_dict, elapsed_s)."""
    t0 = time.monotonic()
    deadline = t0 + timeout
    time.sleep(0.8)
    last_err = None
    while time.monotonic() < deadline:
        try:
            with DevClient(opts["host"], opts["port"], opts["key"], timeout=3.0) as c:
                info = c.ping()
                return info, time.monotonic() - t0
        except (DevError, OSError) as e:
            last_err = e
            time.sleep(0.35)
    raise DevError("timed out waiting for reloaded kernel after %.1f s (%s)" % (timeout, last_err))


# ------------------------------------------------------------------ CLI glue

def parse_common_opts(args):
    """Extract --host, --port, --key, --timeout from args, returning (opts, rest)."""
    host = os.environ.get("PETRA_DEV_HOST", "")
    port = int(os.environ.get("PETRA_DEV_PORT", str(DEV_DEFAULT_PORT)))
    key = os.environ.get("PETRA_DEV_KEY", "")
    timeout = 15.0
    rest = []
    i = 0
    while i < len(args):
        a = args[i]
        if a in ("--host", "-H") and i + 1 < len(args):
            host = args[i + 1]
            i += 2
        elif a in ("--port", "-p") and i + 1 < len(args):
            port = int(args[i + 1])
            i += 2
        elif a in ("--key", "-k") and i + 1 < len(args):
            key = args[i + 1]
            i += 2
        elif a == "--timeout" and i + 1 < len(args):
            timeout = float(args[i + 1])
            i += 2
        else:
            rest.append(a)
            i += 1
    if ":" in host:
        h, _, p = host.rpartition(":")
        if p.isdigit():
            host, port = h, int(p)
    if not host:
        raise DevError("no target host: pass --host <ip> or set PETRA_DEV_HOST in local\\settings.txt")
    return {"host": host, "port": port, "key": key, "timeout": timeout}, rest


def cli_ping(args):
    opts, _ = parse_common_opts(args)
    with DevClient(**opts) as c:
        info = c.ping()
    for k, v in info.items():
        print("  %-14s %s" % (k, v))
    return 0


def cli_push(args, root, esp_dir, build_fn=None):
    do_build = "--build" in args
    args = [a for a in args if a != "--build"]
    opts, rest = parse_common_opts(args)
    if not rest:
        raise DevError("usage: petra push [--build] [--host <ip>] [--key <tok>] <file|target> [C:\\dest]")
    src = rest[0]
    local_path = src
    if not os.path.exists(local_path):
        cand_exe = os.path.join(esp_dir, src if src.lower().endswith(".exe") else src + ".exe")
        if do_build and build_fn is not None:
            target = src[:-4] if src.lower().endswith(".exe") else src
            rc = build_fn([target])
            if rc:
                return rc
        if os.path.exists(cand_exe):
            local_path = cand_exe
        elif os.path.exists(os.path.join(root, src)):
            local_path = os.path.join(root, src)
        else:
            raise DevError("local file not found: %s" % src)
    elif do_build and build_fn is not None:
        base = os.path.splitext(os.path.basename(local_path))[0]
        rc = build_fn([base])
        if rc:
            return rc

    remote = rest[1] if len(rest) >= 2 else ("C:\\" + os.path.basename(local_path))
    if not (len(remote) >= 3 and remote[1] == ":" and remote[2] in ("\\", "/")):
        remote = "C:\\" + remote.lstrip("\\/")
    t0 = time.monotonic()
    with DevClient(**opts) as c:
        size, sha = c.put(local_path, remote)
    dt = max(time.monotonic() - t0, 1e-6)
    rate = (size / (1024 * 1024)) / dt
    print("pushed %s -> %s (%d bytes, %.2f MB/s, sha256=%s)" % (local_path, remote, size, rate, sha[:16]))
    return 0


def cli_pull(args):
    opts, rest = parse_common_opts(args)
    if not rest:
        raise DevError("usage: petra pull [--host <ip>] [--key <tok>] <remote_path> [local_path]")
    remote = rest[0]
    local_path = rest[1] if len(rest) >= 2 else os.path.basename(remote.replace("\\", "/"))
    if not local_path:
        raise DevError("specify a local file path")
    t0 = time.monotonic()
    with DevClient(**opts) as c:
        size, sha = c.get(remote, local_path)
    dt = max(time.monotonic() - t0, 1e-6)
    rate = (size / (1024 * 1024)) / dt
    print("pulled %s -> %s (%d bytes, %.2f MB/s, sha256=%s)" % (remote, local_path, size, rate, sha[:16]))
    return 0


def cli_exec(args):
    opts, rest = parse_common_opts(args)
    if not rest:
        raise DevError("usage: petra exec [--host <ip>] [--key <tok>] <command...>")
    cmd = " ".join(rest)

    def write_out(b):
        sys.stdout.buffer.write(b)
        sys.stdout.buffer.flush()

    with DevClient(**opts) as c:
        code, _ = c.exec_cmd(cmd, on_output=write_out)
    return int(code)


def cli_screen(args, default_out):
    opts, rest = parse_common_opts(args)
    out = rest[0] if rest else default_out
    with DevClient(**opts) as c:
        w, h, data, sha = c.screen(out)
    print("saved %s (%dx%d, %d bytes, sha256=%s)" % (out, w, h, len(data), sha[:16]))
    return 0


def cli_wm(args):
    as_json = "--json" in args
    args = [a for a in args if a != "--json"]
    opts, _ = parse_common_opts(args)
    with DevClient(**opts) as c:
        info = c.wm()
    if as_json:
        out = dict(info)
        out.pop("raw", None)
        print(json.dumps(out, indent=2))
    else:
        print(info["raw"], end="")
    return 0


def cli_input(args):
    opts, rest = parse_common_opts(args)
    if not rest:
        raise DevError("usage: petra input <action...>  (actions can be chained: "
                       "move <x> <y> | click <x> <y> [left|right|middle] [--double] | "
                       "wheel <x> <y> <delta> | key <combo> | type <text> | wait <ms>)")
    # Parse one or more chained actions to execute over a single TCP session.
    actions = []
    i = 0
    while i < len(rest):
        sub = rest[i].lower()
        if sub == "move" and i + 2 < len(rest):
            actions.append(("move", int(rest[i + 1]), int(rest[i + 2])))
            i += 3
        elif sub == "click" and i + 2 < len(rest):
            x, y = int(rest[i + 1]), int(rest[i + 2])
            i += 3
            btn, cnt = 0, 1
            while i < len(rest) and rest[i].lower() in ("left", "right", "middle", "--double", "double"):
                al = rest[i].lower()
                if al == "left":
                    btn = 0
                elif al == "right":
                    btn = 1
                elif al == "middle":
                    btn = 2
                else:
                    cnt = 2
                i += 1
            actions.append(("click", x, y, btn, cnt))
        elif sub == "wheel" and i + 3 < len(rest):
            actions.append(("wheel", int(rest[i + 1]), int(rest[i + 2]), int(rest[i + 3])))
            i += 4
        elif sub == "key" and i + 1 < len(rest):
            actions.append(("key", rest[i + 1]))
            i += 2
        elif sub == "type" and i + 1 < len(rest):
            actions.append(("type", rest[i + 1]))
            i += 2
        elif sub == "wait" and i + 1 < len(rest):
            actions.append(("wait", float(rest[i + 1])))
            i += 2
        else:
            raise DevError("invalid input arguments near: %s" % " ".join(rest[i:]))

    with DevClient(**opts) as c:
        for act in actions:
            kind = act[0]
            if kind == "move":
                c.mouse_move(act[1], act[2])
            elif kind == "click":
                c.mouse_click(act[1], act[2], act[3], act[4])
            elif kind == "wheel":
                c.mouse_wheel(act[1], act[2], act[3])
            elif kind == "key":
                c.key_combo(act[1])
            elif kind == "type":
                c.text(act[1])
            elif kind == "wait":
                time.sleep(max(0.0, act[1]) / 1000.0)
    return 0


def cli_reload(args):
    no_overlay = "--no-overlay" in args
    no_wait = "--no-wait" in args
    args = [a for a in args if a not in ("--no-overlay", "--no-wait")]
    opts, rest = parse_common_opts(args)
    remote = rest[0] if rest else "C:\\BOOTX64.EFI"
    with DevClient(**opts) as c:
        kb, nov = c.reload(remote, keep_dev=not no_wait, overlay_boot=not no_overlay)
    print("reloading %s (%d KB, %d C:\\boot overlay file(s))..." % (remote, kb, nov))
    if no_wait:
        return 0
    info, dt = wait_reconnect(opts, timeout=max(120.0, opts["timeout"]))
    print("reload OK in %.2f s (version=%s, ip=%s, uptime=%s ms, screen=%s)" % (
        dt, info.get("version", "?"), info.get("ip", "?"), info.get("uptime_ms", "?"), info.get("screen", "?")))
    return 0


def _warn_stale_kexec_overlays(c, esp_dir, pushed_names):
    """Warn if C:\\PetraOS\\kexec contains files missing from or mismatched with build\\esp."""
    pushed_lc = {n.lower() for n in pushed_names}
    esp_sizes = {}
    if os.path.isdir(esp_dir):
        for fn in os.listdir(esp_dir):
            p = os.path.join(esp_dir, fn)
            if os.path.isfile(p):
                esp_sizes[fn.lower()] = (fn, os.path.getsize(p))

    try:
        rc, raw = c.exec_cmd("dir C:\\PetraOS\\kexec", timeout=15.0)
    except DevError:
        return
    if rc != 0:
        return
    out = raw.decode("utf-8", "replace") if isinstance(raw, bytes) else raw
    mismatched = []
    missing_local = []
    unpushed = []
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 3 or parts[-1] != "bytes":
            continue
        name = parts[0]
        try:
            rsz = int(parts[1])
        except ValueError:
            continue
        nl = name.lower()
        if nl == "bootx64.efi":
            continue
        if nl not in esp_sizes:
            missing_local.append(name)
        else:
            _, lsz = esp_sizes[nl]
            if rsz != lsz:
                mismatched.append("%s (remote %d B != local %d B)" % (name, rsz, lsz))
            elif nl not in pushed_lc:
                unpushed.append(name)

    if mismatched:
        print("WARNING: C:\\PetraOS\\kexec has %d file(s) with sizes not matching build\\esp: %s" % (
            len(mismatched), ", ".join(mismatched[:10]) + (" ..." if len(mismatched) > 10 else "")),
            file=sys.stderr)
    if missing_local:
        print("WARNING: C:\\PetraOS\\kexec has %d file(s) not present in build\\esp: %s" % (
            len(missing_local), ", ".join(missing_local[:10]) + (" ..." if len(missing_local) > 10 else "")),
            file=sys.stderr)
    if unpushed and not mismatched:
        print("note: C:\\PetraOS\\kexec still holds %d earlier overlay file(s) not pushed in this run "
              "(use --all to refresh them)" % len(unpushed), file=sys.stderr)


def cli_push_os(args, esp_dir, build_fn=None):
    no_build = "--no-build" in args
    push_all = "--all" in args
    no_wait = "--no-wait" in args
    args = [a for a in args if a not in ("--no-build", "--all", "--no-wait")]
    opts, _ = parse_common_opts(args)

    if not no_build and build_fn is not None:
        targets = [] if push_all else ["kernel", "ntdll", "ucrtbase", "vcruntime140", "msvcrt"]
        rc = build_fn(targets)
        if rc:
            return rc

    efi = os.path.join(esp_dir, "EFI", "BOOT", "BOOTX64.EFI")
    if not os.path.exists(efi):
        raise DevError("missing %s (run build first)" % efi)

    if push_all:
        overlay_files = [f for f in sorted(os.listdir(esp_dir))
                         if os.path.isfile(os.path.join(esp_dir, f)) and f.lower() != "nvvars"]
    else:
        overlay_files = [f for f in ("ntdll.dll", "ucrtbase.dll", "vcruntime140.dll", "msvcrt.dll")
                         if os.path.isfile(os.path.join(esp_dir, f))]

    t0 = time.monotonic()
    total_bytes = 0
    with DevClient(**opts) as c:
        sz, sha = c.put(efi, "C:\\BOOTX64.EFI")
        total_bytes += sz
        print("pushed BOOTX64.EFI -> C:\\BOOTX64.EFI (%d bytes, sha256=%s)" % (sz, sha[:16]))
        for name in overlay_files:
            local = os.path.join(esp_dir, name)
            sz, sha = c.put(local, "C:\\PetraOS\\kexec\\" + name)
            total_bytes += sz
            print("pushed %-18s -> C:\\PetraOS\\kexec\\%s (%d bytes)" % (name, name, sz))
        _warn_stale_kexec_overlays(c, esp_dir, overlay_files)
        kb, nov = c.reload("C:\\BOOTX64.EFI", keep_dev=not no_wait, overlay_boot=True)
    push_dt = time.monotonic() - t0
    print("reloading %d KB kernel + %d overlay file(s) (uploaded %.2f MB in %.2f s)..." % (
        kb, nov, total_bytes / (1024 * 1024), push_dt))
    if no_wait:
        return 0
    info, dt = wait_reconnect(opts, timeout=max(120.0, opts["timeout"]))
    print("push-os OK: back online in %.2f s (version=%s, ip=%s, uptime=%s ms, screen=%s)" % (
        dt, info.get("version", "?"), info.get("ip", "?"), info.get("uptime_ms", "?"), info.get("screen", "?")))
    return 0
