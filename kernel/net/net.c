/* net.c -- the IPv4 stack below TCP: the "net" thread, the interfaces
 * (loopback and the NetDevs of net.h), Ethernet II, ARP, IPv4 with
 * fragment reassembly and fragmentation, ICMP, UDP, the socket table with
 * the ns_* functions of net.h (TCP's part is in tcp.c), byte queues and
 * random numbers. DHCP and DNS are in netcfg.c.
 *
 * Received frames, the loopback queue and all timers are processed by the
 * "net" thread in net_poll(). Sends run in the calling thread down to the
 * device's send() or the loopback queue; a packet to the loopback
 * interface is only queued, never processed inside the send, so protocol
 * code is never re-entered. Nothing here blocks except dns_resolve
 * (netcfg.c) and the net thread's own sleep.
 *
 * Every length and offset taken from a received frame is checked against
 * the frame before use; a frame that fails a check is counted in g_drop
 * and changes nothing.
 */
#include "net_int.h"

#define ARP_TTL_US       (120ull * 1000000) /* a resolved entry is trusted this long */
#define ARP_RETRY_US     (1000000ull)       /* request retransmission */
#define ARP_TRIES        3                  /* requests before queued packets are dropped */
#define ARP_QUEUE_CAP    8                  /* max queued packets per pending ARP entry */
#define REASM_TIMEOUT_US (15ull * 1000000)  /* incomplete datagram lifetime */
#define REASM_MAX        65515u             /* largest IPv4 payload */
#define REASM_PAGES      16
#define ICMP_ERR_PER_S   100            /* ICMP errors sent per second at most */
#define POLL_BUDGET      64             /* frames per device and loopback packets per net_poll */
#define LOOP_RING        (1024u * 1024) /* loopback queue: bytes of packets (u32 length + data) */
#define FULL_LOG_US      (10ull * 1000000) /* "table full" messages: one per table per 10 s */
#define NETBUF_SIZE      2048

NetIf g_if[MAX_NETIF];
int g_nif;
NSock g_ns[MAX_SOCKETS];
u64 g_drop[DR_COUNT];
NetCounters g_nc;
u32 g_net_pages;

static const char *const s_drop_name[DR_COUNT] = {
    "ethernet frame too short",
    "unknown ethernet type",
    "malformed ARP",
    "ARP not accepted",
    "malformed IPv4 header",
    "IPv4 header checksum",
    "IPv4 not addressed to us",
    "malformed fragment",
    "overlapping fragments",
    "reassembly table full",
    "reassembly timeout",
    "malformed ICMP",
    "malformed UDP",
    "UDP checksum",
    "UDP port closed",
    "UDP receive buffer full",
    "malformed TCP",
    "TCP checksum",
    "TCP port closed",
    "TCP outside window",
    "TCP out-of-order queue full",
    "TCP RST not accepted",
    "TCP receive buffer full",
    "no packet buffer",
    "ARP queue full",
    "ARP unanswered",
    "no route",
    "device send failed",
    "malformed DHCP",
    "DNS reply rejected",
    "unknown IP protocol",
    "socket page budget used up",
};

/* ------------------------------------------------------------------ */
/* Time, random numbers, logging                                        */
/* ------------------------------------------------------------------ */

u64 net_now(void) { return time_us(); }

u32 net_rand(void) { return csprng_u32(); }

enum { FL_SOCK, FL_ARP, FL_REASM, FL_NETBUF, FL_PAGES, FL_COUNT };
static u64 s_full_at[FL_COUNT];
static const char *const s_full_name[FL_COUNT] = {"socket", "ARP", "reassembly", "packet buffer",
                                                  "socket page budget"};
static const u32 s_full_size[FL_COUNT] = {MAX_SOCKETS, MAX_ARP, MAX_REASM, MAX_NETBUF,
                                          NET_PAGES_MAX};

static void full_log(int which)
{
    u64 now = net_now();
    if (s_full_at[which] && now - s_full_at[which] < FULL_LOG_US) {
        return;
    }

    s_full_at[which] = now ? now : 1;
    kprintf("net: %s table full (%u entries)\n", s_full_name[which], s_full_size[which]);
}

/* ------------------------------------------------------------------ */
/* Checksums                                                            */
/* ------------------------------------------------------------------ */

/* Sums 64-bit words as the CPU reads them (little-endian) with end-around
   carry, folds the sum to 16 bits and swaps its bytes: the one's
   complement sum does not depend on the word size or the byte order
   (RFC 1071 2.B). */
u32 cs_add(u32 sum, const void *p, u32 n)
{
    const u8 *b = p;
    u64 s = 0, t = 0;
    unsigned char c = 0;
    while (n >= 32) {
        c = _addcarry_u64(c, s, *(const u64 *)b, &s);
        c = _addcarry_u64(c, s, *(const u64 *)(b + 8), &s);
        c = _addcarry_u64(c, s, *(const u64 *)(b + 16), &s);
        c = _addcarry_u64(c, s, *(const u64 *)(b + 24), &s);
        b += 32;
        n -= 32;
    }
    while (n >= 8) {
        c = _addcarry_u64(c, s, *(const u64 *)b, &s);
        b += 8;
        n -= 8;
    }

    if (n >= 4) {
        t = *(const u32 *)b;
        b += 4;
        n -= 4;
    }

    if (n >= 2) {
        t += (u64) * (const u16 *)b << 32;
        b += 2;
        n -= 2;
    }

    if (n) {
        t += (u64)b[0] << 48;
    }

    c = _addcarry_u64(c, s, t, &s);
    c = _addcarry_u64(c, s, 0, &s);
    s += c;
    s = (s & 0xFFFFFFFFu) + (s >> 32);
    while (s >> 16) {
        s = (s & 0xFFFF) + (s >> 16);
    }
    s = ((s & 0xFF) << 8 | s >> 8) + sum;
    while (s >> 16) {
        s = (s & 0xFFFF) + (s >> 16);
    }
    return (u32)s;
}

/* The sum of two partial sums (cs_add results). */
static u32 cs_join(u32 a, u32 b)
{
    a += b;
    return (a & 0xFFFF) + (a >> 16);
}

u16 cs_fold(u32 sum)
{
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (u16)~sum;
}

u32 cs_pseudo(u32 src, u32 dst, u8 proto, u32 len)
{
    u64 s = (src >> 16) + (src & 0xFFFF) + (dst >> 16) + (dst & 0xFFFF) + proto + len;
    while (s >> 16) {
        s = (s & 0xFFFF) + (s >> 16);
    }
    return (u32)s;
}

/* ------------------------------------------------------------------ */
/* Byte queues                                                          */
/* ------------------------------------------------------------------ */
#define PG_CACHE  256                               /* freed data pages kept for reuse (1 MB) */
#define BQ_TSLOTS ((u32)(PAGE_SIZE / sizeof(u8 *))) /* slot table entries per table page */

static u8 *s_pg_cache[PG_CACHE];
static u32 s_npg_cache;
static u32 s_ns_open;

static void net_page_cache_drain(void)
{
    while (s_npg_cache) {
        page_free(s_pg_cache[--s_npg_cache]);
    }
}

/* A data page for a byte queue: a recently freed one (not zeroed: a byte
   queue reads only bytes it wrote), else a new one. */
static u8 *net_page_alloc(void) { return s_npg_cache ? s_pg_cache[--s_npg_cache] : page_alloc(); }

static void net_page_free(u8 *p)
{
    if (s_npg_cache < PG_CACHE) {
        s_pg_cache[s_npg_cache++] = p;
    } else {
        page_free(p);
    }
}

static void bq_page_free(ByteQ *q, u32 slot)
{
    if (!q->pg[slot]) {
        return;
    }

    net_page_free(q->pg[slot]);
    q->pg[slot] = NULL;
    q->npages--;
    g_net_pages--;
}

static u32 bq_ring(const ByteQ *q) { return q->nslots * 4096u; }

/* Make the slot table hold cap / 4096 + 2 entries. A larger table changes
   the ring size, so the pages in use move to the slots that byte 0 at
   offset head % 4096 of slot 0 gives them. 0 if out of memory. */
static int bq_slots(ByteQ *q)
{
    u32 need = q->cap / 4096 + 2, tp = (need + BQ_TSLOTS - 1) / BQ_TSLOTS, ns = tp * BQ_TSLOTS;
    u8 **pg;

    if (q->nslots >= need) {
        return 1;
    }

    if (!(pg = tp == 1 ? page_alloc() : pages_alloc(tp, 1))) {
        DROP(DR_PAGES);
        return 0;
    }

    if (q->pg) {
        u32 s0 = q->head / 4096;
        for (u32 j = 0; j < q->nslots; j++) {
            pg[j] = q->pg[(s0 + j) % q->nslots];
        }
        q->head %= 4096;
        pages_free(q->pg, q->nslots / BQ_TSLOTS);
    }

    q->pg = pg;
    q->nslots = ns;
    return 1;
}

int bq_put(ByteQ *q, u32 off, const void *src, u32 n)
{
    const u8 *s = src;

    u32 end = off + n, pos, ring;
    if (end < off || end > q->cap || !bq_slots(q)) {
        return 0;
    }

    ring = bq_ring(q);
    pos = (q->head + off) % ring;
    while (n) {
        u32 slot = pos / 4096, o = pos % 4096, k = 4096 - o;

        if (k > n) {
            k = n;
        }

        if (!q->pg[slot]) {
            if (g_net_pages >= NET_PAGES_MAX) {
                full_log(FL_PAGES);
                DROP(DR_PAGES);
                return 0;
            }

            if (!(q->pg[slot] = net_page_alloc())) {
                DROP(DR_PAGES);
                return 0;
            }

            g_net_pages++;
            q->npages++;
        }

        memcpy(q->pg[slot] + o, s, k);
        s += k;
        n -= k;
        pos += k;

        if (pos == ring) {
            pos = 0;
        }
    }

    if (end > q->ext) {
        q->ext = end;
    }

    return 1;
}

