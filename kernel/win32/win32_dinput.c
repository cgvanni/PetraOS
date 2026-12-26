/* win32_dinput.c -- DirectInput 8 COM implementation (IDirectInput8A/W +
 * IDirectInputDevice8A/W for keyboard and mouse), supporting both x64 and WoW64 x86.
 */
#include "win32_int.h"
#include "gui.h"

#define DI_OK                  0ull
#define DIERR_INVALIDPARAM     0x80070057ull
#define DIERR_OUTOFMEMORY      0x8007000Eull
#define DIERR_OBJECTNOTFOUND   0x80070002ull
#define DIERR_UNSUPPORTED      0x80004001ull   /* E_NOTIMPL */
#define E_NOINTERFACE          0x80004002ull
#define E_POINTER              0x80004003ull

#define DIDEVCAPS_DX3_SIZE     24u
#define DIDEVCAPS_SIZE         44u

#define DI_KIND_ROOT   1u
#define DI_KIND_KBD    2u
#define DI_KIND_MOUSE  3u

#define MAX_DI_OBJS    64

/* GUID_SysMouse    = {6F1D2B60-D5A0-11CF-BFC7-444553540000} */
static const u8 K_GUID_SYSMOUSE[16] = {
    0x60,0x2B,0x1D,0x6F, 0xA0,0xD5, 0xCF,0x11, 0xBF,0xC7, 0x44,0x45,0x53,0x54,0x00,0x00
};
/* GUID_SysKeyboard = {6F1D2B61-D5A0-11CF-BFC7-444553540000} */
static const u8 K_GUID_SYSKEYBOARD[16] = {
    0x61,0x2B,0x1D,0x6F, 0xA0,0xD5, 0xCF,0x11, 0xBF,0xC7, 0x44,0x45,0x53,0x54,0x00,0x00
};

static const u8 K_IID_DI_IUNKNOWN[16] = {
    0x00,0x00,0x00,0x00, 0x00,0x00, 0x00,0x00, 0xC0,0x00, 0x00,0x00,0x00,0x00,0x00,0x46
};
/* IID_IDirectInput8A = {BF798030-483A-4DA2-AA99-5D64ED369700}, 8W = {BF798031-...} */
static const u8 K_IID_IDIRECTINPUT8A[16] = {
    0x30,0x80,0x79,0xBF, 0x3A,0x48, 0xA2,0x4D, 0xAA,0x99, 0x5D,0x64,0xED,0x36,0x97,0x00
};
/* IID_IDirectInputDevice8A = {54D41080-DC15-4833-A41B-748F73A38179}, 8W = {54D41081-...} */
static const u8 K_IID_IDIRECTINPUTDEV8A[16] = {
    0x80,0x10,0xD4,0x54, 0x15,0xDC, 0x33,0x48, 0xA4,0x1B, 0x74,0x8F,0x73,0xA3,0x81,0x79
};

/* User-space COM object header: idx at +8 and gen at +12 on both x64 and x86. */
typedef struct DiComObj64 {
    u64 vtbl;
    u32 idx;
    u32 gen;
    u64 slots[32];
} DiComObj64;

typedef struct DiComObj32 {
    u32 vtbl;
    u32 pad;
    u32 idx;
    u32 gen;
    u32 slots[32];
} DiComObj32;

typedef struct DiKernObj {
    int      used;
    u32      gen;
    Process *owner;
    u32      kind;
    u32      refcnt;
    u64      user_va;
    int      has_mouse_base;
    i64      last_rx;
    i64      last_ry;
    i64      last_rz;
} DiKernObj;

static DiKernObj s_di_objs[MAX_DI_OBJS];
static u32       s_di_gen = 1;

