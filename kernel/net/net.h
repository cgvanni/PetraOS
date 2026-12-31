/* net.h -- networking: Ethernet devices, the IPv4 stack, and the sockets of
 * the Win32 layer. Implemented by e1000.c and alc.c (wired devices),
 * iwl_ax201.c (Wi-Fi), net.c and tcp.c (stack), and sock32.c (ws2_32.dll).
 *
 * Layers (each calls only the one below it, through this header):
 *   sock32.c   ws2_32 system calls: checks and copies user memory, blocks
 *   net.c      Ethernet, ARP, IPv4, ICMP, UDP, DHCP client, DNS resolver,
 *   tcp.c      loopback; TCP
 *   e1000.c / alc.c  one NetDev per wired Ethernet controller
 *
 * Rules for this code (see the machine model in kernel.h):
 *   - Kernel code is never preempted and never runs on two CPUs at once, so
 *     the stack's state needs no lock as long as a function does not block.
 *     No function of a NetDev blocks. No function of the stack blocks except
 *     the ones whose comment says so.
 *   - A device's interrupt handler does no protocol work: it records what
 *     happened and calls net_wake(). All received frames and all timers
 *     (ARP, DHCP, TCP retransmission) are processed by one kernel thread,
 *     "net", created by net_init().
 *   - Every length, offset and count taken from a received frame is checked
 *     against the frame's length before it is used. A frame that fails a
 *     check is dropped and counted; it never changes state.
 *   - A wait is sched_block() with a timeout or a wake-up, never a polling
 *     loop longer than 1 ms.
 */
#pragma once
#include "kernel.h"

#define ETH_ALEN      6
#define ETH_HDR       14
#define ETH_MTU       1500                /* payload bytes after the Ethernet header */
#define ETH_FRAME_MIN 60                  /* without FCS; the device pads shorter frames */
#define ETH_FRAME_MAX (ETH_HDR + ETH_MTU) /* without FCS, no VLAN tag */
#define UDP_MAX       65507u              /* maximum IPv4 UDP payload */
#define MAX_NETDEV    4

/* ------------------------------------------------------------------ */
/* Network devices (e1000.c, alc.c)                                     */
/* ------------------------------------------------------------------ */
typedef struct NetStats {
    u64 rx_frames, rx_bytes, tx_frames, tx_bytes;
    u64 rx_dropped; /* no free receive buffer, or the frame was longer than cap */
    u64 rx_errors;  /* the controller reported CRC, length or symbol errors */
    u64 tx_dropped; /* send() returned 0 */
    u64 irqs;       /* interrupts taken; stays 0 for a polled device */
} NetStats;

#define NET_RXCSUM_IP 0x01u /* hardware verified IPv4 header checksum */
#define NET_RXCSUM_L4 0x02u /* hardware verified TCP/UDP checksum */

typedef struct NetDev {
    char name[8];   /* "eth0", "eth1", ... given by net_register */
    char model[40]; /* e.g. "Intel 82574L", NUL terminated */
    char loc[16];   /* PCI address, e.g. "00:02.0" */
    u8 mac[ETH_ALEN];
    int link;       /* 1 = link up. The device keeps it current and calls
                       net_wake() when it changes. */
    u32 speed_mbps; /* 10, 100, 1000, ...; 0 while the link is down */
    int failed;     /* 1 = the controller stopped answering (RULES 3.5):
                       send() returns 0 and recv() returns 0 from then on */
    u32 rx_csum_ok; /* NET_RXCSUM_* flags for the frame last returned by recv() */
    int tx_hold;    /* 1 = defer transmit doorbell until tx_flush() */
    char irq[16];   /* "MSI-X", "MSI", "INTx IRQ 11", "polled"; "" = not reported */
    NetStats st;
    void *ctx;
    /* Queue one whole Ethernet frame (destination, source, type, payload;
       no FCS), ETH_HDR..ETH_FRAME_MAX bytes, for transmission. The frame is
       copied; `frame` may be any kernel memory. Never blocks. 1 = queued,
       0 = not sent (transmit ring full, link down, failed, bad length). */
    int (*send)(void *ctx, const void *frame, u32 len);
    /* Optional: ring the transmit doorbell after a tx_hold burst. */
    void (*tx_flush)(void *ctx);
    /* Copy the oldest received frame (without FCS) into buf and return its
       length; 0 = none waiting. A frame longer than cap is dropped and
       counted in rx_dropped. Only frames addressed to mac, broadcast frames
       and multicast frames are delivered. Never blocks. Called only by the
       "net" thread. */
    u32 (*recv)(void *ctx, u8 *buf, u32 cap);
} NetDev;

