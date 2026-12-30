"""Checks on the console: commands, and what their output must and must not contain."""
import os, re, zlib

from common import NIC_MODELS, ROOT
from ntfs_image import NTFS_BIG_RUNS, ntfs_wof_xpress_content, ntfs_wof_lzx_content
from pictures import image_files


def _petra_version_banner():
    with open(os.path.join(ROOT, "kernel", "core", "kernel.h"), encoding="utf-8") as f:
        m = re.search(r'#define\s+PETRA_VERSION\s+"([^"]+)"', f.read())
    if not m:
        raise RuntimeError("PETRA_VERSION not found in kernel/core/kernel.h")
    return "PetraOS " + m.group(1)


def base_tests(esp):
    """(command, [(wait_for_text, bytes_to_send), ...], [must contain], [must not contain])"""
    readme_size = os.path.getsize(os.path.join(esp, "readme.txt"))
    ver_banner = _petra_version_banner()
    return [
        ("ver", [], [ver_banner], []),
        ("dmesg", [], ["PetraOS: kernel at", "smp:"], ["PANIC"]),
        ("lspci", [], ["[ECAM seg 0", "host bridge"], ["PANIC"]),
        ("lspci -v", [], ["[ECAM seg 0", "BAR"], ["PANIC"]),
        ("diag", [], ["PetraOS Bare-Metal Pre-Flight Diagnostics", "ACPI:", "MCFG=ok"], ["PANIC"]),
        ("gpu", [], ["AMD RX 6900 XT"], ["PANIC"]),
        ("audio", [], ["Intel HD Audio", "48000 Hz"], ["PANIC", "no audio output hardware"]),
        ("audiotest", [], ["WASAPI active render endpoints: 1", "WASAPI Reset zeroed clock position ok",
                           "WinMM waveOutGetNumDevs: 1",
                           "audiotest: PASS", "exited with code 0 "], ["FAIL", "PANIC"]),
        ("mmtest", [], ["mmtest:", "leaked=0 -> PASS"], ["FAIL", "PANIC"]),
        ("gputest", [], ["gputest:", "leaked=0 -> PASS"], ["FAIL", "PANIC"]),
        ("nvgpu", [], ["no NVIDIA GPU detected"], ["PANIC"]),
        ("nvtest", [], ["nvtest:", "0 failed"], ["FAIL", "PANIC"]),
        ("wifi", [], ["no supported Wi-Fi adapter detected"], ["PANIC"]),
        ("wifitest", [], ["wifitest:", "0 failed"], ["FAIL", "PANIC"]),
        ("dir C:\\PetraOS\\system", [], ["hello.exe", "mylib.dll", "readme.txt", "file(s)"], []),
        ("hello", [], ["Hello, world!", "[hello.exe exited with code 0 "], []),
        ('args one "two three"', [], ["argv[1] = [one]", "argv[2] = [two three]", "exited with code 3 "], []),
        ("cat readme.txt", [], ["PetraOS test disk", "genuine Windows x64 PE files", "exited with code 0 "], []),
        ("cat missing.txt", [], ["cat: cannot open missing.txt (error 2)", "exited with code 1 "], []),
        ("dir.exe", [], [f"{'readme.txt':<12s} {readme_size:10d}", "file(s)", "exited with code 0 "], []),
        ("colors", [], ["15 white", "colors: original attribute restored", "exited with code 0 "], []),
        ("input", [("What is your name? ", b"Mike\r")], ["Hello, Mike!", "exited with code 0 "], []),
        ("echo hist_alpha", [], ["hist_alpha"], []),
        ("echo " + "w" * 90, [], ["w" * 90], []),
        ("draft_xyz\x1b[A\x1b[A", [], ["\nhist_alpha\n"], ["not a command"]),
        ("\x1b[A\x1b[A\x1b[B\x1b[B\x1b[A", [], ["\nhist_alpha\n"], ["not a command"]),
        ("heap", [], ["primes below 10000: 1229", "last 5: 9931 9941 9949 9967 9973",
                      "sum: 5736396", "heap: memset/memcpy/memmove of apps\\shared\\mini.h: 2208 cases equal the byte loop",
                      "heap: ok", "exited with code 0 "], ["FAIL"]),
        ("mandel", [], ["mandel: total iterations = 76524", "exited with code 0 "], []),
        ("dlltest", [], ["add(2, 40) = 42", 'greeting() = "Hello from mylib.dll!"', "attached() = 1",
                         "same module as the static import: yes", "dlltest: all ok", "exited with code 0 "], []),
        ("fixed", [], ["module base = 0x0000000140000000", "exited with code 0 "], []),
        ("crash", [], ["crash: writing through a NULL pointer", "access violation", "0xC0000005",
                       "call stack:"], ["still alive", "PANIC"]),
        ("crash fastfail", [], ["fast fail (code 7) at RIP", "call stack:", "      crash.exe+0x", "0xC0000409"],
         ["still alive", "PANIC"]),
        ("unimpl", [], ["unimpl: calling GetTapeStatus", "unimplemented API", "GetTapeStatus", "0xC0000139"],
         ["GetTapeStatus returned", "PANIC"]),
        ("spin", [("looping forever", b"\x03")], ["^C", "0xC000013A"], ["PANIC"]),
        ("peinfo hello.exe", [], ["ExitProcess", "WriteFile", ".text"], ["MISSING"]),
        ("peinfo syncstress.exe", [], ["EnterCriticalSection             ntdll.dll"], ["MISSING"]),
        ("peinfo unimpl.exe", [], ["GetTapeStatus                    MISSING"], []),
        ("peinfo mylib.dll", [], ["greeting", "add"], []),
        ("peinfo wow64test.exe", [], ["PE32", "ucrtbase.dll"], ["MISSING", "PANIC"]),
        ("peinfo readme.txt", [], [], ["PANIC"]),
        ("nosuchprogram", [], ["not a command"], []),
        ("hello", [], ["Hello, world!"], []),          # still works after the faults above
        # network stack without a network card: loopback interface, ICMP, resolver, Winsock
        ("net", [], ["lo    loopback, 127.0.0.1/8", "sockets", "dropped:"], ["PANIC"]),
        ("ping 127.0.0.1 2", [], ["reply from 127.0.0.1: seq=2", "2 sent, 2 received"], ["PANIC"]),
        ("nslookup localhost", [], ["localhost: 127.0.0.1"], ["PANIC"]),
        # threads blocked in recv, accept and select are killed with their process
        ("sockblock", [("3 threads blocked in recv, accept and select", b"\x03")], ["^C", "0xC000013A"],
         ["FAIL", "PANIC"]),
        # TLS crypto + X.509 self-test (RFC test vectors, no network needed)
        ("httpget --selftest-tls", [], ["httpget: tls selftest PASS", "exited with code 0 "], ["FAIL", "PANIC"]),
        # the browser's HTML layout without the network: its built-in start page as text
        ("browser --dump about:home", [], ["title: Petra Browser - Start", "Web & HTTPS Test Sites",
                                           "* https://example.com/ - IANA example domain (HTTPS)", "[____________]", "[Search]",
                                           "  Shortcuts: Ctrl+L address bar, Ctrl+T/W/Tab tabs, Ctrl+F find in page, F5",
                                           "[10] http://127.0.0.1/", "browser: 33 lines, 10 links", "exited with code 0 "],
         ["PANIC", "unimplemented"]),
        ("browser --dump https://secure.example/", [], ["browser: error: DNS lookup failed: host 'secure.example' not found",
                                                        "exited with code 1 "], ["PANIC", "unimplemented"]),
    ]