/* DirectInput DIK_* scancode (0..255) -> Win32 VK_* virtual key code */
static const u8 k_dik_to_vk[256] = {
    [0x01] = 0x1B, /* DIK_ESCAPE     -> VK_ESCAPE */
    [0x02] = '1',  [0x03] = '2',  [0x04] = '3',  [0x05] = '4',  [0x06] = '5',
    [0x07] = '6',  [0x08] = '7',  [0x09] = '8',  [0x0A] = '9',  [0x0B] = '0',
    [0x0C] = 0xBD, /* DIK_MINUS      -> VK_OEM_MINUS */
    [0x0D] = 0xBB, /* DIK_EQUALS     -> VK_OEM_PLUS */
    [0x0E] = 0x08, /* DIK_BACK       -> VK_BACK */
    [0x0F] = 0x09, /* DIK_TAB        -> VK_TAB */
    [0x10] = 'Q',  [0x11] = 'W',  [0x12] = 'E',  [0x13] = 'R',  [0x14] = 'T',
    [0x15] = 'Y',  [0x16] = 'U',  [0x17] = 'I',  [0x18] = 'O',  [0x19] = 'P',
    [0x1A] = 0xDB, /* DIK_LBRACKET   -> VK_OEM_4 */
    [0x1B] = 0xDD, /* DIK_RBRACKET   -> VK_OEM_6 */
    [0x1C] = 0x0D, /* DIK_RETURN     -> VK_RETURN */
    [0x1D] = 0x11, /* DIK_LCONTROL   -> VK_CONTROL */
    [0x1E] = 'A',  [0x1F] = 'S',  [0x20] = 'D',  [0x21] = 'F',  [0x22] = 'G',
    [0x23] = 'H',  [0x24] = 'J',  [0x25] = 'K',  [0x26] = 'L',
    [0x27] = 0xBA, /* DIK_SEMICOLON  -> VK_OEM_1 */
    [0x28] = 0xDE, /* DIK_APOSTROPHE -> VK_OEM_7 */
    [0x29] = 0xC0, /* DIK_GRAVE      -> VK_OEM_3 */
    [0x2A] = 0x10, /* DIK_LSHIFT     -> VK_SHIFT */
    [0x2B] = 0xDC, /* DIK_BACKSLASH  -> VK_OEM_5 */
    [0x2C] = 'Z',  [0x2D] = 'X',  [0x2E] = 'C',  [0x2F] = 'V',  [0x30] = 'B',
    [0x31] = 'N',  [0x32] = 'M',
    [0x33] = 0xBC, /* DIK_COMMA      -> VK_OEM_COMMA */
    [0x34] = 0xBE, /* DIK_PERIOD     -> VK_OEM_PERIOD */
    [0x35] = 0xBF, /* DIK_SLASH      -> VK_OEM_2 */
    [0x36] = 0x10, /* DIK_RSHIFT     -> VK_SHIFT */
    [0x37] = 0x6A, /* DIK_MULTIPLY   -> VK_MULTIPLY */
    [0x38] = 0x12, /* DIK_LMENU      -> VK_MENU */
    [0x39] = 0x20, /* DIK_SPACE      -> VK_SPACE */
    [0x3A] = 0x14, /* DIK_CAPITAL    -> VK_CAPITAL */
    [0x3B] = 0x70, [0x3C] = 0x71, [0x3D] = 0x72, [0x3E] = 0x73, [0x3F] = 0x74,
    [0x40] = 0x75, [0x41] = 0x76, [0x42] = 0x77, [0x43] = 0x78, [0x44] = 0x79,
    [0x45] = 0x90, /* DIK_NUMLOCK */
    [0x46] = 0x91, /* DIK_SCROLL */
    [0x47] = 0x67, [0x48] = 0x68, [0x49] = 0x69, [0x4A] = 0x6D,
    [0x4B] = 0x64, [0x4C] = 0x65, [0x4D] = 0x66, [0x4E] = 0x6B,
    [0x4F] = 0x61, [0x50] = 0x62, [0x51] = 0x63, [0x52] = 0x60, [0x53] = 0x6E,
    [0x57] = 0x7A, /* DIK_F11 */
    [0x58] = 0x7B, /* DIK_F12 */
    [0x9C] = 0x0D, /* DIK_NUMPADENTER -> VK_RETURN */
    [0x9D] = 0x11, /* DIK_RCONTROL    -> VK_CONTROL */
    [0xB5] = 0x6F, /* DIK_DIVIDE      -> VK_DIVIDE */
    [0xB8] = 0x12, /* DIK_RMENU       -> VK_MENU */
    [0xC5] = 0x13, /* DIK_PAUSE       -> VK_PAUSE */
    [0xC7] = 0x24, /* DIK_HOME        -> VK_HOME */
    [0xC8] = 0x26, /* DIK_UP          -> VK_UP */
    [0xC9] = 0x21, /* DIK_PRIOR       -> VK_PRIOR */
    [0xCB] = 0x25, /* DIK_LEFT        -> VK_LEFT */
    [0xCD] = 0x27, /* DIK_RIGHT       -> VK_RIGHT */
    [0xCF] = 0x23, /* DIK_END         -> VK_END */
    [0xD0] = 0x28, /* DIK_DOWN        -> VK_DOWN */
    [0xD1] = 0x22, /* DIK_NEXT        -> VK_NEXT */
    [0xD2] = 0x2D, /* DIK_INSERT      -> VK_INSERT */
    [0xD3] = 0x2E, /* DIK_DELETE      -> VK_DELETE */
};

