/* nettest.c - Winsock (WS2_32.dll) test program. Runs on Windows and on PetraOS.

   nettest loop [-size N] [-timeout S]
       In-process tests over 127.0.0.1 with threads. Needs no network card.
   nettest host <ip> <port> [-size N] [-stall MS] [-name HOST] [-timeout S]
       Tests against the TCP command server and UDP echo server of
       tests/suite/nethost.py, reached at <ip>:<port>.
   nettest serve <port> [n] [-bind IP] [-timeout S]
       Listens on <port> (TCP and UDP, default address 0.0.0.0) and serves n
       connections (default 3) and one UDP exchange from drive_serve() in
       tests/suite/nethost.py.
   nettest resolve <name> <ip|none> [-timeout S]
       getaddrinfo(<name>) must return <ip>, or must fail when "none" is given.

   N accepts the suffixes K, M and G (1024-based). -timeout S (default 300):
   serve fails when its n connections and the UDP exchange are not done
   within S seconds; in every mode a watchdog prints
   "nettest: FAIL watchdog: ..." with the current step S + 5 seconds after
   the start. -stall MS (default 2000) is how long the host stops reading
   in the stall checks.
   -size N: bytes per direction of the bulk transfers (loop: default 4M;
   host: default 2M, and N/2 for each of the 4 parallel transfers).

   Output: "nettest: <what> ok" for each check, "nettest: info ..." for values
   that vary between runs or between Windows and PetraOS, and as the last line
   "nettest: PASS" (exit code 0) or "nettest: FAIL <what>: expected <x>, got <y>"
   (exit code 1).

   Test data ("pattern"): byte p of stream <seed> is
       T[(p + seed * 65537) mod 1048573]
   where T is the byte sequence of the little-endian 64-bit outputs of
   splitmix64 started from state 0. tests/suite/nethost.py computes the same bytes.

   Only these WS2_32 functions are used: WSAStartup WSACleanup WSAGetLastError
   socket closesocket bind listen accept connect send recv sendto recvfrom
   shutdown select ioctlsocket setsockopt getsockopt getsockname getpeername
   getaddrinfo freeaddrinfo gethostname inet_addr inet_ntoa inet_pton inet_ntop
   htons htonl ntohs ntohl WSAPoll WSACreateEvent WSAEventSelect
   WSAEnumNetworkEvents WSAWaitForMultipleEvents WSAResetEvent WSACloseEvent.
   FD_ISSET is not used because it calls __WSAFDIsSet; fdisset() replaces it. */
#include "nettest.h"

/* ================================================================= loop */

static u64 g_size = 4ull << 20;

/* Echo until end of stream, then close. */
static DWORD WINAPI echo_thread(void *p)
{
    SOCKET s = (SOCKET)p;
    char b[8192];
    for (;;) {
        int k = recv(s, b, sizeof b, 0), e;
        if (k == SOCKET_ERROR) {
            fail("echo server recv", "data or end of stream", "%s", E(WSAGetLastError()));
        }

        if (k == 0) {
            break;
        }

        e = send_all(s, b, (size_t)k);
        if (e) {
            fail("echo server send", "send success", "%s", E(e));
        }
    }
    closesocket(s);
    return 0;
}

static void t_basic(void)
{
    SOCKET l, c, s;
    struct sockaddr_in la, ca, sa, peer, cp;
    int len;
    HANDLE th;
    static const int sizes[] = {1, 2, 7, 100, 1000, 1460, 1461, 4096, 30000};
    char out[30000], in[30000];
    int i;

    step("tcp listen/accept/connect");
    l = tcp_listen(INADDR_LOOPBACK, 0, 4);

    la = local_addr(l);
    if (la.sin_port == 0) {
        fail("getsockname after bind to port 0", "a port other than 0", "port 0");
    }

    if (la.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
        fail("getsockname of the listener", "127.0.0.1", "%s", astr(&la));
    }

    info("ephemeral listening port %u", ntohs(la.sin_port));
    c = tcp_sock();
    tcp_connect(c, &la, "connect to the listener");
    len = sizeof peer;
    s = accept(l, (struct sockaddr *)&peer, &len);
    need(s != INVALID_SOCKET, "accept");

    if (len != (int)sizeof(struct sockaddr_in)) {
        fail("accept address length", "16", "%d", len);
    }

    ok("tcp listen/accept/connect on an ephemeral port");

    step("getsockname/getpeername");
    ca = local_addr(c);
    sa = local_addr(s);
    len = sizeof cp;
    need(getpeername(c, (struct sockaddr *)&cp, &len) == 0, "getpeername(client)");

    if (memcmp(&cp, &la, sizeof cp) != 0) {
        fail("getpeername(client)", astr(&la), "%s", astr(&cp));
    }

    if (sa.sin_port != la.sin_port || sa.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
        fail("getsockname(accepted)", astr(&la), "%s", astr(&sa));
    }

    if (peer.sin_port != ca.sin_port || peer.sin_addr.s_addr != ca.sin_addr.s_addr ||
        peer.sin_family != AF_INET) {
        fail("accept peer address", astr(&ca), "%s", astr(&peer));
    }

    if (ca.sin_port == 0 || ca.sin_port == la.sin_port) {
        fail("client local port", "an ephemeral port", "%u", ntohs(ca.sin_port));
    }

    len = sizeof cp;
    need(getpeername(s, (struct sockaddr *)&cp, &len) == 0, "getpeername(accepted)");

    if (memcmp(&cp, &ca, sizeof cp) != 0) {
        fail("getpeername(accepted)", astr(&ca), "%s", astr(&cp));
    }

    ok("getsockname/getpeername values");

    step("echo of small messages");
    th = spawn(echo_thread, (void *)s);
    for (i = 0; i < (int)(sizeof sizes / sizeof sizes[0]); i++) {
        int e;
        pat_fill((u8 *)out, 3, (u64)i * 977, (size_t)sizes[i]);

        e = send_all(c, out, (size_t)sizes[i]);
        if (e) {
            fail("echo send", "send success", "%s", E(e));
        }

        recv_exact(c, in, (size_t)sizes[i], "echo reply");

        if (memcmp(in, out, (size_t)sizes[i]) != 0) {
            fail("echo reply", "the bytes sent", "different bytes (size %d)", sizes[i]);
        }
    }
    need(shutdown(c, SD_SEND) == 0, "shutdown(SD_SEND)");
    expect_eof(c, "end of stream after the echo server closed");
    join(th, 10000, "echo server");
    closesocket(c);
    closesocket(l);
    ok("tcp echo of 9 messages of 1 to 30000 bytes");
}

static void t_halfclose(void)
{
    SOCKET c, s;
    char b[8];
    step("half-close");
    tcp_pair(&c, &s);
    send_str(c, "abc", "send before shutdown");
    need(shutdown(c, SD_SEND) == 0, "shutdown(SD_SEND)");
    need_err(send(c, "x", 1, 0) == SOCKET_ERROR, WSAESHUTDOWN, "send after shutdown(SD_SEND)");
    recv_exact(s, b, 3, "data sent before shutdown");

    if (memcmp(b, "abc", 3) != 0) {
        fail("data sent before shutdown", "abc", "other bytes");
    }

    expect_eof(s, "recv after the peer's shutdown(SD_SEND)");
    send_str(s, "BYE", "send to a half-closed peer");
    need(shutdown(s, SD_SEND) == 0, "shutdown(SD_SEND) of the accepted socket");
    recv_exact(c, b, 3, "recv after own shutdown(SD_SEND)");

    if (memcmp(b, "BYE", 3) != 0) {
        fail("recv after own shutdown(SD_SEND)", "BYE", "other bytes");
    }

    expect_eof(c, "end of stream after both shutdowns");
    closesocket(c);
    closesocket(s);
    ok("half-close with shutdown(SD_SEND), WSAESHUTDOWN, recv returns 0");
}

static void t_bulk(void)
{
    SOCKET c, s;
    Xfer x[4];
    HANDLE h[4];
    int i;
    double t0, t;
    step("bulk transfer in both directions");
    tcp_pair(&c, &s);
    memset(x, 0, sizeof x);
    x[0].s = c;
    x[0].seed = 1;
    x[0].n = g_size;
    x[0].shut = 1;
    x[0].what = "bulk send client->server";
    x[1].s = s;
    x[1].seed = 1;
    x[1].n = g_size;
    x[1].is_recv = 1;
    x[1].shut = 1;
    x[1].what = "bulk receive client->server";
    x[2].s = s;
    x[2].seed = 2;
    x[2].n = g_size;
    x[2].shut = 1;
    x[2].what = "bulk send server->client";
    x[3].s = c;
    x[3].seed = 2;
    x[3].n = g_size;
    x[3].is_recv = 1;
    x[3].shut = 1;
    x[3].what = "bulk receive server->client";
    t0 = now_s();
    for (i = 0; i < 4; i++) {
        h[i] = spawn(xfer_thread, &x[i]);
    }
    for (i = 0; i < 4; i++) {
        join(h[i], g_timeout_s * 1000, x[i].what);
    }
    t = now_s() - t0;
    closesocket(c);
    closesocket(s);
    ok("bulk transfer of %llu bytes in each direction at the same time, pattern checked", g_size);
    info("bulk loopback: %.3f s, %.1f MB/s in each direction", t, mbps(g_size, t));
}

static void t_sequential(void)
{
    SOCKET l = tcp_listen(INADDR_LOOPBACK, 0, 4);
    struct sockaddr_in a = local_addr(l);
    int i;
    step("20 connections in sequence");
    for (i = 0; i < 20; i++) {
        SOCKET c = tcp_sock(), s;
        char m[16], r[16];
        int n = snprintf(m, sizeof m, "conn %02d", i);
        tcp_connect(c, &a, "connect (sequence of 20)");
        s = accept(l, NULL, NULL);
        need(s != INVALID_SOCKET, "accept (sequence of 20)");
        send_str(c, m, "send (sequence of 20)");
        recv_exact(s, r, (size_t)n, "recv (sequence of 20)");

        if (memcmp(r, m, (size_t)n) != 0) {
            fail("recv (sequence of 20)", m, "other bytes");
        }

        send_str(s, m, "reply (sequence of 20)");
        recv_exact(c, r, (size_t)n, "reply (sequence of 20)");

        if (i & 1) {
            closesocket(c);
            expect_eof(s, "end of stream (sequence of 20)");
            closesocket(s);
        } else {
            closesocket(s);
            expect_eof(c, "end of stream (sequence of 20)");
            closesocket(c);
        }
    }
    closesocket(l);
    ok("20 connections opened and closed in sequence");
}

static volatile LONG g_conn_count;
static HANDLE g_all_connected;
static struct sockaddr_in g_par_addr;

static DWORD WINAPI par_client(void *p)
{
    int id = (int)(INT_PTR)p;
    SOCKET c = tcp_sock();
    char m[32], r[32];
    int n = snprintf(m, sizeof m, "parallel client %d", id);
    tcp_connect(c, &g_par_addr, "connect (8 at the same time)");

    if (InterlockedIncrement(&g_conn_count) == 8) {
        SetEvent(g_all_connected);
    }

    if (WaitForSingleObject(g_all_connected, 20000) != WAIT_OBJECT_0) {
        fail("8 connections at the same time", "8 connected", "%ld", g_conn_count);
    }

    send_str(c, m, "send (8 at the same time)");
    recv_exact(c, r, (size_t)n, "echo (8 at the same time)");

    if (memcmp(r, m, (size_t)n) != 0) {
        fail("echo (8 at the same time)", m, "other bytes");
    }

    need(shutdown(c, SD_SEND) == 0, "shutdown (8 at the same time)");
    expect_eof(c, "end of stream (8 at the same time)");
    closesocket(c);
    return 0;
}

static void t_parallel(void)
{
    SOCKET l = tcp_listen(INADDR_LOOPBACK, 0, 16);
    HANDLE cl[8], sv[8];
    int i;
    step("8 connections at the same time");
    g_par_addr = local_addr(l);
    g_conn_count = 0;
    g_all_connected = CreateEventA(NULL, TRUE, FALSE, NULL);
    for (i = 0; i < 8; i++) {
        cl[i] = spawn(par_client, (void *)(INT_PTR)i);
    }
    for (i = 0; i < 8; i++) {
        SOCKET s = accept(l, NULL, NULL);
        need(s != INVALID_SOCKET, "accept (8 at the same time)");
        sv[i] = spawn(echo_thread, (void *)s);
    }
    for (i = 0; i < 8; i++) {
        join(cl[i], 30000, "client thread (8 at the same time)");
    }
    for (i = 0; i < 8; i++) {
        join(sv[i], 30000, "server thread (8 at the same time)");
    }
    CloseHandle(g_all_connected);
    closesocket(l);
    ok("8 connections open at the same time with echo");
}

/* A TCP socket bound to 127.0.0.1:<port> that does not listen: connecting
   to that port is refused, and no other program can take the port. */