def net_tests(args, host, disk):
    """(command, [must contain], [must not contain], timeout): loopback sockets in
    every configuration; with a network card, DHCP, ARP, ICMP, DNS, TCP and UDP
    against the servers of tests/suite/nethost.py, which the guest reaches at 10.0.2.2."""
    bad = ["FAIL", "PANIC", "unimplemented"]
    t = [("nettest loop -timeout 240",
          ["nettest: bulk transfer of 4194304 bytes",
           "nettest: many small sends (2000 messages, Nagle and TCP_NODELAY) ok",
           "nettest: slow receiver (512 KB into 32 KB window, pattern checked) ok",
           "nettest: socket buffer 4194304 bytes (2 MB queued without blocking) ok",
           "nettest: PASS"], bad, 300)]
    if not host:
        return t
    names = {"petra-test.example": "plain A record", "cname.example": "CNAME chain",
             "wrongid.example": "reply with a wrong ID first"}
    big = "/data/7/3000000"
    n_big, sha_big = host.http_expected(big)
    chunked = "/redirect/302/3/chunked/3/300000"
    page = host.url("/html/index")
    n_chk, sha_chk = host.http_expected(chunked)
    tls_ca = "--ca C:\\test-ca.pem" if disk else "--no-ca"
    t += [
        # every QEMU model interrupts (MSI-X, MSI, or INTx for the 82540EM), none is polled
        ("net", ["eth0", NIC_MODELS[args.nic], "link up", "10.0.2.15", "DHCP", "interrupt "],
         ["PANIC", "interrupt polled", ", 0 taken"], 30),
        ("ping 10.0.2.2 3", ["3 sent, 3 received"], ["PANIC"], 30),
        (f"net dns 10.0.2.2:{host.dns_port}", [], ["PANIC"], 30),
    ]
    t += [(f"nettest resolve {name} 10.0.2.2", ["nettest: PASS"], bad, 60) for name in names]
    t += [
        ("nettest resolve trunc.example none", ["nettest: PASS"], bad, 60),
        ("nettest resolve nosuch.example none", ["nettest: PASS"], bad, 60),
        ("nslookup petra-test.example", ["10.0.2.2"], ["PANIC"], 60),
        (host.nettest_host_cmd("10.0.2.2", "-name petra-test.example -timeout 280"),
         ["nettest: hash-verified 8388608-byte download and upload ok", "nettest: PASS"], bad, 340),
        (f"httpget {host.url(chunked)}", [f"httpget: {n_chk} bytes in", "sha256 " + sha_chk],
         ["httpget: error", "PANIC"], 120),
        (f"httpget {host.url('/status/404')}", ["httpget: error: HTTP status 404"], ["PANIC"], 60),
        (f"httpget {host.url('/stall/1/100000/60')} -t 3", ["httpget: error: time-out: no data for 3 s"], ["PANIC"], 60),
        # QEMU's user network on Windows does not answer SYNs to a closed host port: refused or time-out
        (f"httpget http://10.0.2.2:{host.closed_port}/", [f"httpget: error: connection to 10.0.2.2:{host.closed_port} "],
         ["PANIC"], 60),
        ("httpget http://nosuch.example/", ["httpget: error: name nosuch.example not found"], ["PANIC"], 60),
        # browser: fetch, redirects, chunked body, HTML to text (80 columns), link addresses
        (f"browser --dump {page}",
         [f"url: {page}", "status: 200", "title: Petra test page", "Browser test",
          'First paragraph with bold, italic and code; entities: <tag> & "quoted" AB',
          "dash... end.", "alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu xi omicron",
          "pi rho sigma tau upsilon phi chi psi omega: this sentence is longer than one", "line of 80 characters.", "* one", "* two root link", "1. first", "2. second",
          "  pre   keeps", "    spaces", "absolute dots fragment only secure", "[img: a picture]",
          f"[1] {host.url('/html/page2')}", f"[2] {host.url('/data/1/10')}", "[3] http://10.0.2.2:1/abs?q=1&r=2",
          f"[4] {host.url('/up/y')}", "[5] https://secure.example/", "browser: 25 lines, 5 links"],
         ["SCRIPT-TEXT", "COMMENT-TEXT", "color: red", "omicron pi", "browser: error", "PANIC", "unimplemented"], 60),
        (f"browser --dump {host.url('/redirect/302/2/html/page2')}",
         [f"url: {host.url('/html/page2')}", "title: Second page", "Page two",
          "This page was sent with chunked transfer encoding. back to the first page",
          f"[1] {page}", "browser: 3 lines, 1 link"], ["1 links", "browser: error", "PANIC"], 60),
        (f"browser --dump {host.url('/status/404')}", ["status: 404", "status 404", "browser: 1 line, 0 links"],
         ["browser: error", "PANIC"], 60),
        (f"browser --dump {host.url('/loop')}", ["browser: error: Too many HTTP redirects"], ["PANIC"], 60),
        ("browser --dump http://nosuch.example/", ["browser: error: DNS lookup failed: host 'nosuch.example' not found"], ["PANIC"], 60),
        # HTTPS (TLS 1.3 + TLS 1.2 fallback, SNI + SAN verification), gzip, HTTP->HTTPS redirect, modern HTML
        (f"httpget {host.https_url('/html/page2')} {tls_ca}",
         ["httpget: 185 bytes in", "sha256 a42556db1d646db813940c62d46a296ea38c966765245a6c173a6332ad7a723f"],
         ["httpget: error", "PANIC"], 60),
        (f"httpget {host.https12_url('/html/page2')} {tls_ca}",
         ["httpget: 185 bytes in", "sha256 a42556db1d646db813940c62d46a296ea38c966765245a6c173a6332ad7a723f"],
         ["httpget: error", "PANIC"], 60),
        (f"httpget {host.https_url('/html/page2', 'petra-tls.example')} {tls_ca}",
         ["httpget: 185 bytes in", "sha256 a42556db1d646db813940c62d46a296ea38c966765245a6c173a6332ad7a723f"],
         ["httpget: error", "PANIC"], 60),
        (f"httpget {host.https_badhost_url('/html/page2')} {tls_ca}",
         ["httpget: error: TLS handshake failed: certificate verification failed: hostname mismatch"],
         ["PANIC"], 60),
        (f"browser --dump {host.url('/gzip/html/page2')}",
         ["title: Second page", "Page two", "This page was sent with chunked transfer encoding.",
          "browser: 3 lines, 1 link"], ["browser: error", "PANIC"], 60),
        (f"browser --dump {tls_ca} {host.url('/redirect-https-ok')}",
         ["url: https://10.0.2.2:", "title: Second page", "Page two", "browser: 3 lines, 1 link"],
         ["browser: error", "PANIC"], 60),
        (f"browser --dump {tls_ca} {host.https_url('/html/modern')}",
         ["url: https://10.0.2.2:", "title: Modern HTML Test", "Modern HTML Fixture",
          'Entities: "quoted" - (c) 2026 EUR10 <-->', "Name | Value", "Alpha | 100", "Beta | 200",
          "[img: test-dot]", "Bottom Section", "browser: 17 lines, 0 links"],
         ["HIDDEN-CSS-TEXT", "HIDDEN-ATTR-TEXT", "browser: error", "PANIC"], 60),
    ]
    if os.path.exists(os.path.join(ROOT, "third_party", "quickjs-ng", "quickjs.h")):
        t += [
            (f"browser --dump --js {tls_ca} {host.https_url('/html/js')}",
             ["title: JS Engine Test - OK", "CSS Flexbox + QuickJS Test", "JS-DOM-UPDATED",
              "PROMISE-OK+TIMER-OK", "CREATED-NODE-OK", "DOCWRITE-OK"],
             ["UNMODIFIED", "WAITING", "browser: error", "PANIC"], 60),
        ]
    if disk:
        t += [
            (f"httpget {host.url(big)} C:\\dl.bin -q", [f"httpget: {n_big} bytes in", "sha256 " + sha_big],
             ["httpget: error", "PANIC"], 240),
            ("dir C:\\dl.bin", [f"{n_big} bytes"], ["dir:"], 30),
            ("del C:\\dl.bin", [], ["del:"], 30),
            # CA-verified TLS 1.3 (300 KB chunked), CA-verified TLS 1.2, untrusted rejection & --insecure override
            (f"httpget {host.https_url(chunked)} --ca C:\\test-ca.pem --tls13-only",
             [f"httpget: {n_chk} bytes in", "sha256 " + sha_chk], ["httpget: error", "PANIC"], 120),
            (f"httpget {host.https12_url('/html/page2')} --ca C:\\test-ca.pem",
             ["httpget: 185 bytes in", "sha256 a42556db1d646db813940c62d46a296ea38c966765245a6c173a6332ad7a723f"],
             ["httpget: error", "PANIC"], 60),
            (f"httpget {host.https_untrusted_url('/html/page2')} --ca C:\\test-ca.pem",
             ["httpget: error: TLS handshake failed: certificate verification failed: certificate issuer is not trusted"],
             ["PANIC"], 60),
            (f"httpget {host.https_untrusted_url('/html/page2')} --ca C:\\test-ca.pem --insecure",
             ["httpget: 185 bytes in", "sha256 a42556db1d646db813940c62d46a296ea38c966765245a6c173a6332ad7a723f"],
             ["httpget: error", "PANIC"], 60),
            (f"browser --dump --ca C:\\test-ca.pem {host.https_url('/html/modern')}",
             ["title: Modern HTML Test", "Name | Value", "Alpha | 100", "Beta | 200"],
             ["HIDDEN-CSS-TEXT", "HIDDEN-ATTR-TEXT", "browser: error", "PANIC"], 60),
        ]
    return t


