/* net_int.h -- declarations shared by the files of the IPv4 stack (net.c,
 * tcp.c, netcfg.c) and by nothing else. The stack's interface to the rest
 * of the kernel is net.h.
 *
 * Every function here runs with the big kernel lock held and does not
 * block, so the tables need no other lock (see the machine model in
 * kernel.h). Byte order: IPv4 addresses and ports are in host order in
 * every structure and parameter; rd16/rd32/wr16/wr32 convert at the wire.
 */
#pragma once
#include "net.h"

#define IPPROTO_ICMP        1
#define IPPROTO_TCP         6
#define IPPROTO_UDP         17
#define IP_BCAST            0xFFFFFFFFu
#define IP_LOOPBACK         0x7F000001u        /* 127.0.0.1 */
#define IN_LOOPBACKNET      127
#define INADDR_UNSPEC_GROUP 0xE0000000u
#define ARPHRD_ETHER        1
#define ARPOP_REQUEST       1
#define ARPOP_REPLY         2
#define ICMP_ECHOREPLY      0
#define ICMP_DEST_UNREACH   3
#define ICMP_ECHO           8
#define ICMP_TIME_EXCEEDED  11
#define ICMP_NET_UNREACH    0
#define ICMP_PROT_UNREACH   2
#define ICMP_PORT_UNREACH   3
#define ICMP_FRAG_NEEDED    4
#define ICMP_NET_UNKNOWN    6
#define ICMP_NET_ANO        9
#define ICMP_NET_UNR_TOS    11
#define DH_SERVER_PORT      67
#define DH_CLIENT_PORT      68
#define DNS_CLASS_INTERNET  1
#define DNS_TYPE_A          1
#define DNS_TYPE_CNAME      5
#define DNS_RCODE_NXDOMAIN  3
#define TCP_MSS_DEFAULT     536
#define IP_HDR              20
#define UDP_HDR        8
#define TCP_HDR        20
#define DEFAULT_TTL    128                     /* as Windows */
#define LOOP_MTU       16384                   /* loopback interface */
#define US_PER_MS      1000ull
#define NEVER          (~0ull)                 /* deadline: no timer */

