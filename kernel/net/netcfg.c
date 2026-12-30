/* netcfg.c -- address configuration for the stack in net.c: the DHCP
 * client (RFC 2131: one per device) and the DNS resolver (RFC 1035, A
 * records over UDP).
 *
 * DHCP: DISCOVER, OFFER, REQUEST, ACK/NAK; options subnet mask, router,
 * DNS servers, lease time, T1 and T2; renewal (unicast to the server at
 * T1), rebinding (broadcast at T2), expiry, retransmission with back-off,
 * INIT-REBOOT when the link comes up again with a lease. Not implemented:
 * ARP probing of the offered address (RFC 5227), DHCPDECLINE, DHCPRELEASE,
 * DHCPINFORM, option overload (option 52).
 *
 * DNS: queries for A records with a random ID and a random source port per
 * transmission; a reply is accepted only from the server and port queried,
 * with the same ID and the same question. CNAME chains are followed inside
 * one reply (at most 8 steps); compressed names are decoded with pointers
 * that must point backwards (no loops). Time-out and retry over the server
 * list; positive answers are cached for their TTL and NXDOMAIN answers
 * are cached for DNS_NEG_TTL seconds. Not implemented: TCP fallback
 * for truncated replies (what the truncated reply holds is used), IPv6
 * (AAAA), reverse lookups.
 */
#include "net_int.h"

#define DH_MSG_MIN        300 /* BOOTP minimum message size */
#define DH_RETRY_MAX_US   (64ull * 1000000)
#define DH_RENEW_MIN_US   (60ull * 1000000)
#define DH_REQ_TRIES      4 /* REQUEST without answer: back to INIT */
#define DH_REBOOT_TRIES   3
#define DNS_TRIES_PER_SRV 3
#define DNS_MAX_TRIES     6
#define DNS_TMO_MAX_US    (4ull * 1000000)
#define DNS_GRACE_US \
    (2ull * 1000000) /* an abandoned query slot is freed this long after its deadline */
#define DNS_TTL_MAX   86400u
#define DNS_NEG_TTL   60u /* seconds to cache NXDOMAIN */
#define DNS_CNAME_MAX 8
#define DNS_NAME_MAX  255

enum { DHCPDISCOVER = 1, DHCPOFFER, DHCPREQUEST, DHCPDECLINE, DHCPACK, DHCPNAK };

