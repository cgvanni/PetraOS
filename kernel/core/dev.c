/* dev.c -- opt-in LAN development and remote test server (Dev Mode).
 *
 * Lifecycle:
 *   - Disabled at boot. Started only by "dev on [port] [--allow-hw]".
 *   - One kernel thread ("devd") accepts one authenticated TCP client at a time.
 *   - Authentication uses HMAC-SHA256 over a 16-byte random challenge. The key
 *     comes from C:\PetraOS\dev.key if present and valid (8..128 bytes), otherwise a
 *     random session token is generated and printed on the local console.
 *   - PUT writes only to C: (checked after vfs_full normalization), writes to
 *     a temporary file, verifies SHA-256, and renames into place.
 *   - EXEC runs on a short-lived worker thread attached to a hidden console
 *     whose output is captured through a non-blocking ring sink so the network
 *     thread can stream output and handle ABORT (Ctrl+C) concurrently.
 *   - Hardware-modifying commands (every "gpu" command that is not on the list
 *     of read-only ones, reboot, shutdown), DEV_OP_RELOAD, and PUT to *.efi or
 *     C:\boot\* are rejected over LAN unless --allow-hw was given to "dev on".
 *     "dev" and "reload" are always rejected via EXEC. The shell applies this
 *     to every line that a remote client caused (shell_remote_reject in kmain.c):
 *     the EXEC line, each line of a script it runs, and a line typed at a local
 *     console after input was injected with DEV_OP_INPUT. The desktop refuses
 *     "Restart" and "Shut down" on injected input.
 */
#include "dev.h"
#include "kexec.h"
#include "file32.h"
#include "net.h"
#include "gui.h"
#include "amdgpu.h"
#include "nvgpu.h"
#include "pe.h"

/* Provided by kmain.c to execute one command line on the caller's console. */
u32 shell_exec_dev(const char *line);

/* ----------------------------------------------------------- SHA-256 / HMAC */

typedef struct DevSha256 {
    u32 h[8];
    u64 total;
    u8 buf[64];
    u32 len;
} DevSha256;

static const u32 k_sha256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u,
};

static __inline u32 ror32(u32 v, u32 n) { return (v >> n) | (v << (32u - n)); }