static __inline u16 rd16(const u8 *p) { return (u16)(p[0] << 8 | p[1]); }
static __inline u32 rd32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static __inline void wr16(u8 *p, u32 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static __inline void wr32(u8 *p, u32 v) { p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }

/* ------------------------------------------------------------------ */
/* Byte queue: a socket buffer of up to SOCKBUF_MAX bytes in 4 KB pages  */
/* ------------------------------------------------------------------ */
/* Byte i of the queue (i = 0 is the oldest) is at ring position head + i;
   position x lives in page pg[(x / 4096) % nslots], allocated when first
   written. len bytes are committed (readable); bytes may also be written
   beyond len (TCP out-of-order data) up to cap. The slot table pg has at
   least cap / 4096 + 2 entries (allocated at the first write, enlarged
   when cap grows), so the page that head leaves never holds a byte of
   [head, head + cap) and can be freed at once. Data pages are not zeroed:
   only bytes that were written are ever read. */
typedef struct ByteQ {
    u8 **pg;                                   /* slot table, NULL until the first write */
    u32  nslots;                               /* entries in pg (a multiple of 512) */
    u32  head;                                 /* ring position of byte 0, < nslots * 4096 */
    u32  len;                                  /* committed bytes */
    u32  ext;                                  /* bytes from byte 0 to the end of the furthest write */
    u32  cap;                                  /* limit for len and ext; may be raised at any time */
    u32  npages;                               /* data pages allocated */
} ByteQ;
/* Write n bytes at offset off (off + n <= cap). 0 if a page could not be
   allocated (nothing changed is guaranteed only for the missing pages). */
int  bq_put(ByteQ *q, u32 off, const void *src, u32 n);
void bq_get(const ByteQ *q, u32 off, void *dst, u32 n);    /* off + n <= ext */
/* bq_get that also returns the one's complement sum of the n bytes, as
   cs_add(0, dst, n) would. */
u32  bq_get_cs(const ByteQ *q, u32 off, void *dst, u32 n);
void bq_drop(ByteQ *q, u32 n);                             /* remove n committed bytes */
void bq_free(ByteQ *q);                                    /* empty it, free all data pages */
void bq_release(ByteQ *q);                                 /* bq_free and free the slot table */
u32  bq_room(const ByteQ *q);                              /* cap - len */
/* Pages a queue may still grow by when its buffer is enlarged
   automatically (TCP buffer auto-tuning): half of the unused page budget. */
u32  bq_spare_pages(void);

/* ------------------------------------------------------------------ */
/* Checksums, time, counters                                            */
/* ------------------------------------------------------------------ */
u32  cs_add(u32 sum, const void *p, u32 n);   /* one's complement sum of n bytes (n even except last) */
u16  cs_fold(u32 sum);                         /* final complement */
u32  cs_pseudo(u32 src, u32 dst, u8 proto, u32 len);
u64  net_now(void);                            /* time_us() */

/* Reasons a received packet is dropped; "net" prints the non-zero ones. */
enum {
    DR_ETH_SHORT, DR_ETH_TYPE, DR_ARP_BAD, DR_ARP_SPOOF, DR_IP_BAD, DR_IP_CSUM, DR_IP_NOTUS,
    DR_FRAG_BAD, DR_FRAG_OVERLAP, DR_FRAG_FULL, DR_FRAG_TIMEOUT, DR_ICMP_BAD, DR_UDP_BAD,
    DR_UDP_CSUM, DR_UDP_NOPORT, DR_UDP_FULL, DR_TCP_BAD, DR_TCP_CSUM, DR_TCP_NOPORT,
    DR_TCP_OOW, DR_TCP_OOO_FULL, DR_TCP_RST_BAD, DR_TCP_RCVBUF, DR_NOBUF, DR_ARP_QFULL,
    DR_ARP_FAIL, DR_NOROUTE, DR_TX_FAIL, DR_DHCP_BAD, DR_DNS_BAD, DR_PROTO, DR_PAGES, DR_COUNT
};
extern u64 g_drop[DR_COUNT];
#define DROP(r) (g_drop[r]++)

typedef struct NetCounters {
    u64 ip_in, ip_out, frag_in, frag_out, reasm_ok;
    u64 icmp_in, icmp_out, udp_in, udp_out, tcp_in, tcp_out;
    u64 tcp_rexmit;                            /* segments sent again (timer and fast retransmit) */
    u64 tcp_rto;                               /* retransmission timer expiries */
    u64 tcp_fastrexmit;
    u64 tcp_conn_open, tcp_conn_accept, tcp_reset_sent;
    u64 tcp_challenge_ack;                     /* RFC 5961 */
    u64 arp_req_out, arp_rep_out;
    u64 loop_pkts;
} NetCounters;
extern NetCounters g_nc;
extern u32 g_net_pages;                        /* pages held by byte queues (<= NET_PAGES_MAX) */

/* ------------------------------------------------------------------ */
/* Interfaces                                                           */
/* ------------------------------------------------------------------ */
enum { CFG_NONE, CFG_DHCP, CFG_STATIC };
enum { DH_OFF, DH_INIT, DH_SELECTING, DH_REQUESTING, DH_BOUND, DH_RENEWING, DH_REBINDING, DH_REBOOTING };

typedef struct NetIf {
    NetDev *dev;                               /* NULL: loopback */
    char    name[8];
    u32     ip, mask, gw;                      /* ip 0: not configured */
    u32     dns[MAX_DNS_SERVERS];
    u32     ndns;
    u32     mtu;
    int     link;                              /* the device's link state last seen by net_poll */
    int     cfg;                               /* CFG_* */
    /* DHCP client (netcfg.c) */
    int     dh_state;                          /* DH_* */
    u32     dh_xid, dh_server, dh_offer, dh_tries;
    u32     dh_lease, dh_t1s, dh_t2s;          /* seconds, from the last ACK */
    u64     dh_next;                           /* net_now() of the next transmission, NEVER = none */
    u64     dh_bound_at, dh_t1, dh_t2, dh_expire;
    u64     dh_begin;                          /* start of this exchange (secs field) */
} NetIf;
extern NetIf g_if[MAX_NETIF];
extern int   g_nif;                            /* interfaces in use, g_if[0] = loopback */

/* ------------------------------------------------------------------ */
/* Sockets                                                              */
/* ------------------------------------------------------------------ */
typedef struct NSock {
    u8    used, type;                          /* NS_* */
    u8    reuse, bcast, nodelay, keepalive, bound, peer;
    u8    shut_rd, shut_wr, ttl, listening;
    u8    rcvbuf_set, sndbuf_set;              /* SO_RCVBUF / SO_SNDBUF set: TCP does not size that buffer itself */
    u32   lip, rip;                            /* bound address; peer (UDP default destination) */
    u16   lport, rport;
    u16   echo_id;                             /* NS_ICMP: identifier of its echo requests */
    int   err;                                 /* pending SO_ERROR value (NE_*) */
    int   rx_err;                              /* UDP: error the next ns_recv returns */
    u32   rcvbuf, sndbuf;
    u32   ka_time, ka_intvl, ka_cnt;
    int   tcb;                                 /* TCP: index into tcp.c's table, -1 = none */
    ByteQ rq;                                  /* UDP/ICMP: DgHdr + data per datagram */
    u32   ndgram;
    void (*notify)(void *ctx);
    void *nctx;
} NSock;
typedef struct DgHdr { u32 len, ip; u16 port, pad; } DgHdr;   /* one queued datagram */
extern NSock g_ns[MAX_SOCKETS];
NSock *ns_get(int id);                         /* NULL if id is not an open socket */
void ns_event(int id);                         /* wake its waiters and call its notify */
int  port_in_use(int type, u32 ip, u16 port, int reuse, int self);
u16  port_ephemeral(int type, u32 ip);         /* 0 if none free */

/* ------------------------------------------------------------------ */
/* IPv4 output (net.c)                                                  */
/* ------------------------------------------------------------------ */
/* Route to dst: 0 and the source address and MTU to use, or NE_NETUNREACH. */
int  ip_route(u32 dst, u32 *src, u32 *mtu);
#define IPF_DF        1                        /* ip_send: set Don't Fragment, fail instead of fragmenting */
#define IPF_ROOM      2                        /* ip_send: NET_HEADROOM writable bytes precede payload */
#define NET_HEADROOM  (ETH_HDR + IP_HDR)       /* room for the Ethernet and IPv4 headers */
/* ip_send result: the device's transmit queue (or the loopback queue) is
   full; nothing was sent. Not returned to programs (udp sends report
   NE_NOBUFS). TCP keeps the segment and sends it when tcp_timer runs next. */
#define NE_TXFULL     (-100)
/* Send payload (transport header and data, contiguous) as one IPv4
   datagram, fragmented if larger than the MTU (unless IPF_DF). src 0 =
   the route's address. With IPF_ROOM an unfragmented packet is built in
   place in front of payload instead of being copied. Returns 0 or NE_*.
   Does not block. */
int  ip_send(u32 src, u32 dst, u8 proto, u8 ttl, const u8 *payload, u32 len, int flags);
/* The same on one interface, to a link-level broadcast if dst is
   255.255.255.255 (DHCP, sent before the interface has an address). */
int  ip_send_if(NetIf *ifc, u32 src, u32 dst, u8 proto, const u8 *payload, u32 len);
/* UDP datagram from sport to dst:dport; src 0 = the route's address. */
int  udp_output(NetIf *ifc, u32 src, u16 sport, u32 dst, u16 dport, const u8 *data, u32 len, u8 ttl);
/* Defer transmit doorbells across a multi-segment burst, then ring once. */
void net_tx_begin(void);
void net_tx_end(void);
int  is_local_ip(u32 ip);                      /* 127/8 or an address of an interface */
int  is_bcast_ip(u32 ip);                      /* 255.255.255.255 or a subnet broadcast */

/* ------------------------------------------------------------------ */
/* tcp.c                                                                */
/* ------------------------------------------------------------------ */
void tcp_init(void);
/* A received segment. csum_ok = 1: checksum already verified (loopback or
   NIC receive checksum offload), software checksum is skipped. */
void tcp_input(u32 src, u32 dst, const u8 *seg, u32 len, int csum_ok);
/* An ICMP error quoting a TCP segment that src:sport sent to dst:dport
   with sequence number seq. err = NE_*, hard = 1 for port/protocol unreachable. */
void tcp_icmp(u32 src, u16 sport, u32 dst, u16 dport, u32 seq, int err, int hard);
u64  tcp_timer(u64 now);                       /* run due timers, return the next deadline */
int  tcp_port_used(u32 ip, u16 port);         /* any connection, also TIME-WAIT, uses ip:port */
/* The TCP side of the ns_* calls; s is the socket, id its index. */
int  tcp_listen(NSock *s, int id, int backlog);
int  tcp_accept(NSock *s, int id, int nid);
int  tcp_connect(NSock *s, int id, u32 ip, u16 port);
i64  tcp_send(NSock *s, const void *buf, u32 len);
u32  tcp_send_space(NSock *s);
i64  tcp_recv(NSock *s, void *buf, u32 len, int peek);
int  tcp_shutdown(NSock *s, int how);
void tcp_close(NSock *s, int abort);
u32  tcp_poll(NSock *s);
u32  tcp_nread(NSock *s);
int  tcp_addr(NSock *s, int peer, u32 *ip, u16 *port);
void tcp_sockopt(NSock *s);                    /* options or buffer sizes of s changed */
void tcp_stats(u32 *used, u32 *timewait);

/* ------------------------------------------------------------------ */
/* netcfg.c: DHCP client and DNS resolver                               */
/* ------------------------------------------------------------------ */
void dhcp_start(NetIf *ifc, int reboot);      /* reboot = 1: ask for the current address again */
void dhcp_input(NetIf *ifc, u32 src, const u8 *msg, u32 len);
u64  dhcp_timer(NetIf *ifc, u64 now);
void if_configure(NetIf *ifc, u32 ip, u32 mask, u32 gw, const u32 *dns, u32 ndns);   /* ip 0 = remove */
/* A UDP datagram for a resolver query port: 1 if a query owned that port. */
int  dns_input(u32 src, u16 sport, u16 dport, const u8 *msg, u32 len);
u64  dns_timer(u64 now);
void dns_flush(void);                          /* forget cached answers (configuration changed) */
void dns_list(void);                           /* part of "net" */