static void di_set_slot(u64 mem, int idx, u64 fn_va)
{
    if (IS_WOW64) {
        DiComObj32 *o = (DiComObj32 *)mem;
        o->slots[idx] = (u32)fn_va;
    } else {
        DiComObj64 *o = (DiComObj64 *)mem;
        o->slots[idx] = fn_va;
    }
}

/* 1 if `iid` is IUnknown or the A or W form of `iid_a` (they differ in the lowest bit). */
static int di_iid_match(const u8 iid[16], const u8 iid_a[16])
{
    if (memcmp(iid, K_IID_DI_IUNKNOWN, 16) == 0) return 1;
    return (iid[0] & 0xFEu) == iid_a[0] && memcmp(iid + 1, iid_a + 1, 15) == 0;
}

static DiKernObj *di_alloc(u32 kind, u64 *out_va)
{
    int slot = -1;
    for (int i = 0; i < MAX_DI_OBJS; i++) {
        if (!s_di_objs[i].used) { slot = i; break; }
    }
    if (slot < 0) return NULL;

    u64 sz = IS_WOW64 ? sizeof(DiComObj32) : sizeof(DiComObj64);
    u64 mem = heap_alloc(sz, HEAP_ZERO_MEMORY);
    if (!mem) return NULL;

    u32 gen = s_di_gen++;
    if (!s_di_gen) s_di_gen = 1;

    DiKernObj *ko = &s_di_objs[slot];
    memset(ko, 0, sizeof *ko);
    ko->used    = 1;
    ko->gen     = gen;
    ko->owner   = g_proc;
    ko->kind    = kind;
    ko->refcnt  = 1;
    ko->user_va = mem;

    if (IS_WOW64) {
        DiComObj32 *o = (DiComObj32 *)mem;
        o->vtbl = (u32)(mem + 16);
        o->idx  = (u32)slot;
        o->gen  = gen;
    } else {
        DiComObj64 *o = (DiComObj64 *)mem;
        o->vtbl = mem + 16;
        o->idx  = (u32)slot;
        o->gen  = gen;
    }

    di_set_slot(mem, 0, builtin_fn(-1, "_PetraDiQI"));
    di_set_slot(mem, 1, builtin_fn(-1, "_PetraDiAddRef"));
    di_set_slot(mem, 2, builtin_fn(-1, "_PetraDiRelease"));

    if (out_va) *out_va = mem;
    return ko;
}

static DiKernObj *di_lookup(u64 va)
{
    if (!va || !uok(va, 16, 0)) return NULL;
    u32 idx = *(const u32 *)(va + 8);
    u32 gen = *(const u32 *)(va + 12);
    if (idx >= MAX_DI_OBJS || !gen) return NULL;
    DiKernObj *ko = &s_di_objs[idx];
    if (!ko->used || ko->gen != gen || ko->owner != g_proc || ko->user_va != va)
        return NULL;
    return ko;
}

