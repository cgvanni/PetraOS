/* sock32.c -- ws2_32.dll (Winsock 2) on top of the stack in net.c/tcp.c.
 * The functions are listed in net.h (SOCK32_LIST, SOCK32_ORD).
 *
 * Every SOCKET is an entry of the calling process's SockProc
 * (Process.sock_state, allocated at the first call, freed by
 * sock_proc_exit); its handle is SOCK_HANDLE0 + 4*index (handles.h), valid
 * only in that process. The entry holds the stack's socket id and what the
 * stack does not know: blocking mode, SO_RCVTIMEO/SO_SNDTIMEO, SO_LINGER,
 * the WSAEventSelect state.
 *
 * Kernel code is not preempted and only one CPU runs it (kernel.h), so a
 * call that does not block is atomic. Blocking calls wait in sched_block
 * on the stack socket's channel (one socket) or on SockProc.wchan (select,
 * WSAPoll), which the stack's notify callback wakes. After every wake-up
 * the entry is looked up again by its serial number (closesocket from
 * another thread bumps it: the call fails), and user memory is checked
 * again before it is written. A killed thread never returns from
 * sched_block; nothing is half-done across one.
 *
 * User data for TCP and UDP send/recv is copied directly between user memory
 * and the stack's byte queues after checking user ranges with w32_uok().
 * s_stage is used only to assemble or split multi-buffer UDP datagrams in
 * WSASend/WSARecv.
 *
 * Not implemented: overlapped WSASend/completion routines,
 * WSAAsyncSelect, out-of-band data, MSG_WAITALL, IPv6 (AF_INET6 fails with
 * WSAEAFNOSUPPORT), raw sockets, and the functions that sock_unimpl answers (net.h).
 */
#include "net.h"
#include "pe.h"
#include "sync.h"

#define SDECL(f)              u64 f(u64 *a);
#define SDECL_STUB(f, reason) SDECL(f)
SYNC32_LIST(SDECL, SDECL_STUB, SDECL)

#define SOCK_STREAM                  1
#define SOCK_DGRAM                   2
#define IPPROTO_IP                   0
#define IPPROTO_TCP_                 6
#define IPPROTO_UDP_                 17
#define SOL_SOCKET                   0xFFFF
#define SOCKET_ERROR                 (~0ull)
#define INVALID_SOCKET               (~0ull)
#define MSG_OOB                      1
#define MSG_PEEK                     2
#define MSG_TRUNC                    0x0100u
#define MSG_PARTIAL                  0x8000u
#define UDP_SEND_MSG_SIZE            2
#define FIONBIO                      0x8004667Eu
#define FIONREAD                     0x4004667Fu
#define SIOCATMARK                   0x40047307u
#define SIO_KEEPALIVE_VALS           0x98000004u
#define SIO_UDP_CONNRESET            0x9800000Cu
#define SIO_UDP_NETRESET             0x9800000Fu
#define SIO_GET_EXT_FN_PTR           0xC8000006u
#define SIO_IDEAL_SEND_BACKLOG_QUERY 0x4004747Bu

#define SO_EXCLUSIVEADDRUSE       0xFFFFFFFBu
#define SO_CONDITIONAL_ACCEPT     0x3002u
#define SO_UPDATE_ACCEPT_CONTEXT  0x700Bu
#define SO_UPDATE_CONNECT_CONTEXT 0x7010u
#define SO_REUSEADDR              0x0004
#define SO_ACCEPTCONN             0x0002
#define SO_KEEPALIVE              0x0008
#define SO_BROADCAST              0x0020
#define SO_LINGER                 0x0080
#define SO_DONTLINGER             0xFFFFFF7Fu
#define SO_SNDBUF                 0x1001
#define SO_RCVBUF                 0x1002
#define SO_SNDTIMEO               0x1005
#define SO_RCVTIMEO               0x1006
#define SO_ERROR                  0x1007
#define SO_TYPE                   0x1008
#define SO_MAX_MSG_SIZE           0x2003
#define TCP_NODELAY               0x0001
#define TCP_KEEPALIVE             0x0003 /* idle seconds (TCP_KEEPIDLE) */
#define TCP_FASTOPEN              0x000F
#define TCP_KEEPCNT               0x0010
#define TCP_KEEPINTVL             0x0011
#define IP_TOS                    0x0003
#define IP_TTL                    0x0004
#define IP_MULTICAST_IF           0x0009
#define IP_MULTICAST_TTL          0x000A
#define IP_MULTICAST_LOOP         0x000B
#define IP_ADD_MEMBERSHIP         0x000C
#define IP_DROP_MEMBERSHIP        0x000D
#define IP_DONTFRAGMENT           0x000E
#define IP_PKTINFO                0x0013
#define IP_HOPLIMIT               0x0015
#define IP_UNICAST_IF             0x001F
#define IP_RECVTOS                0x0028
#define IP_ECN                    0x0032 /* IP_ECN / IP_RECVECN (50) */
#define IP_MTU_DISCOVER           0x0047
#define IP_MTU                    0x0049 /* 73 */

#define FD_READ    0x01
#define FD_WRITE   0x02
#define FD_OOB     0x04
#define FD_ACCEPT  0x08
#define FD_CONNECT 0x10
#define FD_CLOSE   0x20
#define FD_ALL     0x3F

#define POLLRDNORM 0x0100
#define POLLRDBAND 0x0200
#define POLLWRNORM 0x0010
#define POLLERR    0x0001
#define POLLHUP    0x0002
#define POLLNVAL   0x0004

#define WSA_INVALID_HANDLE    6
#define WSA_NOT_ENOUGH_MEMORY 8
#define WSA_INVALID_PARAMETER 87
#define WSA_OPERATION_ABORTED 995
#define WSA_IO_INCOMPLETE     996
#define WSAEINTR              10004
#define WSAEACCES             10013
#define WSAEFAULT             10014
#define WSAEINVAL             10022
#define WSAEMFILE             10024
#define WSAEWOULDBLOCK        10035
#define WSAEALREADY           10037
#define WSAENOTSOCK           10038
#define WSAEMSGSIZE           10040
#define WSAENOPROTOOPT        10042
#define WSAEPROTONOSUPPORT    10043
#define WSAESOCKTNOSUPPORT    10044
#define WSAEOPNOTSUPP         10045
#define WSAEAFNOSUPPORT       10047
#define WSAEADDRINUSE         10048
#define WSAEADDRNOTAVAIL      10049
#define WSAENETUNREACH        10051
#define WSAENETRESET          10052
#define WSAECONNABORTED       10053
#define WSAECONNRESET         10054
#define WSAENOBUFS            10055
#define WSAEISCONN            10056
#define WSAENOTCONN           10057
#define WSAESHUTDOWN          10058
#define WSAETIMEDOUT          10060
#define WSAECONNREFUSED       10061
#define WSAEHOSTUNREACH       10065
#define WSAVERNOTSUPPORTED    10092
#define WSANOTINITIALISED     10093
#define WSATYPE_NOT_FOUND     10109
#define WSAHOST_NOT_FOUND     11001
#define WSATRY_AGAIN          11002
#define WSANO_DATA            11004

#define AI_PASSIVE       0x01
#define AI_CANONNAME     0x02
#define AI_NUMERICHOST   0x04
#define AI_NUMERICSERV   0x08
#define NI_NOFQDN        0x01
#define NI_NUMERICHOST   0x02
#define NI_NAMEREQD      0x04
#define NI_NUMERICSERV   0x08
#define NI_DGRAM         0x10
#define AI_SIZE          48 /* ADDRINFOA / ADDRINFOW on x64 */
#define SIN_SIZE         16 /* sockaddr_in */
#define NE_SIZE          44 /* WSANETWORKEVENTS: long + int[10] */
#define WSADATA_SIZE     408
#define MAX_WSABUFS      64u
#define HOSTENT_OFF      64u /* inside per-thread tbuf page (after inet_ntoa) */
#define HOSTENT_BYTES    512u
#define STAGE            65536u
#define SEND_CHUNK       262144u /* max bytes per direct TCP send copy before re-checking */
#define NEVER_T          (~0ull)
#define HOSTNAME         "petraos"
#define IP_LOOPBACK_ADDR 0x7F000001u

typedef struct WSABuf {
    u32 len;
    u32 pad;
    u64 buf;
} WSABuf;
typedef char chk_wsabuf[sizeof(WSABuf) == 16 ? 1 : -1];

typedef struct WsaOverlapped {
    u64 Internal;
    u64 InternalHigh;
    u32 Offset;
    u32 OffsetHigh;
    u64 hEvent;
} WsaOverlapped;
typedef char chk_wsaov[sizeof(WsaOverlapped) == 32 ? 1 : -1];

typedef struct WsaMsg64 {
    u64 name;
    i32 namelen;
    u32 pad0;
    u64 lpBuffers;
    u32 dwBufferCount;
    u32 pad1;
    u32 ctrl_len;
    u32 pad2;
    u64 ctrl_buf;
    u32 dwFlags;
    u32 pad3;
} WsaMsg64;
typedef char chk_wsamsg[sizeof(WsaMsg64) == 56 ? 1 : -1];

typedef struct WsaCmsgHdr64 {
    u64 cmsg_len;
    i32 cmsg_level;
    i32 cmsg_type;
} WsaCmsgHdr64;
typedef char chk_wsacmsghdr[sizeof(WsaCmsgHdr64) == 16 ? 1 : -1];

typedef struct HostEnt {
    u64 h_name;
    u64 h_aliases;
    i16 h_addrtype;
    i16 h_length;
    u32 pad;
    u64 h_addr_list;
} HostEnt;
typedef char chk_hostent[sizeof(HostEnt) == 32 ? 1 : -1];

#define MAX_OV_WSABUFS 4u

typedef struct PendingSockRecv {
    u8 active;
    u8 cnt;
    u8 is_recvmsg;
    u32 flags;
    u32 want;
    u64 ov_va;
    u64 ov_ev;
    u64 from_va;
    u64 fromlen_va;
    u64 msg_flags_va;
    WSABuf bufs[MAX_OV_WSABUFS];
} PendingSockRecv;

typedef struct SockProc SockProc;
typedef struct SockEnt {
    u8 used, type, nonblock, es_on; /* type NS_TCP / NS_UDP */
    u8 connecting;                  /* connect started, FD_CONNECT not yet recorded */
    u8 linger_on;
    u16 linger_s;
    u32 serial;    /* +1 on every close of this slot */
    int id;        /* the stack's socket */
    u32 peer_ip;   /* connected/accepted remote IPv4 (host order) */
    u16 peer_port; /* connected/accepted remote port */
    u16 peer_pad;
    u32 rcvtimeo, sndtimeo;        /* ms, 0 = none */
    u64 es_event;                  /* WSAEventSelect: event handle, mask, recorded */
    u32 es_mask, es_rec, es_armed; /* armed: events that may be recorded (re-enabled) */
    i32 es_err[10];
    PendingSockRecv pend_rd;
    SockProc *sp;
} SockEnt;

typedef struct PollWait {
    u64 bits[(MAX_PROC_SOCKETS + 63) / 64]; /* socket indices this waiter watches */
    u8 active;
} PollWait;

struct SockProc {
    u8 wchan;    /* fallback wait channel */
    u32 nwait;   /* active entries in pw[] */
    int started; /* WSAStartup count */
    Process *p;
    u64 tbuf[MAX_PROC_THREADS];    /* per-thread user page: inet_ntoa, gethostbyname */
    PollWait pw[MAX_PROC_THREADS]; /* per-thread select / WSAPoll wait state */
    SockEnt s[MAX_PROC_SOCKETS];
};
#define SP_PAGES ((sizeof(SockProc) + PAGE_SIZE - 1) / PAGE_SIZE)

static u8 s_stage[STAGE];

/* ------------------------------------------------------------ helpers */

static u64 fail(u32 e)
{
    w32_set_err(e);
    return SOCKET_ERROR;
}
static u64 fail0(u32 e)
{
    w32_set_err(e);
    return 0;
}

static SockProc *sp_cur(void) { return g_proc ? g_proc->sock_state : NULL; }

static SockProc *sp_get(void)
{
    SockProc *sp = g_proc->sock_state;
    if (!sp && (sp = pages_alloc(SP_PAGES, 1)) != NULL) {
        sp->p = g_proc;
        g_proc->sock_state = sp;
    }

    return sp;
}

static u64 handle_of(const SockEnt *e) { return SOCK_HANDLE0 + 4ull * (u64)(e - e->sp->s); }

/* The entry of SOCKET h, or NULL with the Winsock error set. */
static SockEnt *sk(u64 h)
{
    SockProc *sp = sp_cur();
    u64 i = (h - SOCK_HANDLE0) / 4;

    if (!sp || !sp->started) {
        w32_set_err(WSANOTINITIALISED);
        return NULL;
    }

    if (h < SOCK_HANDLE0 || (h & 3) || i >= MAX_PROC_SOCKETS || !sp->s[i].used) {
        w32_set_err(WSAENOTSOCK);
        return NULL;
    }

    return &sp->s[i];
}

static int wsa_err(int ne)
{
    switch (ne) {
    case NE_WOULDBLOCK:
    case NE_INPROGRESS: return WSAEWOULDBLOCK;
    case NE_ALREADY: return WSAEALREADY;
    case NE_ISCONN: return WSAEISCONN;
    case NE_NOTCONN: return WSAENOTCONN;
    case NE_CONNREFUSED: return WSAECONNREFUSED;
    case NE_PORTUNREACH:
    case NE_CONNRESET: return WSAECONNRESET;
    case NE_CONNABORTED: return WSAECONNABORTED;
    case NE_TIMEDOUT: return WSAETIMEDOUT;
    case NE_HOSTUNREACH: return WSAEHOSTUNREACH;
    case NE_NETUNREACH: return WSAENETUNREACH;
    case NE_ADDRINUSE: return WSAEADDRINUSE;
    case NE_ADDRNOTAVAIL: return WSAEADDRNOTAVAIL;
    case NE_NOBUFS: return WSAENOBUFS;
    case NE_MSGSIZE: return WSAEMSGSIZE;
    case NE_SHUTDOWN: return WSAESHUTDOWN;
    case NE_ACCES: return WSAEACCES;
    case NE_OPNOTSUPP: return WSAEOPNOTSUPP;
    case NE_NETRESET: return WSAENETRESET;
    }
    return WSAEINVAL;
}

/* Remaining wait ticks for a time_us() deadline.
   Returns 0 if the deadline has already expired; otherwise returns 1 and sets
   *ticks_out (0 for NEVER_T infinite wait, >= 1 for any finite deadline). */
static int rem_ticks(u64 end_us, u64 *ticks_out)
{
    u64 now, us, t;

    if (end_us == NEVER_T) {
        *ticks_out = 0;
        return 1;
    }

    now = time_us();
    if (now >= end_us) {
        return 0;
    }

    us = end_us - now;
    if (us >= 1000000000ull) {
        t = (us / 1000000ull) * HZ;
    } else {
        t = (us * HZ + 999999ull) / 1000000ull;
    }

    *ticks_out = t ? t : 1;
    return 1;
}

