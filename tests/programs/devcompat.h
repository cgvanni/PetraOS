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

/* ----------------------------------------- 4. IFileOperation (CLSID_FileOperation, x64) */

#ifdef _WIN64

#ifndef CLSCTX_INPROC_SERVER
#define CLSCTX_INPROC_SERVER 0x1u
#endif
#ifndef FOF_NO_UI
#define FOF_NO_UI 0x0614u
#endif
#ifndef FOF_NOCOPYSECURITYATTRIBS
#define FOF_NOCOPYSECURITYATTRIBS 0x0800u
#endif
#ifndef FOFX_EARLYFAILURE
#define FOFX_EARLYFAILURE 0x00100000u
#endif

static void dc_write_file(const wchar_t *path, const char *data)
{
    HANDLE h =
        CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD n = 0;
        WriteFile(h, data, (DWORD)strlen(data), &n, NULL);
        CloseHandle(h);
    }
}

static int dc_read_equals(const wchar_t *path, const char *expected)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }

    char buf[64];
    DWORD n = 0;
    BOOL ok = ReadFile(h, buf, sizeof buf - 1, &n, NULL);
    CloseHandle(h);

    if (!ok) {
        return 0;
    }

    buf[n] = 0;
    return strcmp(buf, expected) == 0;
}

static void dc_fo_cleanup(void)
{
    DeleteFileW(L"C:\\_fo_test\\dl.tmp");
    DeleteFileW(L"C:\\_fo_test\\final.zip");
    DeleteFileW(L"C:\\_fo_test\\FINAL.ZIP");
    DeleteFileW(L"C:\\_fo_test\\b1.tmp");
    DeleteFileW(L"C:\\_fo_test\\b1.out");
    DeleteFileW(L"C:\\_fo_test\\sub\\final.zip");
    DeleteFileW(L"C:\\_fo_test\\sub\\renamed.zip");
    RemoveDirectoryW(L"C:\\_fo_test\\sub");
    RemoveDirectoryW(L"C:\\_fo_test\\keepdir");
    RemoveDirectoryW(L"C:\\_fo_test");
}