static void di_write_ptr(u64 dst, u64 val)
{
    if (IS_WOW64) {
        if (uok(dst, 4, 1)) *(u32 *)dst = (u32)val;
    } else {
        if (uok(dst, 8, 1)) *(u64 *)dst = val;
    }
}

u64 di_qi(u64 *a) /* (this, riid, ppv) */
{
    if (!a[1] || !uok(a[1], 16, 0) || !a[2]) return E_POINTER;
    u8 iid[16];
    memcpy(iid, (const void *)a[1], 16);
    di_write_ptr(a[2], 0);
    DiKernObj *ko = di_lookup(a[0]);
    if (!ko || !di_iid_match(iid, ko->kind == DI_KIND_ROOT ? K_IID_IDIRECTINPUT8A
                                                           : K_IID_IDIRECTINPUTDEV8A))
        return E_NOINTERFACE;
    ko->refcnt++;
    di_write_ptr(a[2], ko->user_va);
    return DI_OK;
}

u64 di_addref(u64 *a) /* (this) */
{
    DiKernObj *ko = di_lookup(a[0]);
    if (!ko) return 0;
    return ++ko->refcnt;
}

u64 di_release(u64 *a) /* (this) */
{
    DiKernObj *ko = di_lookup(a[0]);
    if (!ko) return 0;
    if (ko->refcnt > 1) return --ko->refcnt;
    u64 va = ko->user_va;
    memset(ko, 0, sizeof *ko);
    if (va) heap_free(va);
    return 0;
}

u64 di_ok(u64 *a) { (void)a; return DI_OK; }

/* CreateEffect: no device has force feedback, and the caller gets no object. */
u64 di_create_effect(u64 *a) /* (this, rguid, lpeff, ppdeff, punkOuter) */
{
    if (a[3]) di_write_ptr(a[3], 0);
    return DIERR_UNSUPPORTED;
}

u64 di_create_device(u64 *a) /* (this, rguid, lplpDirectInputDevice, pUnkOuter) */
{
    if (!a[2]) return E_POINTER;
    di_write_ptr(a[2], 0);
    DiKernObj *root = di_lookup(a[0]);
    if (!root || root->kind != DI_KIND_ROOT) return DIERR_INVALIDPARAM;
    if (!a[1] || !uok(a[1], 16, 0)) return DIERR_INVALIDPARAM;

    u8 guid[16];
    memcpy(guid, (const void *)a[1], 16);
    u32 kind = DI_KIND_KBD;
    if (memcmp(guid, K_GUID_SYSMOUSE, 16) == 0)
        kind = DI_KIND_MOUSE;
    else if (memcmp(guid, K_GUID_SYSKEYBOARD, 16) == 0)
        kind = DI_KIND_KBD;
    else
        return DIERR_OBJECTNOTFOUND;

    u64 mem = 0;
    DiKernObj *dev = di_alloc(kind, &mem);
    if (!dev) return DIERR_OUTOFMEMORY;

    if (kind == DI_KIND_MOUSE) {
        wm_raw_mouse_totals(&dev->last_rx, &dev->last_ry, &dev->last_rz);
        dev->has_mouse_base = 1;
    }

    u64 ok1 = builtin_fn(-1, "_PetraDiOk1");
    u64 ok2 = builtin_fn(-1, "_PetraDiOk2");
    u64 ok3 = builtin_fn(-1, "_PetraDiOk3");
    u64 ok4 = builtin_fn(-1, "_PetraDiOk4");
    u64 ok5 = builtin_fn(-1, "_PetraDiOk5");

    di_set_slot(mem, 3,  builtin_fn(-1, "_PetraDiGetCaps"));     /* GetCapabilities(2) */
    di_set_slot(mem, 4,  ok4);                                   /* EnumObjects(4) */
    di_set_slot(mem, 5,  ok3);                                   /* GetProperty(3) */
    di_set_slot(mem, 6,  ok3);                                   /* SetProperty(3) */
    di_set_slot(mem, 7,  ok1);                                   /* Acquire(1) */
    di_set_slot(mem, 8,  ok1);                                   /* Unacquire(1) */
    di_set_slot(mem, 9,  builtin_fn(-1, "_PetraDiGetState"));    /* GetDeviceState(3) */
    di_set_slot(mem, 10, builtin_fn(-1, "_PetraDiGetData"));     /* GetDeviceData(5) */
    di_set_slot(mem, 11, ok2);                                   /* SetDataFormat(2) */
    di_set_slot(mem, 12, ok2);                                   /* SetEventNotification(2) */
    di_set_slot(mem, 13, ok3);                                   /* SetCooperativeLevel(3) */
    di_set_slot(mem, 14, ok4);                                   /* GetObjectInfo(4) */
    di_set_slot(mem, 15, ok2);                                   /* GetDeviceInfo(2) */
    di_set_slot(mem, 16, ok3);                                   /* RunControlPanel(3) */
    di_set_slot(mem, 17, ok4);                                   /* Initialize(4) */
    di_set_slot(mem, 18, builtin_fn(-1, "_PetraDiNoEffect"));   /* CreateEffect(5): no force feedback */
    di_set_slot(mem, 19, ok4);                                   /* EnumEffects(4) */
    di_set_slot(mem, 20, ok3);                                   /* GetEffectInfo(3) */
    di_set_slot(mem, 21, ok2);                                   /* GetForceFeedbackState(2) */
    di_set_slot(mem, 22, ok2);                                   /* SendForceFeedbackCommand(2) */
    di_set_slot(mem, 23, ok4);                                   /* EnumCreatedEffectObjects(4) */
    di_set_slot(mem, 24, ok2);                                   /* Escape(2) */
    di_set_slot(mem, 25, ok1);                                   /* Poll(1) */
    di_set_slot(mem, 26, ok5);                                   /* SendDeviceData(5) */
    di_set_slot(mem, 27, ok5);                                   /* EnumEffectsInFile(5) */
    di_set_slot(mem, 28, ok5);                                   /* WriteEffectToFile(5) */
    di_set_slot(mem, 29, ok4);                                   /* BuildActionMap(4) */
    di_set_slot(mem, 30, ok4);                                   /* SetActionMap(4) */
    di_set_slot(mem, 31, ok2);                                   /* GetImageInfo(2) */

    di_write_ptr(a[2], mem);
    return DI_OK;
}