u32 bq_get_cs(const ByteQ *q, u32 off, void *dst, u32 n)
{
    u8 *d = dst;
    u32 pos, ring = bq_ring(q), sum = 0, done = 0;

    if (!n) {
        return 0;
    }

    pos = (q->head + off) % ring;
    while (n) {
        u32 slot = pos / 4096, o = pos % 4096, k = 4096 - o, cs;

        if (k > n) {
            k = n;
        }

        memcpy(d + done, q->pg[slot] + o, k);
        cs = cs_add(0, d + done, k);
        /* A piece at an odd offset holds the other byte of each 16-bit word. */
        sum = cs_join(sum, done & 1 ? ((cs & 0xFF) << 8 | cs >> 8) : cs);
        done += k;
        n -= k;
        pos += k;

        if (pos == ring) {
            pos = 0;
        }
    }
    return sum;
}

void bq_get(const ByteQ *q, u32 off, void *dst, u32 n)
{
    u8 *d = dst;
    u32 pos, ring = bq_ring(q);

    if (!n) {
        return;
    }

    pos = (q->head + off) % ring;
    while (n) {
        u32 slot = pos / 4096, o = pos % 4096, k = 4096 - o;

        if (k > n) {
            k = n;
        }

        memcpy(d, q->pg[slot] + o, k);
        d += k;
        n -= k;
        pos += k;

        if (pos == ring) {
            pos = 0;
        }
    }
}

void bq_free(ByteQ *q)
{
    for (u32 i = 0; i < q->nslots && q->npages; i++) {
        bq_page_free(q, i);
    }
    q->head = q->len = q->ext = 0;
}

void bq_release(ByteQ *q)
{
    bq_free(q);

    if (q->pg) {
        pages_free(q->pg, q->nslots / BQ_TSLOTS);
    }

    q->pg = NULL;
    q->nslots = 0;

    if (!s_ns_open && !g_net_pages) {
        net_page_cache_drain();
    }
}

void bq_drop(ByteQ *q, u32 n)
{
    u32 s, e;

    if (n > q->len) {
        n = q->len;
    }

    if (!n) {
        return;
    }

    s = q->head / 4096;
    q->head = (q->head + n) % bq_ring(q);
    q->len -= n;
    q->ext -= n;
    e = q->head / 4096;
    while (s != e) { /* pages the head has left */
        bq_page_free(q, s);
        s = (s + 1) % q->nslots;
    }

    if (!q->len && !q->ext) {
        bq_free(q);
    }
}

u32 bq_room(const ByteQ *q) { return q->cap > q->len ? q->cap - q->len : 0; }

u32 bq_spare_pages(void)
{
    return g_net_pages < NET_PAGES_MAX ? (NET_PAGES_MAX - g_net_pages) / 2 : 0;
}

/* ------------------------------------------------------------------ */
/* Packet buffers of the ARP queues                                     */
/* ------------------------------------------------------------------ */
typedef struct NetBuf {
    struct NetBuf *next;
    u32 len;
    u32 pad;
    u8 data[NETBUF_SIZE - 16];
} NetBuf;

static NetBuf *s_nb_free;
static u32 s_nb_count, s_nb_nfree;
/* Loopback queue: LOOP_RING bytes of entries (u32 length, packet, 0..3
   bytes to the next multiple of 4). An entry never wraps: LRING_WRAP in
   the length field means the next entry is at offset 0. The net thread
   processes a packet in place; packets queued meanwhile go behind it. */
#define LRING_WRAP 0xFFFFFFFFu
static u8 *s_lring;
static u32 s_lhead, s_llen;

static void nb_init(void)
{
    for (u32 i = 0; i < MAX_NETBUF / 2; i++) {
        u8 *pg = page_alloc();
        if (!pg) {
            break;
        }

        for (u32 k = 0; k < 2; k++) {
            NetBuf *b = (NetBuf *)(pg + k * NETBUF_SIZE);
            b->next = s_nb_free;
            s_nb_free = b;
            s_nb_count++;
            s_nb_nfree++;
        }
    }
}

static NetBuf *nb_alloc(void)
{
    NetBuf *b = s_nb_free;
    if (!b) {
        full_log(FL_NETBUF);
        DROP(DR_NOBUF);
        return NULL;
    }

    s_nb_free = b->next;
    s_nb_nfree--;
    b->next = NULL;
    b->len = 0;
    return b;
}

static void nb_free(NetBuf *b)
{
    b->next = s_nb_free;
    s_nb_free = b;
    s_nb_nfree++;
}

/* ------------------------------------------------------------------ */
/* Interfaces and the net thread                                        */
/* ------------------------------------------------------------------ */
static volatile int s_pending; /* net_wake() since the last net_poll */
static u8 s_net_chan, s_pause_chan;
static u8 s_rx[ETH_FRAME_MAX + 64]; /* the frame being processed (net thread) */
static u8 s_tx[ETH_FRAME_MAX];      /* a short frame being padded, an ARP packet */
static u8 *s_big;                   /* a UDP or ICMP datagram being built, NET_HEADROOM after
                                       the start of 17 pages */
static u16 s_ipid;

static void arp_flush_if(int ifx);
static void ip_input(NetIf *ifc, const u8 *p, u32 len, int l2bcast, u32 csum_ok);
static void eth_input(NetIf *ifc, const u8 *f, u32 len, u32 csum_ok);
static u64 arp_timer(u64 now);
static u64 reasm_timer(u64 now);

void net_tx_begin(void)
{
    for (int i = 1; i < g_nif; i++) {
        if (g_if[i].dev) {
            g_if[i].dev->tx_hold = 1;
        }
    }
}

void net_tx_end(void)
{
    for (int i = 1; i < g_nif; i++) {
        NetDev *d = g_if[i].dev;
        if (!d) {
            continue;
        }

        d->tx_hold = 0;

        if (d->tx_flush) {
            d->tx_flush(d->ctx);
        }
    }
}

/* The thread runs at priority 1, before every program thread (as the
   window manager does), so received frames and ACKs are processed within
   microseconds of the interrupt also when every CPU runs a program. It
   holds the CPU (and the kernel lock) while work is pending; after
   NET_BUSY_US of work without a pause it sleeps for one timer tick on a
   channel that net_wake() does not wake, so a stream of frames cannot
   keep priority-0 threads from running. */
#define NET_BUSY_US (1000000ull / HZ)

static void net_thread(void *arg)
{
    u64 busy_since = 0;
    (void)arg;
    for (;;) {
        u64 next = net_poll(), now = net_now();
        if (s_pending || next <= now) {
            if (!busy_since) {
                busy_since = now;
            }

            if (now - busy_since >= NET_BUSY_US) {
                busy_since = 0;
                sched_sleep(&s_pause_chan, 1);
            } else {
                sched_yield();
            }

            continue;
        }

        busy_since = 0;
        u64 us = next - now;
        u64 ticks = us > 1000000ull ? HZ : (us * HZ + 999999) / 1000000;
        sched_sleep(&s_net_chan, ticks ? ticks : 1);
    }
}

void net_wake(void)
{
    s_pending = 1;
    sched_wake(&s_net_chan);
}

void net_init(void)
{
    NetIf *lo = &g_if[0];
    kstrlcpy(lo->name, "lo", sizeof lo->name);
    lo->ip = IP_LOOPBACK;
    lo->mask = IN_CLASSA_NET;
    lo->mtu = LOOP_MTU;
    lo->link = 1;
    g_nif = 1;
    s_ipid = (u16)net_rand();
    nb_init();

    s_big = pages_alloc(17, 1); /* NET_HEADROOM + UDP_HDR + UDP_MAX bytes */
    if (s_big) {
        s_big += NET_HEADROOM;
    }

    s_lring = pages_alloc(LOOP_RING / PAGE_SIZE, 0);
    tcp_init();

    if (!s_big || !s_lring || !thread_create("net", net_thread, NULL, NULL, as_kernel(), 1)) {
        kprintf("net: cannot start (out of memory)\n");
    } else {
        kprintf("net: loopback 127.0.0.1, %u packet buffers\n", s_nb_count);
    }
}

int net_register(NetDev *dev)
{
    static int s_eth_next = 0;
    NetIf *ifc;

    if (g_nif >= MAX_NETIF) {
        kprintf("net: interface table full (%u entries), %s not used\n", MAX_NETIF, dev->model);
        return 0;
    }

    ifc = &g_if[g_nif];
    memset(ifc, 0, sizeof *ifc);
    ifc->dev = dev;

    if (dev->name[0]) {
        kstrlcpy(ifc->name, dev->name, sizeof ifc->name);
    } else {
        ksnprintf(ifc->name, sizeof ifc->name, "eth%d", s_eth_next++);
    }

    kstrlcpy(dev->name, ifc->name, sizeof dev->name);
    ifc->mtu = ETH_MTU;
    ifc->cfg = CFG_DHCP;
    ifc->dh_next = NEVER;
    ifc->link = 0; /* net_poll sees the link come up and starts DHCP */
    g_nif++;
    net_wake();
    return 1;
}

int net_ifindex(const char *name)
{
    for (int i = 0; i < g_nif; i++) {
        if (!kstricmp(g_if[i].name, name)) {
            return i;
        }
    }
    return -1;
}

u32 net_local_ip(void)
{
    for (int i = 1; i < g_nif; i++) {
        if (g_if[i].ip) {
            return g_if[i].ip;
        }
    }
    return 0;
}

static void link_changed(NetIf *ifc)
{
    if (ifc->link) {
        kprintf("net: %s link up, %u Mbit/s\n", ifc->name, ifc->dev->speed_mbps);
    } else {
        kprintf("net: %s link down\n", ifc->name);
    }

    arp_flush_if((int)(ifc - g_if));

    if (ifc->link && ifc->cfg == CFG_DHCP) {
        dhcp_start(ifc, ifc->ip != 0);
    }
}

