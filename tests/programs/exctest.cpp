/* exctest.cpp - exceptions, SEH, longjmp and hardware faults test (cl /MT /EHa):
   1. C++ try/catch with multi-frame RAII unwinding, polymorphism, rethrow, nested catch
   2. Windows SEH __try/__except/__finally + RaiseException
   3. setjmp/longjmp unwinding through __finally
   4. Hardware CPU faults (access violation, integer divide by zero) caught via __try/__except
   Works identically on Windows and PetraOS.
*/
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csetjmp>
#include <stdexcept>
#include <string>

static void die(const char *msg)
{
    printf("exctest: FAIL %s\n", msg);
    fflush(stdout);
    exit(1);
}

/* ---------------- 1. C++ exceptions & RAII unwinding ---------------- */

static std::string g_dtor_log;

struct Guard {
    char tag;
    Guard(char t) : tag(t) {}
    ~Guard() { g_dtor_log.push_back(tag); }
};

struct MyError : std::runtime_error {
    int code;
    MyError(const char *m, int c) : std::runtime_error(m), code(c) {}
};

__declspec(noinline) static void cpp_level3(int mode)
{
    Guard g('3');

    if (mode == 1) {
        throw MyError("boom", 77);
    }

    if (mode == 2) {
        throw 12345;
    }
}

__declspec(noinline) static void cpp_level2(int mode)
{
    Guard g('2');
    try {
        cpp_level3(mode);
    } catch (int v) {
        if (v != 12345) {
            die("rethrow int mismatch");
        }

        g_dtor_log.push_back('R');
        throw; /* rethrow */
    }
}

__declspec(noinline) static void cpp_level1(int mode)
{
    Guard g('1');
    cpp_level2(mode);
}

static void test_cpp_exceptions()
{
    /* Multi-frame unwind + derived-to-base catch + register preservation */
    g_dtor_log.clear();
    volatile double keep_d = 123.456;
    double local_d = keep_d + 1.0;
    long long local_i = 0x1122334455667788LL;
    int caught = 0;

    try {
        Guard g('0');
        cpp_level1(1);
        die("expected MyError throw");
    } catch (const std::runtime_error &e) {
        caught = 1;

        if (strcmp(e.what(), "boom") != 0) {
            die("runtime_error what()");
        }

        const MyError *me = dynamic_cast<const MyError *>(&e);
        if (!me || me->code != 77) {
            die("dynamic_cast MyError");
        }
    }

    if (!caught) {
        die("did not catch MyError");
    }

    if (g_dtor_log != "3210") {
        die("RAII dtor order mismatch");
    }

    if (local_i != 0x1122334455667788LL || local_d < 124.4 || local_d > 124.5) {
        die("local regs/xmm clobbered across C++ catch");
    }

    /* Rethrow */
    g_dtor_log.clear();
    caught = 0;
    try {
        cpp_level1(2);
        die("expected int throw");
    } catch (int v) {
        caught = (v == 12345);
    }

    if (!caught || g_dtor_log != "3R21") {
        die("rethrow unwind mismatch");
    }

    /* Nested throw inside catch */
    caught = 0;
    try {
        try {
            throw std::runtime_error("inner");
        } catch (const std::runtime_error &) {
            throw std::logic_error("outer");
        }
    } catch (const std::logic_error &e) {
        caught = (strcmp(e.what(), "outer") == 0);
    }

    if (!caught) {
        die("nested throw inside catch");
    }

    printf("exctest: C++ exceptions/RAII/rethrow ok\n");
}

/* ---------------- 2. SEH __try / __except / __finally ---------------- */

static int g_finally_count = 0;
static ULONG_PTR g_exc_param = 0;

__declspec(noinline) static void seh_raise_inner(void)
{
    __try {
        ULONG_PTR arg = 0xCAFEBABE;
        RaiseException(0xE0001234u, 0, 1, &arg);
        die("RaiseException returned");
    } __finally {
        g_finally_count += 10;
    }
}

static DWORD seh_filter(EXCEPTION_POINTERS *ep, DWORD expect_code)
{
    if (ep->ExceptionRecord->ExceptionCode != expect_code) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    if (ep->ExceptionRecord->NumberParameters >= 1) {
        g_exc_param = ep->ExceptionRecord->ExceptionInformation[0];
    }

    return EXCEPTION_EXECUTE_HANDLER;
}