/* sockaddr_in from the user: 0, or a Winsock error. */
static int sa_in(u64 p, i32 len, u32 *ip, u16 *port)
{
    u8 b[SIN_SIZE];

    if (!p || len < SIN_SIZE || !w32_uok(p, SIN_SIZE, 0)) {
        return WSAEFAULT;
    }

    memcpy(b, (const void *)p, SIN_SIZE);

    if (*(u16 *)b != AF_INET) {
        return WSAEAFNOSUPPORT;
    }

    *port = (u16)(b[2] << 8 | b[3]);
    *ip = (u32)b[4] << 24 | (u32)b[5] << 16 | (u32)b[6] << 8 | b[7];
    return 0;
}

/* Write a sockaddr_in to (p, *plen) if p is not NULL: 0 or WSAEFAULT. */
static int sa_out(u64 p, u64 plen, u32 ip, u16 port)
{
    u8 b[SIN_SIZE];
    i32 len;

    if (!p) {
        return 0;
    }

    if (!plen || !w32_uok(plen, 4, 1)) {
        return WSAEFAULT;
    }

    len = *(i32 *)plen;
    if (len < SIN_SIZE || !w32_uok(p, SIN_SIZE, 1)) {
        return WSAEFAULT;
    }

    memset(b, 0, sizeof b);
    *(u16 *)b = AF_INET;
    b[2] = (u8)(port >> 8);
    b[3] = (u8)port;
    b[4] = (u8)(ip >> 24);
    b[5] = (u8)(ip >> 16);
    b[6] = (u8)(ip >> 8);
    b[7] = (u8)ip;
    memcpy((void *)p, b, SIN_SIZE);
    *(i32 *)plen = SIN_SIZE;
    return 0;
}

/* ------------------------------------------------------------ WSAEventSelect */

/* Record the selected events whose condition holds and that are armed, and
   signal the event object. Runs in any thread (also the "net" thread). */
static void es_update(SockEnt *e)
{
    u32 m = ns_poll(e->id), got = 0;

    if (!e->es_on || !e->es_mask) {
        return;
    }

    for (u32 bit = 0; bit < 6; bit++) {
        u32 f = 1u << bit;
        int cond = 0, err = 0;

        if (!(e->es_mask & e->es_armed & f)) {
            continue;
        }

        switch (f) {
        case FD_READ: cond = (m & NP_DATA) != 0; break;
        case FD_WRITE:
            cond = (m & NP_WRITE) && (e->type == NS_UDP || (m & NP_CONNECTED)) && !(m & NP_RESET);
            break;
        case FD_ACCEPT: cond = (m & NP_ACCEPT) != 0; break;
        case FD_CONNECT:
            cond = e->connecting && (m & (NP_CONNECTED | NP_CONNFAIL));
            if (cond && (m & NP_CONNFAIL)) {
                err = wsa_err(ns_error(e->id, 0));
            }

            if (cond) {
                e->connecting = 0;
            }

            break;
        case FD_CLOSE:
            cond = e->type == NS_TCP && (m & (NP_EOF | NP_RESET));
            if (cond && (m & NP_RESET)) {
                err = wsa_err(ns_error(e->id, 0) ? ns_error(e->id, 0) : NE_CONNRESET);
            }

            break;
        }

        if (!cond) {
            continue;
        }

        e->es_rec |= f;
        e->es_err[bit] = err;
        e->es_armed &= ~f;
        got = 1;
    }

    if (got) {
        sync_event_set(e->sp->p, e->es_event);
    }
}

/* Wake only the select / WSAPoll waiters that are watching socket e. */
static void sk_wake_pollers(SockEnt *e)
{
    SockProc *sp = e->sp;
    u32 idx, w;
    u64 bit;

    if (!sp->nwait) {
        return;
    }

    idx = (u32)(e - sp->s);
    w = idx >> 6;
    bit = 1ull << (idx & 63);
    for (int i = 0; i < MAX_PROC_THREADS; i++) {
        PollWait *pw = &sp->pw[i];
        if (!pw->active || !(pw->bits[w] & bit)) {
            continue;
        }

        pw->active = 0;
        sp->nwait--;
        sched_wake(pw);
    }
}

/* The stack's notify callback: wake select/WSAPoll waiters on e, record events. */
static void sk_notify(void *ctx)
{
    SockEnt *e = ctx;
    sk_wake_pollers(e);

    if (e->es_on) {
        es_update(e);
    }

    if (e->pend_rd.active && (ns_poll(e->id) & NP_READ)) {
        if (e->pend_rd.ov_ev) {
            sync_event_set(e->sp->p, e->pend_rd.ov_ev & ~1ull);
        }
    }
}

static void es_arm(SockEnt *e, u32 f)
{
    e->es_armed |= f;

    if (e->es_on) {
        es_update(e);
    }
}

/* ------------------------------------------------------------ entries */

static SockEnt *ent_new(SockProc *sp, int id, int type)
{
    for (u32 i = 0; i < MAX_PROC_SOCKETS; i++) {
        SockEnt *e = &sp->s[i];
        u32 serial;

        if (e->used) {
            continue;
        }

        serial = e->serial;
        memset(e, 0, sizeof *e);
        e->serial = serial;
        e->used = 1;
        e->id = id;
        e->type = (u8)type;
        e->sp = sp;
        e->es_armed = FD_ALL;
        ns_set_notify(id, sk_notify, e);
        limit_used(g_proc, LIM_SOCKETS, i + 1, MAX_PROC_SOCKETS);
        return e;
    }
    limit_full(g_proc, LIM_SOCKETS, MAX_PROC_SOCKETS);
    return NULL;
}

static void ent_close(SockEnt *e, int abort)
{
    int id = e->id;
    u64 pend_ev = e->pend_rd.active ? e->pend_rd.ov_ev : 0;
    e->pend_rd.active = 0;
    e->used = 0;
    e->serial++;
    e->es_on = 0;
    ns_close(id, abort); /* wakes threads blocked on the socket */

    if (pend_ev) {
        sync_event_set(e->sp->p, pend_ev & ~1ull);
    }

    sk_wake_pollers(e);
    sched_wake(&e->sp->wchan);
}

/* Block until ns_poll has one of `want`, the socket is closed (-1), or end
   (time_us()) passes (NEVER_T = no limit; returns 0 on timeout). The caller
   re-reads the entry through its serial number afterwards. */
static int sk_wait(SockEnt *e, u32 serial, u32 want, u64 end)
{
    u64 ticks = 0;

    if (!e->used || e->serial != serial) {
        return -1;
    }

    if (ns_poll(e->id) & want) {
        return 1;
    }

    if (!rem_ticks(end, &ticks)) {
        return 0;
    }

    sched_block(ns_chan(e->id), ticks);
    return e->used && e->serial == serial ? 1 : -1;
}

static u64 deadline(u32 ms) { return ms ? time_us() + (u64)ms * 1000ull : NEVER_T; }

void sock_proc_exit(Process *p)
{
    SockProc *sp = p->sock_state;
    if (!sp) {
        return;
    }

    for (u32 i = 0; i < MAX_PROC_SOCKETS; i++) {
        SockEnt *e = &sp->s[i];
        if (!e->used) {
            continue;
        }

        ns_set_notify(e->id, NULL, NULL);
        ent_close(e, e->linger_on && !e->linger_s);
    }
    pages_free(sp, SP_PAGES);
    p->sock_state = NULL;
}

u64 sock_unimpl(u64 *a)
{
    (void)a;
    w32_set_err(ERROR_CALL_NOT_IMPLEMENTED);
    return SOCKET_ERROR;
}

/* ------------------------------------------------------------ startup, errors */

u64 WSAStartup(u64 *a) /* (version, WSADATA *) */
{
    u16 v = (u16)a[0], use;
    u8 d[WSADATA_SIZE];
    SockProc *sp;

    if (IS_WOW64) {
        u8 d32[400];

        if (!a[1] || !w32_uok(a[1], sizeof d32, 1)) {
            return WSAEFAULT;
        }

        if (!(sp = sp_get())) {
            return WSA_NOT_ENOUGH_MEMORY;
        }

        use = (v & 0xFF) >= 2 ? WINSOCK_VERSION : v;

        if ((v & 0xFF) == 2 && (v >> 8) < 2) {
            use = v;
        }

        memset(d32, 0, sizeof d32);
        *(u16 *)(d32 + 0) = use;
        *(u16 *)(d32 + 2) = WINSOCK_VERSION;
        kstrlcpy((char *)d32 + 4, "WinSock 2.0", WSADESCRIPTION_LEN + 1);
        kstrlcpy((char *)d32 + 4 + WSADESCRIPTION_LEN + 1, "Running", WSASYS_STATUS_LEN + 1);
        *(u16 *)(d32 + 390) = 32767;
        *(u16 *)(d32 + 392) = 65467;
        memcpy((void *)a[1], d32, sizeof d32);

        if ((v & 0xFF) < 1 || ((v & 0xFF) == 1 && (v >> 8) < 1)) {
            return WSAVERNOTSUPPORTED;
        }

        sp->started++;
        return 0;
    }

    if (!a[1] || !w32_uok(a[1], WSADATA_SIZE, 1)) {
        return WSAEFAULT;
    }

    if (!(sp = sp_get())) {
        return WSA_NOT_ENOUGH_MEMORY;
    }

    use = (v & 0xFF) >= 2 ? WINSOCK_VERSION : v; /* the highest version we offer is 2.2 */

    if ((v & 0xFF) == 2 && (v >> 8) < 2) {
        use = v;
    }

    memset(d, 0, sizeof d);
    *(u16 *)d = use;
    *(u16 *)(d + 2) = WINSOCK_VERSION;
    kstrlcpy((char *)d + 16, "WinSock 2.0", WSADESCRIPTION_LEN + 1);
    kstrlcpy((char *)d + 16 + WSADESCRIPTION_LEN + 1, "Running", WSASYS_STATUS_LEN + 1);
    memcpy((void *)a[1], d, sizeof d);

    if ((v & 0xFF) < 1 || ((v & 0xFF) == 1 && (v >> 8) < 1)) {
        return WSAVERNOTSUPPORTED;
    }

    sp->started++;
    return 0;
}

u64 WSACleanup(u64 *a)
{
    SockProc *sp = sp_cur();
    (void)a;

    if (!sp || !sp->started) {
        return fail(WSANOTINITIALISED);
    }

    if (--sp->started == 0) { /* "reset and deallocated as if closesocket was called" */
        for (u32 i = 0; i < MAX_PROC_SOCKETS; i++) {
            if (sp->s[i].used) {
                ent_close(&sp->s[i], 1);
            }
        }
    }

    return 0;
}

u64 WSAGetLastError(u64 *a)
{
    u64 t = proc_teb() + TEB_LAST_ERROR;
    (void)a;
    return w32_uok(t, 4, 0) ? *(const u32 *)t : 0;
}

u64 WSASetLastError(u64 *a)
{
    w32_set_err((u32)a[0]);
    return 0;
}

/* ------------------------------------------------------------ socket, bind, listen */

u64 socket(u64 *a) /* (af, type, protocol) */
{
    i32 af = (i32)a[0], type = (i32)a[1], proto = (i32)a[2];
    SockProc *sp = sp_cur();
    SockEnt *e;
    int id, nt;

    if (!sp || !sp->started) {
        return fail(WSANOTINITIALISED);
    }

    if (af != AF_INET && !(af == 0 && proto)) {
        return fail(WSAEAFNOSUPPORT);
    }

    if (type == SOCK_STREAM) {
        if (proto && proto != IPPROTO_TCP_) {
            return fail(WSAEPROTONOSUPPORT);
        }

        nt = NS_TCP;
    } else if (type == SOCK_DGRAM) {
        if (proto && proto != IPPROTO_UDP_) {
            return fail(WSAEPROTONOSUPPORT);
        }

        nt = NS_UDP;
    } else {
        return fail(WSAESOCKTNOSUPPORT);
    }

    if ((id = ns_open(nt)) < 0) {
        return fail(WSAENOBUFS);
    }

    if (!(e = ent_new(sp, id, nt))) {
        ns_close(id, 1);
        return fail(WSAEMFILE);
    }

    return handle_of(e);
}

static u64 wsa_socket(u64 *a) /* (af, type, proto, lpProtocolInfo, g, dwFlags) */
{
    SockProc *sp = sp_cur();
    i32 af = (i32)a[0], type = (i32)a[1], proto = (i32)a[2];
    u64 b[3];

    if (!sp || !sp->started) {
        return fail(WSANOTINITIALISED);
    }

    if (a[3]) {
        i32 info[24]; /* first 96 bytes of WSAPROTOCOL_INFOA/W */

        if (!w32_uok(a[3], sizeof info, 0)) {
            return fail(WSAEFAULT);
        }

        memcpy(info, (const void *)a[3], sizeof info);

        if (af == -1) {
            af = info[WIN_OFF(WinWsaProtocolInfoW, address_family) / 4];
        }

        if (type == -1) {
            type = info[WIN_OFF(WinWsaProtocolInfoW, socket_type) / 4];
        }

        if (proto == -1) {
            proto = info[WIN_OFF(WinWsaProtocolInfoW, protocol) / 4];
        }
    }

    b[0] = (u64)(i64)af;
    b[1] = (u64)(i64)type;
    b[2] = (u64)(i64)proto;
    return socket(b);
}

u64 WSASocketA(u64 *a) { return wsa_socket(a); }
u64 WSASocketW(u64 *a) { return wsa_socket(a); }

/* SO_LINGER with a time: wait until the data is acknowledged or the time
   is over (then reset). A non-blocking socket fails with WSAEWOULDBLOCK
   while data is unacknowledged (as documented for closesocket). */
u64 closesocket(u64 *a)
{
    SockEnt *e = sk(a[0]);
    u32 serial;

    if (!e) {
        return SOCKET_ERROR;
    }

    serial = e->serial;

    if (e->type == NS_TCP && e->linger_on && e->linger_s && (ns_poll(e->id) & NP_CONNECTED) &&
        !(ns_poll(e->id) & (NP_SENT | NP_RESET))) {
        u64 end = deadline((u32)e->linger_s * 1000);
        int r;

        if (e->nonblock) {
            return fail(WSAEWOULDBLOCK);
        }

        ns_shutdown(e->id, 1);
        while ((r = sk_wait(e, serial, NP_SENT | NP_RESET, end)) > 0 &&
               !(ns_poll(e->id) & (NP_SENT | NP_RESET))) {
        }

        if (r < 0) {
            return fail(WSAEINTR);
        }

        ent_close(e, !(ns_poll(e->id) & NP_SENT));
        return 0;
    }

    ent_close(e, e->linger_on && !e->linger_s);
    return 0;
}