def tcc_tests(esp, disk):
    """(command, [must contain], [must not contain], timeout): the TinyCC driver
    apps/programs/tcc.c and, with TinyCC on the boot volume (build.cmd copies it to
    build\\esp\\tcc if petra setup has fetched it), the folders of X: and
    compiling C: in memory from X:, and to an .exe on the disk if there is one."""
    bad = ["FAIL", "PANIC", "unimplemented"]
    t = [("tcc -h", ["usage: tcc [options] file...", "exited with code 0 "], bad, 30)]
    if not os.path.exists(os.path.join(esp, "tcc", "libtcc.dll")):
        return t + [("tcc -v", ["tcc: libtcc.dll not found", "exited with code 1 "], bad, 30)]
    fib = os.path.getsize(os.path.join(esp, "tcc", "examples", "fib.c"))
    t += [
        # the system volume's folders: listing, "..", a file three levels down, errors
        ("dir C:\\PetraOS\\system\\", ["tcc", "<DIR>", "hello.exe"], ["dir:"], 30),
        ("dir C:\\PetraOS\\system\\tcc", ["include", "examples", "<DIR>", "libtcc.dll", "1 file(s)", "4 dir(s)"], ["dir:"], 30),
        ("dir C:\\PetraOS\\system\\tcc\\include\\sys\\..\\..\\EXAMPLES", [f"{'fib.c':<24s} {fib:11d} bytes"], ["dir:"], 30),
        ("cat C:\\PetraOS\\system\\tcc\\include\\sec_api\\sys\\timeb_s.h", ["_ftime_s", "exited with code 0 "], bad, 30),
        ("dir C:\\PetraOS\\system\\tcc\\nosuch\\x", ["dir: C:\\PetraOS\\system\\tcc\\nosuch: not found"], ["bytes"], 30),
        ("cat C:\\PetraOS\\system\\tcc\\include", ["cat: cannot open", "exited with code 1 "], bad, 30),
        ("tcc -v", ["compiler in C:\\PetraOS\\system\\tcc\\libtcc.dll", "exited with code 0 "], bad, 30),
        ("tcc -run C:\\PetraOS\\system\\tcc\\examples\\fib.c 20", ["fib(20) = 6765", "tcc.exe exited with code 0 "], bad, 120),
        ("tcc -o C:\\PetraOS\\system\\none.exe C:\\PetraOS\\system\\tcc\\nosuch.c", ["nosuch.c' not found", "exited with code 1 "], ["PANIC"], 30),
    ]
    if not disk:
        return t
    return t + [
        # -v: the driver reports how many absolute pointers it corrected (the 4 entries of g_words)
        ("tcc -v -Wall -o C:\\tcctest.exe C:\\tcctest.c",
         ["tcc: 4 absolute pointers corrected for image base 0x140000000", "tcc.exe exited with code 0 "],
         bad + ["error", "warning"], 120),
        ("C:\\tcctest.exe 5 x", ["tcctest: 3 args, sizeof(void *) = 8", "tcctest: PASS", "exited with code 5 "], bad, 60),
        ("tcc -run C:\\tcctest.c 9", ["tcctest: 2 args", "tcctest: PASS", "tcc.exe exited with code 9 "], bad, 120),
        ("del C:\\tcctest.exe", [], ["del:"], 30),
    ]


