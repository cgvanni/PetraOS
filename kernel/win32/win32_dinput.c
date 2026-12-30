/* win32_dinput.c -- DirectInput 8 COM implementation (IDirectInput8A/W +
 * IDirectInputDevice8A/W for keyboard and mouse), supporting both x64 and WoW64 x86.
 */
#include "win32_int.h"
#include "gui.h"

#define DI_OK                0ull
#define DIERR_INVALIDPARAM   0x80070057ull
#define DIERR_OUTOFMEMORY    0x8007000Eull
#define DIERR_OBJECTNOTFOUND 0x80070002ull
#define DIERR_UNSUPPORTED    0x80004001ull /* E_NOTIMPL */

#define DIDEVCAPS_DX3_SIZE 24u
#define DIDEVCAPS_SIZE     44u
#define DIMOUSESTATE_SIZE  16u
#define DIMOUSESTATE2_SIZE 20u

/* DirectInput DIK_* scan codes not in win_const.h. */
#define DIK_2        0x03
#define DIK_3        0x04
#define DIK_4        0x05
#define DIK_5        0x06
#define DIK_6        0x07
#define DIK_7        0x08
#define DIK_8        0x09
#define DIK_9        0x0A
#define DIK_0        0x0B
#define DIK_Q        0x10
#define DIK_W        0x11
#define DIK_E        0x12
#define DIK_R        0x13
#define DIK_T        0x14
#define DIK_Y        0x15
#define DIK_U        0x16
#define DIK_I        0x17
#define DIK_O        0x18
#define DIK_P        0x19
#define DIK_A        0x1E
#define DIK_S        0x1F
#define DIK_D        0x20
#define DIK_F        0x21
#define DIK_G        0x22
#define DIK_H        0x23
#define DIK_J        0x24
#define DIK_K        0x25
#define DIK_L        0x26
#define DIK_Z        0x2C
#define DIK_X        0x2D
#define DIK_C        0x2E
#define DIK_V        0x2F
#define DIK_B        0x30
#define DIK_N        0x31
#define DIK_M        0x32
#define DIK_F2       0x3C
#define DIK_F3       0x3D
#define DIK_F4       0x3E
#define DIK_F5       0x3F
#define DIK_F6       0x40
#define DIK_F7       0x41
#define DIK_F8       0x42
#define DIK_F9       0x43
#define DIK_F10      0x44
#define DIK_NUMPAD8  0x48
#define DIK_NUMPAD9  0x49
#define DIK_SUBTRACT 0x4A
#define DIK_NUMPAD4  0x4B
#define DIK_NUMPAD5  0x4C
#define DIK_NUMPAD6  0x4D
#define DIK_ADD      0x4E
#define DIK_NUMPAD1  0x4F
#define DIK_NUMPAD2  0x50
#define DIK_NUMPAD3  0x51
#define DIK_NUMPAD0  0x52
#define DIK_DECIMAL  0x53

#define DI_KIND_ROOT  1u
#define DI_KIND_KBD   2u
#define DI_KIND_MOUSE 3u

#define MAX_DI_OBJS 64

/* GUID_SysMouse    = {6F1D2B60-D5A0-11CF-BFC7-444553540000} */
static const u8 K_GUID_SYSMOUSE[16] = {0x60, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11,
                                       0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
/* GUID_SysKeyboard = {6F1D2B61-D5A0-11CF-BFC7-444553540000} */
static const u8 K_GUID_SYSKEYBOARD[16] = {0x61, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11,
                                          0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};

static const u8 K_IID_DI_IUNKNOWN[16] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                         0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
/* IID_IDirectInput8A = {BF798030-483A-4DA2-AA99-5D64ED369700}, 8W = {BF798031-...} */
static const u8 K_IID_IDIRECTINPUT8A[16] = {0x30, 0x80, 0x79, 0xBF, 0x3A, 0x48, 0xA2, 0x4D,
                                            0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00};
/* IID_IDirectInputDevice8A = {54D41080-DC15-4833-A41B-748F73A38179}, 8W = {54D41081-...} */
static const u8 K_IID_IDIRECTINPUTDEV8A[16] = {0x80, 0x10, 0xD4, 0x54, 0x15, 0xDC, 0x33, 0x48,
                                               0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79};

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
    int used;
    u32 gen;
    Process *owner;
    u32 kind;
    u32 refcnt;
    u64 user_va;
    int has_mouse_base;
    i64 last_rx;
    i64 last_ry;
    i64 last_rz;
} DiKernObj;

