/* win32_support.c -- Other DLLs: advapi32 (tokens, SIDs), shell32, ole32, oleaut32, secur32,
 * crypt32, psapi and the functions that report "not available".
 *
 * Known gaps:
 *   - CreateWellKnownSid implements the fixed non-domain WELL_KNOWN_SID_TYPE
 *     values; domain-relative and other unimplemented enum values fail with
 *     ERROR_CALL_NOT_IMPLEMENTED.
 *   - PetraOS has no Windows token privilege model or Authz DACL evaluation:
 *     PrivilegeCheck reports FALSE when any privilege is required, and
 *     AuthzAccessCheck fails with ERROR_CALL_NOT_IMPLEMENTED.
 *   - SHBrowseForFolderA/W rejects non-NULL lpfn callbacks with
 *     ERROR_CALL_NOT_IMPLEMENTED and ignores ulFlags beyond folder selection.
 */
#include "win32_int.h"
#include "file32.h"
#include "net.h"
#include "gui.h"

#define ERROR_NO_TOKEN 1008

/* ------------------------------------------- advapi32 / shell32 / bcryptprimitives */

#define H_TOKEN_DEFAULT 0x67001ull

static int token_handle_valid(u64 h)
{
    return h == H_TOKEN_DEFAULT || h == (u64)-4 || h == (u64)-5 || h == (u64)-6;
}

static void fill_default_user_sid(u8 *sid)
{
    /* S-1-5-21-0-0-0-1000 (28 bytes) */
    memset(sid, 0, 28);
    sid[0] = SID_REVISION;
    sid[1] = 5;
    sid[7] = SECURITY_NT_AUTHORITY_ID;
    *(u32 *)(sid + 8) = SECURITY_NT_NON_UNIQUE;
    *(u32 *)(sid + 24) = 1000;
}