u64 di_get_caps(u64 *a) /* (this, lpDIDevCaps) */
{
    DiKernObj *ko = di_lookup(a[0]);
    if (!ko || !a[1] || !uok(a[1], 4, 0)) return DIERR_INVALIDPARAM;
    u32 sz = *(const u32 *)a[1];
    if (sz != DIDEVCAPS_SIZE && sz != DIDEVCAPS_DX3_SIZE) return DIERR_INVALIDPARAM;
    if (!uok(a[1], sz, 1)) return DIERR_INVALIDPARAM;
    memset((void *)a[1], 0, sz);
    *(u32 *)(a[1] + 0) = sz;
    *(u32 *)(a[1] + 4) = 0x00000001u; /* DIDC_ATTACHED */
    *(u32 *)(a[1] + 8) = (ko->kind == DI_KIND_MOUSE) ? 0x00000212u : 0x00000413u;
    return DI_OK;
}

u64 di_get_device_state(u64 *a) /* (this, cbData, lpvData) */
{
    DiKernObj *ko = di_lookup(a[0]);
    u32 cb = (u32)a[1];
    u64 dst = a[2];
    if (!ko || !cb || !dst || !uok(dst, cb, 1)) return DIERR_INVALIDPARAM;

    /* Input meant for another process is not reported: like raw input, a device
       reads as idle unless a window of the caller has the focus. */
    int focused = gui32_proc_focused();
    u8 ks[256];
    if (focused) wm_key_snapshot(ks);
    else         memset(ks, 0, sizeof ks);
    memset((void *)dst, 0, cb);

    if (ko->kind == DI_KIND_KBD) {
        u8 *out = (u8 *)dst;
        u32 lim = cb < 256u ? cb : 256u;
        for (u32 dik = 0; dik < lim; dik++) {
            u8 vk = k_dik_to_vk[dik];
            if (vk && (ks[vk] & 0x80u))
                out[dik] = 0x80u;
        }
        return DI_OK;
    }

    if (ko->kind == DI_KIND_MOUSE && cb >= 16u) {
        i64 rx = 0, ry = 0, rz = 0;
        wm_raw_mouse_totals(&rx, &ry, &rz);
        i32 dx = 0, dy = 0, dz = 0;
        if (focused && ko->has_mouse_base) {
            dx = (i32)(rx - ko->last_rx);
            dy = (i32)(ry - ko->last_ry);
            dz = (i32)(rz - ko->last_rz);
        }
        ko->last_rx = rx;
        ko->last_ry = ry;
        ko->last_rz = rz;
        ko->has_mouse_base = 1;

        *(i32 *)(dst + 0)  = dx;
        *(i32 *)(dst + 4)  = dy;
        *(i32 *)(dst + 8)  = dz;
        u8 *btn = (u8 *)(dst + 12);
        btn[0] = (ks[0x01] & 0x80u) ? 0x80u : 0u; /* VK_LBUTTON */
        btn[1] = (ks[0x02] & 0x80u) ? 0x80u : 0u; /* VK_RBUTTON */
        btn[2] = (ks[0x04] & 0x80u) ? 0x80u : 0u; /* VK_MBUTTON */
        btn[3] = (ks[0x05] & 0x80u) ? 0x80u : 0u; /* VK_XBUTTON1 */
        if (cb >= 20u)                            /* DIMOUSESTATE2: eight buttons */
            btn[4] = (ks[0x06] & 0x80u) ? 0x80u : 0u; /* VK_XBUTTON2 */
        return DI_OK;
    }

    return DI_OK;
}