static DiKernObj s_di_objs[MAX_DI_OBJS];
static u32 s_di_gen = 1;

/* DirectInput DIK_* scancode (0..255) -> Win32 VK_* virtual key code */
static const u8 k_dik_to_vk[256] = {
    [DIK_ESCAPE] = VK_ESCAPE,
    [DIK_1] = '1',
    [DIK_2] = '2',
    [DIK_3] = '3',
    [DIK_4] = '4',
    [DIK_5] = '5',
    [DIK_6] = '6',
    [DIK_7] = '7',
    [DIK_8] = '8',
    [DIK_9] = '9',
    [DIK_0] = '0',
    [DIK_MINUS] = VK_OEM_MINUS,
    [DIK_EQUALS] = VK_OEM_PLUS,
    [DIK_BACK] = VK_BACK,
    [DIK_TAB] = VK_TAB,
    [DIK_Q] = 'Q',
    [DIK_W] = 'W',
    [DIK_E] = 'E',
    [DIK_R] = 'R',
    [DIK_T] = 'T',
    [DIK_Y] = 'Y',
    [DIK_U] = 'U',
    [DIK_I] = 'I',
    [DIK_O] = 'O',
    [DIK_P] = 'P',
    [DIK_LBRACKET] = VK_OEM_4,
    [DIK_RBRACKET] = VK_OEM_6,
    [DIK_RETURN] = VK_RETURN,
    [DIK_LCONTROL] = VK_CONTROL,
    [DIK_A] = 'A',
    [DIK_S] = 'S',
    [DIK_D] = 'D',
    [DIK_F] = 'F',
    [DIK_G] = 'G',
    [DIK_H] = 'H',
    [DIK_J] = 'J',
    [DIK_K] = 'K',
    [DIK_L] = 'L',
    [DIK_SEMICOLON] = VK_OEM_1,
    [DIK_APOSTROPHE] = VK_OEM_7,
    [DIK_GRAVE] = VK_OEM_3,
    [DIK_LSHIFT] = VK_SHIFT,
    [DIK_BACKSLASH] = VK_OEM_5,
    [DIK_Z] = 'Z',
    [DIK_X] = 'X',
    [DIK_C] = 'C',
    [DIK_V] = 'V',
    [DIK_B] = 'B',
    [DIK_N] = 'N',
    [DIK_M] = 'M',
    [DIK_COMMA] = VK_OEM_COMMA,
    [DIK_PERIOD] = VK_OEM_PERIOD,
    [DIK_SLASH] = VK_OEM_2,
    [DIK_RSHIFT] = VK_SHIFT,
    [DIK_MULTIPLY] = VK_MULTIPLY,
    [DIK_LMENU] = VK_MENU,
    [DIK_SPACE] = VK_SPACE,
    [DIK_CAPITAL] = VK_CAPITAL,
    [DIK_F1] = VK_F1,
    [DIK_F2] = VK_F2,
    [DIK_F3] = VK_F3,
    [DIK_F4] = VK_F4,
    [DIK_F5] = VK_F5,
    [DIK_F6] = VK_F6,
    [DIK_F7] = VK_F7,
    [DIK_F8] = VK_F8,
    [DIK_F9] = VK_F9,
    [DIK_F10] = VK_F10,
    [DIK_NUMLOCK] = VK_NUMLOCK,
    [DIK_SCROLL] = VK_SCROLL,
    [DIK_NUMPAD7] = VK_NUMPAD7,
    [DIK_NUMPAD8] = VK_NUMPAD8,
    [DIK_NUMPAD9] = VK_NUMPAD9,
    [DIK_SUBTRACT] = VK_SUBTRACT,
    [DIK_NUMPAD4] = VK_NUMPAD4,
    [DIK_NUMPAD5] = VK_NUMPAD5,
    [DIK_NUMPAD6] = VK_NUMPAD6,
    [DIK_ADD] = VK_ADD,
    [DIK_NUMPAD1] = VK_NUMPAD1,
    [DIK_NUMPAD2] = VK_NUMPAD2,
    [DIK_NUMPAD3] = VK_NUMPAD3,
    [DIK_NUMPAD0] = VK_NUMPAD0,
    [DIK_DECIMAL] = VK_DECIMAL,
    [DIK_F11] = VK_F11,
    [DIK_F12] = VK_F12,
    [DIK_NUMPADENTER] = VK_RETURN,
    [DIK_RCONTROL] = VK_CONTROL,
    [DIK_DIVIDE] = VK_DIVIDE,
    [DIK_RMENU] = VK_MENU,
    [DIK_PAUSE] = VK_PAUSE,
    [DIK_HOME] = VK_HOME,
    [DIK_UP] = VK_UP,
    [DIK_PRIOR] = VK_PRIOR,
    [DIK_LEFT] = VK_LEFT,
    [DIK_RIGHT] = VK_RIGHT,
    [DIK_END] = VK_END,
    [DIK_DOWN] = VK_DOWN,
    [DIK_NEXT] = VK_NEXT,
    [DIK_INSERT] = VK_INSERT,
    [DIK_DELETE] = VK_DELETE,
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
    if (memcmp(iid, K_IID_DI_IUNKNOWN, 16) == 0) {
        return 1;
    }

    return (iid[0] & 0xFEu) == iid_a[0] && memcmp(iid + 1, iid_a + 1, 15) == 0;
}