u64 net_poll(void)
{
    u64 now, next = NEVER, t;
    int more = 0;
    s_pending = 0;
    for (int i = 1; i < g_nif; i++) {
        NetIf *ifc = &g_if[i];
        NetDev *d = ifc->dev;

        int link = d->link && !d->failed;
        if (link != ifc->link) {
            ifc->link = link;
            link_changed(ifc);
        }

        for (int n = 0;; n++) {
            u32 len;

            if (n == POLL_BUDGET) {
                more = 1;
                break;
            }

            d->rx_csum_ok = 0;

            len = d->recv(d->ctx, s_rx, sizeof s_rx);
            if (!len) {
                break;
            }

            if (len > sizeof s_rx) {
                len = sizeof s_rx;
            }

            eth_input(ifc, s_rx, len, d->rx_csum_ok);
        }
    }
    for (int n = 0; s_llen; n++) {
        u32 len, need;

        if (n == POLL_BUDGET) {
            more = 1;
            break;
        }

        len = *(const u32 *)(s_lring + s_lhead);
        if (len == LRING_WRAP) {
            s_llen -= LOOP_RING - s_lhead;
            s_lhead = 0;
            continue;
        }

        g_nc.loop_pkts++;
        ip_input(&g_if[0], s_lring + s_lhead + 4, len, 0, NET_RXCSUM_IP | NET_RXCSUM_L4);
        need = (4 + len + 3) & ~3u;
        s_lhead = (s_lhead + need) % LOOP_RING;
        s_llen -= need;
    }

    now = net_now();
    if ((t = arp_timer(now)) < next) {
        next = t;
    }

    if ((t = reasm_timer(now)) < next) {
        next = t;
    }

    if ((t = tcp_timer(now)) < next) {
        next = t;
    }

    if ((t = dns_timer(now)) < next) {
        next = t;
    }

    for (int i = 1; i < g_nif; i++) {
        if ((t = dhcp_timer(&g_if[i], now)) < next) {
            next = t;
        }
    }

    if (more) {
        s_pending = 1;
    }

    return s_pending ? now : next;
}

/* ------------------------------------------------------------------ */
/* Ethernet and ARP                                                     */
/* ------------------------------------------------------------------ */
#define ETYPE_IP  0x0800
#define ETYPE_ARP 0x0806
static const u8 s_bcast_mac[ETH_ALEN] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

/* room: ETH_HDR writable bytes precede payload, so a frame of at least
   ETH_FRAME_MIN bytes is built in place. NE_TXFULL: the device's transmit
   ring is full. */
static int eth_send(NetIf *ifc, const u8 *dmac, u16 type, const u8 *payload, u32 len, int room)
{
    NetDev *d = ifc->dev;
    u32 flen = ETH_HDR + len;
    u8 *f = s_tx;

    if (len > ETH_MTU) {
        return NE_MSGSIZE;
    }

    if (room && flen >= ETH_FRAME_MIN) {
        f = (u8 *)payload - ETH_HDR;
    } else {
        memcpy(s_tx + ETH_HDR, payload, len);

        if (flen < ETH_FRAME_MIN) {
            memset(s_tx + flen, 0, ETH_FRAME_MIN - flen);
            flen = ETH_FRAME_MIN;
        }
    }

    memcpy(f, dmac, ETH_ALEN);
    memcpy(f + 6, d->mac, ETH_ALEN);
    wr16(f + 12, type);

    if (ifc->link && d->send(d->ctx, f, flen)) {
        return 0;
    }

    if (ifc->link && d->link && !d->failed) {
        return NE_TXFULL;
    }

    DROP(DR_TX_FAIL);
    return NE_NOBUFS;
}

enum { ARP_FREE, ARP_PENDING, ARP_OK };
typedef struct ArpEnt {
    u32 ip;
    u8 mac[ETH_ALEN];
    u8 state, tries;
    u16 ifx;
    u64 t;     /* ARP_OK: expiry; ARP_PENDING: next request */
    NetBuf *q; /* IPv4 packets waiting for the address */
    u32 nq;
} ArpEnt;
static ArpEnt s_arp[MAX_ARP];

static void arp_drop_queue(ArpEnt *e)
{
    while (e->q) {
        NetBuf *b = e->q;
        e->q = b->next;
        nb_free(b);
        DROP(DR_ARP_FAIL);
    }
    e->nq = 0;
}

static void arp_send(NetIf *ifc, u16 op, const u8 *tha, u32 tpa)
{
    u8 p[28];
    wr16(p, 1);
    wr16(p + 2, ETYPE_IP);
    p[4] = ETH_ALEN;
    p[5] = 4;
    wr16(p + 6, op);
    memcpy(p + 8, ifc->dev->mac, ETH_ALEN);
    wr32(p + 14, ifc->ip);
    memcpy(p + 18, op == ARPOP_REQUEST ? (const u8 *)"\0\0\0\0\0\0" : tha, ETH_ALEN);
    wr32(p + 24, tpa);

    if (op == ARPOP_REQUEST) {
        g_nc.arp_req_out++;
    } else {
        g_nc.arp_rep_out++;
    }

    eth_send(ifc, op == ARPOP_REQUEST ? s_bcast_mac : tha, ETYPE_ARP, p, sizeof p, 0);
}

static ArpEnt *arp_find(int ifx, u32 ip)
{
    for (int i = 0; i < MAX_ARP; i++) {
        if (s_arp[i].state != ARP_FREE && s_arp[i].ip == ip && s_arp[i].ifx == ifx) {
            return &s_arp[i];
        }
    }
    return NULL;
}

static int arp_is_gw(const ArpEnt *x)
{
    return x->ifx < (u16)g_nif && g_if[x->ifx].gw != 0 && x->ip == g_if[x->ifx].gw;
}

/* A free entry, else the oldest non-gateway ARP_OK entry, else the oldest
   non-gateway ARP_PENDING entry (protecting the configured gateway). */
static ArpEnt *arp_new(int ifx, u32 ip)
{
    ArpEnt *ok_vic = NULL, *pend_vic = NULL;
    for (int i = 0; i < MAX_ARP; i++) {
        ArpEnt *x = &s_arp[i];
        if (x->state == ARP_FREE) {
            ok_vic = x;
            break;
        }

        if (arp_is_gw(x)) {
            continue;
        }

        if (x->state == ARP_OK) {
            if (!ok_vic || x->t < ok_vic->t) {
                ok_vic = x;
            }
        } else if (x->state == ARP_PENDING) {
            if (!pend_vic || x->t < pend_vic->t) {
                pend_vic = x;
            }
        }
    }

    ArpEnt *e = ok_vic ? ok_vic : pend_vic;
    if (!e) {
        full_log(FL_ARP);
        return NULL;
    }

    arp_drop_queue(e);
    memset(e, 0, sizeof *e);
    e->ip = ip;
    e->ifx = (u16)ifx;
    return e;
}

static void arp_flush_if(int ifx)
{
    for (int i = 0; i < MAX_ARP; i++) {
        if (s_arp[i].state != ARP_FREE && s_arp[i].ifx == ifx) {
            arp_drop_queue(&s_arp[i]);
            s_arp[i].state = ARP_FREE;
        }
    }
}

static void arp_resolved(ArpEnt *e, const u8 *mac)
{
    NetIf *ifc = &g_if[e->ifx];
    memcpy(e->mac, mac, ETH_ALEN);
    e->state = ARP_OK;
    e->t = net_now() + ARP_TTL_US;
    while (e->q) {
        NetBuf *b = e->q;
        e->q = b->next;
        eth_send(ifc, e->mac, ETYPE_IP, b->data, b->len, 0);
        nb_free(b);
    }
    e->nq = 0;
}

static void arp_input(NetIf *ifc, const u8 *p, u32 len)
{
    int ifx = (int)(ifc - g_if), for_us;
    u16 op;
    u32 spa, tpa;
    const u8 *sha;
    ArpEnt *e;

    if (len < 28 || rd16(p) != 1 || rd16(p + 2) != ETYPE_IP || p[4] != ETH_ALEN || p[5] != 4) {
        DROP(DR_ARP_BAD);
        return;
    }

    op = rd16(p + 6);
    sha = p + 8;
    spa = rd32(p + 14);
    tpa = rd32(p + 24);

    if (op != ARPOP_REQUEST && op != ARPOP_REPLY) {
        DROP(DR_ARP_BAD);
        return;
    }

    if (!ifc->ip) {
        return; /* no address yet: nothing to answer or learn */
    }

    /* The sender must be a unicast station of our subnet other than us. */
    if ((sha[0] & 1) || !memcmp(sha, "\0\0\0\0\0\0", ETH_ALEN) ||
        !memcmp(sha, ifc->dev->mac, ETH_ALEN) || !spa || ((spa ^ ifc->ip) & ifc->mask) ||
        (spa | ifc->mask) == IP_BCAST || spa == ifc->ip) {
        if (spa == ifc->ip && memcmp(sha, ifc->dev->mac, ETH_ALEN)) {
            /* An address conflict, or forged frames: one line per 10 s at most. */
            static u64 last;

            u64 now = net_now();
            if (!last || now - last >= FULL_LOG_US) {
                last = now ? now : 1;
                kprintf("net: %s: %u.%u.%u.%u is also used by %02x:%02x:%02x:%02x:%02x:%02x\n",
                        ifc->name, spa >> 24, (spa >> 16) & 255, (spa >> 8) & 255, spa & 255,
                        sha[0], sha[1], sha[2], sha[3], sha[4], sha[5]);
            }
        }

        DROP(DR_ARP_SPOOF);
        return;
    }

    for_us = tpa == ifc->ip;
    if (op == ARPOP_REPLY && for_us && memcmp(p + 18, ifc->dev->mac, ETH_ALEN)) {
        DROP(DR_ARP_SPOOF); /* a reply to us must name our MAC */
        return;
    }

    e = arp_find(ifx, spa);

    if (!for_us) {
        /* Not addressed to us (e.g. gratuitous): it may only confirm what we know. */
        if (e && e->state == ARP_OK && !memcmp(e->mac, sha, ETH_ALEN)) {
            e->t = net_now() + ARP_TTL_US;
        } else if (e) {
            DROP(DR_ARP_SPOOF);
        }

        return;
    }

    if (op == ARPOP_REPLY) {
        /* A reply is accepted only while we are asking for that address. */
        if (e && e->state == ARP_PENDING) {
            arp_resolved(e, sha);
        } else if (e && !memcmp(e->mac, sha, ETH_ALEN)) {
            e->t = net_now() + ARP_TTL_US;
        } else {
            DROP(DR_ARP_SPOOF);
        }

        return;
    }

    if (e && e->state == ARP_OK && memcmp(e->mac, sha, ETH_ALEN) != 0) {
        DROP(DR_ARP_SPOOF); /* do not overwrite a known MAC from an ARP request */
        return;
    }

    if (!e) {
        e = arp_new(ifx, spa); /* a request for us: learn the sender (RFC 826) */
    }

    if (e) {
        arp_resolved(e, sha);
    }

    arp_send(ifc, ARPOP_REPLY, sha, spa);
}