static SOCKET closed_port(struct sockaddr_in *a)
{
    SOCKET b = tcp_sock();
    struct sockaddr_in x = sin4(INADDR_LOOPBACK, 0);
    need(bind(b, (struct sockaddr *)&x, sizeof x) == 0, "bind (closed port)");
    *a = local_addr(b);
    return b;
}

static void t_refused(void)
{
    struct sockaddr_in a;
    SOCKET b = closed_port(&a), c = tcp_sock();
    double t0 = now_s();
    step("connect to a closed port");
    need_err(connect(c, (struct sockaddr *)&a, sizeof a) == SOCKET_ERROR, WSAECONNREFUSED,
             "connect to a port nobody listens on");
    info("refused connect took %.3f s", now_s() - t0);
    closesocket(c);
    closesocket(b);
    ok("connect to a closed port: WSAECONNREFUSED");
}

static void t_nonblocking(void)
{
    SOCKET l = tcp_listen(INADDR_LOOPBACK, 0, 4), c, s, b;
    struct sockaddr_in a = local_addr(l), ca;
    fd_set w, x;
    struct timeval tv;
    int r, err, len;
    char ch;
    double t0;

    step("non-blocking connect");
    c = tcp_sock();
    set_nb(c, 1);

    r = connect(c, (struct sockaddr *)&a, sizeof a);
    if (r == 0) {
        fail("non-blocking connect", E(WSAEWOULDBLOCK), "0 (connected at once)");
    }

    if (WSAGetLastError() != WSAEWOULDBLOCK) {
        fail("non-blocking connect", E(WSAEWOULDBLOCK), "%s", E(WSAGetLastError()));
    }

    FD_ZERO(&w);
    FD_ZERO(&x);
    FD_SET(c, &w);
    FD_SET(c, &x);
    tv.tv_sec = 10;
    tv.tv_usec = 0;

    r = select(0, NULL, &w, &x, &tv);
    if (r != 1 || !fdisset(c, &w) || fdisset(c, &x)) {
        fail("select after a non-blocking connect", "1, socket in the write set only",
             "%d, write %d, except %d", r, fdisset(c, &w), fdisset(c, &x));
    }

    err = geti(c, SOL_SOCKET, SO_ERROR, "getsockopt(SO_ERROR)", NULL);
    if (err != 0) {
        fail("SO_ERROR after a successful connect", "0", "%s", E(err));
    }

    s = accept(l, NULL, NULL);
    need(s != INVALID_SOCKET, "accept after a non-blocking connect");
    ok("non-blocking connect completed through select (write set)");

    step("non-blocking recv");
    r = recv(c, &ch, 1, 0);
    need_err(r == SOCKET_ERROR, WSAEWOULDBLOCK, "non-blocking recv without data");
    send_str(s, "z", "send to a non-blocking socket");
    FD_ZERO(&w);
    FD_SET(c, &w);
    tv.tv_sec = 10;
    tv.tv_usec = 0;

    r = select(0, &w, NULL, NULL, &tv);
    if (r != 1) {
        fail("select for read after data arrived", "1", "%d", r);
    }

    r = recv(c, &ch, 1, 0);
    if (r != 1 || ch != 'z') {
        fail("non-blocking recv with data", "1 byte 'z'", "%d", r);
    }

    set_nb(c, 0);
    closesocket(c);
    closesocket(s);
    ok("non-blocking recv: WSAEWOULDBLOCK, then data after select");

    step("failed non-blocking connect");
    b = closed_port(&ca);
    c = tcp_sock();
    set_nb(c, 1);

    r = connect(c, (struct sockaddr *)&ca, sizeof ca);
    if (r == 0) {
        fail("non-blocking connect to a closed port", E(WSAEWOULDBLOCK), "0");
    }

    err = WSAGetLastError();
    if (err != WSAEWOULDBLOCK && err != WSAECONNREFUSED) {
        fail("non-blocking connect to a closed port", E(WSAEWOULDBLOCK), "%s", E(err));
    }

    if (err == WSAEWOULDBLOCK) {
        t0 = now_s();
        FD_ZERO(&w);
        FD_ZERO(&x);
        FD_SET(c, &w);
        FD_SET(c, &x);
        tv.tv_sec = 15;
        tv.tv_usec = 0;

        r = select(0, NULL, &w, &x, &tv);
        if (r != 1 || fdisset(c, &w) || !fdisset(c, &x)) {
            fail("select after a failed non-blocking connect", "1, socket in the except set only",
                 "%d, write %d, except %d", r, fdisset(c, &w), fdisset(c, &x));
        }

        info("failed non-blocking connect reported after %.3f s", now_s() - t0);
        len = sizeof err;
        need(getsockopt(c, SOL_SOCKET, SO_ERROR, (char *)&err, &len) == 0, "getsockopt(SO_ERROR)");

        if (err != WSAECONNREFUSED) {
            fail("SO_ERROR after a failed connect", E(WSAECONNREFUSED), "%s", E(err));
        }
    } else {
        info("non-blocking connect to a closed port failed at once with WSAECONNREFUSED");
    }

    closesocket(c);
    closesocket(b);
    closesocket(l);
    ok("failed non-blocking connect: except set and SO_ERROR WSAECONNREFUSED");
}

static void t_select(void)
{
    enum { NP = 20 };
    SOCKET a[NP], b[NP], q;
    fd_set r, w;
    struct timeval tv;
    int i, n, got;
    double t0, t;

    step("select time-out");
    tv.tv_sec = 0;
    tv.tv_usec = 200000;
    need_err(select(0, NULL, NULL, NULL, &tv) == SOCKET_ERROR, WSAEINVAL,
             "select with three empty sets");
    tcp_pair(&q, &a[0]);
    FD_ZERO(&r);
    FD_SET(q, &r);
    tv.tv_sec = 0;
    tv.tv_usec = 200000;
    t0 = now_s();
    n = select(0, &r, NULL, NULL, &tv);
    t = (now_s() - t0) * 1000;

    if (n != 0) {
        fail("select time-out", "0", "%d", n);
    }

    if (r.fd_count != 0) {
        fail("read set after select time-out", "an empty set", "%u sockets", r.fd_count);
    }

    if (t < 150 || t > 1500) {
        fail("select time-out of 200 ms", "150 to 1500 ms", "%.0f ms", t);
    }

    info("select time-out of 200 ms took %.1f ms", t);
    closesocket(q);
    closesocket(a[0]);
    ok("select time-out of 200 ms");

    step("select on many sockets");
    for (i = 0; i < NP; i++) {
        tcp_pair(&a[i], &b[i]);
    }
    for (i = 0; i < NP; i += 2) {
        send_str(b[i], "r", "send (select on many sockets)");
    }
    /* Wait until all 10 data bytes have arrived; no other socket may be readable. */
    t0 = now_s();
    for (;;) {
        FD_ZERO(&r);
        for (i = 0; i < NP; i++) {
            FD_SET(a[i], &r);
        }
        tv.tv_sec = 2;
        tv.tv_usec = 0;

        n = select(0, &r, NULL, NULL, &tv);
        if (n == SOCKET_ERROR) {
            fail("select on 20 sockets", "success", "%s", E(WSAGetLastError()));
        }

        for (i = 1; i < NP; i += 2) {
            if (fdisset(a[i], &r)) {
                fail("select on 20 sockets", "no data on odd sockets", "socket %d readable", i);
            }
        }

        if (n == NP / 2) {
            break;
        }

        if (now_s() - t0 > 5) {
            fail("select on 20 sockets", "10 readable", "%d readable after 5 s", n);
        }

        Sleep(10);
    }
    for (i = 0; i < NP; i += 2) {
        if (!fdisset(a[i], &r)) {
            fail("select on 20 sockets", "even sockets readable", "socket %d not set", i);
        }
    }
    FD_ZERO(&r);
    FD_ZERO(&w);
    for (i = 0; i < NP; i++) {
        FD_SET(a[i], &r);
        FD_SET(a[i], &w);
    }
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    n = select(0, &r, &w, NULL, &tv);

    got = (int)w.fd_count;
    if (n != NP / 2 + NP || got != NP || r.fd_count != NP / 2) {
        fail("select with read and write sets on 20 sockets", "30 (10 readable + 20 writable)",
             "%d (%u readable, %d writable)", n, r.fd_count, got);
    }

    for (i = 0; i < NP; i++) {
        closesocket(a[i]);
        closesocket(b[i]);
    }
    ok("select on 20 sockets with readability and writability");
}