static DiKernObj *di_alloc(u32 kind, u64 *out_va)
{
    int slot = -1;
    for (int i = 0; i < MAX_DI_OBJS; i++) {
        if (!s_di_objs[i].used) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        return NULL;
    }

    u64 sz = IS_WOW64 ? sizeof(DiComObj32) : sizeof(DiComObj64);

    u64 mem = heap_alloc(sz, HEAP_ZERO_MEMORY);
    if (!mem) {
        return NULL;
    }

    u32 gen = s_di_gen++;

    if (!s_di_gen) {
        s_di_gen = 1;
    }

    DiKernObj *ko = &s_di_objs[slot];
    memset(ko, 0, sizeof *ko);
    ko->used = 1;
    ko->gen = gen;
    ko->owner = g_proc;
    ko->kind = kind;
    ko->refcnt = 1;
    ko->user_va = mem;

    if (IS_WOW64) {
        DiComObj32 *o = (DiComObj32 *)mem;
        o->vtbl = (u32)(mem + 16);
        o->idx = (u32)slot;
        o->gen = gen;
    } else {
        DiComObj64 *o = (DiComObj64 *)mem;
        o->vtbl = mem + 16;
        o->idx = (u32)slot;
        o->gen = gen;
    }

    di_set_slot(mem, 0, builtin_fn(-1, "_PetraDiQI"));
    di_set_slot(mem, 1, builtin_fn(-1, "_PetraDiAddRef"));
    di_set_slot(mem, 2, builtin_fn(-1, "_PetraDiRelease"));

    if (out_va) {
        *out_va = mem;
    }

    return ko;
}

static DiKernObj *di_lookup(u64 va)
{
    if (!va || !uok(va, 16, 0)) {
        return NULL;
    }

    u32 idx = *(const u32 *)(va + 8);

    u32 gen = *(const u32 *)(va + 12);
    if (idx >= MAX_DI_OBJS || !gen) {
        return NULL;
    }

    DiKernObj *ko = &s_di_objs[idx];
    if (!ko->used || ko->gen != gen || ko->owner != g_proc || ko->user_va != va) {
        return NULL;
    }

    return ko;
}

