"""Checks on the desktop: windows, keys, mouse, pictures of the screen."""
import os, re, time

from common import PROMPT, ROOT


class Gui:
    """The desktop tests. Each check() is one line of the report."""
    def __init__(self, ser, mon, run, resync, shots, has_disk=False, host=None):
        self.ser, self.mon, self.run, self.resync = ser, mon, run, resync
        self.shots, self.has_disk, self.host = shots, has_disk, host
        self.shot_file = None
        self.results = []
        self.serial_dead = False

    def check(self, name, ok, detail=""):
        self.results.append((name, bool(ok)))
        print(f"{'ok  ' if ok else 'FAIL'} {name}" + (f"  <- {detail}" if detail and not ok else ""))
        return bool(ok)

    def run_cmd(self, command, timeout=30):
        if self.serial_dead:
            return "", False
        out, ok = self.run(command, timeout=timeout)
        if not ok:
            self.check(f"gui serial command timed out: {command}", False, out.strip())
            if not self.resync():
                self.serial_dead = True
        return out, ok

    def wm(self):
        """Parse the shell's `wm` command: frame statistics, cursor, windows."""
        out, ok = self.run_cmd("wm")
        info = {"raw": out, "windows": [], "ok": ok}
        if not ok:
            return info
        m = re.search(r"(\d+)x(\d+), (\d+) frames, avg ([\d.]+) ms, max ([\d.]+) ms, last ([\d.]+) ms, "
                      r"cursor (-?\d+),(-?\d+)", out)
        if m:
            info.update(w=int(m.group(1)), h=int(m.group(2)), frames=int(m.group(3)),
                        avg=float(m.group(4)), max=float(m.group(5)),
                        cursor=(int(m.group(7)), int(m.group(8))))
        m = re.search(r"direct (\d+) rows", out)       # rows copied from a window surface to the screen
        if m:
            info["direct"] = int(m.group(1))
        for w in re.finditer(r'(\S+)\s+"(.*)" at (-?\d+),(-?\d+) client (\d+)x(\d+)(.*)', out):
            info["windows"].append(dict(owner=w.group(1), title=w.group(2), x=int(w.group(3)), y=int(w.group(4)),
                                        cw=int(w.group(5)), ch=int(w.group(6)), flags=w.group(7).split()))
        return info

    def pixels(self):
        """A grab of the screen: (width, height, RGB bytes)."""
        return self.mon.grab(os.path.join(ROOT, "build", "test-grab.ppm"))

    @staticmethod
    def region(img, x, y, w, h):
        """The RGB bytes of the rectangle (x, y, w, h) of a grab."""
        iw, ih, px = img
        return b"".join(px[((y + j) * iw + x) * 3:((y + j) * iw + x + w) * 3] for j in range(h))

    def window(self, title, timeout=15, gone=False):
        end = time.time() + timeout
        while not self.serial_dead:
            wm_info = self.wm()
            if not wm_info["ok"]:
                return None
            hit = [w for w in wm_info["windows"] if title in w["title"]]
            if bool(hit) != gone:
                return hit[0] if hit else True
            if time.time() > end:
                return None
            time.sleep(0.3)
        return None

    def mouse_to(self, x, y):
        for _ in range(4):
            info = self.wm()
            if not info["ok"] or "cursor" not in info:
                return False
            cx, cy = info["cursor"]
            if (cx, cy) == (x, y):
                return True
            self.mon.move(x - cx, y - cy)
            time.sleep(0.2)
        info = self.wm()
        return info["ok"] and info.get("cursor") == (x, y)

    def shot(self, name):
        if self.shots:
            time.sleep(0.4)
            self.mon.shot(os.path.join(self.shots, name + ".png"))

    def expect(self, text, timeout=10):
        return self.ser.read_until(text, timeout) is not None

    def all(self):
        ser, mon = self.ser, self.mon
        info = self.wm()
        if self.serial_dead:
            return self._summary()
        term = [w for w in info["windows"] if w["title"] == "Terminal"]
        self.check("desktop is up: terminal window has the focus", bool(term) and "focus" in term[0]["flags"],
                   info["raw"])
        panel = [w for w in info["windows"] if w["title"] == "panel"]
        self.check("panel is at the bottom of the screen",
                   bool(panel) and panel[0]["x"] == 0 and panel[0]["y"] == info.get("h", 800) - 36, info["raw"])
        self.run_cmd("help")
        if self.serial_dead:
            return self._summary()
        # The lines `help` scrolled in were drawn by moving the terminal's pixels up and
        # drawing the new rows only (kernel/core/console.c). PgUp and PgDn draw every cell again:
        # the picture of the terminal must come out the same.
        if term:
            t = term[0]
            box = (t["x"] + 1, t["y"] + 30, t["cw"], t["ch"])
            time.sleep(0.3)
            before = self.region(self.pixels(), *box)
            mon.key("pgup")
            time.sleep(0.3)
            up = self.region(self.pixels(), *box)
            mon.key("pgdn")
            time.sleep(0.3)
            after = self.region(self.pixels(), *box)
            self.check("terminal: rows drawn after a scroll equal a full redraw (PgUp, PgDn)",
                       before == after and up != before,
                       f"{sum(a != b for a, b in zip(before, after))} bytes differ; PgUp changed it: {up != before}")
        self.shot("1-desktop")
        # Terminal selection, copy (Ctrl+C without interrupt), cut (Ctrl+X), and paste (Ctrl+V).
        ser.buf = ""
        for k in ("e", "c", "h", "o", "spc", "a", "b", "c",
                  "shift-left", "shift-left", "shift-left", "ctrl-c", "right", "ctrl-v", "ret"):
            mon.key(k)
        out = ser.read_until(PROMPT, 15)
        self.check("terminal: Shift+Left select + Ctrl+C copy + Ctrl+V paste",
                   out is not None and "abcabc" in out and "^C" not in out, str(out))
        if out is None and not self.resync():
            self.serial_dead = True
            return self._summary()
        ser.buf = ""
        for k in ("c", "u", "t", "m", "e", "ctrl-a", "ctrl-x",
                  "e", "c", "h", "o", "spc", "ctrl-v", "ret"):
            mon.key(k)
        out = ser.read_until(PROMPT, 15)
        self.check("terminal: Ctrl+A + Ctrl+X cut + Ctrl+V paste",
                   out is not None and "cutme" in out, str(out))
        if out is None and not self.resync():
            self.serial_dead = True
            return self._summary()
        # Application menu: open with Super, filter via search box, clear with Esc, close with Esc.
        mon.key("meta_l")
        time.sleep(0.3)
        m_open = self.wm()
        m_pop = [w for w in m_open["windows"] if w["title"] == "" and w["cw"] == 264 and w["x"] == 8]
        self.check("menu: opens on Super key", bool(m_pop), m_open["raw"])
        self.shot("1b-menu")
        for k in ("c", "a", "l", "c"):
            mon.key(k)
        time.sleep(0.2)
        self.shot("1d-menu-search")
        mon.key("esc")
        time.sleep(0.2)
        m_clr = self.wm()
        m_still = [w for w in m_clr["windows"] if w["title"] == "" and w["cw"] == 264 and w["x"] == 8]
        self.check("menu: first Esc clears search filter and keeps menu open", bool(m_still), m_clr["raw"])
        mon.key("esc")
        time.sleep(0.2)
        m_closed = self.wm()
        m_gone = [w for w in m_closed["windows"] if w["title"] == "" and w["cw"] == 264 and w["x"] == 8]
        self.check("menu: second Esc closes menu", not m_gone, m_closed["raw"])

        # Unified status panel: click bottom-right status cluster, verify popup opens and Esc closes it.
        sw, sh = info.get("w", 1280), info.get("h", 800)
        if self.mouse_to(sw - 60, sh - 18):
            mon.click()
            time.sleep(0.3)
            st_info = self.wm()
            st_pop = [w for w in st_info["windows"]
                      if w["title"] == "" and w["cw"] == 296 and w["x"] > sw - 340]
            self.check("status panel: opens on status cluster click", bool(st_pop), st_info["raw"])
            self.shot("1c-status")
            mon.key("esc")
            time.sleep(0.2)
            st_after = self.wm()
            st_pop2 = [w for w in st_after["windows"]
                       if w["title"] == "" and w["cw"] == 296 and w["x"] > sw - 340]
            self.check("status panel: closes on Esc", not st_pop2, st_after["raw"])
            self.mouse_to(sw // 2, sh // 2)

        # Message boxes are real dialogs now: answer them with the keyboard.
        ser.send(b"msgbox\r")
        ser.read_until("msgbox\n", 10)
        time.sleep(1.5)
        mon.key("y")
        time.sleep(1.0)
        mon.key("ret")
        out = ser.read_until(PROMPT, 20)
        if out is None:
            stale = ser.buf
            ser.buf = ""
            self.check("msgbox: Yes/No dialog answered with the keyboard", False, "timed out: " + stale)
            if not self.resync():
                self.serial_dead = True
                return self._summary()
        else:
            self.check("msgbox: Yes/No dialog answered with the keyboard", "exited with code 6 " in out, out)

        # 32-bit WoW64 modal dialog thunks: MessageBoxIndirectW, GetOpenFileNameW,
        # GetSaveFileNameW, and SHBrowseForFolderW driven by keyboard.
        ser.send(b"wow64gui --modal\r")
        ser.read_until("wow64gui --modal\n", 10)
        time.sleep(1.5)
        mon.key("y")
        time.sleep(0.5)
        mon.key("ret")
        for _ in range(3):
            time.sleep(1.5)
            mon.key("ret")
        out = ser.read_until(PROMPT, 25)
        if out is None:
            stale = ser.buf
            ser.buf = ""
            self.check("wow64gui --modal: 32-bit modal dialog thunks", False, "timed out: " + stale)
            if not self.resync():
                self.serial_dead = True
                return self._summary()
        else:
            self.check("wow64gui --modal: 32-bit modal dialog thunks", "exited with code 0 " in out, out)

        # A GUI program in the background: creation, painting, keyboard, mouse, close.
        out, ok_run = self.run_cmd("gdidemo &") # it may print before or after the shell's next prompt
        if self.serial_dead:
            return self._summary()
        ok = ok_run and all(t in out or self.expect(t) for t in ("gdidemo: created", "gdidemo: first paint"))
        w = self.window("GDI Demo")
        self.check("gdidemo: window created and painted", ok and w is not None)
        if w and not self.serial_dead:
            self.check("gdidemo: new window takes the focus", "focus" in w["flags"], str(w))
            mon.key("a")
            self.check("gdidemo: key press arrives as WM_CHAR", self.expect("gdidemo: char 'a'"))
            # client origin = outer position + border (1) and title bar (30)
            moved = self.mouse_to(w["x"] + 1 + 100, w["y"] + 30 + 200)
            self.check("mouse: cursor moves where the PS/2 mouse says", moved, str(self.wm().get("cursor")))
            mon.click()
            self.check("gdidemo: click arrives at client 100,200", self.expect("gdidemo: click 100,200"))
            # The click repaints the whole client; the window manager copies the bands inside
            # the window's opaque part from its surface straight to the framebuffer. Shapes 0..4
            # of apps/demos/gdidemo.c are filled rectangles: x = 16 + 49 i, 41 wide, rows 62..101.
            time.sleep(0.5)
            img = self.pixels()
            direct = self.wm().get("direct", 0)
            cols = [(243, 139, 168), (250, 179, 135), (249, 226, 175), (166, 227, 161), (148, 226, 213)]
            base = (30, 30, 46)
            def at(cx, cy):
                o = ((w["y"] + 30 + cy) * img[0] + w["x"] + 1 + cx) * 3
                return tuple(img[2][o:o + 3])
            bad = []
            for i, col in enumerate(cols):
                x0 = 16 + 49 * i
                want = [(x, 82, col) for x in range(x0, x0 + 41)] + [(x0 - 1, 82, base), (x0 + 41, 82, base)]
                want += [(x0 + 20, y, col) for y in range(62, 102)] + [(x0 + 20, 61, base), (x0 + 20, 102, base)]
                bad += [(x, y, at(x, y), c) for x, y, c in want if at(x, y) != c]
            self.check("window manager: a client copied straight to the screen has its exact pixels",
                       direct > 0 and not bad, f"direct rows {direct}; wrong pixels {bad[:4]}")
            self.shot("2-gdidemo")
            # drag the window by its title bar
            self.mouse_to(w["x"] + 60, w["y"] + 14)
            mon.button(True)
            for _ in range(20):
                mon.move(8, 5)
            mon.button(False)
            w2 = self.window("GDI Demo")
            self.check("window manager: dragging the title bar moves the window",
                       w2 and (w2["x"], w2["y"]) == (w["x"] + 160, w["y"] + 100), f"{w} -> {w2}")
            self.wm()
            mon.key("esc")
            self.check("gdidemo: Escape closes it", self.expect("gdidemo: closed") and
                       self.window("GDI Demo", gone=True) is not None)

        if not self.serial_dead:
            self.keystate()
        if not self.serial_dead:
            self.terminals()
        if self.serial_dead:
            return self._summary()

        # Test edit.exe interactively: type text, Ctrl+S save on C:\, verify on disk.
        if self.has_disk:
            self.run_cmd("edit C:\\edtest.txt &")
            ew = self.window("Edit - ")
            if self.check("edit: window opens", ew is not None):
                time.sleep(0.3)
                for k in ("h", "i", "spc", "p", "e", "t", "r", "a", "ret"):
                    mon.key(k)
                    time.sleep(0.08)
                self.shot("2b-edit")
                mon.key("ctrl-s")
                time.sleep(0.4)
                out, _ = self.run_cmd("cat C:\\edtest.txt")
                self.check("edit: type + save writes file", "hi petra" in out, out)
                # Copy from Edit into the OS clipboard, close Edit, and paste into Terminal.
                mon.key("ctrl-a")
                mon.key("ctrl-c")
                mon.key("alt-f4")
                self.window("Edit - ", gone=True)
                ser.buf = ""
                for k in ("e", "c", "h", "o", "spc", "ctrl-v", "ret"):
                    mon.key(k)
                out = ser.read_until(PROMPT, 15)
                self.check("clipboard: Ctrl+C in Edit pastes into Terminal via Ctrl+V",
                           out is not None and "hi petra" in out, str(out))
                if out is None and not self.resync():
                    self.serial_dead = True
                    return self._summary()
                self.run_cmd("del C:\\edtest.txt")
            # A C file: syntax colours, selection, one undo step per typed word, save.
            self.run_cmd("edit C:\\edtest.c &")
            if self.check("edit: opens a new C file", self.window("Edit - edtest.c") is not None):
                time.sleep(0.3)
                for k in (["i", "n", "t", "spc", "a", "semicolon", "spc", "slash", "shift-8", "spc", "b", "spc",
                           "shift-8", "slash", "ret", "x", "spc", "equal", "spc", "1", "2", "semicolon", "spc"] +
                          ["w", "o", "r", "d", "shift-left", "shift-left", "shift-up"]):
                    mon.key(k)
                    time.sleep(0.08)
                self.shot("2b2-edit-c")
                for k in ("ctrl-end", "ctrl-z", "ctrl-s"):  # Ctrl+End: the caret is back where "word" ends
                    mon.key(k)
                    time.sleep(0.08)
                time.sleep(0.4)
                out, _ = self.run_cmd("cat C:\\edtest.c")
                self.check("edit: C file typed, Ctrl+Z removes the last typed word, saved",
                           "int a; /* b */\nx = 12; " in out and "wor" not in out, out)
                mon.key("alt-f4")
                self.window("Edit - ", gone=True)
                self.run_cmd("del C:\\edtest.c")

        if self.serial_dead:
            return self._summary()

        # Test monitor.exe screenshot cleanly on its own.
        self.run_cmd("monitor &")
        mw = self.window("Resource Monitor")
        if self.check("monitor: standalone opens", mw is not None):
            time.sleep(1.2)
            self.shot("2c-monitor")
            mon.key("esc")
            self.window("Resource Monitor", gone=True)
            if not self.serial_dead:
                self.monitor()

        if self.serial_dead:
            return self._summary()

        # File browser interactive create, rename, and copy/paste on C:\.
        if self.has_disk:
            self.run_cmd("files C:\\ &")
            fw = self.window("Files - C:\\")
            if self.check("files: opens C:\\", fw is not None):
                time.sleep(0.4)
                mon.key("ctrl-n")
                time.sleep(0.2)
                mon.key("ret")
                time.sleep(0.3)
                mon.key("f2")
                time.sleep(0.2)
                for k in ("home", "n", "o", "t", "e", "minus", "ret"):
                    mon.key(k)
                    time.sleep(0.1)
                time.sleep(0.3)
                mon.key("ctrl-c")
                time.sleep(0.2)
                mon.key("ctrl-v")
                time.sleep(0.4)
                out, _ = self.run_cmd("dir C:\\")
                self.check("files: create + rename + copy/paste",
                           "note-untitled.txt" in out and "note-untitled_copy.txt" in out, out)
                mon.key("esc")
                self.window("Files - C:\\", gone=True)
                self.run_cmd("del C:\\note-untitled.txt")
                self.run_cmd("del C:\\note-untitled_copy.txt")
            # Multi-select (Ctrl+A on mixed folders + files), recursive folder copy,
            # multi-item cut/paste across directories, and recursive multi-delete.
            self.run_cmd("mkdir C:\\fmtest")
            self.run_cmd("mkdir C:\\fmtest\\sub")
            self.run_cmd("copy C:\\PetraOS\\system\\readme.txt C:\\fmtest\\sub\\nested.txt")
            self.run_cmd("copy C:\\PetraOS\\system\\readme.txt C:\\fmtest\\a.txt")
            self.run_cmd("copy C:\\PetraOS\\system\\readme.txt C:\\fmtest\\b.txt")
            self.run_cmd("mkdir C:\\fmtest_dst")
            self.run_cmd("files C:\\fmtest &")
            fmw = self.window("Files - C:\\fmtest")
            if self.check("files: opens C:\\fmtest", fmw is not None):
                time.sleep(0.3)
                mon.key("ctrl-a")
                time.sleep(0.2)
                mon.key("ctrl-c")
                time.sleep(0.2)
                mon.key("ctrl-v")
                time.sleep(0.5)
                out_dir, _ = self.run_cmd("dir C:\\fmtest")
                out_sub, _ = self.run_cmd("dir C:\\fmtest\\sub_copy")
                self.check("files: Ctrl+A copy/paste duplicates folder tree and files",
                           "sub_copy" in out_dir and "a_copy.txt" in out_dir and
                           "b_copy.txt" in out_dir and "nested.txt" in out_sub,
                           out_dir + "\n" + out_sub)
                # Cut all 6 items (2 folders + 4 files) and move to C:\fmtest_dst via Ctrl+L.
                mon.key("ctrl-a")
                time.sleep(0.2)
                mon.key("ctrl-x")
                time.sleep(0.2)
                mon.key("ctrl-l")
                time.sleep(0.2)
                mon.key("backspace")
                for k in ("shift-c", "shift-semicolon", "backslash",
                          "f", "m", "t", "e", "s", "t", "shift-minus", "d", "s", "t", "ret"):
                    mon.key(k)
                    time.sleep(0.06)
                self.window("Files - C:\\fmtest_dst")
                time.sleep(0.3)
                mon.key("ctrl-v")
                time.sleep(0.5)
                out_src, _ = self.run_cmd("dir C:\\fmtest")
                out_dst, _ = self.run_cmd("dir C:\\fmtest_dst")
                out_dst_sub, _ = self.run_cmd("dir C:\\fmtest_dst\\sub_copy")
                self.check("files: Ctrl+A cut/paste moves folders and files together",
                           "0 file(s)" in out_src and "sub" in out_dst and "sub_copy" in out_dst and
                           "a.txt" in out_dst and "b_copy.txt" in out_dst and "nested.txt" in out_dst_sub,
                           out_src + "\n" + out_dst + "\n" + out_dst_sub)
                # Select all in C:\fmtest_dst and recursively delete folders + files together.
                mon.key("ctrl-a")
                time.sleep(0.2)
                mon.key("delete")
                time.sleep(0.2)
                mon.key("ret")
                time.sleep(0.5)
                out_after, _ = self.run_cmd("dir C:\\fmtest_dst")
                self.check("files: Ctrl+A delete removes non-empty folders and files",
                           "0 file(s)" in out_after and "sub" not in out_after and "a.txt" not in out_after,
                           out_after)
                mon.key("esc")
                self.window("Files - C:\\fmtest_dst", gone=True)
            self.run_cmd("rmdir C:\\fmtest")
            self.run_cmd("rmdir C:\\fmtest_dst")
            # Double-click (2 clicks, not 3) on a picture in Files opens it in Images.
            self.run_cmd("files C:\\img &")
            fiw = self.window("Files - C:\\img")
            if self.check("files: opens C:\\img", fiw is not None):
                time.sleep(0.3)
                # First row center: client x = 156(sidebar) + 80 = 236, y = 48(hdr) + 28(col) + 15 = 91
                self.mouse_to(fiw["x"] + 1 + 236, fiw["y"] + 30 + 91)
                mon.dblclick()
                self.check("files: double-click opens a.png in Images (2 clicks)",
                           self.window("Images - a.png (100%)") is not None)
                mon.key("alt-f4")
                self.window("Images - ", gone=True)
                mon.key("esc")
                self.window("Files - C:\\img", gone=True)
            # Double-click on a program in Files starts it with its own folder as the
            # current directory, as Windows Explorer does: dir.exe without arguments
            # lists its current directory, C:\cwdtest holds dir.exe and zz-cwd-marker.txt.
            self.run_cmd("files C:\\cwdtest &")
            fcw = self.window("Files - C:\\cwdtest")
            if self.check("files: opens C:\\cwdtest", fcw is not None):
                time.sleep(0.3)
                self.mouse_to(fcw["x"] + 1 + 236, fcw["y"] + 30 + 91)    # first row: dir.exe
                mon.dblclick()
                seen = ""
                for _ in range(10):
                    time.sleep(0.5)
                    out, _ = self.run_cmd("echo cwd-poll")
                    seen += out
                    if "file(s)" in seen:
                        break
                self.check("files: a program started by double-click runs in its own folder",
                           "zz-cwd-marker.txt" in seen, seen)
                mon.key("esc")
                self.window("Files - C:\\cwdtest", gone=True)

        # Screenshot capture: shell command + PrintScreen hotkey saving PNGs to C:\screenshots\
        if self.has_disk:
            out, ok_s = self.run_cmd("screenshot C:\\testshot.png", timeout=30)
            self.check("screenshot: shell command writes PNG to C:",
                       ok_s and "screenshot: saved C:\\testshot.png" in out, out)
            self.run_cmd("del C:\\testshot.png")
            mon.key("print")
            time.sleep(1.5)
            self.shot("2d-toast")
            out, ok_d = self.run_cmd("dir C:\\screenshots", timeout=30)
            m_shot = re.search(r"(shot_\d+_\d+(?:_\d+)?\.png)", out)
            self.shot_file = m_shot.group(1) if m_shot else None
            self.check("screenshot: PrintScreen saves PNG in C:\\screenshots\\",
                       ok_d and self.shot_file is not None, out)

        if self.serial_dead:
            return self._summary()

        if self.host:
            self.browser()
            if self.serial_dead:
                return self._summary()
        if self.has_disk:
            self.images((info.get("w", 0), info.get("h", 0)))
            if self.serial_dead:
                return self._summary()

        self.plasma()

        if self.serial_dead:
            return self._summary()

        self.ncscroll()

        if self.serial_dead:
            return self._summary()

        self.menus()

        if self.serial_dead:
            return self._summary()

        # The other programs: start them all, look at the result, measure.
        titles = {"clock": "Clock", "calc": "Calc", "paint": "Paint", "files": "Files", "browser": "Browser - Petra Browser - Start",
                  "edit readme.txt": "Edit - readme.txt", "monitor": "Resource Monitor", "plasma": "Plasma"}
        for prog, title in titles.items():
            self.run_cmd(prog + " &")
            self.check(f"{prog}: window appears", self.window(title) is not None)
            if self.serial_dead:
                return self._summary()
        time.sleep(2.0)
        self.shot("3-apps")
        self.wm()                               # reset the frame statistics
        time.sleep(4.0)
        stats = self.wm()
        fps = [w["title"] for w in stats["windows"] if "Plasma" in w["title"]]
        if "frames" in stats:
            print(f"     plasma running: {stats['frames'] / 4.0:.0f} composed frames/s, "
                  f"avg {stats['avg']:.2f} ms, max {stats['max']:.2f} ms per frame; title: {fps}")
        self.check("compositor keeps up while plasma animates", stats.get("frames", 0) >= 4 * 20, stats["raw"])
        for prog, title in reversed(list(titles.items())):
            mon.key("alt-f4")
            self.check(f"{prog}: Alt+F4 closes it", self.window(title, gone=True) is not None)
            if self.serial_dead:
                return self._summary()
        out, ok_ps = self.run_cmd("ps")
        self.check("no processes left", ok_ps and ".exe" not in out, out)
        self.shot("4-end")
        return self._summary()

    def part(self, names):
        """Only the named parts of the desktop checks (--only)."""
        info = self.wm()
        for name in names:
            if self.serial_dead:
                break
            if name == "images":
                self.images((info.get("w", 0), info.get("h", 0)))
            else:
                getattr(self, name)()
        return self._summary()

    def keystate(self):
        """tests/programs/keystate.c: the cost of GetAsyncKeyState, GetKeyState, GetKeyboardState and
        GetCursorPos, then their rules, with B held for 1 s and a click into its window."""
        ser, mon = self.ser, self.mon

        def wait(text, timeout=20):
            out = ser.read_until(re.compile(re.escape(text) + r"|keystate: FAIL[^\n]*\n"), timeout)
            return out is not None and text in out, out or ""

        out, ok = self.run_cmd("keystate &")    # it may print before or after the shell's next prompt
        if self.serial_dead:
            return
        if "keystate: ready" not in out:
            ok, more = wait("keystate: ready", 40)
            out += more
        for line in out.splitlines():
            if "ns per call" in line or "us after SetEvent" in line:
                print("     " + line.strip())
        self.check("keystate: MsgWaitForMultipleObjectsEx ends for an object, a message, a timer, a timeout",
                   "keystate: MsgWaitForMultipleObjectsEx: object, posted message, waitable timer, timeout ok" in out,
                   out.strip())
        w = self.window("Key State") if ok else None
        if not self.check("keystate: window opens with the focus", w and w is not True and "focus" in w["flags"],
                          out.strip()):
            return
        mon.cmd("sendkey b 1000", 0.25)
        ok, out = wait("keystate: GetAsyncKeyState ahead of the message queue ok")
        self.check("keystate: GetAsyncKeyState sees B before the thread reads its messages", ok, out.strip())
        ok, out = wait("keystate: GetKeyState and GetKeyboardState follow the messages read ok")
        self.check("keystate: GetKeyState and GetKeyboardState change when WM_KEYDOWN/WM_KEYUP are read", ok,
                   out.strip())
        if not ok or not wait("keystate: click")[0]:
            return
        moved = self.mouse_to(w["x"] + 1 + 60, w["y"] + 30 + 50)
        cur = self.wm().get("cursor", (-1, -1))
        mon.click()
        ok, out = wait(f"keystate: cursor {cur[0]},{cur[1]} ok")
        self.check("keystate: GetCursorPos and GetKeyState(VK_LBUTTON) during a click", moved and ok, out.strip())
        ok, out = wait("keystate: PASS")
        self.check("keystate: PASS", ok and self.window("Key State", gone=True) is not None, out.strip())

    def monitor(self):
        """Monitor shows the processes and the drives: the first row is the program started before
        it, and Delete ends that program."""
        mon = self.mon
        self.run_cmd("clock &")
        if not self.check("monitor: a program to end is running", self.window("Clock") is not None):
            return
        self.run_cmd("monitor &")
        w = self.window("Resource Monitor")
        if not self.check("monitor: opens beside another program", w is not None):
            return
        time.sleep(1.5)
        self.shot("2d-monitor-rows")
        seen = self.region(self.pixels(), w["x"] + 1, w["y"] + 30, w["cw"], w["ch"])
        colors = {seen[i:i + 3] for i in range(0, len(seen), 3)}
        self.check("monitor: draws the memory graph and the bars of the drives",
                   bytes((0x94, 0xE2, 0xD5)) in colors or bytes((0xF9, 0xE2, 0xAF)) in colors, f"{len(colors)} colours")
        mon.key("home")
        mon.key("delete")
        asked = self.window("End Task")
        self.check("monitor: Delete asks before it ends a program", asked is not None)
        mon.key("y")
        self.check("monitor: ends the selected program", self.window("Clock", gone=True) is not None)
        mon.key("esc")
        self.check("monitor: Escape closes it", self.window("Resource Monitor", gone=True) is not None)

    def terminals(self):
        """More than one terminal (kernel/gui/desktop.c, console.c, input.c, kmain.c): the menu entry
        Terminal opens a window with its own console, shell, current directory and keyboard input;
        its programs and their child processes write to it and read from it; the first terminal
        keeps the serial port; closing a terminal ends its program and gives its memory back.
        `term N` prints the screen of terminal N on the serial port."""
        ser, mon = self.ser, self.mon
        keys = {" ": "spc", ":": "shift-semicolon", "\\": "backslash", "\n": "ret", "-": "minus"}

        def typed(text):
            for ch in text:
                mon.key(keys.get(ch, "shift-" + ch.lower() if ch.isupper() else ch))

        def screen(n, want=None, timeout=30):
            """The text of terminal n; with want: until it contains want, at most timeout seconds."""
            end = time.time() + timeout
            while not self.serial_dead:
                ser.buf = ""
                ser.send(f"term {n}\r".encode())
                ser.send(b"echo zz-term-end\r")    # the dump may hold prompts: end at this line
                out = ser.read_until("\nzz-term-end\n", 30)
                if out is None or ser.read_until(PROMPT, 10) is None:
                    self.check(f"gui serial command timed out: term {n}", False, ser.buf)
                    if not self.resync():
                        self.serial_dead = True
                    return ""
                if want is None or want in out or time.time() > end:
                    return out
                time.sleep(0.5)
            return ""

        def quiet(seconds):
            """What the serial port (terminal 1) printed in the next `seconds`."""
            ser.read_until("\x00never\x00", seconds)
            out, ser.buf = ser.buf, ""
            return out

        def mem_line():
            out, ok = self.run_cmd("mem")
            m = re.search(r"\d+ KB free of .*", out)
            return m.group(0) if ok and m else None

        def open_terminal():
            mon.key("meta_l")
            time.sleep(0.5)
            mon.key("down")                     # the first menu entry: Terminal
            mon.key("ret")

        mem0 = mem_line()
        open_terminal()
        w = self.window("Terminal 2")
        if not self.check("terminals: the menu entry Terminal opens a second terminal with the focus",
                          w and w is not True and "focus" in w["flags"], str(w)):
            return
        out = screen(2, "terminal 2. Type 'help'.")
        self.check("terminals: the second terminal runs its own shell", "terminal 2. Type 'help'." in out, out)

        # Keys go to the focused terminal; its shell has its own current directory.
        ser.buf = ""
        typed("cd C:\\PetraOS\\system\\tcc\necho t2mark\n")
        stray = quiet(1.0)
        out = screen(2, "\nt2mark\n")
        self.check("terminals: keys typed in terminal 2 run there; its output is not in terminal 1",
                   re.search(r"> echo t2mark\nt2mark\n", out) and "t2mark" not in stray, out + "\n--- serial:\n" + stray)
        here, ok = self.run_cmd("cd")
        self.check("terminals: each shell has its own current directory",
                   ok and re.search(r"^  C:\\PetraOS\\system\\tcc$", out, re.M) and re.search(r"^  C:\\$", here, re.M)
                   and "Petra C:\\PetraOS\\system\\tcc> " in out, here + "\n--- terminal 2:\n" + out)

        # A program and its child processes write to the terminal that started them, and read its keys.
        typed("vmtest spawn 2\n")
        stray = quiet(2.0)
        out = screen(2, "vmtest: PASS", 90)
        self.check("terminals: a program in terminal 2 and its child processes print there",
                   "Hello, world!" in out and "vmtest: PASS" in out and "Hello, world!" not in stray,
                   out + "\n--- serial:\n" + stray)
        typed("input\n")
        if screen(2, "What is your name?", 30):
            typed("Bob\n")
        out = screen(2, "[input.exe exited", 30)
        self.check("terminals: a program in terminal 2 reads the keys typed there", "Hello, Bob!" in out, out)

        # System Diag in the menu types into the terminal that had the focus last: Up from
        # no selection is the first entry, then the menu wraps: Shut Down, Reboot, About, System Diag.
        mon.key("meta_l")
        time.sleep(0.5)
        for _ in range(5):
            mon.key("up")
        mon.key("ret")
        stray = quiet(2.0)
        out = screen(2, "PetraOS Bare-Metal Pre-Flight Diagnostics", 60)
        self.check("terminals: System Diag runs in the terminal that had the focus last",
                   "PetraOS Bare-Metal Pre-Flight Diagnostics" in out and "Pre-Flight" not in stray,
                   out + "\n--- serial:\n" + stray)
        screen(2, "Petra C:\\PetraOS\\system\\tcc>\n", 60)       # diag done: its prompt (trailing blank not printed) is the last line

        # Two terminals run at the same time; Ctrl+C ends the program of the focused one.
        typed("spin\n")
        screen(2, "looping forever", 30)
        out, ok = self.run_cmd("echo t1alive")
        ps, _ = self.run_cmd("ps")
        self.check("terminals: terminal 1 runs commands while a program runs in terminal 2",
                   ok and "\nt1alive\n" in out and "spin.exe" in ps, out + ps)
        mon.key("ctrl-c")
        out = screen(2, "0xC000013A", 30)
        self.check("terminals: Ctrl+C in terminal 2 ends its program", "^C" in out and "0xC000013A" in out, out)

        # Closing a terminal ends the program running in it and frees its console.
        typed("spin\n")
        screen(2, "looping forever", 30)
        mon.key("alt-f4")
        gone = self.window("Terminal 2", gone=True)
        end = time.time() + 30
        while not self.serial_dead:
            lst, ok = self.run_cmd("term")
            if "terminal 2:" not in lst or time.time() > end:
                break
            time.sleep(0.5)
        ps, _ = self.run_cmd("ps")
        self.check("terminals: Alt+F4 closes terminal 2, ends its program and frees its console",
                   gone and "terminal 2:" not in lst and "terminal 1:" in lst and "spin.exe" not in ps, lst + ps)

        # At most MAX_CONSOLES (8) terminals; one more is refused with a message.
        for n in range(2, 9):
            open_terminal()
            self.window(f"Terminal {n}")
        lst, _ = self.run_cmd("term")
        ser.buf = ""
        open_terminal()
        refused = ser.read_until("console: all 8 consoles are in use", 10) is not None
        self.check("terminals: 8 terminals open, a 9th is refused with a message",
                   refused and all(f"terminal {n}:" in lst for n in range(1, 9)), lst)
        time.sleep(3.5)                         # the message (a toast window) goes after 3 s
        for n in range(8, 1, -1):
            t = self.window(f"Terminal {n}")
            if not t or t is True:
                break
            if "focus" not in t["flags"]:
                self.mouse_to(t["x"] + 60, t["y"] + 14)
                mon.click()
            mon.key("alt-f4")
            self.window(f"Terminal {n}", gone=True)
        end = time.time() + 30
        while not self.serial_dead:
            lst, ok = self.run_cmd("term")
            if not any(f"terminal {k}:" in lst for k in range(2, 9)) or time.time() > end:
                break
            time.sleep(0.5)
        info = self.wm()
        term = [x for x in info["windows"] if x["title"].startswith("Terminal")]
        mem1 = mem_line()
        self.check("terminals: all further terminals closed; terminal 1 has the focus; no memory leaked",
                   len(term) == 1 and term[0]["title"] == "Terminal" and "focus" in term[0]["flags"] and
                   mem0 is not None and mem0 == mem1, f"{lst}\n{info['raw']}\nmem before {mem0}\nmem after  {mem1}")

        # Closing the first terminal only hides it (its shell keeps the serial port); the menu entry
        # Terminal then shows it again instead of opening another one.
        mon.key("alt-f4")
        hidden = self.window("Terminal")
        out, ok = self.run_cmd("echo t1hidden")
        open_terminal()
        time.sleep(1.0)
        info = self.wm()
        term = [x for x in info["windows"] if x["title"].startswith("Terminal")]
        self.check("terminals: closing terminal 1 hides it; the menu shows it again",
                   hidden and hidden is not True and "hidden" in hidden["flags"] and ok and "\nt1hidden\n" in out and
                   len(term) == 1 and "focus" in term[0]["flags"] and "hidden" not in term[0]["flags"],
                   f"{hidden}\n{info['raw']}")

    def cpu_busy(self, seconds):
        """Busy time of all CPUs over `seconds`, in percent of one CPU (shell command `cpus`)."""
        self.run_cmd("cpus")                    # starts a new measuring interval
        time.sleep(seconds)
        out, ok = self.run_cmd("cpus")
        idle = [int(m.group(1)) for m in re.finditer(r"^\s*\d+\s+\d+\s+(\d+)%", out, re.M)]
        return sum(100 - i for i in idle) if ok and idle else None

    def plasma(self):
        """plasma.exe alone: CPU use while it animates, and while it is minimised."""
        mon = self.mon
        self.run_cmd("plasma &")
        w = self.window("Plasma")
        if not self.check("plasma: window appears", w is not None) or self.serial_dead:
            return
        time.sleep(1.0)
        busy = self.cpu_busy(3.0)
        print(f"     plasma visible: {busy}% CPU busy (sum over all CPUs, shell command cpus, 3 s)")
        # the minimise button of a window without a maximise button: 40 pixels left of
        # the right edge (client width + 2 border pixels), in the middle of the 30-pixel title bar
        self.mouse_to(w["x"] + w["cw"] + 2 - 40, w["y"] + 15)
        mon.click()
        info = self.wm()
        mini = [x for x in info["windows"] if "Plasma" in x["title"] and "minimized" in x["flags"]]
        time.sleep(1.0)
        busy = self.cpu_busy(3.0)
        self.check("plasma: minimised, it stops drawing (CPUs together under 30% busy)",
                   bool(mini) and busy is not None and busy < 30, f"busy {busy}%, {info['raw']}")
        for _ in range(4):                      # Alt+Tab brings up the bottom window until it is Plasma
            p = [x for x in self.wm()["windows"] if "Plasma" in x["title"]]
            if not p or ("focus" in p[0]["flags"] and "minimized" not in p[0]["flags"]):
                break
            mon.key("alt-tab")
        mon.key("alt-f4")
        self.check("plasma: restored with Alt+Tab, Alt+F4 closes it", self.window("Plasma", gone=True) is not None)

    def browser(self):
        """The browser window against the HTTP server of tests/suite/nethost.py: a page
        load, a click on a link, Backspace (back), an address typed in the window."""
        mon = self.mon
        self.run_cmd("browser " + self.host.url("/html/index") + " &")
        w = self.window("Browser - Petra test page")
        self.check("browser: loads a page over HTTP; the window title is the page title", w is not None)
        if w is None or self.serial_dead:
            return
        self.shot("5-browser")
        # client origin = outer position + border (1) and title bar (30); when QuickJS is
        # built in, /html/index's <script> document.write("<p>SCRIPT-TEXT</p>") inserts one
        # paragraph above "next page", shifting its center from client y=71 to client y=100.
        has_qjs = os.path.exists(os.path.join(ROOT, "third_party", "quickjs-ng", "quickjs.h"))
        self.mouse_to(w["x"] + 1 + 40, w["y"] + 30 + (100 if has_qjs else 71))
        mon.click()
        self.check("browser: a click on a link opens its page", self.window("Browser - Second page") is not None)
        mon.key("backspace")
        self.check("browser: Backspace goes back", self.window("Browser - Petra test page") is not None)
        # Ctrl+L puts the keyboard in the address field; replace "index" with "page2"
        for key in ["ctrl-l", "end"] + ["backspace"] * 5 + list("page2") + ["ret"]:
            mon.key(key)
        self.check("browser: an address typed in the window opens the page",
                   self.window("Browser - Second page") is not None)
        self.shot("6-browser-page2")
        # Multi-tab: Ctrl+T opens a new start-page tab; Ctrl+W closes it and returns to Second page
        mon.key("ctrl-t")
        self.check("browser: Ctrl+T opens a new tab", self.window("Browser - Petra Browser - Start") is not None)
        mon.key("ctrl-w")
        self.check("browser: Ctrl+W closes the tab and restores previous tab",
                   self.window("Browser - Second page") is not None)
        mon.key("alt-f4")
        self.check("browser: Alt+F4 closes it", self.window("Browser - ", gone=True) is not None)
        self.browser_pages()
        self.browser_select()
        self.browser_background()
        # HTTPS modern HTML fixture: TLS 1.3 + CSS + table + async PNG image + Find bar + theme toggle
        ca_arg = "--ca C:\\test-ca.pem " if self.has_disk else "--no-ca "
        self.run_cmd(f"browser {ca_arg}{self.host.https_url('/html/modern')} &")
        wm = self.window("Browser - Modern HTML Test")
        self.check("browser: loads modern HTML fixture over HTTPS", wm is not None)
        if wm is not None and not self.serial_dead:
            time.sleep(1.5)                     # let async /img/dot.png fetch and paint
            self.shot("6b-browser-https-modern")
            mon.key("ctrl-f")
            for k in list("alpha"):
                mon.key(k)
            time.sleep(0.3)
            mon.key("esc")
            mon.key("ctrl-d")
            time.sleep(0.4)
            self.shot("6c-browser-light")
            mon.key("ctrl-d")
            mon.key("alt-f4")
            self.check("browser: HTTPS window closes cleanly after Find and theme toggle",
                       self.window("Browser - ", gone=True) is not None)
        if has_qjs and not self.serial_dead:
            # CSS Flexbox + QuickJS-NG DOM mutation + Promise + setTimeout(0) + document.title
            self.run_cmd(f"browser {ca_arg}{self.host.https_url('/html/js')} &")
            wj = self.window("Browser - JS Engine Test - OK")
            self.check("browser: executes JavaScript (DOM + Promise + timer) and renders Flexbox over HTTPS", wj is not None)
            if wj is not None and not self.serial_dead:
                time.sleep(0.5)
                self.shot("6d-browser-js-flex")
                mon.key("alt-f4")
                self.check("browser: JS/Flexbox window closes cleanly",
                           self.window("Browser - ", gone=True) is not None)

    def browser_select(self):
        """Text selection with the mouse, copy and paste on /html/select. The copied text is
        pasted behind the address and arrives at the server as the query."""
        mon, log = self.mon, self.host.http_log
        self.run_cmd("browser " + self.host.url("/html/select") + " &")
        w = self.window("Browser - Select test")
        if not self.check("browser: opens the page for text selection", w is not None):
            return

        query = [""]        # what follows /html/select in the address

        def drag(x0, x1, y):
            """Press at (x0, y) of the page area, release at (x1, y)."""
            ox, oy = w["x"] + 1, w["y"] + 30 + 44           # 44: the toolbar
            self.mouse_to(ox + x0, oy + y)
            mon.button(True)
            self.mouse_to(ox + x1, oy + y)
            mon.button(False)

        def pasted(paste_key):
            """Open /html/select?<clipboard>; the query the server received."""
            n = len(log)
            for key in ["ctrl-l", "end"] + ["backspace"] * len(query[0]) + \
                       ["shift-slash", paste_key, "ret"]:
                mon.key(key)
            end = time.time() + 15
            while time.time() < end:
                for path, _ in log[n:]:
                    if path.startswith("/html/select?"):
                        query[0] = path[len("/html/select"):]
                        self.window("Browser - Select test")
                        return path.partition("?")[2]
                time.sleep(0.2)
            return None

        drag(700, 1, 30)
        mon.key("ctrl-c")
        got = pasted("ctrl-v")
        self.check("browser: a drag selects text, Ctrl+C copies it, Ctrl+V pastes it", got == "leftmiddleright", str(got))
        drag(8, 700, 30)
        self.shot("6f-browser-select")
        mon.cmd("mouse_button 4", 0.15)                     # right button
        mon.cmd("mouse_button 0", 0.15)
        got = pasted("shift-insert")
        self.check("browser: a drag that starts on a link selects; right-click copies, Shift+Insert pastes",
                   got is not None and got.endswith("middleright"), str(got))
        self.mouse_to(w["x"] + 1 + 30, w["y"] + 30 + 44 + 90)
        mon.dblclick()
        mon.key("ctrl-insert")
        got = pasted("ctrl-v")
        self.check("browser: a double-click selects a word", got == "second-line", str(got))
        drag(700, 1, 30)
        mon.key("ctrl-equal")                               # zoom: the page is built again
        time.sleep(2)
        mon.key("ctrl-c")
        got = pasted("ctrl-v")
        self.check("browser: the selection stays when the zoom changes", got == "leftmiddleright", str(got))
        mon.key("ctrl-0")
        time.sleep(2)
        self.mouse_to(w["x"] + 1 + 20, w["y"] + 30 + 44 + 30)
        mon.click()
        self.check("browser: a click on a link of this page opens it", self.window("Browser - Second page") is not None)
        mon.key("alt-f4")
        self.check("browser: closes after text selection", self.window("Browser - ", gone=True) is not None)

    def browser_background(self):
        """The window is usable while a long page (/html/long) is built, and can be closed."""
        mon, log = self.mon, self.host.http_log

        def open_long():
            """Enter the address of the long page in the first tab; True when it was requested."""
            n = len(log)
            for key in ["ctrl-l", "end"] + ["backspace"] * 5 + list("long") + ["ret"]:
                mon.key(key)
            end = time.time() + 15
            while time.time() < end:
                if any(path == "/html/long" for path, _ in log[n:]):
                    time.sleep(1)
                    return True
                time.sleep(0.1)
            return False

        self.run_cmd("browser " + self.host.url("/html/page2") + " &")
        if not self.check("browser: opens the page before the long one", self.window("Browser - Second page") is not None):
            return
        requested = open_long()
        mon.key("ctrl-t")
        new_tab = self.window("Browser - Petra Browser - Start", timeout=60) is not None
        mon.key("ctrl-w")
        before = self.wm()["windows"]
        self.check("browser: a new tab opens and closes while a long page is built, the page before stays",
                   requested and new_tab and any("Browser - Second page" in w["title"] for w in before),
                   str([w["title"] for w in before]))
        self.check("browser: shows the long page when it is built", self.window("Browser - Long page", timeout=90) is not None)
        mon.key("backspace")
        self.window("Browser - Second page")
        requested = open_long()
        mon.key("alt-f4")
        self.check("browser: closes while a long page is built",
                   requested and self.window("Browser - ", gone=True, timeout=5) is not None)

    def browser_pages(self):
        """Several pages one after the other in one browser window, from a server that
        keeps connections open (/keep/ of tests/suite/nethost.py)."""
        mon, log = self.mon, self.host.keep_log

        def go(old, new):
            """Replace the end of the address: old -> new."""
            for key in ["ctrl-l", "end"] + ["backspace"] * len(old) + list(new) + ["ret"]:
                mon.key("slash" if key == "/" else key)

        def drawn(color, count, timeout=15):
            """Wait until at least count pixels of the screen have the color."""
            end = time.time() + timeout
            while time.time() < end:
                _, _, px = mon.grab(os.path.join(ROOT, "build", "browser-check.ppm"))
                if sum(px[i:i + 3] == color for i in range(0, len(px) - 2, 3)) >= count:
                    return True
            return False

        self.run_cmd("browser " + self.host.url("/keep/page") + " &")
        if not self.check("browser: opens a page with a style sheet file and an image",
                          self.window("Browser - Keep-alive page") is not None):
            return
        self.check("browser: applies the style sheet file", drawn(bytes((0, 0xC8, 0x64)), 10000))
        self.check("browser: draws the image", drawn(bytes((0, 0xC8, 0xC8)), 1000))
        self.shot("6e-browser-keep")
        self.check("browser: requests share connections",
                   {n for _, n in log} >= {"page", "style.css", "dot.png"} and len({c for c, _ in log}) < len(log), str(log))
        go("page", "drop")
        self.check("browser: opens a second page after one with an image",
                   self.window("Browser - Dropped connections") is not None)
        go("drop", "page")
        self.check("browser: repeats a request if the server has closed the connection",
                   self.window("Browser - Keep-alive page") is not None and any(not n for _, n in log), str(log))
        go("page", "flex")
        self.check("browser: lays out 18 nested flex containers", self.window("Browser - Nested flex") is not None)
        go("flex", "media")
        self.check("browser: opens a page with WebP, SVG and large text", self.window("Browser - Media page") is not None)
        self.check("browser: draws a WebP picture", drawn(bytes((0xC8, 0x64, 0)), 3500))      # the mouse pointer may cover a part
        self.check("browser: draws an SVG picture", drawn(bytes((0x64, 0, 0xC8)), 3500))
        self.shot("6f-browser-media")
        # Liberation Mono advances 0.6 em for each letter, Liberation Sans 0.222 em for an i: a line of ten
        # is 2.7 times as wide. The built-in font has one width for both lines.
        iw, ih, px = self.pixels()
        spans = []
        for color in (bytes((0xE0, 0, 0xE0)), bytes((0, 0, 0xE0))):
            xs = [i // 3 % iw for i in range(0, iw * ih * 3, 3) if px[i:i + 3] == color]
            spans.append(max(xs) - min(xs) if xs else 0)
        self.check("browser: draws text with the TrueType fonts (monospaced and proportional width)",
                   spans[0] > 300 and 2.5 < spans[0] / max(spans[1], 1) < 3.0, str(spans))
        go("keep/media", "limit/page")
        opened = self.window("Browser - Limited") is not None
        time.sleep(3)
        asked = [p for p, status in self.host.http_log if status == 429 and p.startswith("/limit/")]
        self.check("browser: stops requesting images from a server that answers 429",     # 2 threads load images
                   opened and 1 <= len(asked) <= 2, str(asked))
        mon.key("alt-f4")
        self.check("browser: closes after several pages", self.window("Browser - ", gone=True) is not None)

    WINDOW_BORDER = 1
    TITLE_HEIGHT = 30
    BYTES_PER_PIXEL = 3
    RESULT_TIMEOUT_SECONDS = 10
    BUTTON_NONE = 0
    BUTTON_LEFT = 1
    BUTTON_RIGHT = 2

    def _screen_pixel_rgb(self, sample_x, sample_y):
        image_width, image_height, screen_pixels = self.pixels()
        sample_offset = (sample_y * image_width + sample_x) * self.BYTES_PER_PIXEL
        return screen_pixels[sample_offset:sample_offset + self.BYTES_PER_PIXEL]

    def images(self, screen):
        """The image viewer window (apps/programs/images.c) with the pictures of C:\\img: zoom
        with the keyboard, the next picture, a file that is no picture, and a
        screenshot of this desktop, which is larger than the window."""
        mon = self.mon
        self.run_cmd("images C:\\img\\a.png &")
        w = self.window("Images - a.png (100%)")
        self.check("images: opens a PNG; a picture smaller than the window is shown at 100%", w is not None)
        if w is None or self.serial_dead:
            return

        TOOLBAR_BUTTON_Y = 22
        ZOOM_OUT_BUTTON_X = 167
        ZOOM_RESET_BUTTON_X = 219
        ZOOM_IN_BUTTON_X = 257
        HOVER_SAMPLE_OFFSET_X = 12
        HOVER_SAMPLE_Y = 12
        OUTSIDE_MARGIN_X = 40
        OUTSIDE_MARGIN_Y = 10
        LEAVE_SETTLE_SECONDS = 0.3

        # Hover across toolbar buttons and double-click '+' (2 rapid clicks -> 150% -> 200%).
        for button_x in (ZOOM_OUT_BUTTON_X, ZOOM_RESET_BUTTON_X, ZOOM_IN_BUTTON_X):
            self.mouse_to(
                w["x"] + self.WINDOW_BORDER + button_x,
                w["y"] + self.TITLE_HEIGHT + TOOLBAR_BUTTON_Y,
            )

        sample_x = w["x"] + self.WINDOW_BORDER + ZOOM_IN_BUTTON_X - HOVER_SAMPLE_OFFSET_X
        sample_y = w["y"] + self.TITLE_HEIGHT + HOVER_SAMPLE_Y
        hover_rgb = self._screen_pixel_rgb(sample_x, sample_y)
        mon.dblclick()
        self.check("images: toolbar hover + rapid double-click on '+' zooms to 200%",
                   self.window("Images - a.png (200%)") is not None)

        # Move pointer outside the window and verify TrackMouseEvent(TME_LEAVE) clears hover.
        self.mouse_to(w["x"] + w["cw"] + OUTSIDE_MARGIN_X, w["y"] + OUTSIDE_MARGIN_Y)
        time.sleep(LEAVE_SETTLE_SECONDS)
        left_rgb = self._screen_pixel_rgb(sample_x, sample_y)
        self.check("images: moving pointer outside window clears toolbar hover (WM_MOUSELEAVE)",
                   left_rgb != hover_rgb, f"hover={hover_rgb.hex()} left={left_rgb.hex()}")
        mon.key("1")
        self.window("Images - a.png (100%)")
        mon.key("equal")
        self.check("images: = zooms in to 150%", self.window("Images - a.png (150%)") is not None)
        mon.key("equal")
        mon.key("equal")
        self.check("images: twice more: 300%", self.window("Images - a.png (300%)") is not None)
        self.shot("7-images")
        for _ in range(4):
            mon.key("minus")
        self.check("images: - four times: 75%", self.window("Images - a.png (75%)") is not None)
        mon.key("right")
        self.check("images: Right opens the next picture of the folder", self.window("Images - b.png (100%)") is not None)
        mon.key("right")
        t = self.window("Images - bad.png")
        self.check("images: a file that is no picture: the window stays and names it",
                   t is not None and t["title"] == "Images - bad.png", str(t))
        mon.key("end")
        self.check("images: End opens the last picture", self.window("Images - h.ppm (100%)") is not None)
        if self.shot_file and not self.serial_dead:
            out, ok = self.run_cmd("images --info C:\\screenshots\\" + self.shot_file, timeout=120)
            want = f"PNG {screen[0]}x{screen[1]}, 24 bits, pixels "
            self.check("images: decodes the PNG that PrintScreen saved, at the size of the screen",
                       ok and want in out and "exited with code 0 " in out, out)
            mon.key("alt-f4")
            self.window("Images - ", gone=True)
            self.run_cmd("images C:\\screenshots\\" + self.shot_file + " &", timeout=120)
            t = self.window("Images - " + self.shot_file, timeout=60)
            m = re.search(r"\((\d+)%\)$", t["title"]) if t else None
            self.check("images: a picture larger than the window is scaled down to fit",
                       m is not None and 10 <= int(m.group(1)) < 100, str(t))
            self.shot("8-images-screenshot")
            mon.key("1")
            self.check("images: 1 shows it at 100%", self.window("Images - " + self.shot_file + " (100%)") is not None)
        mon.key("alt-f4")
        self.check("images: Alt+F4 closes it", self.window("Images - ", gone=True) is not None)

    def ncscroll(self):
        """compattest --ncscroll-gui: moving from client onto non-client scroll bar triggers
        WM_MOUSELEAVE without out-of-client WM_MOUSEMOVE, and clicking a scroll arrow posts
        WM_VSCROLL without leaking WM_LBUTTONUP into the client."""
        CLIENT_PROBE_OFFSET = 80
        ARROW_CENTER_OFFSET = 8
        THUMB_OFFSET_FROM_ARROW = 24
        DRAG_DELTA_Y = 10
        SETTLE_SECONDS = 0.15
        SHORT_SETTLE_SECONDS = 0.1
        BUTTON_LEFT_AND_RIGHT = self.BUTTON_LEFT | self.BUTTON_RIGHT

        monitor = self.mon
        self.run_cmd("compattest --ncscroll-gui &")

        window = self.window("NcScrollGuiTest")
        if not self.check("ncscroll-gui: test window appears", window is not None):
            return

        # Move inside client to arm TME_LEAVE, then onto the vertical scroll bar top arrow.
        self.mouse_to(window["x"] + CLIENT_PROBE_OFFSET, window["y"] + CLIENT_PROBE_OFFSET)
        time.sleep(SETTLE_SECONDS)
        arrow_x = window["x"] + self.WINDOW_BORDER + window["cw"] - ARROW_CENTER_OFFSET
        arrow_y = window["y"] + self.TITLE_HEIGHT + ARROW_CENTER_OFFSET
        self.mouse_to(arrow_x, arrow_y)
        time.sleep(SETTLE_SECONDS)
        monitor.click()
        time.sleep(SETTLE_SECONDS)

        # Start a thumb drag, press right button during drag, release left first then right:
        # neither release may leak WM_LBUTTONUP / WM_RBUTTONUP into the client.
        self.mouse_to(arrow_x, arrow_y + THUMB_OFFSET_FROM_ARROW)
        time.sleep(SHORT_SETTLE_SECONDS)
        monitor.cmd(f"mouse_button {self.BUTTON_LEFT}", SHORT_SETTLE_SECONDS)
        monitor.move(0, DRAG_DELTA_Y)
        monitor.cmd(f"mouse_button {BUTTON_LEFT_AND_RIGHT}", SHORT_SETTLE_SECONDS)
        monitor.cmd(f"mouse_button {self.BUTTON_RIGHT}", SHORT_SETTLE_SECONDS)
        monitor.cmd(f"mouse_button {self.BUTTON_NONE}", SETTLE_SECONDS)
        monitor.key("alt-f4")
        output = self.ser.read_until(
            re.compile(r"ncscroll-gui: (?:PASS|FAIL)[^\n]*\n"), self.RESULT_TIMEOUT_SECONDS
        ) or ""
        self.check("ncscroll-gui: leave on scroll bar and arrow click without client leak",
                   "ncscroll-gui: PASS" in output, output.strip())
        self.window("NcScrollGuiTest", gone=True)

    def _press_key_and_settle(self, key_name, settle_seconds):
        self.mon.key(key_name)
        time.sleep(settle_seconds)

    def _check_terminal_ignores_alt_key(self, settle_seconds):
        terminal_wm = self.wm()
        terminal_focused = any(window_info["title"] == "Terminal" and "focus" in window_info["flags"]
                               for window_info in terminal_wm["windows"])
        self.check("menu-gui: terminal regains focus before Alt+A check", terminal_focused,
                   terminal_wm["raw"])
        self._press_key_and_settle("alt-a", settle_seconds)
        terminal_output, terminal_ok = self.run_cmd("echo altcheck")
        self.check("menu-gui: Alt+A in terminal does not type a character",
                   terminal_ok and "altcheck" in terminal_output and "aecho" not in terminal_output,
                   terminal_output.strip())

    def _check_palette_ignores_alt_key(self, settle_seconds):
        self._press_key_and_settle("meta_l-spc", settle_seconds)
        palette_wm = self.wm()
        palette_windows = [window_info for window_info in palette_wm["windows"]
                           if window_info["title"] == "" and "focus" in window_info["flags"]]
        palette_unchanged = False

        if palette_windows:
            palette_window = palette_windows[0]
            before_image = self.pixels()
            self._press_key_and_settle("alt-a", settle_seconds)
            after_image = self.pixels()
            before_region = self.region(before_image, palette_window["x"], palette_window["y"],
                                        palette_window["cw"], palette_window["ch"])
            after_region = self.region(after_image, palette_window["x"], palette_window["y"],
                                       palette_window["cw"], palette_window["ch"])
            palette_unchanged = (before_image[:2] == after_image[:2] and
                                 before_region == after_region)

        self._press_key_and_settle("esc", settle_seconds)
        self.check("menu-gui: Alt+A in command palette leaves search text unchanged",
                   bool(palette_windows) and palette_unchanged, str(palette_windows))

    def menus(self):
        """compattest --menu-gui: menu bar press-drag-release, leaf hover, cascading submenu,
        Alt+F keyboard opening, and TrackPopupMenuEx(TPM_RETURNCMD)."""
        MENU_BAR_ITEM_OFFSET_X = 16
        MENU_BAR_ACTION_OFFSET_X = 72
        MENU_BAR_ITEM_OFFSET_Y = 11
        POPUP_FIRST_ITEM_OFFSET_X = 12
        POPUP_FIRST_ITEM_OFFSET_Y = 34
        POPUP_SECOND_ITEM_OFFSET_Y = 60
        SUBMENU_ITEM_OFFSET_X = 148
        DROPDOWN_TRIGGER_OFFSET_X = 190
        DROPDOWN_TRIGGER_OFFSET_Y = 72
        DROPDOWN_ITEM_OFFSET_X = 24
        DROPDOWN_ITEM_OFFSET_Y = 34
        CLIENT_CLICK_OFFSET_X = 180
        CLIENT_CLICK_OFFSET_Y = 120
        CONTEXT_ITEM_OFFSET_X = 24
        CONTEXT_ITEM_OFFSET_Y = 14
        OTHER_CLICK_OFFSET = 60
        SETTLE_SECONDS = 0.2

        monitor = self.mon
        self.run_cmd("compattest --menu-gui &")

        window = self.window("MenuGuiTest")
        other_window = self.window("MenuFocusOther")

        if not self.check("menu-gui: test windows appear",
                          window is not None and other_window is not None):
            return

        surface_x = window["x"] + self.WINDOW_BORDER
        surface_y = window["y"] + self.TITLE_HEIGHT
        menu_x = surface_x + MENU_BAR_ITEM_OFFSET_X
        action_x = surface_x + MENU_BAR_ACTION_OFFSET_X
        menu_y = surface_y + MENU_BAR_ITEM_OFFSET_Y

        # 1. Press-drag-release from '&File' into '&Open' selects Open without a second click.
        self.mouse_to(menu_x, menu_y)
        time.sleep(SETTLE_SECONDS)
        monitor.cmd(f"mouse_button {self.BUTTON_LEFT}", SETTLE_SECONDS)
        self.mouse_to(menu_x + POPUP_FIRST_ITEM_OFFSET_X, surface_y + POPUP_FIRST_ITEM_OFFSET_Y)
        time.sleep(SETTLE_SECONDS)
        monitor.cmd(f"mouse_button {self.BUTTON_NONE}", SETTLE_SECONDS)

        # 2. Click '&File', hover leaf '&Action' (must not run it), hover back to '&File',
        #    then open cascading '&More' -> '&SubItem'.
        self.mouse_to(menu_x, menu_y)
        time.sleep(SETTLE_SECONDS)
        monitor.click()
        time.sleep(SETTLE_SECONDS)
        self.mouse_to(action_x, menu_y)
        time.sleep(SETTLE_SECONDS)
        self.mouse_to(menu_x, menu_y)
        time.sleep(SETTLE_SECONDS)
        self.mouse_to(menu_x + POPUP_FIRST_ITEM_OFFSET_X, surface_y + POPUP_SECOND_ITEM_OFFSET_Y)
        time.sleep(SETTLE_SECONDS)
        self.mouse_to(surface_x + SUBMENU_ITEM_OFFSET_X, surface_y + POPUP_SECOND_ITEM_OFFSET_Y)
        time.sleep(SETTLE_SECONDS)
        monitor.click()
        time.sleep(SETTLE_SECONDS)

        # 3. Open '&File' with Alt+F (while child button has focus), Down, Enter -> '&Open'.
        for key_name in ("alt-f", "down", "ret"):
            self._press_key_and_settle(key_name, SETTLE_SECONDS)

        # 3b. Open '&File' drop-down and close it with F10, then again with Alt (no command).
        for key_name in ("alt-f", "f10", "alt-f", "alt"):
            self._press_key_and_settle(key_name, SETTLE_SECONDS)

        # 4. First F10 is consumed by the window (must not open bar); second F10 opens bar and
        #    third F10 closes it cleanly; bare Alt tap opens bar -> Down -> Down -> Enter.
        for key_name in ("f10", "f10", "f10", "alt", "down", "down", "ret"):
            self._press_key_and_settle(key_name, SETTLE_SECONDS)

        # 5. Button-down TrackPopupMenu stays open on button-up, then click '&DropItem'.
        drop_x = surface_x + DROPDOWN_TRIGGER_OFFSET_X
        drop_y = surface_y + DROPDOWN_TRIGGER_OFFSET_Y
        self.mouse_to(drop_x, drop_y)
        time.sleep(SETTLE_SECONDS)
        monitor.click()
        time.sleep(SETTLE_SECONDS)
        self.mouse_to(drop_x + DROPDOWN_ITEM_OFFSET_X, drop_y + DROPDOWN_ITEM_OFFSET_Y)
        time.sleep(SETTLE_SECONDS)
        monitor.click()
        time.sleep(SETTLE_SECONDS)

        # 6. Right-click the client area to open TrackPopupMenuEx(TPM_RETURNCMD) and pick '&Context'.
        client_x = surface_x + CLIENT_CLICK_OFFSET_X
        client_y = surface_y + CLIENT_CLICK_OFFSET_Y
        self.mouse_to(client_x, client_y)
        time.sleep(SETTLE_SECONDS)
        monitor.cmd(f"mouse_button {self.BUTTON_RIGHT}", SETTLE_SECONDS)
        monitor.cmd(f"mouse_button {self.BUTTON_NONE}", SETTLE_SECONDS)
        self.mouse_to(client_x + CONTEXT_ITEM_OFFSET_X, client_y + CONTEXT_ITEM_OFFSET_Y)
        time.sleep(SETTLE_SECONDS)
        monitor.click()
        time.sleep(SETTLE_SECONDS)

        # 7. Open '&File', then click another window: the clicked window keeps focus.
        self.mouse_to(menu_x, menu_y)
        time.sleep(SETTLE_SECONDS)
        monitor.click()
        time.sleep(SETTLE_SECONDS)
        self.mouse_to(other_window["x"] + OTHER_CLICK_OFFSET,
                      other_window["y"] + OTHER_CLICK_OFFSET)
        time.sleep(SETTLE_SECONDS)
        monitor.click()
        time.sleep(SETTLE_SECONDS)
        wm_after_click = self.wm()
        focused_titles = [window_info["title"] for window_info in wm_after_click["windows"]
                          if "focus" in window_info["flags"]]
        self.check("menu-gui: clicking another window dismisses menu without stealing focus",
                   focused_titles == ["MenuFocusOther"], f"focused={focused_titles}")

        # 8. Ctrl+Alt+S must not emit WM_CHAR; first Alt+F4 is ignored and must not arm Alt tap;
        #    second Alt+F4 closes MenuGuiTest.
        self.mouse_to(client_x, client_y)
        time.sleep(SETTLE_SECONDS)
        monitor.click()
        time.sleep(SETTLE_SECONDS)
        self._press_key_and_settle("ctrl-alt-s", SETTLE_SECONDS)
        self._press_key_and_settle("alt-f4", SETTLE_SECONDS)
        monitor.key("alt-f4")
        output = self.ser.read_until(
            re.compile(r"menu-gui: (?:PASS|FAIL)[^\n]*\n"), self.RESULT_TIMEOUT_SECONDS
        ) or ""
        self.check("menu-gui: drag, hover, cascade, keyboard, dropdown, and context menu pass",
                   "menu-gui: PASS" in output, output.strip())
        self.window("MenuGuiTest", gone=True)

        self._check_terminal_ignores_alt_key(SETTLE_SECONDS)
        self._check_palette_ignores_alt_key(SETTLE_SECONDS)

    def _summary(self):
        passed = sum(1 for _, ok in self.results if ok)
        failed = [name for name, ok in self.results if not ok]
        return passed, failed


# Parts of the desktop checks that run by themselves with --only
GUI_PARTS = ("keystate", "terminals", "browser", "images", "plasma", "monitor", "ncscroll", "menus")