static void sha256_block(DevSha256 *s, const u8 b[64])
{
    u32 w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((u32)b[i * 4] << 24) | ((u32)b[i * 4 + 1] << 16) | ((u32)b[i * 4 + 2] << 8) |
               b[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        u32 s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u32 a = s->h[0], bb = s->h[1], c = s->h[2], d = s->h[3];
    u32 e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        u32 S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        u32 ch = (e & f) ^ (~e & g);
        u32 t1 = h + S1 + ch + k_sha256[i] + w[i];
        u32 S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        u32 maj = (a & bb) ^ (a & c) ^ (bb & c);
        u32 t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = bb;
        bb = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += bb;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

static void sha256_init(DevSha256 *s)
{
    s->h[0] = 0x6a09e667u;
    s->h[1] = 0xbb67ae85u;
    s->h[2] = 0x3c6ef372u;
    s->h[3] = 0xa54ff53au;
    s->h[4] = 0x510e527fu;
    s->h[5] = 0x9b05688cu;
    s->h[6] = 0x1f83d9abu;
    s->h[7] = 0x5be0cd19u;
    s->total = 0;
    s->len = 0;
}

static void sha256_update(DevSha256 *s, const void *data, usize n)
{
    const u8 *p = (const u8 *)data;
    s->total += n;
    while (n > 0) {
        if (s->len == 0 && n >= 64) {
            sha256_block(s, p);
            p += 64;
            n -= 64;
        } else {
            usize take = 64 - s->len;
            if (take > n) {
                take = n;
            }

            memcpy(s->buf + s->len, p, take);
            s->len += (u32)take;
            p += take;
            n -= take;

            if (s->len == 64) {
                sha256_block(s, s->buf);
                s->len = 0;
            }
        }
    }
}

static void sha256_final(DevSha256 *s, u8 out[32])
{
    u64 bits = s->total * 8;
    u8 pad = 0x80;
    sha256_update(s, &pad, 1);
    u8 z = 0;
    while (s->len != 56) {
        sha256_update(s, &z, 1);
    }
    u8 lenb[8];
    for (int i = 0; i < 8; i++) {
        lenb[i] = (u8)(bits >> (56 - i * 8));
    }
    sha256_update(s, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4 + 0] = (u8)(s->h[i] >> 24);
        out[i * 4 + 1] = (u8)(s->h[i] >> 16);
        out[i * 4 + 2] = (u8)(s->h[i] >> 8);
        out[i * 4 + 3] = (u8)s->h[i];
    }
}

static void hmac_sha256(const u8 *key, usize klen, const u8 *msg, usize mlen, u8 out[32])
{
    u8 kblk[64], ipad[64], opad[64], inner[32];
    memset(kblk, 0, sizeof kblk);

    if (klen > 64) {
        DevSha256 ks;
        sha256_init(&ks);
        sha256_update(&ks, key, klen);
        sha256_final(&ks, kblk);
    } else if (klen > 0) {
        memcpy(kblk, key, klen);
    }

    for (int i = 0; i < 64; i++) {
        ipad[i] = kblk[i] ^ 0x36u;
        opad[i] = kblk[i] ^ 0x5cu;
    }
    DevSha256 s;
    sha256_init(&s);
    sha256_update(&s, ipad, 64);
    sha256_update(&s, msg, mlen);
    sha256_final(&s, inner);

    sha256_init(&s);
    sha256_update(&s, opad, 64);
    sha256_update(&s, inner, 32);
    sha256_final(&s, out);
}

static int ct_eq32(const u8 a[32], const u8 b[32])
{
    u8 diff = 0;
    for (int i = 0; i < 32; i++) {
        diff |= (u8)(a[i] ^ b[i]);
    }
    return diff == 0;
}

/* ----------------------------------------------------------- module state */

#define DEV_KEY_MAX       128
#define DEV_EXEC_RING_SZ  65536u
#define DEV_EXEC_RING_MSK (DEV_EXEC_RING_SZ - 1u)
#define DEV_TMP_REL       "\\.__dev_tmp.bin"
#define DEV_TMP_FULL      "C:\\.__dev_tmp.bin"

static volatile int s_dev_on;      /* 1 while listener is requested active */
static volatile int s_dev_running; /* 1 while devd thread is alive */
static int s_dev_allow_hw;         /* 1 if --allow-hw was given to dev on */
static u16 s_dev_port = DEV_DEFAULT_PORT;
static int s_listen_sock = -1;
static int s_client_sock = -1;
static u32 s_client_ip;
static int s_key_from_file;
static char s_dev_key[DEV_KEY_MAX + 1];
static usize s_dev_key_len;
static u64 s_conn_ok, s_conn_fail, s_ops_done;

/* Exec worker coordination (at most one active EXEC at a time). */
typedef struct DevExecState {
    char cmd[512];
    int con_id;
    volatile int done;
    u32 exit_code;
    u8 *ring; /* DEV_EXEC_RING_SZ bytes */
    volatile u32 head, tail;
    volatile u64 dropped;
} DevExecState;

static DevExecState *s_active_exec;

static volatile u32 s_inject_seq;  /* events injected by DEV_OP_INPUT */
static volatile u64 s_inject_tick; /* g_ticks of the last one */
static u8 s_inject_buttons;        /* mouse buttons currently held by injection */

int dev_is_on(void) { return s_dev_on && s_dev_running; }

int dev_allow_hw(void) { return s_dev_on && s_dev_running && s_dev_allow_hw; }

u32 dev_inject_seq(void) { return s_inject_seq; }

int dev_injected_within(u64 ticks) { return s_inject_seq != 0 && g_ticks - s_inject_tick <= ticks; }

void dev_note_inject(void)
{
    s_inject_tick = g_ticks;
    s_inject_seq++;
}

/* Every event of DEV_OP_INPUT goes through here, so that it is counted and tagged. */
static void dev_inject(const InputEvent *e)
{
    InputEvent ev = *e;
    ev.injected = 1;

    if (ev.type == EV_MOUSE) {
        s_inject_buttons = ev.buttons;
    }

    s_inject_tick = g_ticks;
    s_inject_seq++;
    input_emit_event(&ev);
}

void dev_status_text(char *out, usize cap)
{
    if (!dev_is_on()) {
        ksnprintf(out, cap, "Status    Off\n");
        return;
    }

    u32 ip = net_local_ip();
    char cli[32];

    if (s_client_sock >= 0 && s_client_ip) {
        ksnprintf(cli, sizeof cli, "%u.%u.%u.%u", s_client_ip >> 24, (s_client_ip >> 16) & 255,
                  (s_client_ip >> 8) & 255, s_client_ip & 255);
    } else {
        kstrlcpy(cli, "none", sizeof cli);
    }

    ksnprintf(out, cap,
              "Status    Listening\n"
              "Address   %u.%u.%u.%u:%u\n"
              "Key       %s\n"
              "Allow HW  %s\n"
              "Client    %s\n"
              "Sessions  %llu ok, %llu failed, %llu ops\n",
              ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, (u32)s_dev_port,
              s_key_from_file ? "C:\\PetraOS\\dev.key" : s_dev_key,
              s_dev_allow_hw ? "yes (--allow-hw)" : "no (reboot/reload/gpu-boost blocked)", cli,
              s_conn_ok, s_conn_fail, s_ops_done);
}

/* ----------------------------------------------------------- socket I/O */

static int dev_recv_exact(int sock, void *buf, usize len, u64 timeout_ticks)
{
    u8 *p = (u8 *)buf;
    usize got = 0;
    u64 deadline = g_ticks + timeout_ticks;
    while (got < len) {
        if (!s_dev_on) {
            return -1;
        }

        i64 r = ns_recv(sock, p + got, (u32)(len - got), 0, NULL, NULL, NULL);
        if (r > 0) {
            got += (usize)r;
            continue;
        }

        if (r == 0) {
            return -1;
        }

        if (r != NE_WOULDBLOCK) {
            return -1;
        }

        u32 ev = ns_poll(sock);
        if (ev & (NP_EOF | NP_RESET | NP_CONNFAIL)) {
            return -1;
        }

        if (g_ticks >= deadline) {
            return -2;
        }

        u64 rem = deadline - g_ticks;
        if (rem > HZ / 4) {
            rem = HZ / 4;
        }

        sched_block(ns_chan(sock), rem);
    }
    return 0;
}

static int dev_send_all(int sock, const void *buf, usize len, u64 timeout_ticks)
{
    const u8 *p = (const u8 *)buf;
    usize sent = 0;
    u64 deadline = g_ticks + timeout_ticks;
    while (sent < len) {
        if (!s_dev_on) {
            return -1;
        }

        i64 r = ns_send(sock, p + sent, (u32)(len - sent), 0, 0);
        if (r > 0) {
            sent += (usize)r;
            continue;
        }

        if (r != NE_WOULDBLOCK) {
            return -1;
        }

        u32 ev = ns_poll(sock);
        if (ev & (NP_EOF | NP_RESET | NP_CONNFAIL)) {
            return -1;
        }

        if (g_ticks >= deadline) {
            return -2;
        }

        u64 rem = deadline - g_ticks;
        if (rem > HZ / 4) {
            rem = HZ / 4;
        }

        sched_block(ns_chan(sock), rem);
    }
    return 0;
}

static int dev_send_frame(int sock, u16 op, u16 flags, u32 seq, const void *payload, u32 len)
{
    DevHdr h;
    h.magic = DEV_MAGIC;
    h.op = op;
    h.flags = flags;
    h.seq = seq;
    h.len = len;

    if (dev_send_all(sock, &h, sizeof h, 30 * HZ) < 0) {
        return -1;
    }

    if (len > 0 && dev_send_all(sock, payload, len, 30 * HZ) < 0) {
        return -1;
    }

    return 0;
}

static int dev_send_err(int sock, u32 seq, const char *msg)
{
    u32 n = (u32)kstrlen(msg);
    if (n > 512) {
        n = 512;
    }

    return dev_send_frame(sock, DEV_OP_ERR, 0, seq, msg, n);
}

static int dev_recv_frame(int sock, DevHdr *h, u8 *buf, u32 cap, u64 timeout_ticks)
{
    int r = dev_recv_exact(sock, h, sizeof *h, timeout_ticks);
    if (r < 0) {
        return r;
    }

    if (h->magic != DEV_MAGIC || h->len > cap) {
        return -3;
    }

    if (h->len > 0) {
        u64 body_to = timeout_ticks < 30 * HZ ? timeout_ticks : 30 * HZ;

        r = dev_recv_exact(sock, buf, h->len, body_to);
        if (r < 0) {
            return r;
        }
    }

    return 0;
}

static __inline u16 rd_u16(const u8 *p) { return (u16)p[0] | ((u16)p[1] << 8); }
static __inline u32 rd_u32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static __inline u64 rd_u64(const u8 *p) { return (u64)rd_u32(p) | ((u64)rd_u32(p + 4) << 32); }
static __inline void wr_u32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}
static __inline void wr_u64(u8 *p, u64 v)
{
    wr_u32(p, (u32)v);
    wr_u32(p + 4, (u32)(v >> 32));
}

/* ----------------------------------------------------------- handlers */

static int handle_ping(int sock, u32 seq)
{
    char text[512];
    u32 ip = net_local_ip();
    u64 c_tot = 0, c_free = 0;
    int c_ok = fs_mounted() && vfs_usage("C:\\", &c_tot, &c_free) == FS_OK;
    AmdGpuInfo gi;
    memset(&gi, 0, sizeof gi);
    int g_ok = amdgpu_probe(&gi);
    NvGpuInfo ni;
    memset(&ni, 0, sizeof ni);
    int nv_ok = !g_ok && nvgpu_probe(&ni);
    const char *gpu_name = (g_ok && gi.name) ? gi.name : (nv_ok ? ni.name : "none");
    int n =
        ksnprintf(text, sizeof text,
                  "version=%s\n"
                  "build=%s.%s\n"
                  "build_hash=%s\n"
                  "build_date=%s\n"
                  "ip=%u.%u.%u.%u\n"
                  "port=%u\n"
                  "allow_hw=%d\n"
                  "uptime_ms=%llu\n"
                  "free_kb=%llu\n"
                  "total_kb=%llu\n"
                  "c_mounted=%d\n"
                  "c_free_mb=%llu\n"
                  "screen=%dx%d\n"
                  "gui=%d\n"
                  "gpu_present=%d\n"
                  "gpu_name=%s\n",
                  PETRA_VERSION, PETRA_VERSION, g_petra_build, g_petra_build_hash,
                  g_petra_build_date, ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
                  (u32)s_dev_port, s_dev_allow_hw, (g_ticks * 1000ull) / HZ, mm_free_pages() * 4ull,
                  mm_total_pages() * 4ull, c_ok, c_ok ? (c_free >> 20) : 0ull, g_scr_w, g_scr_h,
                  g_gui ? 1 : 0, (g_ok || nv_ok) ? 1 : 0, gpu_name);
    return dev_send_frame(sock, DEV_OP_OK, 0, seq, text, (u32)n);
}