static void di_write_ptr(u64 dst, u64 val)
{
    if (IS_WOW64) {
        if (uok(dst, 4, 1)) {
            *(u32 *)dst = (u32)val;
        }
    } else {
        if (uok(dst, 8, 1)) {
            *(u64 *)dst = val;
        }
    }
}

u64 di_qi(u64 *a) /* (this, riid, ppv) */
{
    if (!a[1] || !uok(a[1], 16, 0) || !a[2]) {
        return E_POINTER;
    }

    u8 iid[16];
    memcpy(iid, (const void *)a[1], 16);
    di_write_ptr(a[2], 0);

    DiKernObj *ko = di_lookup(a[0]);
    if (!ko || !di_iid_match(iid, ko->kind == DI_KIND_ROOT ? K_IID_IDIRECTINPUT8A
                                                           : K_IID_IDIRECTINPUTDEV8A)) {
        return E_NOINTERFACE;
    }

    ko->refcnt++;
    di_write_ptr(a[2], ko->user_va);
    return DI_OK;
}

u64 di_addref(u64 *a) /* (this) */
{
    DiKernObj *ko = di_lookup(a[0]);
    if (!ko) {
        return 0;
    }

    return ++ko->refcnt;
}

u64 di_release(u64 *a) /* (this) */
{
    DiKernObj *ko = di_lookup(a[0]);
    if (!ko) {
        return 0;
    }

    if (ko->refcnt > 1) {
        return --ko->refcnt;
    }

    u64 va = ko->user_va;
    memset(ko, 0, sizeof *ko);

    if (va) {
        heap_free(va);
    }

    return 0;
}

u64 di_ok(u64 *a)
{
    (void)a;
    return DI_OK;
}

/* CreateEffect: no device has force feedback, and the caller gets no object. */
u64 di_create_effect(u64 *a) /* (this, rguid, lpeff, ppdeff, punkOuter) */
{
    if (a[3]) {
        di_write_ptr(a[3], 0);
    }

    return DIERR_UNSUPPORTED;
}