static u32 sock_check_outbound(u32 ip, u16 port);

u64 bind(u64 *a) /* (s, name, namelen) */
{
    SockEnt *e = sk(a[0]);
    u32 ip;
    u16 port;
    int r;

    if (!e) {
        return SOCKET_ERROR;
    }

    if ((r = sa_in(a[1], (i32)a[2], &ip, &port)) != 0) {
        return fail((u32)r);
    }

    if (ip != 0 && (ip >> 24) != 127u) {
        u32 blk = sock_check_outbound(ip, port);
        if (blk) {
            return fail(blk);
        }
    }

    if ((r = ns_bind(e->id, ip, port)) < 0) {
        return fail((u32)wsa_err(r));
    }

    return 0;
}

u64 listen(u64 *a) /* (s, backlog) */
{
    SockEnt *e = sk(a[0]);
    i32 bl = (i32)a[1];
    int r;

    if (!e) {
        return SOCKET_ERROR;
    }

    if (e->type != NS_TCP) {
        return fail(WSAEOPNOTSUPP);
    }

    if ((r = ns_listen(e->id, bl < 1 ? 1 : bl > MAX_BACKLOG ? MAX_BACKLOG : bl)) < 0) {
        return fail((u32)wsa_err(r));
    }

    return 0;
}

u64 accept(u64 *a) /* (s, addr, addrlen) */
{
    SockEnt *e = sk(a[0]), *n;
    u32 serial, ip;
    u16 port;
    int id, r;

    if (!e) {
        return INVALID_SOCKET;
    }

    if (e->type != NS_TCP) {
        return fail(WSAEOPNOTSUPP);
    }

    if (a[1] && (!a[2] || !w32_uok(a[2], 4, 1) || *(i32 *)a[2] < SIN_SIZE)) {
        return fail(WSAEFAULT);
    }

    serial = e->serial;
    for (;;) {
        id = ns_accept(e->id, &ip, &port);
        if (id >= 0) {
            break;
        }

        if (id != NE_WOULDBLOCK) {
            return fail((u32)wsa_err(id));
        }

        if (e->nonblock) {
            es_arm(e, FD_ACCEPT);
            return fail(WSAEWOULDBLOCK);
        }

        if (sk_wait(e, serial, NP_ACCEPT, NEVER_T) < 0) {
            return fail(WSAEINTR);
        }
    }

    if (!(n = ent_new(e->sp, id, NS_TCP))) {
        ns_close(id, 1);
        return fail(WSAEMFILE);
    }

    {
        u32 blk = sock_check_outbound(ip, port);
        if (blk) {
            ent_close(n, 1);
            return fail(blk);
        }
    }
    n->peer_ip = ip;
    n->peer_port = port;
    /* The new socket has the listener's properties, WSAEventSelect included. */
    n->nonblock = e->nonblock;
    n->rcvtimeo = e->rcvtimeo;
    n->sndtimeo = e->sndtimeo;
    n->linger_on = e->linger_on;
    n->linger_s = e->linger_s;
    n->es_on = e->es_on;
    n->es_event = e->es_event;
    n->es_mask = e->es_mask;
    es_arm(e, FD_ACCEPT);
    es_arm(n, FD_ALL);

    if ((r = sa_out(a[1], a[2], ip, port)) != 0) {
        w32_set_err((u32)r);
    }

    return handle_of(n);
}

u64 WSAAccept(u64 *a) /* (s, addr, addrlen, cond, cbdata) */ { return accept(a); }

/* ------------------------------------------------------------ connect */

static int is_loopback_ip(u32 ip) { return (ip >> 24) == 127u; }

/* Enforce kernel privacy path tags and transactional sandbox network policies
   on every outbound socket connect/sendto. Returns 0 if allowed, else WSAEACCES. */
static u32 sock_check_outbound(u32 ip, u16 port)
{
    if (!g_proc) {
        return 0;
    }

    if (g_proc->net_blocked && !is_loopback_ip(ip)) {
        static u64 s_last_priv_log;

        if (g_ticks - s_last_priv_log >= HZ) {
            s_last_priv_log = g_ticks;
            kprintf("privacy: blocked outbound %u.%u.%u.%u:%u from %s (pid %u, reason %s)\n",
                    (ip >> 24) & 255, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, (u32)port,
                    g_proc->name, g_proc->pid, g_proc->privacy_reason);
        }

        return WSAEACCES;
    }

    if (g_proc->tx_id && !tx_check_net(g_proc->tx_id, ip, port)) {
        return WSAEACCES;
    }

    return 0;
}

/* Enforce privacy / tx policy before external DNS resolution (UDP:53). */
static u32 sock_check_dns(const char *host)
{
    if (!g_proc) {
        return 0;
    }

    if (g_proc->net_blocked) {
        static u64 s_last_dns_log;

        if (g_ticks - s_last_dns_log >= HZ) {
            s_last_dns_log = g_ticks;
            kprintf("privacy: blocked external DNS lookup '%s' from %s (pid %u, reason %s)\n",
                    host ? host : "", g_proc->name, g_proc->pid, g_proc->privacy_reason);
        }

        return WSAEACCES;
    }

    if (g_proc->tx_id && !tx_check_net(g_proc->tx_id, 0, 53)) {
        return WSAEACCES;
    }

    return 0;
}

u64 connect(u64 *a) /* (s, name, namelen) */
{
    SockEnt *e = sk(a[0]);
    u32 ip, serial;
    u16 port;
    int r;

    if (!e) {
        return SOCKET_ERROR;
    }

    if (e->type == NS_UDP && a[1] && (i32)a[2] >= 2 && w32_uok(a[1], 2, 0) &&
        *(const u16 *)a[1] == AF_UNSPEC) {
        ns_connect(e->id, 0, 0); /* AF_UNSPEC: remove the default peer */
        return 0;
    }

    if ((r = sa_in(a[1], (i32)a[2], &ip, &port)) != 0) {
        return fail((u32)r);
    }

    {
        u32 blk = sock_check_outbound(ip, port);
        if (blk) {
            return fail(blk);
        }
    }
    e->peer_ip = ip;
    e->peer_port = port;

    r = ns_connect(e->id, ip, port);
    if (e->type == NS_UDP || !r) {
        return r < 0 ? fail((u32)wsa_err(r)) : 0;
    }

    if (r != NE_INPROGRESS) {
        return fail((u32)wsa_err(r));
    }

    e->connecting = 1;
    es_arm(e, FD_CONNECT | FD_WRITE);

    if (e->nonblock) {
        return fail(WSAEWOULDBLOCK);
    }

    serial = e->serial;
    for (;;) {
        u32 m = ns_poll(e->id);
        if (m & NP_CONNECTED) {
            return 0;
        }

        if (m & NP_CONNFAIL) {
            return fail((u32)wsa_err(ns_error(e->id, 1)));
        }

        if (sk_wait(e, serial, NP_CONNECTED | NP_CONNFAIL, NEVER_T) < 0) {
            return fail(WSAEINTR);
        }
    }
}

u64 WSAConnect(u64 *a) /* (s, name, namelen, caller, callee, sqos, gqos) */ { return connect(a); }

/* ------------------------------------------------------------ send */

/* The body of send and sendto: buf/len are checked user memory. */
static u64 do_send(SockEnt *e, u64 buf, u32 len, u32 ip, u16 port)
{
    u32 serial = e->serial, done = 0;
    u8 dummy = 0;
    i64 r;
    {
        u32 dip = ip ? ip : e->peer_ip;
        u16 dport = port ? port : e->peer_port;

        if (dip) {
            u32 blk = sock_check_outbound(dip, dport);
            if (blk) {
                return fail(blk);
            }
        }
    }

    if (e->type == NS_UDP) {
        if (len > STAGE) {
            return fail(WSAEMSGSIZE);
        }

        if (len && !w32_uok(buf, len, 0)) {
            return fail(WSAEFAULT);
        }

        r = ns_send(e->id, len ? (const void *)buf : &dummy, len, ip, port);
        return r < 0 ? fail((u32)wsa_err((int)r)) : (u64)r;
    }

    if (!len) {
        r = ns_send(e->id, &dummy, 0, 0, 0);
        return r < 0 ? fail((u32)wsa_err((int)r)) : 0;
    }

    {
        u64 end = deadline(e->sndtimeo);
        while (done < len) {
            u32 n = ns_send_space(e->id), want = len - done;
            if (n) {
                if (n > want) {
                    n = want;
                }

                if (n > SEND_CHUNK) {
                    n = SEND_CHUNK;
                }

                if (!w32_uok(buf + done, n, 0)) {
                    return done ? done : fail(WSAEFAULT);
                }

                r = ns_send(e->id, (const void *)(buf + done), n, 0, 0);
                if (r < 0) {
                    return done ? done : fail((u32)wsa_err((int)r));
                }

                done += (u32)r;
                continue;
            }

            /* No room: an error, or wait. ns_send says which (with room 0 it queues nothing). */
            r = ns_send(e->id, &dummy, 1, 0, 0);
            if (r != NE_WOULDBLOCK) {
                return done ? done : fail((u32)wsa_err(r < 0 ? (int)r : NE_NOBUFS));
            }

            if (e->nonblock) {
                if (done) {
                    return done;
                }

                es_arm(e, FD_WRITE);
                return fail(WSAEWOULDBLOCK);
            }

            {
                int w = sk_wait(e, serial, NP_WRITE | NP_RESET, end);
                if (w < 0) {
                    return fail(WSAECONNABORTED);
                }

                if (!w) {
                    return fail(WSAETIMEDOUT);
                }
            }
        }
    }
    return done;
}

u64 send(u64 *a) /* (s, buf, len, flags) */
{
    SockEnt *e = sk(a[0]);
    i32 len = (i32)a[2];

    if (!e) {
        return SOCKET_ERROR;
    }

    if (len < 0 || (len && !w32_uok(a[1], (u64)len, 0))) {
        return fail(WSAEFAULT);
    }

    if ((u32)a[3] & MSG_OOB) {
        return fail(WSAEOPNOTSUPP);
    }

    return do_send(e, a[1], (u32)len, 0, 0);
}

u64 sendto(u64 *a) /* (s, buf, len, flags, to, tolen) */
{
    SockEnt *e = sk(a[0]);
    i32 len = (i32)a[2];
    u32 ip = 0;
    u16 port = 0;
    int r;

    if (!e) {
        return SOCKET_ERROR;
    }

    if (len < 0 || (len && !w32_uok(a[1], (u64)len, 0))) {
        return fail(WSAEFAULT);
    }

    if ((u32)a[3] & MSG_OOB) {
        return fail(WSAEOPNOTSUPP);
    }

    if (e->type == NS_UDP && a[4]) {
        if ((r = sa_in(a[4], (i32)a[5], &ip, &port)) != 0) {
            return fail((u32)r);
        }

        if (!ip || !port) {
            return fail(WSAEADDRNOTAVAIL);
        }

        {
            u32 blk = sock_check_outbound(ip, port);
            if (blk) {
                return fail(blk);
            }
        }
    }

    return do_send(e, a[1], (u32)len, ip, port);
}

static int wsa_ov_complete(u64 ov, u64 ov_ev, u32 bytes)
{
    if (!ov) {
        return 0;
    }

    if (!w32_uok(ov, sizeof(WsaOverlapped), 1)) {
        return WSAEFAULT;
    }

    *(u64 *)(ov + 0) = 0;          /* Internal: STATUS_SUCCESS */
    *(u64 *)(ov + 8) = (u64)bytes; /* InternalHigh: bytes transferred */

    if (ov_ev) {
        sync_event_set(g_proc, ov_ev & ~1ull);
    }

    return 0;
}

/* Synchronous scatter/gather send (WSASend / WSASendTo). */
static u64 wsa_send(u64 s, u64 lpbufs, u32 cnt, u64 lpsent, u32 flags, u64 lpto, i32 tolen, u64 ov,
                    u64 comp)
{
    SockEnt *e = sk(s);
    WSABuf bufs[MAX_WSABUFS];
    u64 ov_ev = 0, total_want = 0;
    u32 ip = 0, total = 0, serial;
    u16 port = 0;
    int r;

    if (!e) {
        return SOCKET_ERROR;
    }

    if (comp) {
        return fail(WSAEOPNOTSUPP);
    }

    if (flags & MSG_OOB) {
        return fail(WSAEOPNOTSUPP);
    }

    if (ov) {
        if (!w32_uok(ov, sizeof(WsaOverlapped), 1)) {
            return fail(WSAEFAULT);
        }

        ov_ev = *(const u64 *)(ov + 24);
    }

    if (lpsent && !w32_uok(lpsent, 4, 1)) {
        return fail(WSAEFAULT);
    }

    if (!ov && !lpsent) {
        return fail(WSAEFAULT);
    }

    if (cnt > MAX_WSABUFS) {
        return fail(WSAENOBUFS);
    }

    if (cnt) {
        if (!lpbufs || !w32_uok(lpbufs, (u64)cnt * sizeof(WSABuf), 0)) {
            return fail(WSAEFAULT);
        }

        memcpy(bufs, (const void *)lpbufs, (usize)cnt * sizeof(WSABuf));
        for (u32 i = 0; i < cnt; i++) {
            if (bufs[i].len && (!bufs[i].buf || !w32_uok(bufs[i].buf, bufs[i].len, 0))) {
                return fail(WSAEFAULT);
            }

            total_want += bufs[i].len;

            if (total_want > 0x7FFFFFFFull) {
                return fail(WSAEINVAL);
            }
        }
    }

    if (e->type == NS_UDP && lpto) {
        if ((r = sa_in(lpto, tolen, &ip, &port)) != 0) {
            return fail((u32)r);
        }

        if (!ip || !port) {
            return fail(WSAEADDRNOTAVAIL);
        }

        {
            u32 blk = sock_check_outbound(ip, port);
            if (blk) {
                return fail(blk);
            }
        }
    } else if (e->peer_ip) {
        u32 blk = sock_check_outbound(e->peer_ip, e->peer_port);
        if (blk) {
            return fail(blk);
        }
    }

    if (e->type == NS_UDP) {
        i64 sr;

        if (total_want > STAGE) {
            return fail(WSAEMSGSIZE);
        }

        for (u32 i = 0; i < cnt; i++) {
            if (bufs[i].len) {
                memcpy(s_stage + total, (const void *)bufs[i].buf, bufs[i].len);
                total += bufs[i].len;
            }
        }

        sr = ns_send(e->id, s_stage, total, ip, port);
        if (sr < 0) {
            return fail((u32)wsa_err((int)sr));
        }

        total = (u32)sr;
    } else if (!total_want) {
        if (do_send(e, 0, 0, 0, 0) == SOCKET_ERROR) {
            return SOCKET_ERROR;
        }
    } else {
        serial = e->serial;
        for (u32 i = 0; i < cnt; i++) {
            u64 sr;

            if (!bufs[i].len) {
                continue;
            }

            if (!e->used || e->serial != serial) {
                if (total) {
                    break;
                }

                return fail(WSAECONNABORTED);
            }

            sr = do_send(e, bufs[i].buf, bufs[i].len, 0, 0);
            if (sr == SOCKET_ERROR) {
                if (total) {
                    break;
                }

                return SOCKET_ERROR;
            }

            total += (u32)sr;

            if ((u32)sr < bufs[i].len) {
                break;
            }
        }
    }

    if (lpsent) {
        if (!w32_uok(lpsent, 4, 1)) {
            return fail(WSAEFAULT);
        }

        *(u32 *)lpsent = total;
    }

    if ((r = wsa_ov_complete(ov, ov_ev, total)) != 0) {
        return fail((u32)r);
    }

    return 0;
}