static void t_options(void)
{
    SOCKET c, s, l, l2, x;
    char b[16];
    DWORD ms;
    int len, v, k, e;
    u_long avail;
    double t0, t;
    struct linger lg;
    struct sockaddr_in a, ca;

    step("SO_RCVTIMEO");
    tcp_pair(&c, &s);
    set_rcvtimeo(c, 300);
    ms = 0;
    len = sizeof ms;
    need(getsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (char *)&ms, &len) == 0, "getsockopt(SO_RCVTIMEO)");

    if (ms != 300) {
        fail("SO_RCVTIMEO read back", "300", "%lu", ms);
    }

    t0 = now_s();
    k = recv(c, b, 1, 0);
    t = (now_s() - t0) * 1000;
    need_err(k == SOCKET_ERROR, WSAETIMEDOUT, "recv with SO_RCVTIMEO 300 ms");

    if (t < 200 || t > 3000) {
        fail("SO_RCVTIMEO 300 ms", "200 to 3000 ms", "%.0f ms", t);
    }

    info("recv with SO_RCVTIMEO 300 ms returned after %.1f ms", t);
    closesocket(c);
    closesocket(s);
    ok("SO_RCVTIMEO: WSAETIMEDOUT");

    step("MSG_PEEK and FIONREAD");
    tcp_pair(&c, &s);
    avail = 99;
    need(ioctlsocket(c, FIONREAD, &avail) == 0, "ioctlsocket(FIONREAD)");

    if (avail != 0) {
        fail("FIONREAD without data", "0", "%lu", avail);
    }

    send_str(s, "peekdata", "send (MSG_PEEK)");
    t0 = now_s();
    do {
        need(ioctlsocket(c, FIONREAD, &avail) == 0, "ioctlsocket(FIONREAD)");

        if (avail < 8) {
            Sleep(5);
        }
    } while (avail < 8 && now_s() - t0 < 5);

    if (avail != 8) {
        fail("FIONREAD after 8 bytes were sent", "8", "%lu", avail);
    }

    memset(b, 0, sizeof b);

    k = recv(c, b, sizeof b, MSG_PEEK);
    if (k != 8 || memcmp(b, "peekdata", 8) != 0) {
        fail("recv(MSG_PEEK)", "8 bytes \"peekdata\"", "%d bytes", k);
    }

    need(ioctlsocket(c, FIONREAD, &avail) == 0, "ioctlsocket(FIONREAD)");

    if (avail != 8) {
        fail("FIONREAD after MSG_PEEK", "8", "%lu", avail);
    }

    memset(b, 0, sizeof b);

    k = recv(c, b, 4, 0);
    if (k != 4 || memcmp(b, "peek", 4) != 0) {
        fail("recv after MSG_PEEK", "4 bytes \"peek\"", "%d bytes", k);
    }

    need(ioctlsocket(c, FIONREAD, &avail) == 0, "ioctlsocket(FIONREAD)");

    if (avail != 4) {
        fail("FIONREAD after reading 4 of 8 bytes", "4", "%lu", avail);
    }

    recv_exact(c, b, 4, "recv of the rest");

    if (memcmp(b, "data", 4) != 0) {
        fail("recv of the rest", "\"data\"", "other bytes");
    }

    ok("MSG_PEEK and FIONREAD");

    step("TCP_NODELAY");

    v = geti(c, IPPROTO_TCP, TCP_NODELAY, "getsockopt(TCP_NODELAY)", &len);
    if (v != 0) {
        fail("TCP_NODELAY default", "0", "%d", v);
    }

    seti(c, IPPROTO_TCP, TCP_NODELAY, 1, "setsockopt(TCP_NODELAY, 1)");

    v = geti(c, IPPROTO_TCP, TCP_NODELAY, "getsockopt(TCP_NODELAY)", &len);
    if (v == 0) {
        fail("TCP_NODELAY read back", "nonzero", "0");
    }

    info("getsockopt(TCP_NODELAY) after setting 1: value %d, optlen %d", v, len);
    seti(c, IPPROTO_TCP, TCP_NODELAY, 0, "setsockopt(TCP_NODELAY, 0)");

    v = geti(c, IPPROTO_TCP, TCP_NODELAY, "getsockopt(TCP_NODELAY)", &len);
    if (v != 0) {
        fail("TCP_NODELAY read back after clearing", "0", "%d", v);
    }

    ok("TCP_NODELAY set and read back");

    step("SO_RCVBUF/SO_SNDBUF");
    info("default SO_RCVBUF %d, SO_SNDBUF %d",
         geti(c, SOL_SOCKET, SO_RCVBUF, "getsockopt(SO_RCVBUF)", NULL),
         geti(c, SOL_SOCKET, SO_SNDBUF, "getsockopt(SO_SNDBUF)", NULL));
    {
        static const int vals[] = {8192, 131072};
        int i;
        for (i = 0; i < 2; i++) {
            int rb, sb;
            seti(c, SOL_SOCKET, SO_RCVBUF, vals[i], "setsockopt(SO_RCVBUF)");
            seti(c, SOL_SOCKET, SO_SNDBUF, vals[i], "setsockopt(SO_SNDBUF)");
            rb = geti(c, SOL_SOCKET, SO_RCVBUF, "getsockopt(SO_RCVBUF)", NULL);
            sb = geti(c, SOL_SOCKET, SO_SNDBUF, "getsockopt(SO_SNDBUF)", NULL);

            if (rb < vals[i] / 2 || rb > vals[i] * 4) {
                fail("SO_RCVBUF read back", "set value / 2 to set value * 4", "%d after setting %d",
                     rb, vals[i]);
            }

            if (sb < vals[i] / 2 || sb > vals[i] * 4) {
                fail("SO_SNDBUF read back", "set value / 2 to set value * 4", "%d after setting %d",
                     sb, vals[i]);
            }

            info("SO_RCVBUF/SO_SNDBUF set to %d read back as %d/%d", vals[i], rb, sb);
        }
    }
    /* The connection still works after the buffer sizes changed. */
    send_str(s, "after", "send after SO_RCVBUF change");
    recv_exact(c, b, 5, "recv after SO_RCVBUF change");
    closesocket(c);
    closesocket(s);
    ok("SO_RCVBUF/SO_SNDBUF set and read back");

    step("SO_REUSEADDR and WSAEADDRINUSE");
    l = tcp_listen(INADDR_LOOPBACK, 0, 4);
    a = local_addr(l);
    x = tcp_sock();
    need_err(bind(x, (struct sockaddr *)&a, sizeof a) == SOCKET_ERROR, WSAEADDRINUSE,
             "bind to a port in use");
    closesocket(x);
    /* Leave a connection in TIME_WAIT on the listening port: the accepted side closes first. */
    c = tcp_sock();
    tcp_connect(c, &a, "connect (SO_REUSEADDR)");
    s = accept(l, NULL, NULL);
    need(s != INVALID_SOCKET, "accept (SO_REUSEADDR)");
    closesocket(s);
    expect_eof(c, "end of stream (SO_REUSEADDR)");
    closesocket(c);
    closesocket(l);
    x = tcp_sock();
    e = bind(x, (struct sockaddr *)&a, sizeof a) == 0 ? 0 : WSAGetLastError();
    info("bind without SO_REUSEADDR to a port with a TIME_WAIT connection: %s",
         e ? E(e) : "success");
    closesocket(x);
    x = tcp_sock();
    seti(x, SOL_SOCKET, SO_REUSEADDR, 1, "setsockopt(SO_REUSEADDR)");

    v = geti(x, SOL_SOCKET, SO_REUSEADDR, "getsockopt(SO_REUSEADDR)", NULL);
    if (v == 0) {
        fail("SO_REUSEADDR read back", "nonzero", "0");
    }

    need(bind(x, (struct sockaddr *)&a, sizeof a) == 0,
         "bind with SO_REUSEADDR after the previous listener closed");
    need(listen(x, 4) == 0, "listen with SO_REUSEADDR");
    l2 = tcp_sock();
    seti(l2, SOL_SOCKET, SO_REUSEADDR, 1, "setsockopt(SO_REUSEADDR)");
    e = bind(l2, (struct sockaddr *)&a, sizeof a) == 0 ? 0 : WSAGetLastError();
    info("bind with SO_REUSEADDR to a port another socket listens on: %s", e ? E(e) : "success");
    closesocket(l2);
    closesocket(x);
    ok("SO_REUSEADDR rebind and WSAEADDRINUSE");

    step("SO_LINGER abortive close");
    tcp_pair(&c, &s);
    lg.l_onoff = 1;
    lg.l_linger = 0;
    need(setsockopt(c, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg) == 0,
         "setsockopt(SO_LINGER)");
    memset(&lg, 0x55, sizeof lg);
    len = sizeof lg;
    need(getsockopt(c, SOL_SOCKET, SO_LINGER, (char *)&lg, &len) == 0, "getsockopt(SO_LINGER)");

    if (lg.l_onoff != 1 || lg.l_linger != 0) {
        fail("SO_LINGER read back", "{1, 0}", "{%u, %u}", lg.l_onoff, lg.l_linger);
    }

    send_str(c, "x", "send before abortive close");
    recv_exact(s, b, 1, "recv before abortive close");
    closesocket(c);
    set_rcvtimeo(s, 10000);
    k = recv(s, b, 1, 0);
    need_err(k == SOCKET_ERROR, WSAECONNRESET, "recv after the peer's abortive close");
    k = send(s, "y", 1, 0);
    info("send after the connection was reset: %s",
         k == SOCKET_ERROR ? E(WSAGetLastError()) : "success");
    closesocket(s);
    ok("abortive close with SO_LINGER {1,0}: peer sees WSAECONNRESET");

    step("errors on unconnected sockets");
    c = tcp_sock();
    need_err(send(c, "x", 1, 0) == SOCKET_ERROR, WSAENOTCONN, "send on an unconnected TCP socket");
    need_err(recv(c, b, 1, 0) == SOCKET_ERROR, WSAENOTCONN, "recv on an unconnected TCP socket");
    need_err(listen(c, 1) == SOCKET_ERROR, WSAEINVAL, "listen on an unbound socket");
    ca = sin4(INADDR_LOOPBACK, 0);
    need(bind(c, (struct sockaddr *)&ca, sizeof ca) == 0, "bind");
    need_err(accept(c, NULL, NULL) == INVALID_SOCKET, WSAEINVAL,
             "accept on a socket that does not listen");
    need_err(bind(c, (struct sockaddr *)&ca, sizeof ca) == SOCKET_ERROR, WSAEINVAL,
             "second bind of a socket");
    closesocket(c);
    ok("WSAENOTCONN and WSAEINVAL on unconnected sockets");
}

typedef struct {
    SOCKET s;
    volatile LONG started;
    int rc, err;
} Blocked;

static DWORD WINAPI blocked_recv(void *p)
{
    Blocked *b = (Blocked *)p;
    char c;
    InterlockedExchange(&b->started, 1);
    b->rc = recv(b->s, &c, 1, 0);
    b->err = WSAGetLastError();
    return 0;
}

static DWORD WINAPI blocked_accept(void *p)
{
    Blocked *b = (Blocked *)p;
    SOCKET s;
    InterlockedExchange(&b->started, 1);
    s = accept(b->s, NULL, NULL);
    b->rc = s == INVALID_SOCKET ? SOCKET_ERROR : 0;
    b->err = WSAGetLastError();

    if (s != INVALID_SOCKET) {
        closesocket(s);
    }

    return 0;
}

typedef struct {
    SOCKET s;
    u64 sent;
    int err;
} Sender;

static DWORD WINAPI sender_thread(void *p)
{
    Sender *x = (Sender *)p;
    static u8 b[65536];
    pat_fill(b, 5, 0, sizeof b);
    x->err = 0;
    while (x->sent < (1ull << 30)) {
        int k = send(x->s, (const char *)b, sizeof b, 0);
        if (k == SOCKET_ERROR) {
            x->err = WSAGetLastError();
            break;
        }

        x->sent += (u64)k;
    }
    return 0;
}

static void t_close_races(void)
{
    SOCKET c, s, l;
    Blocked b;
    Sender x;
    HANDLE h;
    u8 *buf;

    step("closesocket during a blocked recv");
    tcp_pair(&c, &s);
    memset(&b, 0, sizeof b);
    b.s = c;
    h = spawn(blocked_recv, &b);
    while (!b.started) {
        Sleep(1);
    }
    Sleep(300);
    closesocket(c);

    if (WaitForSingleObject(h, 10000) != WAIT_OBJECT_0) {
        fail("closesocket during a blocked recv", "recv returns", "recv still blocked after 10 s");
    }

    CloseHandle(h);

    if (b.rc != SOCKET_ERROR) {
        fail("closesocket during a blocked recv", "SOCKET_ERROR from recv", "%d", b.rc);
    }

    info("recv blocked during closesocket returned %s", E(b.err));
    closesocket(s);
    ok("closesocket during a blocked recv: recv returns an error");

    step("closesocket during a blocked accept");
    l = tcp_listen(INADDR_LOOPBACK, 0, 4);
    memset(&b, 0, sizeof b);
    b.s = l;
    h = spawn(blocked_accept, &b);
    while (!b.started) {
        Sleep(1);
    }
    Sleep(300);
    closesocket(l);

    if (WaitForSingleObject(h, 10000) != WAIT_OBJECT_0) {
        fail("closesocket during a blocked accept", "accept returns",
             "accept still blocked after 10 s");
    }

    CloseHandle(h);

    if (b.rc != SOCKET_ERROR) {
        fail("closesocket during a blocked accept", "INVALID_SOCKET from accept", "a socket");
    }

    info("accept blocked during closesocket returned %s", E(b.err));
    ok("closesocket during a blocked accept: accept returns an error");

    step("peer closes while data is being sent");
    tcp_pair(&c, &s);
    memset(&x, 0, sizeof x);
    x.s = c;
    h = spawn(sender_thread, &x);
    buf = (u8 *)malloc(102400);
    recv_exact(s, buf, 102400, "recv of the first 100 KB");

    if (pat_check(buf, 5, 0, 65536) != (size_t)-1) {
        fail("recv of the first 100 KB", "pattern bytes", "other bytes");
    }

    free(buf);
    closesocket(s); /* unread data remains: the peer gets a reset */

    if (WaitForSingleObject(h, 20000) != WAIT_OBJECT_0) {
        fail("send while the peer closes", "send fails", "send still blocked after 20 s");
    }

    CloseHandle(h);

    if (x.err != WSAECONNRESET && x.err != WSAECONNABORTED) {
        fail("send while the peer closes", "WSAECONNRESET or WSAECONNABORTED",
             "%s after %llu bytes", x.err ? E(x.err) : "no error", x.sent);
    }

    info("send after the peer closed returned %s after %llu bytes", E(x.err), x.sent);
    closesocket(c);
    ok("peer closes while data is being sent: send fails");
}