/* Probe the PCI bus for supported controllers, reset each, and register one
   NetDev per controller with net_register(). Called once at boot after
   net_init(), from a thread that may sleep (the resets wait with
   sched_sleep), not from kmain()'s boot thread. Returns the number of
   devices registered. Prints one line per device:
   "net: eth0 Intel 82574L at 00:02.0, MAC 52:54:00:12:34:56". */
int e1000_init(void);
int alc_init(void);
void alc_kexec_quiesce(void);

/* ------------------------------------------------------------------ */
/* Stack, lower edge (net.c), called by devices                         */
/* ------------------------------------------------------------------ */
/* Create the "net" thread and the loopback interface. Called once at boot,
   after sched_init() and before any device registers. */
void net_init(void);
/* Add a device. The stack names it, starts DHCP on it when its link is up
   and restarts DHCP whenever the link comes up again. dev must stay valid
   for ever. 1 = registered, 0 = table full (logged). */
int net_register(NetDev *dev);
/* A device has received frames, finished transmissions, or changed link
   state. Safe in interrupt context (it only calls sched_wake). */
void net_wake(void);

/* ------------------------------------------------------------------ */
/* Stack, upper edge (net.c, tcp.c), used by sock32.c and the shell     */
/* ------------------------------------------------------------------ */
/* IPv4 addresses and port numbers are in host byte order everywhere in
   this interface. Sockets are identified by an index into the stack's
   socket table (0 .. MAX_SOCKETS-1), returned by ns_open and valid until
   ns_close. No function below blocks, except dns_resolve. */

#define MAX_NETIF   (MAX_NETDEV + 1) /* interface 0 is the loopback interface "lo" */
#define MAX_SOCKETS 1024             /* sockets of all processes and of the shell */
#define MAX_TCP     1024             /* TCP connections: open, unaccepted, closing, TIME-WAIT */
#define MAX_BACKLOG 64               /* connections waiting in one listen queue */
#define MAX_TCP_OOO 64               /* out-of-order ranges kept per TCP connection */
#define MAX_ARP     64               /* ARP cache entries */
#define MAX_ARP_PENDING \
    48 /* packets queued per unresolved ARP entry (a 64 KB datagram is 45 fragments) */
#define MAX_REASM       8   /* IPv4 datagrams being reassembled */
#define MAX_NETBUF      512 /* 2 KB packet buffers of the ARP queues */
#define MAX_DNS_SERVERS 3
#define MAX_DNS_QUERIES 8 /* resolver calls in progress at the same time */
#define MAX_DNS_CACHE   32
#define MAX_DNS_ADDRS   8             /* addresses kept per name */
#define SOCKBUF_DEFAULT (256u * 1024) /* SO_RCVBUF / SO_SNDBUF of a new socket */
#define SOCKBUF_MIN     1024u
/* Largest SO_RCVBUF / SO_SNDBUF, and the size up to which TCP enlarges the
   buffers of a socket without SO_RCVBUF / SO_SNDBUF (tcp.c, auto-tuning) */
#define SOCKBUF_MAX     (16u * 1024 * 1024)
#define NET_PAGES_MAX   32768 /* 4 KB pages all socket buffers together may hold */

/* Results: 0 or a count on success, else one of these. */
#define NE_WOULDBLOCK   (-1)
#define NE_INPROGRESS   (-2) /* connect started */
#define NE_ALREADY      (-3) /* connect already in progress */
#define NE_ISCONN       (-4)
#define NE_NOTCONN      (-5)
#define NE_CONNREFUSED  (-6)
#define NE_CONNRESET    (-7) /* the peer sent RST */
#define NE_CONNABORTED  (-8) /* retransmissions timed out, or reset by this host */
#define NE_TIMEDOUT     (-9) /* connect timed out */
#define NE_HOSTUNREACH  (-10)
#define NE_NETUNREACH   (-11) /* no route */
#define NE_ADDRINUSE    (-12)
#define NE_ADDRNOTAVAIL (-13)
#define NE_INVAL        (-14)
#define NE_NOBUFS       (-15) /* a table or the page budget is full */
#define NE_MSGSIZE      (-16)
#define NE_SHUTDOWN     (-17)
#define NE_ACCES        (-18) /* broadcast without NO_BROADCAST */
#define NE_OPNOTSUPP    (-19)
#define NE_NETRESET     (-20) /* keep-alive probes were not answered */
#define NE_NOTFOUND     (-21) /* DNS: the name does not exist */
#define NE_NODATA       (-22) /* DNS: the name has no A record */
#define NE_DNSFAIL      (-23) /* DNS: no server answered, or all failed */
#define NE_NOSERVER     (-24) /* DNS: no server configured */
#define NE_PORTUNREACH  (-25) /* UDP: ICMP port unreachable came back */

