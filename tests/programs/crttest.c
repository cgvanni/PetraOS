/* crttest.c - standard C runtime test (cl /MT): stdio, malloc/free reclamation,
   FILE I/O, qsort/bsearch, ctype/locale, math, time, environment, atexit.
   Works identically on Windows and PetraOS.

       crttest [temp_file_path]     default: crttest.tmp
*/
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <locale.h>
#include <errno.h>

static int g_atexit_ran = 0;

static void die(const char *msg)
{
    printf("crttest: FAIL %s\n", msg);
    fflush(stdout);
    exit(1);
}

static void on_exit_cb(void)
{
    g_atexit_ran = 1;
    printf("crttest: atexit ok\n");
    fflush(stdout);
}

static int cmp_int(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

static void test_formatting(void)
{
    char buf[128];

    int n = snprintf(buf, sizeof buf, "i=%d u=%u x=%x ll=%lld f=%.4f s=%s", -42, 123u, 0xBEEFu,
                     10000000000LL, 3.14159, "ok");
    if (n <= 0 || strcmp(buf, "i=-42 u=123 x=beef ll=10000000000 f=3.1416 s=ok") != 0) {
        die("snprintf mismatch");
    }

    int a = 0;
    double d = 0.0;
    char w[32] = {0};

    if (sscanf("  -77 2.5 hello ", "%d %lf %31s", &a, &d, w) != 3) {
        die("sscanf count");
    }

    if (a != -77 || fabs(d - 2.5) > 1e-9 || strcmp(w, "hello") != 0) {
        die("sscanf values");
    }

    char *end = NULL;
    if (strtol("0x1a3", &end, 0) != 0x1a3 || *end != 0) {
        die("strtol");
    }

    if (fabs(strtod("-12.75e1", &end) - (-127.5)) > 1e-9 || *end != 0) {
        die("strtod");
    }

    printf("crttest: stdio/format ok\n");
}

static void test_heap(void)
{
    /* Verify malloc/realloc/calloc/free and that freed memory is actually reclaimed
       (allocate & free 128 MB total in 256 KB blocks without exhausting RAM). */
    for (int round = 0; round < 512; round++) {
        size_t sz = (size_t)(16384 + (round & 15) * 16384);

        unsigned char *p = (unsigned char *)malloc(sz);
        if (!p) {
            die("malloc loop OOM (free not reclaiming?)");
        }

        p[0] = (unsigned char)round;
        p[sz - 1] = (unsigned char)(round ^ 0x5A);

        unsigned char *q = (unsigned char *)realloc(p, sz + 4096);
        if (!q) {
            die("realloc failed");
        }

        if (q[0] != (unsigned char)round || q[sz - 1] != (unsigned char)(round ^ 0x5A)) {
            die("realloc data corrupted");
        }

        free(q);
    }

    /* Mixed sizes freed out of order, then reused. */
    void *ptrs[64];
    for (int i = 0; i < 64; i++) {
        size_t sz = (size_t)(32 + (i * 97) % 8192);

        ptrs[i] = calloc(1, sz);
        if (!ptrs[i]) {
            die("calloc failed");
        }

        for (size_t k = 0; k < sz; k++) {
            if (((unsigned char *)ptrs[i])[k] != 0) {
                die("calloc not zeroed");
            }
        }
        memset(ptrs[i], (i & 0x7F) + 1, sz);
    }
    for (int i = 0; i < 64; i += 2) {
        free(ptrs[i]);
    }
    for (int i = 1; i < 64; i += 2) {
        size_t sz = (size_t)(32 + (i * 97) % 8192);

        unsigned char expect = (unsigned char)((i & 0x7F) + 1);
        if (((unsigned char *)ptrs[i])[0] != expect ||
            ((unsigned char *)ptrs[i])[sz - 1] != expect) {
            die("heap block corrupted after neighbor free");
        }

        free(ptrs[i]);
    }
    printf("crttest: heap reclamation ok\n");
}

static void test_file_io(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        die("fopen wb");
    }

    for (int i = 0; i < 100; i++) {
        fprintf(f, "line %03d value=%d\n", i, i * i);
    }

    if (fflush(f) != 0) {
        die("fflush");
    }

    long endpos = ftell(f);
    if (endpos <= 0) {
        die("ftell");
    }

    if (fclose(f) != 0) {
        die("fclose w");
    }

    f = fopen(path, "rb");
    if (!f) {
        die("fopen rb");
    }

    if (fseek(f, 0, SEEK_END) != 0 || ftell(f) != endpos) {
        die("fseek/ftell end");
    }

    rewind(f);

    char line[64];
    for (int i = 0; i < 100; i++) {
        if (!fgets(line, sizeof line, f)) {
            die("fgets");
        }

        int idx = -1, val = -1;
        if (sscanf(line, "line %d value=%d", &idx, &val) != 2 || idx != i || val != i * i) {
            die("file content mismatch");
        }
    }

    if (fgets(line, sizeof line, f) != NULL || !feof(f)) {
        die("expected EOF");
    }

    fclose(f);

    char path2[300];
    snprintf(path2, sizeof path2, "%s.ren", path);
    remove(path2);

    if (rename(path, path2) != 0) {
        die("rename");
    }

    if (fopen(path, "rb") != NULL) {
        die("old file still exists after rename");
    }

    if (remove(path2) != 0) {
        die("remove");
    }

    printf("crttest: FILE I/O ok (%ld bytes)\n", endpos);
}