u64 di_get_device_data(u64 *a) /* (this, cbObjectData, rgdod, pdwInOut, dwFlags) */
{
    if (a[3] && uok(a[3], 4, 1)) *(u32 *)a[3] = 0;
    return DI_OK;
}

/* dinput8.dll!DirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter) */
u64 DirectInput8Create(u64 *a)
{
    if (!a[3]) return E_POINTER;
    di_write_ptr(a[3], 0);
    if (!a[2] || !uok(a[2], 16, 0)) return DIERR_INVALIDPARAM;
    u8 iid[16];
    memcpy(iid, (const void *)a[2], 16);
    if (!di_iid_match(iid, K_IID_IDIRECTINPUT8A)) return E_NOINTERFACE;

    u64 mem = 0;
    if (!di_alloc(DI_KIND_ROOT, &mem)) return DIERR_OUTOFMEMORY;

    u64 ok2 = builtin_fn(-1, "_PetraDiOk2");
    u64 ok3 = builtin_fn(-1, "_PetraDiOk3");
    u64 ok4 = builtin_fn(-1, "_PetraDiOk4");
    u64 ok5 = builtin_fn(-1, "_PetraDiOk5");
    u64 ok6 = builtin_fn(-1, "_PetraDiOk6");

    di_set_slot(mem, 3,  builtin_fn(-1, "_PetraDiCreateDev")); /* CreateDevice(4) */
    di_set_slot(mem, 4,  ok5);                                 /* EnumDevices(5) */
    di_set_slot(mem, 5,  ok2);                                 /* GetDeviceStatus(2) */
    di_set_slot(mem, 6,  ok3);                                 /* RunControlPanel(3) */
    di_set_slot(mem, 7,  ok3);                                 /* Initialize(3) */
    di_set_slot(mem, 8,  ok4);                                 /* FindDevice(4) */
    di_set_slot(mem, 9,  ok6);                                 /* EnumDevicesBySemantics(6) */
    di_set_slot(mem, 10, ok5);                                 /* ConfigureDevices(5) */

    di_write_ptr(a[3], mem);
    return DI_OK;
}

void win32_dinput_proc_exit(Process *p)
{
    for (int i = 0; i < MAX_DI_OBJS; i++) {
        if (s_di_objs[i].used && s_di_objs[i].owner == p)
            memset(&s_di_objs[i], 0, sizeof s_di_objs[i]);
    }
}