u64 WSASend(u64 *a) /* (s, bufs, cnt, &sent, flags, ov, comp) */
{
    return wsa_send(a[0], a[1], (u32)a[2], a[3], (u32)a[4], 0, 0, a[5], a[6]);
}

u64 WSASendTo(u64 *a) /* (s, bufs, cnt, &sent, flags, to, tolen, ov, comp) */
{
    return wsa_send(a[0], a[1], (u32)a[2], a[3], (u32)a[4], a[5], (i32)a[6], a[7], a[8]);
}

u64 WSASendMsg(u64 *a) /* (s, lpMsg, dwFlags, &sent, ov, comp) */
{
    SockEnt *e = sk(a[0]);
    WsaMsg64 msg;

    if (!e) {
        return SOCKET_ERROR;
    }

    if (IS_WOW64 || e->type != NS_UDP) {
        return fail(WSAEOPNOTSUPP);
    }

    if (!a[1] || !w32_uok(a[1], sizeof msg, 0)) {
        return fail(WSAEFAULT);
    }

    memcpy(&msg, (const void *)a[1], sizeof msg);

    if (msg.ctrl_len) {
        if (msg.ctrl_len < sizeof(WsaCmsgHdr64) || msg.ctrl_len > 1024u) {
            return fail(WSAEINVAL);
        }

        if (!msg.ctrl_buf || !w32_uok(msg.ctrl_buf, msg.ctrl_len, 0)) {
            return fail(WSAEFAULT);
        }

        u32 off = 0;
        while (off + sizeof(WsaCmsgHdr64) <= msg.ctrl_len) {
            WsaCmsgHdr64 ch;
            memcpy(&ch, (const void *)(msg.ctrl_buf + off), sizeof ch);

            if (ch.cmsg_len < sizeof ch || ch.cmsg_len > msg.ctrl_len - off) {
                return fail(WSAEINVAL);
            }

            if (ch.cmsg_level == IPPROTO_UDP_ && ch.cmsg_type == UDP_SEND_MSG_SIZE) {
                return fail(WSAEINVAL); /* UDP GSO segmentation unsupported */
            }

            u64 next = (u64)off + ((ch.cmsg_len + 7ull) & ~7ull);
            if (next <= off || next > msg.ctrl_len) {
                break;
            }

            off = (u32)next;
        }
    }

    return wsa_send(a[0], msg.lpBuffers, msg.dwBufferCount, a[3], (u32)a[2], msg.name, msg.namelen,
                    a[4], a[5]);
}

/* ------------------------------------------------------------ recv */

/* The body of recv and recvfrom. from/fromlen as recvfrom's (0 for recv). */
static u64 do_recv(SockEnt *e, u64 buf, i32 len, u32 flags, u64 from, u64 fromlen)
{
    u32 serial = e->serial, ip = 0, full = 0, n;
    u16 port = 0;
    u64 end = deadline(e->rcvtimeo);
    u8 dummy = 0;
    int nsfl = (flags & MSG_PEEK) ? NS_PEEK : 0;
    i64 r;

    if (len < 0) {
        return fail(WSAEFAULT);
    }

    if (flags & ~(u32)MSG_PEEK) {
        return fail(WSAEOPNOTSUPP); /* MSG_OOB, MSG_WAITALL: not implemented */
    }

    if (from && (!fromlen || !w32_uok(fromlen, 4, 1) || *(i32 *)fromlen < SIN_SIZE)) {
        return fail(WSAEFAULT);
    }

    for (;;) {
        if (e->type == NS_TCP) {
            u32 avail = ns_nread(e->id);
            if (avail) {
                n = (u32)len < avail ? (u32)len : avail;
                if (n > SEND_CHUNK) {
                    n = SEND_CHUNK;
                }

                if (n && !w32_uok(buf, (u64)n, 1)) {
                    return fail(WSAEFAULT);
                }

                r = ns_recv(e->id, n ? (void *)buf : &dummy, n, nsfl, &ip, &port, &full);
            } else {
                r = ns_recv(e->id, &dummy, 0, nsfl, &ip, &port, &full);
            }
        } else {
            if (ns_poll(e->id) & NP_DATA) {
                n = (u32)len < STAGE ? (u32)len : STAGE;
                if (n && !w32_uok(buf, (u64)n, 1)) {
                    return fail(WSAEFAULT);
                }

                r = ns_recv(e->id, n ? (void *)buf : &dummy, n, nsfl, &ip, &port, &full);
            } else {
                r = ns_recv(e->id, &dummy, 0, nsfl, &ip, &port, &full);
            }
        }

        if (r >= 0) {
            break;
        }

        if (r != NE_WOULDBLOCK) {
            es_arm(e, FD_READ);
            return fail((u32)wsa_err((int)r));
        }

        es_arm(e, FD_READ);

        if (e->nonblock) {
            return fail(WSAEWOULDBLOCK);
        }

        {
            int w = sk_wait(e, serial, NP_READ, end);
            if (w < 0) {
                return fail(WSAECONNABORTED);
            }

            if (!w) {
                return fail(WSAETIMEDOUT);
            }
        }
    }
    es_arm(e, FD_READ);

    if (e->type == NS_UDP) {
        int er = sa_out(from, fromlen, ip, port);
        if (er) {
            return fail((u32)er);
        }

        if (full > (u32)r) {
            return fail(WSAEMSGSIZE); /* the buffer holds the first bytes, the rest is gone */
        }
    }

    return (u64)r;
}

u64 recv(u64 *a) /* (s, buf, len, flags) */
{
    SockEnt *e = sk(a[0]);
    i32 len = (i32)a[2];

    if (!e) {
        return SOCKET_ERROR;
    }

    if (len < 0 || (len && !w32_uok(a[1], (u64)len, 1))) {
        return fail(WSAEFAULT);
    }

    return do_recv(e, a[1], len, (u32)a[3], 0, 0);
}

u64 recvfrom(u64 *a) /* (s, buf, len, flags, from, fromlen) */
{
    SockEnt *e = sk(a[0]);
    i32 len = (i32)a[2];

    if (!e) {
        return SOCKET_ERROR;
    }

    if (len < 0 || (len && !w32_uok(a[1], (u64)len, 1))) {
        return fail(WSAEFAULT);
    }

    return do_recv(e, a[1], len, (u32)a[3], a[4], a[5]);
}

/* Synchronous scatter/gather receive (WSARecv / WSARecvFrom / WSARecvMsg). */
static u64 wsa_recv(u64 s, u64 lpbufs, u32 cnt, u64 lprecvd, u64 lpflags, u64 from, u64 fromlen,
                    u64 ov, u64 comp, int is_recvmsg)
{
    SockEnt *e = sk(s);
    WSABuf bufs[MAX_WSABUFS];
    u64 ov_ev = 0, total_cap = 0, end;
    u32 flags, serial, ip = 0, full = 0, want, rem, off;
    u16 port = 0;
    i64 r;
    int er;

    if (!e) {
        return SOCKET_ERROR;
    }

    if (comp) {
        return fail(WSAEOPNOTSUPP);
    }

    if (!lpflags || !w32_uok(lpflags, 4, 1)) {
        return fail(WSAEFAULT);
    }

    flags = *(const u32 *)lpflags;
    if (flags & ~(u32)MSG_PEEK) {
        return fail(WSAEOPNOTSUPP);
    }

    if (ov) {
        if (!w32_uok(ov, sizeof(WsaOverlapped), 1)) {
            return fail(WSAEFAULT);
        }

        ov_ev = *(const u64 *)(ov + 24);
    }

    if (lprecvd && !w32_uok(lprecvd, 4, 1)) {
        return fail(WSAEFAULT);
    }

    if (!ov && !lprecvd) {
        return fail(WSAEFAULT);
    }

    if (from && (!fromlen || !w32_uok(fromlen, 4, 1) || *(const i32 *)fromlen < SIN_SIZE)) {
        return fail(WSAEFAULT);
    }

    if (cnt > MAX_WSABUFS) {
        return fail(WSAENOBUFS);
    }

    if (cnt) {
        if (!lpbufs || !w32_uok(lpbufs, (u64)cnt * sizeof(WSABuf), 0)) {
            return fail(WSAEFAULT);
        }

        memcpy(bufs, (const void *)lpbufs, (usize)cnt * sizeof(WSABuf));
        for (u32 i = 0; i < cnt; i++) {
            if (bufs[i].len && (!bufs[i].buf || !w32_uok(bufs[i].buf, bufs[i].len, 1))) {
                return fail(WSAEFAULT);
            }

            total_cap += bufs[i].len;

            if (total_cap > 0x7FFFFFFFull) {
                return fail(WSAEINVAL);
            }
        }
    }

    serial = e->serial;
    end = deadline(e->rcvtimeo);
    want = total_cap < STAGE ? (u32)total_cap : STAGE;
    for (;;) {
        r = ns_recv(e->id, s_stage, want, (flags & MSG_PEEK) ? NS_PEEK : 0, &ip, &port, &full);
        if (r >= 0) {
            break;
        }

        if (r != NE_WOULDBLOCK) {
            es_arm(e, FD_READ);
            return fail((u32)wsa_err((int)r));
        }

        es_arm(e, FD_READ);

        if (ov && (e->nonblock || ov_ev) && cnt <= MAX_OV_WSABUFS && !e->pend_rd.active) {
            *(u64 *)(ov + 0) = STATUS_PENDING;
            *(u64 *)(ov + 8) = 0;

            if (ov_ev) {
                u64 rb[1] = {ov_ev & ~1ull};
                ResetEvent(rb);
            }

            e->pend_rd.active = 1;
            e->pend_rd.cnt = (u8)cnt;
            e->pend_rd.is_recvmsg = (u8)is_recvmsg;
            e->pend_rd.flags = flags;
            e->pend_rd.want = want;
            e->pend_rd.ov_va = ov;
            e->pend_rd.ov_ev = ov_ev;
            e->pend_rd.from_va = from;
            e->pend_rd.fromlen_va = fromlen;
            e->pend_rd.msg_flags_va = is_recvmsg ? lpflags : 0;
            for (u32 i = 0; i < cnt; i++) {
                e->pend_rd.bufs[i] = bufs[i];
            }

            if (ov_ev && (ns_poll(e->id) & NP_READ)) {
                sync_event_set(g_proc, ov_ev & ~1ull);
            }

            return fail(WSA_IO_PENDING);
        }

        if (e->nonblock) {
            return fail(WSAEWOULDBLOCK);
        }

        {
            int w = sk_wait(e, serial, NP_READ, end);
            if (w < 0) {
                return fail(WSAECONNABORTED);
            }

            if (!w) {
                return fail(WSAETIMEDOUT);
            }
        }
    }
    /* User memory may have changed while we waited. */
    rem = (u32)r;
    for (u32 i = 0; i < cnt && rem; i++) {
        u32 chunk = bufs[i].len < rem ? bufs[i].len : rem;
        if (chunk && !w32_uok(bufs[i].buf, chunk, 1)) {
            return fail(WSAEFAULT);
        }

        rem -= chunk;
    }
    rem = (u32)r;
    off = 0;
    for (u32 i = 0; i < cnt && rem; i++) {
        u32 chunk = bufs[i].len < rem ? bufs[i].len : rem;
        if (chunk) {
            memcpy((void *)bufs[i].buf, s_stage + off, chunk);
        }

        off += chunk;
        rem -= chunk;
    }
    es_arm(e, FD_READ);

    if (e->type == NS_UDP && (er = sa_out(from, fromlen, ip, port)) != 0) {
        return fail((u32)er);
    }

    if (!w32_uok(lpflags, 4, 1)) {
        return fail(WSAEFAULT);
    }

    *(u32 *)lpflags =
        (e->type == NS_UDP && full > (u32)r) ? (is_recvmsg ? MSG_TRUNC : MSG_PARTIAL) : 0;

    if (lprecvd) {
        if (!w32_uok(lprecvd, 4, 1)) {
            return fail(WSAEFAULT);
        }

        *(u32 *)lprecvd = (u32)r;
    }

    if (e->type == NS_UDP && full > (u32)r) {
        return fail(WSAEMSGSIZE);
    }

    if ((er = wsa_ov_complete(ov, ov_ev, (u32)r)) != 0) {
        return fail((u32)er);
    }

    return 0;
}

u64 WSARecv(u64 *a) /* (s, bufs, cnt, &recvd, &flags, ov, comp) */
{
    return wsa_recv(a[0], a[1], (u32)a[2], a[3], a[4], 0, 0, a[5], a[6], 0);
}

u64 WSARecvFrom(u64 *a) /* (s, bufs, cnt, &recvd, &flags, from, fromlen, ov, comp) */
{
    return wsa_recv(a[0], a[1], (u32)a[2], a[3], a[4], a[5], a[6], a[7], a[8], 0);
}

u64 WSARecvMsg(u64 *a) /* (s, lpMsg, &recvd, ov, comp) */
{
    SockEnt *e = sk(a[0]);
    WsaMsg64 msg;

    if (!e) {
        return SOCKET_ERROR;
    }

    if (IS_WOW64 || e->type != NS_UDP) {
        return fail(WSAEOPNOTSUPP);
    }

    if (!a[1] || !w32_uok(a[1], sizeof msg, 1)) {
        return fail(WSAEFAULT);
    }

    memcpy(&msg, (const void *)a[1], sizeof msg);
    /* No ancillary control headers are emitted; zero Control.len per Winsock spec. */
    *(u32 *)(a[1] + 32) = 0;
    return wsa_recv(a[0], msg.lpBuffers, msg.dwBufferCount, a[2], a[1] + WIN_OFF(WsaMsg64, dwFlags),
                    msg.name, msg.name ? (a[1] + WIN_OFF(WsaMsg64, namelen)) : 0, a[3], a[4], 1);
}