static void test_locale_ctype_math(void)
{
    if (!setlocale(LC_ALL, "C")) {
        die("setlocale C");
    }

    if (!isalpha('A') || !isalpha('z') || isalpha('5')) {
        die("isalpha");
    }

    if (!isdigit('7') || isdigit('a')) {
        die("isdigit");
    }

    if (!isspace(' ') || !isspace('\t') || !isspace('\n') || isspace('x')) {
        die("isspace");
    }

    if (!isxdigit('F') || !isxdigit('a') || isxdigit('g')) {
        die("isxdigit");
    }

    if (toupper('m') != 'M' || tolower('Q') != 'q') {
        die("toupper/tolower");
    }

    int arr[16] = {9, 1, 14, 3, 7, 0, 12, 5, 15, 2, 8, 6, 11, 4, 13, 10};
    qsort(arr, 16, sizeof(int), cmp_int);
    for (int i = 0; i < 16; i++) {
        if (arr[i] != i) {
            die("qsort");
        }
    }
    int key = 11;

    int *found = (int *)bsearch(&key, arr, 16, sizeof(int), cmp_int);
    if (!found || *found != 11) {
        die("bsearch");
    }

    double s = sin(0.5), c = cos(0.5);
    if (fabs(s * s + c * c - 1.0) > 1e-12) {
        die("sin/cos");
    }

    if (fabs(log(exp(2.5)) - 2.5) > 1e-12) {
        die("exp/log");
    }

    if (fabs(pow(2.0, 10.0) - 1024.0) > 1e-9 || fabs(sqrt(144.0) - 12.0) > 1e-12) {
        die("pow/sqrt");
    }

    printf("crttest: ctype/qsort/math ok\n");
}

static void test_time_env(void)
{
    time_t t = time(NULL);
    if (t < 1577836800LL) {
        die("time() before 2020");
    }

    struct tm *tm = gmtime(&t);
    if (!tm || tm->tm_year + 1900 < 2020 || tm->tm_mon < 0 || tm->tm_mon > 11) {
        die("gmtime");
    }

    struct tm *lt = localtime(&t);
    if (!lt || lt->tm_year + 1900 < 2020) {
        die("localtime");
    }

    if (_putenv_s("PETRA_CRT_TEST", "hello_env_42") != 0) {
        die("_putenv_s");
    }

    const char *v = getenv("PETRA_CRT_TEST");
    if (!v || strcmp(v, "hello_env_42") != 0) {
        die("getenv after _putenv_s");
    }

    if (_putenv_s("PETRA_CRT_TEST", "") != 0) {
        die("_putenv_s clear");
    }

    if (getenv("PETRA_CRT_TEST") != NULL) {
        die("getenv still set after clear");
    }

    printf("crttest: time (%04d-%02d-%02d) and env ok\n", tm->tm_year + 1900, tm->tm_mon + 1,
           tm->tm_mday);
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "crttest.tmp";

    if (argc < 1 || !argv[0] || !argv[0][0]) {
        die("argv[0]");
    }

    atexit(on_exit_cb);

    test_formatting();
    test_heap();
    test_file_io(path);
    test_locale_ctype_math();
    test_time_env();

    printf("crttest: PASS\n");
    fflush(stdout);
    return 0;
}