/* Send an IPv4 packet (header included, ETH_HDR writable bytes before it)
   to next hop nh on ifc. */
static int arp_output(NetIf *ifc, u32 nh, const u8 *pkt, u32 len)
{
    int ifx = (int)(ifc - g_if);
    ArpEnt *e = arp_find(ifx, nh);
    NetBuf *b;

    if (e && e->state == ARP_OK && e->t > net_now()) {
        return eth_send(ifc, e->mac, ETYPE_IP, pkt, len, 1);
    }

    if (!e) {
        if (!(e = arp_new(ifx, nh))) {
            DROP(DR_ARP_QFULL);
            return NE_NOBUFS;
        }
    }

    if (e->state != ARP_PENDING) { /* new, or expired: ask (again) */
        e->state = ARP_PENDING;
        e->tries = 1;
        e->t = net_now() + ARP_RETRY_US;
        arp_send(ifc, ARPOP_REQUEST, NULL, nh);
    }

    if (e->nq >= ARP_QUEUE_CAP || !(b = nb_alloc())) {
        DROP(DR_ARP_QFULL);
        return 0; /* lost like on the wire */
    }

    memcpy(b->data, pkt, len);
    b->len = len;

    if (!e->q) {
        e->q = b;
    } else {
        NetBuf *x = e->q;
        while (x->next) {
            x = x->next;
        }
        x->next = b;
    }

    e->nq++;
    return 0;
}

static u64 arp_timer(u64 now)
{
    u64 next = NEVER;
    for (int i = 0; i < MAX_ARP; i++) {
        ArpEnt *e = &s_arp[i];
        if (e->state != ARP_PENDING) {
            continue;
        }

        if (now >= e->t) {
            if (e->tries >= ARP_TRIES) {
                arp_drop_queue(e);
                e->state = ARP_FREE;
                continue;
            }

            e->tries++;
            e->t = now + ARP_RETRY_US;
            arp_send(&g_if[e->ifx], ARPOP_REQUEST, NULL, e->ip);
        }

        if (e->t < next) {
            next = e->t;
        }
    }
    return next;
}

static void eth_input(NetIf *ifc, const u8 *f, u32 len, u32 csum_ok)
{
    int bc;

    if (len < ETH_HDR) {
        DROP(DR_ETH_SHORT);
        return;
    }

    bc = !memcmp(f, s_bcast_mac, ETH_ALEN);
    if (!bc && memcmp(f, ifc->dev->mac, ETH_ALEN)) {
        DROP(DR_IP_NOTUS); /* multicast: no group is joined */
        return;
    }

    switch (rd16(f + 12)) {
    case ETYPE_ARP: arp_input(ifc, f + ETH_HDR, len - ETH_HDR); break;
    case ETYPE_IP: ip_input(ifc, f + ETH_HDR, len - ETH_HDR, bc, csum_ok); break;
    default: DROP(DR_ETH_TYPE);
    }
}

/* ------------------------------------------------------------------ */
/* IPv4 output                                                          */
/* ------------------------------------------------------------------ */

int is_local_ip(u32 ip)
{
    if (ip >> 24 == IN_LOOPBACKNET) {
        return 1;
    }

    for (int i = 1; i < g_nif; i++) {
        if (g_if[i].ip && g_if[i].ip == ip) {
            return 1;
        }
    }
    return 0;
}

int is_bcast_ip(u32 ip)
{
    if (ip == IP_BCAST) {
        return 1;
    }

    for (int i = 1; i < g_nif; i++) {
        if (g_if[i].ip && g_if[i].mask != IP_BCAST && ip == (g_if[i].ip | ~g_if[i].mask)) {
            return 1;
        }
    }
    return 0;
}

/* Interface and next hop for dst; NULL if there is no route. Broadcasts
   are handled by the caller. */
static NetIf *route(u32 dst, u32 *nh)
{
    *nh = dst;

    if (is_local_ip(dst)) {
        return &g_if[0];
    }

    for (int i = 1; i < g_nif; i++) {
        NetIf *f = &g_if[i];
        if (f->ip && !((dst ^ f->ip) & f->mask)) {
            return f;
        }
    }
    for (int i = 1; i < g_nif; i++) {
        NetIf *f = &g_if[i];
        if (f->ip && f->gw) {
            *nh = f->gw;
            return f;
        }
    }
    return NULL;
}

int ip_route(u32 dst, u32 *src, u32 *mtu)
{
    u32 nh;

    NetIf *f = is_bcast_ip(dst) ? NULL : route(dst, &nh);
    if (!f) {
        return NE_NETUNREACH;
    }

    *src = f == &g_if[0] ? (dst >> 24 == IN_LOOPBACKNET ? IP_LOOPBACK : dst) : f->ip;
    *mtu = f->mtu;
    return 0;
}

/* Queue an IPv4 packet (header h, then data) for the loopback interface.
   0, or NE_TXFULL if the queue has no room. */
static int loop_enqueue(const u8 *h, u32 hl, const u8 *data, u32 n)
{
    u32 len = hl + n, need = (4 + len + 3) & ~3u, tail, pad = 0;
    if (!s_lring || len > LOOP_MTU) {
        DROP(DR_NOBUF);
        return NE_NOBUFS;
    }

    if (!s_llen) {
        s_lhead = 0;
    }

    tail = (s_lhead + s_llen) % LOOP_RING;
    if (tail >= s_lhead && LOOP_RING - tail < need) {
        pad = LOOP_RING - tail; /* continue at offset 0 */
    }

    if (s_llen + pad + need > LOOP_RING) {
        return NE_TXFULL;
    }

    if (pad) {
        *(u32 *)(s_lring + tail) = LRING_WRAP;
        s_llen += pad;
        tail = 0;
    }

    *(u32 *)(s_lring + tail) = len;
    memcpy(s_lring + tail + 4, h, hl);
    memcpy(s_lring + tail + 4 + hl, data, n);
    s_llen += need;
    net_wake();
    return 0;
}

static u32 ip_header(u8 *h, u32 src, u32 dst, u8 proto, u8 ttl, u16 id, u16 frag, u32 plen)
{
    h[0] = 0x45;
    h[1] = 0;
    wr16(h + 2, IP_HDR + plen);
    wr16(h + 4, id);
    wr16(h + 6, frag);
    h[8] = ttl;
    h[9] = proto;
    wr16(h + 10, 0);
    wr32(h + 12, src);
    wr32(h + 16, dst);
    wr16(h + 10, cs_fold(cs_add(0, h, IP_HDR)));
    return IP_HDR;
}

/* One packet (or fragment) out of ifc to next hop nh; bc: link broadcast.
   room: NET_HEADROOM writable bytes precede data, the packet is built in
   front of it; else it is copied once, behind room for the headers. */
static int ip_out1(NetIf *ifc, u32 nh, int bc, u32 src, u32 dst, u8 proto, u8 ttl, u16 id, u16 frag,
                   const u8 *data, u32 n, int room)
{
    u8 buf[NET_HEADROOM + ETH_MTU], *pkt = buf + ETH_HDR;

    if (n > ifc->mtu - IP_HDR) {
        return NE_MSGSIZE;
    }

    g_nc.ip_out++;

    if (!ifc->dev) {
        ip_header(pkt, src, dst, proto, ttl, id, frag, n);
        return loop_enqueue(pkt, IP_HDR, data, n);
    }

    if (room) {
        pkt = (u8 *)data - IP_HDR;
    } else {
        memcpy(pkt + IP_HDR, data, n);
    }

    ip_header(pkt, src, dst, proto, ttl, id, frag, n);

    if (bc) {
        return eth_send(ifc, s_bcast_mac, ETYPE_IP, pkt, IP_HDR + n, 1);
    }

    return arp_output(ifc, nh, pkt, IP_HDR + n);
}

/* Fragment payload as needed and send it on ifc. */
static int ip_out(NetIf *ifc, u32 nh, int bc, u32 src, u32 dst, u8 proto, u8 ttl, const u8 *p,
                  u32 len, int flags)
{
    u32 max = ifc->mtu - IP_HDR, step = max & ~7u;
    u16 id = s_ipid++;
    int r = 0;

    if (len <= max) {
        return ip_out1(ifc, nh, bc, src, dst, proto, ttl, id, (flags & IPF_DF) ? 0x4000 : 0, p, len,
                       flags & IPF_ROOM);
    }

    if (flags & IPF_DF) {
        return NE_MSGSIZE;
    }

    for (u32 off = 0; off < len && !r; off += step) {
        u32 n = len - off < step ? len - off : step;
        u16 frag = (u16)(off / 8) | (off + n < len ? 0x2000 : 0);
        g_nc.frag_out++;
        r = ip_out1(ifc, nh, bc, src, dst, proto, ttl, id, frag, p + off, n, 0);
    }
    return r;
}

int ip_send(u32 src, u32 dst, u8 proto, u8 ttl, const u8 *payload, u32 len, int flags)
{
    u32 nh;
    NetIf *f;

    if (len > REASM_MAX) {
        return NE_MSGSIZE;
    }

    if (is_bcast_ip(dst)) {
        /* Every configured device whose subnet it is (all for 255.255.255.255),
           and a copy to this host as Windows does. */
        int sent = 0;
        for (int i = 1; i < g_nif; i++) {
            NetIf *g = &g_if[i];
            if (!g->ip || (dst != IP_BCAST && dst != (g->ip | ~g->mask))) {
                continue;
            }

            ip_out(g, dst, 1, src ? src : g->ip, dst, proto, ttl, payload, len, flags);
            sent = 1;
        }

        if (!src) {
            src = sent ? net_local_ip() : IP_LOOPBACK;
        }

        return ip_out(&g_if[0], dst, 0, src, dst, proto, ttl, payload, len, flags);
    }

    if (!(f = route(dst, &nh))) {
        DROP(DR_NOROUTE);
        return NE_NETUNREACH;
    }

    if (!src) {
        u32 mtu;
        ip_route(dst, &src, &mtu);
    }

    return ip_out(f, nh, 0, src, dst, proto, ttl, payload, len, flags);
}