static void t_udp(void)
{
    SOCKET u1 = udp_sock(), u2 = udp_sock(), u3, u4;
    struct sockaddr_in a = sin4(INADDR_LOOPBACK, 0), a1, a2, a3, from, gone;
    int len, k, i;
    char b[9000];
    u8 big[8000], got[8000];

    step("udp sendto/recvfrom");
    need(bind(u1, (struct sockaddr *)&a, sizeof a) == 0, "bind udp 1");
    need(bind(u2, (struct sockaddr *)&a, sizeof a) == 0, "bind udp 2");
    a1 = local_addr(u1);
    a2 = local_addr(u2);
    set_rcvtimeo(u1, 5000);
    set_rcvtimeo(u2, 5000);

    k = sendto(u1, "hello", 5, 0, (struct sockaddr *)&a2, sizeof a2);
    if (k != 5) {
        fail("sendto", "5", "%d (%s)", k, E(WSAGetLastError()));
    }

    len = sizeof from;
    memset(&from, 0, sizeof from);

    k = recvfrom(u2, b, sizeof b, 0, (struct sockaddr *)&from, &len);
    if (k != 5 || memcmp(b, "hello", 5) != 0) {
        fail("recvfrom", "5 bytes \"hello\"", "%d (%s)", k, E(WSAGetLastError()));
    }

    if (len != (int)sizeof from || memcmp(&from, &a1, sizeof from) != 0) {
        fail("recvfrom sender address", astr(&a1), "%s (length %d)", astr(&from), len);
    }

    k = sendto(u2, b, 5, 0, (struct sockaddr *)&from, len);
    if (k != 5) {
        fail("sendto (echo)", "5", "%d", k);
    }

    k = recvfrom(u1, b, sizeof b, 0, NULL, NULL);
    if (k != 5 || memcmp(b, "hello", 5) != 0) {
        fail("recvfrom (echo)", "5 bytes \"hello\"", "%d", k);
    }

    ok("udp sendto/recvfrom echo");
    ok("udp recvfrom reports the sender's address");

    step("udp datagram boundaries");
    for (i = 1; i <= 3; i++) {
        memset(b, '0' + i, (size_t)(10 * i));

        if (sendto(u1, b, 10 * i, 0, (struct sockaddr *)&a2, sizeof a2) != 10 * i) {
            fail("sendto (boundaries)", "success", "%s", E(WSAGetLastError()));
        }
    }
    for (i = 1; i <= 3; i++) {
        k = recvfrom(u2, b, sizeof b, 0, NULL, NULL);
        if (k != 10 * i || b[0] != '0' + i || b[k - 1] != '0' + i) {
            fail("udp datagram boundaries", "datagrams of 10, 20, 30 bytes in order",
                 "%d bytes for datagram %d", k, i);
        }
    }
    ok("udp datagram boundaries kept");

    step("udp 1400 and 8000 byte datagrams");
    for (i = 0; i < 2; i++) {
        int n = i ? 8000 : 1400;
        pat_fill(big, 9 + (u64)i, 0, (size_t)n);

        k = sendto(u1, (const char *)big, n, 0, (struct sockaddr *)&a2, sizeof a2);
        if (k != n) {
            fail("sendto of a large datagram", "the full size", "%d for %d (%s)", k, n,
                 E(WSAGetLastError()));
        }

        k = recvfrom(u2, (char *)got, sizeof got, 0, NULL, NULL);
        if (k != n) {
            fail("recvfrom of a large datagram", "the full size", "%d for %d (%s)", k, n,
                 E(WSAGetLastError()));
        }

        if (memcmp(got, big, (size_t)n) != 0) {
            fail("recvfrom of a large datagram", "the bytes sent", "other bytes (%d)", n);
        }
    }
    ok("udp 1400 and 8000 byte datagrams");

    step("udp WSAEMSGSIZE");
    pat_fill(big, 11, 0, 1000);
    sendto(u1, (const char *)big, 1000, 0, (struct sockaddr *)&a2, sizeof a2);
    sendto(u1, "next", 4, 0, (struct sockaddr *)&a2, sizeof a2);
    memset(got, 0, 200);
    k = recvfrom(u2, (char *)got, 100, 0, NULL, NULL);
    need_err(k == SOCKET_ERROR, WSAEMSGSIZE, "recvfrom of 1000 bytes into a 100-byte buffer");

    if (memcmp(got, big, 100) != 0) {
        fail("buffer after WSAEMSGSIZE", "the first 100 bytes of the datagram", "other bytes");
    }

    if (got[100] != 0) {
        fail("buffer after WSAEMSGSIZE", "no write past 100 bytes", "byte 100 written");
    }

    k = recvfrom(u2, b, sizeof b, 0, NULL, NULL);
    if (k != 4 || memcmp(b, "next", 4) != 0) {
        fail("datagram after WSAEMSGSIZE", "\"next\" (rest of the large one discarded)", "%d bytes",
             k);
    }

    ok("udp datagram larger than the buffer: WSAEMSGSIZE");

    step("connected udp socket");
    u3 = udp_sock();
    set_rcvtimeo(u3, 5000);
    need(connect(u3, (struct sockaddr *)&a2, sizeof a2) == 0, "connect (udp)");

    a3 = local_addr(u3);
    if (a3.sin_port == 0) {
        fail("getsockname of a connected udp socket", "a port", "0");
    }

    len = sizeof from;
    need(getpeername(u3, (struct sockaddr *)&from, &len) == 0, "getpeername (udp)");

    if (memcmp(&from, &a2, sizeof from) != 0) {
        fail("getpeername (udp)", astr(&a2), "%s", astr(&from));
    }

    if (send(u3, "conn", 4, 0) != 4) {
        fail("send on a connected udp socket", "4", "%s", E(WSAGetLastError()));
    }

    len = sizeof from;

    k = recvfrom(u2, b, sizeof b, 0, (struct sockaddr *)&from, &len);
    if (k != 4 || memcmp(&from, &a3, sizeof from) != 0) {
        fail("recvfrom from a connected udp socket", astr(&a3), "%d bytes from %s", k, astr(&from));
    }

    sendto(u1, "stranger", 8, 0, (struct sockaddr *)&a3, sizeof a3); /* must be dropped */
    Sleep(50);
    sendto(u2, "peer", 4, 0, (struct sockaddr *)&a3, sizeof a3);

    k = recv(u3, b, sizeof b, 0);
    if (k != 4 || memcmp(b, "peer", 4) != 0) {
        fail("connected udp socket", "only datagrams from the connected peer", "%d bytes \"%.*s\"",
             k, k > 0 ? k : 0, b);
    }

    ok("connected udp socket: send/recv, other senders filtered");

    step("udp send to a closed port");
    u4 = udp_sock();
    gone = sin4(INADDR_LOOPBACK, 0);
    need(bind(u4, (struct sockaddr *)&gone, sizeof gone) == 0, "bind (closed udp port)");
    gone = local_addr(u4);
    closesocket(u4);
    u4 = udp_sock();
    set_rcvtimeo(u4, 500);
    sendto(u4, "x", 1, 0, (struct sockaddr *)&gone, sizeof gone);
    k = recvfrom(u4, b, sizeof b, 0, NULL, NULL);
    info("recvfrom after a datagram to a closed udp port: %s",
         k == SOCKET_ERROR ? E(WSAGetLastError()) : "data");
    closesocket(u4);

    closesocket(u1);
    closesocket(u2);
    closesocket(u3);
}

static int wait_revents(WSAPOLLFD *f, int n, const SHORT *want, int ms)
{
    double t0 = now_s();
    for (;;) {
        int i, r = WSAPoll(f, (ULONG)n, 200), good = 1;

        if (r == SOCKET_ERROR) {
            fail("WSAPoll", "success", "%s", E(WSAGetLastError()));
        }

        for (i = 0; i < n; i++) {
            if ((f[i].revents & want[i]) != want[i]) {
                good = 0;
            }
        }

        if (good) {
            return r;
        }

        if ((now_s() - t0) * 1000 > ms) {
            return -1;
        }

        Sleep(10);
    }
}

static void t_poll(void)
{
    SOCKET l, k, a1, b1, a2, b2, a3, b3, a4, b4, u, gone;
    struct sockaddr_in la, ua = sin4(INADDR_LOOPBACK, 0);
    WSAPOLLFD f[7];
    static const SHORT want[6] = {POLLRDNORM, POLLRDNORM, POLLWRNORM, 0, POLLHUP, POLLRDNORM};
    int r;
    double t0;

    step("WSAPoll");
    l = tcp_listen(INADDR_LOOPBACK, 0, 4);
    la = local_addr(l);
    k = tcp_sock();
    tcp_connect(k, &la, "connect (WSAPoll listener)");
    tcp_pair(&a1, &b1);
    tcp_pair(&a2, &b2);
    tcp_pair(&a3, &b3);
    tcp_pair(&a4, &b4);
    send_str(b1, "x", "send (WSAPoll)");
    need(shutdown(b4, SD_SEND) == 0, "shutdown (WSAPoll)");
    u = udp_sock();
    need(bind(u, (struct sockaddr *)&ua, sizeof ua) == 0, "bind (WSAPoll udp)");
    ua = local_addr(u);
    sendto(u, "d", 1, 0, (struct sockaddr *)&ua, sizeof ua);

    memset(f, 0, sizeof f);
    f[0].fd = l;
    f[0].events = POLLRDNORM;
    f[1].fd = a1;
    f[1].events = POLLRDNORM;
    f[2].fd = a2;
    f[2].events = POLLWRNORM;
    f[3].fd = a3;
    f[3].events = POLLRDNORM;
    f[4].fd = a4;
    f[4].events = POLLRDNORM;
    f[5].fd = u;
    f[5].events = POLLRDNORM;

    r = wait_revents(f, 6, want, 5000);
    if (r < 0) {
        fail("WSAPoll on a mixed set",
             "listener RDNORM, data RDNORM, WRNORM, none, HUP, udp RDNORM",
             "revents %x %x %x %x %x %x", f[0].revents, f[1].revents, f[2].revents, f[3].revents,
             f[4].revents, f[5].revents);
    }

    if (f[3].revents != 0) {
        fail("WSAPoll on a quiet socket", "revents 0", "%x", f[3].revents);
    }

    if (r != 5) {
        fail("WSAPoll return value", "5 (sockets with events)", "%d", r);
    }

    info("WSAPoll revents: listener %x, data %x, writable %x, quiet %x, peer shut down %x, udp %x",
         f[0].revents, f[1].revents, f[2].revents, f[3].revents, f[4].revents, f[5].revents);
    ok("WSAPoll on a mixed set of listening, tcp and udp sockets");

    f[0].fd = a3;
    f[0].events = POLLRDNORM;
    f[0].revents = 0x7777;
    t0 = now_s();
    r = WSAPoll(f, 1, 200);
    t0 = (now_s() - t0) * 1000;

    if (r != 0 || f[0].revents != 0) {
        fail("WSAPoll time-out", "0 and revents 0", "%d and revents %x", r, f[0].revents);
    }

    if (t0 < 150 || t0 > 1500) {
        fail("WSAPoll time-out of 200 ms", "150 to 1500 ms", "%.0f ms", t0);
    }

    gone = tcp_sock();
    closesocket(gone);
    f[0].fd = gone;
    f[0].events = POLLRDNORM;
    f[0].revents = 0;
    r = WSAPoll(f, 1, 0);
    info("WSAPoll on a closed socket handle: return %d, revents %x", r, f[0].revents);
    ok("WSAPoll time-out of 200 ms");

    closesocket(l);
    closesocket(k);
    closesocket(a1);
    closesocket(b1);
    closesocket(a2);
    closesocket(b2);
    closesocket(a3);
    closesocket(b3);
    closesocket(a4);
    closesocket(b4);
    closesocket(u);
}

static void enum_events(SOCKET s, WSAEVENT e, WSANETWORKEVENTS *ne, const char *what)
{
    memset(ne, 0, sizeof *ne);
    need(WSAEnumNetworkEvents(s, e, ne) == 0, what);
}