static void ipstr(char *b, u32 ip)
{
    ksnprintf(b, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

/* ------------------------------------------------------------------ */
/* Interface configuration                                              */
/* ------------------------------------------------------------------ */

void if_configure(NetIf *f, u32 ip, u32 mask, u32 gw, const u32 *dns, u32 ndns)
{
    char a[16], m[16], g[16];
    int changed = f->ip != ip || f->mask != mask || f->gw != gw;
    f->ip = ip;
    f->mask = ip ? mask : 0;
    f->gw = ip ? gw : 0;
    f->ndns = 0;
    for (u32 i = 0; ip && i < ndns && i < MAX_DNS_SERVERS; i++) {
        if (dns[i]) {
            f->dns[f->ndns++] = dns[i];
        }
    }
    dns_flush();

    if (!changed) {
        return;
    }

    if (!ip) {
        kprintf("net: %s address removed\n", f->name);
        return;
    }

    ipstr(a, ip);
    ipstr(m, mask);
    ipstr(g, gw);
    kprintf("net: %s %s mask %s gateway %s (%s)\n", f->name, a, m, g,
            f->cfg == CFG_STATIC ? "static" : "DHCP");
}

/* ------------------------------------------------------------------ */
/* DHCP client                                                          */
/* ------------------------------------------------------------------ */

static u64 dh_backoff(u32 tries)
{
    u64 t = 2000000ull << (tries < 6 ? tries : 6);
    return (t < DH_RETRY_MAX_US ? t : DH_RETRY_MAX_US) + net_rand() % 1000000; /* +0..1 s jitter */
}

static void dh_send(NetIf *f, u8 type)
{
    u8 m[DH_MSG_MIN + 64];
    u32 n = 240, secs = (u32)((net_now() - f->dh_begin) / 1000000);
    int renew = f->dh_state == DH_RENEWING, rebind = f->dh_state == DH_REBINDING;
    static const u8 params[] = {OPTION_PARAMETER_REQUEST_LIST,
                                8,
                                OPTION_SUBNET_MASK,
                                OPTION_ROUTER_ADDRESS,
                                OPTION_DOMAIN_NAME_SERVERS,
                                OPTION_DOMAIN_NAME,
                                OPTION_LEASE_TIME,
                                OPTION_SERVER_IDENTIFIER,
                                OPTION_RENEWAL_TIME,
                                OPTION_REBIND_TIME};
    memset(m, 0, sizeof m);
    m[0] = 1; /* BOOTREQUEST */
    m[1] = ARPHRD_ETHER;
    m[2] = ETH_ALEN;
    wr32(m + 4, f->dh_xid);
    wr16(m + 8, secs > 65535 ? 65535 : secs);

    if (renew || rebind) {
        wr32(m + 12, f->ip); /* ciaddr */
    } else {
        wr16(m + 10, 0x8000); /* replies by broadcast: we have no address yet */
    }

    memcpy(m + 28, f->dev->mac, ETH_ALEN);
    wr32(m + 236, 0x63825363); /* magic cookie */
    m[n++] = OPTION_MESSAGE_TYPE;
    m[n++] = 1;
    m[n++] = type;
    m[n++] = OPTION_CLIENT_ID;
    m[n++] = 7;
    m[n++] = ARPHRD_ETHER; /* client identifier: hardware type 1 + MAC */
    memcpy(m + n, f->dev->mac, ETH_ALEN);
    n += ETH_ALEN;

    if (type == DHCPREQUEST && (f->dh_state == DH_REQUESTING || f->dh_state == DH_REBOOTING)) {
        m[n++] = OPTION_REQUESTED_ADDRESS;
        m[n++] = 4; /* requested address */
        wr32(m + n, f->dh_state == DH_REQUESTING ? f->dh_offer : f->ip);
        n += 4;

        if (f->dh_state == DH_REQUESTING) {
            m[n++] = OPTION_SERVER_IDENTIFIER;
            m[n++] = 4; /* server identifier */
            wr32(m + n, f->dh_server);
            n += 4;
        }
    }

    memcpy(m + n, params, sizeof params);
    n += sizeof params;
    m[n++] = OPTION_HOST_NAME;
    m[n++] = 7; /* host name */
    memcpy(m + n, "petraos", 7);
    n += 7;
    m[n++] = OPTION_END;

    if (n < DH_MSG_MIN) {
        n = DH_MSG_MIN;
    }

    if (renew) {
        udp_output(NULL, f->ip, DH_CLIENT_PORT, f->dh_server, DH_SERVER_PORT, m, n, DEFAULT_TTL);
    } else {
        udp_output(f, rebind ? f->ip : 0, DH_CLIENT_PORT, IP_BCAST, DH_SERVER_PORT, m, n,
                   DEFAULT_TTL);
    }
}

void dhcp_start(NetIf *f, int reboot)
{
    u64 now = net_now();

    if (!f->dev || f->cfg != CFG_DHCP) {
        return;
    }

    f->dh_xid = net_rand();
    f->dh_tries = 0;
    f->dh_begin = now;
    f->dh_next = now;

    f->dh_state = reboot && f->ip && f->dh_expire > now ? DH_REBOOTING : DH_INIT;
    if (f->dh_state == DH_INIT && f->ip) {
        if_configure(f, 0, 0, 0, NULL, 0);
    }

    net_wake();
}

static void dh_restart(NetIf *f)
{
    if (f->ip) {
        if_configure(f, 0, 0, 0, NULL, 0);
    }

    f->dh_state = DH_INIT;
    f->dh_next = net_now();
    f->dh_expire = 0;
}

static int dh_addr_ok(u32 ip)
{
    return ip && ip >> 24 != IN_LOOPBACKNET && ip < INADDR_UNSPEC_GROUP && ip >> 24 != 0;
}

void dhcp_input(NetIf *f, u32 src, const u8 *m, u32 len)
{
    u32 mask = 0, gw = 0, dns[MAX_DNS_SERVERS], ndns = 0, lease = 0, t1 = 0, t2 = 0, server = 0, yi;
    int type = 0, has_mask = 0;
    u64 now = net_now();
    (void)src;

    if (f->cfg != CFG_DHCP || f->dh_state == DH_OFF || f->dh_state == DH_INIT ||
        f->dh_state == DH_BOUND) {
        return;
    }

    if (len < 240 || m[0] != 2 || m[1] != ARPHRD_ETHER || m[2] != ETH_ALEN ||
        rd32(m + 4) != f->dh_xid || memcmp(m + 28, f->dev->mac, ETH_ALEN) ||
        rd32(m + 236) != 0x63825363) {
        DROP(DR_DHCP_BAD);
        return;
    }

    for (u32 i = 240; i < len;) {
        u8 code = m[i], l;
        const u8 *v;

        if (code == 0) {
            i++;
            continue;
        }

        if (code == OPTION_END) {
            break;
        }

        if (i + 1 >= len || i + 2 + (u32)(l = m[i + 1]) > len) {
            DROP(DR_DHCP_BAD);
            return;
        }

        v = m + i + 2;
        switch (code) {
        case OPTION_SUBNET_MASK:
            if (l == 4) {
                mask = rd32(v);
                has_mask = 1;
            }

            break;
        case OPTION_ROUTER_ADDRESS:
            if (l >= 4) {
                gw = rd32(v);
            }

            break;
        case OPTION_DOMAIN_NAME_SERVERS:
            for (u32 k = 0; k + 4 <= l && ndns < MAX_DNS_SERVERS; k += 4) {
                dns[ndns++] = rd32(v + k);
            }
            break;
        case OPTION_LEASE_TIME:
            if (l == 4) {
                lease = rd32(v);
            }

            break;
        case OPTION_MESSAGE_TYPE:
            if (l == 1) {
                type = v[0];
            }

            break;
        case OPTION_SERVER_IDENTIFIER:
            if (l == 4) {
                server = rd32(v);
            }

            break;
        case OPTION_RENEWAL_TIME:
            if (l == 4) {
                t1 = rd32(v);
            }

            break;
        case OPTION_REBIND_TIME:
            if (l == 4) {
                t2 = rd32(v);
            }

            break;
        }
        i += 2u + l;
    }
    yi = rd32(m + 16);

    if (type == DHCPOFFER) {
        if (f->dh_state != DH_SELECTING || !dh_addr_ok(yi) || !server) {
            if (f->dh_state == DH_SELECTING) {
                DROP(DR_DHCP_BAD);
            }

            return;
        }

        f->dh_offer = yi;
        f->dh_server = server;
        f->dh_state = DH_REQUESTING;
        f->dh_tries = 0;
        f->dh_next = now;
        return;
    }

    if (type == DHCPNAK) {
        if (f->dh_state == DH_SELECTING ||
            (f->dh_state == DH_REQUESTING && server && server != f->dh_server)) {
            return;
        }

        kprintf("net: %s: DHCP server refused the address (NAK)\n", f->name);
        dh_restart(f);
        return;
    }

    if (type != DHCPACK || f->dh_state == DH_SELECTING) {
        return;
    }

    if (f->dh_state == DH_REQUESTING && ((server && server != f->dh_server) || yi != f->dh_offer)) {
        DROP(DR_DHCP_BAD);
        return;
    }

    if (f->dh_state != DH_REQUESTING && yi != f->ip) {
        DROP(DR_DHCP_BAD);
        return;
    }

    if (!dh_addr_ok(yi)) {
        DROP(DR_DHCP_BAD);
        return;
    }

    if (!has_mask || !mask ||
        (~mask & (~mask + 1))) { /* missing or not contiguous: class default */
        u32 a = yi >> 24;
        mask = a < 128 ? IN_CLASSA_NET : a < 192 ? IN_CLASSB_NET : IN_CLASSC_NET;
    }

    if (gw && ((gw ^ yi) & mask)) {
        gw = 0; /* a router outside the subnet is unusable */
    }

    if (server) {
        f->dh_server = server;
    }

    if (!lease) {
        lease = 86400;
    }

    f->dh_lease = lease;
    f->dh_t1s = t1 && t1 < lease ? t1 : lease / 2;
    f->dh_t2s = t2 && t2 < lease && t2 > f->dh_t1s ? t2 : lease / 8 * 7;
    f->dh_bound_at = now;

    if (lease == 0xFFFFFFFFu) { /* infinite lease */
        f->dh_t1 = f->dh_t2 = f->dh_expire = NEVER;
    } else {
        f->dh_t1 = now + (u64)f->dh_t1s * 1000000;
        f->dh_t2 = now + (u64)f->dh_t2s * 1000000;
        f->dh_expire = now + (u64)lease * 1000000;
    }

    f->dh_state = DH_BOUND;
    f->dh_next = NEVER;
    if_configure(f, yi, mask, gw, dns, ndns);
}

u64 dhcp_timer(NetIf *f, u64 now)
{
    u64 next;

    if (!f->dev || f->cfg != CFG_DHCP || f->dh_state == DH_OFF) {
        return NEVER;
    }

    if (f->dh_state >= DH_BOUND && f->dh_expire != NEVER && f->dh_expire && now >= f->dh_expire) {
        kprintf("net: %s: DHCP lease expired\n", f->name);
        dh_restart(f);
    }

    if (f->dh_state == DH_BOUND && now >= f->dh_t1) {
        f->dh_state = DH_RENEWING;
        f->dh_xid = net_rand();
        f->dh_begin = now;
        f->dh_next = now;
    }

    if (f->dh_state == DH_RENEWING && now >= f->dh_t2) {
        f->dh_state = DH_REBINDING;
        f->dh_next = now;
    }

    if (f->link && now >= f->dh_next) {
        switch (f->dh_state) {
        case DH_INIT:
            f->dh_xid = net_rand();
            f->dh_begin = now;
            f->dh_tries = 0;
            f->dh_state = DH_SELECTING;
            /* fall through */
        case DH_SELECTING:
            dh_send(f, DHCPDISCOVER);
            f->dh_next = now + dh_backoff(f->dh_tries++);
            break;
        case DH_REQUESTING:
            if (f->dh_tries >= DH_REQ_TRIES) {
                dh_restart(f);
                f->dh_next = now;
                return now;
            }

            dh_send(f, DHCPREQUEST);
            f->dh_next = now + dh_backoff(f->dh_tries++);
            break;
        case DH_REBOOTING:
            if (f->dh_tries >= DH_REBOOT_TRIES) {
                if (f->dh_expire > now) { /* no answer: keep the unexpired lease (RFC 2131 3.2) */
                    f->dh_state = DH_BOUND;
                    f->dh_next = NEVER;
                } else {
                    dh_restart(f);
                }

                return now;
            }

            dh_send(f, DHCPREQUEST);
            f->dh_next = now + dh_backoff(f->dh_tries++);
            break;
        case DH_RENEWING:
        case DH_REBINDING: {
            u64 until = f->dh_state == DH_RENEWING ? f->dh_t2 : f->dh_expire, wait;
            dh_send(f, DHCPREQUEST);

            wait = until > now ? (until - now) / 2 : 0;
            if (wait < DH_RENEW_MIN_US) {
                wait = DH_RENEW_MIN_US;
            }

            f->dh_next = now + wait;
            if (f->dh_next > until) {
                f->dh_next = until;
            }

            break;
        }
        }
    }

    next = f->dh_next;
    if (f->dh_state == DH_BOUND && f->dh_t1 < next) {
        next = f->dh_t1;
    }

    if (f->dh_state == DH_RENEWING && f->dh_t2 < next) {
        next = f->dh_t2;
    }

    if (f->dh_state >= DH_BOUND && f->dh_expire && f->dh_expire < next) {
        next = f->dh_expire;
    }

    if (!f->link && next < now + 1000000ull) {
        next = now + 1000000ull;
    }

    return next;
}

/* ------------------------------------------------------------------ */
/* DNS resolver                                                         */
/* ------------------------------------------------------------------ */
typedef struct DnsQ {
    u8 used, done;
    u16 id, port; /* query ID, our UDP port */
    u16 sport;    /* server's port */
    u32 server;
    u32 gen;
    int result; /* 0 or NE_* once done */
    u32 naddr, ttl;
    u32 addr[MAX_DNS_ADDRS];
    u64 expire;                  /* free the slot after this if its owner is gone */
    char name[DNS_NAME_MAX + 1]; /* lower case, no trailing dot */
} DnsQ;

typedef struct DnsCache {
    char name[DNS_NAME_MAX + 1];
    u32 naddr;
    int neg; /* 0 = positive, else NE_* (e.g. NE_NOTFOUND) */
    u32 addr[MAX_DNS_ADDRS];
    u64 expire;
} DnsCache;

static DnsQ s_dq[MAX_DNS_QUERIES];
static DnsCache s_dc[MAX_DNS_CACHE];
static u32 s_ovr_ip; /* "net dns": replaces the configured servers */
static u16 s_ovr_port;

void net_set_dns(u32 ip, u16 port)
{
    s_ovr_ip = ip;
    s_ovr_port = port ? port : 53;
    dns_flush();
}

void dns_flush(void) { memset(s_dc, 0, sizeof s_dc); }

static int servers(u32 *ip, u16 *port)
{
    int n = 0;

    if (s_ovr_ip) {
        ip[0] = s_ovr_ip;
        port[0] = s_ovr_port;
        return 1;
    }

    for (int i = 1; i < g_nif; i++) {
        for (u32 k = 0; k < g_if[i].ndns && n < MAX_DNS_SERVERS; k++) {
            int dup = 0;
            for (int j = 0; j < n; j++) {
                dup |= ip[j] == g_if[i].dns[k];
            }

            if (dup) {
                continue;
            }

            ip[n] = g_if[i].dns[k];
            port[n++] = 53;
        }
    }
    return n;
}

void dns_list(void)
{
    u32 ip[MAX_DNS_SERVERS], c = 0;
    u16 port[MAX_DNS_SERVERS];
    int n = servers(ip, port);
    u64 now = net_now();
    char b[16];
    kprintf("  DNS servers:");
    for (int i = 0; i < n; i++) {
        ipstr(b, ip[i]);
        kprintf(" %s:%u", b, port[i]);
    }
    for (int i = 0; i < MAX_DNS_CACHE; i++) {
        c += s_dc[i].name[0] && s_dc[i].expire > now;
    }
    kprintf("%s%s, %u cached names\n", n ? "" : " none", s_ovr_ip ? " (set with \"net dns\")" : "",
            c);
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

/* Name as typed -> lower case without a trailing dot. 0 if it is not a
   valid host name (labels of 1..63 characters, at most 253 in all). */
static int norm_name(const char *in, char *out)
{
    u32 n = 0, lab = 0;
    for (; *in; in++) {
        char c = *in;
        if (c == '.') {
            if (!lab) {
                return 0; /* empty label */
            }

            if (!in[1]) {
                break; /* trailing dot */
            }

            lab = 0;
        } else {
            if (c <= ' ' || c > '~' || ++lab > 63) {
                return 0;
            }

            c = lower(c);
        }

        if (n >= 253) {
            return 0;
        }

        out[n++] = c;
    }

    if (!n) {
        return 0;
    }

    out[n] = 0;
    return 1;
}

/* Decode the (possibly compressed) name at off into out (lower case,
   dotted). Returns the offset just after the name where it started, or
   0 if it is malformed. Every pointer must point before the place the
   previous one led to, so decoding always ends. */
static u32 dns_name(const u8 *m, u32 len, u32 off, char *out)
{
    u32 n = 0, end = 0, pos = off, limit = off, jumps = 0;
    for (;;) {
        u8 c;

        if (pos >= len) {
            return 0;
        }

        c = m[pos];
        if (!c) {
            if (!end) {
                end = pos + 1;
            }

            break;
        }

        if ((c & 0xC0) == 0xC0) {
            u32 ptr;

            if (pos + 1 >= len) {
                return 0;
            }

            ptr = (u32)(c & 0x3F) << 8 | m[pos + 1];

            if (!end) {
                end = pos + 2;
            }

            if (ptr >= limit || ++jumps > 64) {
                return 0;
            }

            pos = limit = ptr;
            continue;
        }

        if (c & 0xC0) {
            return 0;
        }

        if (pos + 1 + c > len || n + c + 1 > DNS_NAME_MAX) {
            return 0;
        }

        if (n) {
            out[n++] = '.';
        }

        for (u32 i = 0; i < c; i++) {
            char ch = (char)m[pos + 1 + i];
            if (!ch || ch == '.') {
                return 0;
            }

            out[n++] = lower(ch);
        }
        pos += 1u + c;
    }
    out[n] = 0;
    return end;
}

/* One resource record at *off: its name, type, ttl, data offset and length. */
static int dns_rr(const u8 *m, u32 len, u32 *off, char *name, u16 *type, u16 *cls, u32 *ttl,
                  u32 *rd, u16 *rdlen)
{
    u32 p = dns_name(m, len, *off, name);
    if (!p || p + 10 > len) {
        return 0;
    }

    *type = rd16(m + p);
    *cls = rd16(m + p + 2);
    *ttl = rd32(m + p + 4);
    *rdlen = rd16(m + p + 8);

    *rd = p + 10;
    if ((u32)*rd + *rdlen > len) {
        return 0;
    }

    *off = *rd + *rdlen;
    return 1;
}

/* Fill q from the answer section that starts at off. */
static void dns_answers(DnsQ *q, const u8 *m, u32 len, u32 off, u32 an)
{
    char target[DNS_NAME_MAX + 1], name[DNS_NAME_MAX + 1];
    u32 ttl = DNS_TTL_MAX;
    kstrlcpy(target, q->name, sizeof target);
    /* Follow CNAMEs: each pass may move the target once. */
    for (int hop = 0; hop <= DNS_CNAME_MAX; hop++) {
        u32 p = off, moved = 0;
        for (u32 i = 0; i < an; i++) {
            u16 type, cls, rdlen;
            u32 rttl, rd;

            if (!dns_rr(m, len, &p, name, &type, &cls, &rttl, &rd, &rdlen)) {
                break;
            }

            if (type == DNS_TYPE_CNAME && cls == DNS_CLASS_INTERNET && !kstrcmp(name, target)) {
                char cn[DNS_NAME_MAX + 1];

                if (!dns_name(m, len, rd, cn)) {
                    break;
                }

                kstrlcpy(target, cn, sizeof target);

                if (rttl < ttl) {
                    ttl = rttl;
                }

                moved = 1;
                break;
            }
        }

        if (!moved) {
            break;
        }

        if (hop == DNS_CNAME_MAX) { /* chain too long or a loop */
            q->result = NE_DNSFAIL;
            return;
        }
    }
    {
        u32 p = off;
        for (u32 i = 0; i < an && q->naddr < MAX_DNS_ADDRS; i++) {
            u16 type, cls, rdlen;
            u32 rttl, rd;

            if (!dns_rr(m, len, &p, name, &type, &cls, &rttl, &rd, &rdlen)) {
                break;
            }

            if (type == DNS_TYPE_A && cls == DNS_CLASS_INTERNET && rdlen == 4 &&
                !kstrcmp(name, target)) {
                q->addr[q->naddr++] = rd32(m + rd);

                if (rttl < ttl) {
                    ttl = rttl;
                }
            }
        }
    }
    q->ttl = ttl > DNS_TTL_MAX ? DNS_TTL_MAX : ttl;
    q->result = q->naddr ? 0 : NE_NODATA;
}

int dns_input(u32 src, u16 sport, u16 dport, const u8 *m, u32 len)
{
    for (int i = 0; i < MAX_DNS_QUERIES; i++) {
        DnsQ *q = &s_dq[i];
        char qn[DNS_NAME_MAX + 1];
        u16 flags;
        u32 off;

        if (!q->used || q->done || q->port != dport) {
            continue;
        }

        /* From the server we asked, with our ID, as a reply to our question. */
        if (src != q->server || sport != q->sport || len < 12 || rd16(m) != q->id) {
            DROP(DR_DNS_BAD);
            return 1;
        }

        flags = rd16(m + 2);
        if (!(flags & 0x8000) || (flags & 0x7800) || rd16(m + 4) != 1 ||
            !(off = dns_name(m, len, 12, qn)) || off + 4 > len || kstrcmp(qn, q->name) ||
            rd16(m + off) != DNS_TYPE_A || rd16(m + off + 2) != DNS_CLASS_INTERNET) {
            DROP(DR_DNS_BAD);
            return 1;
        }

        switch (flags & 15) {
        case 0: dns_answers(q, m, len, off + 4, rd16(m + 6)); break;
        case DNS_RCODE_NXDOMAIN: q->result = NE_NOTFOUND; break;
        default: q->result = NE_DNSFAIL; break; /* server failure, refused: the next server */
        }
        q->done = 1;
        sched_wake(q);
        return 1;
    }
    return 0;
}

u64 dns_timer(u64 now)
{
    u64 next = NEVER;
    for (int i = 0; i < MAX_DNS_QUERIES; i++) {
        DnsQ *q = &s_dq[i];
        if (!q->used) {
            continue;
        }

        if (now >= q->expire) { /* its thread was killed while waiting */
            q->used = 0;
            q->gen++;
        } else if (q->expire < next) {
            next = q->expire;
        }
    }
    return next;
}

static int cache_get(const char *name, u32 *addrs, int max)
{
    u64 now = net_now();
    for (int i = 0; i < MAX_DNS_CACHE; i++) {
        DnsCache *c = &s_dc[i];
        int n = 0;

        if (!c->name[0] || c->expire <= now || kstrcmp(c->name, name)) {
            continue;
        }

        if (c->neg) {
            return c->neg;
        }

        for (u32 k = 0; k < c->naddr && n < max; k++) {
            addrs[n++] = c->addr[k];
        }
        return n;
    }
    return 0;
}

static DnsCache *cache_slot(const char *name, u64 now)
{
    DnsCache *c = &s_dc[0];
    for (int i = 0; i < MAX_DNS_CACHE; i++) {
        DnsCache *x = &s_dc[i];
        if (!x->name[0] || x->expire <= now || !kstrcmp(x->name, name)) {
            return x;
        }

        if (x->expire < c->expire) {
            c = x;
        }
    }
    return c;
}

static void cache_put(const DnsQ *q)
{
    u64 now = net_now();
    DnsCache *c;

    if (!q->ttl) {
        return;
    }

    c = cache_slot(q->name, now);
    kstrlcpy(c->name, q->name, sizeof c->name);
    c->neg = 0;
    c->naddr = q->naddr;
    memcpy(c->addr, q->addr, sizeof c->addr);
    c->expire = now + (u64)q->ttl * 1000000;
}

static void cache_put_neg(const char *name, int err, u32 ttl)
{
    u64 now = net_now();
    DnsCache *c = cache_slot(name, now);
    kstrlcpy(c->name, name, sizeof c->name);
    c->neg = err;
    c->naddr = 0;
    c->expire = now + (u64)ttl * 1000000;
}

static u32 dns_query(const DnsQ *q, u8 *m)
{
    u32 n = 12;
    const char *s = q->name;
    memset(m, 0, 12);
    wr16(m, q->id);
    wr16(m + 2, 0x0100); /* recursion desired */
    wr16(m + 4, 1);
    while (*s) {
        u32 l = 0;
        while (s[l] && s[l] != '.') {
            l++;
        }
        m[n++] = (u8)l;
        memcpy(m + n, s, l);
        n += l;
        s += l;

        if (*s) {
            s++;
        }
    }
    m[n++] = 0;
    wr16(m + n, DNS_TYPE_A);             /* type A */
    wr16(m + n + 2, DNS_CLASS_INTERNET); /* class IN */
    return n + 4;
}

static u16 dns_port(void)
{
    for (;;) {
        u16 p = (u16)(49152 + net_rand() % 16384);
        int used = port_in_use(NS_UDP, 0, p, 0, -1);
        for (int i = 0; i < MAX_DNS_QUERIES; i++) {
            used |= s_dq[i].used && s_dq[i].port == p;
        }

        if (!used) {
            return p;
        }
    }
}

int dns_resolve(const char *name, u32 *addrs, int max)
{
    char nm[DNS_NAME_MAX + 1];
    u32 srv[MAX_DNS_SERVERS], gen, ip;
    u16 sport[MAX_DNS_SERVERS];
    u8 msg[DNS_NAME_MAX + 20];
    const char *end;
    DnsQ *q = NULL;
    int ns, r = NE_DNSFAIL, tries;

    if (max < 1 || !norm_name(name, nm)) {
        return NE_INVAL;
    }

    if (!kstrcmp(nm, "localhost")) {
        addrs[0] = IP_LOOPBACK;
        return 1;
    }

    ip = net_parse_ip(nm, &end);

    if (end && !*end) {
        addrs[0] = ip;
        return 1;
    }

    if ((r = cache_get(nm, addrs, max)) != 0) {
        return r;
    }

    if (!(ns = servers(srv, sport))) {
        return NE_NOSERVER;
    }

    for (int i = 0; i < MAX_DNS_QUERIES && !q; i++) {
        if (!s_dq[i].used) {
            q = &s_dq[i];
        }
    }

    if (!q) {
        kprintf("net: DNS query table full (%u entries)\n", MAX_DNS_QUERIES);
        return NE_NOBUFS;
    }

    gen = ++q->gen;
    q->used = 1;
    kstrlcpy(q->name, nm, sizeof q->name);
    tries = ns * DNS_TRIES_PER_SRV < DNS_MAX_TRIES ? ns * DNS_TRIES_PER_SRV : DNS_MAX_TRIES;
    r = NE_DNSFAIL;
    for (int k = 0; k < tries; k++) {
        u64 tmo = 1000000ull << (k / ns), deadline;
        if (tmo > DNS_TMO_MAX_US) {
            tmo = DNS_TMO_MAX_US;
        }

        q->server = srv[k % ns];
        q->sport = sport[k % ns];
        q->id = (u16)net_rand();
        q->port = dns_port();
        q->done = 0;
        q->naddr = 0;
        q->result = 0;
        deadline = net_now() + tmo;
        q->expire = deadline + DNS_GRACE_US;
        udp_output(NULL, 0, q->port, q->server, q->sport, msg, dns_query(q, msg), 64);
        while (!q->done) {
            u64 now = net_now();
            if (now >= deadline) {
                break;
            }

            sched_block(q, ((deadline - now) * HZ + 999999) / 1000000);

            if (q->gen != gen) {
                return NE_DNSFAIL; /* the slot was reclaimed meanwhile */
            }
        }

        if (!q->done) {
            continue;
        }

        r = q->result;
        if (r != NE_DNSFAIL) {
            break;
        }
    }

    if (q->done && !r) {
        cache_put(q);
        for (u32 i = 0; i < q->naddr && (int)i < max; i++) {
            addrs[i] = q->addr[i];
        }
        r = (int)(q->naddr < (u32)max ? q->naddr : (u32)max);
    } else if (q->done && r == NE_NOTFOUND) {
        cache_put_neg(nm, NE_NOTFOUND, DNS_NEG_TTL);
    }

    q->used = 0;
    q->gen++;
    return r;
}
