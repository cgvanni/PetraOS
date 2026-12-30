/* tcctest.c - checks a C program compiled by TinyCC on PetraOS.

   This file is not built by build.cmd: tests\suite\test.py puts it on the test disk
   and compiles it there, once with "tcc -o" and once with "tcc -run".
   It prints "tcctest: PASS" and returns its first argument as a number
   (0 without one); "tcctest: FAIL <what>" and 1 if a check fails. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <setjmp.h>
#include <windows.h>

struct item {
    const char *name;
    double price;
    int count;
};
struct pair {
    long long a;
    char tag;
    double d;
};

static int g_calls;
static const char *g_words[] = {"delta", "alpha", "charlie", "bravo"};
static jmp_buf g_jb;

static int by_name(const void *a, const void *b)
{
    g_calls++;
    return strcmp(((const struct item *)a)->name, ((const struct item *)b)->name);
}

static unsigned long long fib(int n)
{
    return n < 2 ? (unsigned long long)n : fib(n - 1) + fib(n - 2);
}

static int sum_ints(int n, ...)
{
    va_list ap;
    int s = 0;
    va_start(ap, n);
    while (n-- > 0) {
        s += va_arg(ap, int);
    }
    va_end(ap);
    return s;
}

static struct pair make_pair(long long a, char tag, double d)
{
    struct pair p;
    p.a = a;
    p.tag = tag;
    p.d = d;
    return p;
}

static int fail(const char *what)
{
    printf("tcctest: FAIL %s\n", what);
    return 1;
}

static DWORD WINAPI thread_fn(void *arg)
{
    *(volatile long *)arg = 1234;
    return 0;
}

int main(int argc, char **argv)
{
    struct item it[] = {{"pear", 0.5, 4}, {"apple", 0.25, 10}, {"fig", 1.5, 2}};
    struct pair p = make_pair(0x123456789ALL, 'q', 2.5);
    double total = 0;
    char buf[128], *heap;
    volatile long from_thread = 0;
    unsigned u = 0x80000000u;
    HANDLE th;
    FILE *f;
    int i;

    qsort(it, 3, sizeof it[0], by_name);
    for (i = 0; i < 3; i++) {
        total += it[i].price * it[i].count;
    }

    if (strcmp(it[0].name, "apple") || strcmp(it[2].name, "pear") || g_calls < 2) {
        return fail("qsort");
    }

    if (total != 7.5) {
        return fail("double arithmetic");
    }

    sprintf(buf, "%.2f %llu %d %s %c", total, fib(25), -42, g_words[1], p.tag);

    if (strcmp(buf, "7.50 75025 -42 alpha q")) {
        return fail(buf);
    }

    if (p.a != 0x123456789ALL || p.d != 2.5) {
        return fail("struct returned by value");
    }

    if (sum_ints(5, 1, 2, 3, 4, 5) != 15) {
        return fail("variable arguments");
    }

    if ((u >> 31) != 1 || (int)u >= 0 || (long long)(int)u != -2147483648LL) {
        return fail("integer conversions");
    }

    heap = (char *)malloc(1 << 20);
    if (!heap) {
        return fail("malloc");
    }

    memset(heap, 0x5A, 1 << 20);

    if (heap[0] != 0x5A || heap[(1 << 20) - 1] != 0x5A) {
        return fail("heap memory");
    }

    free(heap);

    if (setjmp(g_jb) == 0) {
        longjmp(g_jb, 7);
    } else {
        g_calls = -1;
    }

    if (g_calls != -1) {
        return fail("setjmp/longjmp");
    }

    f = fopen("C:\\tcctest.tmp", "w");
    if (!f) {
        return fail("fopen for writing");
    }

    fprintf(f, "line %d\n", 17);
    fclose(f);

    f = fopen("C:\\tcctest.tmp", "r");
    if (!f || !fgets(buf, sizeof buf, f) || strcmp(buf, "line 17\n")) {
        return fail("file read back");
    }

    fclose(f);

    if (remove("C:\\tcctest.tmp")) {
        return fail("remove");
    }

    th = CreateThread(NULL, 0, thread_fn, (void *)&from_thread, 0, NULL);
    if (!th || WaitForSingleObject(th, 5000) != WAIT_OBJECT_0 || from_thread != 1234) {
        return fail("Win32 thread");
    }

    CloseHandle(th);

    printf("tcctest: %d args, sizeof(void *) = %d\n", argc, (int)sizeof(void *));
    puts("tcctest: PASS");
    return argc > 1 ? atoi(argv[1]) : 0;
}