static void t_events(void)
{
    SOCKET l, c, s, c2, s2;
    WSAEVENT ev[2];
    WSANETWORKEVENTS ne;
    struct sockaddr_in la;
    DWORD r;
    char b[8];
    struct linger lg;
    double t0;

    step("WSAEventSelect");
    ev[0] = WSACreateEvent();
    ev[1] = WSACreateEvent();
    need(ev[0] != WSA_INVALID_EVENT && ev[1] != WSA_INVALID_EVENT, "WSACreateEvent");
    l = tcp_listen(INADDR_LOOPBACK, 0, 4);
    la = local_addr(l);
    need(WSAEventSelect(l, ev[0], FD_ACCEPT) == 0, "WSAEventSelect(FD_ACCEPT)");

    r = WSAWaitForMultipleEvents(2, ev, FALSE, 100, FALSE);
    if (r != WSA_WAIT_TIMEOUT) {
        fail("WSAWaitForMultipleEvents without events", "WSA_WAIT_TIMEOUT (258)", "%lu", r);
    }

    c = tcp_sock();
    tcp_connect(c, &la, "connect (WSAEventSelect)");

    r = WSAWaitForMultipleEvents(1, ev, FALSE, 5000, FALSE);
    if (r != WSA_WAIT_EVENT_0) {
        fail("WSAWaitForMultipleEvents for FD_ACCEPT", "WSA_WAIT_EVENT_0", "%lu", r);
    }

    enum_events(l, ev[0], &ne, "WSAEnumNetworkEvents (listener)");

    if (!(ne.lNetworkEvents & FD_ACCEPT) || ne.iErrorCode[FD_ACCEPT_BIT] != 0) {
        fail("WSAEnumNetworkEvents (listener)", "FD_ACCEPT with error 0", "events %lx, error %d",
             ne.lNetworkEvents, ne.iErrorCode[FD_ACCEPT_BIT]);
    }

    if (WSAWaitForMultipleEvents(1, ev, FALSE, 0, FALSE) != WSA_WAIT_TIMEOUT) {
        fail("event after WSAEnumNetworkEvents", "reset", "still signalled");
    }

    s = accept(l, NULL, NULL);
    need(s != INVALID_SOCKET, "accept (WSAEventSelect)");
    ok("WSAEventSelect FD_ACCEPT");

    need(WSAEventSelect(s, ev[1], FD_READ | FD_CLOSE) == 0, "WSAEventSelect(FD_READ | FD_CLOSE)");

    r = WSAWaitForMultipleEvents(2, ev, FALSE, 100, FALSE);
    if (r != WSA_WAIT_TIMEOUT) {
        fail("WSAWaitForMultipleEvents before data", "WSA_WAIT_TIMEOUT (258)", "%lu", r);
    }

    send_str(c, "evt1", "send (FD_READ)");

    r = WSAWaitForMultipleEvents(2, ev, FALSE, 5000, FALSE);
    if (r != WSA_WAIT_EVENT_0 + 1) {
        fail("WSAWaitForMultipleEvents for FD_READ", "WSA_WAIT_EVENT_0 + 1", "%lu", r);
    }

    enum_events(s, ev[1], &ne, "WSAEnumNetworkEvents (FD_READ)");

    if (!(ne.lNetworkEvents & FD_READ) || ne.iErrorCode[FD_READ_BIT] != 0) {
        fail("WSAEnumNetworkEvents", "FD_READ with error 0", "events %lx", ne.lNetworkEvents);
    }

    t0 = now_s();
    {
        int got = 0;
        while (got < 4) {
            int k = recv(s, b + got, 4 - got, 0);
            if (k > 0) {
                got += k;
            } else if (k == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK &&
                       now_s() - t0 < 5) {
                Sleep(5);
            } else {
                fail("recv after FD_READ", "4 bytes", "%d (%s)", k, E(WSAGetLastError()));
            }
        }
    }

    if (memcmp(b, "evt1", 4) != 0) {
        fail("recv after FD_READ", "\"evt1\"", "other bytes");
    }

    send_str(c, "evt2", "second send (FD_READ)");

    r = WSAWaitForMultipleEvents(1, &ev[1], FALSE, 5000, FALSE);
    if (r != WSA_WAIT_EVENT_0) {
        fail("second FD_READ after recv re-enabled it", "WSA_WAIT_EVENT_0", "%lu", r);
    }

    enum_events(s, ev[1], &ne, "WSAEnumNetworkEvents (second FD_READ)");

    if (!(ne.lNetworkEvents & FD_READ)) {
        fail("second FD_READ", "FD_READ", "events %lx", ne.lNetworkEvents);
    }

    Sleep(20);

    if (recv(s, b, 4, 0) != 4) {
        fail("recv after the second FD_READ", "4 bytes", "%s", E(WSAGetLastError()));
    }

    ok("WSAEventSelect FD_READ");

    closesocket(c);

    r = WSAWaitForMultipleEvents(1, &ev[1], FALSE, 5000, FALSE);
    if (r != WSA_WAIT_EVENT_0) {
        fail("WSAWaitForMultipleEvents for FD_CLOSE", "WSA_WAIT_EVENT_0", "%lu", r);
    }

    enum_events(s, ev[1], &ne, "WSAEnumNetworkEvents (FD_CLOSE)");

    if (!(ne.lNetworkEvents & FD_CLOSE) || ne.iErrorCode[FD_CLOSE_BIT] != 0) {
        fail("FD_CLOSE after a graceful close", "FD_CLOSE with error 0", "events %lx, error %d",
             ne.lNetworkEvents, ne.iErrorCode[FD_CLOSE_BIT]);
    }

    if (recv(s, b, 1, 0) != 0) {
        fail("recv after FD_CLOSE", "0", "%s", E(WSAGetLastError()));
    }

    closesocket(s);
    ok("WSAEventSelect FD_CLOSE after a graceful close");

    /* FD_CLOSE after an abortive close. */
    c2 = tcp_sock();
    tcp_connect(c2, &la, "connect (FD_CLOSE abortive)");
    r = WSAWaitForMultipleEvents(1, ev, FALSE, 5000, FALSE);
    enum_events(l, ev[0], &ne, "WSAEnumNetworkEvents (listener)");
    s2 = accept(l, NULL, NULL);
    need(s2 != INVALID_SOCKET, "accept (FD_CLOSE abortive)");
    need(WSAEventSelect(s2, ev[1], FD_CLOSE) == 0, "WSAEventSelect(FD_CLOSE)");
    lg.l_onoff = 1;
    lg.l_linger = 0;
    need(setsockopt(c2, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof lg) == 0,
         "setsockopt(SO_LINGER)");
    closesocket(c2);

    r = WSAWaitForMultipleEvents(1, &ev[1], FALSE, 5000, FALSE);
    if (r != WSA_WAIT_EVENT_0) {
        fail("FD_CLOSE after an abortive close", "WSA_WAIT_EVENT_0", "%lu", r);
    }

    enum_events(s2, ev[1], &ne, "WSAEnumNetworkEvents (abortive FD_CLOSE)");

    if (!(ne.lNetworkEvents & FD_CLOSE) || ne.iErrorCode[FD_CLOSE_BIT] == 0) {
        fail("FD_CLOSE after an abortive close", "FD_CLOSE with an error code",
             "events %lx, error %d", ne.lNetworkEvents, ne.iErrorCode[FD_CLOSE_BIT]);
    }

    info("FD_CLOSE error code after an abortive close: %s", E(ne.iErrorCode[FD_CLOSE_BIT]));
    closesocket(s2);
    closesocket(l);
    need(WSAResetEvent(ev[0]) == TRUE, "WSAResetEvent");
    need(WSACloseEvent(ev[0]) == TRUE && WSACloseEvent(ev[1]) == TRUE, "WSACloseEvent");
    ok("WSAEventSelect FD_CLOSE after an abortive close");
}