u64 shutdown(u64 *a) /* (s, how) */
{
    SockEnt *e = sk(a[0]);
    int r;

    if (!e) {
        return SOCKET_ERROR;
    }

    if ((u32)a[1] > SD_BOTH) {
        return fail(WSAEINVAL);
    }

    if ((r = ns_shutdown(e->id, (int)(u32)a[1])) < 0) {
        return fail((u32)wsa_err(r));
    }

    return 0;
}

/* ------------------------------------------------------------ select, WSAPoll */

/* What select and WSAPoll see of a socket. */
static int can_read(const SockEnt *e, u32 m) { return (m & (NP_READ | NP_ACCEPT)) != 0; }
static int can_write(const SockEnt *e, u32 m)
{
    return (m & NP_WRITE) && (e->type == NS_UDP || ((m & NP_CONNECTED) && !(m & NP_CONNFAIL)));
}
static int conn_failed(const SockEnt *e, u32 m) { return e->type == NS_TCP && (m & NP_CONNFAIL); }

typedef struct SelSet {
    u64 ptr;
    u32 n;
    u16 idx[MAX_SELECT];
    u16 ser[MAX_SELECT];
} SelSet;

/* Copy an fd_set (u32 count, then SOCKETs at offset 8) into the kernel. */
static int sel_in(SockProc *sp, u64 p, SelSet *s)
{
    s->ptr = p;
    s->n = 0;

    if (!p) {
        return 0;
    }

    if (!w32_uok(p, 4, 1)) {
        return WSAEFAULT;
    }

    s->n = *(const u32 *)p;
    if (s->n > MAX_SELECT) {
        return WSAEINVAL;
    }

    u64 esz = IS_WOW64 ? 4ull : 8ull;
    if (!w32_uok(p, esz + esz * s->n, 1)) {
        return WSAEFAULT;
    }

    for (u32 i = 0; i < s->n; i++) {
        u64 h = IS_WOW64 ? (u64)((const u32 *)(p + 4))[i] : ((const u64 *)(p + 8))[i];

        u64 k = (h - SOCK_HANDLE0) / 4;
        if (h < SOCK_HANDLE0 || (h & 3) || k >= MAX_PROC_SOCKETS || !sp->s[k].used) {
            return WSAENOTSOCK;
        }

        s->idx[i] = (u16)k;
        s->ser[i] = (u16)sp->s[k].serial;
    }
    return 0;
}

/* Count the ready sockets of a set (what = 0 read, 1 write, 2 except);
   with out set, write the set back holding only them. */
static int sel_scan(SockProc *sp, SelSet *s, int what, int out, int *closed)
{
    u32 k = 0;
    for (u32 i = 0; i < s->n; i++) {
        SockEnt *e = &sp->s[s->idx[i]];
        u32 m;
        int ready;

        if (!e->used || (u16)e->serial != s->ser[i]) {
            *closed = 1;
            continue;
        }

        m = ns_poll(e->id);

        ready = what == 0 ? can_read(e, m) : what == 1 ? can_write(e, m) : conn_failed(e, m);
        if (!ready) {
            continue;
        }

        if (out) {
            if (IS_WOW64) {
                ((u32 *)(s->ptr + 4))[k] = (u32)handle_of(e);
            } else {
                ((u64 *)(s->ptr + 8))[k] = handle_of(e);
            }
        }

        k++;
    }

    if (out) {
        *(u32 *)s->ptr = k;
    }

    return (int)k;
}

u64 select(u64 *a) /* (nfds, read, write, except, timeval) */
{
    SockProc *sp = sp_cur();
    SelSet *set[3];
    SelSet sr, sw, sx;
    u64 end = NEVER_T;
    int r;

    if (!sp || !sp->started) {
        return fail(WSANOTINITIALISED);
    }

    set[0] = &sr;
    set[1] = &sw;
    set[2] = &sx;
    for (int i = 0; i < 3; i++) {
        if ((r = sel_in(sp, a[1 + i], set[i])) != 0) {
            return fail((u32)r);
        }
    }

    if (!sr.n && !sw.n && !sx.n) {
        return fail(WSAEINVAL);
    }

    if (a[4]) {
        i32 tv[2];

        if (!w32_uok(a[4], 8, 0)) {
            return fail(WSAEFAULT);
        }

        memcpy(tv, (const void *)a[4], 8);

        if (tv[0] < 0 || tv[1] < 0) {
            return fail(WSAEINVAL);
        }

        end = time_us() + (u64)tv[0] * 1000000ull + (u64)tv[1];
    }

    for (;;) {
        int n = 0, closed = 0, slot;
        u64 ticks = 0;
        for (int i = 0; i < 3; i++) {
            n += sel_scan(sp, set[i], i, 0, &closed);
        }

        if (closed) {
            return fail(WSAENOTSOCK);
        }

        if (n || !rem_ticks(end, &ticks)) {
            u64 esz = IS_WOW64 ? 4ull : 8ull;
            for (int i = 0; i < 3; i++) {
                if (set[i]->ptr && !w32_uok(set[i]->ptr, esz + esz * set[i]->n, 1)) {
                    return fail(WSAEFAULT);
                }
            }
            n = 0;
            for (int i = 0; i < 3; i++) {
                if (set[i]->ptr) {
                    n += sel_scan(sp, set[i], i, 1, &closed);
                }
            }
            return (u64)n;
        }

        slot = g_thread->slot;
        if (slot >= 0 && slot < MAX_PROC_THREADS) {
            PollWait *pw = &sp->pw[slot];
            memset(pw->bits, 0, sizeof pw->bits);
            for (int i = 0; i < 3; i++) {
                for (u32 j = 0; j < set[i]->n; j++) {
                    u32 k = set[i]->idx[j];
                    pw->bits[k >> 6] |= 1ull << (k & 63);
                }
            }

            if (!pw->active) {
                pw->active = 1;
                sp->nwait++;
            }

            sched_block(pw, ticks);

            if (pw->active) {
                pw->active = 0;
                sp->nwait--;
            }
        } else {
            sched_block(&sp->wchan, ticks);
        }
    }
}

u64 __WSAFDIsSet(u64 *a) /* (s, fd_set *) */
{
    u32 n;

    if (!a[1] || !w32_uok(a[1], 4, 0)) {
        return 0;
    }

    n = *(const u32 *)a[1];

    u64 esz = IS_WOW64 ? 4ull : 8ull;
    if (n > 4096 || !w32_uok(a[1], esz + esz * n, 0)) {
        return 0;
    }

    for (u32 i = 0; i < n; i++) {
        u64 v = IS_WOW64 ? (u64)((const u32 *)(a[1] + 4))[i] : ((const u64 *)(a[1] + 8))[i];
        if (v == a[0]) {
            return 1;
        }
    }
    return 0;
}

/* WSAPOLLFD: SOCKET fd; SHORT events; SHORT revents (16 bytes). */
u64 WSAPoll(u64 *a) /* (fds, n, timeout ms) */
{
    SockProc *sp = sp_cur();
    u32 n = (u32)a[1];
    i32 tmo = (i32)a[2];
    u64 end = tmo < 0 ? NEVER_T : (tmo == 0 ? time_us() : time_us() + (u64)tmo * 1000ull);
    u16 idx[MAX_SELECT], ser[MAX_SELECT], ev[MAX_SELECT];
    u8 bad[MAX_SELECT];

    if (!sp || !sp->started) {
        return fail(WSANOTINITIALISED);
    }

    if (!n || n > MAX_SELECT) {
        return fail(WSAEINVAL);
    }

    if (!w32_uok(a[0], sizeof(WinWsaPollFd) * n, 1)) {
        return fail(WSAEFAULT);
    }

    for (u32 i = 0; i < n; i++) {
        u64 h = *(const u64 *)(a[0] + sizeof(WinWsaPollFd) * i), k = (h - SOCK_HANDLE0) / 4;
        ev[i] = *(const u16 *)(a[0] + sizeof(WinWsaPollFd) * i + 8);
        bad[i] = (i64)h < 0
                     ? 2
                     : (h < SOCK_HANDLE0 || (h & 3) || k >= MAX_PROC_SOCKETS || !sp->s[k].used);
        idx[i] = bad[i] ? 0 : (u16)k;
        ser[i] = bad[i] ? 0 : (u16)sp->s[k].serial;
    }
    for (;;) {
        u16 rev[MAX_SELECT];
        int cnt = 0, nval = 0;
        for (u32 i = 0; i < n; i++) {
            SockEnt *e = &sp->s[idx[i]];
            u32 m;
            rev[i] = 0;

            if (bad[i] == 2) {
                continue; /* negative fd: ignored */
            }

            if (bad[i] || !e->used || (u16)e->serial != ser[i]) {
                rev[i] = POLLNVAL;
                nval = 1;
            } else {
                m = ns_poll(e->id);
                if ((ev[i] & (POLLRDNORM | POLLRDBAND)) && can_read(e, m)) {
                    rev[i] |= POLLRDNORM & ev[i];
                }

                if ((ev[i] & POLLWRNORM) && can_write(e, m)) {
                    rev[i] |= POLLWRNORM;
                }

                if (e->type == NS_TCP && (m & (NP_EOF | NP_RESET))) {
                    rev[i] |= POLLHUP;
                }

                if (conn_failed(e, m) || (m & NP_RESET)) {
                    rev[i] |= POLLERR;
                }
            }

            cnt += rev[i] != 0;
        }

        u64 ticks = 0;
        if (cnt || !rem_ticks(end, &ticks)) {
            if (!w32_uok(a[0], sizeof(WinWsaPollFd) * n, 1)) {
                return fail(WSAEFAULT);
            }

            for (u32 i = 0; i < n; i++) {
                *(u16 *)(a[0] + sizeof(WinWsaPollFd) * i + 10) = rev[i];
            }

            if (nval) {
                return fail(WSAENOTSOCK); /* as measured on Windows: -1, revents POLLNVAL */
            }

            return (u64)cnt;
        }

        {
            int slot = g_thread->slot;
            if (slot >= 0 && slot < MAX_PROC_THREADS) {
                PollWait *pw = &sp->pw[slot];
                memset(pw->bits, 0, sizeof pw->bits);
                for (u32 i = 0; i < n; i++) {
                    if (bad[i]) {
                        continue;
                    }

                    u32 k = idx[i];
                    pw->bits[k >> 6] |= 1ull << (k & 63);
                }

                if (!pw->active) {
                    pw->active = 1;
                    sp->nwait++;
                }

                sched_block(pw, ticks);

                if (pw->active) {
                    pw->active = 0;
                    sp->nwait--;
                }
            } else {
                sched_block(&sp->wchan, ticks);
            }
        }
    }
}

/* ------------------------------------------------------------ ioctl, options */

static int keepalive_vals(SockEnt *e, u32 on, u32 time_ms, u32 intvl_ms)
{
    ns_setopt(e->id, NO_KA_TIME, time_ms);
    ns_setopt(e->id, NO_KA_INTVL, intvl_ms);
    return ns_setopt(e->id, NO_KEEPALIVE, on != 0);
}

u64 ioctlsocket(u64 *a) /* (s, cmd, u_long *argp) */
{
    SockEnt *e = sk(a[0]);
    u32 cmd = (u32)a[1];

    if (!e) {
        return SOCKET_ERROR;
    }

    if (!a[2] || !w32_uok(a[2], 4, 1)) {
        return fail(WSAEFAULT);
    }

    switch (cmd) {
    case FIONBIO: {
        u32 v = *(const u32 *)a[2];
        if (!v && e->es_on) {
            return fail(WSAEINVAL); /* WSAEventSelect keeps it non-blocking */
        }

        e->nonblock = v != 0;
        return 0;
    }
    case FIONREAD: *(u32 *)a[2] = ns_nread(e->id); return 0;
    case SIOCATMARK: *(u32 *)a[2] = 1; return 0; /* no urgent data, ever */
    }
    return fail(WSAEINVAL);
}

/* WSAIoctl(s, code, in, inlen, out, outlen, &returned, overlapped, completion) */
u64 WSAIoctl(u64 *a)
{
    SockEnt *e = sk(a[0]);
    u32 code = (u32)a[1], inlen = (u32)a[3], outlen = (u32)a[5];
    u32 v[3], ret = 0;

    if (!e) {
        return SOCKET_ERROR;
    }

    if (a[7] || a[8]) {
        return fail(WSAEOPNOTSUPP); /* overlapped I/O is not implemented */
    }

    if (a[6] && !w32_uok(a[6], 4, 1)) {
        return fail(WSAEFAULT);
    }

    switch (code) {
    case FIONBIO:
        if (inlen < 4 || !w32_uok(a[2], 4, 0)) {
            return fail(WSAEFAULT);
        }

        v[0] = *(const u32 *)a[2];
        if (!v[0] && e->es_on) {
            return fail(WSAEINVAL);
        }

        e->nonblock = v[0] != 0;
        break;
    case FIONREAD:
    case SIOCATMARK:
    case SIO_IDEAL_SEND_BACKLOG_QUERY:
        if (outlen < 4 || !w32_uok(a[4], 4, 1)) {
            return fail(WSAEFAULT);
        }

        if (code == SIO_IDEAL_SEND_BACKLOG_QUERY) {
            if (e->type != NS_TCP) {
                return fail(WSAEOPNOTSUPP);
            }

            ns_getopt(e->id, NO_SNDBUF, &v[0]);
        } else {
            v[0] = code == FIONREAD ? ns_nread(e->id) : 1;
        }

        *(u32 *)a[4] = v[0];
        ret = 4;
        break;
    case SIO_KEEPALIVE_VALS:
        if (inlen < (u32)sizeof(WinTcpKeepalive) || !w32_uok(a[2], sizeof(WinTcpKeepalive), 0)) {
            return fail(WSAEFAULT);
        }

        memcpy(v, (const void *)a[2], sizeof(WinTcpKeepalive));
        keepalive_vals(e, v[0], v[1], v[2]);
        break;
    case SIO_UDP_CONNRESET:
    case SIO_UDP_NETRESET:
        if (inlen < 4 || !w32_uok(a[2], 4, 0)) {
            return fail(WSAEFAULT);
        }

        break;
    case SIO_GET_EXT_FN_PTR: {
        /* WSAID_WSARECVMSG = {f689d7c8-6f1f-436b-8a53-e54fe351c322}
           WSAID_WSASENDMSG = {a441e712-754f-43ca-84a7-0dee44cf606d} */
        u32 g[4];
        u64 fn = 0;

        if (inlen < 16 || !a[2] || !w32_uok(a[2], 16, 0)) {
            return fail(WSAEFAULT);
        }

        if (IS_WOW64 || e->type != NS_UDP) {
            return fail(WSAEOPNOTSUPP);
        }

        if (outlen < 8 || !a[4] || !w32_uok(a[4], 8, 1)) {
            return fail(WSAEFAULT);
        }

        memcpy(g, (const void *)a[2], 16);

        if (g[0] == 0xf689d7c8u && g[1] == 0x436b6f1fu && g[2] == 0x4fe5538au &&
            g[3] == 0x22c351e3u) {
            fn = builtin_fn(-1, "WSARecvMsg");
        } else if (g[0] == 0xa441e712u && g[1] == 0x43ca754fu && g[2] == 0xee0da784u &&
                   g[3] == 0x6d60cf44u) {
            fn = builtin_fn(-1, "WSASendMsg");
        }

        if (!fn) {
            return fail(WSAEOPNOTSUPP);
        }

        *(u64 *)a[4] = fn;
        ret = 8;
        break;
    }
    default: return fail(WSAEINVAL);
    }

    if (a[6]) {
        *(u32 *)a[6] = ret;
    }

    return 0;
}