u64 di_create_device(u64 *a) /* (this, rguid, lplpDirectInputDevice, pUnkOuter) */
{
    if (!a[2]) {
        return E_POINTER;
    }

    di_write_ptr(a[2], 0);

    DiKernObj *root = di_lookup(a[0]);
    if (!root || root->kind != DI_KIND_ROOT) {
        return DIERR_INVALIDPARAM;
    }

    if (!a[1] || !uok(a[1], 16, 0)) {
        return DIERR_INVALIDPARAM;
    }

    u8 guid[16];
    memcpy(guid, (const void *)a[1], 16);
    u32 kind = DI_KIND_KBD;

    if (memcmp(guid, K_GUID_SYSMOUSE, 16) == 0) {
        kind = DI_KIND_MOUSE;
    } else if (memcmp(guid, K_GUID_SYSKEYBOARD, 16) == 0) {
        kind = DI_KIND_KBD;
    } else {
        return DIERR_OBJECTNOTFOUND;
    }

    u64 mem = 0;

    DiKernObj *dev = di_alloc(kind, &mem);
    if (!dev) {
        return DIERR_OUTOFMEMORY;
    }

    if (kind == DI_KIND_MOUSE) {
        wm_raw_mouse_totals(&dev->last_rx, &dev->last_ry, &dev->last_rz);
        dev->has_mouse_base = 1;
    }

    u64 ok1 = builtin_fn(-1, "_PetraDiOk1");
    u64 ok2 = builtin_fn(-1, "_PetraDiOk2");
    u64 ok3 = builtin_fn(-1, "_PetraDiOk3");
    u64 ok4 = builtin_fn(-1, "_PetraDiOk4");
    u64 ok5 = builtin_fn(-1, "_PetraDiOk5");

    di_set_slot(mem, 3, builtin_fn(-1, "_PetraDiGetCaps"));  /* GetCapabilities(2) */
    di_set_slot(mem, 4, ok4);                                /* EnumObjects(4) */
    di_set_slot(mem, 5, ok3);                                /* GetProperty(3) */
    di_set_slot(mem, 6, ok3);                                /* SetProperty(3) */
    di_set_slot(mem, 7, ok1);                                /* Acquire(1) */
    di_set_slot(mem, 8, ok1);                                /* Unacquire(1) */
    di_set_slot(mem, 9, builtin_fn(-1, "_PetraDiGetState")); /* GetDeviceState(3) */
    di_set_slot(mem, 10, builtin_fn(-1, "_PetraDiGetData")); /* GetDeviceData(5) */
    di_set_slot(mem, 11, ok2);                               /* SetDataFormat(2) */
    di_set_slot(mem, 12, ok2);                               /* SetEventNotification(2) */
    di_set_slot(mem, 13, ok3);                               /* SetCooperativeLevel(3) */
    di_set_slot(mem, 14, ok4);                               /* GetObjectInfo(4) */
    di_set_slot(mem, 15, ok2);                               /* GetDeviceInfo(2) */
    di_set_slot(mem, 16, ok3);                               /* RunControlPanel(3) */
    di_set_slot(mem, 17, ok4);                               /* Initialize(4) */
    di_set_slot(mem, 18,
                builtin_fn(-1, "_PetraDiNoEffect")); /* CreateEffect(5): no force feedback */
    di_set_slot(mem, 19, ok4);                       /* EnumEffects(4) */
    di_set_slot(mem, 20, ok3);                       /* GetEffectInfo(3) */
    di_set_slot(mem, 21, ok2);                       /* GetForceFeedbackState(2) */
    di_set_slot(mem, 22, ok2);                       /* SendForceFeedbackCommand(2) */
    di_set_slot(mem, 23, ok4);                       /* EnumCreatedEffectObjects(4) */
    di_set_slot(mem, 24, ok2);                       /* Escape(2) */
    di_set_slot(mem, 25, ok1);                       /* Poll(1) */
    di_set_slot(mem, 26, ok5);                       /* SendDeviceData(5) */
    di_set_slot(mem, 27, ok5);                       /* EnumEffectsInFile(5) */
    di_set_slot(mem, 28, ok5);                       /* WriteEffectToFile(5) */
    di_set_slot(mem, 29, ok4);                       /* BuildActionMap(4) */
    di_set_slot(mem, 30, ok4);                       /* SetActionMap(4) */
    di_set_slot(mem, 31, ok2);                       /* GetImageInfo(2) */

    di_write_ptr(a[2], mem);
    return DI_OK;
}

u64 di_get_caps(u64 *a) /* (this, lpDIDevCaps) */
{
    DiKernObj *ko = di_lookup(a[0]);
    if (!ko || !a[1] || !uok(a[1], 4, 0)) {
        return DIERR_INVALIDPARAM;
    }

    u32 sz = *(const u32 *)a[1];
    if (sz != DIDEVCAPS_SIZE && sz != DIDEVCAPS_DX3_SIZE) {
        return DIERR_INVALIDPARAM;
    }

    if (!uok(a[1], sz, 1)) {
        return DIERR_INVALIDPARAM;
    }

    memset((void *)a[1], 0, sz);
    *(u32 *)(a[1] + 0) = sz;
    *(u32 *)(a[1] + 4) = DIDC_ATTACHED;
    *(u32 *)(a[1] + 8) = (ko->kind == DI_KIND_MOUSE)
                             ? (DI8DEVTYPE_MOUSE | (DI8DEVTYPEMOUSE_TRADITIONAL << 8))
                             : (DI8DEVTYPE_KEYBOARD | (DI8DEVTYPEKEYBOARD_PCENH << 8));
    return DI_OK;
}