static void t_names(void)
{
    struct addrinfo h, *res, *p;
    int r, found, n;
    char name[300], buf[INET_ADDRSTRLEN];
    struct in_addr ia;
    static const char *bad[] = {"1.2.3", "1.2.3.256", "a.b.c.d", "", "1.2.3.4.5", " 1.2.3.4"};
    int i;

    step("getaddrinfo");
    memset(&h, 0, sizeof h);
    h.ai_family = AF_INET;
    h.ai_socktype = SOCK_STREAM;
    res = NULL;

    r = getaddrinfo("localhost", "80", &h, &res);
    if (r != 0) {
        fail("getaddrinfo(\"localhost\", \"80\", AF_INET)", "0", "%s", E(r));
    }

    found = 0;
    for (p = res; p; p = p->ai_next) {
        struct sockaddr_in *a = (struct sockaddr_in *)p->ai_addr;
        if (p->ai_family != AF_INET || p->ai_addrlen != sizeof *a || !a ||
            a->sin_family != AF_INET) {
            fail("getaddrinfo(\"localhost\") entry", "AF_INET with a 16-byte address",
                 "family %d, length %d", p->ai_family, (int)p->ai_addrlen);
        }

        if (p->ai_socktype != SOCK_STREAM) {
            fail("getaddrinfo(\"localhost\") socket type", "SOCK_STREAM", "%d", p->ai_socktype);
        }

        if (a->sin_addr.s_addr == htonl(INADDR_LOOPBACK) && a->sin_port == htons(80)) {
            found = 1;
        }
    }

    if (!found) {
        fail("getaddrinfo(\"localhost\", \"80\")", "127.0.0.1:80", "no such entry");
    }

    info("getaddrinfo(\"localhost\") first entry: protocol %d", res->ai_protocol);
    freeaddrinfo(res);
    ok("getaddrinfo(\"localhost\")");

    h.ai_socktype = SOCK_DGRAM;
    h.ai_flags = AI_NUMERICHOST;
    res = NULL;

    r = getaddrinfo("10.1.2.3", "8080", &h, &res);
    if (r != 0) {
        fail("getaddrinfo(\"10.1.2.3\", \"8080\")", "0", "%s", E(r));
    }

    for (n = 0, p = res; p; p = p->ai_next) {
        n++;
    }

    if (n != 1) {
        fail("getaddrinfo(\"10.1.2.3\", \"8080\", SOCK_DGRAM)", "1 entry", "%d entries", n);
    }

    if (res->ai_socktype != SOCK_DGRAM ||
        ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr != htonl(0x0A010203) ||
        ((struct sockaddr_in *)res->ai_addr)->sin_port != htons(8080)) {
        fail("getaddrinfo(\"10.1.2.3\", \"8080\")", "10.1.2.3:8080 SOCK_DGRAM", "%s type %d",
             astr((struct sockaddr_in *)res->ai_addr), res->ai_socktype);
    }

    freeaddrinfo(res);
    h.ai_socktype = SOCK_STREAM;
    h.ai_flags = AI_PASSIVE;
    res = NULL;

    r = getaddrinfo(NULL, "5000", &h, &res);
    if (r != 0) {
        fail("getaddrinfo(NULL, \"5000\", AI_PASSIVE)", "0", "%s", E(r));
    }

    if (((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr != 0 ||
        ((struct sockaddr_in *)res->ai_addr)->sin_port != htons(5000)) {
        fail("getaddrinfo(NULL, \"5000\", AI_PASSIVE)", "0.0.0.0:5000", "%s",
             astr((struct sockaddr_in *)res->ai_addr));
    }

    freeaddrinfo(res);
    ok("getaddrinfo of a dotted quad with a service number and of AI_PASSIVE");

    h.ai_flags = AI_NUMERICHOST;
    res = NULL;

    r = getaddrinfo("300.1.2.3", "80", &h, &res);
    if (r == 0) {
        fail("getaddrinfo(\"300.1.2.3\", AI_NUMERICHOST)", "failure", "success");
    }

    if (r != WSAHOST_NOT_FOUND) {
        fail("getaddrinfo(\"300.1.2.3\", AI_NUMERICHOST)", E(WSAHOST_NOT_FOUND), "%s", E(r));
    }

    if (res != NULL) {
        fail("result pointer after a failed getaddrinfo", "unchanged (NULL)", "changed");
    }

    ok("getaddrinfo of an invalid numeric host fails with WSAHOST_NOT_FOUND");
    memset(&h, 0, sizeof h);
    h.ai_family = AF_INET6;
    res = NULL;
    r = getaddrinfo("localhost", NULL, &h, &res);
    info("getaddrinfo(\"localhost\", AF_INET6): %s", r ? E(r) : "success");

    if (!r) {
        freeaddrinfo(res);
    }

    step("inet_pton/inet_ntop/inet_addr/inet_ntoa");

    if (inet_pton(AF_INET, "192.168.1.254", &ia) != 1) {
        fail("inet_pton(\"192.168.1.254\")", "1", "0");
    }

    if (memcmp(&ia, "\xC0\xA8\x01\xFE", 4) != 0) {
        fail("inet_pton(\"192.168.1.254\")", "bytes c0 a8 01 fe", "other bytes");
    }

    if (!inet_ntop(AF_INET, &ia, buf, sizeof buf) || strcmp(buf, "192.168.1.254") != 0) {
        fail("inet_ntop", "\"192.168.1.254\"", "\"%s\"", buf);
    }

    if (inet_pton(AF_INET, "255.255.255.255", &ia) != 1 || ia.s_addr != 0xFFFFFFFFu) {
        fail("inet_pton(\"255.255.255.255\")", "1", "0");
    }

    for (i = 0; i < (int)(sizeof bad / sizeof bad[0]); i++) {
        if (inet_pton(AF_INET, bad[i], &ia) != 0) {
            fail("inet_pton of an invalid address", "0", "nonzero for \"%s\"", bad[i]);
        }
    }

    if (inet_ntop(AF_INET, &ia, buf, 8) != NULL) {
        fail("inet_ntop into an 8-byte buffer", "NULL", "a string");
    }

    if (inet_addr("1.2.3.4") != htonl(0x01020304)) {
        fail("inet_addr(\"1.2.3.4\")", "0x04030201", "%08lx", inet_addr("1.2.3.4"));
    }

    if (inet_addr("x.y") != INADDR_NONE) {
        fail("inet_addr(\"x.y\")", "INADDR_NONE", "%08lx", inet_addr("x.y"));
    }

    ia.s_addr = htonl(0x0A00020F);

    if (strcmp(inet_ntoa(ia), "10.0.2.15") != 0) {
        fail("inet_ntoa", "\"10.0.2.15\"", "\"%s\"", inet_ntoa(ia));
    }

    if (htons(0x1234) != 0x3412 || ntohs(0x3412) != 0x1234 || htonl(0x12345678) != 0x78563412 ||
        ntohl(0x78563412) != 0x12345678) {
        fail("htons/htonl/ntohs/ntohl", "byte-swapped values", "other values");
    }

    ok("inet_pton/inet_ntop/inet_addr/inet_ntoa round trips");

    step("gethostname");
    memset(name, 0, sizeof name);

    if (gethostname(name, sizeof name) != 0) {
        fail("gethostname", "0", "%s", E(WSAGetLastError()));
    }

    if (!name[0] || strlen(name) > 255) {
        fail("gethostname", "a name of 1 to 255 characters", "%zu characters", strlen(name));
    }

    need_err(gethostname(name, 1) == SOCKET_ERROR, WSAEFAULT, "gethostname into a 1-byte buffer");
    ok("gethostname");
}

static void t_errors(void)
{
    SOCKET s;
    char b[4];
    step("calls on invalid sockets");
    need_err(send(INVALID_SOCKET, "x", 1, 0) == SOCKET_ERROR, WSAENOTSOCK, "send(INVALID_SOCKET)");
    need_err(closesocket(INVALID_SOCKET) == SOCKET_ERROR, WSAENOTSOCK,
             "closesocket(INVALID_SOCKET)");
    s = tcp_sock();
    need(closesocket(s) == 0, "closesocket");
    need_err(recv(s, b, 1, 0) == SOCKET_ERROR, WSAENOTSOCK, "recv on a closed socket");
    need_err(closesocket(s) == SOCKET_ERROR, WSAENOTSOCK, "second closesocket of a socket");
    ok("calls on invalid sockets: WSAENOTSOCK");
    s = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    info("socket(AF_INET6, SOCK_STREAM): %s",
         s == INVALID_SOCKET ? E(WSAGetLastError()) : "a socket");

    if (s != INVALID_SOCKET) {
        closesocket(s);
    }
}

typedef struct {
    SOCKET s;
    u64 seed, n;
    const char *what;
    int pause_ms;
    size_t step_sz;
} SlowRx;

static DWORD WINAPI slow_rx_thread(void *p)
{
    SlowRx *r = (SlowRx *)p;
    u8 *b = (u8 *)malloc(r->step_sz);
    u64 got = 0;
    while (got < r->n) {
        size_t want = r->n - got < r->step_sz ? (size_t)(r->n - got) : r->step_sz;

        int k = recv(r->s, (char *)b, (int)want, 0);
        if (k == SOCKET_ERROR) {
            fail(r->what, "data", "%s after %llu bytes", E(WSAGetLastError()), got);
        }

        if (k == 0) {
            fail(r->what, "more data", "EOF after %llu of %llu bytes", got, r->n);
        }

        if (pat_check(b, r->seed, got, (size_t)k) != (size_t)-1) {
            fail(r->what, "pattern bytes", "mismatch at offset %llu", got);
        }

        got += (u64)k;

        if (r->pause_ms) {
            Sleep((DWORD)r->pause_ms);
        }
    }
    free(b);
    return 0;
}

static void t_small_sends(void)
{
    int mode;
    for (mode = 0; mode < 2; mode++) {
        SOCKET c, s;
        SlowRx rx;
        HANDLE h;
        u64 total = 0;
        u8 b[64];
        int i;
        step(mode ? "many small sends (TCP_NODELAY)" : "many small sends (Nagle)");
        tcp_pair(&c, &s);

        if (mode) {
            seti(c, IPPROTO_TCP, TCP_NODELAY, 1, "setsockopt(TCP_NODELAY)");
        }

        for (i = 0; i < 2000; i++) {
            total += (u64)((i % 64) + 1);
        }
        rx.s = s;
        rx.seed = 41 + (u64)mode;
        rx.n = total;
        rx.what = "small sends recv";
        rx.pause_ms = 0;
        rx.step_sz = 4096;
        h = spawn(slow_rx_thread, &rx);
        {
            u64 off = 0;
            for (i = 0; i < 2000; i++) {
                size_t k = (size_t)((i % 64) + 1);
                int e;
                pat_fill(b, rx.seed, off, k);

                e = send_all(c, b, k);
                if (e) {
                    fail("small sends", "send success", "%s at msg %d", E(e), i);
                }

                off += k;
            }
        }
        need(shutdown(c, SD_SEND) == 0, "shutdown after small sends");
        join(h, 30000, "small sends recv");
        closesocket(c);
        closesocket(s);
    }
    ok("many small sends (2000 messages, Nagle and TCP_NODELAY)");
}

static void t_slow_receiver(void)
{
    SOCKET c, s;
    SlowRx rx;
    HANDLE h;
    u64 total = 512u * 1024u, sent = 0;
    u8 *b = (u8 *)malloc(16384);
    step("slow receiver (flow control, window update)");
    tcp_pair(&c, &s);
    seti(s, SOL_SOCKET, SO_RCVBUF, 32768, "setsockopt(SO_RCVBUF 32768)");
    seti(c, SOL_SOCKET, SO_SNDBUF, 32768, "setsockopt(SO_SNDBUF 32768)");
    rx.s = s;
    rx.seed = 43;
    rx.n = total;
    rx.what = "slow receiver";
    rx.pause_ms = 5;
    rx.step_sz = 8192;
    h = spawn(slow_rx_thread, &rx);
    while (sent < total) {
        size_t chunk = total - sent < 16384 ? (size_t)(total - sent) : 16384;
        int e;
        pat_fill(b, rx.seed, sent, chunk);

        e = send_all(c, b, chunk);
        if (e) {
            fail("slow receiver send", "send success", "%s after %llu bytes", E(e), sent);
        }

        sent += chunk;
    }
    free(b);
    need(shutdown(c, SD_SEND) == 0, "shutdown (slow receiver)");
    join(h, 60000, "slow receiver");
    closesocket(c);
    closesocket(s);
    ok("slow receiver (512 KB into 32 KB window, pattern checked)");
}

static void t_large_sockbuf(void)
{
    SOCKET l, c, s;
    struct sockaddr_in a;
    int want = 4 * 1024 * 1024, got_r, got_s;
    u64 n = 2u * 1024u * 1024u, done = 0;
    u8 *b = (u8 *)malloc(65536);
    step("socket buffer above 1 MB cap");
    l = tcp_listen(INADDR_LOOPBACK, 0, 4);
    a = local_addr(l);
    seti(l, SOL_SOCKET, SO_RCVBUF, want, "setsockopt(SO_RCVBUF 4 MB)");
    c = tcp_sock();
    seti(c, SOL_SOCKET, SO_SNDBUF, want, "setsockopt(SO_SNDBUF 4 MB)");
    seti(c, SOL_SOCKET, SO_RCVBUF, want, "setsockopt(SO_RCVBUF 4 MB client)");
    got_s = geti(c, SOL_SOCKET, SO_SNDBUF, "getsockopt(SO_SNDBUF 4 MB)", NULL);

    got_r = geti(c, SOL_SOCKET, SO_RCVBUF, "getsockopt(SO_RCVBUF 4 MB)", NULL);
    if (got_s < want || got_r < want) {
        fail("socket buffer above 1 MB", ">= 4194304", "sndbuf %d, rcvbuf %d", got_s, got_r);
    }

    tcp_connect(c, &a, "connect (4 MB buffer)");
    s = accept(l, NULL, NULL);
    need(s != INVALID_SOCKET, "accept (4 MB buffer)");
    /* Send 2 MB before the receiver reads anything: succeeds only with > 1 MB buffered. */
    while (done < n) {
        size_t chunk = n - done < 65536 ? (size_t)(n - done) : 65536;
        int e;
        pat_fill(b, 44, done, chunk);

        e = send_all(c, b, chunk);
        if (e) {
            fail("large sockbuf send", "send success", "%s after %llu bytes", E(e), done);
        }

        done += chunk;
    }
    need(shutdown(c, SD_SEND) == 0, "shutdown (4 MB buffer)");
    done = 0;
    while (done < n) {
        size_t chunk = n - done < 65536 ? (size_t)(n - done) : 65536;

        int k = recv(s, (char *)b, (int)chunk, 0);
        if (k <= 0) {
            fail("large sockbuf recv", "data", "%d (%s) after %llu bytes", k, E(WSAGetLastError()),
                 done);
        }

        if (pat_check(b, 44, done, (size_t)k) != (size_t)-1) {
            fail("large sockbuf recv", "pattern bytes", "mismatch at offset %llu", done);
        }

        done += (u64)k;
    }
    expect_eof(s, "EOF (4 MB buffer)");
    free(b);
    closesocket(c);
    closesocket(s);
    closesocket(l);
    ok("socket buffer 4194304 bytes (2 MB queued without blocking)");
}

static void run_loop(void)
{
    t_basic();
    t_halfclose();
    t_bulk();
    t_small_sends();
    t_slow_receiver();
    t_large_sockbuf();
    t_sequential();
    t_parallel();
    t_refused();
    t_nonblocking();
    t_select();
    t_options();
    t_close_races();
    t_udp();
    t_poll();
    t_events();
    t_names();
    t_errors();
}

/* ================================================================= host */

static struct sockaddr_in g_srv; /* TCP command server of nethost.py */
static unsigned short g_udp_port, g_closed_port;
static u64 g_stall_ms = 2000;
static const char *g_name;

static SOCKET hconn(const char *what)
{
    SOCKET s = tcp_sock();
    tcp_connect(s, &g_srv, what);
    set_rcvtimeo(s, 60000);
    return s;
}

static void hcmd(SOCKET s, const char *what, const char *fmt, ...)
{
    char b[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    send_str(s, b, what);
}

typedef struct {
    int up;
    u64 seed, n;
    const char *what;
    double secs;
} Job;

/* DOWN: the server sends n pattern bytes and closes. UP: the client sends n
   pattern bytes; the server checks them and answers "OK <n>". */
static DWORD WINAPI host_job(void *p)
{
    Job *j = (Job *)p;
    SOCKET s = hconn(j->what);
    Xfer x;
    char b[200], want[64];
    double t0 = now_s();
    memset(&x, 0, sizeof x);
    x.s = s;
    x.seed = j->seed;
    x.n = j->n;
    x.what = j->what;
    hcmd(s, j->what, "%s %llu %llu\n", j->up ? "UP" : "DOWN", j->seed, j->n);

    if (j->up) {
        xfer_thread(&x);
        recv_line(s, b, sizeof b, j->what);
        snprintf(want, sizeof want, "OK %llu", j->n);

        if (strcmp(b, want) != 0) {
            fail(j->what, want, "\"%s\" from the server", b);
        }
    } else {
        x.is_recv = 1;
        x.shut = 1;
        xfer_thread(&x);
    }

    j->secs = now_s() - t0;
    closesocket(s);
    return 0;
}

static void h_echo(int quiet)
{
    SOCKET s = hconn("connect (host echo)");
    char out[4000], in[4000];
    static const int sizes[] = {1, 5, 100, 1460, 4000};
    int i;
    hcmd(s, "host echo", "ECHO\n");
    for (i = 0; i < (quiet ? 1 : 5); i++) {
        int n = quiet ? 16 : sizes[i], e;
        pat_fill((u8 *)out, 17, (u64)i * 100, (size_t)n);

        e = send_all(s, out, (size_t)n);
        if (e) {
            fail("host echo send", "send success", "%s", E(e));
        }

        recv_exact(s, in, (size_t)n, "host echo reply");

        if (memcmp(in, out, (size_t)n) != 0) {
            fail("host echo reply", "the bytes sent", "other bytes");
        }
    }
    need(shutdown(s, SD_SEND) == 0, "shutdown (host echo)");
    expect_eof(s, "end of stream (host echo)");
    closesocket(s);
}

static void h_abort(void)
{
    SOCKET s = hconn("connect (host abort)");
    u8 *b = (u8 *)malloc(65536);
    u64 got = 0, n = 262144;
    int k;
    hcmd(s, "host abort", "ABORT 21 %llu\n", n);
    for (;;) {
        k = recv(s, (char *)b, 65536, 0);
        if (k <= 0) {
            break;
        }

        if (got + (u64)k > n) {
            fail("host abort", "at most 262144 bytes before the reset", "more");
        }

        if (pat_check(b, 21, got, (size_t)k) != (size_t)-1) {
            fail("host abort", "pattern bytes", "other bytes");
        }

        got += (u64)k;
    }

    if (k == 0) {
        fail("recv after the server reset the connection", E(WSAECONNRESET),
             "end of stream (0) after %llu bytes", got);
    }

    if (WSAGetLastError() != WSAECONNRESET) {
        fail("recv after the server reset the connection", E(WSAECONNRESET), "%s",
             E(WSAGetLastError()));
    }

    info("abort: %llu of %llu bytes received before WSAECONNRESET", got, n);
    free(b);
    closesocket(s);
}

static void h_delay(void)
{
    SOCKET s = hconn("connect (host delay)");
    char b[64];
    double t0, t;
    int k;
    set_rcvtimeo(s, 500);
    hcmd(s, "host delay", "DELAY 2500\n");
    t0 = now_s();
    k = recv(s, b, sizeof b, 0);
    t = (now_s() - t0) * 1000;
    need_err(k == SOCKET_ERROR, WSAETIMEDOUT,
             "recv with SO_RCVTIMEO 500 ms, server answers after 2500 ms");

    if (t < 350 || t > 2400) {
        fail("SO_RCVTIMEO 500 ms against the host", "350 to 2400 ms", "%.0f ms", t);
    }

    info("SO_RCVTIMEO 500 ms against the host: %.1f ms", t);
    closesocket(s);
    s = hconn("connect (host delay)");
    set_rcvtimeo(s, 20000);
    hcmd(s, "host delay", "DELAY 300\n");
    recv_line(s, b, sizeof b, "reply after a 300 ms delay");

    if (strcmp(b, "LATE") != 0) {
        fail("reply after a 300 ms delay", "LATE", "\"%s\"", b);
    }

    closesocket(s);
}

static void h_stall(void)
{
    SOCKET s = hconn("connect (host stall)");
    u8 *b;
    u64 sent = 0, total, cap;
    char line[64], want[64];
    fd_set w;
    struct timeval tv;
    int k, r, nwb = 0;
    double t0, t, maxwait = 0;

    /* Non-blocking: send until WSAEWOULDBLOCK, then wait in select. Fix SO_SNDBUF so
       send-buffer auto-tuning does not absorb 2*cap + 1 MB before the stall ends. */
    seti(s, SOL_SOCKET, SO_SNDBUF, 262144, "setsockopt(SO_SNDBUF, host stall)");
    hcmd(s, "host stall", "STALL 31 %llu\n", g_stall_ms);
    t0 = now_s();
    set_nb(s, 1);
    b = (u8 *)malloc(65536);
    for (;;) {
        pat_fill(b, 31, sent, 65536);

        k = send(s, (const char *)b, 65536, 0);
        if (k > 0) {
            sent += (u64)k;
        } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
            break;
        } else {
            fail("non-blocking send to a stalled server", "WSAEWOULDBLOCK", "%s",
                 E(WSAGetLastError()));
        }

        if (sent > (256ull << 20)) {
            fail("non-blocking send to a stalled server", "WSAEWOULDBLOCK",
                 "no error after 256 MB");
        }
    }
    /* Send twice that amount plus 1 MB more, waiting in select after each
       WSAEWOULDBLOCK: this can finish only after the server reads again. */
    cap = sent;
    total = 2 * cap + 1048576;
    while (sent < total) {
        size_t want_n = total - sent < 65536 ? (size_t)(total - sent) : 65536;
        double tw;
        pat_fill(b, 31, sent, want_n);

        k = send(s, (const char *)b, (int)want_n, 0);
        if (k > 0) {
            sent += (u64)k;
            continue;
        }

        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            fail("non-blocking send to a stalled server", "success or WSAEWOULDBLOCK", "%s",
                 E(WSAGetLastError()));
        }

        nwb++;
        FD_ZERO(&w);
        FD_SET(s, &w);
        tv.tv_sec = 60;
        tv.tv_usec = 0;
        tw = now_s();

        r = select(0, NULL, &w, NULL, &tv);
        if (r != 1 || !fdisset(s, &w)) {
            fail("select for write after WSAEWOULDBLOCK", "writable within 60 s", "%d", r);
        }

        if (now_s() - tw > maxwait) {
            maxwait = now_s() - tw;
        }
    }

    t = (now_s() - t0) * 1000;
    if (t < (double)g_stall_ms / 2) {
        fail("non-blocking send to a stalled server", "select waits until the server reads",
             "%llu bytes sent after %.0f ms (stall %llu ms)", total, t, g_stall_ms);
    }

    info("stall: %llu bytes accepted before the first WSAEWOULDBLOCK; %llu bytes sent in %.3f s, "
         "%d times WSAEWOULDBLOCK, longest select wait %.3f s",
         cap, total, t / 1000, nwb + 1, maxwait);
    need(shutdown(s, SD_SEND) == 0, "shutdown (host stall)");
    set_nb(s, 0);
    recv_line(s, line, sizeof line, "server check of the stalled upload");
    snprintf(want, sizeof want, "OK %llu", sent);

    if (strcmp(line, want) != 0) {
        fail("server check of the stalled upload", want, "\"%s\"", line);
    }

    closesocket(s);
    ok("host stops reading: non-blocking send gives WSAEWOULDBLOCK, select reports writable again");

    /* Blocking: one send of more than the buffered amount must wait for the server. */
    s = hconn("connect (host stall, blocking)");
    seti(s, SOL_SOCKET, SO_SNDBUF, 262144, "setsockopt(SO_SNDBUF, host stall blocking)");
    total = 2 * cap + 1048576;
    free(b);

    b = (u8 *)malloc((size_t)total);
    if (!b) {
        fail("host stall", "memory", "malloc failure");
    }

    pat_fill(b, 32, 0, (size_t)total);
    hcmd(s, "host stall", "STALL 32 %llu\n", g_stall_ms);
    t0 = now_s();
    k = send_all(s, b, (size_t)total);
    t = (now_s() - t0) * 1000;

    if (k) {
        fail("blocking send to a stalled server", "success", "%s", E(k));
    }

    if (t < (double)g_stall_ms / 2) {
        fail("blocking send to a stalled server", "blocked until the server reads",
             "returned after %.0f ms (stall %llu ms)", t, g_stall_ms);
    }

    info("stall: blocking send of %llu bytes returned after %.3f s", total, t / 1000);
    need(shutdown(s, SD_SEND) == 0, "shutdown (host stall, blocking)");
    recv_line(s, line, sizeof line, "server check of the blocking upload");
    snprintf(want, sizeof want, "OK %llu", total);

    if (strcmp(line, want) != 0) {
        fail("server check of the blocking upload", want, "\"%s\"", line);
    }

    free(b);
    closesocket(s);
    ok("host stops reading: blocking send waits and completes");
}

static void h_udp(void)
{
    static const int sizes[] = {8, 100, 512, 1400, 1472, 1473, 4000, 8000};
    SOCKET u = udp_sock();
    struct sockaddr_in dst = g_srv;
    u8 out[8000], in[8100];
    int i, m, retries = 0;
    unsigned seq = 0;
    dst.sin_port = htons(g_udp_port);
    set_rcvtimeo(u, 2000);
    for (i = 0; i < (int)(sizeof sizes / sizeof sizes[0]); i++) {
        for (m = 0; m < 2; m++) {
            int n = sizes[i], tries, done = 0;
            char want[64];
            seq++;
            out[0] = m ? 'R' : 'E';
            out[1] = (u8)(seq >> 24);
            out[2] = (u8)(seq >> 16);
            out[3] = (u8)(seq >> 8);
            out[4] = (u8)seq;
            pat_fill(out + 5, 40 + (u64)i, 0, (size_t)n - 5);
            snprintf(want, sizeof want, "%d %08x", n, crc32(out, (size_t)n));
            for (tries = 0; tries < 4 && !done; tries++) {
                int k;

                if (tries) {
                    retries++;
                }

                k = sendto(u, (const char *)out, n, 0, (struct sockaddr *)&dst, sizeof dst);
                if (k != n) {
                    fail("udp sendto the host", "the full datagram", "%d of %d (%s)", k, n,
                         E(WSAGetLastError()));
                }

                for (;;) {
                    k = recvfrom(u, (char *)in, sizeof in, 0, NULL, NULL);
                    if (k == SOCKET_ERROR) {
                        if (WSAGetLastError() == WSAETIMEDOUT) {
                            break;
                        }

                        fail("udp recvfrom the host", "a reply", "%s", E(WSAGetLastError()));
                    }

                    if (k < 5 || memcmp(in + 1, out + 1, 4) != 0) {
                        continue; /* reply to an earlier try */
                    }

                    if (m == 0 && (k != n || memcmp(in, out, (size_t)n) != 0)) {
                        fail("udp echo from the host", "the datagram sent", "%d bytes for %d sent",
                             k, n);
                    }

                    if (m == 1 && (in[0] != 'R' || k - 5 != (int)strlen(want) ||
                                   memcmp(in + 5, want, strlen(want)) != 0)) {
                        fail("udp size and crc32 reported by the host", want, "\"%.*s\"",
                             k > 5 ? k - 5 : 0, (char *)in + 5);
                    }

                    done = 1;
                    break;
                }
            }

            if (!done) {
                fail("udp exchange with the host", "a reply", "none after 4 tries (%d bytes)", n);
            }
        }
    }

    if (retries) {
        info("udp: %d datagrams were sent again after 2 s without a reply", retries);
    }

    closesocket(u);
}

static void h_name(void)
{
    struct addrinfo h, *res = NULL, *p;
    char port[16];
    int r, found = 0;
    SOCKET s;
    memset(&h, 0, sizeof h);
    h.ai_family = AF_INET;
    h.ai_socktype = SOCK_STREAM;
    snprintf(port, sizeof port, "%u", ntohs(g_srv.sin_port));

    r = getaddrinfo(g_name, port, &h, &res);
    if (r) {
        fail("getaddrinfo of the -name argument", "success", "%s", E(r));
    }

    for (p = res; p; p = p->ai_next) {
        struct sockaddr_in *a = (struct sockaddr_in *)p->ai_addr;
        info("name %s resolves to %s", g_name, astr(a));

        if (a->sin_addr.s_addr == g_srv.sin_addr.s_addr && a->sin_port == g_srv.sin_port) {
            found = 1;
        }
    }

    if (!found) {
        fail("getaddrinfo of the -name argument", astr(&g_srv), "no such address");
    }

    s = tcp_sock();
    tcp_connect(s, (struct sockaddr_in *)res->ai_addr, "connect to the resolved address");
    set_rcvtimeo(s, 60000);
    freeaddrinfo(res);
    hcmd(s, "echo through the resolved name", "ECHO\n");
    send_str(s, "by name", "echo through the resolved name");
    {
        char b[8];
        recv_exact(s, b, 7, "echo through the resolved name");

        if (memcmp(b, "by name", 7) != 0) {
            fail("echo through the resolved name", "\"by name\"", "other bytes");
        }
    }
    closesocket(s);
    ok("name resolved with getaddrinfo, connected and echoed");
}

static void h_hash_xfer(void)
{
    u64 n = 8ull << 20;
    u8 *b = (u8 *)malloc(65536);
    SOCKET s;
    Sha256 sh;
    char want[128], got_hex[65], line[128];
    u64 done;

    /* Large download with SHA-256 compared at both ends. */
    s = hconn("connect (host hash download)");
    hcmd(s, "host hash download", "HASHDOWN 120 %llu\n", n);
    recv_line(s, want, sizeof want, "host hash download digest");
    sha256_init(&sh);
    done = 0;
    while (done < n) {
        int k = recv(s, (char *)b, n - done < 65536 ? (int)(n - done) : 65536, 0);
        if (k <= 0) {
            fail("host hash download", "data", "%d (%s) after %llu bytes", k, E(WSAGetLastError()),
                 done);
        }

        sha256_update(&sh, b, (size_t)k);
        done += (u64)k;
    }
    expect_eof(s, "host hash download EOF");
    closesocket(s);
    sha256_hex(&sh, got_hex);

    if (strcmp(got_hex, want) != 0) {
        fail("host hash download sha256", want, "%s", got_hex);
    }

    /* Large upload with SHA-256 compared at both ends. */
    s = hconn("connect (host hash upload)");
    hcmd(s, "host hash upload", "HASHUP 121 %llu\n", n);
    sha256_init(&sh);
    done = 0;
    while (done < n) {
        size_t chunk = n - done < 65536 ? (size_t)(n - done) : 65536;
        int e;
        pat_fill(b, 121, done, chunk);
        sha256_update(&sh, b, chunk);

        e = send_all(s, b, chunk);
        if (e) {
            fail("host hash upload", "send success", "%s after %llu bytes", E(e), done);
        }

        done += chunk;
    }
    sha256_hex(&sh, got_hex);
    recv_line(s, line, sizeof line, "host hash upload reply");
    closesocket(s);
    snprintf(want, sizeof want, "OK %llu %s", n, got_hex);

    if (strcmp(line, want) != 0) {
        fail("host hash upload sha256", want, "\"%s\"", line);
    }

    free(b);
    ok("hash-verified %llu-byte download and upload", n);
}

static void run_host(void)
{
    SOCKET s;
    char b[128];
    unsigned up, cp;
    Job j[4];
    HANDLE h[4];
    int i;
    double t0, t;
    struct sockaddr_in a;

    step("host: ports");
    s = hconn("connect to the host server");
    hcmd(s, "host ports", "PORTS\n");
    recv_line(s, b, sizeof b, "host ports");

    if (sscanf(b, "PORTS %u %u", &up, &cp) != 2 || !up || up > 65535 || !cp || cp > 65535) {
        fail("host ports", "\"PORTS <udp> <closed>\"", "\"%s\"", b);
    }

    g_udp_port = (unsigned short)up;
    g_closed_port = (unsigned short)cp;
    closesocket(s);
    ok("host connect");

    step("host: echo");
    h_echo(0);
    ok("host tcp echo");

    step("host: download");
    memset(j, 0, sizeof j);
    j[0].seed = 101;
    j[0].n = g_size;
    j[0].what = "host download";
    host_job(&j[0]);
    ok("host bulk download of %llu bytes", g_size);
    info("download: %.3f s, %.1f MB/s", j[0].secs, mbps(g_size, j[0].secs));
    step("host: upload");
    j[0].seed = 102;
    j[0].up = 1;
    j[0].what = "host upload";
    host_job(&j[0]);
    ok("host bulk upload of %llu bytes", g_size);
    info("upload: %.3f s, %.1f MB/s", j[0].secs, mbps(g_size, j[0].secs));

    step("host: hash-verified 8 MB each way");
    h_hash_xfer();

    step("host: 50 connections");
    t0 = now_s();
    for (i = 0; i < 50; i++) {
        h_echo(1);
    }
    info("50 connections in %.3f s", now_s() - t0);
    ok("host 50 short connections in sequence");

    step("host: 4 parallel transfers");
    for (i = 0; i < 4; i++) {
        j[i].up = i & 1;
        j[i].seed = 110 + (u64)i;
        j[i].n = g_size / 2;
        j[i].what = i & 1 ? "host parallel upload" : "host parallel download";
    }
    t0 = now_s();
    for (i = 0; i < 4; i++) {
        h[i] = spawn(host_job, &j[i]);
    }
    for (i = 0; i < 4; i++) {
        join(h[i], g_timeout_s * 1000, j[i].what);
    }
    t = now_s() - t0;
    ok("host 4 parallel transfers (2 down, 2 up)");
    info("parallel: %llu bytes in %.3f s, %.1f MB/s", 2 * g_size, t, mbps(2 * g_size, t));

    step("host: abort");
    h_abort();
    ok("host resets the connection: WSAECONNRESET");

    step("host: delay");
    h_delay();
    ok("host answers after SO_RCVTIMEO: WSAETIMEDOUT");

    step("host: stall");
    h_stall();

    step("host: closed port");
    a = g_srv;
    a.sin_port = htons(g_closed_port);
    s = tcp_sock();
    t0 = now_s();
    /* QEMU's user network on a Windows host sends no reset for a closed host
       port (measured: 4 SYNs, no answer), so the connect may also time out.
       "nettest loop" checks WSAECONNREFUSED strictly. */
    {
        int r = connect(s, (struct sockaddr *)&a, sizeof a), e = WSAGetLastError();
        if (r != SOCKET_ERROR) {
            fail("connect to a closed port on the host", "failure", "success");
        }

        if (e != WSAECONNREFUSED && e != WSAETIMEDOUT) {
            fail("connect to a closed port on the host", "WSAECONNREFUSED or WSAETIMEDOUT", "%s",
                 E(e));
        }

        info("connect to a closed port on the host: %s after %.3f s", E(e), now_s() - t0);
    }
    closesocket(s);
    ok("host closed port: connect fails");

    step("host: udp");
    h_udp();
    ok("host udp echo and server report, 8 to 8000 bytes");

    if (g_name) {
        step("host: name");
        h_name();
    }
}

/* ================================================================= serve */

static volatile LONG g_udp_seen, g_stop, g_active, g_max_active;
static SOCKET g_udp;

static DWORD WINAPI serve_udp(void *p)
{
    char b[9000];
    (void)p;
    while (!g_stop) {
        struct sockaddr_in from;
        int len = sizeof from, k;

        k = recvfrom(g_udp, b, sizeof b, 0, (struct sockaddr *)&from, &len);
        if (k == SOCKET_ERROR) {
            int e = WSAGetLastError();

            if (g_stop) {
                break;
            }

            if (e == WSAETIMEDOUT || e == WSAECONNRESET || e == WSAEMSGSIZE) {
                continue;
            }

            fail("serve udp recvfrom", "a datagram", "%s", E(e));
        }

        if (sendto(g_udp, b, k, 0, (struct sockaddr *)&from, len) != k) {
            fail("serve udp sendto", "the full datagram", "%s", E(WSAGetLastError()));
        }

        InterlockedIncrement(&g_udp_seen);
    }
    return 0;
}

/* One connection of "nettest serve": send "NETTEST SERVE\n", read one
   command line, then
     ECHO <seed> <n>          receive n pattern bytes of <seed>, check and echo
                              them, reply "OK\n";
     BULK <seed> <down> <up>  send <down> pattern bytes of <seed> + 1 while
                              receiving and checking <up> bytes of <seed>,
                              then reply "OK\n".
   Then shutdown(SD_SEND) and wait until the client closes. */
static DWORD WINAPI serve_conn(void *p)
{
    SOCKET s = (SOCKET)p;
    char line[200];
    u64 seed, n, up;
    LONG act = InterlockedIncrement(&g_active), m;
    while ((m = g_max_active) < act && InterlockedCompareExchange(&g_max_active, act, m) != m) {
    }
    set_rcvtimeo(s, 120000);
    send_str(s, "NETTEST SERVE\n", "serve greeting");
    recv_line(s, line, sizeof line, "serve command");

    if (sscanf(line, "ECHO %llu %llu", &seed, &n) == 2) {
        u8 *b = (u8 *)malloc(65536);
        u64 done = 0;
        while (done < n) {
            int k = recv(s, (char *)b, n - done < 65536 ? (int)(n - done) : 65536, 0), e;
            if (k == SOCKET_ERROR) {
                fail("serve echo recv", "data", "%s after %llu bytes", E(WSAGetLastError()), done);
            }

            if (k == 0) {
                fail("serve echo recv", "data", "end of stream after %llu of %llu bytes", done, n);
            }

            size_t bad = pat_check(b, seed, done, (size_t)k);
            if (bad != (size_t)-1) {
                fail("serve echo", "pattern bytes", "a wrong byte at offset %llu", done + bad);
            }

            e = send_all(s, b, (size_t)k);
            if (e) {
                fail("serve echo send", "success", "%s", E(e));
            }

            done += (u64)k;
        }
        free(b);
        send_str(s, "OK\n", "serve echo status");
        ok("serve echo, pattern checked");
    } else if (sscanf(line, "BULK %llu %llu %llu", &seed, &n, &up) == 3) {
        Xfer snd, rcv;
        HANDLE h;
        memset(&snd, 0, sizeof snd);
        memset(&rcv, 0, sizeof rcv);
        snd.s = s;
        snd.seed = seed + 1;
        snd.n = n;
        snd.what = "serve bulk send";
        rcv.s = s;
        rcv.seed = seed;
        rcv.n = up;
        rcv.is_recv = 1;
        rcv.what = "serve bulk receive";
        h = spawn(xfer_thread, &snd);
        xfer_thread(&rcv);
        join(h, g_timeout_s * 1000, "serve bulk send");
        send_str(s, "OK\n", "serve bulk status");
        ok("serve bulk in both directions, pattern checked");
    } else {
        fail("serve command", "\"ECHO <seed> <n>\" or \"BULK <seed> <down> <up>\"", "\"%s\"", line);
    }

    need(shutdown(s, SD_SEND) == 0, "serve shutdown");
    {
        char c;
        recv(s, &c, 1, 0); /* wait for the client's close (time-out 120 s) */
    }
    closesocket(s);
    InterlockedDecrement(&g_active);
    return 0;
}

static void run_serve(unsigned short port, int n, const char *bindip)
{
    SOCKET l;
    struct sockaddr_in a;
    HANDLE hu, hc[64];
    int accepted = 0, i;
    double deadline = now_s() + g_timeout_s;

    step("serve: listen");

    a = sin4(0, port);
    if (inet_pton(AF_INET, bindip, &a.sin_addr) != 1) {
        fail("-bind address", "a dotted quad", "\"%s\"", bindip);
    }

    l = tcp_sock();
    need(bind(l, (struct sockaddr *)&a, sizeof a) == 0, "bind of the serve port");
    need(listen(l, 8) == 0, "listen on the serve port");
    g_udp = udp_sock();
    need(bind(g_udp, (struct sockaddr *)&a, sizeof a) == 0, "bind of the serve udp port");
    set_rcvtimeo(g_udp, 500);
    hu = spawn(serve_udp, NULL);
    info("listening on %s (tcp and udp)", astr(&a));

    step("serve: accept");
    while (accepted < n) {
        fd_set r;
        struct timeval tv = {1, 0};
        SOCKET s;
        FD_ZERO(&r);
        FD_SET(l, &r);

        if (select(0, &r, NULL, NULL, &tv) == SOCKET_ERROR) {
            fail("serve select", "success", "%s", E(WSAGetLastError()));
        }

        if (now_s() > deadline) {
            fail("serve", "connections", "%d of %d within %lu s", accepted, n, g_timeout_s);
        }

        if (!fdisset(l, &r)) {
            continue;
        }

        s = accept(l, NULL, NULL);
        need(s != INVALID_SOCKET, "serve accept");
        hc[accepted++] = spawn(serve_conn, (void *)s);
    }
    step("serve: connections");
    for (i = 0; i < accepted; i++) {
        double left = deadline - now_s();
        join(hc[i], left > 0 ? (DWORD)(left * 1000) : 0, "serve connection");
    }
    step("serve: udp");
    while (!g_udp_seen) {
        if (now_s() > deadline) {
            fail("serve udp", "1 datagram", "none within %lu s", g_timeout_s);
        }

        Sleep(50);
    }
    g_stop = 1;
    join(hu, 5000, "serve udp thread");
    closesocket(g_udp);
    closesocket(l);

    if (n >= 2 && g_max_active < 2) {
        fail("serve", "2 or more connections at the same time", "%ld", g_max_active);
    }

    ok("serve udp exchange");
    ok("serve %d connections, %s", n, n >= 2 ? "2 or more at the same time" : "1 at a time");
}

/* ================================================================= resolve */

static void run_resolve(const char *name, const char *want)
{
    struct addrinfo h, *res = NULL, *p;
    struct in_addr wa;
    int r, found = 0;
    step("resolve");
    memset(&h, 0, sizeof h);
    h.ai_family = AF_INET;
    r = getaddrinfo(name, NULL, &h, &res);

    if (strcmp(want, "none") == 0) {
        if (r == 0) {
            fail("getaddrinfo of a name that does not exist", "failure", "%s",
                 astr((struct sockaddr_in *)res->ai_addr));
        }

        info("getaddrinfo(\"%s\"): %s", name, E(r));
        ok("resolve %s fails", name);
        return;
    }

    if (inet_pton(AF_INET, want, &wa) != 1) {
        fail("expected address argument", "a dotted quad or none", "\"%s\"", want);
    }

    if (r != 0) {
        fail("getaddrinfo", want, "%s", E(r));
    }

    for (p = res; p; p = p->ai_next) {
        struct sockaddr_in *a = (struct sockaddr_in *)p->ai_addr;
        char ip[INET_ADDRSTRLEN];
        info("%s resolves to %s", name, inet_ntop(AF_INET, &a->sin_addr, ip, sizeof ip) ? ip : "?");

        if (p->ai_family == AF_INET && a->sin_addr.s_addr == wa.s_addr) {
            found = 1;
        }
    }
    freeaddrinfo(res);

    if (!found) {
        fail("getaddrinfo", want, "other addresses");
    }

    ok("resolve %s to %s", name, want);
}

/* ================================================================= main */

static void usage(const char *got)
{
    fail("arguments",
         "loop | host <ip> <port> | serve <port> [n] | resolve <name> <ip|none>, options"
         " -size N, -stall MS, -name HOST, -bind IP, -timeout S",
         "\"%s\"", got);
}

int main(int argc, char **argv)
{
    WSADATA w;
    SOCKET s;
    const char *pos[4] = {0}, *bindip = "0.0.0.0";
    int npos = 0, i, r, size_set = 0;
    u64 v;

    InitializeCriticalSection(&g_out);
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && i + 1 < argc) {
            const char *val = argv[++i];
            if (strcmp(a, "-size") == 0 && parse_size(val, &v) && v > 0) {
                g_size = v;
                size_set = 1;
            } else if (strcmp(a, "-stall") == 0 && parse_size(val, &v) && v >= 100 && v <= 600000) {
                g_stall_ms = v;
            } else if (strcmp(a, "-timeout") == 0 && parse_size(val, &v) && v >= 1 && v <= 86400) {
                g_timeout_s = (DWORD)v;
            } else if (strcmp(a, "-name") == 0) {
                g_name = val;
            } else if (strcmp(a, "-bind") == 0) {
                bindip = val;
            } else {
                usage(a);
            }
        } else if (npos < 4) {
            pos[npos++] = a;
        } else {
            usage(a);
        }
    }

    if (!npos) {
        usage("");
    }

    pat_init();

    step("WSAStartup");

    s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s != INVALID_SOCKET) {
        fail("socket before WSAStartup", E(WSANOTINITIALISED), "a socket");
    }

    if (WSAGetLastError() != WSANOTINITIALISED) {
        fail("socket before WSAStartup", E(WSANOTINITIALISED), "%s", E(WSAGetLastError()));
    }

    r = WSAStartup(MAKEWORD(2, 2), &w);
    if (r != 0) {
        fail("WSAStartup(2.2)", "0", "%s", E(r));
    }

    if (w.wVersion != MAKEWORD(2, 2)) {
        fail("WSAStartup version", "2.2", "%d.%d", LOBYTE(w.wVersion), HIBYTE(w.wVersion));
    }

    ok("WSAStartup 2.2");
    CloseHandle(spawn(watchdog, NULL));

    if (strcmp(pos[0], "loop") == 0 && npos == 1) {
        run_loop();
    } else if (strcmp(pos[0], "host") == 0 && npos == 3) {
        if (!size_set) {
            g_size = 2ull << 20;
        }

        g_srv = sin4(0, 0);
        if (inet_pton(AF_INET, pos[1], &g_srv.sin_addr) != 1) {
            usage(pos[1]);
        }

        if (!parse_size(pos[2], &v) || !v || v > 65535) {
            usage(pos[2]);
        }

        g_srv.sin_port = htons((unsigned short)v);
        run_host();
    } else if (strcmp(pos[0], "serve") == 0 && (npos == 2 || npos == 3)) {
        u64 n = 3;

        if (!parse_size(pos[1], &v) || !v || v > 65535) {
            usage(pos[1]);
        }

        if (npos == 3 && (!parse_size(pos[2], &n) || !n || n > 64)) {
            usage(pos[2]);
        }

        run_serve((unsigned short)v, (int)n, bindip);
    } else if (strcmp(pos[0], "resolve") == 0 && npos == 3) {
        run_resolve(pos[1], pos[2]);
    } else {
        usage(pos[0]);
    }

    step("WSACleanup");

    if (WSACleanup() != 0) {
        fail("WSACleanup", "0", "%s", E(WSAGetLastError()));
    }

    EnterCriticalSection(&g_out);
    fputs("nettest: PASS\n", stdout);
    fflush(stdout);
    ExitProcess(0);
}