u64 OpenProcessToken(u64 *a)
{
    if (!a[2] || !uok(a[2], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)a[2] = H_TOKEN_DEFAULT;
    return 1;
}

u64 GetTokenInformation(u64 *a)
{
    /* (TokenHandle, TokenInformationClass, TokenInformation, TokenInformationLength, ReturnLength)
     */
    u32 cls = (u32)a[1], cap = (u32)a[3];

    if (!a[4] || !uok(a[4], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (!token_handle_valid(a[0])) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u32 need = 0;
    switch (cls) {
    case TokenUser: need = 16 + 28; break;
    case TokenGroups:
    case TokenRestrictedSids: need = 4; break;
    case TokenOwner:
    case TokenPrimaryGroup: need = 8 + 28; break;
    case TokenSessionId:
    case TokenElevationType:
    case TokenElevation:
    case TokenIsAppContainer: need = 4; break;
    case TokenIntegrityLevel: need = 16 + 12; break;
    default: return fail(ERROR_INVALID_PARAMETER);
    }
    *(u32 *)a[4] = need;

    if (!a[2] || cap < need) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!uok(a[2], need, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u8 *out = (u8 *)a[2];
    memset(out, 0, need);
    switch (cls) {
    case TokenUser:
        *(u64 *)(out + 0) = a[2] + 16;
        fill_default_user_sid(out + 16);
        break;
    case TokenOwner:
    case TokenPrimaryGroup:
        *(u64 *)(out + 0) = a[2] + 8;
        fill_default_user_sid(out + 8);
        break;
    case TokenSessionId: *(u32 *)out = 1; break;
    case TokenElevationType: *(u32 *)out = TokenElevationTypeDefault; break;
    case TokenElevation: *(u32 *)out = 0; break; /* not elevated */
    case TokenIsAppContainer: *(u32 *)out = 0; break;
    case TokenIntegrityLevel: /* S-1-16-8192 (Medium) */
        *(u64 *)(out + 0) = a[2] + 16;
        *(u32 *)(out + 8) = SE_GROUP_INTEGRITY | SE_GROUP_INTEGRITY_ENABLED;
        out[16] = SID_REVISION;
        out[17] = 1;
        out[23] = SECURITY_MANDATORY_LABEL_AUTHORITY_ID;
        *(u32 *)(out + 24) = SECURITY_MANDATORY_MEDIUM_RID;
        break;
    default: break;
    }
    return 1;
}

u64 IsValidSid(u64 *a) { return a[0] && uok(a[0], 8, 0); }

u64 GetLengthSid(u64 *a)
{
    if (!a[0] || !uok(a[0], 8, 0)) {
        return 0;
    }

    return (u32)WIN_OFF(WinSid, sub_auth) + 4u * (u32)((const u8 *)a[0])[1];
}

u64 CopySid(u64 *a)
{
    u32 cb = (u32)a[0], need = (u32)GetLengthSid(&a[2]);
    if (!need || cb < need || !uok(a[1], need, 1) || !uok(a[2], need, 0)) {
        return 0;
    }

    memcpy((void *)a[1], (const void *)a[2], need);
    return 1;
}

u64 GetSidSubAuthorityCount(u64 *a) { return (a[0] && uok(a[0], 8, 0)) ? a[0] + 1 : 0; }

u64 GetSidSubAuthority(u64 *a)
{
    u32 idx = (u32)a[1];
    return (a[0] && uok(a[0], WIN_OFF(WinSid, sub_auth) + 4ull * ((u64)idx + 1), 0))
               ? a[0] + WIN_OFF(WinSid, sub_auth) + 4ull * idx
               : 0;
}

u64 LookupPrivilegeValueW(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

/* No privilege can be enabled. The documented result is success with this last error. */
u64 AdjustTokenPrivileges(u64 *a)
{
    (void)a;
    w32_set_err(ERROR_NOT_ALL_ASSIGNED);
    return 1;
}

u64 CryptAcquireContextW(u64 *a)
{
    if (a[0] && uok(a[0], 8, 1)) {
        *(u64 *)a[0] = 0x77770001ull;
    }

    return 1;
}

/* No credential is ever stored (CredWriteW fails). */
u64 CredDeleteW(u64 *a)
{
    (void)a;
    return fail(ERROR_NOT_FOUND);
}

u64 CryptReleaseContext(u64 *a)
{
    (void)a;
    return 1;
}

/* ---------------------- COM / DWM / IMM / PSAPI / PDH / SetupAPI / UIA */

u64 stub_s_ok(u64 *a)
{
    (void)a;
    return 0;
}

u64 stub_e_notimpl(u64 *a)
{
    (void)a;
    return E_NOTIMPL;
}

u64 stub_e_notfound(u64 *a)
{
    (void)a;
    return E_NOTFOUND;
}

u64 stub_zero(u64 *a)
{
    (void)a;
    return 0;
}

u64 stub_unimpl_fail(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 stub_one(u64 *a)
{
    (void)a;
    return 1;
}

u64 stub_inv_h(u64 *a)
{
    (void)a;
    return fail_h(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 mm_qi(u64 *a)
{
    if (a[2] && uok(a[2], 8, 1)) {
        *(u64 *)a[2] = a[0];
    }

    return S_OK;
}

u64 mm_enum_endpoints(u64 *a) /* (this, flow, mask, &ppDevices) */
{
    if (!a[3] || !uok(a[3], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[3] = INFO_MM_OBJS + 8; /* dummy empty IMMDeviceCollection */
    return 0;
}

u64 mm_get_default(u64 *a) /* (this, flow, role, &ppEndpoint) */
{
    if (a[3] && uok(a[3], 8, 1)) {
        *(u64 *)a[3] = 0;
    }

    return E_NOTFOUND; /* no audio devices */
}

u64 mm_coll_count(u64 *a) /* (this, &pcDevices) */
{
    if (a[1] && uok(a[1], 4, 1)) {
        *(u32 *)a[1] = 0;
    }

    return S_OK; /* 0 devices */
}

u64 CoCreateInstance(u64 *a)
{
    if (a[4] && uok(a[4], 8, 1)) {
        *(u64 *)a[4] = 0;
    }

    if (a[0] && uok(a[0], 16, 0) && a[4] && uok(a[4], 8, 1)) {
        u8 clsid[16];
        memcpy(clsid, (const void *)a[0], 16);

        u64 hr = 0;
        if (win32_co_create_filedlg(clsid, a[3], a[4], &hr)) {
            return hr;
        }

        if (win32_co_create_audio(clsid, a[4], &hr)) {
            return hr;
        }
    }

    return REGDB_E_CLASSNOTREG;
}

u64 CoTaskMemAlloc(u64 *a) { return heap_alloc(a[0] ? a[0] : 1, 0); }

u64 CoTaskMemFree(u64 *a)
{
    if (a[0]) {
        heap_free(a[0]);
    }

    return 0;
}

u64 CoIncrementMTAUsage(u64 *a)
{
    if (a[0] && uok(a[0], 8, 1)) {
        *(u64 *)a[0] = 1;
    }

    return 0;
}

u64 CoCreateFreeThreadedMarshaler(u64 *a)
{
    if (a[1] && uok(a[1], 8, 1)) {
        *(u64 *)a[1] = 0;
    }

    return E_NOINTERFACE;
}

/* mscoree.dll!CLRCreateInstance(rclsid, riid, ppInterface) -> E_NOTIMPL.
   Needed by cpptools-srv2.exe (VSCode C/C++ IntelliSense server), which probes
   for .NET CLR on startup and cleanly skips CLR hosting when unavailable. */
u64 CLRCreateInstance(u64 *a)
{
    if (!a[2]) {
        return E_POINTER;
    }

    if (IS_WOW64) {
        if (!uok(a[2], 4, 1)) {
            return E_POINTER;
        }

        *(u32 *)a[2] = 0;
    } else {
        if (!uok(a[2], 8, 1)) {
            return E_POINTER;
        }

        *(u64 *)a[2] = 0;
    }

    return E_NOTIMPL;
}

#define WINRT_UIS_MAGIC 0x55495331u /* 'UIS1' */

typedef struct WinrtUisSub {
    u64 vtbl;     /* +0: pointer to interface vtable */
    u32 magic;    /* +8: WINRT_UIS_MAGIC */
    u32 back_off; /* +12: byte offset from this sub-object to WinrtUisObj */
} WinrtUisSub;

typedef struct WinrtUisObj {
    WinrtUisSub main_if;  /* +0:  IUnknown / IInspectable / IAgileObject / IActivationFactory /
                             IUISettings3 */
    WinrtUisSub uis1_if;  /* +16: IUISettings */
    WinrtUisSub uis2_if;  /* +32: IUISettings2 */
    WinrtUisSub uis45_if; /* +48: IUISettings4 / IUISettings5 */
    u32 kind;             /* +64: 1 = activation factory, 2 = UISettings instance */
    u32 refcnt;           /* +68: shared COM reference count */
    u64 vt_main[9];       /* primary vtable (IActivationFactory or IUISettings3) */
    u64 vt_uis1[19];      /* IUISettings vtable (slots 0..18) */
    u64 vt_uis2[9];       /* IUISettings2 vtable (slots 0..8) */
    u64 vt_uis45[9];      /* IUISettings4 / IUISettings5 vtable (slots 0..8) */
} WinrtUisObj;

typedef char winrt_uis_layout_chk[(sizeof(WinrtUisSub) == 16) ? 1 : -1];

/* Returns: 0 = unsupported, 1 = main_if, 2 = uis1_if (IUISettings), 3 = uis2_if (IUISettings2/4/5)
 */
static int winrt_uis_iid_slot(u32 kind, const u8 iid[16])
{
    static const u8 k_iunknown[16] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                      0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
    static const u8 k_iinspectable[16] = {0xE0, 0xE2, 0x86, 0xAF, 0x2D, 0xB1, 0x6A, 0x4C,
                                          0x9C, 0x5A, 0xD7, 0xAA, 0x65, 0x10, 0x1E, 0x90};
    static const u8 k_iagile[16] = {0x94, 0x2B, 0xEA, 0x94, 0xCC, 0xE9, 0xE0, 0x49,
                                    0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90};
    static const u8 k_ifact[16] = {0x35, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                   0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
    /* IUISettings {85361600-1C63-4627-BCB1-3A89E0BC9C55} */
    static const u8 k_iuis[16] = {0x00, 0x16, 0x36, 0x85, 0x63, 0x1C, 0x27, 0x46,
                                  0xBC, 0xB1, 0x3A, 0x89, 0xE0, 0xBC, 0x9C, 0x55};
    /* IUISettings2 {BAD82401-2721-44F9-BB91-2BB228BE442F} */
    static const u8 k_iuis2[16] = {0x01, 0x24, 0xD8, 0xBA, 0x21, 0x27, 0xF9, 0x44,
                                   0xBB, 0x91, 0x2B, 0xB2, 0x28, 0xBE, 0x44, 0x2F};
    /* IUISettings3 {03021BE4-5254-4781-8194-5168F7D06D7B} */
    static const u8 k_iuis3[16] = {0xE4, 0x1B, 0x02, 0x03, 0x54, 0x52, 0x81, 0x47,
                                   0x81, 0x94, 0x51, 0x68, 0xF7, 0xD0, 0x6D, 0x7B};
    /* IUISettings4 {52BB3002-919B-4D6B-9B78-8DD66FF4B93B} */
    static const u8 k_iuis4[16] = {0x02, 0x30, 0xBB, 0x52, 0x9B, 0x91, 0x6B, 0x4D,
                                   0x9B, 0x78, 0x8D, 0xD6, 0x6F, 0xF4, 0xB9, 0x3B};
    /* IUISettings5 {5349D588-0CB5-5F05-BD34-706B3231F0BD} */
    static const u8 k_iuis5[16] = {0x88, 0xD5, 0x49, 0x53, 0xB5, 0x0C, 0x05, 0x5F,
                                   0xBD, 0x34, 0x70, 0x6B, 0x32, 0x31, 0xF0, 0xBD};

    if (memcmp(iid, k_iunknown, 16) == 0 || memcmp(iid, k_iinspectable, 16) == 0 ||
        memcmp(iid, k_iagile, 16) == 0) {
        return 1;
    }

    if (kind == 1 && memcmp(iid, k_ifact, 16) == 0) {
        return 1;
    }

    if (kind == 2) {
        if (memcmp(iid, k_iuis3, 16) == 0) {
            return 1;
        }

        if (memcmp(iid, k_iuis, 16) == 0) {
            return 2;
        }

        if (memcmp(iid, k_iuis2, 16) == 0) {
            return 3;
        }

        if (memcmp(iid, k_iuis4, 16) == 0 || memcmp(iid, k_iuis5, 16) == 0) {
            return 4;
        }
    }

    return 0;
}

static WinrtUisObj *winrt_uis_base(u64 self)
{
    if (!self || !uok(self, sizeof(WinrtUisSub), 1)) {
        return NULL;
    }

    const WinrtUisSub *sub = (const WinrtUisSub *)self;
    if (sub->magic != WINRT_UIS_MAGIC) {
        return NULL;
    }

    u32 off = sub->back_off;
    if (off != 0u && off != (u32)sizeof(WinrtUisSub) && off != 2u * (u32)sizeof(WinrtUisSub) &&
        off != 3u * (u32)sizeof(WinrtUisSub)) {
        return NULL;
    }

    if (self < (u64)off) {
        return NULL;
    }

    u64 base = self - (u64)off;
    if (!uok(base, sizeof(WinrtUisObj), 1)) {
        return NULL;
    }

    WinrtUisObj *o = (WinrtUisObj *)base;
    if (o->main_if.magic != WINRT_UIS_MAGIC || (o->kind != 1u && o->kind != 2u)) {
        return NULL;
    }

    return o;
}

u64 winrt_uis_qi(u64 *a)
{
    u64 self = a[0], riid = a[1], ppv = a[2];

    if (!ppv || !uok(ppv, 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)ppv = 0;

    if (!riid || !uok(riid, 16, 0)) {
        return E_INVALIDARG;
    }

    WinrtUisObj *o = winrt_uis_base(self);
    if (!o) {
        return E_INVALIDARG;
    }

    u8 iid[16];
    memcpy(iid, (const void *)riid, 16);

    int slot = winrt_uis_iid_slot(o->kind, iid);
    if (!slot) {
        return E_NOINTERFACE;
    }

    if (o->refcnt < 0xFFFFFFFFu) {
        o->refcnt++;
    }

    if (slot == 2) {
        *(u64 *)ppv = (u64)&o->uis1_if;
    } else if (slot == 3) {
        *(u64 *)ppv = (u64)&o->uis2_if;
    } else if (slot == 4) {
        *(u64 *)ppv = (u64)&o->uis45_if;
    } else {
        *(u64 *)ppv = (u64)&o->main_if;
    }

    return S_OK;
}

u64 winrt_uis_addref(u64 *a)
{
    WinrtUisObj *o = winrt_uis_base(a[0]);
    if (!o) {
        return 0;
    }

    if (o->refcnt < 0xFFFFFFFFu) {
        o->refcnt++;
    }

    return o->refcnt;
}

u64 winrt_uis_release(u64 *a)
{
    WinrtUisObj *o = winrt_uis_base(a[0]);
    if (!o || !o->refcnt) {
        return 0;
    }

    u32 rc = --o->refcnt;
    if (!rc) {
        o->kind = 0;
        o->main_if.magic = 0;
        o->uis1_if.magic = 0;
        o->uis2_if.magic = 0;
        o->uis45_if.magic = 0;
        heap_free((u64)o);
    }

    return rc;
}

u64 winrt_uis_get_color(u64 *a)
{
    /* IUISettings3::GetColorValue(this, UIColorType type, Color *out) */
    if (!a[2] || !uok(a[2], 4, 1)) {
        return E_INVALIDARG;
    }

    static const u32 k_colors[9] = {
        0xFFFFFFFFu, /* 0 Background: white (A=255,R=255,G=255,B=255) */
        0x000000FFu, /* 1 Foreground: black (A=255,R=0,G=0,B=0) */
        0x8A3B00FFu, /* 2 AccentDark3 */
        0xA64B00FFu, /* 3 AccentDark2 */
        0xBF6300FFu, /* 4 AccentDark1 */
        0xD47800FFu, /* 5 Accent: Windows blue (#0078D4) */
        0xE39442FFu, /* 6 AccentLight1 */
        0xF0B276FFu, /* 7 AccentLight2 */
        0xF7D1A6FFu, /* 8 AccentLight3 */
    };
    u32 idx = (u32)a[1];
    *(u32 *)a[2] = idx < 9 ? k_colors[idx] : 0xD47800FFu;
    return S_OK;
}

/* AUDIO-3: default property getters & event registration for IUISettings/2/3/4/5 */
u64 winrt_uis_get_bool_true(u64 *a)
{
    if (!a[1] || !uok(a[1], 1, 1)) {
        return E_POINTER;
    }

    *(u8 *)a[1] = 1u;
    return 0;
}

u64 winrt_uis_get_bool_false(u64 *a)
{
    if (!a[1] || !uok(a[1], 1, 1)) {
        return E_POINTER;
    }

    *(u8 *)a[1] = 0u;
    return 0;
}

u64 winrt_uis_get_u32_1(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    *(u32 *)a[1] = 1u;
    return 0;
}

u64 winrt_uis_get_msg_dur(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    *(u32 *)a[1] = 5u;
    return 0;
}

u64 winrt_uis_get_caret_blink(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    *(u32 *)a[1] = 530u;
    return 0;
}

u64 winrt_uis_get_dblclick(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    *(u32 *)a[1] = 500u;
    return 0;
}

u64 winrt_uis_get_hover(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_POINTER;
    }

    *(u32 *)a[1] = 400u;
    return 0;
}

u64 winrt_uis_get_size_32(u64 *a)
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_POINTER;
    }

    ((u32 *)a[1])[0] = 0x42000000u; /* 32.0f */
    ((u32 *)a[1])[1] = 0x42000000u;
    return 0;
}

u64 winrt_uis_get_size_17(u64 *a)
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_POINTER;
    }

    ((u32 *)a[1])[0] = 0x41880000u; /* 17.0f */
    ((u32 *)a[1])[1] = 0x41880000u;
    return 0;
}

u64 winrt_uis_get_elem_color(u64 *a)
{
    if (!a[2] || !uok(a[2], 4, 1)) {
        return E_POINTER;
    }

    static const u32 k_elem[13] = {
        0xD1B499FFu, 0x000000FFu, 0xF0F0F0FFu, 0x000000FFu, 0x000000FFu, 0x6D6D6DFFu, 0xD77800FFu,
        0xFFFFFFFFu, 0xCC6600FFu, 0xDCE4F4FFu, 0x000000FFu, 0xFFFFFFFFu, 0x000000FFu,
    };
    u32 idx = (u32)a[1];
    *(u32 *)a[2] = idx < 13 ? k_elem[idx] : 0xFFFFFFFFu;
    return 0;
}

u64 winrt_uis_get_text_scale(u64 *a)
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)a[1] = 0x3FF0000000000000ull; /* IEEE-754 double 1.0 */
    return 0;
}

u64 winrt_uis_add_event(u64 *a)
{
    if (!a[2] || !uok(a[2], 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)a[2] = 1ull;
    return 0;
}

u64 winrt_uis_activate(u64 *a)
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[1] = 0;

    u64 mem = heap_alloc(sizeof(WinrtUisObj), HEAP_ZERO_MEMORY);
    if (!mem) {
        return E_OUTOFMEMORY;
    }

    WinrtUisObj *o = (WinrtUisObj *)mem;
    u64 f_qi = builtin_fn(-1, "_PetraWinrtQI");
    u64 f_ar = builtin_fn(-1, "_PetraWinrtAddRef");
    u64 f_rel = builtin_fn(-1, "_PetraWinrtRelease");
    u64 f_ni = builtin_fn(-1, "_PetraShNotImpl");
    u64 f_ok = builtin_fn(-1, "_PetraMmOk");
    u64 f_add = builtin_fn(-1, "_PetraWinrtAddEvt");
    u64 f_bt = builtin_fn(-1, "_PetraWinrtBoolT");

    o->main_if.vtbl = (u64)o->vt_main;
    o->main_if.magic = WINRT_UIS_MAGIC;
    o->main_if.back_off = 0u;
    o->uis1_if.vtbl = (u64)o->vt_uis1;
    o->uis1_if.magic = WINRT_UIS_MAGIC;
    o->uis1_if.back_off = (u32)sizeof(WinrtUisSub);
    o->uis2_if.vtbl = (u64)o->vt_uis2;
    o->uis2_if.magic = WINRT_UIS_MAGIC;
    o->uis2_if.back_off = 2u * (u32)sizeof(WinrtUisSub);
    o->uis45_if.vtbl = (u64)o->vt_uis45;
    o->uis45_if.magic = WINRT_UIS_MAGIC;
    o->uis45_if.back_off = 3u * (u32)sizeof(WinrtUisSub);
    o->kind = 2u;
    o->refcnt = 1u;

    /* Primary / IUISettings3 vtable */
    o->vt_main[0] = f_qi;
    o->vt_main[1] = f_ar;
    o->vt_main[2] = f_rel;
    o->vt_main[3] = f_ni;
    o->vt_main[4] = f_ni;
    o->vt_main[5] = f_ok;
    o->vt_main[6] = builtin_fn(-1, "_PetraWinrtGetColor");
    o->vt_main[7] = f_add;
    o->vt_main[8] = f_ok;

    /* IUISettings vtable (slots 0..18) */
    o->vt_uis1[0] = f_qi;
    o->vt_uis1[1] = f_ar;
    o->vt_uis1[2] = f_rel;
    o->vt_uis1[3] = f_ni;
    o->vt_uis1[4] = f_ni;
    o->vt_uis1[5] = f_ok;
    o->vt_uis1[6] = builtin_fn(-1, "_PetraWinrtU32_1");
    o->vt_uis1[7] = builtin_fn(-1, "_PetraWinrtSize32");
    o->vt_uis1[8] = builtin_fn(-1, "_PetraWinrtSize17");
    o->vt_uis1[9] = builtin_fn(-1, "_PetraWinrtSize17");
    o->vt_uis1[10] = builtin_fn(-1, "_PetraWinrtSize17");
    o->vt_uis1[11] = builtin_fn(-1, "_PetraWinrtMsgDur");
    o->vt_uis1[12] = f_bt;
    o->vt_uis1[13] = builtin_fn(-1, "_PetraWinrtBoolF");
    o->vt_uis1[14] = builtin_fn(-1, "_PetraWinrtCaretBlk");
    o->vt_uis1[15] = builtin_fn(-1, "_PetraWinrtU32_1");
    o->vt_uis1[16] = builtin_fn(-1, "_PetraWinrtDblClk");
    o->vt_uis1[17] = builtin_fn(-1, "_PetraWinrtHover");
    o->vt_uis1[18] = builtin_fn(-1, "_PetraWinrtElemCol");

    /* IUISettings2 vtable (slots 0..8): TextScaleFactor (DOUBLE) */
    o->vt_uis2[0] = f_qi;
    o->vt_uis2[1] = f_ar;
    o->vt_uis2[2] = f_rel;
    o->vt_uis2[3] = f_ni;
    o->vt_uis2[4] = f_ni;
    o->vt_uis2[5] = f_ok;
    o->vt_uis2[6] = builtin_fn(-1, "_PetraWinrtTxtScale");
    o->vt_uis2[7] = f_add;
    o->vt_uis2[8] = f_ok;

    /* IUISettings4 / IUISettings5 vtable (slots 0..8): boolean properties */
    o->vt_uis45[0] = f_qi;
    o->vt_uis45[1] = f_ar;
    o->vt_uis45[2] = f_rel;
    o->vt_uis45[3] = f_ni;
    o->vt_uis45[4] = f_ni;
    o->vt_uis45[5] = f_ok;
    o->vt_uis45[6] = f_bt;
    o->vt_uis45[7] = f_add;
    o->vt_uis45[8] = f_ok;

    *(u64 *)a[1] = (u64)&o->main_if;
    return S_OK;
}

static int hstring_ends_with(u64 hs, const char *suffix)
{
    if (!hs || !uok(hs, 4, 0)) {
        return 0;
    }

    u32 first = *(const u32 *)hs;
    u32 len = 0;
    u64 ptr = 0;

    /* Support both C++/WinRT fast-pass HSTRING_HEADER (flags=1 at +0, len at +4, ptr at +16)
       and PetraOS heap HSTRING (len at +0, UTF-16LE chars at +4). */
    if (first == 1u && uok(hs, 24, 0)) {
        u32 flen = *(const u32 *)(hs + 4);

        u64 fptr = *(const u64 *)(hs + 16);
        if (flen > 0 && flen < 512 && fptr >= 0x10000ull && uok(fptr, (u64)flen * 2, 0)) {
            len = flen;
            ptr = fptr;
        }
    }

    if (!ptr && first > 0 && first < 512 && uok(hs + 4, (u64)first * 2, 0)) {
        len = first;
        ptr = hs + 4;
    }

    if (!ptr) {
        return 0;
    }

    usize slen = kstrlen(suffix);
    if (len < slen) {
        return 0;
    }

    const u16 *w = (const u16 *)ptr + (len - slen);
    for (usize i = 0; i < slen; i++) {
        if (w[i] != (u8)suffix[i]) {
            return 0;
        }
    }
    return 1;
}

u64 RoGetActivationFactory(u64 *a)
{
    if (a[2] && uok(a[2], 8, 1)) {
        *(u64 *)a[2] = 0;
    }

    if (a[2] && uok(a[2], 8, 1) && hstring_ends_with(a[0], "UISettings")) {
        if (!a[1] || !uok(a[1], 16, 0)) {
            return E_INVALIDARG;
        }

        u8 iid[16];
        memcpy(iid, (const void *)a[1], 16);

        if (!winrt_uis_iid_slot(1, iid)) {
            return E_NOINTERFACE;
        }

        u64 mem = heap_alloc(sizeof(WinrtUisObj), HEAP_ZERO_MEMORY);
        if (!mem) {
            return E_OUTOFMEMORY;
        }

        WinrtUisObj *o = (WinrtUisObj *)mem;
        o->main_if.vtbl = (u64)o->vt_main;
        o->main_if.magic = WINRT_UIS_MAGIC;
        o->main_if.back_off = 0u;
        o->kind = 1u;
        o->refcnt = 1u;
        o->vt_main[0] = builtin_fn(-1, "_PetraWinrtQI");
        o->vt_main[1] = builtin_fn(-1, "_PetraWinrtAddRef");
        o->vt_main[2] = builtin_fn(-1, "_PetraWinrtRelease");
        o->vt_main[3] = builtin_fn(-1, "_PetraShNotImpl");
        o->vt_main[4] = builtin_fn(-1, "_PetraShNotImpl");
        o->vt_main[5] = builtin_fn(-1, "_PetraMmOk");
        o->vt_main[6] = builtin_fn(-1, "_PetraWinrtActivate");
        *(u64 *)a[2] = (u64)&o->main_if;
        return S_OK;
    }

    return REGDB_E_CLASSNOTREG;
}

u64 SysAllocStringLen(u64 *a) /* (psz, ui) */
{
    u32 n = (u32)a[1];

    u64 p = heap_alloc(4ull + ((u64)n + 1) * 2ull, HEAP_ZERO_MEMORY);
    if (!p) {
        return 0;
    }

    *(u32 *)p = n * 2u;

    if (a[0] && n && uok(a[0], (u64)n * 2ull, 0)) {
        memcpy((void *)(p + 4), (const void *)a[0], (usize)n * 2);
    }

    return p + 4;
}

enum {
    BSTR_MAX_BYTE_LEN = 0x10000000u,
    BSTR_LEN_PREFIX_BYTES = 4,
    BSTR_NUL_TERMINATOR_BYTES = 2,
};

u64 SysAllocStringByteLen(u64 *a) /* (psz, len) */
{
    u32 byte_len = (u32)a[1];

    if (byte_len > BSTR_MAX_BYTE_LEN) {
        return 0;
    }

    if (a[0] && byte_len && !uok(a[0], (u64)byte_len, 0)) {
        return 0;
    }

    u64 block =
        heap_alloc((u64)BSTR_LEN_PREFIX_BYTES + (u64)byte_len + (u64)BSTR_NUL_TERMINATOR_BYTES,
                   HEAP_ZERO_MEMORY);
    if (!block) {
        return 0;
    }

    *(u32 *)block = byte_len;

    if (a[0] && byte_len) {
        if (!uok(a[0], (u64)byte_len, 0)) {
            heap_free(block);
            return 0;
        }

        memcpy((void *)(block + BSTR_LEN_PREFIX_BYTES), (const void *)a[0], (usize)byte_len);
    }

    return block + BSTR_LEN_PREFIX_BYTES;
}

u64 SysStringLen(u64 *a)
{
    if (!a[0] || !uok(a[0] - 4, 4, 0)) {
        return 0;
    }

    return *(const u32 *)(a[0] - 4) / 2u;
}

u64 SysStringByteLen(u64 *a)
{
    if (!a[0] || a[0] < BSTR_LEN_PREFIX_BYTES ||
        !uok(a[0] - BSTR_LEN_PREFIX_BYTES, sizeof(u32), 0)) {
        return 0;
    }

    return *(const u32 *)(a[0] - BSTR_LEN_PREFIX_BYTES);
}

u64 SysFreeString(u64 *a)
{
    if (a[0] && a[0] > 4) {
        heap_free(a[0] - 4);
    }

    return 0;
}

u64 GetErrorInfo(u64 *a)
{
    if (a[1] && uok(a[1], 8, 1)) {
        *(u64 *)a[1] = 0;
    }

    return S_FALSE;
}

u64 GetRestrictedErrorInfo(u64 *a)
{
    if (!a[0] || !uok(a[0], 8, 1)) {
        return E_POINTER;
    }

    *(u64 *)a[0] = 0;
    return S_FALSE;
}

u64 GetProcessMemoryInfo(u64 *a) /* (hProc, psmem, cb) */
{
    u64 h = a[0];

    u32 cb = (u32)a[2];
    if (cb < (u32)sizeof(WinProcessMemoryCounters) || !uok(a[1], cb, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    Process *p = NULL;

    if (h == H_PROCESS) {
        p = g_proc;
    } else {
        u32 pid = sync_get_proc_id(h);
        if (pid) {
            p = proc_by_pid(pid);
        }
    }

    if (!p) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u64 used = (p->state == P_RUNNING && p->as) ? as_resident_bytes(p->as) : 0;
    u8 pm[sizeof(WinProcessMemoryCountersEx)];
    memset(pm, 0, sizeof pm);
    u32 out_sz = cb >= (u32)sizeof(WinProcessMemoryCountersEx)
                     ? (u32)sizeof(WinProcessMemoryCountersEx)
                     : (u32)sizeof(WinProcessMemoryCounters);
    *(u32 *)(pm + 0) = out_sz;
    *(u64 *)(pm + 16) = used; /* PeakWorkingSetSize */
    *(u64 *)(pm + 24) = used; /* WorkingSetSize */
    *(u64 *)(pm + 64) = used; /* PagefileUsage */
    *(u64 *)(pm + 72) = used; /* PrivateUsage (EX) */
    memcpy((void *)a[1], pm, out_sz);
    return 1;
}

u64 GetModuleFileNameExW(u64 *a)
{
    u64 b[3] = {a[1], a[2], a[3]};
    return get_mod_filename(b, 1);
}

u64 CallNtPowerInformation(u64 *a)
{
    if (a[3] && a[4] && uok(a[3], (u32)a[4], 1)) {
        memset((void *)a[3], 0, (usize)(u32)a[4]);
    }

    return STATUS_SUCCESS;
}

u64 stub_pdh_err(u64 *a)
{
    (void)a;
    return PDH_CSTATUS_NO_OBJECT;
}

u64 UiaGetReservedValue(u64 *a)
{
    if (a[0] && uok(a[0], 8, 1)) {
        *(u64 *)a[0] = 0;
    }

    return E_NOTIMPL;
}

/* MultiByteToWideChar(cp, flags, src, cb, dst, cch): UTF-8 (65001) or Latin-1. */
u64 MultiByteToWideChar(u64 *a)
{
    u32 cp = (u32)a[0];
    i32 cb = (i32)a[3], cch = (i32)a[5];

    u64 src = a[2], dst = a[4], n;
    if (!src || !cb || cb < -1 || cch < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (cb == -1) {
        i64 l = ulen(src, 0, MAX_STR);
        if (l < 0) {
            return fail(ERROR_NOACCESS);
        }

        n = (u64)l + 1;
    } else {
        n = (u32)cb;
        if (!uok(src, n, 0)) {
            return fail(ERROR_NOACCESS);
        }
    }

    if (cp == CP_UTF8) {
        const u8 *s = (const u8 *)src;
        u64 out = 0;
        for (u64 i = 0; i < n;) {
            u32 ch;

            u8 b0 = s[i++];
            if (b0 < 0x80) {
                ch = b0;
            } else if ((b0 & 0xE0) == 0xC0 && i < n) {
                ch = ((u32)(b0 & 0x1F) << 6) | (s[i++] & 0x3F);
            } else if ((b0 & 0xF0) == 0xE0 && i + 1 < n) {
                ch = ((u32)(b0 & 0x0F) << 12) | ((u32)(s[i] & 0x3F) << 6) | (s[i + 1] & 0x3F);
                i += 2;
            } else if ((b0 & 0xF8) == 0xF0 && i + 2 < n) {
                ch = ((u32)(b0 & 0x07) << 18) | ((u32)(s[i] & 0x3F) << 12) |
                     ((u32)(s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F);
                i += 3;
            } else {
                ch = 0xFFFD;
            }

            out += (ch > 0xFFFF) ? 2 : 1;
        }

        if (!cch) {
            return out;
        }

        if (out > (u64)cch) {
            return fail(ERROR_INSUFFICIENT_BUFFER);
        }

        if (!uok(dst, out * 2, 1)) {
            return fail(ERROR_NOACCESS);
        }

        u16 *d = (u16 *)dst;
        u64 pos = 0;
        for (u64 i = 0; i < n;) {
            u32 ch;

            u8 b0 = s[i++];
            if (b0 < 0x80) {
                ch = b0;
            } else if ((b0 & 0xE0) == 0xC0 && i < n) {
                ch = ((u32)(b0 & 0x1F) << 6) | (s[i++] & 0x3F);
            } else if ((b0 & 0xF0) == 0xE0 && i + 1 < n) {
                ch = ((u32)(b0 & 0x0F) << 12) | ((u32)(s[i] & 0x3F) << 6) | (s[i + 1] & 0x3F);
                i += 2;
            } else if ((b0 & 0xF8) == 0xF0 && i + 2 < n) {
                ch = ((u32)(b0 & 0x07) << 18) | ((u32)(s[i] & 0x3F) << 12) |
                     ((u32)(s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F);
                i += 3;
            } else {
                ch = 0xFFFD;
            }

            if (ch > 0xFFFF) {
                if (pos + 2 > out) {
                    break;
                }

                ch -= 0x10000;
                d[pos++] = (u16)(HIGH_SURROGATE_START + (ch >> 10));
                d[pos++] = (u16)(LOW_SURROGATE_START + (ch & 0x3FF));
            } else {
                if (pos >= out) {
                    break;
                }

                d[pos++] = (u16)ch;
            }
        }
        return pos;
    }

    if (!cch) {
        return n;
    }

    if ((u64)cch < n) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!uok(dst, n * 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    uwrite_chars(dst, (const char *)src, n, 1);
    return n;
}

/* WideCharToMultiByte(cp, flags, src, cch, dst, cb, defchar, &useddef) */
u64 WideCharToMultiByte(u64 *a)
{
    u32 cp = (u32)a[0];
    i32 cw = (i32)a[3], cb = (i32)a[5];
    u64 src = a[2], dst = a[4], pdef = a[6], pused = a[7], n;
    u32 used = 0;
    char def = '?';

    if (!src || !cw || cw < -1 || cb < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (cw == -1) {
        i64 l = ulen(src, 1, MAX_STR);
        if (l < 0) {
            return fail(ERROR_NOACCESS);
        }

        n = (u64)l + 1;
    } else {
        n = (u32)cw;
        if (!uok(src, n * 2, 0)) {
            return fail(ERROR_NOACCESS);
        }
    }

    if (cp == CP_UTF8) {
        const u16 *s = (const u16 *)src;
        u64 out = 0;
        for (u64 i = 0; i < n; i++) {
            u32 ch = s[i];
            if (ch >= HIGH_SURROGATE_START && ch <= HIGH_SURROGATE_END && i + 1 < n &&
                s[i + 1] >= LOW_SURROGATE_START && s[i + 1] <= LOW_SURROGATE_END) {
                ch = 0x10000 +
                     (((ch - HIGH_SURROGATE_START) << 10) | (s[++i] - LOW_SURROGATE_START));
            }

            if (ch < 0x80) {
                out += 1;
            } else if (ch < 0x800) {
                out += 2;
            } else if (ch < 0x10000) {
                out += 3;
            } else {
                out += 4;
            }
        }

        if (!cb) {
            return out;
        }

        if (out > (u64)cb) {
            return fail(ERROR_INSUFFICIENT_BUFFER);
        }

        if (!uok(dst, out, 1)) {
            return fail(ERROR_NOACCESS);
        }

        u8 *d = (u8 *)dst;
        u64 pos = 0;
        for (u64 i = 0; i < n; i++) {
            u32 ch = s[i];
            if (ch >= HIGH_SURROGATE_START && ch <= HIGH_SURROGATE_END && i + 1 < n &&
                s[i + 1] >= LOW_SURROGATE_START && s[i + 1] <= LOW_SURROGATE_END) {
                ch = 0x10000 +
                     (((ch - HIGH_SURROGATE_START) << 10) | (s[++i] - LOW_SURROGATE_START));
            }

            if (ch < 0x80) {
                if (pos + 1 > out) {
                    break;
                }

                d[pos++] = (u8)ch;
            } else if (ch < 0x800) {
                if (pos + 2 > out) {
                    break;
                }

                d[pos++] = (u8)(0xC0 | (ch >> 6));
                d[pos++] = (u8)(0x80 | (ch & 0x3F));
            } else if (ch < 0x10000) {
                if (pos + 3 > out) {
                    break;
                }

                d[pos++] = (u8)(0xE0 | (ch >> 12));
                d[pos++] = (u8)(0x80 | ((ch >> 6) & 0x3F));
                d[pos++] = (u8)(0x80 | (ch & 0x3F));
            } else {
                if (pos + 4 > out) {
                    break;
                }

                d[pos++] = (u8)(0xF0 | (ch >> 18));
                d[pos++] = (u8)(0x80 | ((ch >> 12) & 0x3F));
                d[pos++] = (u8)(0x80 | ((ch >> 6) & 0x3F));
                d[pos++] = (u8)(0x80 | (ch & 0x3F));
            }
        }
        return pos;
    }

    if (!cb) {
        return n;
    }

    if ((u64)cb < n) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (pdef) {
        if (!uok(pdef, 1, 0)) {
            return fail(ERROR_NOACCESS);
        }

        def = *(const char *)pdef;
    }

    if (!uok(dst, n, 1) || !opt_ok(pused, 4)) {
        return fail(ERROR_NOACCESS);
    }

    for (u64 i = 0; i < n; i++) {
        u16 c = ((const u16 *)src)[i];
        if (c > 0xFF) {
            used = 1;
        }

        ((char *)dst)[i] = c > 0xFF ? def : (char)c;
    }

    if (pused) {
        *(u32 *)pused = used;
    }

    return n;
}

/* ------------------------------------------- secur32.dll (sspicli.dll) */
#define SEC_E_UNSUPPORTED_FUNCTION 0x80090302ull
SspiCache s_sspi[MAX_PROCS];

static u64 init_sec_iface(int wide)
{
    SspiCache *c = NULL;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (s_sspi[i].owner == g_proc) {
            c = &s_sspi[i];
            break;
        }
    }

    if (!c) {
        for (int i = 0; i < MAX_PROCS; i++) {
            if (!s_sspi[i].owner) {
                c = &s_sspi[i];
                c->owner = g_proc;
                c->tbl_w = c->tbl_a = 0;
                break;
            }
        }
    }

    if (c && (wide ? c->tbl_w : c->tbl_a)) {
        return wide ? c->tbl_w : c->tbl_a;
    }

    u64 t = heap_alloc(256, HEAP_ZERO_MEMORY);
    if (!t || !uok(t, 224, 1)) {
        return 0;
    }

    int bi = builtin_dll("secur32.dll");
    *(u32 *)(t + 0x00) = 0; /* SECURITY_SUPPORT_PROVIDER_INTERFACE_VERSION */
    *(u64 *)(t + 0x08) = builtin_fn(bi, "EnumerateSecurityPackagesW");
    *(u64 *)(t + 0x18) =
        builtin_fn(bi, wide ? "AcquireCredentialsHandleW" : "AcquireCredentialsHandleA");
    *(u64 *)(t + 0x20) = builtin_fn(bi, "FreeCredentialsHandle");
    *(u64 *)(t + 0x30) =
        builtin_fn(bi, wide ? "InitializeSecurityContextW" : "InitializeSecurityContextA");
    *(u64 *)(t + 0x48) = builtin_fn(bi, "DeleteSecurityContext");
    *(u64 *)(t + 0x50) = builtin_fn(bi, "ApplyControlToken");
    *(u64 *)(t + 0x58) =
        builtin_fn(bi, wide ? "QueryContextAttributesW" : "QueryContextAttributesA");
    *(u64 *)(t + 0x80) = builtin_fn(bi, "FreeContextBuffer");
    *(u64 *)(t + 0xC8) = builtin_fn(bi, "EncryptMessage");
    *(u64 *)(t + 0xD0) = builtin_fn(bi, "DecryptMessage");

    if (c) {
        if (wide) {
            c->tbl_w = t;
        } else {
            c->tbl_a = t;
        }
    }

    return t;
}

u64 InitSecurityInterfaceW(u64 *a)
{
    (void)a;
    return init_sec_iface(1);
}

u64 InitSecurityInterfaceA(u64 *a)
{
    (void)a;
    return init_sec_iface(0);
}

static u64 get_user_name_ex(u64 *a, int wide) /* (NameFormat, lpNameBuffer, nSize) */
{
    const char *s = ((u32)a[0] == NameSamCompatible) ? "PETRAOS\\petra" : "petra";
    u32 len = (u32)kstrlen(s);

    if (!a[2] || !uok(a[2], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cap = *(const u32 *)a[2];
    if (!a[1] || cap < len + 1) {
        *(u32 *)a[2] = len + 1;
        return fail(ERROR_MORE_DATA);
    }

    if (!uok(a[1], ((u64)len + 1) << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    uwrite_chars(a[1], s, (u64)len + 1, wide);
    *(u32 *)a[2] = len;
    return 1;
}

u64 GetUserNameExW(u64 *a) { return get_user_name_ex(a, 1); }

u64 GetUserNameExA(u64 *a) { return get_user_name_ex(a, 0); }

u64 sec_unsupported(u64 *a)
{
    (void)a;
    return SEC_E_UNSUPPORTED_FUNCTION;
}

u64 EnumerateSecurityPackagesW(u64 *a)
{
    if (a[0] && uok(a[0], 4, 1)) {
        *(u32 *)a[0] = 0;
    }

    if (a[1] && uok(a[1], 8, 1)) {
        *(u64 *)a[1] = 0;
    }

    return SEC_E_OK;
}

u64 FreeContextBuffer(u64 *a)
{
    if (a[0]) {
        LocalFree(a);
    }

    return SEC_E_OK;
}

/* ------------------------------------------- wldap32 / comctl32 / comdlg32 */

u64 stub_ldap_down(u64 *a)
{
    (void)a;
    return LDAP_SERVER_DOWN;
}

u64 ldap_err2stringW(u64 *a)
{
    (void)a;
    return INFO_BASE + 0x3E2Aull;
} /* empty NUL u16 */

u64 LdapMapErrorToWin32(u64 *a) { return a[0] ? ERROR_CALL_NOT_IMPLEMENTED : 0; }

u64 stub_neg1(u64 *a)
{
    (void)a;
    return (u64)(i64)-1;
}

u64 stub_clr_none(u64 *a)
{
    (void)a;
    return 0xFFFFFFFFu;
}

/* ------------------------------------------- advapi32 / shell32 additions */

u64 IsTextUnicode(u64 *a) /* (lpv, iSize, lpiResult) */
{
    u64 buf = a[0], pres = a[2];
    i32 sz = (i32)a[1];
    u32 req = 0xFFFFu, out = 0;

    if (pres) {
        if (!uok(pres, 4, 1)) {
            return 0;
        }

        req = *(const u32 *)pres;
        if (!req) {
            req = 0xFFFFu;
        }
    }

    if (!buf || sz < 2 || !uok(buf, (u64)(u32)sz, 0)) {
        if (pres) {
            *(u32 *)pres = 0;
        }

        return 0;
    }

    const u8 *b = (const u8 *)buf;
    if (b[0] == 0xFF && b[1] == 0xFE) {
        out |= IS_TEXT_UNICODE_SIGNATURE;
    }

    if (b[0] == 0xFE && b[1] == 0xFF) {
        out |= IS_TEXT_UNICODE_REVERSE_SIGNATURE;
    }

    u32 pairs = (u32)sz / 2u;
    if (pairs > 256) {
        pairs = 256;
    }

    u32 odd_zero = 0, even_ascii = 0, any_nul = 0;
    for (u32 i = 0; i < pairs; i++) {
        u8 lo = b[i * 2], hi = b[i * 2 + 1];
        if (!lo || !hi) {
            any_nul = 1;
        }

        if (hi == 0) {
            odd_zero++;

            if ((lo >= 0x20 && lo < 0x7F) || lo == '\r' || lo == '\n' || lo == '\t') {
                even_ascii++;
            }
        }
    }

    if (any_nul) {
        out |= IS_TEXT_UNICODE_NULL_BYTES;
    }

    if (pairs >= 2 && odd_zero == pairs && even_ascii == pairs) {
        out |= IS_TEXT_UNICODE_ASCII16 | IS_TEXT_UNICODE_STATISTICS;
    } else if (pairs >= 4 && odd_zero * 4 >= pairs * 3 && even_ascii * 2 >= pairs) {
        out |= IS_TEXT_UNICODE_STATISTICS;
    }

    u32 matched = out & req;

    if (pres) {
        *(u32 *)pres = matched;
    }

    return matched != 0 ? 1 : 0;
}

static u64 get_user_name(u64 *a, int wide) /* (lpBuffer, pcbBuffer incl NUL) */
{
    static const char u[] = "petra";
    u32 need = sizeof u;

    if (!a[1] || !uok(a[1], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cap = *(const u32 *)a[1];
    *(u32 *)a[1] = need;

    if (!a[0] || cap < need) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!uok(a[0], (u64)need << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    uwrite_chars(a[0], u, need, wide);
    return 1;
}

u64 GetUserNameA(u64 *a) { return get_user_name(a, 0); }

u64 GetUserNameW(u64 *a) { return get_user_name(a, 1); }

u64 EqualSid(u64 *a)
{
    u32 l1 = (u32)GetLengthSid(&a[0]), l2 = (u32)GetLengthSid(&a[1]);
    if (!l1 || l1 != l2 || !uok(a[0], l1, 0) || !uok(a[1], l2, 0)) {
        return 0;
    }

    return memcmp((const void *)a[0], (const void *)a[1], l1) == 0 ? 1 : 0;
}

u64 GetSidIdentifierAuthority(u64 *a)
{
    return (a[0] && uok(a[0], 8, 0)) ? a[0] + WIN_OFF(WinSid, authority) : 0;
}

u64 CheckTokenMembership(u64 *a)
{
    enum {
        DEFAULT_USER_SID_SUB_AUTHS = 5,
        DEFAULT_USER_SID_BYTES =
            WIN_OFF(WinSid, sub_auth) + DEFAULT_USER_SID_SUB_AUTHS * sizeof(u32),
    };

    if (!a[2] || !uok(a[2], sizeof(u32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (a[0] && !token_handle_valid(a[0])) {
        return fail(ERROR_INVALID_HANDLE);
    }

    WinSid sid_header;

    if (!a[1] || !uok(a[1], WIN_OFF(WinSid, sub_auth), 0)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    memcpy(&sid_header, (const void *)a[1], WIN_OFF(WinSid, sub_auth));

    if (sid_header.revision != SID_REVISION ||
        sid_header.sub_auth_count > SID_MAX_SUB_AUTHORITIES) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u32 sub_authorities[SID_MAX_SUB_AUTHORITIES];
    memset(sub_authorities, 0, sizeof sub_authorities);

    u32 sub_bytes = (u32)sid_header.sub_auth_count * (u32)sizeof(u32);
    if (sub_bytes > 0u) {
        if (!uok(a[1] + WIN_OFF(WinSid, sub_auth), sub_bytes, 0)) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        memcpy(sub_authorities, (const void *)(a[1] + WIN_OFF(WinSid, sub_auth)), sub_bytes);
    }

    int authority_high_zero = (sid_header.authority[0] == 0 && sid_header.authority[1] == 0 &&
                               sid_header.authority[2] == 0 && sid_header.authority[3] == 0 &&
                               sid_header.authority[4] == 0);
    u8 authority_id = sid_header.authority[5];
    u8 sub_auth_count = sid_header.sub_auth_count;
    int is_member = 0;

    if (authority_high_zero) {
        if (authority_id == SECURITY_WORLD_SID_AUTHORITY_ID && sub_auth_count == 1 &&
            sub_authorities[0] == SECURITY_WORLD_RID) {
            is_member = 1;
        } else if (authority_id == SECURITY_NT_AUTHORITY_ID) {
            if (sub_auth_count == 1 && (sub_authorities[0] == SECURITY_AUTHENTICATED_USER_RID ||
                                        sub_authorities[0] == SECURITY_INTERACTIVE_RID)) {
                is_member = 1;
            } else if (sub_auth_count == 2 && sub_authorities[0] == SECURITY_BUILTIN_DOMAIN_RID &&
                       sub_authorities[1] == DOMAIN_ALIAS_RID_USERS) {
                is_member = 1;
            } else if (sub_auth_count == DEFAULT_USER_SID_SUB_AUTHS) {
                u8 default_user_sid[DEFAULT_USER_SID_BYTES];
                fill_default_user_sid(default_user_sid);

                if (memcmp(&sid_header, default_user_sid, WIN_OFF(WinSid, sub_auth)) == 0 &&
                    memcmp(sub_authorities, default_user_sid + WIN_OFF(WinSid, sub_auth),
                           DEFAULT_USER_SID_SUB_AUTHS * sizeof(u32)) == 0) {
                    is_member = 1;
                }
            }
        }
    }

    *(u32 *)a[2] = is_member ? 1u : 0u;
    return 1;
}

static u64 convert_sid_to_str(u64 *a, int wide)
{
    if (!a[0] || !a[1] || !uok(a[0], 8, 0) || !uok(a[1], 8, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    const u8 *sid = (const u8 *)a[0];
    u8 rev = sid[0], cnt = sid[1];

    if (cnt > SID_MAX_SUB_AUTHORITIES || !uok(a[0], WIN_OFF(WinSid, sub_auth) + 4ull * cnt, 0)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 auth = ((u64)sid[2] << 40) | ((u64)sid[3] << 32) | ((u64)sid[4] << 24) |
               ((u64)sid[5] << 16) | ((u64)sid[6] << 8) | (u64)sid[7];
    char buf[192];
    ksnprintf(buf, sizeof buf, "S-%u-%llu", rev, auth);
    for (u8 i = 0; i < cnt; i++) {
        usize pos = kstrlen(buf);
        u32 sub = *(const u32 *)(sid + WIN_OFF(WinSid, sub_auth) + 4 * i);
        ksnprintf(buf + pos, sizeof buf - pos, "-%u", sub);
    }
    usize len = kstrlen(buf) + 1;

    u64 p = heap_alloc(len << wide, 0);
    if (!p) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    uwrite_chars(p, buf, len, wide);
    *(u64 *)a[1] = p;
    return 1;
}

u64 ConvertSidToStringSidA(u64 *a) { return convert_sid_to_str(a, 0); }

u64 ConvertSidToStringSidW(u64 *a) { return convert_sid_to_str(a, 1); }

static u64 make_sid_alloc(u8 rev, u64 auth, u8 cnt, const u32 *subs)
{
    u64 p = heap_alloc(WIN_OFF(WinSid, sub_auth) + 4ull * cnt, 0);
    if (!p) {
        return 0;
    }

    u8 *sid = (u8 *)p;
    sid[0] = rev;
    sid[1] = cnt;
    sid[2] = (u8)(auth >> 40);
    sid[3] = (u8)(auth >> 32);
    sid[4] = (u8)(auth >> 24);
    sid[5] = (u8)(auth >> 16);
    sid[6] = (u8)(auth >> 8);
    sid[7] = (u8)auth;
    for (u8 i = 0; i < cnt; i++) {
        *(u32 *)(sid + WIN_OFF(WinSid, sub_auth) + 4 * i) = subs[i];
    }
    return p;
}

static int parse_u64_part(const char **pp, u64 *out)
{
    const char *s = *pp;
    u64 v = 0;
    int any = 0;

    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        while (*s) {
            char c = *s;
            u64 d;

            if (c >= '0' && c <= '9') {
                d = (u64)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                d = (u64)(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                d = (u64)(c - 'A' + 10);
            } else {
                break;
            }

            v = (v << 4) | d;
            any = 1;
            s++;
        }
    } else {
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (u64)(*s - '0');
            any = 1;
            s++;
        }
    }

    if (!any) {
        return 0;
    }

    *pp = s;
    *out = v;
    return 1;
}

u64 ConvertStringSidToSidW(u64 *a)
{
    if (!a[0] || !a[1] || !uok(a[1], 8, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    char buf[192];

    if (ucopy(a[0], 1, buf, sizeof buf) < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    static const struct {
        const char *alias;
        u64 auth;
        u8 cnt;
        u32 s0, s1;
    } k_sddl[] = {
        {"WD", SECURITY_WORLD_SID_AUTHORITY_ID, 1, SECURITY_WORLD_RID, 0},
        {"SY", SECURITY_NT_AUTHORITY_ID, 1, SECURITY_LOCAL_SYSTEM_RID, 0},
        {"BA", SECURITY_NT_AUTHORITY_ID, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS},
        {"BU", SECURITY_NT_AUTHORITY_ID, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_USERS},
        {"AU", SECURITY_NT_AUTHORITY_ID, 1, SECURITY_AUTHENTICATED_USER_RID, 0},
        {"IU", SECURITY_NT_AUTHORITY_ID, 1, SECURITY_INTERACTIVE_RID, 0},
        {"CO", SECURITY_CREATOR_SID_AUTHORITY_ID, 1, SECURITY_CREATOR_OWNER_RID, 0},
        {"OW", SECURITY_CREATOR_SID_AUTHORITY_ID, 1, SECURITY_CREATOR_OWNER_RIGHTS_RID, 0},
        {"LS", SECURITY_NT_AUTHORITY_ID, 1, SECURITY_LOCAL_SERVICE_RID, 0},
        {"NS", SECURITY_NT_AUTHORITY_ID, 1, SECURITY_NETWORK_SERVICE_RID, 0},
        {"AC", 15, 2, SECURITY_APP_PACKAGE_BASE_RID, 1},
        {"RC", SECURITY_NT_AUTHORITY_ID, 1, SECURITY_RESTRICTED_CODE_RID, 0},
        {"WR", SECURITY_NT_AUTHORITY_ID, 1, SECURITY_WRITE_RESTRICTED_CODE_RID, 0},
        {"AN", SECURITY_NT_AUTHORITY_ID, 1, SECURITY_ANONYMOUS_LOGON_RID, 0},
        {"PS", SECURITY_NT_AUTHORITY_ID, 1, SECURITY_PRINCIPAL_SELF_RID, 0},
        {"LW", SECURITY_MANDATORY_LABEL_AUTHORITY_ID, 1, SECURITY_MANDATORY_LOW_RID, 0},
        {"ME", SECURITY_MANDATORY_LABEL_AUTHORITY_ID, 1, SECURITY_MANDATORY_MEDIUM_RID, 0},
        {"HI", SECURITY_MANDATORY_LABEL_AUTHORITY_ID, 1, SECURITY_MANDATORY_HIGH_RID, 0},
        {"SI", SECURITY_MANDATORY_LABEL_AUTHORITY_ID, 1, SECURITY_MANDATORY_SYSTEM_RID, 0},
    };
    for (usize i = 0; i < sizeof(k_sddl) / sizeof(k_sddl[0]); i++) {
        if (!kstricmp(buf, k_sddl[i].alias)) {
            u32 subs[2] = {k_sddl[i].s0, k_sddl[i].s1};

            u64 p = make_sid_alloc(1, k_sddl[i].auth, k_sddl[i].cnt, subs);
            if (!p) {
                return fail(ERROR_NOT_ENOUGH_MEMORY);
            }

            *(u64 *)a[1] = p;
            return 1;
        }
    }

    if ((buf[0] != 'S' && buf[0] != 's') || buf[1] != '-') {
        return fail(ERROR_INVALID_PARAMETER);
    }

    const char *cur = buf + 2;

    u64 rev = 0, auth = 0;
    if (!parse_u64_part(&cur, &rev) || *cur != '-') {
        return fail(ERROR_INVALID_PARAMETER);
    }

    cur++;

    if (!parse_u64_part(&cur, &auth)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u32 subs[SID_MAX_SUB_AUTHORITIES];
    u8 cnt = 0;
    while (*cur == '-' && cnt < SID_MAX_SUB_AUTHORITIES) {
        cur++;

        u64 sv = 0;
        if (!parse_u64_part(&cur, &sv)) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        subs[cnt++] = (u32)sv;
    }

    if (*cur != 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 p = make_sid_alloc((u8)rev, auth, cnt, subs);
    if (!p) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    *(u64 *)a[1] = p;
    return 1;
}

/* AllocateAndInitializeSid(pAuth, nSubAuthCount, s0..s7, &pSid) — 11 args */
u64 AllocateAndInitializeSid(u64 *a)
{
    u8 cnt = (u8)a[1];
    if (!a[0] || !a[10] || cnt > 8 || !uok(a[0], 6, 0) || !uok(a[10], 8, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    const u8 *ia = (const u8 *)a[0];
    u64 auth = ((u64)ia[0] << 40) | ((u64)ia[1] << 32) | ((u64)ia[2] << 24) | ((u64)ia[3] << 16) |
               ((u64)ia[4] << 8) | (u64)ia[5];
    u32 subs[8];
    for (u8 i = 0; i < cnt; i++) {
        subs[i] = (u32)a[2 + i];
    }

    u64 p = make_sid_alloc(1, auth, cnt, subs);
    if (!p) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    *(u64 *)a[10] = p;
    return 1;
}

u64 FreeSid(u64 *a)
{
    if (a[0]) {
        heap_free(a[0]);
    }

    return 0;
}

u64 OpenThreadToken(u64 *a)
{
    (void)a;
    return fail(ERROR_NO_TOKEN);
}

u64 EventRegister(u64 *a)
{
    if (a[3] && uok(a[3], 8, 1)) {
        *(u64 *)a[3] = 1;
    }

    return ERROR_SUCCESS;
}

u64 stub_access_denied(u64 *a)
{
    (void)a;
    return fail(ERROR_ACCESS_DENIED);
}

u64 stub_inv_handle(u64 *a)
{
    (void)a;
    return fail(ERROR_INVALID_HANDLE);
}

u64 stub_err_unimpl(u64 *a)
{
    (void)a;
    return ERROR_CALL_NOT_IMPLEMENTED;
}

u64 stub_nte_bad_algid(u64 *a)
{
    (void)a;
    return fail(NTE_BAD_ALGID);
}

void win32_ensure_dir(const char *path)
{
    if (!path || !fs_mounted()) {
        return;
    }

    if ((path[0] != 'C' && path[0] != 'c') || path[1] != ':' || !path[2] || !path[3]) {
        return;
    }

    char buf[VFS_PATH];
    kstrlcpy(buf, path, sizeof buf);
    usize len = kstrlen(buf);
    while (len > 3 && (buf[len - 1] == '\\' || buf[len - 1] == '/')) {
        buf[--len] = 0;
    }

    if (len <= 3) {
        return;
    }

    FsStat st;

    if (vfs_stat(buf, &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
        return;
    }

    for (usize i = 3; i < len; i++) {
        if (buf[i] == '\\' || buf[i] == '/') {
            char saved = buf[i];
            buf[i] = 0;
            vfs_mkdir(buf);
            buf[i] = saved;
        }
    }
    vfs_mkdir(buf);
}

const char *win32_csidl_path(u32 csidl)
{
    if (!fs_mounted()) {
        return "C:\\";
    }

    const char *p = "C:\\Home";
    switch (csidl & 0xFFu) {
    case CSIDL_DESKTOP:
    case CSIDL_DESKTOPDIRECTORY:
    case CSIDL_COMMON_DESKTOPDIRECTORY: p = "C:\\Home\\Desktop"; break;
    case CSIDL_PERSONAL: /* CSIDL_MYDOCUMENTS */
    case CSIDL_COMMON_DOCUMENTS: p = "C:\\Home\\Documents"; break;
    case CSIDL_MYMUSIC:
    case CSIDL_COMMON_MUSIC: p = "C:\\Home\\Music"; break;
    case CSIDL_MYVIDEO:
    case 0x36u: /* CSIDL_COMMON_VIDEO */ p = "C:\\Home\\Videos"; break;
    case CSIDL_APPDATA: p = "C:\\Home\\AppData\\Roaming"; break;
    case CSIDL_LOCAL_APPDATA: p = "C:\\Home\\AppData\\Local"; break;
    case CSIDL_COMMON_APPDATA: p = "C:\\Home\\AppData\\ProgramData"; break;
    case CSIDL_WINDOWS: p = "C:\\Windows"; break;
    case CSIDL_SYSTEM:
    case CSIDL_SYSTEMX86: p = "C:\\Windows\\System32"; break;
    case CSIDL_PROGRAM_FILES:
    case CSIDL_PROGRAM_FILESX86: p = "C:\\Apps"; break;
    case CSIDL_MYPICTURES:
    case 0x37u: /* CSIDL_COMMON_PICTURES */ p = "C:\\Home\\Pictures"; break;
    case CSIDL_PROFILE: p = "C:\\Home"; break;
    default: p = "C:\\Home"; break;
    }
    win32_ensure_dir(p);
    return p;
}

const char *win32_known_folder_path(const u8 guid[16])
{
    static const struct {
        u8 id[16];
        const char *path;
    } map[] = {
        /* FOLDERID_Desktop */
        {{0x3A, 0xCC, 0xBF, 0xB4, 0x2C, 0xDB, 0x4C, 0x42, 0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6,
          0x41},
         "C:\\Home\\Desktop"},
        /* FOLDERID_Documents */
        {{0xD0, 0x9A, 0xD3, 0xFD, 0x8F, 0x23, 0xAF, 0x46, 0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69,
          0xC7},
         "C:\\Home\\Documents"},
        /* FOLDERID_Downloads */
        {{0x90, 0xE2, 0x4D, 0x37, 0x3F, 0x12, 0x65, 0x45, 0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46,
          0x7B},
         "C:\\Home\\Downloads"},
        /* FOLDERID_Pictures */
        {{0x30, 0x81, 0xE2, 0x33, 0x1E, 0x4E, 0x76, 0x46, 0x83, 0x5A, 0x98, 0x39, 0x5C, 0x3B, 0xC3,
          0xBB},
         "C:\\Home\\Pictures"},
        /* FOLDERID_Music */
        {{0x71, 0xD5, 0xD8, 0x4B, 0x19, 0x6D, 0xD3, 0x48, 0xBE, 0x97, 0x42, 0x22, 0x20, 0x08, 0x0E,
          0x43},
         "C:\\Home\\Music"},
        /* FOLDERID_Videos */
        {{0x1D, 0x9B, 0x98, 0x18, 0xB5, 0x99, 0x5B, 0x45, 0x84, 0x1C, 0xAB, 0x7C, 0x74, 0xE4, 0xDD,
          0xFC},
         "C:\\Home\\Videos"},
        /* FOLDERID_Profile */
        {{0x8F, 0x85, 0x6C, 0x5E, 0x22, 0x0E, 0x60, 0x47, 0x9A, 0xFE, 0xEA, 0x33, 0x17, 0xB6, 0x71,
          0x73},
         "C:\\Home"},
        /* FOLDERID_RoamingAppData */
        {{0xDB, 0x85, 0xB6, 0x3E, 0xF9, 0x65, 0xF6, 0x4C, 0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F,
          0x3D},
         "C:\\Home\\AppData\\Roaming"},
        /* FOLDERID_LocalAppData */
        {{0x85, 0x27, 0xB3, 0xF1, 0xBA, 0x6F, 0xCF, 0x4F, 0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70,
          0x91},
         "C:\\Home\\AppData\\Local"},
        /* FOLDERID_LocalAppDataLow */
        {{0xA4, 0xA1, 0x20, 0xA5, 0x80, 0x17, 0xF6, 0x4F, 0xBD, 0x18, 0x16, 0x73, 0x43, 0xC5, 0xAF,
          0x16},
         "C:\\Home\\AppData\\LocalLow"},
        /* FOLDERID_ProgramData */
        {{0x82, 0x5D, 0xAB, 0x62, 0xC1, 0xFD, 0xC3, 0x4D, 0xA9, 0xDD, 0x07, 0x0D, 0x1D, 0x49, 0x5D,
          0x97},
         "C:\\Home\\AppData\\ProgramData"},
        /* FOLDERID_ProgramFiles */
        {{0xB6, 0x63, 0x5E, 0x90, 0xBF, 0xC1, 0x4E, 0x49, 0xB2, 0x9C, 0x65, 0xB7, 0x32, 0xD3, 0xD2,
          0x1A},
         "C:\\Apps"},
        /* FOLDERID_ProgramFilesX64 */
        {{0x77, 0x93, 0x80, 0x6D, 0xF0, 0x6A, 0x4B, 0x44, 0x89, 0x57, 0xA3, 0x77, 0x3F, 0x02, 0x20,
          0x0E},
         "C:\\Apps"},
        /* FOLDERID_ProgramFilesX86 */
        {{0xEF, 0x40, 0x5A, 0x7C, 0xFB, 0xA0, 0xFC, 0x4B, 0x87, 0x4A, 0xC0, 0xF2, 0xE0, 0xB9, 0xFA,
          0x8E},
         "C:\\Apps"},
        /* FOLDERID_Windows */
        {{0x04, 0xF4, 0x8B, 0xF3, 0x43, 0x1D, 0xF2, 0x42, 0x93, 0x05, 0x67, 0xDE, 0x0B, 0x28, 0xFC,
          0x23},
         "C:\\Windows"},
        /* FOLDERID_System */
        {{0x77, 0x4E, 0xC1, 0x1A, 0xE7, 0x02, 0x5D, 0x4E, 0xB7, 0x44, 0x2E, 0xB1, 0xAE, 0x51, 0x98,
          0xB7},
         "C:\\Windows\\System32"},
        /* FOLDERID_Public */
        {{0xA2, 0x76, 0xDF, 0xDF, 0x2A, 0xC8, 0x63, 0x4D, 0x90, 0x6A, 0x56, 0x44, 0xAC, 0x45, 0x73,
          0x85},
         "C:\\Home"},
        /* FOLDERID_PublicDesktop */
        {{0x0D, 0x34, 0xAA, 0xC4, 0x0F, 0xF2, 0x63, 0x48, 0xAF, 0xEF, 0xF8, 0x7E, 0xF2, 0xE6, 0xBA,
          0x25},
         "C:\\Home\\Desktop"},
        /* FOLDERID_PublicDocuments */
        {{0xAF, 0x24, 0x48, 0xED, 0xE4, 0xDC, 0xA8, 0x45, 0x81, 0xE2, 0xFC, 0x79, 0x65, 0x08, 0x36,
          0x34},
         "C:\\Home\\Documents"},
        /* FOLDERID_SavedGames */
        {{0xFF, 0x32, 0x5C, 0x4C, 0x9D, 0xBB, 0xB0, 0x43, 0xB5, 0xB4, 0x2D, 0x72, 0xE5, 0x4E, 0xAA,
          0xA4},
         "C:\\Home\\Documents\\SavedGames"},
    };

    if (!fs_mounted()) {
        return "C:\\";
    }

    const char *p = "C:\\Home";

    if (guid) {
        for (usize i = 0; i < sizeof map / sizeof map[0]; i++) {
            if (memcmp(guid, map[i].id, 16) == 0) {
                p = map[i].path;
                break;
            }
        }
    }

    win32_ensure_dir(p);
    return p;
}

void win32_temp_path(char *out, usize cap)
{
    if (!cap) {
        return;
    }

    const char *val = NULL;
    if (!env_find("TMP", &val) || !val || !val[0]) {
        env_find("TEMP", &val);
    }

    if (!val || !val[0] || (!fs_mounted() && (val[0] == 'C' || val[0] == 'c') && val[1] == ':')) {
        val = fs_mounted() ? "C:\\Temp" : "C:\\";
    }

    kstrlcpy(out, val, cap);
    usize len = kstrlen(out);

    if (!kstrnicmp(out, "C:\\Temp", 7) || !kstrnicmp(out, "C:\\Home", 7)) {
        win32_ensure_dir(out);
    }

    if (len > 0 && out[len - 1] != '\\' && out[len - 1] != '/' && len + 1 < cap) {
        out[len++] = '\\';
        out[len] = 0;
    }
}

static u64 sh_get_folder_path(u64 *a, int wide) /* (hwnd, csidl, hToken, dwFlags, pszPath) */
{
    const char *path = win32_csidl_path((u32)a[1]);

    usize len = kstrlen(path);
    if (!a[4] || !uok(a[4], (len + 1) << wide, 1)) {
        return E_INVALIDARG;
    }

    uwrite_chars(a[4], path, len + 1, wide);
    return S_OK;
}

u64 SHGetFolderPathA(u64 *a) { return sh_get_folder_path(a, 0); }

u64 SHGetFolderPathW(u64 *a) { return sh_get_folder_path(a, 1); }

/* SHGetSpecialFolderPathW(hwnd, pszPath, csidl, fCreate) -> BOOL */
u64 SHGetSpecialFolderPathW(u64 *a)
{
    const char *path = win32_csidl_path((u32)a[2]);

    usize len = kstrlen(path);
    if (!a[1] || !uok(a[1], (len + 1) * 2ull, 1)) {
        return fail(ERROR_NOACCESS);
    }

    uwrite_chars(a[1], path, len + 1, 1);
    return 1;
}

u64 SHGetKnownFolderPath(u64 *a) /* (rfid, flags, token, &ppszPath) */
{
    if (!a[0] || !uok(a[0], 16, 0) || !a[3] || !uok(a[3], 8, 1)) {
        return E_INVALIDARG;
    }

    u8 guid[16];
    memcpy(guid, (const void *)a[0], 16);
    const char *path = win32_known_folder_path(guid);
    usize len = kstrlen(path);

    u64 p = heap_alloc((len + 1) * 2ull, HEAP_ZERO_MEMORY);
    if (!p) {
        return E_OUTOFMEMORY;
    }

    uwrite_chars(p, path, len + 1, 1);
    *(u64 *)a[3] = p;
    return S_OK;
}

u64 SHQueryUserNotificationState(u64 *a)
{
    if (!a[0] || !uok(a[0], 4, 1)) {
        return E_INVALIDARG;
    }

    *(u32 *)a[0] = QUNS_ACCEPTS_NOTIFICATIONS;
    return S_OK;
}

u64 stub_mmsys_nodriver(u64 *a)
{
    (void)a;
    return MMSYSERR_NODRIVER;
}

u64 stub_trust_nosig(u64 *a)
{
    (void)a;
    return TRUST_E_NOSIGNATURE;
}

u64 stub_iphlp_notsup(u64 *a)
{
    (void)a;
    return ERROR_NOT_SUPPORTED;
}

u64 RegisterTraceGuidsW(u64 *a)
{
    if (a[7] && uok(a[7], 8, 1)) {
        *(u64 *)a[7] = 1;
    }

    return 0;
} /* Pale Moon */

/* ------------------------------------------- smaller functions of several DLLs */

u64 GetHandleInformation(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 flags = 0;
    file32_get_handle_info(a[0], &flags);
    *(u32 *)a[1] = flags;
    return 1;
}

u64 GetPriorityClass(u64 *a)
{
    (void)a;
    return NORMAL_PRIORITY_CLASS;
}

u64 SetThreadExecutionState(u64 *a)
{
    (void)a;
    return ES_CONTINUOUS;
}

u64 CancelSynchronousIo(u64 *a) { return file32_cancel_sync_io(a[0]) ? 1 : fail(ERROR_NOT_FOUND); }

u64 SetThreadIdealProcessorEx(u64 *a)
{
    if (a[1] && !uok(a[1], 4, 0)) {
        return fail(ERROR_NOACCESS);
    }

    if (a[2]) {
        if (!uok(a[2], 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u32 *)a[2] = 0;
    }

    return 1;
}

u64 WriteProcessMemory(u64 *a) /* (hProc, base, buf, sz, &written) */
{
    u64 h = a[0], dst = a[1], src = a[2], sz = a[3], pn = a[4];
    if (h != H_PROCESS && sync_get_proc_id(h) != g_proc->pid) {
        return fail(ERROR_ACCESS_DENIED);
    }

    if (pn && !uok(pn, 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (!uok(dst, sz, 1) || !uok(src, sz, 0)) {
        return fail(ERROR_NOACCESS);
    }

    if (sz) {
        memcpy((void *)dst, (const void *)src, (usize)sz);
    }

    if (pn) {
        *(u64 *)pn = sz;
    }

    return 1;
}

u64 stub_err_not_supported(u64 *a)
{
    (void)a;
    return ERROR_NOT_SUPPORTED;
}

u64 stub_e_invalidarg(u64 *a)
{
    (void)a;
    return E_INVALIDARG;
}

u64 stub_reg_access_denied(u64 *a)
{
    (void)a;
    return ERROR_ACCESS_DENIED;
}

u64 imalloc_qi(u64 *a)
{
    if (a[2] && uok(a[2], 8, 1)) {
        *(u64 *)a[2] = a[0];
    }

    return S_OK;
}

u64 imalloc_alloc(u64 *a) { return heap_alloc(a[1] ? a[1] : 1, 0); }

u64 imalloc_realloc(u64 *a)
{
    u64 b[4] = {0, 0, a[1], a[2]};
    return a[1] ? HeapReAlloc(b) : heap_alloc(a[2] ? a[2] : 1, 0);
}

u64 imalloc_free(u64 *a)
{
    if (a[1]) {
        heap_free(a[1]);
    }

    return 0;
}

u64 imalloc_getsize(u64 *a)
{
    u64 b[3] = {0, 0, a[1]};
    return a[1] ? HeapSize(b) : ~0ull;
}

static u64 get_imalloc(u64 pp)
{
    if (!pp || !uok(pp, 8, 1)) {
        return E_INVALIDARG;
    }

    u64 mem = heap_alloc(88, HEAP_ZERO_MEMORY);
    if (!mem) {
        return E_OUTOFMEMORY;
    }

    u64 *obj = (u64 *)mem;
    u64 *vt = (u64 *)(mem + 8);
    vt[0] = builtin_fn(-1, "_PetraImallocQI");
    vt[1] = builtin_fn(-1, "_PetraMmAddRef");
    vt[2] = builtin_fn(-1, "_PetraMmRelease");
    vt[3] = builtin_fn(-1, "_PetraImallocAlloc");
    vt[4] = builtin_fn(-1, "_PetraImallocRealloc");
    vt[5] = builtin_fn(-1, "_PetraImallocFree");
    vt[6] = builtin_fn(-1, "_PetraImallocSize");
    vt[7] = builtin_fn(-1, "_PetraMmAddRef");
    vt[8] = builtin_fn(-1, "_PetraMmOk");
    *obj = (u64)vt;
    *(u64 *)pp = (u64)obj;
    return S_OK;
}

u64 SHGetMalloc(u64 *a) { return get_imalloc(a[0]); }

u64 CoGetMalloc(u64 *a) { return get_imalloc(a[1]); }

/* shell32.dll */
/* PetraOS PIDL layout: sequence of SHITEMIDs { u16 cb; char seg[cb-2]; } where
   each segment is NUL-terminated (drive root "C:\\" or path component), ending
   with a u16 0 terminator. The empty PIDL ({ 0, 0 }) represents the Desktop root. */
static u64 sh_make_single_pidl(const char *seg)
{
    if (!seg || !seg[0]) {
        return heap_alloc(4, HEAP_ZERO_MEMORY);
    }

    usize len = kstrlen(seg);
    if (len > 250) {
        len = 250;
    }

    u16 cb = (u16)(2 + len + 1);

    u64 p = heap_alloc((u64)cb + 2, HEAP_ZERO_MEMORY);
    if (!p) {
        return 0;
    }

    *(u16 *)p = cb;
    memcpy((void *)(p + 2), seg, len);
    ((char *)(p + 2))[len] = 0;
    *(u16 *)(p + cb) = 0;
    return p;
}

static u64 sh_make_pidl(const char *path)
{
    if (!path || !path[0]) {
        return heap_alloc(4, HEAP_ZERO_MEMORY);
    }

    u8 tmp[512];
    usize pos = 0;

    const char *s = path;
    if (((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')) && s[1] == ':') {
        char drv[4] = {s[0], ':', '\\', 0};

        if (drv[0] >= 'a' && drv[0] <= 'z') {
            drv[0] = (char)(drv[0] - 32);
        }

        u16 cb = 6; /* 2 + 3 + 1 */
        *(u16 *)(tmp + pos) = cb;
        memcpy(tmp + pos + 2, drv, 4);
        pos += cb;
        s += 2;
    }

    while (*s) {
        while (*s == '\\' || *s == '/') {
            s++;
        }

        if (!*s) {
            break;
        }

        const char *start = s;
        while (*s && *s != '\\' && *s != '/') {
            s++;
        }

        usize n = (usize)(s - start);
        if (n == 0 || (n == 1 && start[0] == '.')) {
            continue;
        }

        if (n > 250) {
            n = 250;
        }

        u16 cb = (u16)(2 + n + 1);
        if (pos + cb + 2 > sizeof tmp) {
            break;
        }

        *(u16 *)(tmp + pos) = cb;
        memcpy(tmp + pos + 2, start, n);
        tmp[pos + 2 + n] = 0;
        pos += cb;
    }
    *(u16 *)(tmp + pos) = 0;
    pos += 2;

    u64 p = heap_alloc((u64)pos, 0);
    if (!p) {
        return 0;
    }

    memcpy((void *)p, tmp, pos);
    return p;
}

static void sh_pidl_path(u64 pidl, char *out, usize cap)
{
    if (!cap) {
        return;
    }

    out[0] = 0;

    if (!pidl) {
        return;
    }

    usize pos = 0;
    u64 cur = pidl;
    for (int depth = 0; depth < 64 && uok(cur, 2, 0); depth++) {
        u16 cb = *(const u16 *)cur;
        if (cb == 0) {
            break;
        }

        if (cb <= 2 || cb > 260 || !uok(cur, cb, 0)) {
            break;
        }

        const char *seg = (const char *)(cur + 2);
        usize n = 0;
        while (n < (usize)(cb - 2) && seg[n]) {
            n++;
        }

        if (n > 0) {
            if (pos > 0 && out[pos - 1] != '\\' && out[pos - 1] != '/' && pos + 1 < cap) {
                out[pos++] = '\\';
            }

            for (usize i = 0; i < n && pos + 1 < cap; i++) {
                out[pos++] = seg[i];
            }
            out[pos] = 0;
        }

        cur += cb;
    }
}

static void sh_pidl_last(u64 pidl, char *out, usize cap)
{
    if (!cap) {
        return;
    }

    out[0] = 0;

    if (!pidl) {
        return;
    }

    u64 cur = pidl, last = 0;
    u16 last_cb = 0;
    for (int depth = 0; depth < 64 && uok(cur, 2, 0); depth++) {
        u16 cb = *(const u16 *)cur;
        if (cb == 0) {
            break;
        }

        if (cb <= 2 || cb > 260 || !uok(cur, cb, 0)) {
            break;
        }

        last = cur;
        last_cb = cb;
        cur += cb;
    }

    if (!last || last_cb <= 2) {
        return;
    }

    const char *seg = (const char *)(last + 2);
    usize n = 0;
    while (n < (usize)(last_cb - 2) && n + 1 < cap && seg[n]) {
        out[n] = seg[n];
        n++;
    }
    out[n] = 0;
}

static void sh_join_path(const char *base, const char *rel, char *out, usize cap)
{
    if (!cap) {
        return;
    }

    if (!rel || !rel[0]) {
        kstrlcpy(out, base ? base : "", cap);
        return;
    }

    if (!base || !base[0] || (rel[0] && rel[1] == ':')) {
        kstrlcpy(out, rel, cap);
        return;
    }

    usize bl = kstrlen(base);
    int need_sep = bl > 0 && base[bl - 1] != '\\' && base[bl - 1] != '/';
    ksnprintf(out, cap, need_sep ? "%s\\%s" : "%s%s", base, rel);
}

static const char *sh_folder_path(u64 self)
{
    return (self && uok(self, 384, 0)) ? (const char *)(self + 112) : "";
}

static u64 sh_alloc_pidl(u32 csidl, u64 ppidl)
{
    if (!ppidl || !uok(ppidl, 8, 1)) {
        return E_INVALIDARG;
    }

    u32 id = csidl & 0xFFu;
    const char *path = (id == CSIDL_DESKTOP || id == CSIDL_DRIVES) ? "" : win32_csidl_path(csidl);

    u64 p = sh_make_pidl(path);
    if (!p) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)ppidl = p;
    return S_OK;
}

u64 SHGetSpecialFolderLocation(u64 *a) { return sh_alloc_pidl((u32)a[1], a[2]); }

enum {
    CSIDL_FOLDER_ID_MASK = 0xFFu,
};

u64 SHCloneSpecialIDList(u64 *a) /* (hwnd, csidl, fCreate) */
{
    u32 csidl = (u32)a[1];
    u32 folder_id = csidl & CSIDL_FOLDER_ID_MASK;
    const char *path =
        (folder_id == CSIDL_DESKTOP || folder_id == CSIDL_DRIVES) ? "" : win32_csidl_path(csidl);

    if (a[2] && path[0]) {
        vfs_mkdir(path);
    }

    return sh_make_pidl(path);
}

u64 SHGetFolderLocation(u64 *a) { return sh_alloc_pidl((u32)a[1], a[4]); }

u64 SHGetPathFromIDListW(u64 *a) /* (pidl, pszPath) */
{
    if (!a[0] || !uok(a[0], 2, 0) || !a[1] || !uok(a[1], 8, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    char path[MAX_PATH];
    sh_pidl_path(a[0], path, sizeof path);

    if (!path[0]) {
        return 0; /* virtual Desktop root has no filesystem path */
    }

    usize len = kstrlen(path);
    if (!uok(a[1], ((u64)len + 1) * 2ull, 1)) {
        return fail(ERROR_NOACCESS);
    }

    uwrite_chars(a[1], path, len + 1, 1);
    return 1;
}

u64 SHGetPathFromIDListA(u64 *a) /* (pidl, pszPath) */
{
    if (!a[0] || !uok(a[0], 2, 0) || !a[1] || !uok(a[1], 4, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    char path[MAX_PATH];
    sh_pidl_path(a[0], path, sizeof path);

    if (!path[0]) {
        return 0;
    }

    usize len = kstrlen(path);
    if (!uok(a[1], (u64)len + 1, 1)) {
        return fail(ERROR_NOACCESS);
    }

    uwrite_chars(a[1], path, len + 1, 0);
    return 1;
}

static u64 browse_for_folder(u64 bi_va, int wide)
{
    if (!bi_va || !uok(bi_va, sizeof(WinBrowseInfoW), 0)) {
        return 0;
    }

    WinBrowseInfoW browse_info;
    memcpy(&browse_info, (const void *)bi_va, sizeof browse_info);

    if (browse_info.callback != 0) {
        return fail(ERROR_CALL_NOT_IMPLEMENTED);
    }

    u64 pidl_root = browse_info.pidl_root;
    u64 disp_va = browse_info.display_name;
    u64 title_va = browse_info.title;

    char dir[VFS_PATH], title[128], out[VFS_PATH];
    dir[0] = title[0] = out[0] = 0;

    if (pidl_root) {
        sh_pidl_path(pidl_root, dir, sizeof dir);
    }

    if (title_va) {
        ucopy(title_va, wide, title, sizeof title);
    }

    if (g_thread->fill_len) {
        return 0;
    }

    if (!gui_filedlg(title, 2, dir, "", "", g_proc, out, sizeof out)) {
        return 0;
    }

    if (disp_va) {
        const char *leaf = out;
        for (const char *p = out; *p; p++) {
            if ((*p == '\\' || *p == '/') && p[1]) {
                leaf = p + 1;
            }
        }

        usize n = kstrlen(leaf);
        if (n >= MAX_PATH) {
            n = MAX_PATH - 1;
        }

        if (vm_user_fill(disp_va, (n + 1) << wide, 1)) {
            uwrite_chars(disp_va, leaf, n + 1, wide);
        }
    }

    return sh_make_pidl(out);
}

u64 SHBrowseForFolderW(u64 *a) { return browse_for_folder(a[0], 1); }

u64 SHBrowseForFolderA(u64 *a) { return browse_for_folder(a[0], 0); }

static u64 sh_make_folder(const char *path, u64 pp)
{
    if (!pp || !uok(pp, 8, 1)) {
        return E_INVALIDARG;
    }

    /* Layout: [0]=vtable ptr, [8..111]=13-slot vtable, [112..371]=folder path */
    u64 mem = heap_alloc(384, HEAP_ZERO_MEMORY);
    if (!mem) {
        return E_OUTOFMEMORY;
    }

    u64 *obj = (u64 *)mem;
    u64 *vt = (u64 *)(mem + 8);
    vt[0] = builtin_fn(-1, "_PetraImallocQI");
    vt[1] = builtin_fn(-1, "_PetraMmAddRef");
    vt[2] = builtin_fn(-1, "_PetraMmRelease");
    vt[3] = builtin_fn(-1, "_PetraShParse");
    vt[4] = builtin_fn(-1, "_PetraShEnum");
    vt[5] = builtin_fn(-1, "_PetraShBind");
    vt[6] = builtin_fn(-1, "_PetraShNotImpl");
    vt[7] = builtin_fn(-1, "_PetraShCompare");
    vt[8] = builtin_fn(-1, "_PetraShNotImpl");
    vt[9] = builtin_fn(-1, "_PetraShAttrs");
    vt[10] = builtin_fn(-1, "_PetraShNotImpl");
    vt[11] = builtin_fn(-1, "_PetraShName");
    vt[12] = builtin_fn(-1, "_PetraShNotImpl");
    *obj = (u64)vt;
    kstrlcpy((char *)(mem + 112), path ? path : "", MAX_PATH);
    *(u64 *)pp = (u64)obj;
    return S_OK;
}

u64 SHGetDesktopFolder(u64 *a) { return sh_make_folder("", a[0]); }

/* IShellFolder::ParseDisplayName(this, hwnd, pbc, pszDisplayName, pchEaten, ppidl, pdwAttrs) */
u64 sh_parse_display_name(u64 *a)
{
    if (!a[3] || !a[5] || !uok(a[5], 8, 1)) {
        return E_INVALIDARG;
    }

    if (a[4] && !uok(a[4], 4, 1)) {
        return E_INVALIDARG;
    }

    if (a[6] && !uok(a[6], 4, 1)) {
        return E_INVALIDARG;
    }

    char name[MAX_PATH], full[MAX_PATH];

    if (ucopy(a[3], 1, name, sizeof name) < 0) {
        return E_INVALIDARG;
    }

    const char *base = sh_folder_path(a[0]);

    if (g_thread->fill_len) {
        return E_INVALIDARG;
    }

    sh_join_path(base, name, full, sizeof full);

    u64 pidl = sh_make_pidl(full);
    if (!pidl) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[5] = pidl;

    if (a[4] && uok(a[4], 4, 1)) {
        *(u32 *)a[4] = (u32)kstrlen(name);
    }

    if (a[6]) {
        FsStat st;
        u32 attr = full[0] ? SFGAO_FILESYSTEM : (SFGAO_FOLDER | SFGAO_HASSUBFOLDER);

        if (full[0] && vfs_stat(full, &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
            attr |= SFGAO_FOLDER | SFGAO_HASSUBFOLDER;
        }

        if (vm_user_fill(a[6], 4, 1)) {
            *(u32 *)a[6] &= attr;
        }
    }

    return 0;
}

/* IEnumIDList::Next(this, celt, rgelt, pceltFetched)
   Layout: [0]=vtbl, [8..63]=7-slot vtbl, [64]=flags, [72]=cookie, [80..339]=folder path */
u64 sh_enum_next(u64 *a)
{
    u64 self = a[0], rgelt = a[2], pfetched = a[3];

    u32 want = (u32)a[1];
    if (!self || !uok(self, 352, 1) || !rgelt || (want && !uok(rgelt, (u64)want * 8ull, 1))) {
        return E_INVALIDARG;
    }

    if (pfetched && !uok(pfetched, 4, 1)) {
        return E_INVALIDARG;
    }

    u32 flags = *(const u32 *)(self + 64);
    u64 cookie = *(const u64 *)(self + 72);
    const char *dir = (const char *)(self + 80);
    int want_dirs = (flags == 0) || ((flags & SHCONTF_FOLDERS) != 0);
    int want_files = (flags == 0) || ((flags & SHCONTF_NONFOLDERS) != 0);
    u32 got = 0;

    if (!dir[0]) {
        u32 mask =
            (1u << ('C' - 'A')) | exfat_ro_drive_mask() | (ntfs_mounted() ? 1u << ('W' - 'A') : 0u);
        while (got < want && cookie < 26) {
            u64 idx = cookie++;
            if (!(mask & (1u << idx))) {
                continue;
            }

            char drv[4] = {(char)('A' + idx), ':', '\\', 0};
            FsStat st;

            if (want_dirs && vfs_stat(drv, &st) == FS_OK) {
                u64 pidl = sh_make_single_pidl(drv);
                if (!pidl) {
                    break;
                }

                ((u64 *)rgelt)[got++] = pidl;
            }
        }
    } else {
        FsStat st;
        while (got < want && vfs_readdir(dir, &cookie, &st) == 1) {
            if (kstrcmp(st.name, ".") == 0 || kstrcmp(st.name, "..") == 0) {
                continue;
            }

            int is_dir = (st.attr & FS_ATTR_DIR) != 0;
            if ((is_dir && !want_dirs) || (!is_dir && !want_files)) {
                continue;
            }

            u64 pidl = sh_make_single_pidl(st.name);
            if (!pidl) {
                break;
            }

            ((u64 *)rgelt)[got++] = pidl;
        }
    }

    *(u64 *)(self + 72) = cookie;

    if (pfetched) {
        *(u32 *)pfetched = got;
    }

    return got > 0 ? S_OK : S_FALSE;
}

u64 sh_enum_skip(u64 *a)
{
    (void)a;
    return S_FALSE;
}

u64 sh_enum_reset(u64 *a)
{
    if (!a[0] || !uok(a[0], 352, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)(a[0] + 72) = 0;
    return 0;
}

/* IShellFolder::EnumObjects(this, hwnd, grfFlags, ppenumIDList) */
u64 sh_enum_objects(u64 *a)
{
    if (!a[3] || !uok(a[3], 8, 1)) {
        return E_INVALIDARG;
    }

    u64 mem = heap_alloc(352, HEAP_ZERO_MEMORY);
    if (!mem) {
        *(u64 *)a[3] = 0;
        return E_OUTOFMEMORY;
    }

    u64 *obj = (u64 *)mem;
    u64 *vt = (u64 *)(mem + 8);
    vt[0] = builtin_fn(-1, "_PetraImallocQI");
    vt[1] = builtin_fn(-1, "_PetraMmAddRef");
    vt[2] = builtin_fn(-1, "_PetraMmRelease");
    vt[3] = builtin_fn(-1, "_PetraShEnumNext");
    vt[4] = builtin_fn(-1, "_PetraShEnumSkip");
    vt[5] = builtin_fn(-1, "_PetraShEnumReset");
    vt[6] = builtin_fn(-1, "_PetraShNotImpl");
    *obj = (u64)vt;
    *(u32 *)(mem + 64) = (u32)a[2];
    *(u64 *)(mem + 72) = 0;
    kstrlcpy((char *)(mem + 80), sh_folder_path(a[0]), MAX_PATH);
    *(u64 *)a[3] = (u64)obj;
    return S_OK;
}

/* IShellFolder::BindToObject(this, pidl, pbc, riid, ppv) */
u64 sh_bind_to_object(u64 *a)
{
    char rel[MAX_PATH], full[MAX_PATH];
    sh_pidl_path(a[1], rel, sizeof rel);
    sh_join_path(sh_folder_path(a[0]), rel, full, sizeof full);
    return sh_make_folder(full, a[4]);
}

/* IShellFolder::CompareIDs(this, lParam, pidl1, pidl2) */
u64 sh_compare_ids(u64 *a)
{
    char p1[MAX_PATH], p2[MAX_PATH];
    sh_pidl_path(a[2], p1, sizeof p1);
    sh_pidl_path(a[3], p2, sizeof p2);
    int c = kstricmp(p1, p2);
    return (u64)(u16)(c < 0 ? 0xFFFF : c > 0 ? 1 : 0);
}

/* IShellFolder::GetAttributesOf(this, cidl, apidl, rgfInOut) */
u64 sh_get_attrs(u64 *a)
{
    if (!a[3] || !uok(a[3], 4, 1)) {
        return E_INVALIDARG;
    }

    char rel[MAX_PATH], full[MAX_PATH];
    rel[0] = 0;

    if ((u32)a[1] > 0 && a[2] && uok(a[2], 8, 0)) {
        sh_pidl_path(*(const u64 *)a[2], rel, sizeof rel);
    }

    sh_join_path(sh_folder_path(a[0]), rel, full, sizeof full);
    u32 attr = 0;

    if (!full[0]) {
        attr = SFGAO_FOLDER | SFGAO_HASSUBFOLDER; /* Desktop */
    } else {
        attr = SFGAO_FILESYSTEM;
        FsStat st;

        if (vfs_stat(full, &st) == FS_OK && (st.attr & FS_ATTR_DIR)) {
            attr |= SFGAO_FOLDER | SFGAO_HASSUBFOLDER;
        }
    }

    *(u32 *)a[3] &= attr;
    return 0;
}

/* IShellFolder::GetDisplayNameOf(this, pidl, uFlags, pName) */
u64 sh_get_display_name(u64 *a)
{
    if (!a[3] || !uok(a[3], 16, 1)) {
        return E_INVALIDARG;
    }

    u32 flags = (u32)a[2];
    char disp[MAX_PATH];

    if (flags & SHGDN_INFOLDER) {
        sh_pidl_last(a[1], disp, sizeof disp);
    } else {
        char rel[MAX_PATH];
        sh_pidl_path(a[1], rel, sizeof rel);
        sh_join_path(sh_folder_path(a[0]), rel, disp, sizeof disp);
    }

    if (!disp[0]) {
        kstrlcpy(disp,
                 (flags & SHGDN_FORPARSING) ? "::{00021400-0000-0000-C000-000000000046}"
                                            : "Desktop",
                 sizeof disp);
    }

    usize len = kstrlen(disp);

    u64 ws = heap_alloc((len + 1) * 2ull, 0);
    if (!ws) {
        return E_OUTOFMEMORY;
    }

    uwrite_chars(ws, disp, len + 1, 1);
    *(u32 *)(a[3] + 0) = STRRET_WSTR;
    *(u64 *)(a[3] + 8) = ws;
    return 0;
}

u64 ShellExecuteExW(u64 *a)
{
    (void)a;
    return fail(ERROR_FILE_NOT_FOUND);
}

u64 FindExecutableW(u64 *a)
{
    (void)a;
    return SE_ERR_FNF;
}

/* advapi32.dll */
u64 LsaNtStatusToWinError(u64 *a) { return (u32)a[0] == 0 ? 0 : ERROR_MR_MID_NOT_FOUND; }

u64 CreateWellKnownSid(u64 *a) /* (type, domainSid, pSid, cbSid) */
{
    static const struct {
        u32 type;
        u8 auth; /* IdentifierAuthority[5] */
        u8 nsub;
        u32 sub[2];
    } k_sids[] = {
        {WIN_NULL_SID, SECURITY_NULL_SID_AUTHORITY_ID, 1, {SECURITY_NULL_RID, 0}},
        {WIN_WORLD_SID, SECURITY_WORLD_SID_AUTHORITY_ID, 1, {SECURITY_WORLD_RID, 0}},
        {WIN_LOCAL_SID, SECURITY_LOCAL_SID_AUTHORITY_ID, 1, {SECURITY_LOCAL_RID, 0}},
        {WIN_CREATOR_OWNER_SID,
         SECURITY_CREATOR_SID_AUTHORITY_ID,
         1,
         {SECURITY_CREATOR_OWNER_RID, 0}},
        {WIN_CREATOR_GROUP_SID,
         SECURITY_CREATOR_SID_AUTHORITY_ID,
         1,
         {SECURITY_CREATOR_GROUP_RID, 0}},
        {WIN_NT_AUTHORITY_SID, SECURITY_NT_AUTHORITY_ID, 0, {0, 0}},
        {WIN_DIALUP_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_DIALUP_RID, 0}},
        {WIN_NETWORK_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_NETWORK_RID, 0}},
        {WIN_BATCH_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_BATCH_RID, 0}},
        {WIN_INTERACTIVE_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_INTERACTIVE_RID, 0}},
        {WIN_SERVICE_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_SERVICE_RID, 0}},
        {WIN_ANONYMOUS_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_ANONYMOUS_LOGON_RID, 0}},
        {WIN_PROXY_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_PROXY_RID, 0}},
        {WIN_SELF_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_PRINCIPAL_SELF_RID, 0}},
        {WIN_AUTHENTICATED_USER_SID,
         SECURITY_NT_AUTHORITY_ID,
         1,
         {SECURITY_AUTHENTICATED_USER_RID, 0}},
        {WIN_RESTRICTED_CODE_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_RESTRICTED_CODE_RID, 0}},
        {WIN_TERMINAL_SERVER_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_TERMINAL_SERVER_RID, 0}},
        {WIN_LOCAL_SYSTEM_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_LOCAL_SYSTEM_RID, 0}},
        {WIN_LOCAL_SERVICE_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_LOCAL_SERVICE_RID, 0}},
        {WIN_NETWORK_SERVICE_SID, SECURITY_NT_AUTHORITY_ID, 1, {SECURITY_NETWORK_SERVICE_RID, 0}},
        {WIN_BUILTIN_ADMINISTRATORS_SID,
         SECURITY_NT_AUTHORITY_ID,
         2,
         {SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS}},
        {WIN_BUILTIN_USERS_SID,
         SECURITY_NT_AUTHORITY_ID,
         2,
         {SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_USERS}},
        {WIN_BUILTIN_GUESTS_SID,
         SECURITY_NT_AUTHORITY_ID,
         2,
         {SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_GUESTS}},
        {WIN_BUILTIN_POWER_USERS_SID,
         SECURITY_NT_AUTHORITY_ID,
         2,
         {SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_POWER_USERS}},
        {WIN_BUILTIN_BACKUP_OPERATORS_SID,
         SECURITY_NT_AUTHORITY_ID,
         2,
         {SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_BACKUP_OPS}},
        {WIN_BUILTIN_REPLICATOR_SID,
         SECURITY_NT_AUTHORITY_ID,
         2,
         {SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_REPLICATOR}},
        {WIN_BUILTIN_REMOTE_DESKTOP_USERS_SID,
         SECURITY_NT_AUTHORITY_ID,
         2,
         {SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_REMOTE_DESKTOP_USERS}},
        {WIN_UNTRUSTED_LABEL_SID,
         SECURITY_MANDATORY_LABEL_AUTHORITY_ID,
         1,
         {SECURITY_MANDATORY_UNTRUSTED_RID, 0}},
        {WIN_LOW_LABEL_SID,
         SECURITY_MANDATORY_LABEL_AUTHORITY_ID,
         1,
         {SECURITY_MANDATORY_LOW_RID, 0}},
        {WIN_MEDIUM_LABEL_SID,
         SECURITY_MANDATORY_LABEL_AUTHORITY_ID,
         1,
         {SECURITY_MANDATORY_MEDIUM_RID, 0}},
        {WIN_HIGH_LABEL_SID,
         SECURITY_MANDATORY_LABEL_AUTHORITY_ID,
         1,
         {SECURITY_MANDATORY_HIGH_RID, 0}},
        {WIN_SYSTEM_LABEL_SID,
         SECURITY_MANDATORY_LABEL_AUTHORITY_ID,
         1,
         {SECURITY_MANDATORY_SYSTEM_RID, 0}},
    };

    if (!a[3] || !uok(a[3], sizeof(u32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 sid_type = (u32)a[0];
    int idx = -1;
    for (int i = 0; i < (int)(sizeof k_sids / sizeof k_sids[0]); i++) {
        if (k_sids[i].type == sid_type) {
            idx = i;
            break;
        }
    }

    if (idx < 0) {
        return fail(sid_type <= WIN_WELL_KNOWN_SID_MAX ? ERROR_CALL_NOT_IMPLEMENTED
                                                       : ERROR_INVALID_PARAMETER);
    }

    u8 nsub = k_sids[idx].nsub;
    u32 need = (u32)WIN_OFF(WinSid, sub_auth) + (u32)nsub * (u32)sizeof(u32);
    u32 cap = *(const u32 *)a[3];
    *(u32 *)a[3] = need;

    if (!a[2] || cap < need) {
        return fail(ERROR_INSUFFICIENT_BUFFER);
    }

    if (!uok(a[2], need, 1)) {
        return fail(ERROR_NOACCESS);
    }

    struct {
        WinSid base;
        u32 sub1;
    } buf;
    memset(&buf, 0, sizeof buf);
    buf.base.revision = SID_REVISION;
    buf.base.sub_auth_count = nsub;
    buf.base.authority[5] = k_sids[idx].auth;

    if (nsub >= 1) {
        buf.base.sub_auth[0] = k_sids[idx].sub[0];
    }

    if (nsub >= 2) {
        buf.sub1 = k_sids[idx].sub[1];
    }

    memcpy((void *)a[2], &buf, need);
    return 1;
}

u64 LookupAccountNameW(u64 *a)
{
    (void)a;
    return fail(ERROR_NONE_MAPPED);
}

u64 AllocateLocallyUniqueId(u64 *a)
{
    static u64 s_luid = 0x1000ull;

    if (!a[0] || !uok(a[0], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)a[0] = ++s_luid;
    return 1;
}

u64 CredReadW(u64 *a)
{
    (void)a;
    return fail(ERROR_NOT_FOUND);
}

/* shlwapi.dll: numeric-aware case-insensitive UTF-16 comparison. */
/* crypt32.dll: CryptBinaryToStringA/W (Base64 / Base64Header / HexRaw). */
static void crypt_emit_ch(u64 dst, u32 cap, u32 *pos, char ch, int wide)
{
    u32 p = *pos;
    *pos = p + 1;

    if (dst && p < cap) {
        if (wide) {
            ((u16 *)dst)[p] = (u8)ch;
        } else {
            ((char *)dst)[p] = ch;
        }
    }
}

static void crypt_emit_str(u64 dst, u32 cap, u32 *pos, const char *s, int wide)
{
    while (*s) {
        crypt_emit_ch(dst, cap, pos, *s++, wide);
    }
}

static void crypt_emit_nl(u64 dst, u32 cap, u32 *pos, u32 flags, int wide)
{
    if (flags & CRYPT_STRING_NOCRLF) {
        return;
    }

    if (!(flags & CRYPT_STRING_NOCR)) {
        crypt_emit_ch(dst, cap, pos, '\r', wide);
    }

    crypt_emit_ch(dst, cap, pos, '\n', wide);
}

static u32 crypt_bin_to_str_pass(const u8 *src, u32 cb, u32 flags, u64 dst, u32 cap, int wide)
{
    static const char b64[64] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static const char hex[16] = "0123456789abcdef";
    u32 fmt = flags & 0x0FFFFFFFu;
    u32 pos = 0;

    if (fmt == CRYPT_STRING_HEXRAW) {
        for (u32 i = 0; i < cb; i++) {
            crypt_emit_ch(dst, cap, &pos, hex[src[i] >> 4], wide);
            crypt_emit_ch(dst, cap, &pos, hex[src[i] & 0x0F], wide);
        }

        if (cb > 0) {
            crypt_emit_nl(dst, cap, &pos, flags, wide);
        }

        return pos;
    }

    const char *hdr = NULL, *ftr = NULL;

    if (fmt == CRYPT_STRING_BASE64HEADER) {
        hdr = "-----BEGIN CERTIFICATE-----";
        ftr = "-----END CERTIFICATE-----";
    } else if (fmt == CRYPT_STRING_BASE64REQUESTHEADER) {
        hdr = "-----BEGIN NEW CERTIFICATE REQUEST-----";
        ftr = "-----END NEW CERTIFICATE REQUEST-----";
    } else if (fmt == CRYPT_STRING_BASE64X509CRLHEADER) {
        hdr = "-----BEGIN X509 CRL-----";
        ftr = "-----END X509 CRL-----";
    } else if (fmt != CRYPT_STRING_BASE64) {
        return 0xFFFFFFFFu;
    }

    if (hdr) {
        crypt_emit_str(dst, cap, &pos, hdr, wide);
        crypt_emit_nl(dst, cap, &pos, flags & ~CRYPT_STRING_NOCRLF, wide);
    }

    u32 col = 0;
    for (u32 i = 0; i < cb; i += 3) {
        u32 v = (u32)src[i] << 16;

        if (i + 1 < cb) {
            v |= (u32)src[i + 1] << 8;
        }

        if (i + 2 < cb) {
            v |= (u32)src[i + 2];
        }

        char q[4];
        q[0] = b64[(v >> 18) & 0x3F];
        q[1] = b64[(v >> 12) & 0x3F];
        q[2] = (i + 1 < cb) ? b64[(v >> 6) & 0x3F] : '=';
        q[3] = (i + 2 < cb) ? b64[v & 0x3F] : '=';
        for (int k = 0; k < 4; k++) {
            crypt_emit_ch(dst, cap, &pos, q[k], wide);

            if (++col == 64) {
                crypt_emit_nl(dst, cap, &pos, flags, wide);
                col = 0;
            }
        }
    }

    if (col > 0) {
        crypt_emit_nl(dst, cap, &pos, flags, wide);
    }

    if (ftr) {
        crypt_emit_str(dst, cap, &pos, ftr, wide);
        crypt_emit_nl(dst, cap, &pos, flags & ~CRYPT_STRING_NOCRLF, wide);
    }

    return pos;
}

static u64 crypt_bin_to_str(u64 *a,
                            int wide) /* (pbBinary, cbBinary, dwFlags, pszString, pcchString) */
{
    u32 cb = (u32)a[1], flags = (u32)a[2];
    u64 dst = a[3], pcch = a[4];

    if (!pcch || !uok(pcch, 4, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (cb > 0x04000000u || (cb && (!a[0] || !uok(a[0], cb, 0)))) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u32 need = crypt_bin_to_str_pass((const u8 *)a[0], cb, flags, 0, 0, wide);
    if (need == 0xFFFFFFFFu) {
        return fail(ERROR_NOT_SUPPORTED);
    }

    if (!dst) {
        *(u32 *)pcch = need + 1;
        return 1;
    }

    u32 cap = *(const u32 *)pcch;
    if (cap < need + 1) {
        *(u32 *)pcch = need + 1;
        return fail(ERROR_MORE_DATA);
    }

    if (!uok(dst, ((u64)need + 1) << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    crypt_bin_to_str_pass((const u8 *)a[0], cb, flags, dst, cap, wide);

    if (wide) {
        ((u16 *)dst)[need] = 0;
    } else {
        ((char *)dst)[need] = 0;
    }

    *(u32 *)pcch = need;
    return 1;
}

u64 CryptBinaryToStringA(u64 *a) { return crypt_bin_to_str(a, 0); }

u64 CryptBinaryToStringW(u64 *a) { return crypt_bin_to_str(a, 1); }

u64 CertDuplicateCertificateContext(u64 *a) { return a[0]; }

/* rpcrt4.dll */
u64 UuidCreate(u64 *a) { return CoCreateGuid(a) == 0 ? 0 : ERROR_INVALID_PARAMETER; }

/* gdiplus.dll */
u64 GdiplusStartup(u64 *a) /* (token, input, output) */
{
    if (!a[0] || !uok(a[0], 8, 1)) {
        return GdipInvalidParameter;
    }

    *(u64 *)a[0] = 1;

    if (a[2] && uok(a[2], 16, 1)) {
        memset((void *)a[2], 0, 16);
    }

    return 0; /* Ok */
}

u64 GdipAlloc(u64 *a) { return heap_alloc(a[0] ? a[0] : 1, 0); }

u64 GdipFree(u64 *a)
{
    if (a[0]) {
        heap_free(a[0]);
    }

    return 0;
}

u64 stub_gdip_unimpl(u64 *a)
{
    (void)a;
    return 9u;
} /* NotImplemented */

/* winhttp.dll: report direct connection (no IE/system proxy configured). */
u64 WinHttpGetIEProxyConfigForCurrentUser(u64 *a)
{
    if (!a[0] || !uok(a[0], sizeof(WinHttpIeProxyConfig), 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    memset((void *)a[0], 0, sizeof(WinHttpIeProxyConfig));
    return 1;
}

u64 WinHttpGetDefaultProxyConfiguration(u64 *a)
{
    if (!a[0] || !uok(a[0], sizeof(WinHttpProxyInfo), 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    memset((void *)a[0], 0, sizeof(WinHttpProxyInfo));
    *(u32 *)a[0] = WINHTTP_ACCESS_TYPE_NO_PROXY;
    return 1;
}

u64 WinHttpCheckPlatform(u64 *a)
{
    (void)a;
    return 1;
}

/* advapi32.dll: accept async registry watch without error spam (registry changes
   do not fire externally). Synchronous watch returns ERROR_CALL_NOT_IMPLEMENTED. */
u64 RegNotifyChangeKeyValue(u64 *a)
{
    if (!a[0]) {
        return ERROR_INVALID_HANDLE;
    }

    if ((u32)a[4] == 0) {
        return ERROR_CALL_NOT_IMPLEMENTED;
    }

    return ERROR_SUCCESS;
}

/* iphlpapi.dll: GetNetworkParams(PFIXED_INFO pFixedInfo, PULONG pOutBufLen).
   FIXED_INFO on x64 is 600 bytes: HostName[132] @ 0, DomainName[132] @ 132,
   CurrentDnsServer @ 264, DnsServerList (48 B) @ 272, NodeType @ 320,
   ScopeId[260] @ 324, EnableRouting/Proxy/Dns @ 584/588/592. */
u64 GetNetworkParams(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    u32 need = 600u;

    u32 cap = *(const u32 *)a[1];
    if (!a[0] || cap < need) {
        *(u32 *)a[1] = need;
        return ERROR_BUFFER_OVERFLOW;
    }

    if (!uok(a[0], need, 1)) {
        return ERROR_NOACCESS;
    }

    u8 *fi = (u8 *)a[0];
    memset(fi, 0, need);
    kstrlcpy((char *)(fi + 0), "petraos", MAX_HOSTNAME_LEN + 4);
    NetSummary ns;
    memset(&ns, 0, sizeof ns);
    net_summary(&ns);
    u32 dns = ns.dns ? ns.dns : 0x08080808u;
    ksnprintf((char *)(fi + 272 + 8), 16, "%u.%u.%u.%u", (dns >> 24) & 255u, (dns >> 16) & 255u,
              (dns >> 8) & 255u, dns & 255u);
    *(u64 *)(fi + 264) = a[0] + 272u; /* CurrentDnsServer = &DnsServerList */
    *(u32 *)(fi + 320) = BROADCAST_NODETYPE;
    *(u32 *)(fi + 592) = 1u; /* EnableDns = 1 */
    *(u32 *)a[1] = need;
    return ERROR_SUCCESS;
}

static void put_sockaddr_in(u8 *dst, u32 ip)
{
    memset(dst, 0, 16);
    *(u16 *)(dst + 0) = AF_INET;
    dst[4] = (u8)(ip >> 24);
    dst[5] = (u8)(ip >> 16);
    dst[6] = (u8)(ip >> 8);
    dst[7] = (u8)(ip);
}

static u8 ipv4_mask_prefix(u32 mask)
{
    u8 n = 0;
    while (mask & 0x80000000u) {
        n++;
        mask <<= 1;
    }
    return n;
}

static void copy_wstr(u16 *dst, const char *src, usize cap_chars)
{
    if (!cap_chars) {
        return;
    }

    usize i = 0;
    for (; src && src[i] && i + 1 < cap_chars; i++) {
        dst[i] = (u8)src[i];
    }
    dst[i] = 0;
}

/* iphlpapi.dll: GetAdaptersAddresses(Family, Flags, Reserved, AdapterAddresses, SizePointer).
   Returns the live IPv4 eth0 interface (exact x64 IP_ADAPTER_ADDRESSES_LH layout, 448 B). */
u64 GetAdaptersAddresses(u64 *a)
{
    u32 family = (u32)a[0];
    u32 flags = (u32)a[1];
    u64 buf_va = a[3], sz_va = a[4];

    if (!sz_va || !uok(sz_va, 4, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    if (family == AF_INET6) {
        return ERROR_NO_DATA; /* IPv4-only stack */
    }

    if (family != 0u && family != AF_INET) {
        return ERROR_INVALID_PARAMETER;
    }

    NetSummary ns;
    memset(&ns, 0, sizeof ns);
    net_summary(&ns);

    if (ns.state != NET_ST_UP || !ns.ip) {
        return ERROR_NO_DATA;
    }

    u32 need = 784u;

    u32 cap = *(const u32 *)sz_va;
    if (!buf_va || cap < need) {
        *(u32 *)sz_va = need;
        return ERROR_BUFFER_OVERFLOW;
    }

    if (IS_WOW64) {
        return ERROR_CALL_NOT_IMPLEMENTED;
    }

    if (!uok(buf_va, need, 1)) {
        return ERROR_NOACCESS;
    }

    u8 *b = (u8 *)buf_va;
    memset(b, 0, need);

    /* Sub-structures placed after the 448-byte IP_ADAPTER_ADDRESSES_LH header. */
    u64 uni_va = buf_va + sizeof(WinIpAdapterAddresses), uni_sa = buf_va + 512u;
    u64 dns_va = buf_va + 528u, dns_sa = buf_va + 560u;
    u64 gw_va = buf_va + 576u, gw_sa = buf_va + 608u;
    u64 name_va = buf_va + 624u, suf_va = buf_va + 640u;
    u64 desc_va = buf_va + 656u, frnd_va = buf_va + 752u;

    /* Unicast address (64 B) + sockaddr_in (16 B). */
    *(u32 *)(b + sizeof(WinIpAdapterAddresses) + 0u) = (u32)sizeof(WinIpAdapterUnicastAddress);
    *(u32 *)(b + sizeof(WinIpAdapterAddresses) + 4u) = IP_ADAPTER_ADDRESS_DNS_ELIGIBLE;
    *(u64 *)(b + sizeof(WinIpAdapterAddresses) + 16u) = uni_sa;
    *(i32 *)(b + sizeof(WinIpAdapterAddresses) + 24u) = 16;
    *(u32 *)(b + sizeof(WinIpAdapterAddresses) + 28u) = IpPrefixOriginDhcp;
    *(u32 *)(b + sizeof(WinIpAdapterAddresses) + 32u) = IpSuffixOriginDhcp;
    *(u32 *)(b + sizeof(WinIpAdapterAddresses) + 40u) = IpDadStatePreferred;
    *(u32 *)(b + sizeof(WinIpAdapterAddresses) + 44u) = 0xFFFFFFFFu;
    *(u32 *)(b + sizeof(WinIpAdapterAddresses) + 48u) = 0xFFFFFFFFu;
    *(u32 *)(b + sizeof(WinIpAdapterAddresses) + 52u) = 86400u;
    b[sizeof(WinIpAdapterAddresses) + WIN_OFF(WinIpAdapterUnicastAddress, on_link_prefix_length)] =
        ipv4_mask_prefix(ns.mask ? ns.mask : 0xFFFFFF00u);
    put_sockaddr_in(b + 512u, ns.ip);

    /* DNS server (32 B) + sockaddr_in (16 B). */
    u32 dns_ip = ns.dns ? ns.dns : 0x08080808u;
    *(u32 *)(b + 528u + 0u) = (u32)sizeof(WinIpAdapterDnsServerAddress);
    *(u64 *)(b + 528u + 16u) = dns_sa;
    *(i32 *)(b + 528u + 24u) = 16;
    put_sockaddr_in(b + 560u, dns_ip);

    /* Gateway (32 B) + sockaddr_in (16 B), when present and requested. */
    int has_gw = ns.gw != 0 && (flags & GAA_FLAG_INCLUDE_GATEWAYS);
    if (has_gw) {
        *(u32 *)(b + 576u + 0u) = (u32)sizeof(WinIpAdapterGatewayAddress);
        *(u64 *)(b + 576u + 16u) = gw_sa;
        *(i32 *)(b + 576u + 24u) = 16;
        put_sockaddr_in(b + 608u, ns.gw);
    }

    kstrlcpy((char *)(b + 624u), ns.name[0] ? ns.name : "eth0", 16);
    *(u16 *)(b + 640u) = 0;
    copy_wstr((u16 *)(b + 656u), ns.model[0] ? ns.model : "PetraOS Ethernet", 48);
    copy_wstr((u16 *)(b + 752u), "Ethernet", 16);

    /* Main IP_ADAPTER_ADDRESSES_LH header (448 B). */
    u64 speed_bps = (u64)(ns.speed_mbps ? ns.speed_mbps : 1000u) * 1000000ull;
    *(u32 *)(b + 0u) = (u32)sizeof(WinIpAdapterAddresses);
    *(u32 *)(b + 4u) = 1u;       /* IfIndex */
    *(u64 *)(b + 8u) = 0u;       /* Next */
    *(u64 *)(b + 16u) = name_va; /* AdapterName */
    *(u64 *)(b + WIN_OFF(WinIpAdapterAddresses, first_unicast_address)) =
        (flags & GAA_FLAG_SKIP_UNICAST) ? 0u : uni_va;
    *(u64 *)(b + WIN_OFF(WinIpAdapterAddresses, first_dns_server_address)) =
        (flags & GAA_FLAG_SKIP_DNS_SERVER) ? 0u : dns_va;
    *(u64 *)(b + 56u) = suf_va;  /* DnsSuffix */
    *(u64 *)(b + 64u) = desc_va; /* Description */
    *(u64 *)(b + 72u) = frnd_va; /* FriendlyName */
    memcpy(b + 80u, ns.mac, 6);  /* PhysicalAddress */
    *(u32 *)(b + 88u) = 6u;      /* PhysicalAddressLength */
    *(u32 *)(b + 92u) = IP_ADAPTER_IPV4_ENABLED | IP_ADAPTER_DHCP_ENABLED;
    *(u32 *)(b + 96u) = ETH_MTU; /* Mtu */
    *(u32 *)(b + 100u) = IF_TYPE_ETHERNET_CSMACD;
    *(u32 *)(b + 104u) = IfOperStatusUp;
    *(u32 *)(b + 108u) = 0u;        /* Ipv6IfIndex = 0 (none) */
    *(u64 *)(b + 184u) = speed_bps; /* TransmitLinkSpeed */
    *(u64 *)(b + 192u) = speed_bps; /* ReceiveLinkSpeed */
    *(u64 *)(b + 208u) = has_gw ? gw_va : 0u;
    *(u64 *)(b + 224u) =
        ((u64)IF_TYPE_ETHERNET_CSMACD << 48) | (1ull << 24); /* Luid: IfType=6, Index=1 */

    *(u32 *)sz_va = need;
    return ERROR_SUCCESS;
}

u64 ConvertInterfaceIndexToLuid(u64 *a)
{
    u32 idx = (u32)a[0];
    if (!idx || !a[1] || !uok(a[1], 8, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    *(u64 *)a[1] = ((u64)IF_TYPE_ETHERNET_CSMACD << 48) | ((u64)(idx & 0xFFFFFFu) << 24);
    return 0;
}

u64 ConvertInterfaceLuidToIndex(u64 *a)
{
    if (!a[0] || !uok(a[0], 8, 0) || !a[1] || !uok(a[1], 4, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    u64 luid = *(const u64 *)a[0];
    u32 idx = (u32)((luid >> 24) & 0xFFFFFFu);
    *(u32 *)a[1] = idx ? idx : 1u;
    return 0;
}

/* Unpackaged Win32 app model queries (Electron / VS Code). */
u64 GetCurrentPackageFullName(u64 *a)
{
    (void)a;
    return APPMODEL_ERROR_NO_PACKAGE;
}
u64 GetPackageFamilyName(u64 *a)
{
    (void)a;
    return APPMODEL_ERROR_NO_PACKAGE;
}
u64 SetProcessPriorityBoost(u64 *a)
{
    (void)a;
    return 1;
}

u64 WerGetFlags(u64 *a)
{
    if (!a[1] || !uok(a[1], 4, 1)) {
        return E_INVALIDARG;
    }

    *(u32 *)a[1] = 0;
    return S_OK;
}

u64 WerSetFlags(u64 *a)
{
    (void)a;
    return S_OK;
}

/* GetModuleBaseNameA/W (hProc, hMod, lpBaseName, nSize) */
static u64 get_mod_basename(u64 *a, int wide)
{
    u64 h = a[0];
    if (h && h != H_PROCESS) {
        u32 pid = sync_get_proc_id(h);
        if (!pid) {
            return fail(ERROR_INVALID_HANDLE);
        }

        if (!g_proc || pid != g_proc->pid) {
            return fail(ERROR_ACCESS_DENIED);
        }
    }

    u32 cap = (u32)a[3];
    if (!a[2] || !cap) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(a[2], (u64)cap * (wide ? 2ull : 1ull), 1)) {
        return fail(ERROR_NOACCESS);
    }

    const char *src = NULL;
    const char *bn = NULL;

    if (!a[1]) {
        src = g_nmods > 0 ? g_mods[0].name : (g_proc ? g_proc->name : "");
    } else if (builtin_handle(a[1], &bn) >= 0 && bn) {
        src = bn;
    } else {
        Module *m = pe_mod_by_base(a[1]);
        if (!m) {
            return fail(ERROR_INVALID_HANDLE);
        }

        src = m->name;
    }

    const char *base = src;
    for (const char *s = src; *s; s++) {
        if (*s == '\\' || *s == '/' || *s == ':') {
            base = s + 1;
        }
    }

    u32 n = (u32)kstrlen(base);
    if (n >= cap) {
        n = cap - 1;
    }

    if (wide) {
        u16 *out = (u16 *)a[2];
        for (u32 i = 0; i < n; i++) {
            out[i] = (u8)base[i];
        }
        out[n] = 0;
    } else {
        memcpy((void *)a[2], base, n);
        ((char *)a[2])[n] = 0;
    }

    return n;
}

u64 GetModuleBaseNameA(u64 *a) { return get_mod_basename(a, 0); }
u64 GetModuleBaseNameW(u64 *a) { return get_mod_basename(a, 1); }

/* dbghelp.dll!UnDecorateSymbolName(name, outputString, maxStringLength, flags) */
u64 UnDecorateSymbolName(u64 *a)
{
    u32 cap = (u32)a[2];
    if (!a[0] || !a[1] || !cap || !uok(a[1], cap, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    char tmp[256];

    i64 len = ucopy(a[0], 0, tmp, sizeof tmp);
    if (len < 0) {
        return fail(ERROR_NOACCESS);
    }

    u32 n = (u32)len;
    if (n >= cap) {
        n = cap - 1;
    }

    memcpy((void *)a[1], tmp, n);
    ((char *)a[1])[n] = 0;
    return n;
}

/* iphlpapi.dll: NotifyIpInterfaceChange / CancelMibChangeNotify2 / GetBestRoute2 */
u64 NotifyIpInterfaceChange(u64 *a)
{
    if (!a[4] || !uok(a[4], 8, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    *(u64 *)a[4] = 0x64400ull;
    return NO_ERROR;
}

u64 CancelMibChangeNotify2(u64 *a)
{
    (void)a;
    return 0;
}

/* ole32.dll: CoRegisterClassObject / CoResumeClassObjects / CoRevokeClassObject */
u64 CoRegisterClassObject(u64 *a)
{
    if (a[4] && uok(a[4], 4, 1)) {
        *(u32 *)a[4] = 1u;
    }

    return S_OK;
}

u64 CoResumeClassObjects(u64 *a)
{
    (void)a;
    return 0;
}
u64 CoRevokeClassObject(u64 *a)
{
    (void)a;
    return 0;
}

/* rpcrt4.dll!UuidFromStringA/W("xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", UUID *) */
static int hex_nibble(u16 c)
{
    if (c >= '0' && c <= '9') {
        return (int)(c - '0');
    }

    if (c >= 'a' && c <= 'f') {
        return (int)(c - 'a' + 10);
    }

    if (c >= 'A' && c <= 'F') {
        return (int)(c - 'A' + 10);
    }

    return -1;
}

static u64 uuid_from_str(u64 *a, int wide)
{
    if (!a[1] || !uok(a[1], 16, 1)) {
        return RPC_S_INVALID_STRING_UUID;
    }

    if (!a[0]) {
        memset((void *)a[1], 0, 16);
        return 0;
    }

    char s[40];

    i64 len = ucopy(a[0], wide, s, sizeof s);
    if (len != 36 || s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') {
        return RPC_S_INVALID_STRING_UUID;
    }

    static const int byte_pos[16] = {
        6,  4,  2,  0,                 /* Data1 LE */
        11, 9,                         /* Data2 LE */
        16, 14,                        /* Data3 LE */
        19, 21, 24, 26, 28, 30, 32, 34 /* Data4 BE */
    };
    u8 out[16];
    for (int i = 0; i < 16; i++) {
        int hi = hex_nibble((u8)s[byte_pos[i]]);

        int lo = hex_nibble((u8)s[byte_pos[i] + 1]);
        if (hi < 0 || lo < 0) {
            return RPC_S_INVALID_STRING_UUID;
        }

        out[i] = (u8)((hi << 4) | lo);
    }
    memcpy((void *)a[1], out, 16);
    return RPC_S_OK;
}

u64 UuidFromStringA(u64 *a) { return uuid_from_str(a, 0); }
u64 UuidFromStringW(u64 *a) { return uuid_from_str(a, 1); }

/* shell32.dll: Set/GetCurrentProcessExplicitAppUserModelID */
static u16 s_app_user_model_id[128];
static u32 s_app_user_model_pid;

u64 SetCurrentProcessExplicitAppUserModelID(u64 *a)
{
    if (!a[0]) {
        return E_INVALIDARG;
    }

    i64 n = ulen(a[0], 1, 127);
    if (n < 0) {
        return E_INVALIDARG;
    }

    if (n > 127) {
        n = 127;
    }

    if (n > 0) {
        memcpy(s_app_user_model_id, (const void *)a[0], (usize)n * 2);
    }

    s_app_user_model_id[n] = 0;
    s_app_user_model_pid = g_proc ? g_proc->pid : 0;
    return S_OK;
}

u64 GetCurrentProcessExplicitAppUserModelID(u64 *a)
{
    if (!a[0] || !uok(a[0], 8, 1)) {
        return E_INVALIDARG;
    }

    *(u64 *)a[0] = 0;

    if (!g_proc || s_app_user_model_pid != g_proc->pid || !s_app_user_model_id[0]) {
        return E_FAIL;
    }

    u32 n = 0;
    while (s_app_user_model_id[n] && n < 127) {
        n++;
    }
    u64 bytes = ((u64)n + 1) * 2ull;

    u64 p = heap_alloc(bytes, 0);
    if (!p) {
        return E_OUTOFMEMORY;
    }

    memcpy((void *)p, s_app_user_model_id, (usize)bytes);
    *(u64 *)a[0] = p;
    return S_OK;
}

/* powrprof.dll: PowerRegisterSuspendResumeNotification(Flags, Recipient, RegistrationHandle) */
u64 PowerRegisterSuspendResumeNotification(u64 *a)
{
    if (!a[2] || !uok(a[2], 8, 1)) {
        return ERROR_INVALID_PARAMETER;
    }

    *(u64 *)a[2] = 0x64500ull;
    return ERROR_SUCCESS;
}

u64 PowerUnregisterSuspendResumeNotification(u64 *a)
{
    (void)a;
    return 0;
}

/* kernel32.dll: SetThreadDescription / GetThreadDescription / IsProcessInJob */
u64 SetThreadDescription(u64 *a)
{
    (void)a;
    return S_OK;
}

u64 GetThreadDescription(u64 *a)
{
    if (!a[1] || !uok(a[1], 8, 1)) {
        return E_INVALIDARG;
    }

    u64 p = heap_alloc(2, HEAP_ZERO_MEMORY);
    if (!p) {
        return E_OUTOFMEMORY;
    }

    *(u64 *)a[1] = p;
    return S_OK;
}

u64 IsProcessInJob(u64 *a)
{
    if (!a[2] || !uok(a[2], 4, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    *(u32 *)a[2] = 0;
    return 1;
}

u64 RegCreateKeyTransactedW(u64 *a) { return RegCreateKeyExW(a); }
u64 RegOpenKeyTransactedW(u64 *a) { return RegOpenKeyExW(a); }
u64 CertDuplicateHandle(u64 *a) { return a[0]; }
u64 CertCompareCertificate(u64 *a) { return (a[1] && a[1] == a[2]) ? 1 : 0; }

/* user32.dll: DPI awareness contexts & CharPrevExA */
u64 GetDpiAwarenessContextStub(u64 *a)
{
    (void)a;
    return (u64)(i64)DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE;
}
u64 AreDpiAwarenessContextsEqual(u64 *a) { return a[0] == a[1] ? 1 : 0; }
u64 IsValidDpiAwarenessContext(u64 *a)
{
    i64 v = (i64)a[0];
    return (v >= DPI_AWARENESS_CONTEXT_UNAWARE_GDISCALED && v <= DPI_AWARENESS_CONTEXT_UNAWARE) ? 1
                                                                                                : 0;
}
u64 SetProcessDpiAwarenessContext(u64 *a)
{
    i64 v = (i64)a[0];
    return (v >= DPI_AWARENESS_CONTEXT_UNAWARE_GDISCALED && v <= DPI_AWARENESS_CONTEXT_UNAWARE)
               ? 1
               : fail(ERROR_INVALID_PARAMETER);
}
u64 CharPrevExA(u64 *a) { return a[2] > a[1] ? a[2] - 1 : a[1]; }

/* advapi32.dll: PrivilegeCheck(ClientToken, RequiredPrivileges, pfResult).
   PetraOS grants no Windows token privileges: report FALSE when any privilege is required. */
u64 PrivilegeCheck(u64 *a)
{
    if (!token_handle_valid(a[0])) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (!a[1] || !a[2] || !uok(a[1], WIN_OFF(WinPrivilegeSet, privilege), 0) ||
        !uok(a[2], sizeof(u32), 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    const WinPrivilegeSet *ps = (const WinPrivilegeSet *)a[1];

    u32 cnt = ps->privilege_count;
    if (cnt > 1024u) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (cnt > 0) {
        u64 bytes = WIN_OFF(WinPrivilegeSet, privilege) + (u64)cnt * sizeof(WinLuidAndAttributes);
        if (!uok(a[1], bytes, 1)) {
            return fail(ERROR_NOACCESS);
        }

        WinLuidAndAttributes *privs =
            (WinLuidAndAttributes *)(a[1] + WIN_OFF(WinPrivilegeSet, privilege));
        for (u32 i = 0; i < cnt; i++) {
            privs[i].attributes &= ~SE_PRIVILEGE_USED_FOR_ACCESS;
        }
        *(u32 *)a[2] = 0;
    } else {
        *(u32 *)a[2] = 1;
    }

    return 1;
}

/* authz.dll: used by Qt QFileInfo::permission() */
u64 AuthzInitializeResourceManager(u64 *a)
{
    if (!a[5] || !uok(a[5], 8, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    *(u64 *)a[5] = 0x64600ull;
    return 1;
}

u64 AuthzInitializeContextFrom(u64 *a)
{
    if (!a[6] || !uok(a[6], 8, 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    *(u64 *)a[6] = 0x64604ull;
    return 1;
}

static void td_read_wstr(u64 p, char *dst, usize cap)
{
    if (!cap) {
        return;
    }

    dst[0] = 0;

    if (IS_INTRESOURCE(p)) {
        return; /* NULL or MAKEINTRESOURCE */
    }

    i64 n = ucopy(p, 1, dst, cap);
    if (n < 0 && n != -2) {
        dst[0] = 0;
    }

    dst[cap - 1] = 0;
}

u64 TaskDialogIndirect(u64 *a)
{
    /* TASKDIALOGCONFIG is 1-byte packed (pshpack1.h, 160 bytes on x64):
       +0 cbSize, +20 dwFlags, +24 dwCommonButtons, +28 pszWindowTitle,
       +44 pszMainInstruction, +52 pszContent, +60 cButtons, +64 pButtons,
       +72 nDefaultButton, +76 cRadioButtons, +80 pRadioButtons,
       +88 nDefaultRadioButton. */
    u64 cfg = a[0];
    if (!cfg || !uok(cfg, WIN_OFF(WinTaskDialogConfig, num_radio_buttons), 0)) {
        return E_INVALIDARG;
    }

    u32 cb = *(const u32 *)(cfg + 0);
    if (cb < (u32)WIN_OFF(WinTaskDialogConfig, num_radio_buttons) || cb > 256 || !uok(cfg, cb, 0)) {
        return E_INVALIDARG;
    }

    u32 flags = *(const u32 *)(cfg + 20);

    /* Progress-bar and timer-driven task dialogs rely on pfCallback / TDM_CLICK_BUTTON
       to close; refuse them with E_NOTIMPL instead of blocking forever on screen. */
    if (flags & (TDF_SHOW_PROGRESS_BAR | TDF_SHOW_MARQUEE_PROGRESS_BAR | TDF_CALLBACK_TIMER)) {
        return E_NOTIMPL;
    }

    u32 common = *(const u32 *)(cfg + 24);
    u64 ptitle = *(const u64 *)(cfg + 28);
    u64 pinstr = *(const u64 *)(cfg + 44);
    u64 pcont = *(const u64 *)(cfg + 52);
    u32 cbtns = *(const u32 *)(cfg + 60);
    u64 pbtns = *(const u64 *)(cfg + 64);
    i32 def_id = *(const i32 *)(cfg + 72);

    i32 def_rad = (cb >= (u32)WIN_OFF(WinTaskDialogConfig, verification_text))
                      ? *(const i32 *)(cfg + WIN_OFF(WinTaskDialogConfig, default_radio_button))
                      : 0;
    if (def_rad == 0 && !(flags & TDF_NO_DEFAULT_RADIO_BUTTON) &&
        cb >= (u32)WIN_OFF(WinTaskDialogConfig, default_radio_button)) {
        u32 crads = *(const u32 *)(cfg + WIN_OFF(WinTaskDialogConfig, num_radio_buttons));

        u64 prads = *(const u64 *)(cfg + 80);
        if (crads > 0 && prads && uok(prads, sizeof(WinTaskDialogButton), 0)) {
            def_rad = *(const i32 *)(prads + 0);
        }
    }

    char title[128], instr[384], cont[640], body[1024];
    td_read_wstr(ptitle, title, sizeof title);

    if (!title[0]) {
        kstrlcpy(title, "Dialog", sizeof title);
    }

    td_read_wstr(pinstr, instr, sizeof instr);
    td_read_wstr(pcont, cont, sizeof cont);

    if (instr[0] && cont[0]) {
        ksnprintf(body, sizeof body, "%s\n\n%s", instr, cont);
    } else if (instr[0]) {
        kstrlcpy(body, instr, sizeof body);
    } else {
        kstrlcpy(body, cont, sizeof body);
    }

    int ids[6];
    char lblbuf[6][48];
    const char *lbls[6];
    int nbtn = 0;

    if (cbtns && pbtns) {
        u32 lim = cbtns > 6u ? 6u : cbtns;
        if (uok(pbtns, (u64)lim * sizeof(WinTaskDialogButton), 0)) {
            for (u32 i = 0; i < lim && nbtn < 6; i++) {
                u64 bp = pbtns + (u64)i * sizeof(WinTaskDialogButton);
                i32 bid = *(const i32 *)(bp + 0);
                u64 btxt = *(const u64 *)(bp + 4);
                td_read_wstr(btxt, lblbuf[nbtn], sizeof lblbuf[nbtn]);

                if (!lblbuf[nbtn][0]) {
                    ksnprintf(lblbuf[nbtn], sizeof lblbuf[nbtn], "Button %d", bid);
                }

                ids[nbtn] = bid;
                lbls[nbtn] = lblbuf[nbtn];
                nbtn++;
            }
        }
    }

    static const struct {
        u32 bit;
        int id;
        const char *lbl;
    } k_common[] = {
        {TDCBF_OK_BUTTON, IDOK, "OK"},          {TDCBF_YES_BUTTON, IDYES, "Yes"},
        {TDCBF_NO_BUTTON, IDNO, "No"},          {TDCBF_CANCEL_BUTTON, IDCANCEL, "Cancel"},
        {TDCBF_RETRY_BUTTON, IDRETRY, "Retry"}, {TDCBF_CLOSE_BUTTON, IDCLOSE, "Close"},
    };
    for (usize i = 0; i < sizeof k_common / sizeof k_common[0] && nbtn < 6; i++) {
        if (common & k_common[i].bit) {
            ids[nbtn] = k_common[i].id;
            lbls[nbtn] = k_common[i].lbl;
            nbtn++;
        }
    }

    if (!nbtn) {
        ids[0] = IDOK;
        lbls[0] = "OK";
        nbtn = 1;
    }

    if (!g_gui) {
        return E_FAIL; /* desktop not active */
    }

    int allow_cancel = (flags & TDF_ALLOW_DIALOG_CANCELLATION) != 0;

    int res = gui_msgbox_ex(title, body, ids, lbls, nbtn, def_id, allow_cancel, g_proc);
    if (!res) {
        return E_FAIL; /* dialog could not be shown */
    }

    if (a[1] && uok(a[1], 4, 1)) {
        *(i32 *)a[1] = res;
    }

    if (a[2] && uok(a[2], 4, 1)) {
        *(i32 *)a[2] = def_rad;
    }

    if (a[3] && uok(a[3], 4, 1)) {
        *(u32 *)a[3] = (flags & TDF_VERIFICATION_FLAG_CHECKED) ? 1u : 0u;
    }

    return S_OK;
}

u64 AuthzAccessCheck(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

extern void file32_dir_watch_notify(const char *full_path, u32 action);

static u64 sh_create_dir_ex(u64 ppath, int wide)
{
    char raw[VFS_PATH], full[VFS_PATH];

    if (!ppath || ucopy(ppath, wide, raw, sizeof raw) <= 0) {
        return ERROR_INVALID_PARAMETER;
    }

    if (!vfs_full(raw, full)) {
        return ERROR_BAD_PATHNAME;
    }

    FsStat st;

    if (vfs_stat(full, &st) == FS_OK) {
        return ERROR_ALREADY_EXISTS;
    }

    usize len = kstrlen(full);
    char cur[VFS_PATH];
    kstrlcpy(cur, full, sizeof cur);
    for (usize i = 3; i < len; i++) {
        if (cur[i] == '\\') {
            cur[i] = 0;

            if (vfs_mkdir(cur) == FS_OK) {
                file32_dir_watch_notify(cur, FILE_ACTION_ADDED);
            }

            cur[i] = '\\';
        }
    }

    int e = vfs_mkdir(full);
    if (e == FS_OK) {
        file32_dir_watch_notify(full, FILE_ACTION_ADDED);
        return ERROR_SUCCESS;
    }

    if (e == FS_EEXIST) {
        return ERROR_ALREADY_EXISTS;
    }

    return ERROR_ACCESS_DENIED;
}

u64 SHCreateDirectoryExW(u64 *a) { return sh_create_dir_ex(a[1], 1); }
u64 SHCreateDirectoryExA(u64 *a) { return sh_create_dir_ex(a[1], 0); }
u64 SHCreateDirectory(u64 *a) { return sh_create_dir_ex(a[1], 1); }