int ip_send_if(NetIf *ifc, u32 src, u32 dst, u8 proto, const u8 *payload, u32 len)
{
    if (!ifc->dev || dst != IP_BCAST) {
        return NE_INVAL;
    }

    return ip_out(ifc, dst, 1, src, dst, proto, DEFAULT_TTL, payload, len, 0);
}

/* ------------------------------------------------------------------ */
/* ICMP                                                                 */
/* ------------------------------------------------------------------ */
static u64 s_icmp_sec;
static u32 s_icmp_n;

/* Destination unreachable (type 3) or time exceeded (11) about the
   received packet ip (header and at least its first 8 payload bytes). */
static void icmp_error(u8 type, u8 code, u32 our, const u8 *ip, u32 len)
{
    u8 m[8 + 60 + 8];
    u32 ihl = (ip[0] & 15) * 4u, n = ihl + 8 < len ? ihl + 8 : len;

    u64 sec = net_now() / 1000000;
    if (sec != s_icmp_sec) {
        s_icmp_sec = sec;
        s_icmp_n = 0;
    }

    if (++s_icmp_n > ICMP_ERR_PER_S) {
        return;
    }

    memset(m, 0, 8);
    m[0] = type;
    m[1] = code;
    memcpy(m + 8, ip, n);
    wr16(m + 2, cs_fold(cs_add(0, m, 8 + n)));
    g_nc.icmp_out++;
    ip_send(our, rd32(ip + 12), IPPROTO_ICMP, DEFAULT_TTL, m, 8 + n, 0);
}

static int icmp_code_err(u8 type, u8 code, int *hard)
{
    *hard = 0;

    if (type == ICMP_TIME_EXCEEDED) {
        return NE_HOSTUNREACH;
    }

    switch (code) {
    case ICMP_NET_UNREACH:
    case ICMP_NET_UNKNOWN:
    case ICMP_NET_ANO:
    case ICMP_NET_UNR_TOS: return NE_NETUNREACH;
    case ICMP_PROT_UNREACH:
    case ICMP_PORT_UNREACH: *hard = 1; return NE_PORTUNREACH;
    case ICMP_FRAG_NEEDED: return 0; /* fragmentation needed: no path MTU discovery */
    }
    return NE_HOSTUNREACH;
}

static void udp_icmp(u32 src, u16 sport, u32 dst, u16 dport, int err);

/* Queue one datagram (DgHdr, then its n bytes) on UDP or ICMP socket id. */
static void dg_queue(int id, u32 src, u16 port, const u8 *d, u32 n)
{
    NSock *s = &g_ns[id];
    DgHdr h;
    h.len = n;
    h.ip = src;
    h.port = port;
    h.pad = 0;

    if (sizeof h + n > bq_room(&s->rq) || !bq_put(&s->rq, s->rq.len, &h, sizeof h) ||
        !bq_put(&s->rq, s->rq.len + sizeof h, d, n)) {
        s->rq.ext = s->rq.len; /* a header written without its data is not queued */
        DROP(DR_UDP_FULL);
        return;
    }

    s->rq.len += (u32)sizeof h + n;
    s->ndgram++;
    ns_event(id);
}

static void icmp_input(u32 src, u32 dst, int bc, const u8 *p, u32 len)
{
    g_nc.icmp_in++;

    if (len < 8 || cs_fold(cs_add(0, p, len))) {
        DROP(DR_ICMP_BAD);
        return;
    }

    switch (p[0]) {
    case ICMP_ECHO: /* echo request */
        if (bc || p[1]) {
            return;
        }

        memcpy(s_big, p, len);
        s_big[0] = ICMP_ECHOREPLY;
        wr16(s_big + 2, 0);
        wr16(s_big + 2, cs_fold(cs_add(0, s_big, len)));
        g_nc.icmp_out++;
        ip_send(dst, src, IPPROTO_ICMP, DEFAULT_TTL, s_big, len, IPF_ROOM);
        return;
    case ICMP_ECHOREPLY: { /* echo reply: to the ping socket with this id */
        u16 id = rd16(p + 4);
        for (int i = 0; i < MAX_SOCKETS; i++) {
            NSock *s = &g_ns[i];
            if (!s->used || s->type != NS_ICMP || s->echo_id != id) {
                continue;
            }

            dg_queue(i, src, rd16(p + 6), p + 8, len - 8);
            return;
        }
        return;
    }
    case ICMP_DEST_UNREACH:
    case ICMP_TIME_EXCEEDED: { /* destination unreachable, time exceeded */
        const u8 *q = p + 8;
        u32 ql = len - 8, ihl, qsrc, qdst;
        int err, hard;

        if (ql < IP_HDR || (q[0] >> 4) != 4 || (ihl = (q[0] & 15) * 4u) < IP_HDR || ql < ihl + 8) {
            DROP(DR_ICMP_BAD);
            return;
        }

        qsrc = rd32(q + 12);
        qdst = rd32(q + 16);

        if (!is_local_ip(qsrc) || (rd16(q + 6) & 0x1FFF)) {
            return; /* not ours, or not a first fragment */
        }

        if (!(err = icmp_code_err(p[0], p[1], &hard))) {
            return;
        }

        if (q[9] == IPPROTO_UDP) {
            udp_icmp(qsrc, rd16(q + ihl), qdst, rd16(q + ihl + 2), err);
        } else if (q[9] == IPPROTO_TCP) {
            tcp_icmp(qsrc, rd16(q + ihl), qdst, rd16(q + ihl + 2), rd32(q + ihl + 4),
                     err == NE_PORTUNREACH ? NE_CONNREFUSED : err, hard);
        }

        return;
    }
    }
}

/* ------------------------------------------------------------------ */
/* IPv4 input and reassembly                                            */
/* ------------------------------------------------------------------ */
typedef struct Reasm {
    u8 used, proto, ttl, bc;
    u16 id, ifx;
    u32 src, dst;
    u32 total; /* payload length, 0 until the last fragment came */
    u32 units; /* 8-byte units received */
    u64 expire;
    u8 *buf;                             /* REASM_PAGES pages */
    u8 bits[REASM_PAGES * 4096 / 8 / 8]; /* one bit per 8-byte unit */
} Reasm;
static Reasm s_reasm[MAX_REASM];

static void reasm_free(Reasm *r)
{
    if (r->buf) {
        pages_free(r->buf, REASM_PAGES);
    }

    memset(r, 0, sizeof *r);
}

static u64 reasm_timer(u64 now)
{
    u64 next = NEVER;
    for (int i = 0; i < MAX_REASM; i++) {
        Reasm *r = &s_reasm[i];
        if (!r->used) {
            continue;
        }

        if (now >= r->expire) {
            DROP(DR_FRAG_TIMEOUT);
            reasm_free(r);
        } else if (r->expire < next) {
            next = r->expire;
        }
    }
    return next;
}

static void ip_deliver(NetIf *ifc, u32 src, u32 dst, u8 proto, int bc, const u8 *p, u32 len,
                       const u8 *hdr, u32 hlen, u32 csum_ok);

/* A fragment (off in bytes, mf = more fragments) of datagram (src, dst,
   id, proto). Delivers the datagram when it is complete. */
static void reasm_input(NetIf *ifc, const u8 *hdr, u32 src, u32 dst, u16 id, u8 proto, int bc,
                        u32 off, int mf, const u8 *p, u32 n)
{
    Reasm *r = NULL, *fr = NULL, *oldest = NULL;
    u32 end = off + n, u0, u1;
    g_nc.frag_in++;

    if (!n || end > REASM_MAX || (mf && (n & 7))) {
        DROP(DR_FRAG_BAD);
        return;
    }

    for (int i = 0; i < MAX_REASM; i++) {
        Reasm *x = &s_reasm[i];
        if (x->used && x->src == src && x->dst == dst && x->id == id && x->proto == proto) {
            r = x;
        } else if (!x->used && !fr) {
            fr = x;
        } else if (x->used && (!oldest || x->expire < oldest->expire)) {
            oldest = x;
        }
    }

    if (!r) {
        if (!fr) {
            full_log(FL_REASM);
            DROP(DR_FRAG_FULL);

            if (!oldest) {
                return;
            }

            reasm_free(oldest);
            fr = oldest;
        }

        r = fr;
        memset(r, 0, sizeof *r);

        if (!(r->buf = pages_alloc(REASM_PAGES, 0))) {
            DROP(DR_FRAG_FULL);
            return;
        }

        r->used = 1;
        r->src = src;
        r->dst = dst;
        r->id = id;
        r->proto = proto;
        r->ifx = (u16)(ifc - g_if);
        r->expire = net_now() + REASM_TIMEOUT_US;
    }

    if (bc) {
        r->bc = 1;
    }

    if (off == 0) {
        r->ttl = hdr[8];
    }

    /* The last fragment fixes the length; nothing may lie beyond it. */
    if (!mf) {
        if (r->total && r->total != end) {
            goto bad;
        }

        for (u32 u = (end + 7) / 8; u < (REASM_MAX + 7) / 8; u++) {
            if (r->bits[u / 8] >> (u % 8) & 1) {
                goto bad;
            }
        }
        r->total = end;
    } else if (r->total && end > r->total) {
        goto bad;
    }

    u0 = off / 8;
    u1 = (end + 7) / 8;
    for (u32 u = u0; u < u1; u++) {
        if (r->bits[u / 8] >> (u % 8) & 1) {
            /* Overlap: only an identical copy (a duplicated fragment) is accepted. */
            u32 a = u * 8 > off ? u * 8 : off, b = u * 8 + 8 < end ? u * 8 + 8 : end;
            if (memcmp(r->buf + a, p + (a - off), b - a)) {
                goto overlap;
            }
        }
    }
    memcpy(r->buf + off, p, n);
    for (u32 u = u0; u < u1; u++) {
        if (!(r->bits[u / 8] >> (u % 8) & 1)) {
            r->bits[u / 8] |= (u8)(1 << (u % 8));
            r->units++;
        }
    }

    if (r->total && r->units == (r->total + 7) / 8) {
        g_nc.reasm_ok++;
        ip_deliver(ifc, r->src, r->dst, r->proto, r->bc, r->buf, r->total, NULL, 0, 0);
        reasm_free(r);
    }

    return;
overlap:
    DROP(DR_FRAG_OVERLAP);
    reasm_free(r);
    return;
bad:
    DROP(DR_FRAG_BAD);
    reasm_free(r);
}

