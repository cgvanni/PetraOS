/* devcompat.h -- checks of timer-queue timers, DirectInput 8 and XAudio 2.7, used by
 * compattest (x64) and wow64test (x86). The COM interfaces are called through their
 * vtables, so that slot order, argument counts and structure layouts are tested too. */
#pragma once
#include <windows.h>
#include <string.h>

typedef void (*DcCheck)(int cond, const char *name);

#define DC_SLOT(obj, i) ((*(void ***)(obj))[i])

/* ------------------------------------------------------ timer queues */

static volatile LONG g_dc_fired;
static volatile LONG g_dc_done;
static HANDLE volatile g_dc_self;

static VOID CALLBACK dc_count_cb(PVOID p, BOOLEAN f)
{
    (void)p;
    (void)f;
    InterlockedIncrement(&g_dc_fired);
}

static VOID CALLBACK dc_slow_cb(PVOID p, BOOLEAN f)
{
    (void)p;
    (void)f;
    InterlockedIncrement(&g_dc_fired);
    Sleep(700);
    InterlockedIncrement(&g_dc_done);
}

static VOID CALLBACK dc_self_cb(PVOID p, BOOLEAN f)
{
    (void)p;
    (void)f;
    DeleteTimerQueueTimer(NULL, g_dc_self, NULL);
    InterlockedIncrement(&g_dc_done);
}

static int dc_wait_for(volatile LONG *v, LONG want, DWORD ms)
{
    for (DWORD t0 = GetTickCount(); *v < want && GetTickCount() - t0 < ms;) {
        Sleep(5);
    }
    return *v >= want;
}

static void dc_timer_queue(DcCheck check)
{
    HANDLE t = NULL;
    g_dc_fired = g_dc_done = 0;
    check(CreateTimerQueueTimer(&t, NULL, dc_count_cb, NULL, 10, 10, 0) && t,
          "timerq: create periodic");
    check(dc_wait_for(&g_dc_fired, 3, 5000), "timerq: periodic timer fires");
    check(DeleteTimerQueueTimer(NULL, t, INVALID_HANDLE_VALUE), "timerq: blocking delete");
    LONG n = g_dc_fired;
    Sleep(60);
    check(g_dc_fired == n, "timerq: silent after delete");

    /* A change must reach the timer, however many follow each other. */
    g_dc_fired = 0;
    check(CreateTimerQueueTimer(&t, NULL, dc_count_cb, NULL, 600000, 0, 0),
          "timerq: create far one-shot");
    for (int i = 0; i < 50; i++) {
        ChangeTimerQueueTimer(NULL, t, 600000 + i, 0);
    }
    check(ChangeTimerQueueTimer(NULL, t, 10, 0), "timerq: change");
    check(dc_wait_for(&g_dc_fired, 1, 5000), "timerq: changed timer fires");
    DeleteTimerQueueTimer(NULL, t, INVALID_HANDLE_VALUE);

    /* Deleted while its callback runs: no wait, and an event once it has ended. */
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_dc_fired = g_dc_done = 0;
    CreateTimerQueueTimer(&t, NULL, dc_slow_cb, NULL, 0, 0, 0);
    check(dc_wait_for(&g_dc_fired, 1, 5000), "timerq: slow callback starts");
    DWORD t0 = GetTickCount();
    BOOL ok = DeleteTimerQueueTimer(NULL, t, ev);
    check(!ok && GetLastError() == ERROR_IO_PENDING && GetTickCount() - t0 < 400,
          "timerq: delete is pending");
    check(WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0 && g_dc_done == 1,
          "timerq: completion event");
    CloseHandle(ev);

    g_dc_done = 0;
    CreateTimerQueueTimer((PHANDLE)&g_dc_self, NULL, dc_self_cb, NULL, 1, 1, 0);
    check(dc_wait_for(&g_dc_done, 1, 5000), "timerq: delete in the callback");
}

/* ------------------------------------------------------ DirectInput 8 */