static void dc_file_operation(DcCheck check)
{
    static const GUID clsid_fo = {
        0x3AD05575u, 0x8857u, 0x4850u, {0x92, 0x77, 0x11, 0xB8, 0x5B, 0xDB, 0x8E, 0x09}};
    static const GUID iid_fo = {
        0x947AAB5Fu, 0x0A5Cu, 0x4C13u, {0xB4, 0xD6, 0x4B, 0xF7, 0x83, 0x6F, 0xC9, 0xF8}};
    static const GUID iid_si = {
        0x43826D1Eu, 0xE718u, 0x42EEu, {0xBC, 0x55, 0xA1, 0xE2, 0x61, 0xC3, 0x7B, 0xFE}};
    static const GUID iid_bad = {
        0x11111111u, 0x2222u, 0x3333u, {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB}};

    typedef HRESULT(WINAPI * FnCoCreate)(const GUID *, void *, DWORD, const GUID *, void **);
    typedef HRESULT(WINAPI * FnCreateItem)(PCWSTR, void *, const GUID *, void **);
    typedef HRESULT(WINAPI * FnQI)(void *, const GUID *, void **);
    typedef ULONG(WINAPI * FnRef)(void *);
    typedef HRESULT(WINAPI * FnAdvise)(void *, void *, DWORD *);
    typedef HRESULT(WINAPI * FnSetFlags)(void *, DWORD);
    typedef HRESULT(WINAPI * FnRename)(void *, void *, PCWSTR, void *);
    typedef HRESULT(WINAPI * FnMoveCopy)(void *, void *, void *, PCWSTR, void *);
    typedef HRESULT(WINAPI * FnDelete)(void *, void *, void *);
    typedef HRESULT(WINAPI * FnPerform)(void *);
    typedef HRESULT(WINAPI * FnAborted)(void *, BOOL *);

    HMODULE hole = LoadLibraryA("ole32.dll");
    HMODULE hsh = LoadLibraryA("shell32.dll");
    FnCoCreate pCoCreate = hole ? (FnCoCreate)GetProcAddress(hole, "CoCreateInstance") : NULL;
    FnCreateItem pCreateItem =
        hsh ? (FnCreateItem)GetProcAddress(hsh, "SHCreateItemFromParsingName") : NULL;
    check(pCoCreate && pCreateItem, "fileop: ole32 + shell32 exports");

    if (!pCoCreate || !pCreateItem) {
        return;
    }

    void *bad_out = (void *)1;
    check(pCoCreate(&clsid_fo, NULL, CLSCTX_INPROC_SERVER, &iid_bad, &bad_out) == E_NOINTERFACE &&
              bad_out == NULL,
          "fileop: CoCreateInstance bad IID -> E_NOINTERFACE");

    void *fo = NULL;
    check(pCoCreate(&clsid_fo, NULL, CLSCTX_INPROC_SERVER, &iid_fo, &fo) == S_OK && fo != NULL,
          "fileop: CoCreateInstance(CLSID_FileOperation)");

    if (!fo) {
        return;
    }

    void *qi_out = NULL;
    check(((FnQI)DC_SLOT(fo, 0))(fo, &iid_fo, &qi_out) == S_OK && qi_out == fo,
          "fileop: QueryInterface(IID_IFileOperation)");
    check(((FnRef)DC_SLOT(fo, 2))(fo) == 1, "fileop: Release after QI");
    check(((FnQI)DC_SLOT(fo, 0))(fo, &iid_bad, &qi_out) == E_NOINTERFACE && qi_out == NULL,
          "fileop: QueryInterface(unknown) -> E_NOINTERFACE");

    DWORD cookie = 0;
    check(((FnAdvise)DC_SLOT(fo, 3))(fo, NULL, &cookie) == E_NOTIMPL,
          "fileop: unimplemented Advise -> E_NOTIMPL");

    dc_fo_cleanup();
    CreateDirectoryW(L"C:\\_fo_test", NULL);
    CreateDirectoryW(L"C:\\_fo_test\\sub", NULL);
    CreateDirectoryW(L"C:\\_fo_test\\keepdir", NULL);
    dc_write_file(L"C:\\_fo_test\\dl.tmp", "payload-v1");

    void *si_src = NULL;
    void *si_dir = NULL;
    void *si_sub = NULL;
    check(pCreateItem(L"C:\\_fo_test\\dl.tmp", NULL, &iid_si, &si_src) == S_OK &&
              pCreateItem(L"C:\\_fo_test", NULL, &iid_si, &si_dir) == S_OK &&
              pCreateItem(L"C:\\_fo_test\\sub", NULL, &iid_si, &si_sub) == S_OK,
          "fileop: SHCreateItemFromParsingName");

    /* 1. Chromium download finalize: MoveItem .tmp -> final.zip with FOF_NO_UI | FOFX_EARLYFAILURE
     */
    const DWORD k_chrome_flags = FOF_NO_UI | FOF_NOCOPYSECURITYATTRIBS | FOFX_EARLYFAILURE;
    check(((FnSetFlags)DC_SLOT(fo, 5))(fo, k_chrome_flags) == S_OK, "fileop: SetOperationFlags");
    check(((FnMoveCopy)DC_SLOT(fo, 14))(fo, si_src, si_dir, L"..\\escape.zip", NULL) ==
              E_INVALIDARG,
          "fileop: MoveItem rejects path traversal");
    check(((FnRename)DC_SLOT(fo, 12))(fo, si_src, L"", NULL) == E_INVALIDARG,
          "fileop: RenameItem rejects empty name");
    check(((FnRename)DC_SLOT(fo, 12))(fo, si_src, L"..\\bad.zip", NULL) == E_INVALIDARG,
          "fileop: RenameItem rejects path traversal");
    check(((FnMoveCopy)DC_SLOT(fo, 14))(fo, si_src, si_dir, L"final.zip", NULL) == S_OK,
          "fileop: MoveItem queued");
    check(((FnPerform)DC_SLOT(fo, 21))(fo) == S_OK, "fileop: PerformOperations move");
    BOOL aborted = TRUE;
    check(((FnAborted)DC_SLOT(fo, 22))(fo, &aborted) == S_OK && !aborted,
          "fileop: GetAnyOperationsAborted == FALSE");
    check(GetFileAttributesW(L"C:\\_fo_test\\dl.tmp") == INVALID_FILE_ATTRIBUTES &&
              dc_read_equals(L"C:\\_fo_test\\final.zip", "payload-v1"),
          "fileop: moved file contents match");

    /* 2. Overwrite existing destination with FOF_NOCONFIRMATION vs fail without it */
    dc_write_file(L"C:\\_fo_test\\dl.tmp", "payload-v2");
    check(((FnSetFlags)DC_SLOT(fo, 5))(fo, 0) == S_OK, "fileop: clear flags");
    check(((FnMoveCopy)DC_SLOT(fo, 14))(fo, si_src, si_dir, L"final.zip", NULL) == S_OK,
          "fileop: MoveItem collision queued");
    HRESULT hr_col = ((FnPerform)DC_SLOT(fo, 21))(fo);
    aborted = FALSE;
    ((FnAborted)DC_SLOT(fo, 22))(fo, &aborted);
    check(FAILED(hr_col) && aborted && dc_read_equals(L"C:\\_fo_test\\final.zip", "payload-v1"),
          "fileop: collision fails without FOF_NOCONFIRMATION");

    check(((FnSetFlags)DC_SLOT(fo, 5))(fo, k_chrome_flags) == S_OK, "fileop: restore flags");
    check(((FnMoveCopy)DC_SLOT(fo, 14))(fo, si_src, si_dir, L"final.zip", NULL) == S_OK,
          "fileop: MoveItem overwrite queued");
    check(((FnPerform)DC_SLOT(fo, 21))(fo) == S_OK &&
              dc_read_equals(L"C:\\_fo_test\\final.zip", "payload-v2"),
          "fileop: MoveItem overwrites with FOF_NOCONFIRMATION");

    /* 3. Same-file move, case-only rename, and move onto existing directory must fail */
    void *si_fin = NULL;
    void *si_sub_fin = NULL;
    void *si_ren = NULL;
    void *si_miss = NULL;
    void *si_b1 = NULL;
    pCreateItem(L"C:\\_fo_test\\final.zip", NULL, &iid_si, &si_fin);
    check(((FnMoveCopy)DC_SLOT(fo, 14))(fo, si_fin, si_dir, L"final.zip", NULL) == S_OK &&
              ((FnPerform)DC_SLOT(fo, 21))(fo) == S_OK &&
              dc_read_equals(L"C:\\_fo_test\\final.zip", "payload-v2"),
          "fileop: same-file move is safe no-op");
    check(((FnRename)DC_SLOT(fo, 12))(fo, si_fin, L"FINAL.ZIP", NULL) == S_OK &&
              ((FnPerform)DC_SLOT(fo, 21))(fo) == S_OK &&
              dc_read_equals(L"C:\\_fo_test\\FINAL.ZIP", "payload-v2"),
          "fileop: case-only rename");
    check(((FnMoveCopy)DC_SLOT(fo, 14))(fo, si_fin, si_dir, L"keepdir", NULL) == S_OK &&
              FAILED(((FnPerform)DC_SLOT(fo, 21))(fo)) &&
              (GetFileAttributesW(L"C:\\_fo_test\\keepdir") & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
              dc_read_equals(L"C:\\_fo_test\\FINAL.ZIP", "payload-v2"),
          "fileop: move onto existing directory fails and keeps dir");

    /* 4. FOFX_EARLYFAILURE stops 2-op batch on first error; without it, 2nd op runs */
    dc_write_file(L"C:\\_fo_test\\b1.tmp", "batch");
    pCreateItem(L"C:\\_fo_test\\missing.tmp", NULL, &iid_si, &si_miss);
    pCreateItem(L"C:\\_fo_test\\b1.tmp", NULL, &iid_si, &si_b1);
    check(((FnSetFlags)DC_SLOT(fo, 5))(fo, k_chrome_flags) == S_OK &&
              ((FnMoveCopy)DC_SLOT(fo, 14))(fo, si_miss, si_dir, L"m.out", NULL) == S_OK &&
              ((FnMoveCopy)DC_SLOT(fo, 14))(fo, si_b1, si_dir, L"b1.out", NULL) == S_OK &&
              FAILED(((FnPerform)DC_SLOT(fo, 21))(fo)) &&
              GetFileAttributesW(L"C:\\_fo_test\\b1.out") == INVALID_FILE_ATTRIBUTES,
          "fileop: FOFX_EARLYFAILURE stops batch after first error");

    check(((FnSetFlags)DC_SLOT(fo, 5))(fo, FOF_NO_UI) == S_OK &&
              ((FnMoveCopy)DC_SLOT(fo, 14))(fo, si_miss, si_dir, L"m.out", NULL) == S_OK &&
              ((FnMoveCopy)DC_SLOT(fo, 14))(fo, si_b1, si_dir, L"b1.out", NULL) == S_OK &&
              FAILED(((FnPerform)DC_SLOT(fo, 21))(fo)) &&
              dc_read_equals(L"C:\\_fo_test\\b1.out", "batch"),
          "fileop: batch without FOFX_EARLYFAILURE continues to 2nd op");

    /* 5. CopyItem, MoveItem with NULL name, RenameItem, DeleteItem */
    check(((FnSetFlags)DC_SLOT(fo, 5))(fo, k_chrome_flags) == S_OK &&
              ((FnMoveCopy)DC_SLOT(fo, 16))(fo, si_fin, si_sub, NULL, NULL) == S_OK &&
              ((FnPerform)DC_SLOT(fo, 21))(fo) == S_OK &&
              dc_read_equals(L"C:\\_fo_test\\sub\\final.zip", "payload-v2"),
          "fileop: CopyItem with NULL name");

    pCreateItem(L"C:\\_fo_test\\sub\\final.zip", NULL, &iid_si, &si_sub_fin);
    check(((FnRename)DC_SLOT(fo, 12))(fo, si_sub_fin, L"renamed.zip", NULL) == S_OK &&
              ((FnPerform)DC_SLOT(fo, 21))(fo) == S_OK &&
              dc_read_equals(L"C:\\_fo_test\\sub\\renamed.zip", "payload-v2"),
          "fileop: RenameItem");

    check(((FnMoveCopy)DC_SLOT(fo, 14))(fo, si_fin, si_sub, NULL, NULL) == S_OK &&
              ((FnPerform)DC_SLOT(fo, 21))(fo) == S_OK &&
              GetFileAttributesW(L"C:\\_fo_test\\final.zip") == INVALID_FILE_ATTRIBUTES &&
              dc_read_equals(L"C:\\_fo_test\\sub\\final.zip", "payload-v2"),
          "fileop: MoveItem with NULL name");

    pCreateItem(L"C:\\_fo_test\\sub\\renamed.zip", NULL, &iid_si, &si_ren);
    check(((FnDelete)DC_SLOT(fo, 18))(fo, si_ren, NULL) == S_OK &&
              ((FnDelete)DC_SLOT(fo, 18))(fo, si_sub_fin, NULL) == S_OK &&
              ((FnPerform)DC_SLOT(fo, 21))(fo) == S_OK &&
              GetFileAttributesW(L"C:\\_fo_test\\sub\\renamed.zip") == INVALID_FILE_ATTRIBUTES &&
              GetFileAttributesW(L"C:\\_fo_test\\sub\\final.zip") == INVALID_FILE_ATTRIBUTES,
          "fileop: DeleteItem batch");

    /* Cleanup */
    dc_fo_cleanup();

    if (si_src) {
        ((FnRef)DC_SLOT(si_src, 2))(si_src);
    }

    if (si_dir) {
        ((FnRef)DC_SLOT(si_dir, 2))(si_dir);
    }

    if (si_sub) {
        ((FnRef)DC_SLOT(si_sub, 2))(si_sub);
    }

    if (si_fin) {
        ((FnRef)DC_SLOT(si_fin, 2))(si_fin);
    }

    if (si_sub_fin) {
        ((FnRef)DC_SLOT(si_sub_fin, 2))(si_sub_fin);
    }

    if (si_ren) {
        ((FnRef)DC_SLOT(si_ren, 2))(si_ren);
    }

    if (si_miss) {
        ((FnRef)DC_SLOT(si_miss, 2))(si_miss);
    }

    if (si_b1) {
        ((FnRef)DC_SLOT(si_b1, 2))(si_b1);
    }

    check(((FnRef)DC_SLOT(fo, 2))(fo) == 0, "fileop: final Release");
}

#endif /* _WIN64 */

static void dc_run_all(DcCheck check)
{
    dc_timer_queue(check);
    dc_dinput8(check);
    dc_xaudio27(check);
#ifdef _WIN64
    dc_file_operation(check);
#endif
}