static void udp_input(NetIf *ifc, u32 src, u32 dst, int bc, const u8 *p, u32 len, const u8 *hdr,
                      u32 hlen, int csum_ok);

/* hdr/hlen: the IPv4 header and what follows, for ICMP errors (NULL
   after reassembly: no ICMP error is sent then). */
static void ip_deliver(NetIf *ifc, u32 src, u32 dst, u8 proto, int bc, const u8 *p, u32 len,
                       const u8 *hdr, u32 hlen, u32 csum_ok)
{
    int l4ok = !ifc->dev || (csum_ok & NET_RXCSUM_L4) != 0;
    switch (proto) {
    case IPPROTO_ICMP: icmp_input(src, dst, bc, p, len); break;
    case IPPROTO_UDP: udp_input(ifc, src, dst, bc, p, len, hdr, hlen, l4ok); break;
    case IPPROTO_TCP:
        if (bc) {
            DROP(DR_TCP_BAD);
        } else {
            tcp_input(src, dst, p, len, l4ok);
        }

        break;
    default:
        DROP(DR_PROTO);

        if (!bc && hdr) {
            icmp_error(ICMP_DEST_UNREACH, ICMP_PROT_UNREACH, dst, hdr, hlen);
        }
    }
}

static int dhcp_waiting(const NetIf *ifc)
{
    return ifc->dev && ifc->cfg == CFG_DHCP && ifc->dh_state != DH_BOUND && ifc->dh_state != DH_OFF;
}

static void ip_input(NetIf *ifc, const u8 *p, u32 len, int l2bcast, u32 csum_ok)
{
    u32 ihl, tot, src, dst, off;
    u16 frag;
    int bc;
    g_nc.ip_in++;

    if (len < IP_HDR || (p[0] >> 4) != 4 || (ihl = (p[0] & 15) * 4u) < IP_HDR || ihl > len ||
        (tot = rd16(p + 2)) < ihl || tot > len) {
        DROP(DR_IP_BAD);
        return;
    }

    if (!(csum_ok & NET_RXCSUM_IP) && cs_fold(cs_add(0, p, ihl))) {
        DROP(DR_IP_CSUM);
        return;
    }

    src = rd32(p + 12);
    dst = rd32(p + 16);
    frag = rd16(p + 6);

    /* No replies to broadcast, multicast, or (from a device) loopback sources. */
    if (src >= INADDR_UNSPEC_GROUP ||
        (ifc->dev && (src >> 24 == IN_LOOPBACKNET || src >> 24 == 0 || is_local_ip(src))) ||
        is_bcast_ip(src) || (frag & 0x8000)) {
        DROP(DR_IP_BAD);
        return;
    }

    bc = is_bcast_ip(dst) || (ifc->ip && dst == (ifc->ip | ~ifc->mask));
    if (!bc && !(ifc->dev ? dst == ifc->ip && ifc->ip : is_local_ip(dst)) &&
        !(ifc->dev && p[9] == IPPROTO_UDP && dhcp_waiting(ifc))) {
        DROP(DR_IP_NOTUS);
        return;
    }

    if (l2bcast && !bc && ifc->ip) { /* unicast IP in a broadcast frame */
        DROP(DR_IP_NOTUS);
        return;
    }

    off = (frag & 0x1FFFu) * 8;
    if ((frag & 0x2000) || off) {
        reasm_input(ifc, p, src, dst, rd16(p + 4), p[9], bc, off, (frag & 0x2000) != 0, p + ihl,
                    tot - ihl);
        return;
    }

    ip_deliver(ifc, src, dst, p[9], bc, p + ihl, tot - ihl, p, tot, csum_ok);
}

/* ------------------------------------------------------------------ */
/* UDP                                                                  */
/* ------------------------------------------------------------------ */

int udp_output(NetIf *ifc, u32 src, u16 sport, u32 dst, u16 dport, const u8 *data, u32 len, u8 ttl)
{
    u32 mtu;
    u16 cs;

    if (len > UDP_MAX) {
        return NE_MSGSIZE;
    }

    if (!src && !ifc && !is_bcast_ip(dst) && ip_route(dst, &src, &mtu)) {
        DROP(DR_NOROUTE);
        return NE_NETUNREACH;
    }

    if (!src && !ifc) {
        src = net_local_ip() ? net_local_ip() : IP_LOOPBACK; /* broadcast */
    }

    if (data != s_big + UDP_HDR) {
        memcpy(s_big + UDP_HDR, data, len);
    }

    wr16(s_big, sport);
    wr16(s_big + 2, dport);
    wr16(s_big + 4, len + UDP_HDR);
    wr16(s_big + 6, 0);
    cs = cs_fold(cs_add(cs_pseudo(src, dst, IPPROTO_UDP, len + UDP_HDR), s_big, len + UDP_HDR));
    wr16(s_big + 6, cs ? cs : 0xFFFF);
    g_nc.udp_out++;

    if (ifc) {
        return ip_send_if(ifc, src, dst, IPPROTO_UDP, s_big, len + UDP_HDR);
    }

    return ip_send(src, dst, IPPROTO_UDP, ttl, s_big, len + UDP_HDR, IPF_ROOM);
}

static int udp_match(const NSock *s, u32 src, u16 sport, u32 dst, u16 dport, int bc)
{
    if (!s->used || s->type != NS_UDP || !s->bound || s->lport != dport || s->shut_rd) {
        return 0;
    }

    if (s->lip && s->lip != dst && !bc) {
        return 0;
    }

    if (s->peer && (s->rip != src || s->rport != sport)) {
        return 0;
    }

    return 1;
}

static void udp_input(NetIf *ifc, u32 src, u32 dst, int bc, const u8 *p, u32 len, const u8 *hdr,
                      u32 hlen, int csum_ok)
{
    u32 ulen;
    u16 sport, dport;
    int hit = 0;
    g_nc.udp_in++;

    if (len < UDP_HDR || (ulen = rd16(p + 4)) < UDP_HDR || ulen > len) {
        DROP(DR_UDP_BAD);
        return;
    }

    if (!csum_ok && rd16(p + 6) &&
        cs_fold(cs_add(cs_pseudo(src, dst, IPPROTO_UDP, ulen), p, ulen))) {
        DROP(DR_UDP_CSUM);
        return;
    }

    sport = rd16(p);

    dport = rd16(p + 2);
    if (ifc->dev && dport == DH_CLIENT_PORT && sport == DH_SERVER_PORT) {
        dhcp_input(ifc, src, p + UDP_HDR, ulen - UDP_HDR);
        return;
    }

    if (!bc && dns_input(src, sport, dport, p + UDP_HDR, ulen - UDP_HDR)) {
        return;
    }

    if (!bc && ifc->dev && dst != ifc->ip) { /* accepted for DHCP only */
        DROP(DR_IP_NOTUS);
        return;
    }

    /* Unicast: the socket bound to this exact address first, then a
       wildcard one. Broadcast: every matching socket. */
    for (int pass = 0; pass < 2 && !hit; pass++) {
        for (int i = 0; i < MAX_SOCKETS; i++) {
            NSock *s = &g_ns[i];
            if (!udp_match(s, src, sport, dst, dport, bc) ||
                (!bc && (pass == 0) != (s->lip != 0))) {
                continue;
            }

            dg_queue(i, src, sport, p + UDP_HDR, ulen - UDP_HDR);
            hit = 1;

            if (!bc) {
                break;
            }
        }
    }

    if (!hit) {
        DROP(DR_UDP_NOPORT);

        if (!bc && hdr) {
            icmp_error(ICMP_DEST_UNREACH, ICMP_PORT_UNREACH, dst, hdr, hlen);
        }
    }
}

/* An ICMP error about a datagram src:sport sent to dst:dport: the next
   receive on the socket that sent it reports it (Windows does this). */
static void udp_icmp(u32 src, u16 sport, u32 dst, u16 dport, int err)
{
    for (int i = 0; i < MAX_SOCKETS; i++) {
        NSock *s = &g_ns[i];
        if (!s->used || s->type != NS_UDP || !s->bound || s->lport != sport ||
            (s->lip && s->lip != src)) {
            continue;
        }

        if (s->peer && (s->rip != dst || s->rport != dport)) {
            continue;
        }

        s->rx_err = err;
        ns_event(i);
        return;
    }
}

/* ------------------------------------------------------------------ */
/* Sockets                                                              */
/* ------------------------------------------------------------------ */

NSock *ns_get(int id) { return id >= 0 && id < MAX_SOCKETS && g_ns[id].used ? &g_ns[id] : NULL; }

void ns_event(int id)
{
    NSock *s = &g_ns[id];
    sched_wake(s);

    if (s->used && s->notify) {
        s->notify(s->nctx);
    }
}

void *ns_chan(int id) { return &g_ns[id & (MAX_SOCKETS - 1)]; }

void ns_set_notify(int id, void (*fn)(void *ctx), void *ctx)
{
    NSock *s = ns_get(id);
    if (!s) {
        return;
    }

    s->notify = fn;
    s->nctx = ctx;
}

int port_in_use(int type, u32 ip, u16 port, int reuse, int self)
{
    for (int i = 0; i < MAX_SOCKETS; i++) {
        NSock *s = &g_ns[i];
        if (i == self || !s->used || s->type != type || !s->bound || s->lport != port) {
            continue;
        }

        if (s->lip && ip && s->lip != ip) {
            continue;
        }

        if (!reuse) {
            return 1;
        }
    }
    return 0;
}

u16 port_ephemeral(int type, u32 ip)
{
    for (int k = 0; k < 64; k++) {
        u16 p = (u16)(49152 + net_rand() % 16384);
        if (!port_in_use(type, ip, p, 0, -1) && (type != NS_TCP || !tcp_port_used(ip, p))) {
            return p;
        }
    }
    for (u32 p = 49152; p < 65536; p++) {
        if (!port_in_use(type, ip, (u16)p, 0, -1) &&
            (type != NS_TCP || !tcp_port_used(ip, (u16)p))) {
            return (u16)p;
        }
    }
    return 0;
}

static u16 echo_id_new(void)
{
    for (;;) {
        u16 id = (u16)net_rand();
        int used = 0;
        for (int i = 0; i < MAX_SOCKETS; i++) {
            if (g_ns[i].used && g_ns[i].type == NS_ICMP && g_ns[i].echo_id == id) {
                used = 1;
            }
        }

        if (!used) {
            return id;
        }
    }
}

