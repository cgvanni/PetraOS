"""The serial port and the QEMU monitor of the machine under test."""
import os, re, socket, struct, sys, time, zlib


class Serial:
    def __init__(self, conn, verbose):
        self.conn, self.verbose, self.buf = conn, verbose, ""

    def read_until(self, text, timeout):
        """Return everything up to and including `text` (str or compiled regex); None on timeout."""
        end = time.time() + timeout
        is_re = isinstance(text, re.Pattern)
        while True:
            if is_re:
                m = text.search(self.buf)
                if m:
                    out, self.buf = self.buf[:m.end()], self.buf[m.end():]
                    return out
            else:
                i = self.buf.find(text)
                if i >= 0:
                    out, self.buf = self.buf[:i + len(text)], self.buf[i + len(text):]
                    return out
            left = end - time.time()
            if left <= 0:
                return None
            self.conn.settimeout(left)
            try:
                data = self.conn.recv(4096)
            except socket.timeout:
                return None
            if not data:
                return None
            s = data.decode("latin-1").replace("\r", "")
            if self.verbose:
                sys.stdout.write(s)
                sys.stdout.flush()
            self.buf += s

    def drain(self, seconds=0.25):
        """Discard any pending bytes from the serial stream and buffer."""
        end = time.time() + seconds
        self.buf = ""
        while True:
            left = end - time.time()
            if left <= 0:
                break
            self.conn.settimeout(left)
            try:
                data = self.conn.recv(4096)
                if not data:
                    break
            except socket.timeout:
                break

    def send(self, data):
        for b in data:                    # one byte at a time: the guest polls a 16-byte FIFO
            self.conn.sendall(bytes([b]))
            time.sleep(0.02)


class Monitor:
    """QEMU human monitor: emulated keyboard and mouse, screenshots."""
    def __init__(self, conn):
        self.conn = conn
        conn.settimeout(0.05)

    def cmd(self, text, pause=0.05):
        self.conn.sendall(text.encode() + b"\n")
        time.sleep(pause)
        try:
            while self.conn.recv(4096):     # discard the echo so the pipe never fills
                pass
        except socket.timeout:
            pass

    def key(self, name):
        self.cmd("sendkey " + name, 0.25)

    def move(self, dx, dy):
        while dx or dy:                     # small steps: a PS/2 packet carries at most +-127
            sx, sy = max(-40, min(40, dx)), max(-40, min(40, dy))
            self.cmd(f"mouse_move {sx} {sy}", 0.03)
            dx, dy = dx - sx, dy - sy

    def button(self, down):
        self.cmd(f"mouse_button {1 if down else 0}", 0.15)

    def click(self):
        self.button(True)
        self.button(False)

    def dblclick(self):
        """Two rapid clicks (~120 ms apart, well within the 450 ms double-click window)."""
        self.cmd("mouse_button 1", 0.06)
        self.cmd("mouse_button 0", 0.06)
        self.cmd("mouse_button 1", 0.06)
        self.cmd("mouse_button 0", 0.15)

    def grab(self, ppm):
        """The framebuffer as QEMU shows it: (width, height, RGB bytes row by row)."""
        if os.path.exists(ppm):
            os.remove(ppm)
        self.cmd("screendump " + ppm.replace("\\", "/"), 0.2)
        for _ in range(50):
            if os.path.exists(ppm) and os.path.getsize(ppm) > 100:
                break
            time.sleep(0.1)
        time.sleep(0.3)
        with open(ppm, "rb") as f:
            data = f.read()
        os.remove(ppm)
        m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", data)
        return int(m.group(1)), int(m.group(2)), data[m.end():]

    def shot(self, png):
        w, h, px = self.grab(png + ".ppm")
        raw = b"".join(b"\0" + px[y * w * 3:(y + 1) * w * 3] for y in range(h))
        def chunk(t, c):
            return struct.pack(">I", len(c)) + t + c + struct.pack(">I", zlib.crc32(t + c))
        with open(png, "wb") as f:
            f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                    chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
