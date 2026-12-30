/* sockblock.c - a process whose threads block in Winsock calls, for the
   kill test of tests/suite/test.py: one thread in recv, one in accept, the main
   thread in select, all on 127.0.0.1. Prints
       sockblock: 3 threads blocked in recv, accept and select
   and then never returns by itself; the test ends it with Ctrl+C and checks
   that no memory is left behind. Any failure before that prints
   "sockblock: FAIL <call> <error>" and exits with code 1. */
#define WIN32_LEAN_AND_MEAN
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static SOCKET g_c, g_l2;
static volatile LONG g_started;

static void die(const char *what)
{
    printf("sockblock: FAIL %s %d\n", what, WSAGetLastError());
    fflush(stdout);
    ExitProcess(1);
}

static DWORD WINAPI in_recv(void *p)
{
    char b[16];
    (void)p;
    InterlockedIncrement(&g_started);
    recv(g_c, b, sizeof b, 0);
    die("recv returned");
    return 0;
}

static DWORD WINAPI in_accept(void *p)
{
    (void)p;
    InterlockedIncrement(&g_started);
    accept(g_l2, NULL, NULL);
    die("accept returned");
    return 0;
}

int main(void)
{
    WSADATA w;
    SOCKET l, s;
    struct sockaddr_in a;
    int len = sizeof a;
    fd_set r;

    if (WSAStartup(MAKEWORD(2, 2), &w)) {
        die("WSAStartup");
    }

    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    g_l2 = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (l == INVALID_SOCKET || g_l2 == INVALID_SOCKET) {
        die("socket");
    }

    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 4) ||
        getsockname(l, (struct sockaddr *)&a, &len)) {
        die("listen");
    }

    g_c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (connect(g_c, (struct sockaddr *)&a, sizeof a)) {
        die("connect");
    }

    if ((s = accept(l, NULL, NULL)) == INVALID_SOCKET) {
        die("accept");
    }

    a.sin_port = 0;

    if (bind(g_l2, (struct sockaddr *)&a, sizeof a) || listen(g_l2, 4)) {
        die("listen 2");
    }

    CloseHandle(CreateThread(NULL, 0, in_recv, NULL, 0, NULL));
    CloseHandle(CreateThread(NULL, 0, in_accept, NULL, 0, NULL));
    while (g_started < 2) {
        Sleep(10);
    }
    Sleep(200);
    printf("sockblock: 3 threads blocked in recv, accept and select\n");
    fflush(stdout);
    FD_ZERO(&r);
    FD_SET(s, &r);
    select(0, &r, NULL, NULL, NULL);
    die("select returned");
    return 1;
}