def image_tests(disk):
    """(command, [must contain], [must not contain], timeout): images.exe without
    a window. With a disk: every picture of image_files() must decode to exactly
    the expected pixels."""
    bad = ["PANIC", "unimplemented"]
    t = [("images --info C:\\PetraOS\\system\\nosuch.png", ["images: C:\\PetraOS\\system\\nosuch.png: error: the file cannot be opened", "exited with code 1 "], bad, 30),
         ("images --info C:\\PetraOS\\system\\readme.txt", ["error: not a PNG, JPEG, BMP, GIF, PPM or PGM file", "exited with code 1 "], bad, 30)]
    if not disk:
        return t
    files = image_files()
    for group in (("a.png", "b.png", "c.png"), ("d.bmp", "e.gif", "h.ppm"), ("f.jpg", "f_o6.jpg", "g.jpg")):
        t.append(("images --info " + " ".join("C:\\img\\" + n for n in group),
                  [f"images: C:\\img\\{n}: {files[n][1]}" for n in group] + ["exited with code 0 "], bad + ["error"], 60))
    t.append(("images --info C:\\img\\bad.png C:\\img\\a.png",
              ["images: C:\\img\\bad.png: error: the PNG header is missing", "images: C:\\img\\a.png: PNG 40x30", "exited with code 1 "], bad, 30))
    t += [
        ("recorder --selftest C:\\rec_test.webm",
         ["recorder: OK C:\\rec_test.webm (320x180, 12 VP9 + 12 Opus,", "exited with code 0 "], bad + ["FAIL"], 60),
        ("player --info C:\\rec_test.webm",
         ["player: OK 320x180", "video=12/12 audio=12/12", "exited with code 0 "], bad + ["FAIL"], 60),
        ("del C:\\rec_test.webm", [], ["del:"], 30),
    ]
    return t


def ntfs_read_tests(big):
    """readtest.exe on W:\\big.bin (contents `big`): the CRC-32 of what the
    ReadFile calls or the mapped view return must equal the CRC-32 of the same
    bytes computed here. The cases cover odd offsets, lengths and buffer
    alignments, single ReadFile calls larger than one disk command (2 MB),
    ranges across run boundaries and the sparse run, the end of the file and
    the ValidDataLength tail, many 72-byte reads, and a mapped view."""
    size = len(big)
    b1 = NTFS_BIG_RUNS[0][0] * 4096                     # end of the first run
    b3 = sum(n for n, _ in NTFS_BIG_RUNS[:3]) * 4096    # end of the third run
    cases = [                                           # offset, length, chunk, buffer alignment
        (0, size, 1 << 20, 0),
        (0, size, size, 0),
        (123457, 9000001, 1000003, 1),
        (511, 6291459, 3145729, 8),
        (b1 - 777, b3 - b1 + 5777, b3 - b1 + 5777, 0),
        (size - 9000, 20000, 4099, 4),
        (1000001, 72 * 3000, 72, 12),
    ]
    t = []
    for off, n, chunk, align in cases:
        got = big[off:off + n]
        t.append((f"readtest W:\\big.bin {off} {n} {chunk}+{align}",
                  [f"readtest: {len(got)} bytes at {off}: crc32 {zlib.crc32(got):x}"], ["FAIL", "PANIC"], 300))
    off, n = 5 * 65536, 3000000
    t.append((f"readtest -map W:\\big.bin {off} {n}",
              [f"readtest: {n} bytes at {off}: crc32 {zlib.crc32(big[off:off + n]):x}"], ["FAIL", "PANIC"], 300))
    # WOF (CompactOS) read-only decompression: XPRESS4K (multi-chunk + raw tail) and LZX (verbatim + uncompressed)
    wx = ntfs_wof_xpress_content()
    wl = ntfs_wof_lzx_content()
    for fname, body, slice_off, slice_len in [
        ("W:\\wof_xpress.bin", wx, 3000, 6500),
        ("W:\\wof_lzx.bin", wl, 30000, 5500),
    ]:
        t.append((f"readtest {fname} 0 {len(body)} 4096+0",
                  [f"readtest: {len(body)} bytes at 0: crc32 {zlib.crc32(body):x}"], ["FAIL", "PANIC"], 120))
        sub = body[slice_off:slice_off + slice_len]
        t.append((f"readtest {fname} {slice_off} {slice_len} 1337+3",
                  [f"readtest: {slice_len} bytes at {slice_off}: crc32 {zlib.crc32(sub):x}"], ["FAIL", "PANIC"], 120))
        t.append((f"readtest -map {fname} 0 {len(body)}",
                  [f"readtest: {len(body)} bytes at 0: crc32 {zlib.crc32(body):x}"], ["FAIL", "PANIC"], 120))
    return t