/* Option value from the user: BOOL options accept 1 to 4 bytes, the
   others need 4. -1 if optlen is too small. */
static i64 opt_val(u64 p, i32 len, int boolean)
{
    u32 v = 0;

    if (len < (boolean ? 1 : 4) || !p || !w32_uok(p, (u64)(len < 4 ? len : 4), 0)) {
        return -1;
    }

    memcpy(&v, (const void *)p, (usize)(len < 4 ? len : 4));

    if (boolean && len < 4) {
        v &= len == 1 ? 0xFF : 0xFFFF;
    }

    return v;
}

u64 setsockopt(u64 *a) /* (s, level, name, val, len) */
{
    SockEnt *e = sk(a[0]);
    i32 level = (i32)a[1], len = (i32)a[4];
    u32 opt = (u32)a[2];
    i64 v;

    if (!e) {
        return SOCKET_ERROR;
    }

    if (level == SOL_SOCKET) {
        switch (opt) {
        case SO_REUSEADDR:
        case SO_KEEPALIVE:
        case SO_BROADCAST:
        case SO_DONTLINGER:
            if ((v = opt_val(a[3], len, 1)) < 0) {
                return fail(WSAEFAULT);
            }

            if (opt == SO_DONTLINGER) {
                e->linger_on = !v;
            } else {
                ns_setopt(e->id,
                          opt == SO_REUSEADDR   ? NO_REUSEADDR
                          : opt == SO_KEEPALIVE ? NO_KEEPALIVE
                                                : NO_BROADCAST,
                          v != 0);
            }

            return 0;
        case SO_LINGER:
            if (len < 4 || !w32_uok(a[3], 4, 0)) {
                return fail(WSAEFAULT);
            }

            {
                u16 l[2];
                memcpy(l, (const void *)a[3], 4);
                e->linger_on = l[0] != 0;
                e->linger_s = l[1];
            }
            return 0;
        case SO_SNDBUF:
        case SO_RCVBUF:
            if ((v = opt_val(a[3], len, 0)) < 0) {
                return fail(WSAEFAULT);
            }

            ns_setopt(e->id, opt == SO_SNDBUF ? NO_SNDBUF : NO_RCVBUF, (u32)v);
            return 0;
        case SO_SNDTIMEO:
        case SO_RCVTIMEO:
            if ((v = opt_val(a[3], len, 0)) < 0) {
                return fail(WSAEFAULT);
            }

            if (opt == SO_SNDTIMEO) {
                e->sndtimeo = (u32)v;
            } else {
                e->rcvtimeo = (u32)v;
            }

            return 0;
        case SO_EXCLUSIVEADDRUSE:
        case SO_CONDITIONAL_ACCEPT:
            if (opt_val(a[3], len, 1) < 0) {
                return fail(WSAEFAULT);
            }

            return 0;
        case SO_UPDATE_CONNECT_CONTEXT:
        case SO_UPDATE_ACCEPT_CONTEXT: return 0;
        }
    } else if (level == IPPROTO_TCP_ && e->type == NS_TCP) {
        switch (opt) {
        case TCP_NODELAY:
            if ((v = opt_val(a[3], len, 1)) < 0) {
                return fail(WSAEFAULT);
            }

            ns_setopt(e->id, NO_NODELAY, v != 0);
            return 0;
        case TCP_KEEPALIVE:
        case TCP_KEEPINTVL:
        case TCP_KEEPCNT:
            if ((v = opt_val(a[3], len, 0)) < 0) {
                return fail(WSAEFAULT);
            }

            if (opt == TCP_KEEPCNT) {
                ns_setopt(e->id, NO_KA_CNT, (u32)v);
            } else {
                ns_setopt(e->id, opt == TCP_KEEPALIVE ? NO_KA_TIME : NO_KA_INTVL, (u32)v * 1000);
            }

            return 0;
        case TCP_FASTOPEN:
            if (opt_val(a[3], len, 1) < 0) {
                return fail(WSAEFAULT);
            }

            return 0;
        }
    } else if (level == IPPROTO_IP) {
        switch (opt) {
        case IP_TTL:
            if ((v = opt_val(a[3], len, 0)) < 0) {
                return fail(WSAEFAULT);
            }

            return ns_setopt(e->id, NO_TTL, (u32)v) < 0 ? fail(WSAEINVAL) : 0;
        case IP_TOS:
        case IP_DONTFRAGMENT:
        case IP_PKTINFO:
        case IP_HOPLIMIT:
        case IP_RECVTOS:
        case IP_ECN:
        case IP_MTU_DISCOVER:
        case IP_UNICAST_IF:
        case IP_MULTICAST_IF:
        case IP_MULTICAST_TTL:
        case IP_MULTICAST_LOOP:
            if (opt_val(a[3], len, 1) < 0) {
                return fail(WSAEFAULT);
            }

            return 0;
        case IP_ADD_MEMBERSHIP:
        case IP_DROP_MEMBERSHIP:
            if (len < 8 || !a[3] || !w32_uok(a[3], 8, 0)) {
                return fail(WSAEFAULT);
            }

            return 0;
        }
    }

    return fail(WSAENOPROTOOPT);
}

u64 getsockopt(u64 *a) /* (s, level, name, val, &len) */
{
    SockEnt *e = sk(a[0]);
    i32 level = (i32)a[1], len;
    u32 opt = (u32)a[2], v = 0, size = 4;

    if (!e) {
        return SOCKET_ERROR;
    }

    if (!a[4] || !w32_uok(a[4], 4, 1)) {
        return fail(WSAEFAULT);
    }

    len = *(const i32 *)a[4];

    if (level == SOL_SOCKET) {
        switch (opt) {
        case SO_REUSEADDR: ns_getopt(e->id, NO_REUSEADDR, &v); break;
        case SO_KEEPALIVE: ns_getopt(e->id, NO_KEEPALIVE, &v); break;
        case SO_BROADCAST: ns_getopt(e->id, NO_BROADCAST, &v); break;
        case SO_ACCEPTCONN: ns_getopt(e->id, NO_LISTENING, &v); break;
        case SO_DONTLINGER: v = !e->linger_on; break;
        case SO_LINGER: v = (u32)e->linger_on | (u32)e->linger_s << 16; break;
        case SO_SNDBUF: ns_getopt(e->id, NO_SNDBUF, &v); break;
        case SO_RCVBUF: ns_getopt(e->id, NO_RCVBUF, &v); break;
        case SO_SNDTIMEO: v = e->sndtimeo; break;
        case SO_RCVTIMEO: v = e->rcvtimeo; break;
        case SO_TYPE: v = e->type == NS_TCP ? SOCK_STREAM : SOCK_DGRAM; break;
        case SO_MAX_MSG_SIZE: v = UDP_MAX; break;
        case SO_ERROR: {
            int er = ns_error(e->id, 1);
            v = er ? (u32)wsa_err(er) : 0;
            break;
        }
        default: return fail(WSAENOPROTOOPT);
        }
    } else if (level == IPPROTO_TCP_ && e->type == NS_TCP) {
        switch (opt) {
        case TCP_NODELAY:
            ns_getopt(e->id, NO_NODELAY, &v);
            size = 1;
            break; /* a BOOLEAN on Windows */
        case TCP_KEEPALIVE:
            ns_getopt(e->id, NO_KA_TIME, &v);
            v /= 1000;
            break;
        case TCP_KEEPINTVL:
            ns_getopt(e->id, NO_KA_INTVL, &v);
            v /= 1000;
            break;
        case TCP_KEEPCNT: ns_getopt(e->id, NO_KA_CNT, &v); break;
        default: return fail(WSAENOPROTOOPT);
        }
    } else if (level == IPPROTO_IP) {
        switch (opt) {
        case IP_TTL: ns_getopt(e->id, NO_TTL, &v); break;
        case IP_TOS:
        case IP_DONTFRAGMENT:
        case IP_ECN: v = 0; break;
        case IP_MTU: v = ETH_MTU; break;
        default: return fail(WSAENOPROTOOPT);
        }
    } else {
        return fail(WSAENOPROTOOPT);
    }

    if (len < (i32)size || !w32_uok(a[3], size, 1)) {
        return fail(WSAEFAULT);
    }

    memcpy((void *)a[3], &v, size);
    *(i32 *)a[4] = (i32)size;
    return 0;
}

u64 getsockname(u64 *a) /* (s, name, &len) */
{
    SockEnt *e = sk(a[0]);
    u32 ip;
    u16 port;
    int r;

    if (!e) {
        return SOCKET_ERROR;
    }

    if ((r = ns_name(e->id, 0, &ip, &port)) < 0) {
        return fail(WSAEINVAL);
    }

    if (!a[1]) {
        return fail(WSAEFAULT);
    }

    if ((r = sa_out(a[1], a[2], ip, port)) != 0) {
        return fail((u32)r);
    }

    return 0;
}

u64 getpeername(u64 *a) /* (s, name, &len) */
{
    SockEnt *e = sk(a[0]);
    u32 ip;
    u16 port;
    int r;

    if (!e) {
        return SOCKET_ERROR;
    }

    if (ns_name(e->id, 1, &ip, &port) < 0) {
        return fail(WSAENOTCONN);
    }

    if (!a[1]) {
        return fail(WSAEFAULT);
    }

    if ((r = sa_out(a[1], a[2], ip, port)) != 0) {
        return fail((u32)r);
    }

    return 0;
}

/* ------------------------------------------------------------ names */

static u64 do_gethostname(u64 *a, int wide) /* (name, namelen in chars) */
{
    i32 cap = (i32)a[1];

    SockProc *sp = sp_cur();
    if (!sp || !sp->started) {
        return fail(WSANOTINITIALISED);
    }

    if (!a[0] || cap < (i32)sizeof HOSTNAME || !w32_uok(a[0], (u64)sizeof HOSTNAME << wide, 1)) {
        return fail(WSAEFAULT);
    }

    if (wide) {
        u16 *dst = (u16 *)a[0];
        for (usize i = 0; i < sizeof HOSTNAME; i++) {
            dst[i] = (u8)HOSTNAME[i];
        }
    } else {
        memcpy((void *)a[0], HOSTNAME, sizeof HOSTNAME);
    }

    return 0;
}

u64 gethostname(u64 *a) { return do_gethostname(a, 0); }
u64 GetHostNameW(u64 *a) { return do_gethostname(a, 1); }

/* BSD inet_aton forms: a.b.c.d, a.b.c, a.b, a; each part decimal, 0x hex or
   0 octal. 1 if valid. */
static int aton(const char *s, u32 *out)
{
    u32 part[4], n = 0;
    for (;;) {
        u64 v = 0;
        u32 base = 10, digits = 0;

        if (*s == '0') {
            base = 8;

            if (s[1] == 'x' || s[1] == 'X') {
                base = 16;
                s += 2;
            }
        }

        for (;; s++, digits++) {
            u32 d;

            if (*s >= '0' && *s <= '9') {
                d = (u32)(*s - '0');
            } else if (base == 16 && *s >= 'a' && *s <= 'f') {
                d = (u32)(*s - 'a' + 10);
            } else if (base == 16 && *s >= 'A' && *s <= 'F') {
                d = (u32)(*s - 'A' + 10);
            } else {
                break;
            }

            if (d >= base) {
                return 0;
            }

            v = v * base + d;
            if (v > 0xFFFFFFFFull) {
                return 0;
            }
        }

        if (!digits && base != 8) {
            return 0;
        }

        if (n == 4) {
            return 0;
        }

        part[n++] = (u32)v;

        if (*s == '.') {
            s++;
            continue;
        }

        if (*s) {
            return 0;
        }

        break;
    }
    for (u32 i = 0; i + 1 < n; i++) {
        if (part[i] > 255) {
            return 0;
        }
    }

    if (part[n - 1] > (0xFFFFFFFFu >> (8 * (n - 1)))) {
        return 0;
    }

    {
        u32 ip = 0;
        for (u32 i = 0; i + 1 < n; i++) {
            ip |= part[i] << (24 - 8 * i);
        }
        *out = ip | part[n - 1];
    }
    return 1;
}

static u32 bswap(u32 v) { return v >> 24 | (v >> 8 & 0xFF00) | (v << 8 & 0xFF0000) | v << 24; }

static u64 wsa_swap32(u64 *a) /* (s, val, u32 *out) */
{
    if (!sk(a[0])) {
        return SOCKET_ERROR;
    }

    if (!a[2] || !w32_uok(a[2], 4, 1)) {
        return fail(WSAEFAULT);
    }

    *(u32 *)a[2] = bswap((u32)a[1]);
    return 0;
}

static u64 wsa_swap16(u64 *a) /* (s, val, u16 *out) */
{
    u16 v;

    if (!sk(a[0])) {
        return SOCKET_ERROR;
    }

    if (!a[2] || !w32_uok(a[2], 2, 1)) {
        return fail(WSAEFAULT);
    }

    v = (u16)a[1];
    *(u16 *)a[2] = (u16)((v >> 8) | (v << 8));
    return 0;
}

u64 WSAHtonl(u64 *a) { return wsa_swap32(a); }
u64 WSANtohl(u64 *a) { return wsa_swap32(a); }
u64 WSAHtons(u64 *a) { return wsa_swap16(a); }
u64 WSANtohs(u64 *a) { return wsa_swap16(a); }

u64 inet_addr(u64 *a) /* (const char *cp): network order, INADDR_NONE on error */
{
    char b[64];
    u32 ip;

    i64 n = w32_ucopy(a[0], 0, b, sizeof b);
    if (n <= 0 || !aton(b, &ip)) {
        return 0xFFFFFFFFu;
    }

    return bswap(ip);
}