/* Ensure every parent directory on C: exists before renaming a file into place. */
static void ensure_parent_dirs(const char *full_c_path)
{
    char dir[VFS_PATH];
    kstrlcpy(dir, full_c_path, sizeof dir);
    for (char *p = dir + 3; *p; p++) {
        if (*p == '\\') {
            *p = 0;
            vfs_mkdir(dir);
            *p = '\\';
        }
    }
}

static int handle_put(int sock, u32 seq, const u8 *payload, u32 len, u8 *fbuf)
{
    if (len < 41) {
        return dev_send_err(sock, seq, "PUT_BEGIN payload too short");
    }

    u64 exp_size = rd_u64(payload);
    u8 exp_sha[32];
    memcpy(exp_sha, payload + 8, 32);

    char raw_path[VFS_PATH];

    u32 plen = len - 40;
    if (plen >= sizeof raw_path) {
        plen = sizeof raw_path - 1;
    }

    memcpy(raw_path, payload + 40, plen);
    raw_path[plen] = 0;

    char full[VFS_PATH];

    if (!fs_mounted()) {
        return dev_send_err(sock, seq, "C: volume is not mounted");
    }

    if (!vfs_full(raw_path, full)) {
        return dev_send_err(sock, seq, "invalid destination path");
    }

    /* Strictly enforce RULES 3.1: writes are permitted on C:\ only. */
    if (full[0] != 'C' || full[1] != ':' || full[2] != '\\' || full[3] == 0) {
        return dev_send_err(sock, seq, "PUT is restricted to files on C:\\");
    }

    usize flen = kstrlen(full);
    if (full[flen - 1] == '\\') {
        return dev_send_err(sock, seq, "PUT destination must be a file path");
    }

    if (kstricmp(full, DEV_TMP_FULL) == 0) {
        return dev_send_err(sock, seq, "reserved temporary file path");
    }

    if (!s_dev_allow_hw) {
        int is_efi = (flen >= 4 && kstricmp(full + flen - 4, ".efi") == 0);
        int is_sys = (kstricmp(full, "C:\\PetraOS\\system") == 0 ||
                      kstrnicmp(full, "C:\\PetraOS\\system\\", 18) == 0);
        int is_kex = (kstricmp(full, "C:\\PetraOS\\kexec") == 0 ||
                      kstrnicmp(full, "C:\\PetraOS\\kexec\\", 17) == 0);
        int is_key = (kstricmp(full, "C:\\PetraOS\\dev.key") == 0 ||
                      kstrnicmp(full, "C:\\PetraOS\\dev.key\\", 19) == 0);

        int is_cfg = (kstricmp(full, "C:\\PetraOS\\config") == 0 ||
                      kstrnicmp(full, "C:\\PetraOS\\config\\", 18) == 0 ||
                      kstricmp(full, "C:\\ai.cfg") == 0);
        if (is_efi || is_sys || is_kex || is_key || is_cfg) {
            kprintf("dev: blocked PUT to %s without --allow-hw\n", full);
            return dev_send_err(
                sock, seq,
                "uploading kernel/system/key/security config files requires 'dev on --allow-hw'");
        }
    }

    FsStat st;

    if (vfs_stat(full, &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
        return dev_send_err(sock, seq, "destination is a directory");
    }

    FsFile *f = NULL;

    int r = fs_open(DEV_TMP_REL, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC, &f);
    if (r != FS_OK) {
        return dev_send_err(sock, seq, "cannot create temporary file on C:");
    }

    /* Acknowledge PUT_BEGIN so the client starts streaming DATA frames. */
    if (dev_send_frame(sock, DEV_OP_OK, 0, seq, NULL, 0) < 0) {
        fs_close(f);
        fs_remove(DEV_TMP_REL);
        return -1;
    }

    DevSha256 sha;
    sha256_init(&sha);
    u64 written = 0;
    int io_err = 0;
    const char *err_msg = NULL;

    for (;;) {
        DevHdr h;

        int rr = dev_recv_frame(sock, &h, fbuf, DEV_MAX_FRAME, 60 * HZ);
        if (rr < 0) {
            fs_close(f);
            fs_remove(DEV_TMP_REL);
            return -1;
        }

        if (h.op == DEV_OP_DATA) {
            if (!io_err) {
                if (written + (u64)h.len > exp_size) {
                    io_err = 1;
                    err_msg = "received more bytes than expected size";
                } else if (h.len > 0) {
                    i64 w = fs_write(f, written, fbuf, h.len);
                    if (w != (i64)h.len) {
                        io_err = 1;
                        err_msg = (w == FS_ENOSPC) ? "C: disk is full" : "write error on C:";
                    } else {
                        sha256_update(&sha, fbuf, h.len);
                        written += (u64)h.len;
                    }
                }
            }
        } else if (h.op == DEV_OP_PUT_END) {
            seq = h.seq;
            break;
        } else {
            fs_close(f);
            fs_remove(DEV_TMP_REL);
            return dev_send_err(sock, h.seq, "unexpected frame during PUT");
        }
    }

    fs_close(f);

    if (io_err) {
        fs_remove(DEV_TMP_REL);
        return dev_send_err(sock, seq, err_msg ? err_msg : "write failed");
    }

    if (written != exp_size) {
        fs_remove(DEV_TMP_REL);
        return dev_send_err(sock, seq, "size mismatch on PUT_END");
    }

    u8 got_sha[32];
    sha256_final(&sha, got_sha);

    if (!ct_eq32(got_sha, exp_sha)) {
        fs_remove(DEV_TMP_REL);
        return dev_send_err(sock, seq, "SHA-256 mismatch on PUT_END");
    }

    ensure_parent_dirs(full);

    if (vfs_stat(full, &st) == FS_OK) {
        int dr = vfs_remove(full, 0);
        if (dr != FS_OK) {
            fs_remove(DEV_TMP_REL);
            return dev_send_err(sock, seq, "cannot replace existing file (in use?)");
        }
    }

    r = vfs_rename(DEV_TMP_FULL, full);
    if (r != FS_OK) {
        fs_remove(DEV_TMP_REL);
        return dev_send_err(sock, seq, "rename into destination failed");
    }

    if (fs_sync() != FS_OK) {
        return dev_send_err(sock, seq, "failed to flush C: after PUT");
    }

    return dev_send_frame(sock, DEV_OP_OK, 0, seq, NULL, 0);
}

typedef struct DevStreamCtx {
    int sock;
    u32 seq;
    DevSha256 sha;
    u64 total;
    u8 *buf;
    u32 used;
    u32 cap;
    int err;
} DevStreamCtx;

static int dev_stream_flush(DevStreamCtx *c)
{
    if (c->err) {
        return -1;
    }

    if (c->used == 0) {
        return 0;
    }

    if (dev_send_frame(c->sock, DEV_OP_DATA, 0, c->seq, c->buf, c->used) < 0) {
        c->err = 1;
        return -1;
    }

    c->used = 0;
    return 0;
}

static int dev_stream_cb(void *vctx, const void *data, u64 n)
{
    DevStreamCtx *c = (DevStreamCtx *)vctx;
    const u8 *p = (const u8 *)data;

    if (c->err) {
        return -1;
    }

    while (n > 0) {
        u32 room = c->cap - c->used;
        u32 take = n < (u64)room ? (u32)n : room;
        memcpy(c->buf + c->used, p, take);
        sha256_update(&c->sha, p, take);
        c->used += take;
        c->total += take;
        p += take;
        n -= take;

        if (c->used == c->cap && dev_stream_flush(c) < 0) {
            return -1;
        }
    }
    return 0;
}

static int handle_get(int sock, u32 seq, const u8 *payload, u32 len, u8 *fbuf)
{
    if (len == 0) {
        return dev_send_err(sock, seq, "GET path is empty");
    }

    char path[VFS_PATH];
    u32 plen = len < sizeof path ? len : sizeof path - 1;
    memcpy(path, payload, plen);
    path[plen] = 0;

    char full[VFS_PATH];

    if (!vfs_full(path, full)) {
        return dev_send_err(sock, seq, "invalid path");
    }

    if (!s_dev_allow_hw && (kstricmp(full, "C:\\PetraOS\\dev.key") == 0 ||
                            kstrnicmp(full, "C:\\PetraOS\\dev.key\\", 19) == 0 ||
                            kstricmp(full, "C:\\PetraOS\\config\\ai.cfg") == 0 ||
                            kstricmp(full, "C:\\ai.cfg") == 0 || privacy_is_path(full))) {
        kprintf("dev: blocked GET of %s without --allow-hw\n", full);
        return dev_send_err(sock, seq,
                            "reading protected/private files requires 'dev on --allow-hw'");
    }

    FsStat st;

    int r = vfs_stat(full, &st);
    if (r != FS_OK) {
        return dev_send_err(sock, seq, "file not found");
    }

    if (st.attr & FS_ATTR_DIR) {
        return dev_send_err(sock, seq, "cannot GET a directory");
    }

    DevStreamCtx sc;
    memset(&sc, 0, sizeof sc);
    sc.sock = sock;
    sc.seq = seq;
    sc.buf = fbuf;
    sc.cap = DEV_MAX_FRAME;
    sha256_init(&sc.sha);

    u64 fsz = 0;
    r = vfs_stream_read(full, dev_stream_cb, &sc, &fsz);

    if (sc.err) {
        return -1;
    }

    if (r != FS_OK) {
        return dev_send_err(sock, seq, "read error");
    }

    if (dev_stream_flush(&sc) < 0) {
        return -1;
    }

    u8 ok[40];
    wr_u64(ok, sc.total);
    sha256_final(&sc.sha, ok + 8);
    return dev_send_frame(sock, DEV_OP_OK, 0, seq, ok, sizeof ok);
}

/* Check whether a remote EXEC command is blocked by safety policy. This is the
   answer before anything runs; the shell checks every line again as it runs it
   (shell_exec_dev), which also covers the lines of a script. */
static const char *exec_policy_reject(const char *cmd)
{
    while (*cmd == ' ' || *cmd == '\t') {
        cmd++;
    }

    if (!*cmd) {
        return "empty command";
    }

    return shell_remote_reject(cmd, 0);
}

static void dev_exec_sink(void *ctx, const char *s, usize n)
{
    DevExecState *ex = (DevExecState *)ctx;
    if (!ex || !ex->ring) {
        return;
    }

    u32 head = ex->head, tail = ex->tail;
    u32 used = head - tail;

    u32 avail = DEV_EXEC_RING_SZ - used;
    if (n > avail) {
        ex->dropped += n - avail;
        n = avail;
    }

    for (usize i = 0; i < n; i++) {
        ex->ring[head & DEV_EXEC_RING_MSK] = (u8)s[i];
        head++;
    }
    ex->head = head;
    sched_wake(ex);
}

static void dev_exec_worker(void *arg)
{
    DevExecState *ex = (DevExecState *)arg;
    vfs_chdir("C:\\");
    ex->exit_code = shell_exec_dev(ex->cmd);
    ex->done = 1;
    sched_wake(ex);
    thread_exit();
}

static int dev_drain_exec_ring(int sock, u32 seq, DevExecState *ex, u8 *fbuf)
{
    while (ex->head != ex->tail) {
        u32 avail = ex->head - ex->tail;
        u32 chunk = avail < DEV_MAX_FRAME ? avail : DEV_MAX_FRAME;
        u32 tail = ex->tail;
        for (u32 i = 0; i < chunk; i++) {
            fbuf[i] = ex->ring[(tail + i) & DEV_EXEC_RING_MSK];
        }
        ex->tail = tail + chunk;

        if (dev_send_frame(sock, DEV_OP_OUTPUT, 0, seq, fbuf, chunk) < 0) {
            return -1;
        }
    }
    return 0;
}

static int handle_exec(int sock, u32 seq, const u8 *payload, u32 len, u8 *fbuf)
{
    if (len == 0 || len >= 512) {
        return dev_send_err(sock, seq, "EXEC command length invalid");
    }

    char cmd[512];
    memcpy(cmd, payload, len);
    cmd[len] = 0;

    const char *why = exec_policy_reject(cmd);
    if (why) {
        return dev_send_err(sock, seq, why);
    }

    int con_id = con_open();
    if (con_id < 0) {
        return dev_send_err(sock, seq, "no free console slot");
    }

    DevExecState *ex = (DevExecState *)pages_alloc(1, 1);

    u8 *ring = (u8 *)pages_alloc(DEV_EXEC_RING_SZ / PAGE_SIZE, 0);
    if (!ex || !ring) {
        if (ex) {
            pages_free(ex, 1);
        }

        if (ring) {
            pages_free(ring, DEV_EXEC_RING_SZ / PAGE_SIZE);
        }

        con_close(con_id);
        return dev_send_err(sock, seq, "out of memory");
    }

    kstrlcpy(ex->cmd, cmd, sizeof ex->cmd);
    ex->con_id = con_id;
    ex->ring = ring;
    con_set_sink(con_id, dev_exec_sink, ex);
    s_active_exec = ex;

    Thread *wt = thread_create_ex("devexec", dev_exec_worker, ex, NULL, as_kernel(), 0, 1);
    if (!wt) {
        s_active_exec = NULL;
        con_set_sink(con_id, NULL, NULL);
        con_close(con_id);
        pages_free(ring, DEV_EXEC_RING_SZ / PAGE_SIZE);
        pages_free(ex, 1);
        return dev_send_err(sock, seq, "cannot create worker thread");
    }

    wt->con = con_id;
    sched_resume(wt);

    int net_err = 0, aborted = 0, force_killed = 0;
    u64 abort_tick = 0;
    while (!ex->done) {
        if (!net_err && ex->head != ex->tail) {
            if (dev_drain_exec_ring(sock, seq, ex, fbuf) < 0) {
                net_err = 1;

                if (!aborted) {
                    aborted = 1;
                    abort_tick = g_ticks;
                    input_ctrl_c(con_id);
                }
            }
        }

        if (!s_dev_on && !aborted) {
            aborted = 1;
            abort_tick = g_ticks;
            input_ctrl_c(con_id);
        }

        if (!net_err) {
            u32 ev = ns_poll(sock);
            if (ev & (NP_EOF | NP_RESET | NP_CONNFAIL)) {
                net_err = 1;

                if (!aborted) {
                    aborted = 1;
                    abort_tick = g_ticks;
                    input_ctrl_c(con_id);
                }
            } else if (ev & NP_DATA) {
                DevHdr ah;

                if (ns_nread(sock) >= sizeof ah) {
                    if (dev_recv_frame(sock, &ah, fbuf, DEV_MAX_FRAME, HZ) < 0) {
                        net_err = 1;

                        if (!aborted) {
                            aborted = 1;
                            abort_tick = g_ticks;
                            input_ctrl_c(con_id);
                        }
                    } else if (ah.op == DEV_OP_ABORT && !aborted) {
                        aborted = 1;
                        abort_tick = g_ticks;
                        input_ctrl_c(con_id);
                    }
                }
            }
        }

        if (aborted && !force_killed && g_ticks - abort_tick >= (3 * HZ) / 2) {
            force_killed = 1;
            proc_console_close(con_id, 1);
        }

        if (!ex->done && (net_err || ex->head == ex->tail)) {
            sched_sleep(ex, HZ / 50);
        }
    }

    if (!net_err) {
        if (dev_drain_exec_ring(sock, seq, ex, fbuf) < 0) {
            net_err = 1;
        }
    }

    u32 code = ex->exit_code;
    s_active_exec = NULL;
    con_set_sink(con_id, NULL, NULL);
    proc_console_close(con_id, 1);
    con_close(con_id);
    pages_free(ring, DEV_EXEC_RING_SZ / PAGE_SIZE);
    pages_free(ex, 1);

    if (net_err) {
        return -1;
    }

    u8 done_buf[4];
    wr_u32(done_buf, code);
    return dev_send_frame(sock, DEV_OP_EXEC_DONE, 0, seq, done_buf, sizeof done_buf);
}

static int handle_screen(int sock, u32 seq, u8 *fbuf)
{
    if (!g_gui) {
        return dev_send_err(sock, seq, "GUI is not running");
    }

    DevStreamCtx sc;
    memset(&sc, 0, sizeof sc);
    sc.sock = sock;
    sc.seq = seq;
    sc.buf = fbuf;
    sc.cap = DEV_MAX_FRAME;
    sha256_init(&sc.sha);

    u64 png_bytes = 0;
    int r = desktop_screenshot_encode(dev_stream_cb, &sc, &png_bytes);

    if (sc.err) {
        return -1;
    }

    if (r != FS_OK) {
        return dev_send_err(sock, seq, "screenshot encode failed");
    }

    if (dev_stream_flush(&sc) < 0) {
        return -1;
    }

    u8 ok[48];
    wr_u32(ok + 0, (u32)g_scr_w);
    wr_u32(ok + 4, (u32)g_scr_h);
    wr_u64(ok + 8, sc.total);
    sha256_final(&sc.sha, ok + 16);
    return dev_send_frame(sock, DEV_OP_OK, 0, seq, ok, sizeof ok);
}

static int handle_wm(int sock, u32 seq, u8 *fbuf)
{
    char *out = (char *)fbuf;
    usize cap = DEV_MAX_FRAME, pos = 0;
    i32 cx = 0, cy = 0;

    if (g_gui) {
        wm_cursor_pos(&cx, &cy);
    }

    pos += (usize)ksnprintf(out + pos, cap - pos, "screen=%dx%d cursor=%d,%d gui=%d\n", g_scr_w,
                            g_scr_h, cx, cy, g_gui ? 1 : 0);

    if (g_gui) {
        Window *foc = wm_focused();
        int idx = 0;
        for (Window *w = wm_next(NULL); w && pos + 160 < cap; w = wm_next(w), idx++) {
            Rect c = wm_client_rect(w);
            u32 pid = w->owner ? w->owner->pid : 0;
            pos += (usize)ksnprintf(out + pos, cap - pos,
                                    "win idx=%d visible=%d min=%d max=%d focus=%d pid=%u "
                                    "rect=%d,%d,%d,%d client=%d,%d,%d,%d flags=0x%X title=%s\n",
                                    idx, w->visible ? 1 : 0, w->minimized ? 1 : 0,
                                    w->maximized ? 1 : 0, w == foc ? 1 : 0, pid, w->r.x0, w->r.y0,
                                    w->r.x1, w->r.y1, c.x0, c.y0, c.x1, c.y1, w->flags, w->title);
        }
    }

    return dev_send_frame(sock, DEV_OP_OK, 0, seq, out, (u32)pos);
}

static void emit_mouse_abs(i32 x, i32 y, u8 buttons, i16 wheel)
{
    if (x < 0) {
        x = 0;
    }

    if (y < 0) {
        y = 0;
    }

    if (g_scr_w > 0 && x >= g_scr_w) {
        x = g_scr_w - 1;
    }

    if (g_scr_h > 0 && y >= g_scr_h) {
        y = g_scr_h - 1;
    }

    i32 cx = 0, cy = 0;
    wm_cursor_pos(&cx, &cy);
    i32 dx = x - cx, dy = y - cy;
    InputEvent e;
    memset(&e, 0, sizeof e);
    e.type = EV_MOUSE;
    e.buttons = buttons;
    e.wheel = wheel;
    e.dx = (i16)(dx > 32767 ? 32767 : dx < -32768 ? -32768 : dx);
    e.dy = (i16)(dy > 32767 ? 32767 : dy < -32768 ? -32768 : dy);
    dev_inject(&e);
}

static void emit_key_raw(u8 vk, u8 ch, u8 down)
{
    InputEvent e;
    memset(&e, 0, sizeof e);
    e.type = EV_KEY;
    e.vk = vk;
    e.ch = ch == '\r' ? '\n'
                      : ch; /* Enter carries '\n', as from the keyboard drivers (input.c, xhci.c) */
    e.down = down ? 1 : 0;
    dev_inject(&e);
}

/* Map an ASCII character to its US-layout Windows VK code and Shift flag. */
static u8 ascii_to_vk(u8 ch, int *shift)
{
    *shift = 0;

    if (ch >= 'a' && ch <= 'z') {
        return (u8)('A' + (ch - 'a'));
    }

    if (ch >= 'A' && ch <= 'Z') {
        *shift = 1;
        return ch;
    }

    if (ch >= '0' && ch <= '9') {
        return ch;
    }

    switch (ch) {
    case ' ': return VK_SPACE;
    case '\n':
    case '\r': return VK_RETURN;
    case '\t': return VK_TAB;
    case '\b': return VK_BACK;
    case '-': return VK_OEM_MINUS;
    case '_': *shift = 1; return VK_OEM_MINUS;
    case '=': return VK_OEM_PLUS;
    case '+': *shift = 1; return VK_OEM_PLUS;
    case '[': return VK_OEM_4;
    case '{': *shift = 1; return VK_OEM_4;
    case ']': return VK_OEM_6;
    case '}': *shift = 1; return VK_OEM_6;
    case '\\': return VK_OEM_5;
    case '|': *shift = 1; return VK_OEM_5;
    case ';': return VK_OEM_1;
    case ':': *shift = 1; return VK_OEM_1;
    case '\'': return VK_OEM_7;
    case '"': *shift = 1; return VK_OEM_7;
    case ',': return VK_OEM_COMMA;
    case '<': *shift = 1; return VK_OEM_COMMA;
    case '.': return VK_OEM_PERIOD;
    case '>': *shift = 1; return VK_OEM_PERIOD;
    case '/': return VK_OEM_2;
    case '?': *shift = 1; return VK_OEM_2;
    case '`': return VK_OEM_3;
    case '~': *shift = 1; return VK_OEM_3;
    case '!': *shift = 1; return '1';
    case '@': *shift = 1; return '2';
    case '#': *shift = 1; return '3';
    case '$': *shift = 1; return '4';
    case '%': *shift = 1; return '5';
    case '^': *shift = 1; return '6';
    case '&': *shift = 1; return '7';
    case '*': *shift = 1; return '8';
    case '(': *shift = 1; return '9';
    case ')': *shift = 1; return '0';
    default: return 0;
    }
}

static int handle_input(int sock, u32 seq, const u8 *payload, u32 len)
{
    if (len < 1) {
        return dev_send_err(sock, seq, "INPUT payload empty");
    }

    u8 sub = payload[0];
    switch (sub) {
    case DEV_IN_MOUSE_MOVE:
        if (len < 9) {
            return dev_send_err(sock, seq, "MOUSE_MOVE needs 9 bytes");
        }

        emit_mouse_abs((i32)rd_u32(payload + 1), (i32)rd_u32(payload + 5), 0, 0);
        break;
    case DEV_IN_MOUSE_CLICK: {
        if (len < 11) {
            return dev_send_err(sock, seq, "MOUSE_CLICK needs 11 bytes");
        }

        i32 x = (i32)rd_u32(payload + 1), y = (i32)rd_u32(payload + 5);

        u8 btn = payload[9], cnt = payload[10];
        if (btn > 2 || cnt < 1 || cnt > 2) {
            return dev_send_err(sock, seq, "invalid button or count");
        }

        u8 mask = (u8)(1u << btn);
        emit_mouse_abs(x, y, 0, 0);
        sched_sleep((void *)&s_dev_on, HZ / 50);
        for (u8 i = 0; i < cnt; i++) {
            InputEvent e;
            memset(&e, 0, sizeof e);
            e.type = EV_MOUSE;
            e.buttons = mask;
            dev_inject(&e);
            sched_sleep((void *)&s_dev_on, HZ / 40);
            e.buttons = 0;
            dev_inject(&e);

            if (i + 1 < cnt) {
                sched_sleep((void *)&s_dev_on, HZ / 25);
            }
        }
        break;
    }
    case DEV_IN_MOUSE_BTN: {
        if (len < 10) {
            return dev_send_err(sock, seq, "MOUSE_BTN needs 10 bytes");
        }

        i32 x = (i32)rd_u32(payload + 1), y = (i32)rd_u32(payload + 5);
        emit_mouse_abs(x, y, payload[9] & 7u, 0);
        break;
    }
    case DEV_IN_MOUSE_WHEEL: {
        if (len < 11) {
            return dev_send_err(sock, seq, "MOUSE_WHEEL needs 11 bytes");
        }

        i32 x = (i32)rd_u32(payload + 1), y = (i32)rd_u32(payload + 5);
        i16 delta = (i16)rd_u16(payload + 9);
        emit_mouse_abs(x, y, 0, delta);
        break;
    }
    case DEV_IN_KEY: {
        if (len < 5) {
            return dev_send_err(sock, seq, "KEY needs 5 bytes");
        }

        u8 vk = payload[1], ch = payload[2], act = payload[3], mods = payload[4];

        if (act == 2) {
            if (mods & MOD_CTRL) {
                emit_key_raw(VK_CONTROL, 0, 1);
            }

            if (mods & MOD_ALT) {
                emit_key_raw(VK_MENU, 0, 1);
            }

            if (mods & MOD_SHIFT) {
                emit_key_raw(VK_SHIFT, 0, 1);
            }

            if (mods & MOD_WIN) {
                emit_key_raw(VK_LWIN, 0, 1);
            }

            emit_key_raw(vk, ch, 1);
            sched_sleep((void *)&s_dev_on, HZ / 60);
            emit_key_raw(vk, 0, 0);

            if (mods & MOD_WIN) {
                emit_key_raw(VK_LWIN, 0, 0);
            }

            if (mods & MOD_SHIFT) {
                emit_key_raw(VK_SHIFT, 0, 0);
            }

            if (mods & MOD_ALT) {
                emit_key_raw(VK_MENU, 0, 0);
            }

            if (mods & MOD_CTRL) {
                emit_key_raw(VK_CONTROL, 0, 0);
            }
        } else {
            emit_key_raw(vk, ch, act ? 1 : 0);
        }

        break;
    }
    case DEV_IN_TEXT: {
        if (len < 3) {
            return dev_send_err(sock, seq, "TEXT needs length");
        }

        u16 n = rd_u16(payload + 1);
        if ((u32)n + 3u > len) {
            return dev_send_err(sock, seq, "TEXT truncated");
        }

        for (u16 i = 0; i < n && s_dev_on; i++) {
            int shift = 0;
            u8 ch = payload[3 + i];

            u8 vk = ascii_to_vk(ch, &shift);
            if (!vk) {
                continue;
            }

            if (shift) {
                emit_key_raw(VK_SHIFT, 0, 1);
            }

            emit_key_raw(vk, ch, 1);
            emit_key_raw(vk, 0, 0);

            if (shift) {
                emit_key_raw(VK_SHIFT, 0, 0);
            }

            if ((i & 7u) == 7u) {
                sched_sleep((void *)&s_dev_on, HZ / 100);
            }
        }
        break;
    }
    default: return dev_send_err(sock, seq, "unknown INPUT sub-command");
    }
    return dev_send_frame(sock, DEV_OP_OK, 0, seq, NULL, 0);
}

static int handle_reload(int sock, u32 seq, u16 flags, const u8 *payload, u32 len)
{
    if (!s_dev_allow_hw) {
        kprintf("dev: blocked RELOAD without --allow-hw\n");
        return dev_send_err(sock, seq, "reload requires 'dev on --allow-hw'");
    }

    char path[VFS_PATH], err[128];

    if (len > 0) {
        u32 plen = len < sizeof path ? len : sizeof path - 1;
        memcpy(path, payload, plen);
        path[plen] = 0;
    } else {
        kstrlcpy(path, "C:\\BOOTX64.EFI", sizeof path);
    }

    int keep_dev = (flags & DEV_RELOAD_KEEP_DEV) != 0;
    int overlay = (flags & DEV_RELOAD_OVERLAY_BOOT) != 0;
    KexecPlan plan;

    if (!kexec_prepare(path, overlay, keep_dev, &plan, err, sizeof err)) {
        return dev_send_err(sock, seq, err);
    }

    u8 ok_buf[8];
    wr_u32(ok_buf + 0, (u32)(plan.img_pages * 4ull));
    wr_u32(ok_buf + 4, plan.n_ov);

    if (dev_send_frame(sock, DEV_OP_OK, 0, seq, ok_buf, sizeof ok_buf) < 0) {
        kexec_abort(&plan);
        return -1;
    }

    /* Let the TCP reply flush out of the NIC before quiescing DMA. */
    u64 deadline = g_ticks + (HZ / 3);
    while (g_ticks < deadline && !(ns_poll(sock) & (NP_SENT | NP_RESET))) {
        sched_block(ns_chan(sock), HZ / 50);
    }

    s_dev_on = 0;
    s_dev_allow_hw = 0;

    if (s_listen_sock >= 0) {
        int ls = s_listen_sock;
        s_listen_sock = -1;
        ns_close(ls, 0);
    }

    s_client_sock = -1;
    ns_close(sock, 0);
    kprintf("dev: hot-reloading kernel from %s (%u overlay file(s))...\n", path, plan.n_ov);
    kexec_commit(&plan);
    return 0;
}

/* ----------------------------------------------------------- client loop */

static void serve_client(int sock, u32 peer_ip)
{
    u8 *fbuf = (u8 *)pages_alloc(DEV_MAX_FRAME / PAGE_SIZE, 0);
    if (!fbuf) {
        return;
    }

    /* 1. Challenge-response authentication (single 5 s deadline across header + MAC body). */
    u8 nonce[16];
    for (int i = 0; i < 4; i++) {
        wr_u32(nonce + i * 4, net_rand());
    }

    if (dev_send_frame(sock, DEV_OP_CHALLENGE, DEV_PROTO_VER, 0, nonce, sizeof nonce) < 0) {
        goto done;
    }

    DevHdr h;
    u64 auth_deadline = g_ticks + 5 * HZ;
    int auth_ok = 0;

    if (dev_recv_exact(sock, &h, sizeof h, 5 * HZ) == 0 && h.magic == DEV_MAGIC &&
        h.op == DEV_OP_AUTH && h.len == 32 && g_ticks < auth_deadline &&
        dev_recv_exact(sock, fbuf, 32, auth_deadline - g_ticks) == 0) {
        auth_ok = 1;
    }

    if (!auth_ok) {
        s_conn_fail++;
        kprintf("dev: auth failed from %u.%u.%u.%u\n", peer_ip >> 24, (peer_ip >> 16) & 255,
                (peer_ip >> 8) & 255, peer_ip & 255);
        sched_sleep((void *)&s_dev_on, HZ / 4);
        goto done;
    }

    u8 exp_mac[32];
    hmac_sha256((const u8 *)s_dev_key, s_dev_key_len, nonce, sizeof nonce, exp_mac);

    if (!ct_eq32(fbuf, exp_mac)) {
        s_conn_fail++;
        dev_send_err(sock, h.seq, "authentication failed");
        kprintf("dev: bad key from %u.%u.%u.%u\n", peer_ip >> 24, (peer_ip >> 16) & 255,
                (peer_ip >> 8) & 255, peer_ip & 255);
        sched_sleep((void *)&s_dev_on, HZ / 4);
        goto done;
    }

    s_conn_ok++;

    if (dev_send_frame(sock, DEV_OP_OK, DEV_PROTO_VER, h.seq, NULL, 0) < 0) {
        goto done;
    }

    /* 2. Authenticated request loop (60 s idle timeout; never dropped by unauthenticated peers). */
    while (s_dev_on) {
        int rr = dev_recv_frame(sock, &h, fbuf, DEV_MAX_FRAME, 60 * HZ);
        if (rr < 0) {
            break;
        }

        s_ops_done++;
        int res = 0;
        switch (h.op) {
        case DEV_OP_PING: res = handle_ping(sock, h.seq); break;
        case DEV_OP_PUT_BEGIN: res = handle_put(sock, h.seq, fbuf, h.len, fbuf); break;
        case DEV_OP_GET: res = handle_get(sock, h.seq, fbuf, h.len, fbuf); break;
        case DEV_OP_EXEC: res = handle_exec(sock, h.seq, fbuf, h.len, fbuf); break;
        case DEV_OP_SCREEN: res = handle_screen(sock, h.seq, fbuf); break;
        case DEV_OP_WM: res = handle_wm(sock, h.seq, fbuf); break;
        case DEV_OP_INPUT: res = handle_input(sock, h.seq, fbuf, h.len); break;
        case DEV_OP_RELOAD: res = handle_reload(sock, h.seq, h.flags, fbuf, h.len); break;
        default: res = dev_send_err(sock, h.seq, "unknown opcode"); break;
        }

        if (res < 0) {
            break;
        }
    }

done:
    if (s_inject_buttons) {
        InputEvent rel;
        memset(&rel, 0, sizeof rel);
        rel.type = EV_MOUSE;
        rel.buttons = 0;
        dev_inject(&rel);
    }

    pages_free(fbuf, DEV_MAX_FRAME / PAGE_SIZE);
}

static void dev_thread(void *arg)
{
    (void)arg;
    while (s_dev_on && s_listen_sock >= 0) {
        u32 pip = 0;
        u16 pport = 0;

        int c = ns_accept(s_listen_sock, &pip, &pport);
        if (c >= 0) {
            /* SEC-5: refuse any local/loopback peer IP (127.0.0.0/8 or own LAN address)
               so ring-3 processes cannot talk to Dev Mode over loopback routing. */
            if (is_local_ip(pip)) {
                kprintf("dev: rejected local connection from %u.%u.%u.%u\n", pip >> 24,
                        (pip >> 16) & 255, (pip >> 8) & 255, pip & 255);
                ns_close(c, 1);
                continue;
            }

            ns_setopt(c, NO_NODELAY, 1);
            ns_setopt(c, NO_KEEPALIVE, 1);
            s_client_sock = c;
            s_client_ip = pip;
            serve_client(c, pip);
            s_client_sock = -1;
            s_client_ip = 0;
            ns_close(c, 0);
            continue;
        }

        if (c == NE_INVAL) {
            break;
        }

        if (c != NE_WOULDBLOCK) {
            sched_sleep((void *)&s_dev_on, HZ / 10);
            continue;
        }

        sched_block(ns_chan(s_listen_sock), HZ / 4);
    }

    if (s_listen_sock >= 0) {
        int ls = s_listen_sock;
        s_listen_sock = -1;
        ns_close(ls, 0);
    }

    s_dev_on = 0;
    s_dev_allow_hw = 0;
    s_dev_running = 0;
    sched_wake((void *)&s_dev_running);
    desktop_windows_changed();
    thread_exit();
}

/* ----------------------------------------------------------- shell interface */

static void load_or_generate_key(void)
{
    s_key_from_file = 0;
    s_dev_key_len = 0;
    s_dev_key[0] = 0;

    if (fs_mounted()) {
        char buf[DEV_KEY_MAX + 16];

        i64 n = vfs_read_file("C:\\PetraOS\\dev.key", buf, sizeof buf - 1);
        if (n > 0) {
            buf[n] = 0;
            usize len = 0;
            while (len < (usize)n && buf[len] != '\r' && buf[len] != '\n') {
                len++;
            }
            while (len > 0 && (buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
                len--;
            }

            if (len >= 8 && len <= DEV_KEY_MAX) {
                memcpy(s_dev_key, buf, len);
                s_dev_key[len] = 0;
                s_dev_key_len = len;
                s_key_from_file = 1;
                return;
            }
        }
    }

    /* Generate a 16-hex-char random session token: XXXX-XXXX-XXXX-XXXX. */
    static const char hex[] = "0123456789ABCDEF";
    u32 r0 = net_rand(), r1 = net_rand();
    u8 raw[8];
    wr_u32(raw, r0);
    wr_u32(raw + 4, r1);
    usize p = 0;
    for (int i = 0; i < 8; i++) {
        if (i == 2 || i == 4 || i == 6) {
            s_dev_key[p++] = '-';
        }

        s_dev_key[p++] = hex[raw[i] >> 4];
        s_dev_key[p++] = hex[raw[i] & 15];
    }
    s_dev_key[p] = 0;
    s_dev_key_len = p;
}

void dev_request_stop(void)
{
    if (!s_dev_on && !s_dev_running) {
        s_dev_allow_hw = 0;
        return;
    }

    s_dev_on = 0;
    s_dev_allow_hw = 0;

    if (s_active_exec) {
        input_ctrl_c(s_active_exec->con_id);
    }

    if (s_client_sock >= 0) {
        sched_wake(ns_chan(s_client_sock));
    }

    if (s_listen_sock >= 0) {
        sched_wake(ns_chan(s_listen_sock));
    }

    sched_wake((void *)&s_dev_on);
}

void dev_stop(void)
{
    if (!s_dev_on && !s_dev_running) {
        return;
    }

    dev_request_stop();

    u64 deadline = g_ticks + 5 * HZ;
    while (s_dev_running && g_ticks < deadline) {
        sched_sleep((void *)&s_dev_running, HZ / 20);
    }
    desktop_windows_changed();
}

static int dev_start_with_key(u16 port, int allow_hw, const char *preset_key, int from_file)
{
    if (s_dev_running) {
        kprintf("dev: already running on port %u (use 'dev off' first)\n", (u32)s_dev_port);
        return 0;
    }

    int ls = ns_open(NS_TCP);
    if (ls < 0) {
        kprintf("dev: cannot open TCP socket (%d)\n", ls);
        return 0;
    }

    ns_setopt(ls, NO_REUSEADDR, 1);

    int r = ns_bind(ls, 0, port);
    if (r < 0) {
        ns_close(ls, 1);
        kprintf("dev: bind port %u failed (%d)\n", (u32)port, r);
        return 0;
    }

    r = ns_listen(ls, 4);
    if (r < 0) {
        ns_close(ls, 1);
        kprintf("dev: listen failed (%d)\n", r);
        return 0;
    }

    if (preset_key && preset_key[0]) {
        kstrlcpy(s_dev_key, preset_key, sizeof s_dev_key);
        s_dev_key_len = kstrlen(s_dev_key);
        s_key_from_file = from_file;
    } else {
        load_or_generate_key();
    }

    s_dev_port = port;
    s_dev_allow_hw = allow_hw;
    s_listen_sock = ls;
    s_dev_on = 1;
    s_dev_running = 1;

    if (!thread_create("devd", dev_thread, NULL, NULL, as_kernel(), 0)) {
        s_dev_on = 0;
        s_dev_running = 0;
        s_listen_sock = -1;
        ns_close(ls, 1);
        kprintf("dev: cannot create listener thread\n");
        return 0;
    }

    desktop_windows_changed();

    u32 ip = net_local_ip();
    kprintf("dev: listening on %u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255,
            ip & 255, (u32)port);

    if (s_key_from_file) {
        kprintf("  key: C:\\PetraOS\\dev.key");
    } else {
        kprintf("  token: %s", s_dev_key);
    }

    if (allow_hw) {
        kprintf("  [--allow-hw]");
    }

    kprintf("\n");
    return 1;
}

static int dev_start(u16 port, int allow_hw) { return dev_start_with_key(port, allow_hw, NULL, 0); }

void dev_fill_kexec(BootInfo *bi)
{
    if (!bi || !dev_is_on()) {
        return;
    }

    bi->kexec_dev_port = s_dev_port;
    bi->kexec_dev_allow_hw = (u8)(s_dev_allow_hw ? 1 : 0);
    bi->kexec_dev_from_file = (u8)(s_key_from_file ? 1 : 0);
    kstrlcpy(bi->kexec_dev_key, s_dev_key, sizeof bi->kexec_dev_key);
}

void dev_resume_kexec(void)
{
    if (!g_boot.kexec_dev_port || !g_boot.kexec_dev_key[0]) {
        return;
    }

    dev_start_with_key(g_boot.kexec_dev_port, g_boot.kexec_dev_allow_hw, g_boot.kexec_dev_key,
                       g_boot.kexec_dev_from_file);
}

static const char *dev_next_tok(const char *s, char *out, usize cap)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    usize n = 0;
    while (*s && *s != ' ' && *s != '\t') {
        if (n + 1 < cap) {
            out[n++] = *s;
        }

        s++;
    }
    out[n] = 0;
    return s;
}

void dev_cmd(const char *args)
{
    char w[4][DEV_KEY_MAX + 4];
    int n = 0;
    for (; n < 4; n++) {
        args = dev_next_tok(args, w[n], sizeof w[n]);

        if (!w[n][0]) {
            break;
        }
    }

    if (n == 0 || kstricmp(w[0], "status") == 0) {
        char buf[384];
        dev_status_text(buf, sizeof buf);
        con_puts(buf);
        return;
    }

    if (kstricmp(w[0], "on") == 0) {
        u16 port = DEV_DEFAULT_PORT;
        int allow_hw = 0;
        for (int i = 1; i < n; i++) {
            if (kstricmp(w[i], "--allow-hw") == 0) {
                allow_hw = 1;
            } else {
                u32 v = 0;

                const char *c = w[i];
                if (!*c) {
                    goto usage;
                }

                for (; *c; c++) {
                    if (*c < '0' || *c > '9') {
                        goto usage;
                    }

                    v = v * 10 + (u32)(*c - '0');
                    if (v > 65535) {
                        goto usage;
                    }
                }

                if (v == 0) {
                    goto usage;
                }

                port = (u16)v;
            }
        }
        dev_start(port, allow_hw);
        return;
    }

    if (kstricmp(w[0], "off") == 0) {
        if (!dev_is_on()) {
            kprintf("dev: already off\n");
        } else {
            dev_stop();
            kprintf("dev: stopped\n");
        }

        return;
    }

    if (kstricmp(w[0], "key") == 0) {
        if (n >= 3 && kstricmp(w[1], "set") == 0) {
            usize kl = kstrlen(w[2]);
            if (kl < 8 || kl > DEV_KEY_MAX) {
                kprintf("dev: key must be 8..%d characters (no spaces)\n", DEV_KEY_MAX);
                return;
            }

            if (!fs_mounted()) {
                kprintf("dev: C: volume is not mounted\n");
                return;
            }

            fs_mkdir("\\PetraOS");
            FsFile *f = NULL;

            int r = fs_open("\\PetraOS\\dev.key", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC, &f);
            if (r != FS_OK) {
                kprintf("dev: cannot write C:\\PetraOS\\dev.key (err %d)\n", r);
                return;
            }

            i64 wr = fs_write(f, 0, w[2], kl);
            fs_close(f);

            if (wr != (i64)kl || fs_sync() != FS_OK) {
                kprintf("dev: failed writing C:\\PetraOS\\dev.key\n");
                return;
            }

            kprintf("dev: saved pre-shared key to C:\\PetraOS\\dev.key (%llu bytes)\n", (u64)kl);
            return;
        }

        if (!dev_is_on()) {
            kprintf("dev: off (start with 'dev on')\n");
        } else if (s_key_from_file) {
            kprintf("dev: using pre-shared key from C:\\PetraOS\\dev.key\n");
        } else {
            kprintf("dev: session token %s\n", s_dev_key);
        }

        return;
    }

usage:
    kprintf("usage: dev [on [port] [--allow-hw] | off | status | key [set <key>]]\n");
}