static void dc_dinput8(DcCheck check)
{
    static const GUID iid_di8a = {
        0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
    static const GUID iid_bad = {
        0x12345678, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
    static const GUID sys_kbd = {
        0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    typedef HRESULT(WINAPI * FnCreate)(HINSTANCE, DWORD, const GUID *, void **, void *);
    typedef HRESULT(WINAPI * FnQI)(void *, const GUID *, void **);
    typedef ULONG(WINAPI * FnRelease)(void *);
    typedef HRESULT(WINAPI * FnCreateDevice)(void *, const GUID *, void **, void *);
    typedef HRESULT(WINAPI * FnGetCaps)(void *, void *);
    typedef HRESULT(WINAPI * FnGetState)(void *, DWORD, void *);
    typedef HRESULT(WINAPI * FnCreateEffect)(void *, const GUID *, void *, void **, void *);

    HMODULE m = LoadLibraryA("dinput8.dll");
    FnCreate create = m ? (FnCreate)GetProcAddress(m, "DirectInput8Create") : NULL;
    check(create != NULL, "dinput8: DirectInput8Create");

    if (!create) {
        return;
    }

    void *di = NULL, *dev = NULL, *x = (void *)1;
    check(create(GetModuleHandleA(NULL), 0x0800, &iid_bad, &x, NULL) == E_NOINTERFACE && !x,
          "dinput8: unknown IID");
    check(create(GetModuleHandleA(NULL), 0x0800, &iid_di8a, &di, NULL) == S_OK && di,
          "dinput8: create");

    if (!di) {
        return;
    }

    x = (void *)1;
    check(((FnQI)DC_SLOT(di, 0))(di, &iid_bad, &x) == E_NOINTERFACE && !x,
          "dinput8: QueryInterface unknown IID");
    check(((FnCreateDevice)DC_SLOT(di, 3))(di, &sys_kbd, &dev, NULL) == S_OK && dev,
          "dinput8: keyboard device");

    if (dev) {
        BYTE caps[160];
        memset(caps, 0xCC, sizeof caps);
        *(DWORD *)caps = 100;
        check(FAILED(((FnGetCaps)DC_SLOT(dev, 3))(dev, caps)) && caps[60] == 0xCC,
              "dinput8: caps of a bad size");
        *(DWORD *)caps = 44;
        check(((FnGetCaps)DC_SLOT(dev, 3))(dev, caps) == S_OK && caps[43] == 0 && caps[44] == 0xCC,
              "dinput8: caps");
        BYTE keys[257];
        int down = 0;
        memset(keys, 0xCC, sizeof keys);
        check(((FnGetState)DC_SLOT(dev, 9))(dev, 256, keys) == S_OK && keys[256] == 0xCC,
              "dinput8: keyboard state");
        for (int i = 0; i < 256; i++) {
            down |= keys[i];
        }
        check(down == 0, "dinput8: no keys without the focus");
        x = (void *)1;
        check(FAILED(((FnCreateEffect)DC_SLOT(dev, 18))(dev, &sys_kbd, NULL, &x, NULL)) && !x,
              "dinput8: no effects");
        ((FnRelease)DC_SLOT(dev, 2))(dev);
    }

    ((FnRelease)DC_SLOT(di, 2))(di);
}

/* ------------------------------------------------------ XAudio 2.7 */

#pragma pack(push, 1)
typedef struct DcXaBuffer {
    UINT32 Flags, AudioBytes;
    const BYTE *pAudioData;
    UINT32 PlayBegin, PlayLength, LoopBegin, LoopLength, LoopCount;
    void *pContext;
} DcXaBuffer;
typedef struct DcXaState {
    void *pCurrentBufferContext;
    UINT32 BuffersQueued;
    UINT64 SamplesPlayed;
} DcXaState;
typedef struct DcWfx {
    WORD tag, channels;
    DWORD rate, bytes_per_sec;
    WORD align, bits, cb;
} DcWfx;
#pragma pack(pop)

static void dc_xaudio27(DcCheck check)
{
    static const GUID clsid = {
        0x5A508685, 0xA254, 0x4FBA, {0x9B, 0x82, 0x9A, 0x24, 0xB0, 0x03, 0x06, 0xAF}};
    static const GUID iid = {
        0x8BCF1F58, 0x9FE7, 0x4583, {0x8A, 0xC6, 0xE2, 0xAD, 0xC4, 0x65, 0xC8, 0xBB}};
    typedef HRESULT(WINAPI * FnCoInit)(void *, DWORD);
    typedef HRESULT(WINAPI * FnCoCreate)(const GUID *, void *, DWORD, const GUID *, void **);
    typedef HRESULT(WINAPI * FnInit)(void *, UINT32, UINT32);
    typedef HRESULT(WINAPI * FnMaster)(void *, void **, UINT32, UINT32, UINT32, UINT32, void *);
    typedef HRESULT(WINAPI * FnSource)(void *, void **, const DcWfx *, UINT32, float, void *,
                                       void *, void *);
    typedef HRESULT(WINAPI * FnStart)(void *, UINT32, UINT32);
    typedef HRESULT(WINAPI * FnSubmit)(void *, const DcXaBuffer *, const void *);
    typedef void(WINAPI * FnState)(void *, DcXaState *);
    typedef void(WINAPI * FnDestroy)(void *);
    typedef ULONG(WINAPI * FnRelease)(void *);

    HMODULE m = LoadLibraryA("ole32.dll");
    FnCoInit init = m ? (FnCoInit)GetProcAddress(m, "CoInitializeEx") : NULL;
    FnCoCreate create = m ? (FnCoCreate)GetProcAddress(m, "CoCreateInstance") : NULL;
    check(init && create, "xaudio: ole32");

    if (!init || !create) {
        return;
    }

    init(NULL, 0);
    void *xa = NULL, *mv = NULL, *sv = NULL;
    check(create(&clsid, NULL, 1, &iid, &xa) == S_OK && xa, "xaudio: CoCreateInstance");

    if (!xa) {
        return;
    }

    check(((FnInit)DC_SLOT(xa, 5))(xa, 0, 1) == S_OK, "xaudio: Initialize");
    check(((FnMaster)DC_SLOT(xa, 10))(xa, &mv, 0, 0, 0, 0, NULL) == S_OK && mv,
          "xaudio: mastering voice");
    static BYTE pcm[4800 * 4]; /* 100 ms of silence */
    DcWfx wfx = {1, 2, 48000, 192000, 4, 16, 0};
    check(((FnSource)DC_SLOT(xa, 8))(xa, &sv, &wfx, 0, 2.0f, NULL, NULL, NULL) == S_OK && sv,
          "xaudio: source voice");

    if (sv) {
        DcXaState st;
        for (int i = 1; i <= 3; i++) {
            DcXaBuffer b;
            memset(&b, 0, sizeof b);
            b.AudioBytes = sizeof pcm;
            b.pAudioData = pcm;
            b.pContext = (void *)(ULONG_PTR)(0x1000 + i);
            check(((FnSubmit)DC_SLOT(sv, 21))(sv, &b, NULL) == S_OK, "xaudio: submit");
        }
        ((FnState)DC_SLOT(sv, 25))(sv, &st);
        check(st.BuffersQueued == 3 && st.pCurrentBufferContext == (void *)0x1001 &&
                  st.SamplesPlayed == 0,
              "xaudio: three buffers queued");
        ((FnStart)DC_SLOT(sv, 19))(sv, 0, 0);
        DWORD t0 = GetTickCount();
        do {
            Sleep(20);
            ((FnState)DC_SLOT(sv, 25))(sv, &st);
        } while (st.BuffersQueued && GetTickCount() - t0 < 5000);
        check(st.BuffersQueued == 0 && st.SamplesPlayed == 3 * 4800,
              "xaudio: buffers play to the end");
        check(GetTickCount() - t0 >= 250, "xaudio: buffers take their time");
        ((FnDestroy)DC_SLOT(sv, 18))(sv);
    }

    if (mv) {
        ((FnDestroy)DC_SLOT(mv, 18))(mv);
    }

    ((FnRelease)DC_SLOT(xa, 2))(xa);
}

static void dc_run_all(DcCheck check)
{
    dc_timer_queue(check);
    dc_dinput8(check);
    dc_xaudio27(check);
}