u64 di_get_device_state(u64 *a) /* (this, cbData, lpvData) */
{
    DiKernObj *ko = di_lookup(a[0]);
    u32 cb = (u32)a[1];

    u64 dst = a[2];
    if (!ko || !cb || !dst || !uok(dst, cb, 1)) {
        return DIERR_INVALIDPARAM;
    }

    /* Input meant for another process is not reported: like raw input, a device
       reads as idle unless a window of the caller has the focus. */
    int focused = gui32_proc_focused();
    u8 ks[256];

    if (focused) {
        wm_key_snapshot(ks);
    } else {
        memset(ks, 0, sizeof ks);
    }

    memset((void *)dst, 0, cb);

    if (ko->kind == DI_KIND_KBD) {
        u8 *out = (u8 *)dst;
        u32 lim = cb < 256u ? cb : 256u;
        for (u32 dik = 0; dik < lim; dik++) {
            u8 vk = k_dik_to_vk[dik];
            if (vk && (ks[vk] & 0x80u)) {
                out[dik] = 0x80u;
            }
        }
        return DI_OK;
    }

    if (ko->kind == DI_KIND_MOUSE && cb >= DIMOUSESTATE_SIZE) {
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

        *(i32 *)(dst + 0) = dx;
        *(i32 *)(dst + 4) = dy;
        *(i32 *)(dst + 8) = dz;
        u8 *btn = (u8 *)(dst + 12);
        btn[0] = (ks[VK_LBUTTON] & 0x80u) ? 0x80u : 0u;
        btn[1] = (ks[VK_RBUTTON] & 0x80u) ? 0x80u : 0u;
        btn[2] = (ks[VK_MBUTTON] & 0x80u) ? 0x80u : 0u;
        btn[3] = (ks[VK_XBUTTON1] & 0x80u) ? 0x80u : 0u;

        if (cb >= DIMOUSESTATE2_SIZE) { /* DIMOUSESTATE2: eight buttons */
            btn[4] = (ks[VK_XBUTTON2] & 0x80u) ? 0x80u : 0u;
        }

        return DI_OK;
    }

    return DI_OK;
}

u64 di_get_device_data(u64 *a) /* (this, cbObjectData, rgdod, pdwInOut, dwFlags) */
{
    if (a[3] && uok(a[3], 4, 1)) {
        *(u32 *)a[3] = 0;
    }

    return DI_OK;
}

/* dinput8.dll!DirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter) */
u64 DirectInput8Create(u64 *a)
{
    if (!a[3]) {
        return E_POINTER;
    }

    di_write_ptr(a[3], 0);

    if (!a[2] || !uok(a[2], 16, 0)) {
        return DIERR_INVALIDPARAM;
    }

    u8 iid[16];
    memcpy(iid, (const void *)a[2], 16);

    if (!di_iid_match(iid, K_IID_IDIRECTINPUT8A)) {
        return E_NOINTERFACE;
    }

    u64 mem = 0;
    if (!di_alloc(DI_KIND_ROOT, &mem)) {
        return DIERR_OUTOFMEMORY;
    }

    u64 ok2 = builtin_fn(-1, "_PetraDiOk2");
    u64 ok3 = builtin_fn(-1, "_PetraDiOk3");
    u64 ok4 = builtin_fn(-1, "_PetraDiOk4");
    u64 ok5 = builtin_fn(-1, "_PetraDiOk5");
    u64 ok6 = builtin_fn(-1, "_PetraDiOk6");

    di_set_slot(mem, 3, builtin_fn(-1, "_PetraDiCreateDev")); /* CreateDevice(4) */
    di_set_slot(mem, 4, ok5);                                 /* EnumDevices(5) */
    di_set_slot(mem, 5, ok2);                                 /* GetDeviceStatus(2) */
    di_set_slot(mem, 6, ok3);                                 /* RunControlPanel(3) */
    di_set_slot(mem, 7, ok3);                                 /* Initialize(3) */
    di_set_slot(mem, 8, ok4);                                 /* FindDevice(4) */
    di_set_slot(mem, 9, ok6);                                 /* EnumDevicesBySemantics(6) */
    di_set_slot(mem, 10, ok5);                                /* ConfigureDevices(5) */

    di_write_ptr(a[3], mem);
    return DI_OK;
}

void win32_dinput_proc_exit(Process *p)
{
    for (int i = 0; i < MAX_DI_OBJS; i++) {
        if (s_di_objs[i].used && s_di_objs[i].owner == p) {
            memset(&s_di_objs[i], 0, sizeof s_di_objs[i]);
        }
    }
}