#define NS_TCP  1
#define NS_UDP  2
#define NS_ICMP 3 /* ICMP echo, for the shell's ping */

/* ns_poll() bits */
#define NP_READ      0x01  /* ns_recv would not return NE_WOULDBLOCK */
#define NP_WRITE     0x02  /* ns_send would accept at least 1 byte */
#define NP_ACCEPT    0x04  /* listener: ns_accept would return a socket */
#define NP_CONNECTED 0x08  /* TCP: the connection was established */
#define NP_CONNFAIL  0x10  /* TCP: connect failed (ns_error says why) */
#define NP_EOF       0x20  /* TCP: FIN received and all data read */
#define NP_RESET     0x40  /* TCP: connection reset or aborted */
#define NP_DATA      0x80  /* data or a datagram is queued */
#define NP_SENT      0x100 /* TCP: everything sent (and FIN, if any) is acknowledged */

/* ns_setopt / ns_getopt */
#define NO_REUSEADDR 1
#define NO_BROADCAST 2
#define NO_KEEPALIVE 3
#define NO_NODELAY   4
#define NO_RCVBUF    5 /* bytes, SOCKBUF_MIN..SOCKBUF_MAX */
#define NO_SNDBUF    6
#define NO_TTL       7
#define NO_KA_TIME   8  /* keep-alive idle time, ms */
#define NO_KA_INTVL  9  /* keep-alive probe interval, ms */
#define NO_LISTENING 10 /* get only: 1 if listening */
#define NO_KA_CNT    11 /* keep-alive probes before the connection is dropped */

#define NS_PEEK 1 /* ns_recv flag: do not remove the data */

int ns_open(int type); /* socket id, or NE_NOBUFS (table full, logged) */
/* Release the id. abort = 1: TCP sends RST and forgets the connection.
   abort = 0: a TCP connection finishes sending queued data and closes
   with FIN in the background (RST instead if unread data is pending). */
void ns_close(int id, int abort);
int ns_bind(int id, u32 ip, u16 port); /* port 0: a random free port 49152..65535 */
int ns_listen(int id, int backlog);
/* A connection from the listen queue as a new socket id; *ip, *port = peer. */
int ns_accept(int id, u32 *ip, u16 *port);
/* TCP: 0 if connected at once (loopback cannot be), NE_INPROGRESS, or an
   error. UDP: sets the default peer (ip 0 removes it); 0 or an error. */
int ns_connect(int id, u32 ip, u16 port);
/* TCP: queue up to len bytes; returns how many (>= 1), NE_WOULDBLOCK if
   none fit, or an error. ip/port are ignored. UDP and ICMP: send one
   datagram to ip:port (ip 0 = the connected peer); returns len or an
   error. For NS_ICMP, port is the echo sequence number. */
i64 ns_send(int id, const void *buf, u32 len, u32 ip, u16 port);
u32 ns_send_space(int id); /* TCP: bytes ns_send would accept now */
/* TCP: copy up to len bytes; 0 = end of stream; NE_WOULDBLOCK if none.
   UDP/ICMP: one datagram, truncated to len; *full = its length; *ip,
   *port = sender (NS_ICMP: port = sequence number of the echo reply). */
i64 ns_recv(int id, void *buf, u32 len, int flags, u32 *ip, u16 *port, u32 *full);
int ns_shutdown(int id, int how); /* 0 receive, 1 send, 2 both */
u32 ns_poll(int id);              /* NP_* bits */
int ns_error(int id, int clear);  /* pending error (SO_ERROR), 0 = none */
u32 ns_nread(int id);             /* bytes queued for ns_recv */
int ns_name(int id, int peer, u32 *ip, u16 *port);
int ns_setopt(int id, int opt, u32 val);
int ns_getopt(int id, int opt, u32 *val);
/* fn(ctx) is called (in any thread, also the "net" thread) after every
   change that may alter ns_poll(id). It must not block. */