static void test_seh(void)
{
    g_finally_count = 0;
    g_exc_param = 0;
    int handled = 0;
    __try {
        __try {
            seh_raise_inner();
        } __finally {
            g_finally_count += 1;
        }
    } __except (seh_filter(GetExceptionInformation(), 0xE0001234u)) {
        handled = 1;
    }

    if (!handled || g_finally_count != 11 || g_exc_param != 0xCAFEBABE) {
        die("SEH RaiseException/__finally");
    }

    printf("exctest: SEH __try/__except/__finally ok\n");
}

/* ---------------- 3. setjmp / longjmp ---------------- */

static jmp_buf g_jb;
static int g_lj_finally = 0;

__declspec(noinline) static void do_longjmp_inner(void)
{
    __try {
        longjmp(g_jb, 42);
    } __finally {
        g_lj_finally = 1;
    }
}

static void test_longjmp(void)
{
    g_lj_finally = 0;
    volatile int step = 0;
    double keep = 9.25;

    int r = setjmp(g_jb);
    if (r == 0) {
        step = 1;
        do_longjmp_inner();
        die("longjmp returned");
    }

    if (r != 42 || step != 1 || g_lj_finally != 1 || keep != 9.25) {
        die("setjmp/longjmp state or __finally");
    }

    printf("exctest: setjmp/longjmp ok\n");
}

/* ---------------- 4. Hardware CPU faults ---------------- */

__declspec(noinline) static int trigger_av_read(volatile int *p) { return *p; }

__declspec(noinline) static void trigger_av_write(volatile int *p) { *p = 0x1234; }

__declspec(noinline) static int trigger_div0(volatile int a, volatile int b) { return a / b; }

static void test_hw_faults(void)
{
    /* Access violation (read NULL) */
    DWORD code = 0;
    int fin = 0;
    __try {
        __try {
            volatile int x = trigger_av_read((volatile int *)0);
            (void)x;
            die("AV read did not fault");
        } __finally {
            fin = 1;
        }
    } __except (code = GetExceptionCode(), code == STATUS_ACCESS_VIOLATION
                                               ? EXCEPTION_EXECUTE_HANDLER
                                               : EXCEPTION_CONTINUE_SEARCH) {
        /* recovered */
    }

    if (code != STATUS_ACCESS_VIOLATION || !fin) {
        die("AV read handler");
    }

    /* Access violation (write NULL) */
    code = 0;
    __try {
        trigger_av_write((volatile int *)0x10);
        die("AV write did not fault");
    } __except (code = GetExceptionCode(), code == STATUS_ACCESS_VIOLATION
                                               ? EXCEPTION_EXECUTE_HANDLER
                                               : EXCEPTION_CONTINUE_SEARCH) {
        /* recovered */
    }

    if (code != STATUS_ACCESS_VIOLATION) {
        die("AV write handler");
    }

    /* Integer divide by zero */
    code = 0;
    __try {
        volatile int q = trigger_div0(100, 0);
        (void)q;
        die("div0 did not fault");
    } __except (code = GetExceptionCode(), code == STATUS_INTEGER_DIVIDE_BY_ZERO
                                               ? EXCEPTION_EXECUTE_HANDLER
                                               : EXCEPTION_CONTINUE_SEARCH) {
        /* recovered */
    }

    if (code != STATUS_INTEGER_DIVIDE_BY_ZERO) {
        die("div0 handler");
    }

    printf("exctest: hardware faults (AV read/write, div0) ok\n");
}

static void test_post_fault_cpp(void)
{
    /* C++ exceptions still work cleanly after recovering from hardware faults */
    int post_ok = 0;
    try {
        throw std::runtime_error("after-fault");
    } catch (const std::runtime_error &e) {
        post_ok = (strcmp(e.what(), "after-fault") == 0);
    }

    if (!post_ok) {
        die("C++ throw after HW fault");
    }
}

int main(void)
{
    test_cpp_exceptions();
    test_seh();
    test_longjmp();
    test_hw_faults();
    test_post_fault_cpp();
    printf("exctest: PASS\n");
    fflush(stdout);
    return 0;
}