static void ipfmt(char *b, u32 ip)
{
    ksnprintf(b, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

u64 inet_ntoa(u64 *a) /* (struct in_addr by value): per-thread buffer */
{
    SockProc *sp = sp_get();
    int slot = g_thread->slot;
    char b[16];

    if (!sp || slot < 0 || slot >= MAX_PROC_THREADS) {
        return 0;
    }

    if (!sp->tbuf[slot] && !(sp->tbuf[slot] = w32_valloc(PAGE_SIZE))) {
        return 0;
    }

    if (!w32_uok(sp->tbuf[slot], 16, 1)) {
        return 0;
    }

    ipfmt(b, bswap((u32)a[0]));
    memcpy((void *)sp->tbuf[slot], b, 16);
    return sp->tbuf[slot];
}

u64 inet_pton(u64 *a) /* (family, src, dst): 1, 0 invalid, -1 */
{
    char b[32];
    const char *end;
    u32 ip;
    i64 n;

    if ((i32)a[0] != AF_INET) {
        w32_set_err(WSAEAFNOSUPPORT);
        return (u64)(i64)-1;
    }

    if (!a[2] || !w32_uok(a[2], 4, 1) || (n = w32_ucopy(a[1], 0, b, sizeof b)) == -1) {
        w32_set_err(WSAEFAULT);
        return (u64)(i64)-1;
    }

    ip = net_parse_ip(b, &end);

    if (n < 0 || !end || *end) {
        return 0;
    }

    *(u32 *)a[2] = bswap(ip);
    return 1;
}

u64 inet_ntop(u64 *a) /* (family, src, buf, size): buf or NULL */
{
    char b[16];
    u64 n;

    if ((i32)a[0] != AF_INET) {
        return fail0(WSAEAFNOSUPPORT);
    }

    if (!w32_uok(a[1], 4, 0)) {
        return fail0(WSAEFAULT);
    }

    ipfmt(b, bswap(*(const u32 *)a[1]));

    n = kstrlen(b) + 1;
    if (a[3] < n) {
        return fail0(WSA_INVALID_PARAMETER);
    }

    if (!w32_uok(a[2], n, 1)) {
        return fail0(WSAEFAULT);
    }

    memcpy((void *)a[2], b, n);
    return a[2];
}

static int service_port(const char *s, int numeric_only, u16 *port)
{
    static const struct {
        const char *n;
        u16 p;
    } names[] = {
        {"http", 80}, {"https", 443}, {"ftp", 21},   {"ssh", 22},   {"telnet", 23},
        {"smtp", 25}, {"domain", 53}, {"pop3", 110}, {"imap", 143},
    };
    u32 v = 0;

    const char *c = s;
    if (*c >= '0' && *c <= '9') {
        for (; *c >= '0' && *c <= '9'; c++) {
            v = v * 10 + (u32)(*c - '0');
            if (v > 65535) {
                return WSATYPE_NOT_FOUND;
            }
        }

        if (!*c) {
            *port = (u16)v;
            return 0;
        }
    }

    if (numeric_only) {
        return WSAHOST_NOT_FOUND;
    }

    for (u32 i = 0; i < ARRAY_LEN(names); i++) {
        if (!kstricmp(names[i].n, s)) {
            *port = names[i].p;
            return 0;
        }
    }
    return WSATYPE_NOT_FOUND;
}

/* getaddrinfo / GetAddrInfoW(node, service, hints, &res): one ADDRINFOA/W
   per address (all with the socket type and protocol of the hints), in one
   VirtualAlloc block that freeaddrinfo / FreeAddrInfoW releases. Returns 0
   or the Winsock error. */
static u64 do_getaddrinfo_ex(u64 node_p, u64 serv_p, u64 hints_p, u64 res_p, int wide, int ex)
{
    char node[256], serv[64];
    u32 addrs[MAX_DNS_ADDRS], flags = 0, size;
    i32 hints[4] = {0, 0, 0, 0};
    int naddr = 0, have_node = node_p != 0, r;
    u16 port = 0;
    u64 blk;
    usize cn_chars = 0;
    u64 ai_sz = ex ? sizeof(WinAddrInfoExW) : (u64)AI_SIZE;
    u64 next_off = ex ? WIN_OFF(WinAddrInfoExW, next) : WIN_OFF(WinAddrInfoW, next);
    SockProc *sp = sp_cur();
#define GAI_FAIL(e)     \
    do {                \
        w32_set_err(e); \
        return (e);     \
    } while (0)

    if (!sp || !sp->started) {
        GAI_FAIL(WSANOTINITIALISED);
    }

    if (!res_p || !w32_uok(res_p, 8, 1)) {
        GAI_FAIL(WSAEINVAL);
    }

    if ((have_node && w32_ucopy(node_p, wide, node, sizeof node) < 0) ||
        (serv_p && w32_ucopy(serv_p, wide, serv, sizeof serv) < 0)) {
        GAI_FAIL(WSAEINVAL);
    }

    if (hints_p) {
        if (!w32_uok(hints_p, 16, 0)) {
            GAI_FAIL(WSAEINVAL);
        }

        memcpy(hints, (const void *)hints_p, 16);
        flags = (u32)hints[WIN_OFF(WinAddrInfoW, flags) / 4];
    }

    if (hints[WIN_OFF(WinAddrInfoW, family) / 4] != 0 &&
        hints[WIN_OFF(WinAddrInfoW, family) / 4] != AF_INET) {
        GAI_FAIL(WSAEAFNOSUPPORT);
    }

    if (hints[WIN_OFF(WinAddrInfoW, socktype) / 4] != 0 &&
        hints[WIN_OFF(WinAddrInfoW, socktype) / 4] != SOCK_STREAM &&
        hints[WIN_OFF(WinAddrInfoW, socktype) / 4] != SOCK_DGRAM) {
        GAI_FAIL(WSAESOCKTNOSUPPORT);
    }

    if (!have_node && !serv_p) {
        GAI_FAIL(WSAHOST_NOT_FOUND);
    }

    if (serv_p && (r = service_port(serv, (flags & AI_NUMERICSERV) != 0, &port)) != 0) {
        GAI_FAIL(r);
    }

    if (!have_node) {
        addrs[0] = (flags & AI_PASSIVE) ? 0 : IP_LOOPBACK_ADDR;
        naddr = 1;
    } else {
        const char *end;
        u32 ip = net_parse_ip(node, &end);

        if (end && !*end) {
            addrs[0] = ip;
            naddr = 1;
        } else if (flags & AI_NUMERICHOST) {
            GAI_FAIL(WSAHOST_NOT_FOUND);
        } else if (!kstricmp(node, "localhost")) {
            addrs[0] = IP_LOOPBACK_ADDR;
            naddr = 1;
        } else if (!kstricmp(node, HOSTNAME)) {
            addrs[0] = net_local_ip() ? net_local_ip() : IP_LOOPBACK_ADDR;
            naddr = 1;
        } else {
            u32 blk = sock_check_dns(node);
            if (blk) {
                GAI_FAIL(blk);
            }

            naddr = dns_resolve(node, addrs, MAX_DNS_ADDRS); /* blocks */
            if (naddr < 0) {
                r = naddr == NE_NODATA    ? WSANO_DATA
                    : naddr == NE_DNSFAIL ? WSATRY_AGAIN
                                          : WSAHOST_NOT_FOUND;
                GAI_FAIL(r);
            }

            if (!naddr) {
                GAI_FAIL(WSAHOST_NOT_FOUND);
            }
        }
    }

    if ((flags & AI_CANONNAME) && have_node) {
        cn_chars = kstrlen(node) + 1;
    }

    size = (u32)naddr * (u32)(ai_sz + SIN_SIZE) + (u32)(cn_chars << wide);
    if (!(blk = w32_valloc(size))) {
        GAI_FAIL(WSA_NOT_ENOUGH_MEMORY);
    }

    for (int i = 0; i < naddr; i++) {
        u8 *ai = (u8 *)blk + (u64)i * ai_sz,
           *sa = (u8 *)blk + (u64)naddr * ai_sz + (u64)i * SIN_SIZE;
        i32 proto = hints[WIN_OFF(WinAddrInfoW, protocol) / 4]
                        ? hints[WIN_OFF(WinAddrInfoW, protocol) / 4]
                    : hints[WIN_OFF(WinAddrInfoW, socktype) / 4] == SOCK_STREAM ? IPPROTO_TCP_
                    : hints[WIN_OFF(WinAddrInfoW, socktype) / 4] == SOCK_DGRAM  ? IPPROTO_UDP_
                                                                                : 0;
        memset(ai, 0, (usize)ai_sz);
        *(i32 *)(ai + 4) = AF_INET;
        *(i32 *)(ai + 8) = hints[WIN_OFF(WinAddrInfoW, socktype) / 4];
        *(i32 *)(ai + 12) = proto;
        *(u64 *)(ai + 16) = SIN_SIZE;
        *(u64 *)(ai + 32) = (u64)sa;
        *(u64 *)(ai + next_off) = i + 1 < naddr ? (u64)(ai + ai_sz) : 0;
        *(u16 *)sa = AF_INET;
        sa[2] = (u8)(port >> 8);
        sa[3] = (u8)port;
        sa[4] = (u8)(addrs[i] >> 24);
        sa[5] = (u8)(addrs[i] >> 16);
        sa[6] = (u8)(addrs[i] >> 8);
        sa[7] = (u8)addrs[i];
    }

    if (cn_chars) {
        u64 cn = blk + (u64)naddr * (ai_sz + SIN_SIZE);

        if (wide) {
            u16 *dst = (u16 *)cn;
            for (usize i = 0; i < cn_chars; i++) {
                dst[i] = (u8)node[i];
            }
        } else {
            kstrlcpy((char *)cn, node, cn_chars);
        }

        *(u64 *)(blk + 24) = cn;
    }

    if (!w32_uok(res_p, 8, 1)) { /* unmapped while the resolver waited */
        w32_vfree(blk);
        GAI_FAIL(WSAEINVAL);
    }

    *(u64 *)res_p = blk;
    return 0;
#undef GAI_FAIL
}

u64 getaddrinfo(u64 *a) { return do_getaddrinfo_ex(a[0], a[1], a[2], a[3], 0, 0); }
u64 GetAddrInfoW(u64 *a) { return do_getaddrinfo_ex(a[0], a[1], a[2], a[3], 1, 0); }
u64 GetAddrInfoExW(u64 *a) { return do_getaddrinfo_ex(a[0], a[1], a[4], a[5], 1, 1); }

u64 freeaddrinfo(u64 *a)
{
    if (a[0]) {
        w32_vfree(a[0]);
    }

    return 0;
}

u64 FreeAddrInfoW(u64 *a) { return freeaddrinfo(a); }
u64 FreeAddrInfoExW(u64 *a) { return freeaddrinfo(a); }
u64 GetAddrInfoExCancel(u64 *a)
{
    (void)a;
    return 0;
}
u64 WSAEnumNameSpaceProvidersW(u64 *a)
{
    (void)a;
    return 0;
}
u64 WSAEnumProtocolsW(u64 *a)
{
    (void)a;
    return 0;
}
u64 WSALookupServiceBeginW(u64 *a)
{
    if (!a[2] || !w32_uok(a[2], 8, 1)) {
        return fail(WSAEFAULT);
    }

    *(u64 *)a[2] = 0x64300ull;
    return 0;
}
u64 WSALookupServiceNextW(u64 *a)
{
    (void)a;
    return fail(WSA_E_NO_MORE);
}
u64 WSALookupServiceEnd(u64 *a)
{
    (void)a;
    return 0;
}
u64 WSANSPIoctl(u64 *a)
{
    if (a[6] && w32_uok(a[6], 4, 1)) {
        *(u32 *)a[6] = 0;
    }

    if (a[7]) {
        return fail(WSA_IO_PENDING);
    }

    return fail(WSAEOPNOTSUPP);
}
u64 WSASetServiceW(u64 *a)
{
    (void)a;
    return fail(WSAEOPNOTSUPP);
}
u64 WSCEnumProtocols(u64 *a)
{
    if (a[3] && w32_uok(a[3], 4, 1)) {
        *(i32 *)a[3] = 0;
    }

    return 0;
}
u64 WSCGetProviderPath(u64 *a)
{
    if (a[3] && w32_uok(a[3], 4, 1)) {
        *(i32 *)a[3] = WSAEINVAL;
    }

    return SOCKET_ERROR;
}

static void put_str(u64 dst, const char *src, usize n, int wide)
{
    if (wide) {
        u16 *d = (u16 *)dst;
        for (usize i = 0; i < n; i++) {
            d[i] = (u8)src[i];
        }
    } else {
        memcpy((void *)dst, src, n);
    }
}

/* getnameinfo / GetNameInfoW(sa, salen, host, hostlen, serv, servlen, flags) */
static u64 do_getnameinfo(u64 *a, int wide)
{
    SockProc *sp = sp_cur();
    u32 ip, flags = (u32)a[6];
    u16 port;
    char hbuf[32], sbuf[16];
    usize hlen = 0, slen = 0;
    int r;

    if (!sp || !sp->started) {
        w32_set_err(WSANOTINITIALISED);
        return WSANOTINITIALISED;
    }

    if ((r = sa_in(a[0], (i32)a[1], &ip, &port)) != 0) {
        w32_set_err((u32)r);
        return (u64)(u32)r;
    }

    if (a[2]) {
        if ((flags & NI_NAMEREQD) && !(flags & NI_NUMERICHOST)) {
            if (ip == IP_LOOPBACK_ADDR) {
                kstrlcpy(hbuf, "localhost", sizeof hbuf);
            } else if (net_local_ip() && ip == net_local_ip()) {
                kstrlcpy(hbuf, HOSTNAME, sizeof hbuf);
            } else {
                w32_set_err(WSAHOST_NOT_FOUND);
                return WSAHOST_NOT_FOUND;
            }
        } else {
            ipfmt(hbuf, ip);
        }

        hlen = kstrlen(hbuf) + 1;
        if ((u32)a[3] < hlen || !w32_uok(a[2], (u64)hlen << wide, 1)) {
            w32_set_err(WSAEFAULT);
            return WSAEFAULT;
        }
    }

    if (a[4]) {
        ksnprintf(sbuf, sizeof sbuf, "%u", (u32)port);

        slen = kstrlen(sbuf) + 1;
        if ((u32)a[5] < slen || !w32_uok(a[4], (u64)slen << wide, 1)) {
            w32_set_err(WSAEFAULT);
            return WSAEFAULT;
        }
    }

    if (a[2]) {
        put_str(a[2], hbuf, hlen, wide);
    }

    if (a[4]) {
        put_str(a[4], sbuf, slen, wide);
    }

    return 0;
}

u64 getnameinfo(u64 *a) { return do_getnameinfo(a, 0); }
u64 GetNameInfoW(u64 *a) { return do_getnameinfo(a, 1); }

/* gethostbyname(name): resolves IPv4 and returns a per-thread HOSTENT in tbuf. */
u64 gethostbyname(u64 *a)
{
    SockProc *sp = sp_cur();
    char name[256];
    u32 addrs[MAX_DNS_ADDRS];
    int naddr = 0, slot;
    u64 base;
    HostEnt he;

    if (!sp || !sp->started) {
        return fail0(WSANOTINITIALISED);
    }

    if (!a[0]) {
        kstrlcpy(name, HOSTNAME, sizeof name);
    } else {
        if (w32_ucopy(a[0], 0, name, sizeof name) < 0) {
            return fail0(WSAEFAULT);
        }

        if (!name[0]) {
            kstrlcpy(name, HOSTNAME, sizeof name);
        }
    }

    {
        const char *end;
        u32 ip = net_parse_ip(name, &end);

        if (end && !*end) {
            addrs[0] = ip;
            naddr = 1;
        } else if (!kstricmp(name, "localhost")) {
            addrs[0] = IP_LOOPBACK_ADDR;
            naddr = 1;
        } else if (!kstricmp(name, HOSTNAME)) {
            addrs[0] = net_local_ip() ? net_local_ip() : IP_LOOPBACK_ADDR;
            naddr = 1;
        } else {
            u32 blk = sock_check_dns(name);
            if (blk) {
                return fail0(blk);
            }

            naddr = dns_resolve(name, addrs, MAX_DNS_ADDRS); /* blocks */
            if (naddr < 0) {
                u32 e = naddr == NE_NODATA    ? WSANO_DATA
                        : naddr == NE_DNSFAIL ? WSATRY_AGAIN
                                              : WSAHOST_NOT_FOUND;
                return fail0(e);
            }

            if (!naddr) {
                return fail0(WSAHOST_NOT_FOUND);
            }
        }
    }

    slot = g_thread->slot;
    if (slot < 0 || slot >= MAX_PROC_THREADS) {
        return fail0(WSA_NOT_ENOUGH_MEMORY);
    }

    if (!sp->tbuf[slot] && !(sp->tbuf[slot] = w32_valloc(PAGE_SIZE))) {
        return fail0(WSA_NOT_ENOUGH_MEMORY);
    }

    base = sp->tbuf[slot] + HOSTENT_OFF;
    if (!w32_uok(base, HOSTENT_BYTES, 1)) {
        return fail0(WSAEFAULT);
    }

    memset((void *)base, 0, HOSTENT_BYTES);

    if (IS_WOW64) {
        *(u32 *)(base + 0) = (u32)(base + 0x100);
        *(u32 *)(base + 4) = (u32)(base + 0x20);
        *(u16 *)(base + 8) = AF_INET;
        *(u16 *)(base + 10) = 4;
        *(u32 *)(base + 12) = (u32)(base + 0x30);
        for (int i = 0; i < naddr; i++) {
            u64 addr_va = base + 0x80 + 4ull * (u64)i;
            *(u32 *)addr_va = bswap(addrs[i]);
            *(u32 *)(base + 0x30 + 4ull * (u64)i) = (u32)addr_va;
        }
    } else {
        he.h_name = base + 0x100;
        he.h_aliases = base + 0x20;
        he.h_addrtype = AF_INET;
        he.h_length = 4;
        he.pad = 0;
        he.h_addr_list = base + 0x30;
        memcpy((void *)base, &he, sizeof he);
        for (int i = 0; i < naddr; i++) {
            u64 addr_va = base + 0x80 + 4ull * (u64)i;
            *(u32 *)addr_va = bswap(addrs[i]);
            *(u64 *)(base + 0x30 + 8ull * (u64)i) = addr_va;
        }
    }

    kstrlcpy((char *)(base + 0x100), name, 256);
    return base;
}

u64 gethostbyaddr(u64 *a) /* (addr, len, type) */
{
    SockProc *sp = sp_cur();
    (void)a;

    if (!sp || !sp->started) {
        return fail0(WSANOTINITIALISED);
    }

    return fail0(WSANO_DATA);
}

u64 getservbyname(u64 *a) /* (name, proto) */
{
    SockProc *sp = sp_cur();
    (void)a;

    if (!sp || !sp->started) {
        return fail0(WSANOTINITIALISED);
    }

    return fail0(WSANO_DATA);
}

u64 getservbyport(u64 *a) /* (port, proto) */
{
    SockProc *sp = sp_cur();
    (void)a;

    if (!sp || !sp->started) {
        return fail0(WSANOTINITIALISED);
    }

    return fail0(WSANO_DATA);
}

u64 WSADuplicateSocketW(u64 *a) /* (s, dwProcessId, lpProtocolInfo) */
{
    SockEnt *e = sk(a[0]);
    if (!e) {
        return SOCKET_ERROR;
    }

    return fail(WSAEOPNOTSUPP);
}

int sock_cancel_io(u64 h, u64 ov)
{
    SockProc *sp = sp_cur();

    u64 i = (h - SOCK_HANDLE0) / 4;
    if (!sp || !sp->started || h < SOCK_HANDLE0 || (h & 3) || i >= MAX_PROC_SOCKETS) {
        return 0;
    }

    SockEnt *e = &sp->s[i];
    if (!e->used || !e->pend_rd.active) {
        return 0;
    }

    if (ov && e->pend_rd.ov_va != ov) {
        return 0;
    }

    u64 ov_va = e->pend_rd.ov_va;
    u64 ov_ev = e->pend_rd.ov_ev;
    e->pend_rd.active = 0;

    if (ov_va && w32_uok(ov_va, sizeof(WsaOverlapped), 1)) {
        *(u64 *)(ov_va + 0) = STATUS_CANCELLED;
        *(u64 *)(ov_va + 8) = 0;
    }

    if (ov_ev) {
        sync_event_set(g_proc, ov_ev & ~1ull);
    }

    sched_wake(ns_chan(e->id));
    return 1;
}

/* Complete a pending overlapped receive on socket h matching ov_va.
   Returns: 0 = not a pending receive on this socket, 1 = completed (*bytes_out, *flags_out set),
   -1 = error or still incomplete (*err_out set). Safe for both WSAGetOverlappedResult and
   kernel32 GetOverlappedResult. */
int sock_ov_complete(u64 h, u64 ov_va, int wait, u32 *bytes_out, u32 *flags_out, u32 *err_out)
{
    SockProc *sp = sp_cur();

    u64 idx = (h - SOCK_HANDLE0) / 4;
    if (!sp || !sp->started || h < SOCK_HANDLE0 || (h & 3) || idx >= MAX_PROC_SOCKETS) {
        return 0;
    }

    SockEnt *e = &sp->s[idx];
    if (!e->used || !e->pend_rd.active || e->pend_rd.ov_va != ov_va) {
        return 0;
    }

    u32 serial = e->serial;
    for (;;) {
        if (!e->used || e->serial != serial) {
            if (err_out) {
                *err_out = WSA_OPERATION_ABORTED;
            }

            return -1;
        }

        if (!e->pend_rd.active || e->pend_rd.ov_va != ov_va) {
            /* Completed or canceled while we waited. */
            if (!w32_uok(ov_va, sizeof(WsaOverlapped), 0)) {
                if (err_out) {
                    *err_out = WSAEFAULT;
                }

                return -1;
            }

            WsaOverlapped ov;
            memcpy(&ov, (const void *)ov_va, sizeof ov);

            if (ov.Internal == STATUS_CANCELLED) {
                if (err_out) {
                    *err_out = WSA_OPERATION_ABORTED;
                }

                return -1;
            }

            if (ov.Internal == STATUS_PENDING) {
                if (err_out) {
                    *err_out = WSA_IO_INCOMPLETE;
                }

                return -1;
            }

            if (ov.Internal != 0) {
                if (err_out) {
                    *err_out = WSAECONNABORTED;
                }

                return -1;
            }

            if (bytes_out) {
                *bytes_out = (u32)ov.InternalHigh;
            }

            if (flags_out) {
                *flags_out = 0;
            }

            return 1;
        }

        u32 ip = 0, full = 0;
        u16 port = 0;
        PendingSockRecv pr = e->pend_rd;

        i64 r = ns_recv(e->id, s_stage, pr.want, (pr.flags & MSG_PEEK) ? NS_PEEK : 0, &ip, &port,
                        &full);
        if (r >= 0) {
            e->pend_rd.active = 0;
            u32 rem = (u32)r;
            for (u32 i = 0; i < pr.cnt && rem; i++) {
                u32 chunk = pr.bufs[i].len < rem ? pr.bufs[i].len : rem;
                if (chunk && !w32_uok(pr.bufs[i].buf, chunk, 1)) {
                    if (err_out) {
                        *err_out = WSAEFAULT;
                    }

                    return -1;
                }

                rem -= chunk;
            }
            rem = (u32)r;
            u32 off = 0;
            for (u32 i = 0; i < pr.cnt && rem; i++) {
                u32 chunk = pr.bufs[i].len < rem ? pr.bufs[i].len : rem;
                if (chunk) {
                    memcpy((void *)pr.bufs[i].buf, s_stage + off, chunk);
                }

                off += chunk;
                rem -= chunk;
            }
            es_arm(e, FD_READ);
            int er = (e->type == NS_UDP) ? sa_out(pr.from_va, pr.fromlen_va, ip, port) : 0;

            if (!w32_uok(ov_va, sizeof(WsaOverlapped), 1)) {
                if (err_out) {
                    *err_out = WSAEFAULT;
                }

                return -1;
            }

            *(u64 *)(ov_va + 0) = 0;
            *(u64 *)(ov_va + 8) = (u64)r;
            u32 out_flags = (e->type == NS_UDP && full > (u32)r)
                                ? (pr.is_recvmsg ? MSG_TRUNC : MSG_PARTIAL)
                                : 0;

            if (pr.is_recvmsg && pr.msg_flags_va && w32_uok(pr.msg_flags_va, 4, 1)) {
                *(u32 *)pr.msg_flags_va = out_flags;
            }

            if (bytes_out) {
                *bytes_out = (u32)r;
            }

            if (flags_out) {
                *flags_out = out_flags;
            }

            if (er) {
                if (err_out) {
                    *err_out = (u32)er;
                }

                return -1;
            }

            if (e->type == NS_UDP && full > (u32)r) {
                if (err_out) {
                    *err_out = WSAEMSGSIZE;
                }

                return -1;
            }

            return 1;
        }

        if (r != NE_WOULDBLOCK) {
            e->pend_rd.active = 0;
            es_arm(e, FD_READ);

            if (w32_uok(ov_va, sizeof(WsaOverlapped), 1)) {
                *(u64 *)(ov_va + 0) = STATUS_UNSUCCESSFUL;
                *(u64 *)(ov_va + 8) = 0;
            }

            if (err_out) {
                *err_out = (u32)wsa_err((int)r);
            }

            return -1;
        }

        if (!wait) {
            if (err_out) {
                *err_out = WSA_IO_INCOMPLETE;
            }

            return -1;
        }

        int w = sk_wait(e, serial, NP_READ, NEVER_T);
        if (w < 0) {
            if (err_out) {
                *err_out = WSA_OPERATION_ABORTED;
            }

            return -1;
        }
    }
}

u64 WSAGetOverlappedResult(u64 *a) /* (s, lpOverlapped, lpcbTransfer, fWait, lpdwFlags) */
{
    SockEnt *e = sk(a[0]);
    WsaOverlapped ov;

    if (!e) {
        return 0;
    }

    if (!a[1] || !a[2] || !a[4]) {
        return fail0(WSA_INVALID_PARAMETER);
    }

    if (!w32_uok(a[1], sizeof ov, 1) || !w32_uok(a[2], 4, 1) || !w32_uok(a[4], 4, 1)) {
        return fail0(WSAEFAULT);
    }

    u32 bytes = 0, fl = 0, err = 0;

    int cr = sock_ov_complete(a[0], a[1], (u32)a[3] != 0, &bytes, &fl, &err);
    if (cr != 0) {
        if (cr < 0) {
            if (err == WSAEMSGSIZE && w32_uok(a[2], 4, 1) && w32_uok(a[4], 4, 1)) {
                *(u32 *)a[2] = bytes;
                *(u32 *)a[4] = fl;
            }

            return fail0(err);
        }

        if (!w32_uok(a[2], 4, 1) || !w32_uok(a[4], 4, 1)) {
            return fail0(WSAEFAULT);
        }

        *(u32 *)a[2] = bytes;
        *(u32 *)a[4] = fl;
        return 1;
    }

    if (!w32_uok(a[1], sizeof ov, 0) || !w32_uok(a[2], 4, 1) || !w32_uok(a[4], 4, 1)) {
        return fail0(WSAEFAULT);
    }

    memcpy(&ov, (const void *)a[1], sizeof ov);

    if (ov.Internal == STATUS_CANCELLED) {
        return fail0(WSA_OPERATION_ABORTED);
    }

    if (ov.Internal == STATUS_PENDING) {
        return fail0(WSA_IO_INCOMPLETE);
    }

    *(u32 *)a[2] = (u32)ov.InternalHigh;
    *(u32 *)a[4] = 0;
    return 1;
}

/* ------------------------------------------------------------ event objects */

u64 WSACreateEvent(u64 *a) /* manual reset, not signalled */
{
    u64 b[4] = {0, 1, 0, 0};
    (void)a;
    return CreateEventA(b);
}

u64 WSACloseEvent(u64 *a)
{
    if (sync_close(a[0])) {
        return 1;
    }

    w32_set_err(WSA_INVALID_HANDLE);
    return 0;
}

u64 WSAResetEvent(u64 *a) { return ResetEvent(a); }

u64 WSASetEvent(u64 *a) { return SetEvent(a); }

u64 WSAWaitForMultipleEvents(u64 *a) /* (n, events, waitAll, ms, alertable) */
{
    return WaitForMultipleObjectsEx(a);
}

u64 WSAEventSelect(u64 *a) /* (s, hEvent, lNetworkEvents) */
{
    SockEnt *e = sk(a[0]);
    u32 mask = (u32)a[2];

    if (!e) {
        return SOCKET_ERROR;
    }

    if (mask && !a[1]) {
        return fail(WSAEINVAL);
    }

    e->es_event = a[1];
    e->es_mask = mask & FD_ALL;
    e->es_rec = 0;
    e->es_armed = FD_ALL;
    memset(e->es_err, 0, sizeof e->es_err);
    e->es_on = e->es_mask != 0; /* mask 0 cancels: FIONBIO may then make it blocking again */
    e->nonblock = 1;            /* WSAEventSelect makes the socket non-blocking */
    es_update(e);
    return 0;
}

u64 WSAEnumNetworkEvents(u64 *a) /* (s, hEvent, WSANETWORKEVENTS *) */
{
    SockEnt *e = sk(a[0]);
    u8 ne[NE_SIZE];

    if (!e) {
        return SOCKET_ERROR;
    }

    if (!a[2] || !w32_uok(a[2], NE_SIZE, 1)) {
        return fail(WSAEFAULT);
    }

    if (a[1]) {
        u64 b[1] = {a[1]};

        if (!ResetEvent(b)) {
            return fail(WSAEINVAL);
        }
    }

    *(u32 *)ne = e->es_rec;
    memcpy(ne + 4, e->es_err, sizeof e->es_err);
    memcpy((void *)a[2], ne, NE_SIZE);
    e->es_rec = 0;
    memset(e->es_err, 0, sizeof e->es_err);
    return 0;
}