void ns_set_notify(int id, void (*fn)(void *ctx), void *ctx);
void *ns_chan(int id); /* channel woken (sched_wake) on every such change */

/* Resolve a host name to IPv4 addresses (at most max into addrs). Blocks
   the calling thread (sched_block) until an answer, at most about 7 s
   per configured server. "localhost" and dotted quads need no query.
   Returns the number of addresses or NE_NOTFOUND, NE_NODATA, NE_DNSFAIL,
   NE_NOSERVER, NE_NOBUFS, NE_INVAL. */
int dns_resolve(const char *name, u32 *addrs, int max);

/* Configuration (the shell). ifx is an interface index (1.. = devices). */
int net_set_static(int ifx, u32 ip, u32 mask, u32 gw, u32 dns);
int net_start_dhcp(int ifx);        /* -1 = every device */
void net_set_dns(u32 ip, u16 port); /* ip 0: use the servers from DHCP / static again */
int net_ifindex(const char *name);  /* "eth0" -> 1, -1 if absent */
u32 net_local_ip(void);             /* address of the first configured device, 0 if none */
#define NET_ST_NONE 0               /* no Ethernet controller detected */
#define NET_ST_DOWN 1               /* controller present, link down or failed */
#define NET_ST_DHCP 2               /* link up, waiting for IPv4 address */
#define NET_ST_UP   3               /* link up and IPv4 configured */

typedef struct NetSummary {
    int state;      /* NET_ST_* */
    char name[8];   /* e.g. "eth0" */
    char model[40]; /* e.g. "Intel 82574L" */
    u32 ip, mask, gw, dns;
    u32 speed_mbps;
    u64 rx_bytes, tx_bytes;
    u8 mac[6];
} NetSummary;

void net_summary(NetSummary *out);
void net_list(void); /* shell command "net" */
/* One pass of the "net" thread: receive from every device, process the
   loopback queue, run every timer. Returns the time_us() at which it must
   run again at the latest. Called by the "net" thread (and by the host
   test harness, tools/nettest_host). */
u64 net_poll(void);
u32 net_rand(void);                                /* RDRAND (if present) mixed with the TSC */
u32 net_parse_ip(const char *s, const char **end); /* dotted quad; end = NULL if invalid */

/* ------------------------------------------------------------------ */
/* Winsock (sock32.c): ws2_32.dll functions, u64 Name(u64 *a)           */
/* ------------------------------------------------------------------ */
struct Process;
/* All threads of p are gone: close its sockets (as closesocket does) and
   free its socket table. Called by proc_exit before sync_proc_exit. */
void sock_proc_exit(struct Process *p);
int sock_cancel_io(u64 h, u64 ov);
int sock_ov_complete(u64 h, u64 ov, int wait, u32 *bytes_out, u32 *flags_out, u32 *err_out);

#define MAX_PROC_SOCKETS 1024 /* SOCKETs per process (handles.h: SOCK_HANDLE0 + 4*i) */
#define MAX_SELECT       512  /* sockets per fd_set in select, entries in WSAPoll */

/* Implemented by sock32.c: u64 Name(u64 *a) like every Win32 function. The
   imports of curl.exe (C:\Windows\System32), nettest.exe and httpget.exe.
   X: real function; XS: reviewed stub with reason; XSU: unreviewed stub.
   SOCK32_ORD: the ordinals ws2_32.lib binds these by. */