def machine_tests(args, disk, esp, has_ntfs=False, ntfs_big=None):
    """(command, [must contain], [must not contain], timeout): the checks of
    multiple CPUs, AVX state, threads, large memory, exFAT disk, and NTFS W:
    (on a second NVMe controller when there is an exFAT disk, else on SATA)."""
    mb = args.bigmem
    t = [
        ("cpus", [f"{args.smp} CPU"], ["PANIC"], 30),
        ("threads", ["threads: PASS"], ["FAIL", "PANIC"], 300),
        ("schedtest", ["schedtest: PASS"], ["FAIL", "PANIC"], 300),
        ("apibench", ["apibench: QueryPerformanceCounter:", "apibench: PASS"], ["FAIL", "PANIC", "unimplemented"], 120),
        ("syncstress", ["syncstress: critical sections", "syncstress: SRW lock",
                        "syncstress: condition variables", "syncstress: WaitOnAddress",
                        "syncstress: init-once", "syncstress: FLS and GetTickCount64 after EnumDisplayMonitors ok",
                        "syncstress: TLS", "syncstress: SList",
                        "syncstress: QueryPerformanceCounter order across threads ok",
                        "syncstress: thread pool", "syncstress: PASS"],
         ["FAIL", "PANIC", "unimplemented"], 180),
        ("heapstress", ["heapstress: 8000 live blocks of 16 KB and 20 KB, then VirtualAlloc ok",
                        "heapstress: HeapReAlloc through 100 B, 100 KB, 5 MB, 50 B ok",
                        "heapstress: 64 rounds of 8 MB HeapAlloc(HEAP_ZERO_MEMORY) + HeapFree ok",
                        "heapstress: 4 threads x 6000 HeapAlloc/HeapFree, blocks freed across threads ok",
                        "heapstress: PASS"],
         ["FAIL", "PANIC", "unimplemented"], 300),
        # without AVX in the CPU model the program reports SKIP and passes
        ("avx", ["avx: PASS"] + (["AVX enabled", "state preserved"] if args.cpu == "max" else []),
         ["FAIL", "PANIC"], 180),
        ("matmul", ["matmul: PASS"], ["FAIL", "PANIC"], 300),
        ("exctest", ["exctest: C++ exceptions/RAII/rethrow ok", "exctest: SEH", "exctest: setjmp/longjmp ok",
                     "exctest: hardware faults", "exctest: PASS"], ["FAIL", "PANIC", "unimplemented"], 180),
        ("compattest", ["compattest: ntdll/pe/forwarders ok", "compattest: msvcrt/env/bcrypt ok",
                        "compattest: registry ok", "compattest: valloc/threadpool/iocp ok",
                        "compattest: createprocess/pipe ok", "compattest: winsock2 ok",
                        "compattest: gui/clipboard/controls ok",
                        "compattest: round2/pathcch/icon/dir/ntdll ok",
                        "compattest: reported failures ok", "compattest: ring 3 helpers ok",
                        "compattest: pipe/net/gui regressions ok",
                        "compattest: timerqueue/dinput8/xaudio ok", "compattest: PASS"],
         ["FAIL", "PANIC", "unimplemented"], 180),
        ("sectest", ["sectest: PathMatchSpecW ok", "sectest: named-pipe PIDs and impersonation ok",
                     "sectest: CreateWellKnownSid ok", "sectest: PrivilegeCheck and AuthzAccessCheck ok",
                     "sectest: CertVerifyTimeValidity ok", "sectest: DPAPI and CryptProtectMemory ok",
                     "sectest: SetConsoleCtrlHandler ok", "sectest: SuspendThread and QueueUserAPC ok",
                     "sectest: security descriptors ok", "sectest: DLL dirs and mitigations ok",
                     "sectest: PASS"],
         ["FAIL", "PANIC", "unimplemented"], 90),
        (f"bigmem {mb}", ["bigmem: PASS", "VirtualProtect of one page inside the region ok",
                          "decommit and recommit across a 2 MB boundary ok",
                          "reserved-region commit and VAD gap checks ok"] +
         (["wake latency during VirtualAlloc:"] if mb >= 64 else []) +
         (["more than 4 GB in use: ok"] if mb > 4096 else []),
         ["FAIL", "PANIC"], 600),
        # committed memory gets its pages on first use (page fault, system calls, 4 threads on the same pages)
        ("vmtest", ["refused (error 8) ok", "one byte written: ", "of unused pages: ", "VirtualLock of 6 MB",
                    "one byte of a small commit written", "write into and read from unused pages ok",
                    "4 threads on the same unused pages ok", "memory and commit returned after VirtualFree ok",
                    "vmtest: PASS"], ["FAIL", "PANIC"], 300),
        # fixed tables: more entries than before (256 files, 8 searches, 64 mappings, 512 GDI objects, 64 DCs, 128 threads);
        # a full table fails the call, is logged once and is counted by "limits". The table of memory regions
        # (4096 before) grows up to 262144 entries
        ("limtest", ["600 open files ok", "40 file searches ok", "150 file mappings with a view each ok",
                     "1500 GDI objects ok", "150 device contexts ok", "300 threads at the same time ok", "10000 memory regions ok", "limtest: PASS"], ["FAIL", "PANIC", "limits:"], 120),
        ("limtest full", ["limits: limtest.exe: the table of open files is full (", "open files (error 4), and usable",
                          "limits: limtest.exe: the table of memory regions is full (262144 entries)",
                          "reservations of memory regions (error 8), and usable", "limtest: PASS"], ["FAIL", "PANIC"], 300),
        ("limits", ["limtest.exe (pid ", ", ended)", "open files   FULL 1 times", "262144 of 262144 memory regions   FULL 1 times",
                    "GDI objects"], ["PANIC"], 30),
        # "perf": a measurement of a fixed time, and one around a program whose system calls it must list
        ("perf 1", ["perf: measuring for 1 s", "s measured, ", "Kernel lock: held ", "Woken threads, time until they ran: ",
                    "Timeouts: on time ", "Page faults: ", "Disk ", "Screen: ", "System calls: ", "dmesg save"], ["PANIC"], 30),
        ("perf start", ['perf: measuring until "perf stop"'], ["PANIC"], 10),
        ("limtest bench", ["limtest: PASS"], ["FAIL", "PANIC"], 120),
        ("perf stop", ["PostThreadMessageW                  100000", "PeekMessageW                        100000",
                       "CreateSolidBrush                     10000", "The calls that waited most:", "WAITED"], ["PANIC", "no measurement"], 30),
        ("perf stop", ["perf: no measurement is running"], ["PANIC"], 10),
        # Samples of ring 3: matmul computes and ends before the report, which must name it and its EXE.
        ("perf start", ['perf: measuring until "perf stop"'], ["PANIC", "no memory for the samples"], 10),
        ("matmul", ["matmul: PASS"], ["FAIL", "PANIC"], 300),
        ("perf stop", ["Where programs compute", "matmul.exe (pid", "ended): ", "by DLL: matmul.exe",
                       "Changes of memory mappings that empty the address cache"], ["PANIC"], 30),
        ("vmtest spawn 5", ["start and exit of hello.exe: median", "vmtest: PASS"], ["FAIL", "PANIC"], 120),
    ]
    if disk and os.path.exists(os.path.join(esp, "SQLiteDB", "sqlite3.dll")):   # placed there by the user, not fetched
        t.append(("sqlitetest --dll C:\\PetraOS\\system\\SQLiteDB\\sqlite3.dll", ["sqlitetest: PASS"], ["FAIL", "PANIC", "unimplemented"], 120))
    if disk:
        mandel_size = os.path.getsize(os.path.join(esp, "mandel.exe"))
        disk_want = ["exFAT volume"] + (["W: NTFS volume (off"] if has_ntfs else [])
        disk_forbid = ['W: NTFS volume "PetraNTFS"'] if has_ntfs else []
        t += [
            ("disk", disk_want, disk_forbid, 30),
            ("dir C:\\", ["readme.txt", "big.bin", "bin"], ["dir:"], 30),
            ("disktest C:\\test", ["free space back to the start", "disktest: PASS"], ["FAIL", "PANIC"], 300),
            ("disktest -big C:\\big.bin", ["above 4 GB) ok", "across the 4 GB boundary ok", "disktest: PASS"],
             ["FAIL", "PANIC"], 300),
            ("maptest C:\\map.bin 16", ["writable view are in the file ok", "maptest: PASS"], ["FAIL", "PANIC"], 300),
            # a read-only view of a 4.5 GB file (more than the RAM) is read on first use
            ("vmtest map C:\\big.bin", ["view of 4500 MB", "system calls read view pages not used before ok",
                                         "equal ReadFile", "gave the memory back ok", "vmtest: PASS"], ["FAIL", "PANIC"], 300),
            ("crttest C:\\crttest.tmp", ["crttest: heap reclamation ok", "crttest: FILE I/O ok",
                                         "crttest: PASS", "crttest: atexit ok"], ["FAIL", "PANIC", "unimplemented"], 180),
            ("cpptest C:\\cpptest.tmp", ["cpptest: threads/sync/thread_local ok", "cpptest: PASS"],
             ["FAIL", "PANIC", "unimplemented"], 180),
            ("privacy add C:\\privparent\\inner", ["privacy: added protected prefix C:\\privparent\\inner"], ["PANIC"], 30),
            ("sectest --rename-priv", ["sectest: protected parent rename check ok", "sectest: PASS"],
             ["FAIL", "PANIC", "unimplemented"], 60),
            ("privacy remove C:\\privparent\\inner", ["privacy: removed protected prefix C:\\privparent\\inner"], ["PANIC"], 30),
            ("mdtest C:\\mdtest.tmp", ["mdtest: ALL PASS"],
             ["FAIL", "PANIC", "unimplemented"], 180),
            ("wow64test", ["=== wow64test (32-bit x86 PE32) ===", "wow64child ok code=77 ptr=4",
                           "WOW64TEST PASS", "exited with code 0 "],
             ["FAIL", "PANIC", "unimplemented"], 120),
            ("wow64cpp", ["wow64cpp: RTTI ok", "wow64cpp: exceptions ok",
                          "WOW64CPP PASS", "exited with code 0 "],
             ["FAIL", "PANIC", "unimplemented"], 60),
            ("wow64test --crash", ["wow64test: intentional NULL write", "access violation", "0xC0000005"],
             ["PANIC"], 30),
            ("wow64gui", ["exited with code 0 "], ["FAIL", "PANIC", "unimplemented"], 60),
            ("cat C:\\wow64gui.out", ["WOW64GUI PASS", "exited with code 0 "], ["FAIL", "PANIC"], 30),
            ("del C:\\wow64gui.out", [], ["del:"], 30),
            ("infertest C:\\infer.bin", ["infertest: PASS"], ["FAIL", "PANIC", "unimplemented"], 300),
            ("ggufbench C:\\moe.gguf", ["petragpu.dll", "GGUF v3 arch=qwen3moe", "ggufbench: PASS"],
             ["FAIL", "PANIC", "unimplemented"], 180),
            ("gpu3dprobe", ["gpu3dprobe: live=0", "Test A (GFX0 VMID1): PASS",
                            "Test B (MEC0 VMID1 Shader): PASS", "gpu3dprobe: ALL PASS"],
             ["FAIL", "PANIC", "unimplemented"], 60),
        ]
        if os.path.exists("build/esp/vulkan_radeon.dll"):
            t += [
                ("vkdemo --headless", ["vkdemo: GPU='AMD Radeon RX 6900 XT", "type=DISCRETE_GPU",
                                       "vkdemo: ACO compiled GFX10.3 VS+FS pipeline OK",
                                       "vkdemo: headless render complete", "exited with code 0 "],
                 ["FAIL", "PANIC"], 120),
                ("vkdemo --frames 2", ["vkdemo: Win32 surface ready",
                                       "vkdemo: ACO compiled GFX10.3 VS+FS pipeline OK",
                                       "vkdemo: rendered 2 hardware 3D frames", "exited with code 0 "],
                 ["FAIL", "PANIC"], 120),
                ("vkdemo --dll vulkan-1.dll --headless", ["vkdemo: loaded vulkan-1.dll",
                                       "vkdemo: headless render complete", "exited with code 0 "],
                 ["FAIL", "PANIC"], 120),
            ]
        if os.path.exists("build/esp/vulkan_radeon.dll") and os.path.exists("build/esp/d3d11.dll"):
            t += [
                ("d3d11demo --headless", ["d3d11demo: DXGI adapter='AMD Radeon RX 6900 XT",
                                          "d3d11demo: D3D11 device ready",
                                          "d3d11demo: headless render complete", "exited with code 0 "],
                 ["FAIL", "PANIC", "unimplemented"], 120),
                ("d3d11demo --frames 2", ["d3d11demo: D3D11 swapchain ready",
                                          "d3d11demo: rendered 2 D3D11 frames OK", "exited with code 0 "],
                 ["FAIL", "PANIC", "unimplemented"], 120),
                ("d3d11demo --d3d9 --frames 2", ["d3d11demo: D3D9 adapter='AMD Radeon RX 6900 XT",
                                                 "d3d11demo: rendered 2 D3D9 frames OK", "exited with code 0 "],
                 ["FAIL", "PANIC", "unimplemented"], 120),
            ]
        t += [
            ("petrallm --selftest", ["petrallm --selftest: PASS", "BatchSyscall=PASS",
                                     "batch with invalid descriptor rejected ok",
                                     "unfenced batch and unissued fence ok",
                                     "WriteVram and IB ok", "VMID1..7 isolation checks ok",
                                     "GPU kernels SKIP (no AMD GPU)"],
             ["FAIL", "PANIC", "unimplemented"], 60),
            ("petrallm --selftest --force-tsc",
             ["petrallm --selftest: PASS", "BatchSyscall=PASS"] +
             (["(TSC)", "code: AVX2 build (x86-64-v3)"] if args.cpu == "max"
              else ["AVX2/FMA/F16C SKIP", "code: baseline build (x86-64)"]),
             ["FAIL", "PANIC", "unimplemented"], 60),
            ("petrallm --selftest --baseline-code",
             ["code: baseline build (x86-64)", "petrallm --selftest: PASS", "BatchSyscall=PASS"],
             ["FAIL", "PANIC", "unimplemented"], 60),
            ("copy C:\\PetraOS\\system\\mandel.exe C:\\bin", [f"{mandel_size} bytes copied"], [], 30),
            ("C:\\bin\\mandel", ["mandel: total iterations = 76524", "exited with code 0 "], [], 60),
            ("C:", ["C:\\"], ["cd:"], 10),
            ("cat readme.txt", ["PetraOS test disk", "exited with code 0 "], [], 30),
            ("cd bin", ["C:\\bin"], ["cd:"], 10),
            ("mandel.exe", ["[mandel.exe exited with code 0 "], [], 60),
            ("del mandel.exe", [], ["del:"], 30),
            ("dir", ["0 file(s)"], ["mandel"], 30),
            ("cd \\", ["C:\\"], [], 10),
            ("zip c C:\\ziptest.zip C:\\PetraOS\\system\\readme.txt C:\\tcctest.c",
             ["zip: created C:\\ziptest.zip (2 file(s)", "exited with code 0 "], ["error", "PANIC"], 60),
            ("zip l C:\\ziptest.zip", ["readme.txt", "tcctest.c", "2 file(s)", "exited with code 0 "], ["error", "PANIC"], 30),
            ("zip t C:\\ziptest.zip", ["zip: verified 2 file(s)", "0 error(s)", "exited with code 0 "], ["FAIL", "PANIC"], 60),
            ("zip x C:\\ziptest.zip C:\\zipout",
             ["zip: extracted 2 file(s)", "exited with code 0 "], ["error", "PANIC"], 60),
            ("cat C:\\zipout\\readme.txt", ["PetraOS", "exited with code 0 "], ["cannot open", "PANIC"], 30),
            ("del C:\\ziptest.zip", [], ["del:"], 30),
            ("del C:\\zipout\\readme.txt", [], ["del:"], 30),
            ("del C:\\zipout\\tcctest.c", [], ["del:"], 30),
            ("rmdir C:\\zipout", [], ["rmdir:"], 30),
            # Assistant, privacy tags, UI automation and sandboxes
            ("privacy", ["W:\\*", "C:\\private"], ["PANIC"], 30),
            ("aitest", ["aitest: PASS (0 failures)", "exited with code 0 "], ["FAIL:", "PANIC"], 90),
            # Compatibility diagnostics and the TCC shim workflow
            ("unimpl", ["called unimplemented API KERNEL32.dll!GetTapeStatus", "exited with code 3221225785 "], ["PANIC"], 30),
            ("diagapp", ["unimpl.exe", "KERNEL32.dll!GetTapeStatus", "Call stack (.pdata)", "Recent Win32 syscalls"], ["PANIC"], 30),
        ]
        if os.path.exists(os.path.join(esp, "tcc", "libtcc.dll")):
            t += [
                ("shimfix --auto --ret 0", ["installed shim C:\\PetraOS\\shims\\kernel32_shim.dll", "exited with code 0 "], ["FAIL", "PANIC"], 60),
                ("unimpl", ["exited with code 0 "], ["called unimplemented API", "PANIC"], 30),
                ("del C:\\PetraOS\\shims\\kernel32_shim.dll", [], ["del:"], 30),
                ("del C:\\PetraOS\\shims\\kernel32_shim.c", [], ["del:"], 30),
            ]
        t += [
            # Transactional sandboxes (tx run / diff / discard / commit)
            ("aitest --tx-setup", ["aitest: tx setup ok", "exited with code 0 "], ["PANIC"], 30),
            ("tx run aitest --tx-work", ["+1 created, ~1 modified, -1 deleted, 1 net blocked"], ["FAIL:", "PANIC"], 60),
            ("aitest --tx-check-untouched", ["UNTOUCHED before commit", "STILL EXISTS before commit", "ABSENT before commit", "exited with code 0 "], ["FAIL:", "PANIC"], 30),
            ("tx diff 1", ["+ CREATE", "~ MODIFY", "- DELETE"], ["unknown transaction", "PANIC"], 30),
            ("tx discard 1", ["discarded all staged changes"], ["cannot discard", "PANIC"], 30),
            ("aitest --tx-check-untouched", ["UNTOUCHED before commit", "exited with code 0 "], ["FAIL:", "PANIC"], 30),
            ("tx run aitest --tx-work", ["+1 created, ~1 modified, -1 deleted, 1 net blocked"], ["FAIL:", "PANIC"], 60),
            ("tx commit 2", ["committed 3 change(s) to C:"], ["REFUSED", "failed", "PANIC"], 30),
            ("aitest --tx-check-committed", ["updated after tx commit", "materialized after tx commit", "deleted after tx commit", "exited with code 0 "], ["FAIL:", "PANIC"], 30),
        ]
    if has_ntfs:
        ntfs_dev = "sata1" if not disk else f"nvme{0 if args.usb_disk else 1}"
        t += [
            # NTFS (W:) must be genuinely unmounted by default at boot until explicitly enabled.
            ("dir W:\\", ["dir:"], ["big.bin", "hello.txt", "PANIC"], 30),
            ("privacy w: on", ["mounted READ-ONLY (this session)"], ["no NTFS", "PANIC"], 30),
            ("disk", [f'W: NTFS volume "PetraNTFS" ({ntfs_dev}, READ-ONLY)'], ["PANIC"], 30),
        ]
        t += ntfs_read_tests(ntfs_big)
        t += [
            # views of the read-only NTFS volume read on first use; a child's 2 threads read every byte
            ("vmtest map W:\\big.bin", ["system calls read view pages not used before ok", "equal ReadFile",
                                         "gave the memory back ok", "vmtest: PASS"], ["FAIL", "PANIC"], 300),
            ("vmtest mapall W:\\big.bin", [f"read all {len(ntfs_big)} bytes of the view: equal to ReadFile ok",
                                            "child process read every byte of a view ok", "vmtest: PASS"],
             ["FAIL", "PANIC"], 300),
            ("dir W:\\", ["big.bin", "hello.txt", "many", "test.cmd", "sub", "READ-ONLY"], ["dir:"], 30),
            ("dir W:\\many", ["f000.txt", "f019.txt", "f059.txt", "f079.txt", "f119.txt", "120 file(s)"], ["ghost.txt", "dir:"], 30),
            ("cat W:\\many\\f000.txt", ["many-file-000", "exited with code 0 "], ["FAIL", "PANIC"], 30),
            ("cat W:\\many\\F019.TXT", ["many-file-019", "exited with code 0 "], ["FAIL", "PANIC"], 30),
            ("cat W:\\many\\f059.txt", ["many-file-059", "exited with code 0 "], ["FAIL", "PANIC"], 30),
            ("cat W:\\many\\f060.txt", ["many-file-060", "exited with code 0 "], ["FAIL", "PANIC"], 30),
            ("cat W:\\many\\f119.txt", ["many-file-119", "exited with code 0 "], ["FAIL", "PANIC"], 30),
            ("cat W:\\many\\ghost.txt", ["error 2", "exited with code 1 "], ["PANIC"], 30),
            ("cat W:\\many\\f999.txt", ["exited with code 1 "], ["PANIC"], 30),
            ("cat W:\\hello.txt", ["Hello from read-only NTFS W!", "exited with code 0 "], ["FAIL", "PANIC"], 30),
            ("cat W:\\sub\\nested.txt", ["NTFS_FRAG_HEAD", "NTFS_FRAG_TAIL_OK", "exited with code 0 "],
             ["FAIL", "PANIC"], 30),
            ("W:\\test.cmd", ["ntfs_script_ok", _petra_version_banner()], ["not a command", "PANIC"], 30),
            ("mkdir W:\\nope", ["mkdir:", "read-only"], ["PANIC"], 30),
            ("copy C:\\PetraOS\\system\\readme.txt W:\\nope.txt", ["copy:", "read-only"], ["bytes copied", "PANIC"], 30),
            ("del W:\\hello.txt", ["del:", "read-only"], ["PANIC"], 30),
            # Turn W: back off and verify buffers are reclaimed and W: is inaccessible again.
            ("privacy w: off", ["OFF (unmounted)"], ["PANIC"], 30),
            ("dir W:\\", ["dir:"], ["big.bin", "hello.txt", "PANIC"], 30),
        ]
    return t