int ns_open(int type)
{
    if (type != NS_TCP && type != NS_UDP && type != NS_ICMP) {
        return NE_INVAL;
    }

    for (int i = 0; i < MAX_SOCKETS; i++) {
        NSock *s = &g_ns[i];
        if (s->used) {
            continue;
        }

        memset(s, 0, sizeof *s);
        s->used = 1;
        s_ns_open++;
        s->type = (u8)type;
        s->ttl = DEFAULT_TTL;
        s->rcvbuf = s->sndbuf = SOCKBUF_DEFAULT;
        s->rq.cap = SOCKBUF_DEFAULT;
        s->ka_time = 7200000; /* Windows defaults: 2 h idle, 1 s interval, 10 probes */
        s->ka_intvl = 1000;
        s->ka_cnt = 10;
        s->tcb = -1;

        if (type == NS_ICMP) {
            s->echo_id = echo_id_new();
        }

        return i;
    }
    full_log(FL_SOCK);
    return NE_NOBUFS;
}

void ns_close(int id, int abort)
{
    NSock *s = ns_get(id);
    if (!s) {
        return;
    }

    s->notify = NULL;

    if (s->type == NS_TCP) {
        tcp_close(s, abort);
    }

    bq_release(&s->rq);
    s->used = 0;
    s_ns_open--;

    if (!s_ns_open && !g_net_pages) {
        net_page_cache_drain();
    }

    sched_wake(s);
}

int ns_bind(int id, u32 ip, u16 port)
{
    NSock *s = ns_get(id);
    if (!s) {
        return NE_INVAL;
    }

    if (s->bound) {
        return NE_INVAL;
    }

    if (ip && !is_local_ip(ip)) {
        return NE_ADDRNOTAVAIL;
    }

    if (!port) {
        if (!(port = port_ephemeral(s->type, ip))) {
            return NE_NOBUFS;
        }
    } else if (port_in_use(s->type, ip, port, s->reuse, id)) {
        return NE_ADDRINUSE;
    }

    s->lip = ip;
    s->lport = port;
    s->bound = 1;
    return 0;
}

/* connect/send without bind: a wildcard address and an ephemeral port. */
static int auto_bind(NSock *s, int id) { return s->bound ? 0 : ns_bind(id, 0, 0); }

int ns_listen(int id, int backlog)
{
    NSock *s = ns_get(id);
    if (!s) {
        return NE_INVAL;
    }

    if (s->type != NS_TCP) {
        return NE_OPNOTSUPP;
    }

    if (!s->bound) {
        return NE_INVAL;
    }

    if (backlog < 1) {
        backlog = 1;
    }

    if (backlog > MAX_BACKLOG) {
        backlog = MAX_BACKLOG;
    }

    return tcp_listen(s, id, backlog);
}

int ns_accept(int id, u32 *ip, u16 *port)
{
    NSock *s = ns_get(id), *c;
    int nid, r;

    if (!s) {
        return NE_INVAL;
    }

    if (s->type != NS_TCP) {
        return NE_OPNOTSUPP;
    }

    if (!s->listening) {
        return NE_INVAL;
    }

    if (!(tcp_poll(s) & NP_ACCEPT)) {
        return NE_WOULDBLOCK;
    }

    if ((nid = ns_open(NS_TCP)) < 0) {
        return nid;
    }

    c = &g_ns[nid];
    c->reuse = s->reuse;
    c->nodelay = s->nodelay;
    c->keepalive = s->keepalive;
    c->rcvbuf = s->rcvbuf;
    c->sndbuf = s->sndbuf;
    c->rcvbuf_set = s->rcvbuf_set;
    c->sndbuf_set = s->sndbuf_set;
    c->ka_time = s->ka_time;
    c->ka_intvl = s->ka_intvl;
    c->ka_cnt = s->ka_cnt;
    c->ttl = s->ttl;

    if ((r = tcp_accept(s, id, nid)) < 0) {
        c->used = 0;
        s_ns_open--;

        if (!s_ns_open && !g_net_pages) {
            net_page_cache_drain();
        }

        return r;
    }

    if (ip) {
        *ip = c->rip;
    }

    if (port) {
        *port = c->rport;
    }

    return nid;
}

int ns_connect(int id, u32 ip, u16 port)
{
    NSock *s = ns_get(id);
    u32 src, mtu;
    int r;

    if (!s) {
        return NE_INVAL;
    }

    if (s->type == NS_UDP) {
        if (!ip) {
            s->peer = 0;
            s->rip = 0;
            s->rport = 0;
            return 0;
        }

        if (!port) {
            return NE_ADDRNOTAVAIL;
        }

        if (is_bcast_ip(ip) && !s->bcast) {
            return NE_ACCES;
        }

        if ((r = auto_bind(s, id)) < 0) {
            return r;
        }

        s->rip = ip;
        s->rport = port;
        s->peer = 1;
        return 0;
    }

    if (s->type != NS_TCP) {
        return NE_OPNOTSUPP;
    }

    if (!ip || !port || is_bcast_ip(ip) || ip >= INADDR_UNSPEC_GROUP) {
        return NE_ADDRNOTAVAIL;
    }

    if (ip_route(ip, &src, &mtu)) {
        return NE_NETUNREACH;
    }

    if (s->tcb < 0 && (r = auto_bind(s, id)) < 0) {
        return r;
    }

    return tcp_connect(s, id, ip, port);
}

i64 ns_send(int id, const void *buf, u32 len, u32 ip, u16 port)
{
    NSock *s = ns_get(id);
    int r;

    if (!s) {
        return NE_INVAL;
    }

    if (s->type == NS_TCP) {
        return tcp_send(s, buf, len);
    }

    if (s->shut_wr) {
        return NE_SHUTDOWN;
    }

    if (!ip) {
        if (!s->peer) {
            return NE_NOTCONN;
        }

        ip = s->rip;
        port = s->rport;
    }

    if (s->type == NS_ICMP) {
        if (len > UDP_MAX) {
            return NE_MSGSIZE;
        }

        memcpy(s_big + 8, buf, len);
        s_big[0] = ICMP_ECHO;
        s_big[1] = 0;
        wr16(s_big + 2, 0);
        wr16(s_big + 4, s->echo_id);
        wr16(s_big + 6, port);
        wr16(s_big + 2, cs_fold(cs_add(0, s_big, len + 8)));
        g_nc.icmp_out++;
        r = ip_send(0, ip, IPPROTO_ICMP, s->ttl, s_big, len + 8, IPF_ROOM);
    } else {
        if (!port) {
            return NE_ADDRNOTAVAIL;
        }

        if (is_bcast_ip(ip) && !s->bcast) {
            return NE_ACCES;
        }

        if (len > UDP_MAX) {
            return NE_MSGSIZE;
        }

        if ((r = auto_bind(s, id)) < 0) {
            return r;
        }

        r = udp_output(NULL, s->lip, s->lport, ip, port, buf, len, s->ttl);
    }

    if (r == NE_TXFULL) { /* a full transmit queue loses the datagram, as the wire may */
        DROP(DR_TX_FAIL);
        r = 0;
    }

    return r < 0 ? r : (i64)len;
}

u32 ns_send_space(int id)
{
    NSock *s = ns_get(id);
    if (!s) {
        return 0;
    }

    return s->type == NS_TCP ? tcp_send_space(s) : UDP_MAX;
}

i64 ns_recv(int id, void *buf, u32 len, int flags, u32 *ip, u16 *port, u32 *full)
{
    NSock *s = ns_get(id);
    DgHdr h;
    u32 n;

    if (!s) {
        return NE_INVAL;
    }

    if (s->type == NS_TCP) {
        return tcp_recv(s, buf, len, flags & NS_PEEK);
    }

    if (s->rx_err) {
        int e = s->rx_err;

        if (!(flags & NS_PEEK)) {
            s->rx_err = 0;
        }

        return e;
    }

    if (!s->ndgram) {
        return s->shut_rd ? NE_SHUTDOWN : NE_WOULDBLOCK;
    }

    bq_get(&s->rq, 0, &h, sizeof h);
    n = h.len < len ? h.len : len;
    bq_get(&s->rq, sizeof h, buf, n);

    if (ip) {
        *ip = h.ip;
    }

    if (port) {
        *port = h.port;
    }

    if (full) {
        *full = h.len;
    }

    if (!(flags & NS_PEEK)) {
        bq_drop(&s->rq, (u32)sizeof h + h.len);
        s->ndgram--;
    }

    return n;
}

int ns_shutdown(int id, int how)
{
    NSock *s = ns_get(id);
    if (!s || how < 0 || how > SD_BOTH) {
        return NE_INVAL;
    }

    if (s->type == NS_TCP) {
        return tcp_shutdown(s, how);
    }

    if (how != 1) {
        s->shut_rd = 1;
    }

    if (how != 0) {
        s->shut_wr = 1;
    }

    ns_event(id);
    return 0;
}

u32 ns_poll(int id)
{
    NSock *s = ns_get(id);
    u32 m = 0;

    if (!s) {
        return 0;
    }

    if (s->type == NS_TCP) {
        return tcp_poll(s);
    }

    if (s->ndgram) {
        m |= NP_READ | NP_DATA;
    }

    if (s->rx_err || s->shut_rd) {
        m |= NP_READ;
    }

    if (!s->shut_wr) {
        m |= NP_WRITE;
    }

    return m;
}

int ns_error(int id, int clear)
{
    NSock *s = ns_get(id);
    int e;

    if (!s) {
        return NE_INVAL;
    }

    e = s->err;

    if (clear) {
        s->err = 0;
    }

    return e;
}

u32 ns_nread(int id)
{
    NSock *s = ns_get(id);
    if (!s) {
        return 0;
    }

    if (s->type == NS_TCP) {
        return tcp_nread(s);
    }

    return s->rq.len - s->ndgram * (u32)sizeof(DgHdr);
}