#define SOCK32_LIST(X, XS, XSU)     \
    X(WSAStartup)                   \
    X(WSACleanup)                   \
    X(WSAGetLastError)              \
    X(WSASetLastError)              \
    X(socket)                       \
    X(closesocket)                  \
    X(bind)                         \
    X(listen)                       \
    X(accept)                       \
    X(connect)                      \
    X(send)                         \
    X(recv)                         \
    X(sendto)                       \
    X(recvfrom)                     \
    X(shutdown)                     \
    X(select)                       \
    X(__WSAFDIsSet)                 \
    X(ioctlsocket)                  \
    X(WSAIoctl)                     \
    X(setsockopt)                   \
    X(getsockopt)                   \
    X(getsockname)                  \
    X(getpeername)                  \
    X(gethostname)                  \
    X(GetHostNameW)                 \
    X(getaddrinfo)                  \
    X(GetAddrInfoW)                 \
    X(freeaddrinfo)                 \
    X(FreeAddrInfoW)                \
    X(GetNameInfoW)                 \
    X(inet_addr)                    \
    X(inet_ntoa)                    \
    X(inet_pton)                    \
    X(inet_ntop)                    \
    X(WSAPoll)                      \
    X(WSACreateEvent)               \
    X(WSACloseEvent)                \
    X(WSAResetEvent)                \
    X(WSASetEvent)                  \
    X(WSAEventSelect)               \
    X(WSAEnumNetworkEvents)         \
    X(WSAWaitForMultipleEvents)     \
    X(WSASocketA)                   \
    X(WSAHtons)                     \
    X(GetAddrInfoExW)               \
    X(FreeAddrInfoExW)              \
    XSU(GetAddrInfoExCancel)        \
    XSU(WSAEnumNameSpaceProvidersW) \
    XSU(WSAEnumProtocolsW)          \
    XSU(WSALookupServiceBeginW)     \
    XSU(WSALookupServiceNextW)      \
    XSU(WSALookupServiceEnd)        \
    XSU(WSANSPIoctl)                \
    XSU(WSASetServiceW)             \
    XSU(WSCEnumProtocols)           \
    XSU(WSCGetProviderPath)
#define SOCK32_ORD(X, XS, XSU) \
    X(accept, 1)               \
    X(bind, 2)                 \
    X(closesocket, 3)          \
    X(connect, 4)              \
    X(getpeername, 5)          \
    X(getsockname, 6)          \
    X(getsockopt, 7)           \
    X(ioctlsocket, 10)         \
    X(inet_addr, 11)           \
    X(inet_ntoa, 12)           \
    X(listen, 13)              \
    X(recv, 16)                \
    X(recvfrom, 17)            \
    X(select, 18)              \
    X(send, 19)                \
    X(sendto, 20)              \
    X(setsockopt, 21)          \
    X(shutdown, 22)            \
    X(socket, 23)              \
    X(gethostname, 57)         \
    X(WSAGetLastError, 111)    \
    X(WSASetLastError, 112)    \
    X(WSAStartup, 115)         \
    X(WSACleanup, 116)         \
    X(__WSAFDIsSet, 151)
/* wsock32.dll swaps ordinals 10/11/12 relative to ws2_32.dll (inet_addr=10, inet_ntoa=11,
 * ioctlsocket=12). */
#define WSOCK32_ORD(X, XS, XSU) \
    X(accept, 1)                \
    X(bind, 2)                  \
    X(closesocket, 3)           \
    X(connect, 4)               \
    X(getpeername, 5)           \
    X(getsockname, 6)           \
    X(getsockopt, 7)            \
    X(inet_addr, 10)            \
    X(inet_ntoa, 11)            \
    X(ioctlsocket, 12)          \
    X(listen, 13)               \
    X(recv, 16)                 \
    X(recvfrom, 17)             \
    X(select, 18)               \
    X(send, 19)                 \
    X(sendto, 20)               \
    X(setsockopt, 21)           \
    X(shutdown, 22)             \
    X(socket, 23)               \
    X(gethostname, 57)          \
    X(WSAGetLastError, 111)     \
    X(WSASetLastError, 112)     \
    X(WSAStartup, 115)          \
    X(WSACleanup, 116)          \
    X(__WSAFDIsSet, 151)
/* Implemented by sock32.c for entries listed explicitly in win32_table.c g_syscalls[]. */
u64 gethostbyname(u64 *a);
u64 gethostbyaddr(u64 *a);
u64 getservbyname(u64 *a);
u64 getservbyport(u64 *a);
u64 getnameinfo(u64 *a);
u64 WSAHtonl(u64 *a);
u64 WSANtohl(u64 *a);
u64 WSANtohs(u64 *a);
u64 WSASocketW(u64 *a);
u64 WSAAccept(u64 *a);
u64 WSAConnect(u64 *a);
u64 WSASend(u64 *a);
u64 WSASendTo(u64 *a);
u64 WSASendMsg(u64 *a);
u64 WSARecv(u64 *a);
u64 WSARecvFrom(u64 *a);
u64 WSARecvMsg(u64 *a);
u64 WSADuplicateSocketW(u64 *a);
u64 WSAGetOverlappedResult(u64 *a);
/* Unimplemented ws2_32 functions (e.g. WSAAsyncSelect): SOCKET_ERROR with
   ERROR_CALL_NOT_IMPLEMENTED (RULES 4.3). */
u64 sock_unimpl(u64 *a);
int is_local_ip(u32 ip);