int ns_name(int id, int peer, u32 *ip, u16 *port)
{
    NSock *s = ns_get(id);
    if (!s) {
        return NE_INVAL;
    }

    if (s->type == NS_TCP && s->tcb >= 0) {
        return tcp_addr(s, peer, ip, port);
    }

    if (peer) {
        if (!s->peer) {
            return NE_NOTCONN;
        }

        *ip = s->rip;
        *port = s->rport;
        return 0;
    }

    if (!s->bound) {
        return NE_INVAL;
    }

    *ip = s->lip;
    *port = s->lport;

    if (!*ip && s->peer) { /* connected UDP: the address its datagrams leave from */
        u32 mtu;

        if (ip_route(s->rip, ip, &mtu)) {
            *ip = 0;
        }
    }

    return 0;
}

int ns_setopt(int id, int opt, u32 val)
{
    NSock *s = ns_get(id);
    if (!s) {
        return NE_INVAL;
    }

    switch (opt) {
    case NO_REUSEADDR: s->reuse = val != 0; return 0;
    case NO_BROADCAST: s->bcast = val != 0; return 0;
    case NO_KEEPALIVE: s->keepalive = val != 0; break;
    case NO_NODELAY: s->nodelay = val != 0; break;
    case NO_TTL:
        if (!val || val > 255) {
            return NE_INVAL;
        }

        s->ttl = (u8)val;
        return 0;
    case NO_RCVBUF:
    case NO_SNDBUF:
        if (val < SOCKBUF_MIN) {
            val = SOCKBUF_MIN;
        }

        if (val > SOCKBUF_MAX) {
            val = SOCKBUF_MAX;
        }

        if (opt == NO_SNDBUF) {
            s->sndbuf = val;
            s->sndbuf_set = 1;
        } else {
            s->rcvbuf = val;
            s->rcvbuf_set = 1;

            if (val >= s->rq.ext) {
                s->rq.cap = val;
            }
        }

        break;
    case NO_KA_TIME: s->ka_time = val ? val : 1; break;
    case NO_KA_INTVL: s->ka_intvl = val ? val : 1; break;
    case NO_KA_CNT: s->ka_cnt = val ? val : 1; break;
    default: return NE_INVAL;
    }

    if (s->type == NS_TCP) {
        tcp_sockopt(s);
    }

    return 0;
}

int ns_getopt(int id, int opt, u32 *val)
{
    NSock *s = ns_get(id);
    if (!s) {
        return NE_INVAL;
    }

    switch (opt) {
    case NO_REUSEADDR: *val = s->reuse; return 0;
    case NO_BROADCAST: *val = s->bcast; return 0;
    case NO_KEEPALIVE: *val = s->keepalive; return 0;
    case NO_NODELAY: *val = s->nodelay; return 0;
    case NO_TTL: *val = s->ttl; return 0;
    case NO_RCVBUF: *val = s->rcvbuf; return 0;
    case NO_SNDBUF: *val = s->sndbuf; return 0;
    case NO_KA_TIME: *val = s->ka_time; return 0;
    case NO_KA_INTVL: *val = s->ka_intvl; return 0;
    case NO_KA_CNT: *val = s->ka_cnt; return 0;
    case NO_LISTENING: *val = s->listening; return 0;
    }
    return NE_INVAL;
}

/* ------------------------------------------------------------------ */
/* Configuration and the "net" command                                  */
/* ------------------------------------------------------------------ */

u32 net_parse_ip(const char *s, const char **end)
{
    u32 ip = 0;
    for (int i = 0; i < 4; i++) {
        u32 v = 0;
        int d = 0;
        while (*s >= '0' && *s <= '9' && d < 4) {
            v = v * 10 + (u32)(*s++ - '0');
            d++;
        }

        if (!d || d > 3 || v > 255 || (i < 3 && *s++ != '.')) {
            if (end) {
                *end = NULL;
            }

            return 0;
        }

        ip = ip << 8 | v;
    }

    if (end) {
        *end = s;
    }

    return ip;
}

int net_set_static(int ifx, u32 ip, u32 mask, u32 gw, u32 dns)
{
    NetIf *f;

    if (ifx < 1 || ifx >= g_nif) {
        return NE_INVAL;
    }

    f = &g_if[ifx];

    if (!ip || !mask || (gw && ((gw ^ ip) & mask))) {
        return NE_INVAL;
    }

    f->cfg = CFG_STATIC;
    f->dh_state = DH_OFF;
    f->dh_next = NEVER;
    if_configure(f, ip, mask, gw, dns ? &dns : NULL, dns ? 1 : 0);
    return 0;
}

int net_start_dhcp(int ifx)
{
    int any = 0;
    for (int i = 1; i < g_nif; i++) {
        if (ifx >= 0 && i != ifx) {
            continue;
        }

        g_if[i].cfg = CFG_DHCP;
        if_configure(&g_if[i], 0, 0, 0, NULL, 0);

        if (g_if[i].link) {
            dhcp_start(&g_if[i], 0);
        }

        any = 1;
    }
    net_wake();
    return any ? 0 : NE_INVAL;
}

static void put_ip(const char *label, u32 ip)
{
    kprintf("%s%u.%u.%u.%u", label, ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

void net_summary(NetSummary *out)
{
    memset(out, 0, sizeof *out);
    NetIf *pick = NULL;
    for (int i = 1; i < g_nif; i++) {
        NetIf *f = &g_if[i];
        if (!f->dev) {
            continue;
        }

        if (f->dev->link && !f->dev->failed && f->ip) {
            pick = f;
            break;
        }

        if (!pick ||
            (f->dev->link && !f->dev->failed && !(pick->dev->link && !pick->dev->failed))) {
            pick = f;
        }
    }

    if (!pick) {
        out->state = NET_ST_NONE;
        return;
    }

    NetDev *d = pick->dev;
    kstrlcpy(out->name, pick->name, sizeof out->name);
    kstrlcpy(out->model, d->model, sizeof out->model);
    out->ip = pick->ip;
    out->mask = pick->mask;
    out->gw = pick->gw;
    out->dns = pick->ndns ? pick->dns[0] : 0;
    out->speed_mbps = d->speed_mbps;
    out->rx_bytes = d->st.rx_bytes;
    out->tx_bytes = d->st.tx_bytes;
    memcpy(out->mac, d->mac, 6);

    if (!d->link || d->failed) {
        out->state = NET_ST_DOWN;
    } else if (!pick->ip) {
        out->state = NET_ST_DHCP;
    } else {
        out->state = NET_ST_UP;
    }
}

void net_list(void)
{
    static const char *const dh[] = {"off",   "init",     "selecting", "requesting",
                                     "bound", "renewing", "rebinding", "rebooting"};
    u64 now = net_now();
    u32 tcbs, tw, socks = 0;
    for (int i = 0; i < g_nif; i++) {
        NetIf *f = &g_if[i];

        NetDev *d = f->dev;
        if (!d) {
            kprintf("  lo    loopback, 127.0.0.1/8, MTU %u, %llu packets\n", f->mtu,
                    g_nc.loop_pkts);
            continue;
        }

        kprintf("  %-5s %s at %s, MAC %02x:%02x:%02x:%02x:%02x:%02x, link %s", f->name, d->model,
                d->loc, d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5],
                d->failed ? "FAILED"
                : d->link ? "up"
                          : "down");

        if (d->link && d->speed_mbps) {
            kprintf(" %u Mbit/s", d->speed_mbps);
        }

        kprintf("\n        ");

        if (f->ip) {
            u32 bits = 0;
            for (u32 m = f->mask; m & 0x80000000u; m <<= 1) {
                bits++;
            }
            put_ip("", f->ip);
            kprintf("/%u", bits);
            put_ip(" mask ", f->mask);
            put_ip(" gateway ", f->gw);
            for (u32 k = 0; k < f->ndns; k++) {
                put_ip(k ? "," : " dns ", f->dns[k]);
            }
        } else {
            kprintf("no address");
        }

        if (f->cfg == CFG_STATIC) {
            kprintf(" (static)\n");
        } else {
            kprintf(" (DHCP %s", dh[f->dh_state]);

            if (f->dh_state >= DH_BOUND && f->dh_expire > now) {
                kprintf(", lease %llu s left of %u s", (f->dh_expire - now) / 1000000, f->dh_lease);
            }

            kprintf(")\n");
        }

        kprintf("        rx %llu frames %llu bytes, tx %llu frames %llu bytes, rx dropped %llu, "
                "rx errors %llu, tx dropped %llu\n",
                d->st.rx_frames, d->st.rx_bytes, d->st.tx_frames, d->st.tx_bytes, d->st.rx_dropped,
                d->st.rx_errors, d->st.tx_dropped);

        if (d->irq[0]) {
            kprintf("        interrupt %s, %llu taken\n", d->irq, d->st.irqs);
        }
    }
    dns_list();
    for (int i = 0; i < MAX_SOCKETS; i++) {
        socks += g_ns[i].used;
    }
    tcp_stats(&tcbs, &tw);
    kprintf("  sockets %u of %u, TCP connections %u of %u (%u in TIME-WAIT), buffer pages %u, "
            "packet buffers free %u of %u\n",
            socks, MAX_SOCKETS, tcbs, MAX_TCP, tw, g_net_pages, s_nb_nfree, s_nb_count);
    kprintf("  IP in %llu out %llu, fragments in %llu out %llu, reassembled %llu; ICMP in %llu out "
            "%llu; "
            "UDP in %llu out %llu\n",
            g_nc.ip_in, g_nc.ip_out, g_nc.frag_in, g_nc.frag_out, g_nc.reasm_ok, g_nc.icmp_in,
            g_nc.icmp_out, g_nc.udp_in, g_nc.udp_out);
    kprintf(
        "  TCP in %llu out %llu, connects %llu, accepts %llu, retransmissions %llu (timeouts %llu, "
        "fast %llu), resets sent %llu, challenge ACKs %llu\n",
        g_nc.tcp_in, g_nc.tcp_out, g_nc.tcp_conn_open, g_nc.tcp_conn_accept, g_nc.tcp_rexmit,
        g_nc.tcp_rto, g_nc.tcp_fastrexmit, g_nc.tcp_reset_sent, g_nc.tcp_challenge_ack);
    kprintf("  dropped:");
    {
        int any = 0;
        for (int i = 0; i < DR_COUNT; i++) {
            if (g_drop[i]) {
                kprintf("%s %s %llu", any ? "," : "", s_drop_name[i], g_drop[i]);
                any = 1;
            }
        }
        kprintf(any ? "\n" : " none\n");
    }
}
