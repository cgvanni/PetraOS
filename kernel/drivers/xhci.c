/* xhci.c -- USB 3.x/2.x/1.x xHCI host controller driver:
 *   - USB HID Boot Keyboard & Mouse (including 1-level USB 2.0/3.0 hubs)
 *   - USB Mass Storage Bulk-Only Transport (BOT / SCSI READ/WRITE 10 & 16)
 *   - Runtime USB hotplug via Port Status Change Events ("usbhotplug" thread)
 *
 * Designed for both QEMU (`-device qemu-xhci -device usb-kbd -device usb-mouse
 * -device usb-storage`) and real bare-metal Intel/AMD motherboards (including
 * BIOS Legacy Handoff, mandatory Scratchpad Buffers, and 32/64B contexts).
 */
#include "disk.h"
#include "audio.h"

#define XHCI_MAX_CTRL    4
#define XHCI_MAX_SLOTS   32
#define XHCI_MAX_HID     8
#define XHCI_MAX_MSC     4
#define RING_TRBS        256 /* 256 * 16 = 4096 bytes (1 page); [255] = Link TRB */
#define EVT_TRBS         256
#define MSC_BOUNCE_BYTES 65536u /* 64 KB fallback DMA bounce buffer */
#define MSC_MAX_XFER_HS                                                       \
    65536u /* 64 KB cap for USB 2.0/1.x BOT drives (avoids flash stick hangs) \
            */
#define MSC_MAX_XFER_SS \
    (128u * 1024u) /* 128 KB cap for USB 3.0+ BOT drives (at most 33 chained TRBs) */

/* Operational register offsets (from op = regs + caplen) */
#define OP_USBCMD    0x00
#define OP_USBSTS    0x04
#define OP_PAGESIZE  0x08
#define OP_DNCTRL    0x14
#define OP_CRCR      0x18
#define OP_DCBAAP    0x30
#define OP_CONFIG    0x38
#define OP_PORTSC(p) (0x400u + 0x10u * ((p) - 1u))

#define USBCMD_RS    (1u << 0)
#define USBCMD_HCRST (1u << 1)
#define USBCMD_INTE  (1u << 2)

#define USBSTS_HCH  (1u << 0)
#define USBSTS_HSE  (1u << 2)
#define USBSTS_EINT (1u << 3)
#define USBSTS_CNR  (1u << 11)
#define USBSTS_HCE  (1u << 12)

#define PORTSC_CCS (1u << 0)
#define PORTSC_PED (1u << 1)
#define PORTSC_PR  (1u << 4)
#define PORTSC_PP  (1u << 9)
#define PORTSC_CSC (1u << 17)
#define PORTSC_PEC (1u << 18)
#define PORTSC_WRC (1u << 19)
#define PORTSC_OCC (1u << 20)
#define PORTSC_PRC (1u << 21)
#define PORTSC_PLC (1u << 22)
#define PORTSC_CEC (1u << 23)
#define PORTSC_W1C \
    (PORTSC_CSC | PORTSC_PEC | PORTSC_WRC | PORTSC_OCC | PORTSC_PRC | PORTSC_PLC | PORTSC_CEC)
#define PORTSC_PRESERVE (0x0E01C3E0u & ~PORTSC_PR)

/* Interrupter 0 register offsets (from rt = regs + rtsoff + 0x20) */
#define IR_IMAN   0x00
#define IR_IMOD   0x04
#define IR_ERSTSZ 0x08
#define IR_ERSTBA 0x10
#define IR_ERDP   0x18

#define IMAN_IP        1u
#define IMAN_IE        2u
#define ERST_EHB       (1ull << 3)
#define CMD_RING_CYCLE 1ull

/* Capability, extended capability, and PCI constants (xHCI 1.2 / Intel PCH) */
#define XHCI_HCC_PARAMS_OFFSET     0x10
#define HC_LENGTH(p)               ((p) & 0xFFu)
#define DBOFF_MASK                 (~3u)
#define RTSOFF_MASK                (~0x1Fu)
#define HCS_SLOTS_MASK             0xFFu
#define HCS_MAX_SCRATCHPAD(p)      (((((p) >> 21) & 0x1Fu) << 5) | (((p) >> 27) & 0x1Fu))
#define HCC_64BIT_ADDR             1u
#define XHCI_EXT_CAPS_LEGACY       1
#define XHCI_HC_BIOS_OWNED         (1u << 16)
#define XHCI_HC_OS_OWNED           (1u << 24)
#define XHCI_LEGACY_CONTROL_OFFSET 4
#define XHCI_LEGACY_SMI_EVENTS     0xE0000000u
#define PCI_CLASS_SERIAL_USB       0x0C03
#define USB_INTEL_XUSB2PR          0xD0
#define USB_INTEL_USB2PRM          0xD4
#define USB_INTEL_USB3_PSSEN       0xD8
#define USB_INTEL_USB3PRM          0xDC

/* TRB types and transfer fields */
#define TRB_NORMAL       1u
#define TRB_SETUP        2u
#define TRB_DATA         3u
#define TRB_STATUS       4u
#define TRB_LINK         6u
#define TRB_ENABLE_SLOT  9u
#define TRB_DISABLE_SLOT 10u
#define TRB_ADDR_DEV     11u
#define TRB_CONFIG_EP    12u
#define TRB_EVAL_CTX     13u
#define TRB_RESET_EP     14u
#define TRB_STOP_EP      15u
#define TRB_SET_DEQ      16u
#define TRB_XFER_EVT     32u
#define TRB_CMD_EVT      33u
#define TRB_PORT_EVT     34u

#define TRB_C              (1u << 0)
#define TRB_TC             (1u << 1)
#define TRB_ISP            (1u << 2)
#define TRB_CHAIN          (1u << 4)
#define TRB_IOC            (1u << 5)
#define TRB_IDT            (1u << 6)
#define TRB_TYPE(t)        ((t) << 10)
#define TRB_GET_TYPE(c)    (((c) >> 10) & 0x3Fu)
#define TRB_DATA_OUT       2u
#define TRB_DATA_IN        3u
#define TRB_DIR_IN         (1u << 16)
#define TRB_MAX_BUFF_SHIFT 16
#define TRB_MAX_BUFF_SIZE  65536u

/* Slot and endpoint context fields */
#define XHCI_MAX_INTERVAL 16
#define EP_CTX_PER_DEV    31
#define SLOT_FLAG         (1u << 0)
#define EP0_FLAG          (1u << 1)
#define ROUTE_STRING_MASK 0xFFFFFu
#define DEV_HUB           (1u << 26)
#define LAST_CTX_MASK     (0x1Fu << 27)
#define LAST_CTX(p)       ((u32)(p) << 27)
#define EP_STATE_MASK     7u
#define EP_STATE_DISABLED 0u
#define ERROR_COUNT(p)    ((u32)(p) << 1)
#define EP_TYPE(p)        ((u32)(p) << 3)
#define ISOC_OUT_EP       1u
#define BULK_OUT_EP       2u
#define CTRL_EP           4u
#define BULK_IN_EP        6u
#define INT_IN_EP         7u
#define MAX_PACKET(p)     ((u32)(p) << 16)
#define EP_CTX_CYCLE_MASK 1ull

#define CC_SUCCESS   1u
#define CC_STALL     6u
#define CC_SHORT_PKT 13u

/* USB standard request, descriptor, class, endpoint, and hub constants (USB ch9/ch11) */
#define USB_DIR_IN                 0x80
#define USB_TYPE_CLASS             0x20
#define USB_RECIP_INTERFACE        0x01
#define USB_RECIP_ENDPOINT         0x02
#define USB_REQ_GET_STATUS         0x00
#define USB_REQ_CLEAR_FEATURE      0x01
#define USB_REQ_SET_FEATURE        0x03
#define USB_REQ_GET_DESCRIPTOR     0x06
#define USB_REQ_SET_CONFIGURATION  0x09
#define USB_REQ_SET_INTERFACE      0x0B
#define USB_ENDPOINT_HALT          0
#define USB_DT_DEVICE              0x01
#define USB_DT_CONFIG              0x02
#define USB_DT_STRING              3u
#define USB_DT_INTERFACE           4
#define USB_DT_ENDPOINT            5
#define USB_DT_DEVICE_SIZE         18
#define USB_DT_CONFIG_SIZE         9
#define USB_DT_INTERFACE_SIZE      9
#define USB_DT_ENDPOINT_SIZE       7
#define USB_CLASS_AUDIO            1
#define USB_CLASS_HID              3
#define USB_CLASS_MASS_STORAGE     8
#define USB_CLASS_HUB              9
#define USB_SC_SCSI                6
#define USB_PR_BULK                0x50
#define USB_ENDPOINT_NUMBER_MASK   0x0Fu
#define USB_ENDPOINT_DIR_MASK      0x80
#define USB_ENDPOINT_XFERTYPE_MASK 3
#define USB_ENDPOINT_XFER_ISOC     1u
#define USB_ENDPOINT_XFER_BULK     2
#define USB_ENDPOINT_XFER_INT      3
#define USB_ENDPOINT_MAXP_MASK     0x7FFu
#define USB_EP_MAXP_MULT_SHIFT     11
#define USB_EP_MAXP_MULT_MASK      (3u << USB_EP_MAXP_MULT_SHIFT)

#define USB_RT_HUB                 0x20
#define USB_RT_PORT                0x23
#define USB_DT_HUB                 0x29u
#define USB_DT_SS_HUB              0x2Au
#define USB_DT_SS_HUB_SIZE         12
#define USB_SS_MAXPORTS            15
#define HUB_CHAR_TTTT              0x0060u
#define HUB_SET_DEPTH              0x0C
#define USB_PORT_FEAT_RESET        4
#define USB_PORT_FEAT_POWER        8
#define USB_PORT_FEAT_C_CONNECTION 16
#define USB_PORT_FEAT_C_RESET      20
#define USB_PORT_STAT_CONNECTION   1
#define USB_PORT_STAT_ENABLE       2
#define USB_PORT_STAT_RESET        (1u << 4)
#define USB_PORT_STAT_C_RESET      (1u << 4)
#define USB_PORT_STAT_LOW_SPEED    (1u << 9)
#define USB_PORT_STAT_HIGH_SPEED   (1u << 10)

enum {
    USB_DEVDESC_OFF_CLASS = 4,
    USB_DEVDESC_OFF_MAXPKT0 = 7,
    USB_DEVDESC_OFF_VENDOR = 8,
    USB_DEVDESC_OFF_PRODUCT = 10,
    USB_DEVDESC_OFF_IPRODUCT = 15,
    USB_CFGDESC_OFF_TOTLEN = 2,
    USB_CFGDESC_OFF_CFGVAL = 5,
    USB_IFDESC_OFF_NUM = 2,
    USB_IFDESC_OFF_ALT = 3,
    USB_IFDESC_OFF_CLASS = 5,
    USB_IFDESC_OFF_SUBCLASS = 6,
    USB_IFDESC_OFF_PROTO = 7,
    USB_EPDESC_OFF_ADDR = 2,
    USB_EPDESC_OFF_ATTR = 3,
    USB_EPDESC_OFF_MAXP = 4,
    USB_EPDESC_OFF_INTERVAL = 6,
    USB_HUBDESC_OFF_NBR_PORTS = 2,
    USB_HUBDESC_OFF_CHAR = 3,
    USB_HUBDESC_OFF_PWR_ON_2_PWR_GOOD = 5,
    USB_HIDDESC_OFF_RPTLEN = 7,
};

/* USB HID class, report descriptor item, and keyboard usage constants */
#define USB_INTERFACE_SUBCLASS_BOOT      1
#define USB_INTERFACE_PROTOCOL_KEYBOARD  1
#define USB_INTERFACE_PROTOCOL_MOUSE     2
#define HID_DT_HID                       0x21
#define HID_DT_REPORT                    0x22
#define HID_REQ_SET_IDLE                 0x0A
#define HID_REQ_SET_PROTOCOL             0x0B
#define HID_BOOT_PROTOCOL                0
#define HID_ITEM_TYPE_MAIN               0
#define HID_ITEM_TYPE_GLOBAL             1
#define HID_ITEM_TYPE_LOCAL              2
#define HID_MAIN_ITEM_TAG_INPUT          8
#define HID_MAIN_ITEM_CONSTANT           1u
#define HID_MAIN_ITEM_VARIABLE           2u
#define HID_GLOBAL_ITEM_TAG_USAGE_PAGE   0
#define HID_GLOBAL_ITEM_TAG_REPORT_SIZE  7
#define HID_GLOBAL_ITEM_TAG_REPORT_ID    8
#define HID_GLOBAL_ITEM_TAG_REPORT_COUNT 9
#define HID_LOCAL_ITEM_TAG_USAGE_MINIMUM 1
#define HID_LOCAL_ITEM_TAG_USAGE_MAXIMUM 2
#define HID_USAGE_PAGE_KEYBOARD          0x07

enum {
    HID_USAGE_KEYBOARD_ROLLOVER = 0x01,
    HID_USAGE_KEYBOARD_aA = 0x04,
    HID_USAGE_KEYBOARD_zZ = 0x1D,
    HID_USAGE_KEYBOARD_ONE = 0x1E,
    HID_USAGE_KEYBOARD_ZERO = 0x27,
    HID_USAGE_KEYBOARD_RETURN = 0x28,
    HID_USAGE_KEYBOARD_ESCAPE = 0x29,
    HID_USAGE_KEYBOARD_DELETE = 0x2A,
    HID_USAGE_KEYBOARD_CAPS_LOCK = 0x39,
    HID_USAGE_KEYBOARD_F1 = 0x3A,
    HID_USAGE_KEYBOARD_F2 = 0x3B,
    HID_USAGE_KEYBOARD_F3 = 0x3C,
    HID_USAGE_KEYBOARD_F4 = 0x3D,
    HID_USAGE_KEYBOARD_F5 = 0x3E,
    HID_USAGE_KEYBOARD_F6 = 0x3F,
    HID_USAGE_KEYBOARD_F7 = 0x40,
    HID_USAGE_KEYBOARD_F8 = 0x41,
    HID_USAGE_KEYBOARD_F9 = 0x42,
    HID_USAGE_KEYBOARD_F10 = 0x43,
    HID_USAGE_KEYBOARD_F11 = 0x44,
    HID_USAGE_KEYBOARD_F12 = 0x45,
    HID_USAGE_KEYBOARD_PRINT_SCREEN = 0x46,
    HID_USAGE_KEYBOARD_DELETE_FORWARD = 0x4C,
    HID_USAGE_KEYBOARD_NUM_LOCK = 0x53,
    HID_USAGE_KEYBOARD_KEYPAD_1_AND_END = 0x59,
    HID_USAGE_KEYBOARD_KEYPAD_0_AND_INSERT = 0x62,
    HID_USAGE_KEYBOARD_LCTRL = 0xE0,
    HID_USAGE_KEYBOARD_RGUI = 0xE7,
};

typedef struct XhciTrb {
    u64 param;
    u32 status;
    u32 ctrl;
} XhciTrb;

typedef struct XhciErst {
    u64 base;
    u32 size;
    u32 rsvd;
} XhciErst;

typedef struct XhciRing {
    XhciTrb *trbs;
    u32 idx;
    u32 pcs;
} XhciRing;

typedef struct XhciKbdFmt {
    u8 used;
    u8 rid;        /* Report ID (0 if !has_rid)        */
    u8 is_nkro;    /* 1 = bitmask, 0 = byte array      */
    u8 mod_off;    /* byte offset of modifier bitmap   */
    u8 key_off;    /* byte offset of keys / bitmap     */
    u8 key_len;    /* bytes of keys / bitmap (<= 24)   */
    u8 usage_base; /* first HID usage ID in bitmap     */
} XhciKbdFmt;

typedef struct XhciHid {
    int used;
    int ctrl_idx;
    u8 root_port;
    u8 slot_id;
    u8 dci;   /* endpoint DCI (ep_num*2 + 1)      */
    u8 proto; /* 1 = keyboard, 2 = mouse          */
    u8 iface;
    u16 mps;
    u16 rdesc_len; /* exact HID Report Descriptor len  */
    u16 vid, pid;
    XhciRing ring;
    u8 *buf;    /* DMA buffer for interrupt-IN report */
    u8 boot_ok; /* 1 if SET_PROTOCOL(0) confirmed   */
    u8 has_rid; /* 1 if reports start with Report ID */
    u8 nfmts;
    XhciKbdFmt fmts[4]; /* up to 4 keyboard report formats  */
    u8 prev[32];        /* previous keyboard report / NKRO  */
    u8 prev_mods;
    u8 last_len;
    u8 last_raw[16]; /* last raw packet for `usb` diag   */
    u64 packets;
    u8 rep_usage;
    u64 rep_next;
    u8 err_cnt;    /* consecutive HID transfer errors */
    u8 need_reset; /* pending Reset EP + re-queue on hotplug thread */
} XhciHid;

typedef struct XhciMsc {
    int used;
    u8 detaching; /* 1 until disk_handle_detach() finishes */
    u32 gen;      /* monotonic attachment generation */
    int ctrl_idx;
    int disk_idx; /* index in disk registry, -1 if unregistered */
    u8 root_port;
    u8 slot_id;
    u8 speed;
    u8 iface;
    u8 ep_in, ep_out; /* raw USB endpoint addresses  */
    u8 dci_in, dci_out;
    u16 mps_in, mps_out;
    u16 vid, pid;
    XhciRing ring_in, ring_out;
    u32 tag;
    BlockDev dev;
} XhciMsc;

typedef struct XhciCtrl {
    int present;
    PciDev pci;
    volatile u8 *regs;
    volatile u8 *op;
    volatile u8 *rt;  /* Interrupter 0 base (regs + rtsoff + 0x20) */
    volatile u32 *db; /* Doorbell array                            */
    u32 caplen;
    u16 version;
    u8 max_slots, nslots, max_ports, csz, ac64;
    u32 max_scratch;
    int vector;
    u64 irqs;

    u64 *dcbaa;
    XhciRing cmd;
    XhciTrb *evt;
    XhciErst *erst;
    u32 evt_idx, evt_ccs;

    /* Synchronous command / EP0 / Bulk completion mailboxes */
    int cmd_done;
    u64 cmd_trb_pa;
    u32 cmd_cc;
    u8 cmd_slot;

    int ep0_done;
    int ep0_have_rem;
    u8 ep0_slot;
    u64 ep0_setup_pa;
    u64 ep0_data_pa;
    u64 ep0_status_pa;
    u32 ep0_cc;
    u32 ep0_rem;

    int bulk_done;
    int bulk_short;
    u8 bulk_slot, bulk_dci;
    u64 bulk_trb_pa;
    u32 bulk_cc;
    u32 bulk_rem;

    /* Per-slot EP0 rings and contexts */
    XhciRing ep0[XHCI_MAX_SLOTS + 1];
    u8 *dev_ctx[XHCI_MAX_SLOTS + 1];
    u8 *in_ctx;
    u8 *ep0_buf;
    int hubs;
    int hids;
    int mscs;

    /* Runtime hotplug pending root-port bitmask (bit p = port p, 1..63) */
    u64 hotplug_mask;
    u8 port_conn[64]; /* last known CCS state per root port */
    int failed;       /* 1 on fatal HSE/HCE/HCH error */
} XhciCtrl;

static XhciCtrl s_ctrls[XHCI_MAX_CTRL];
static int s_nctrls;
static XhciHid s_hids[XHCI_MAX_HID];
static int s_nhids;
static XhciMsc s_mscs[XHCI_MAX_MSC];
static int s_nmscs;

static KMutex s_xhci_lock;  /* serializes MSC bulk & hotplug enum */
static u8 *s_msc_bounce;    /* 64 KB aligned DMA buffer (< 4 GB) */
static u8 *s_msc_cbw;       /* 4 KB page for CBW (0) & CSW (64)  */
static int s_hotplug_ready; /* 1 once init finished & hotplug enabled */
static int s_hotplug_wait;
static u32 s_msc_gen;

static void *msc_make_ctx(int slot_idx, u32 gen)
{
    return (void *)(((u64)gen << 8) | ((u64)(u32)slot_idx & 0xFFu));
}

static XhciMsc *msc_from_ctx(void *ctx)
{
    u64 v = (u64)ctx;
    u32 idx = (u32)(v & 0xFFu);

    u32 gen = (u32)(v >> 8);
    if (idx >= XHCI_MAX_MSC || gen == 0) {
        return NULL;
    }

    XhciMsc *m = &s_mscs[idx];
    if (!m->used || m->detaching || m->gen != gen) {
        return NULL;
    }

    return m;
}

/* --------------------------------------------------------- MMIO helpers */

static u32 rd32(volatile u8 *b, u32 o) { return *(volatile u32 *)(b + o); }
static void wr32(volatile u8 *b, u32 o, u32 v) { *(volatile u32 *)(b + o) = v; }
static void wr64(volatile u8 *b, u32 o, u64 v)
{
    wr32(b, o, (u32)v);
    wr32(b, o + 4, (u32)(v >> 32));
}

static void ring_doorbell(XhciCtrl *c, u32 slot, u32 target)
{
    _mm_sfence();
    c->db[slot] = target;
}

static u32 *ctx_slot_ptr(XhciCtrl *c, u8 *base, int index)
{
    return (u32 *)(base + (usize)index * (c->csz ? 64u : 32u));
}

static void ring_init(XhciRing *r, XhciTrb *page)
{
    memset(page, 0, PAGE_SIZE);
    r->trbs = page;
    r->idx = 0;
    r->pcs = 1;
    page[RING_TRBS - 1].param = (u64)page;
    page[RING_TRBS - 1].status = 0;
    page[RING_TRBS - 1].ctrl = TRB_TYPE(TRB_LINK) | TRB_TC;
}

static u64 ring_push(XhciRing *r, u64 param, u32 status, u32 ctrl)
{
    XhciTrb *t = &r->trbs[r->idx];
    u64 pa = (u64)t;
    t->param = param;
    t->status = status;
    _mm_sfence();
    t->ctrl = (ctrl & ~TRB_C) | (r->pcs & 1u);
    r->idx++;

    if (r->idx == RING_TRBS - 1) {
        XhciTrb *lnk = &r->trbs[RING_TRBS - 1];
        lnk->param = (u64)r->trbs;
        lnk->status = 0;
        _mm_sfence();
        /* xHCI 1.0+ sec 4.11.5.1: preserve Chain on a Link TRB inside a multi-TRB TD. */
        lnk->ctrl = TRB_TYPE(TRB_LINK) | TRB_TC | (ctrl & TRB_CHAIN) | (r->pcs & 1u);
        r->idx = 0;
        r->pcs ^= 1u;
    }

    return pa;
}

static void sleep_ms(u64 ms)
{
    if (ms < 5) {
        udelay(ms * 1000);
        return;
    }

    u64 ticks = (ms * HZ + 999) / 1000;
    if (!ticks) {
        ticks = 1;
    }

    sched_sleep(s_ctrls, ticks);
}

static void xhci_mark_failed(XhciCtrl *c, u32 sts)
{
    if (c->failed) {
        return;
    }

    c->failed = 1;
    int ctrl_idx = (int)(c - s_ctrls);
    kprintf("usb: xHCI %d fatal controller error (USBSTS=0x%08x) -- marking offline\n", ctrl_idx,
            sts);
    for (int i = 0; i < XHCI_MAX_MSC; i++) {
        XhciMsc *m = &s_mscs[i];
        if (m->used && m->ctrl_idx == ctrl_idx) {
            m->dev.present = 0;

            if (m->disk_idx >= 0) {
                disk_mark_offline(m->disk_idx);
            }
        }
    }
}

static int xhci_ctrl_ok(XhciCtrl *c)
{
    if (!c || !c->present || c->failed) {
        return 0;
    }

    u32 sts = rd32(c->op, OP_USBSTS);
    if (sts == 0xFFFFFFFFu || (sts & (USBSTS_HSE | USBSTS_HCE | USBSTS_HCH))) {
        xhci_mark_failed(c, sts);
        return 0;
    }

    return 1;
}

/* ------------------------------------------------- USB HID decoding */

static const struct {
    u8 vk;
    char plain, shift;
} k_hid_map[0x64] = {
    [HID_USAGE_KEYBOARD_aA] = {'A', 'a', 'A'},
    [0x05] = {'B', 'b', 'B'},
    [0x06] = {'C', 'c', 'C'},
    [0x07] = {'D', 'd', 'D'},
    [0x08] = {'E', 'e', 'E'},
    [0x09] = {'F', 'f', 'F'},
    [0x0A] = {'G', 'g', 'G'},
    [0x0B] = {'H', 'h', 'H'},
    [0x0C] = {'I', 'i', 'I'},
    [0x0D] = {'J', 'j', 'J'},
    [0x0E] = {'K', 'k', 'K'},
    [0x0F] = {'L', 'l', 'L'},
    [0x10] = {'M', 'm', 'M'},
    [0x11] = {'N', 'n', 'N'},
    [0x12] = {'O', 'o', 'O'},
    [0x13] = {'P', 'p', 'P'},
    [0x14] = {'Q', 'q', 'Q'},
    [0x15] = {'R', 'r', 'R'},
    [0x16] = {'S', 's', 'S'},
    [0x17] = {'T', 't', 'T'},
    [0x18] = {'U', 'u', 'U'},
    [0x19] = {'V', 'v', 'V'},
    [0x1A] = {'W', 'w', 'W'},
    [0x1B] = {'X', 'x', 'X'},
    [0x1C] = {'Y', 'y', 'Y'},
    [HID_USAGE_KEYBOARD_zZ] = {'Z', 'z', 'Z'},
    [HID_USAGE_KEYBOARD_ONE] = {'1', '1', '!'},
    [0x1F] = {'2', '2', '@'},
    [0x20] = {'3', '3', '#'},
    [0x21] = {'4', '4', '$'},
    [0x22] = {'5', '5', '%'},
    [0x23] = {'6', '6', '^'},
    [0x24] = {'7', '7', '&'},
    [0x25] = {'8', '8', '*'},
    [0x26] = {'9', '9', '('},
    [HID_USAGE_KEYBOARD_ZERO] = {'0', '0', ')'},
    [HID_USAGE_KEYBOARD_RETURN] = {VK_RETURN, '\n', '\n'},
    [HID_USAGE_KEYBOARD_ESCAPE] = {VK_ESCAPE, 27, 27},
    [HID_USAGE_KEYBOARD_DELETE] = {VK_BACK, '\b', '\b'},
    [0x2B] = {VK_TAB, '\t', '\t'},
    [0x2C] = {VK_SPACE, ' ', ' '},
    [0x2D] = {VK_OEM_MINUS, '-', '_'},
    [0x2E] = {VK_OEM_PLUS, '=', '+'},
    [0x2F] = {VK_OEM_4, '[', '{'},
    [0x30] = {VK_OEM_6, ']', '}'},
    [0x31] = {VK_OEM_5, '\\', '|'},
    [0x32] = {VK_OEM_5, '#', '~'},
    [0x33] = {VK_OEM_1, ';', ':'},
    [0x34] = {VK_OEM_7, '\'', '"'},
    [0x35] = {VK_OEM_3, '`', '~'},
    [0x36] = {VK_OEM_COMMA, ',', '<'},
    [0x37] = {VK_OEM_PERIOD, '.', '>'},
    [0x38] = {VK_OEM_2, '/', '?'},
    [HID_USAGE_KEYBOARD_CAPS_LOCK] = {VK_CAPITAL, 0, 0},
    [HID_USAGE_KEYBOARD_F1] = {VK_F1, 0, 0},
    [HID_USAGE_KEYBOARD_F2] = {VK_F2, 0, 0},
    [HID_USAGE_KEYBOARD_F3] = {VK_F3, 0, 0},
    [HID_USAGE_KEYBOARD_F4] = {VK_F4, 0, 0},
    [HID_USAGE_KEYBOARD_F5] = {VK_F5, 0, 0},
    [HID_USAGE_KEYBOARD_F6] = {VK_F6, 0, 0},
    [HID_USAGE_KEYBOARD_F7] = {VK_F7, 0, 0},
    [HID_USAGE_KEYBOARD_F8] = {VK_F8, 0, 0},
    [HID_USAGE_KEYBOARD_F9] = {VK_F9, 0, 0},
    [HID_USAGE_KEYBOARD_F10] = {VK_F10, 0, 0},
    [HID_USAGE_KEYBOARD_F11] = {VK_F11, 0, 0},
    [HID_USAGE_KEYBOARD_F12] = {VK_F12, 0, 0},
    [HID_USAGE_KEYBOARD_PRINT_SCREEN] = {VK_SNAPSHOT, 0, 0}, /* PrintScreen */
    [0x49] = {VK_INSERT, 0, 0},
    [0x4A] = {VK_HOME, 0, 0},
    [0x4B] = {VK_PRIOR, 0, 0},
    [HID_USAGE_KEYBOARD_DELETE_FORWARD] = {VK_DELETE, 0, 0},
    [0x4D] = {VK_END, 0, 0},
    [0x4E] = {VK_NEXT, 0, 0},
    [0x4F] = {VK_RIGHT, 0, 0},
    [0x50] = {VK_LEFT, 0, 0},
    [0x51] = {VK_DOWN, 0, 0},
    [0x52] = {VK_UP, 0, 0},
    [HID_USAGE_KEYBOARD_NUM_LOCK] = {VK_NUMLOCK, 0, 0},
    [0x54] = {VK_DIVIDE, '/', '/'},
    [0x55] = {VK_MULTIPLY, '*', '*'},
    [0x56] = {VK_SUBTRACT, '-', '-'},
    [0x57] = {VK_ADD, '+', '+'},
    [0x58] = {VK_RETURN, '\n', '\n'},
    [HID_USAGE_KEYBOARD_KEYPAD_1_AND_END] = {VK_NUMPAD1, '1', '1'},
    [0x5A] = {VK_NUMPAD2, '2', '2'},
    [0x5B] = {VK_NUMPAD3, '3', '3'},
    [0x5C] = {VK_NUMPAD4, '4', '4'},
    [0x5D] = {VK_NUMPAD5, '5', '5'},
    [0x5E] = {VK_NUMPAD6, '6', '6'},
    [0x5F] = {VK_NUMPAD7, '7', '7'},
    [0x60] = {VK_NUMPAD8, '8', '8'},
    [0x61] = {VK_NUMPAD9, '9', '9'},
    [HID_USAGE_KEYBOARD_KEYPAD_0_AND_INSERT] = {VK_NUMPAD0, '0', '0'},
    [0x63] = {VK_DECIMAL, '.', '.'},
};

static void hid_emit_usage(u8 usage, u8 down, u8 mod_bits)
{
    if (usage >= ARRAY_LEN(k_hid_map) || !k_hid_map[usage].vk) {
        return;
    }

    InputEvent e = {EV_KEY};
    e.down = down;
    e.vk = k_hid_map[usage].vk;
    int shift = (mod_bits & 0x22) != 0;
    e.ch = (u8)(shift ? k_hid_map[usage].shift : k_hid_map[usage].plain);
    input_emit_event(&e);
}

static int hid_in_arr(u8 u, const u8 *arr)
{
    for (int i = 0; i < 6; i++) {
        if (arr[i] == u) {
            return 1;
        }
    }
    return 0;
}

static void hid_emit_mods(XhciHid *h, u8 now_mods)
{
    static const struct {
        u8 mask, vk;
    } mods[4] = {
        {0x11, VK_CONTROL},
        {0x22, VK_SHIFT},
        {0x44, VK_MENU},
        {0x88, VK_LWIN},
    };
    for (int i = 0; i < 4; i++) {
        int was = (h->prev_mods & mods[i].mask) != 0;

        int now = (now_mods & mods[i].mask) != 0;
        if (was != now) {
            InputEvent e = {EV_KEY};
            e.down = (u8)now;
            e.vk = mods[i].vk;
            input_emit_event(&e);
        }
    }
    h->prev_mods = now_mods;
}

/* Parse a USB HID Report Descriptor, tracking EVERY Report ID independently
   so multi-report wireless dongles (e.g. 8BitDo 2dc8:5201 with 6KRO + NKRO
   Report ID 0x0c) get the exact modifier offset and key layout per Report ID. */
static void hid_parse_rdesc(XhciHid *h, const u8 *d, u32 len)
{
    typedef struct RidTrack {
        u8 used, rid, has_mod, mod_off, has_key, is_nkro, key_off, key_len, ubase;
        u32 bit_off;
    } RidTrack;
    RidTrack tr[16];
    memset(tr, 0, sizeof tr);

    u32 usage_page = 0, rep_size = 0, rep_cnt = 0;
    u32 umin = 0, umax = 0;
    u8 cur_rid = 0;
    int any_rid = 0;

    for (u32 i = 0; i < len;) {
        u8 b = d[i++];
        if (b == 0xFE) {
            if (i + 2 > len) {
                break;
            }

            i += 2u + d[i];
            continue;
        }

        u32 sz = b & 3u;
        if (sz == 3) {
            sz = 4;
        }

        if (i + sz > len) {
            break;
        }

        u32 val = 0;
        for (u32 k = 0; k < sz; k++) {
            val |= (u32)d[i + k] << (8 * k);
        }
        i += sz;

        u8 type = (b >> 2) & 3u;
        u8 tag = (b >> 4) & 0xFu;

        if (type == HID_ITEM_TYPE_GLOBAL) {
            if (tag == HID_GLOBAL_ITEM_TAG_USAGE_PAGE) {
                usage_page = val;
            } else if (tag == HID_GLOBAL_ITEM_TAG_REPORT_SIZE) {
                rep_size = val;
            } else if (tag == HID_GLOBAL_ITEM_TAG_REPORT_ID) {
                cur_rid = (u8)val;
                any_rid = 1;
            } else if (tag == HID_GLOBAL_ITEM_TAG_REPORT_COUNT) {
                rep_cnt = val;
            }
        } else if (type == HID_ITEM_TYPE_LOCAL) {
            if (tag == HID_LOCAL_ITEM_TAG_USAGE_MINIMUM) {
                umin = val;
            } else if (tag == HID_LOCAL_ITEM_TAG_USAGE_MAXIMUM) {
                umax = val;
            }
        } else if (type == HID_ITEM_TYPE_MAIN) {
            if (tag == HID_MAIN_ITEM_TAG_INPUT) {
                int slot = -1;
                for (int s = 0; s < 16; s++) {
                    if (tr[s].used && tr[s].rid == cur_rid) {
                        slot = s;
                        break;
                    }
                }

                if (slot < 0) {
                    for (int s = 0; s < 16; s++) {
                        if (!tr[s].used) {
                            slot = s;
                            tr[s].used = 1;
                            tr[s].rid = cur_rid;
                            break;
                        }
                    }
                }

                if (slot >= 0) {
                    RidTrack *r = &tr[slot];
                    u32 byte_off = (any_rid ? 1u : 0u) + (r->bit_off / 8u);
                    int is_const = (val & HID_MAIN_ITEM_CONSTANT) != 0;
                    int is_var = (val & HID_MAIN_ITEM_VARIABLE) != 0;

                    if (usage_page == HID_USAGE_PAGE_KEYBOARD && !is_const) {
                        if (is_var && rep_size == 1 && rep_cnt == 8 &&
                            umin == HID_USAGE_KEYBOARD_LCTRL) {
                            r->has_mod = 1;
                            r->mod_off = (u8)byte_off;
                        } else if (!is_var && rep_size == 8 && rep_cnt >= 1 && rep_cnt <= 24) {
                            r->has_key = 1;
                            r->is_nkro = 0;
                            r->key_off = (u8)byte_off;
                            r->key_len = (u8)rep_cnt;
                        } else if (is_var && rep_size == 1 && rep_cnt >= 48 &&
                                   umin <= HID_USAGE_KEYBOARD_aA) {
                            u32 kbytes = (rep_cnt + 7u) / 8u;
                            if (kbytes > 31) {
                                kbytes = 31;
                            }

                            r->has_key = 1;
                            r->is_nkro = 1;
                            r->key_off = (u8)byte_off;
                            r->key_len = (u8)kbytes;
                            r->ubase = (u8)umin;
                        }
                    }

                    r->bit_off += rep_size * rep_cnt;
                }
            }

            umin = umax = 0;
        }
    }
    (void)umax;

    h->has_rid = (u8)any_rid;
    h->nfmts = 0;
    for (int s = 0; s < 16 && h->nfmts < 4; s++) {
        if (!tr[s].used || (!tr[s].has_key && !tr[s].has_mod)) {
            continue;
        }

        XhciKbdFmt *f = &h->fmts[h->nfmts++];
        f->used = 1;
        f->rid = tr[s].rid;
        f->is_nkro = tr[s].is_nkro;
        f->mod_off = tr[s].has_mod ? tr[s].mod_off : 0xFFu;
        f->key_off = tr[s].has_key ? tr[s].key_off : 0;
        f->key_len = tr[s].has_key ? tr[s].key_len : 0;
        f->usage_base = tr[s].ubase;
    }
}

static const XhciKbdFmt *hid_match_fmt(const XhciHid *h, const u8 *rep, u32 len)
{
    if (!h->nfmts) {
        return NULL;
    }

    if (h->has_rid) {
        for (u8 i = 0; i < h->nfmts; i++) {
            if (h->fmts[i].used && h->fmts[i].rid == rep[0] &&
                (u32)h->fmts[i].key_off + h->fmts[i].key_len <= len) {
                return &h->fmts[i];
            }
        }
        return NULL;
    }

    if (!h->boot_ok || len != 8) {
        for (u8 i = 0; i < h->nfmts; i++) {
            if (h->fmts[i].used && (u32)h->fmts[i].key_off + h->fmts[i].key_len <= len) {
                return &h->fmts[i];
            }
        }
    }

    return NULL;
}

static void hid_kbd_report(XhciHid *h, const u8 *rep, u32 len)
{
    if (len < 2) {
        return;
    }

    h->last_len = (u8)(len < 16 ? len : 16);
    memcpy(h->last_raw, rep, h->last_len);

    /* If the Report Descriptor defines Report IDs, check for a matching Report ID
       FIRST (even if len == 8 or boot_ok == 1, since wireless dongles like 8BitDo
       often ACK SET_PROTOCOL(0) while still sending Report-ID packets!). */
    const XhciKbdFmt *f = hid_match_fmt(h, rep, len);
    if (!f && h->has_rid && len != 8) {
        return; /* non-keyboard report ID (consumer/battery/etc.) */
    }

    if (f) {
        if (f->key_len && (u32)f->key_off + f->key_len > len) {
            return;
        }

        u8 mods = h->prev_mods;

        if (f->mod_off != 0xFFu) {
            if ((u32)f->mod_off >= len) {
                return;
            }

            mods = rep[f->mod_off];
            hid_emit_mods(h, mods);
        }

        if (!f->key_len) {
            return;
        }

        const u8 *keys = rep + f->key_off;

        if (f->is_nkro) {
            for (u32 i = 0; i < f->key_len; i++) {
                u8 diff = (u8)(keys[i] ^ h->prev[i]);
                if (!diff) {
                    continue;
                }

                for (u32 b = 0; b < 8; b++) {
                    if (!((diff >> b) & 1u)) {
                        continue;
                    }

                    u32 usage = f->usage_base + i * 8u + b;
                    u8 down = (u8)((keys[i] >> b) & 1u);

                    if (usage >= HID_USAGE_KEYBOARD_LCTRL && usage <= HID_USAGE_KEYBOARD_RGUI) {
                        u8 bit = (u8)(1u << (usage - HID_USAGE_KEYBOARD_LCTRL));
                        mods = down ? (u8)(mods | bit) : (u8)(mods & ~bit);
                        hid_emit_mods(h, mods);
                    } else if (usage >= HID_USAGE_KEYBOARD_aA && usage < HID_USAGE_KEYBOARD_LCTRL) {
                        hid_emit_usage((u8)usage, down, mods);

                        if (down && usage != HID_USAGE_KEYBOARD_CAPS_LOCK &&
                            usage != HID_USAGE_KEYBOARD_NUM_LOCK) {
                            h->rep_usage = (u8)usage;
                            h->rep_next = g_ticks + HZ / 2;
                        } else if (!down && h->rep_usage == (u8)usage) {
                            h->rep_usage = 0;
                        }
                    }
                }
                h->prev[i] = keys[i];
            }
            return;
        }

        /* Report-ID-prefixed 6KRO/byte-array keyboard report */
        if (f->key_len >= 1 && keys[0] == HID_USAGE_KEYBOARD_ROLLOVER) {
            return;
        }

        for (u32 i = 0; i < f->key_len; i++) {
            u8 u = h->prev[i];
            if (u < HID_USAGE_KEYBOARD_aA) {
                continue;
            }

            int still = 0;
            for (u32 j = 0; j < f->key_len; j++) {
                if (keys[j] == u) {
                    still = 1;
                    break;
                }
            }

            if (!still) {
                hid_emit_usage(u, 0, mods);

                if (h->rep_usage == u) {
                    h->rep_usage = 0;
                }
            }
        }
        for (u32 i = 0; i < f->key_len; i++) {
            u8 u = keys[i];
            if (u < HID_USAGE_KEYBOARD_aA) {
                continue;
            }

            int was = 0;
            for (u32 j = 0; j < f->key_len; j++) {
                if (h->prev[j] == u) {
                    was = 1;
                    break;
                }
            }

            if (!was) {
                hid_emit_usage(u, 1, mods);

                if (u != HID_USAGE_KEYBOARD_CAPS_LOCK && u != HID_USAGE_KEYBOARD_NUM_LOCK) {
                    h->rep_usage = u;
                    h->rep_next = g_ticks + HZ / 2;
                }
            }
        }
        memcpy(h->prev, keys, f->key_len);
        return;
    }

    /* Fallback heuristic if no Report Descriptor matched and len > 8 */
    if (len == 9 && rep[0] != 0 && rep[2] == 0) {
        rep++;
        len = 8;
    } else if (len >= 14) {
        u32 off = (len >= 16 && rep[0] >= 1 && rep[0] <= 15) ? 1u : 0u;
        u8 mods = rep[off];
        u32 boff = off + 1u;

        u32 blen = len - boff;
        if (blen > 24) {
            blen = 24;
        }

        hid_emit_mods(h, mods);
        for (u32 i = 0; i < blen; i++) {
            u8 diff = (u8)(rep[boff + i] ^ h->prev[i]);
            if (!diff) {
                continue;
            }

            for (u32 b = 0; b < 8; b++) {
                if (!((diff >> b) & 1u)) {
                    continue;
                }

                u8 usage = (u8)(i * 8u + b);
                u8 down = (u8)((rep[boff + i] >> b) & 1u);

                if (usage >= HID_USAGE_KEYBOARD_aA) {
                    hid_emit_usage(usage, down, mods);

                    if (down && usage != HID_USAGE_KEYBOARD_CAPS_LOCK &&
                        usage != HID_USAGE_KEYBOARD_NUM_LOCK) {
                        h->rep_usage = usage;
                        h->rep_next = g_ticks + HZ / 2;
                    } else if (!down && h->rep_usage == usage) {
                        h->rep_usage = 0;
                    }
                }
            }
            h->prev[i] = rep[boff + i];
        }
        return;
    }

    /* Standard 8-byte USB HID Boot Keyboard report */
    if (len < 8 || rep[2] == HID_USAGE_KEYBOARD_ROLLOVER) {
        return;
    }

    hid_emit_mods(h, rep[0]);
    for (int i = 2; i < 8; i++) {
        u8 u = h->prev[i];
        if (u >= HID_USAGE_KEYBOARD_aA && !hid_in_arr(u, rep + 2)) {
            hid_emit_usage(u, 0, rep[0]);

            if (h->rep_usage == u) {
                h->rep_usage = 0;
            }
        }
    }
    for (int i = 2; i < 8; i++) {
        u8 u = rep[i];
        if (u >= HID_USAGE_KEYBOARD_aA && !hid_in_arr(u, h->prev + 2)) {
            hid_emit_usage(u, 1, rep[0]);

            if (u != HID_USAGE_KEYBOARD_CAPS_LOCK && u != HID_USAGE_KEYBOARD_NUM_LOCK) {
                h->rep_usage = u;
                h->rep_next = g_ticks + HZ / 2;
            }
        }
    }
    memcpy(h->prev, rep, 8);
}

static void hid_mouse_report(XhciHid *h, const u8 *rep, u32 len)
{
    if (len < 3) {
        return;
    }

    h->last_len = (u8)(len < 16 ? len : 16);
    memcpy(h->last_raw, rep, h->last_len);
    InputEvent e = {EV_MOUSE};
    e.buttons = rep[0] & 7;
    e.dx = (i16)(i8)rep[1];
    e.dy = (i16)(i8)rep[2];

    if (len >= 4) {
        e.wheel = (i16)(i8)rep[3];
    }

    input_emit_event(&e);
}

static void hid_queue_in(XhciCtrl *c, XhciHid *h)
{
    ring_push(&h->ring, (u64)h->buf, h->mps, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    ring_doorbell(c, h->slot_id, h->dci);
}

/* ----------------------------------------------------- event processing */

static int uac_on_xfer_evt(XhciCtrl *c, u8 slot, u8 ep_id, u32 cc);
static void uac_poll_all(void);

static void xhci_poll_ctrl(XhciCtrl *c)
{
    if (!c->present || c->failed) {
        return;
    }

    int handled = 0;
    for (int guard = 0; guard < EVT_TRBS; guard++) {
        volatile XhciTrb *e = &c->evt[c->evt_idx];

        u32 ctrl = e->ctrl;
        if ((ctrl & TRB_C) != c->evt_ccs) {
            break;
        }

        u64 param = e->param;
        u32 status = e->status;
        u32 type = TRB_GET_TYPE(ctrl);
        u32 cc = (status >> 24) & 0xFFu;
        u8 slot = (u8)((ctrl >> 24) & 0xFFu);
        u8 ep_id = (u8)((ctrl >> 16) & 0x1Fu);

        if (++c->evt_idx == EVT_TRBS) {
            c->evt_idx = 0;
            c->evt_ccs ^= 1u;
        }

        handled = 1;

        if (type == TRB_CMD_EVT) {
            if (c->cmd_trb_pa && param == c->cmd_trb_pa) {
                c->cmd_cc = cc;
                c->cmd_slot = slot;
                c->cmd_done = 1;
                sched_wake(&c->cmd);
            }
        } else if (type == TRB_PORT_EVT) {
            u8 port = (u8)((param >> 24) & 0xFFu);
            if (s_hotplug_ready && port >= 1 && port < 64) {
                c->hotplug_mask |= (1ull << port);
                sched_wake(&s_hotplug_wait);
            }
        } else if (type == TRB_XFER_EVT) {
            if (ep_id == 1 && c->ep0_slot && slot == c->ep0_slot) {
                if (c->ep0_data_pa && param == c->ep0_data_pa && cc == CC_SHORT_PKT) {
                    /* Short packet in Data stage: record residual and wait for Status TRB. */
                    c->ep0_rem = status & 0xFFFFFFu;
                    c->ep0_have_rem = 1;
                } else if ((c->ep0_status_pa && param == c->ep0_status_pa) ||
                           (c->ep0_setup_pa && param == c->ep0_setup_pa) ||
                           (c->ep0_data_pa && param == c->ep0_data_pa)) {
                    c->ep0_cc = cc;

                    if (!c->ep0_have_rem) {
                        c->ep0_rem = status & 0xFFFFFFu;
                    }

                    c->ep0_done = 1;
                    sched_wake(&c->ep0);
                }

                /* Stale/unmatched EP0 transfer event is ignored. */
            } else if (c->bulk_slot && slot == c->bulk_slot && ep_id == c->bulk_dci) {
                if (c->bulk_trb_pa && param == c->bulk_trb_pa) {
                    c->bulk_cc = (c->bulk_short && cc == CC_SUCCESS) ? CC_SHORT_PKT : cc;
                    c->bulk_rem = status & 0xFFFFFFu;
                    c->bulk_done = 1;
                    sched_wake(&c->bulk_done);
                } else if (c->bulk_trb_pa && cc == CC_SHORT_PKT) {
                    /* Short packet on an intermediate TRB of a chained TD;
                       the controller will still post the IOC event on bulk_trb_pa. */
                    c->bulk_short = 1;
                } else if (c->bulk_trb_pa && cc != CC_SUCCESS) {
                    /* Error (e.g. STALL) on an intermediate TRB stops the TD immediately. */
                    c->bulk_cc = cc;
                    c->bulk_rem = status & 0xFFFFFFu;
                    c->bulk_done = 1;
                    sched_wake(&c->bulk_done);
                }

                /* Stale/unmatched bulk transfer event (e.g. late after timeout) is ignored. */
            } else if (uac_on_xfer_evt(c, slot, ep_id, cc)) {
                /* USB Audio Isochronous OUT completion handled */
            } else {
                for (int i = 0; i < XHCI_MAX_HID; i++) {
                    XhciHid *h = &s_hids[i];
                    if (h->used && &s_ctrls[h->ctrl_idx] == c && h->slot_id == slot &&
                        h->dci == ep_id) {
                        if (cc == CC_SUCCESS || cc == CC_SHORT_PKT) {
                            u32 rem = status & 0xFFFFFFu;
                            u32 got = rem <= h->mps ? h->mps - rem : 0;
                            h->err_cnt = 0;
                            h->packets++;

                            if (h->proto == USB_INTERFACE_PROTOCOL_KEYBOARD) {
                                hid_kbd_report(h, h->buf, got);
                            } else if (h->proto == USB_INTERFACE_PROTOCOL_MOUSE) {
                                hid_mouse_report(h, h->buf, got);
                            }

                            hid_queue_in(c, h);
                        } else if (s_hotplug_ready && !c->failed) {
                            if (h->err_cnt < 5) {
                                h->err_cnt++;
                                h->need_reset = 1;
                                sched_wake(&s_hotplug_wait);
                            } else if (h->err_cnt == 5) {
                                h->err_cnt++;
                                kprintf("usb: HID %d (slot %u ep 0x%02x) stopped after 5 errors "
                                        "(cc=%u)\n",
                                        i, h->slot_id, USB_DIR_IN | (h->dci / 2), cc);
                            }
                        }

                        break;
                    }
                }
            }
        }
    }

    if (handled) {
        wr32(c->op, OP_USBSTS, USBSTS_EINT);
        wr32(c->rt, IR_IMAN, rd32(c->rt, IR_IMAN) | IMAN_IP);
        wr64(c->rt, IR_ERDP, ((u64)&c->evt[c->evt_idx]) | ERST_EHB);
    }
}

static void xhci_irq(void *arg)
{
    XhciCtrl *c = (XhciCtrl *)arg;
    c->irqs++;
    xhci_poll_ctrl(c);
}

void xhci_poll(void)
{
    for (int i = 0; i < s_nctrls; i++) {
        xhci_poll_ctrl(&s_ctrls[i]);
    }
    uac_poll_all();
    for (int i = 0; i < XHCI_MAX_HID; i++) {
        XhciHid *h = &s_hids[i];
        if (!h->used || h->proto != USB_INTERFACE_PROTOCOL_KEYBOARD || !h->rep_usage) {
            continue;
        }

        if (g_ticks >= h->rep_next) {
            const XhciKbdFmt *f = h->last_len ? hid_match_fmt(h, h->last_raw, h->last_len) : NULL;
            int held = 0;

            if (f && f->is_nkro) {
                if (h->rep_usage >= f->usage_base) {
                    u32 bit = h->rep_usage - f->usage_base;
                    if (bit / 8 < f->key_len && ((h->prev[bit / 8] >> (bit & 7)) & 1u)) {
                        held = 1;
                    }
                }
            } else if (f) {
                for (u32 k = 0; k < f->key_len; k++) {
                    if (h->prev[k] == h->rep_usage) {
                        held = 1;
                        break;
                    }
                }
            } else {
                held = hid_in_arr(h->rep_usage, h->prev + 2);
            }

            if (held) {
                hid_emit_usage(h->rep_usage, 1, h->prev_mods);
                h->rep_next = g_ticks + (HZ / 15 ? HZ / 15 : 1);
            } else {
                h->rep_usage = 0;
            }
        }
    }
}

/* ------------------------------------ commands, control & bulk xfers */

static int xhci_cmd(XhciCtrl *c, u64 param, u32 status, u32 ctrl, u8 *slot_out)
{
    if (!xhci_ctrl_ok(c)) {
        return 0;
    }

    c->cmd_done = 0;
    c->cmd_cc = 0;
    c->cmd_slot = 0;
    c->cmd_trb_pa = ring_push(&c->cmd, param, status, ctrl);
    ring_doorbell(c, 0, 0);

    u64 end = g_ticks + 2 * HZ;
    for (;;) {
        xhci_poll_ctrl(c);

        if (c->cmd_done) {
            break;
        }

        if (!xhci_ctrl_ok(c) || g_ticks > end) {
            c->cmd_trb_pa = 0;
            return 0;
        }

        sched_sleep(&c->cmd, 1);
    }
    c->cmd_trb_pa = 0;

    if (slot_out) {
        *slot_out = c->cmd_slot;
    }

    return c->cmd_cc == CC_SUCCESS;
}

static int xhci_ctrl_xfer(XhciCtrl *c, u8 slot, u8 req_type, u8 req, u16 val, u16 idx, void *data,
                          u16 len)
{
    if (!xhci_ctrl_ok(c) || slot == 0 || slot > c->nslots || len > PAGE_SIZE) {
        return 0;
    }

    int dir_in = (req_type & USB_DIR_IN) != 0;
    u64 setup =
        (u64)req_type | ((u64)req << 8) | ((u64)val << 16) | ((u64)idx << 32) | ((u64)len << 48);
    u32 trt = len == 0 ? 0u : dir_in ? TRB_DATA_IN : TRB_DATA_OUT;

    if (len && !dir_in && data) {
        memcpy(c->ep0_buf, data, len);
    }

    XhciRing *r = &c->ep0[slot];
    c->ep0_done = 0;
    c->ep0_have_rem = 0;
    c->ep0_slot = slot;
    c->ep0_cc = 0;
    c->ep0_rem = 0;

    c->ep0_setup_pa = ring_push(r, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | (trt << 16));
    c->ep0_data_pa =
        len ? ring_push(r, (u64)c->ep0_buf, len, TRB_TYPE(TRB_DATA) | (dir_in ? TRB_DIR_IN : 0u))
            : 0;
    u32 st_dir = (len && dir_in) ? 0u : TRB_DIR_IN;
    c->ep0_status_pa = ring_push(r, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | st_dir);
    ring_doorbell(c, slot, 1);

    u64 end = g_ticks + 2 * HZ;
    for (;;) {
        xhci_poll_ctrl(c);

        if (c->ep0_done) {
            break;
        }

        if (!xhci_ctrl_ok(c)) {
            c->ep0_slot = 0;
            c->ep0_setup_pa = c->ep0_data_pa = c->ep0_status_pa = 0;
            return 0;
        }

        if (g_ticks > end) {
            c->ep0_slot = 0;
            c->ep0_setup_pa = c->ep0_data_pa = c->ep0_status_pa = 0;

            if (xhci_ctrl_ok(c)) {
                xhci_cmd(c, 0, 0, TRB_TYPE(TRB_STOP_EP) | (1u << 16) | ((u32)slot << 24), NULL);
                u64 deq = ((u64)&r->trbs[r->idx]) | (r->pcs & 1u);
                xhci_cmd(c, deq, 0, TRB_TYPE(TRB_SET_DEQ) | (1u << 16) | ((u32)slot << 24), NULL);
            }

            return 0;
        }

        sched_sleep(&c->ep0, 1);
    }
    c->ep0_slot = 0;
    c->ep0_setup_pa = c->ep0_data_pa = c->ep0_status_pa = 0;

    if (c->ep0_cc != CC_SUCCESS && c->ep0_cc != CC_SHORT_PKT) {
        /* Recover halted EP0 (DCI 1) after STALL or transfer error so later control transfers
         * succeed. */
        if (xhci_ctrl_ok(c)) {
            xhci_cmd(c, 0, 0, TRB_TYPE(TRB_RESET_EP) | (1u << 16) | ((u32)slot << 24), NULL);
            u64 deq = ((u64)&r->trbs[r->idx]) | (r->pcs & 1u);
            xhci_cmd(c, deq, 0, TRB_TYPE(TRB_SET_DEQ) | (1u << 16) | ((u32)slot << 24), NULL);
        }

        return 0;
    }

    if (len && dir_in && data) {
        memcpy(data, c->ep0_buf, len);
    }

    return 1;
}

static void xhci_clear_halt(XhciCtrl *c, u8 slot, u8 ep_addr, u8 dci, XhciRing *r)
{
    xhci_cmd(c, 0, 0, TRB_TYPE(TRB_RESET_EP) | ((u32)dci << 16) | ((u32)slot << 24), NULL);
    xhci_ctrl_xfer(c, slot, USB_RECIP_ENDPOINT, USB_REQ_CLEAR_FEATURE, USB_ENDPOINT_HALT, ep_addr,
                   NULL, 0);
    u64 deq = ((u64)&r->trbs[r->idx]) | (r->pcs & 1u);
    xhci_cmd(c, deq, 0, TRB_TYPE(TRB_SET_DEQ) | ((u32)dci << 16) | ((u32)slot << 24), NULL);
}

static void xhci_stop_ep(XhciCtrl *c, u8 slot, u8 dci, XhciRing *r)
{
    xhci_cmd(c, 0, 0, TRB_TYPE(TRB_STOP_EP) | ((u32)dci << 16) | ((u32)slot << 24), NULL);
    u64 deq = ((u64)&r->trbs[r->idx]) | (r->pcs & 1u);
    xhci_cmd(c, deq, 0, TRB_TYPE(TRB_SET_DEQ) | ((u32)dci << 16) | ((u32)slot << 24), NULL);
}

/* Returns 1 on success/short packet, 0 on STALL (halt cleared), -1 on timeout/disconnect/error. */
static int xhci_bulk_wait(XhciCtrl *c, u8 root_port, u8 slot, u8 ep_addr, u8 dci, XhciRing *r,
                          u32 len, u32 *got_out)
{
    /* Brief poll only on controllers without working IRQs; IRQ-driven ones wake via xhci_irq. */
    if (c->vector < 0 || c->irqs == 0) {
        u64 spin_end = time_us() + 150ull;
        for (;;) {
            xhci_poll_ctrl(c);

            if (c->bulk_done) {
                break;
            }

            if (time_us() >= spin_end) {
                break;
            }

            _mm_pause();
        }
    }

    u64 end = g_ticks + 5 * HZ;
    u64 step = (c->vector >= 0 && c->irqs > 0 && HZ >= 200) ? (HZ / 200) : 1;
    for (;;) {
        xhci_poll_ctrl(c);

        if (c->bulk_done) {
            break;
        }

        if (!xhci_ctrl_ok(c)) {
            c->bulk_slot = 0;
            c->bulk_dci = 0;
            c->bulk_trb_pa = 0;
            return -1;
        }

        if (root_port >= 1 && root_port <= c->max_ports &&
            !(rd32(c->op, OP_PORTSC(root_port)) & PORTSC_CCS)) {
            c->bulk_slot = 0;
            c->bulk_dci = 0;
            c->bulk_trb_pa = 0;
            xhci_stop_ep(c, slot, dci, r);
            return -1;
        }

        if (g_ticks > end) {
            c->bulk_slot = 0;
            c->bulk_dci = 0;
            c->bulk_trb_pa = 0;

            if (xhci_ctrl_ok(c)) {
                xhci_stop_ep(c, slot, dci, r);
            }

            return -1;
        }

        sched_sleep(&c->bulk_done, step);
    }
    c->bulk_slot = 0;
    c->bulk_dci = 0;
    c->bulk_trb_pa = 0;

    if (c->bulk_cc == CC_STALL) {
        xhci_clear_halt(c, slot, ep_addr, dci, r);
        return 0;
    }

    if (c->bulk_cc != CC_SUCCESS && c->bulk_cc != CC_SHORT_PKT) {
        xhci_stop_ep(c, slot, dci, r);
        xhci_cmd(c, 0, 0, TRB_TYPE(TRB_RESET_EP) | ((u32)dci << 16) | ((u32)slot << 24), NULL);
        u64 deq = ((u64)&r->trbs[r->idx]) | (r->pcs & 1u);
        xhci_cmd(c, deq, 0, TRB_TYPE(TRB_SET_DEQ) | ((u32)dci << 16) | ((u32)slot << 24), NULL);
        return -1;
    }

    if (got_out) {
        if (c->bulk_short) {
            *got_out = len > 0 ? len - 1u : 0u;
        } else {
            *got_out = c->bulk_rem <= len ? len - c->bulk_rem : 0;
        }
    }

    return 1;
}

static int xhci_bulk_xfer(XhciCtrl *c, u8 root_port, u8 slot, u8 ep_addr, u8 dci, XhciRing *r,
                          u64 pa, u32 len, u32 *got_out)
{
    if (!xhci_ctrl_ok(c)) {
        return -1;
    }

    c->bulk_done = 0;
    c->bulk_short = 0;
    c->bulk_slot = slot;
    c->bulk_dci = dci;
    c->bulk_cc = 0;
    c->bulk_rem = len;
    c->bulk_trb_pa = ring_push(r, pa, len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    ring_doorbell(c, slot, dci);
    return xhci_bulk_wait(c, root_port, slot, ep_addr, dci, r, len, got_out);
}

/* Chained Normal TRB transfer for an arbitrary mapped buffer (user pages must
   be pinned by the caller). Coalesces physically contiguous pages within each
   64 KB boundary; at most 36 TRBs for MSC_MAX_XFER_SS (128 KB). */
static int xhci_bulk_xfer_buf(XhciCtrl *c, u8 root_port, u8 slot, u8 ep_addr, u8 dci, u16 mps,
                              XhciRing *r, const void *buf, u32 len, u32 *got_out)
{
    if (!xhci_ctrl_ok(c)) {
        return -1;
    }

    struct {
        u64 pa;
        u32 len;
    } segs[68];
    u32 nseg = 0, rem = len;
    const u8 *p = (const u8 *)buf;

    if (!mps) {
        mps = 512;
    }

    while (rem) {
        u64 pa = disk_dma_addr(p);
        if (!pa) {
            return -1;
        }

        u32 k = PAGE_SIZE - (u32)((u64)p & (PAGE_SIZE - 1));
        if (k > rem) {
            k = rem;
        }

        if (!c->ac64 && pa + k > 0x100000000ull) {
            return -1;
        }

        /* Coalesce with previous segment if physically contiguous and in the same 64 KB chunk. */
        if (nseg > 0 && segs[nseg - 1].pa + segs[nseg - 1].len == pa &&
            (segs[nseg - 1].pa >> TRB_MAX_BUFF_SHIFT) == (pa >> TRB_MAX_BUFF_SHIFT) &&
            segs[nseg - 1].len + k <= TRB_MAX_BUFF_SIZE) {
            segs[nseg - 1].len += k;
        } else {
            if (nseg >= ARRAY_LEN(segs)) {
                return -1;
            }

            segs[nseg].pa = pa;
            segs[nseg].len = k;
            nseg++;
        }

        p += k;
        rem -= k;
    }

    if (!nseg) {
        return 1;
    }

    c->bulk_done = 0;
    c->bulk_short = 0;
    c->bulk_slot = slot;
    c->bulk_dci = dci;
    c->bulk_cc = 0;
    c->bulk_rem = len;

    u32 total_pkts = (len + mps - 1u) / mps;
    u32 done = 0;
    u64 last_pa = 0;
    for (u32 i = 0; i < nseg; i++) {
        done += segs[i].len;
        u32 td_size = 0;

        if (i + 1 < nseg) {
            u32 rem_pkts = total_pkts - (done / mps);
            td_size = rem_pkts > 31u ? 31u : rem_pkts;
        }

        u32 status = segs[i].len | (td_size << 17);
        u32 ctrl = TRB_TYPE(TRB_NORMAL) | TRB_ISP | (i + 1 < nseg ? TRB_CHAIN : TRB_IOC);
        last_pa = ring_push(r, segs[i].pa, status, ctrl);
    }
    c->bulk_trb_pa = last_pa;
    ring_doorbell(c, slot, dci);
    return xhci_bulk_wait(c, root_port, slot, ep_addr, dci, r, len, got_out);
}

#include "xhci_msc.inl"
#include "xhci_audio.inl"

/* ------------------------------------------- device & hub enumeration */

static u32 hid_interval(u8 speed, u8 bInterval)
{
    if (speed >= 3) {
        if (bInterval < 1) {
            return 3;
        }

        return bInterval > XHCI_MAX_INTERVAL ? 15u : (u32)(bInterval - 1);
    }

    u32 uf = (u32)(bInterval ? bInterval : 10) * 8u;
    u32 exp = 3;
    while (exp < 10 && (1u << (exp + 1)) <= uf) {
        exp++;
    }
    return exp;
}

static int xhci_config_hid_ep(XhciCtrl *c, int ctrl_idx, u8 root_port, u8 slot, u8 speed, u16 vid,
                              u16 pid, u8 iface, u8 proto, u8 ep_addr, u16 mps, u8 bInterval,
                              u16 rdesc_len)
{
    int hslot = -1;
    for (int i = 0; i < XHCI_MAX_HID; i++) {
        if (!s_hids[i].used) {
            hslot = i;
            break;
        }
    }

    if (hslot < 0) {
        return 0;
    }

    u8 ep_num = ep_addr & USB_ENDPOINT_NUMBER_MASK;
    if (ep_num == 0 || ep_num > 15) {
        return 0;
    }

    u8 dci = (u8)(ep_num * 2u + 1u);

    if (mps < 4) {
        mps = 8;
    }

    if (mps > 64) {
        mps = 64;
    }

    XhciTrb *tr_page = (XhciTrb *)page_alloc();

    u8 *dma_buf = (u8 *)page_alloc();
    if (!tr_page || !dma_buf) {
        if (tr_page) {
            page_free(tr_page);
        }

        if (dma_buf) {
            page_free(dma_buf);
        }

        return 0;
    }

    XhciHid *h = &s_hids[hslot];
    memset(h, 0, sizeof *h);
    ring_init(&h->ring, tr_page);

    memset(c->in_ctx, 0, PAGE_SIZE);
    u32 *icc = ctx_slot_ptr(c, c->in_ctx, 0);
    u32 *in_slot = ctx_slot_ptr(c, c->in_ctx, 1);
    u32 *dev_slot = ctx_slot_ptr(c, c->dev_ctx[slot], 0);
    icc[1] = SLOT_FLAG | (1u << dci);
    memcpy(in_slot, dev_slot, c->csz ? 64u : 32u);

    u32 old_ent = (in_slot[0] >> 27) & (LAST_CTX_MASK >> 27);
    if (dci > old_ent) {
        in_slot[0] = (in_slot[0] & ~LAST_CTX_MASK) | LAST_CTX(dci);
    }

    u32 *ep = ctx_slot_ptr(c, c->in_ctx, (int)dci + 1);
    u32 iv = hid_interval(speed, bInterval);
    ep[0] = (iv << 16);
    ep[1] = ERROR_COUNT(3) | EP_TYPE(INT_IN_EP) | MAX_PACKET(mps);
    u64 tr_pa = (u64)tr_page | EP_CTX_CYCLE_MASK;
    ep[2] = (u32)tr_pa;
    ep[3] = (u32)(tr_pa >> 32);
    ep[4] = ((u32)mps << 16) | (u32)(mps > 8 ? mps : 8);

    if (!xhci_cmd(c, (u64)c->in_ctx, 0, TRB_TYPE(TRB_CONFIG_EP) | ((u32)slot << 24), NULL)) {
        page_free(tr_page);
        page_free(dma_buf);
        return 0;
    }

    int set_ok = xhci_ctrl_xfer(c, slot, USB_TYPE_CLASS | USB_RECIP_INTERFACE, HID_REQ_SET_PROTOCOL,
                                HID_BOOT_PROTOCOL, iface, NULL, 0);
    xhci_ctrl_xfer(c, slot, USB_TYPE_CLASS | USB_RECIP_INTERFACE, HID_REQ_SET_IDLE, 0, iface, NULL,
                   0);
    sleep_ms(2);
    h->boot_ok = (u8)(set_ok != 0);
    h->rdesc_len = rdesc_len;

    if (proto == USB_INTERFACE_PROTOCOL_KEYBOARD) {
        u16 want = (rdesc_len > 0 && rdesc_len <= 1024) ? rdesc_len : 256;

        u8 *rdesc = (u8 *)page_alloc();
        if (rdesc) {
            if (xhci_ctrl_xfer(c, slot, USB_DIR_IN | USB_RECIP_INTERFACE, USB_REQ_GET_DESCRIPTOR,
                               HID_DT_REPORT << 8, iface, rdesc, want)) {
                u32 rlen = c->ep0_rem <= want ? want - c->ep0_rem : 0;
                if (rlen > 0) {
                    hid_parse_rdesc(h, rdesc, rlen);
                }
            }

            page_free(rdesc);
        }
    }

    h->used = 1;
    h->ctrl_idx = ctrl_idx;
    h->root_port = root_port;
    h->slot_id = slot;
    h->dci = dci;
    h->proto = proto;
    h->iface = iface;
    h->mps = mps;
    h->vid = vid;
    h->pid = pid;
    h->buf = dma_buf;

    if (hslot >= s_nhids) {
        s_nhids = hslot + 1;
    }

    c->hids++;

    hid_queue_in(c, h);
    return 1;
}

static void xhci_enum_device(XhciCtrl *c, int ctrl_idx, u8 root_port, u32 route, u8 speed,
                             u8 tt_slot, u8 tt_port, int depth);

static void xhci_enum_hub(XhciCtrl *c, int ctrl_idx, u8 slot, u8 root_port, u32 route, u8 speed,
                          u8 cfg_val, u8 tt_slot, u8 tt_port, int depth)
{
    if (!xhci_ctrl_xfer(c, slot, 0x00, USB_REQ_SET_CONFIGURATION, cfg_val, 0, NULL, 0)) {
        return;
    }

    u8 hdesc[16];
    memset(hdesc, 0, sizeof hdesc);

    u16 dtype = speed >= 4 ? (USB_DT_SS_HUB << 8) : (USB_DT_HUB << 8);
    if (!xhci_ctrl_xfer(c, slot, USB_DIR_IN | USB_RT_HUB, USB_REQ_GET_DESCRIPTOR, dtype, 0, hdesc,
                        speed >= 4 ? USB_DT_SS_HUB_SIZE : 9)) {
        return;
    }

    u8 nports = hdesc[USB_HUBDESC_OFF_NBR_PORTS];
    if (nports == 0 || nports > USB_SS_MAXPORTS) {
        return;
    }

    u8 pwr_ms = hdesc[USB_HUBDESC_OFF_PWR_ON_2_PWR_GOOD];

    memset(c->in_ctx, 0, PAGE_SIZE);
    u32 *icc = ctx_slot_ptr(c, c->in_ctx, 0);
    u32 *in_slot = ctx_slot_ptr(c, c->in_ctx, 1);
    u32 *dev_slot = ctx_slot_ptr(c, c->dev_ctx[slot], 0);
    icc[1] = SLOT_FLAG;
    memcpy(in_slot, dev_slot, c->csz ? 64u : 32u);
    in_slot[0] |= DEV_HUB;
    in_slot[1] = (in_slot[1] & 0x00FFFFFFu) | ((u32)nports << 24);

    if (speed == 3) {
        u32 ttt = (hdesc[USB_HUBDESC_OFF_CHAR] >> 5) & (HUB_CHAR_TTTT >> 5);
        in_slot[2] = (in_slot[2] & ~(3u << 16)) | (ttt << 16);
    }

    if (!xhci_cmd(c, (u64)c->in_ctx, 0, TRB_TYPE(TRB_CONFIG_EP) | ((u32)slot << 24), NULL)) {
        return;
    }

    if (speed >= 4) {
        xhci_ctrl_xfer(c, slot, USB_RT_HUB, HUB_SET_DEPTH, (u16)depth, 0, NULL, 0);
    }

    c->hubs++;

    for (u8 p = 1; p <= nports; p++) {
        xhci_ctrl_xfer(c, slot, USB_RT_PORT, USB_REQ_SET_FEATURE, USB_PORT_FEAT_POWER, p, NULL, 0);
    }

    u64 wait_ms = (u64)pwr_ms * 2 + 20;
    if (wait_ms > 200) {
        wait_ms = 200;
    }

    sleep_ms(wait_ms);

    for (u8 p = 1; p <= nports; p++) {
        u8 pst[4] = {0};

        if (!xhci_ctrl_xfer(c, slot, USB_DIR_IN | USB_RT_PORT, USB_REQ_GET_STATUS, 0, p, pst, 4)) {
            continue;
        }

        u16 st = (u16)(pst[0] | (pst[1] << 8));
        if (!(st & USB_PORT_STAT_CONNECTION)) {
            continue;
        }

        if (!xhci_ctrl_xfer(c, slot, USB_RT_PORT, USB_REQ_SET_FEATURE, USB_PORT_FEAT_RESET, p, NULL,
                            0)) {
            continue;
        }

        u64 end = g_ticks + HZ / 2;
        int ok = 0;
        while (g_ticks <= end) {
            sleep_ms(10);

            if (!xhci_ctrl_xfer(c, slot, USB_DIR_IN | USB_RT_PORT, USB_REQ_GET_STATUS, 0, p, pst,
                                4)) {
                break;
            }

            st = (u16)(pst[0] | (pst[1] << 8));

            u16 ch = (u16)(pst[2] | (pst[3] << 8));
            if (!(st & USB_PORT_STAT_RESET) || (ch & USB_PORT_STAT_C_RESET)) {
                ok = 1;
                break;
            }
        }

        if (!ok) {
            kprintf("usb: hub ctrl %d p%u->hp%u reset fail st=0x%04x\n", ctrl_idx, root_port, p,
                    st);
            continue;
        }

        xhci_ctrl_xfer(c, slot, USB_RT_PORT, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_RESET, p, NULL,
                       0);
        xhci_ctrl_xfer(c, slot, USB_RT_PORT, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_CONNECTION, p,
                       NULL, 0);
        sleep_ms(10);

        if (!xhci_ctrl_xfer(c, slot, USB_DIR_IN | USB_RT_PORT, USB_REQ_GET_STATUS, 0, p, pst, 4)) {
            continue;
        }

        st = (u16)(pst[0] | (pst[1] << 8));
        if (!(st & USB_PORT_STAT_ENABLE)) {
            kprintf("usb: hub ctrl %d p%u->hp%u not enabled st=0x%04x\n", ctrl_idx, root_port, p,
                    st);
            continue;
        }

        u8 cspeed;

        if (speed >= 4) {
            cspeed = 4;
        } else if (st & USB_PORT_STAT_LOW_SPEED) {
            cspeed = 2;
        } else if (st & USB_PORT_STAT_HIGH_SPEED) {
            cspeed = 3;
        } else {
            cspeed = 1;
        }

        u32 child_route = route | ((u32)(p & 0xFu) << (depth * 4));
        u8 child_tt_slot = tt_slot;
        u8 child_tt_port = tt_port;

        if (speed == 3 && (cspeed == 1 || cspeed == 2)) {
            child_tt_slot = slot;
            child_tt_port = p;
        }

        xhci_enum_device(c, ctrl_idx, root_port, child_route, cspeed, child_tt_slot, child_tt_port,
                         depth + 1);
    }
}

static void xhci_enum_device(XhciCtrl *c, int ctrl_idx, u8 root_port, u32 route, u8 speed,
                             u8 tt_slot, u8 tt_port, int depth)
{
    u8 slot = 0;
    if (!xhci_cmd(c, 0, 0, TRB_TYPE(TRB_ENABLE_SLOT), &slot) || slot == 0 || slot > c->nslots) {
        return;
    }

    u8 *dctx = (u8 *)page_alloc();

    XhciTrb *ep0_page = (XhciTrb *)page_alloc();
    if (!dctx || !ep0_page) {
        if (dctx) {
            page_free(dctx);
        }

        if (ep0_page) {
            page_free(ep0_page);
        }

        xhci_cmd(c, 0, 0, TRB_TYPE(TRB_DISABLE_SLOT) | ((u32)slot << 24), NULL);
        return;
    }

    c->dev_ctx[slot] = dctx;
    c->dcbaa[slot] = (u64)dctx;
    ring_init(&c->ep0[slot], ep0_page);

    memset(c->in_ctx, 0, PAGE_SIZE);
    u32 *icc = ctx_slot_ptr(c, c->in_ctx, 0);
    u32 *sc = ctx_slot_ptr(c, c->in_ctx, 1);
    u32 *ep0 = ctx_slot_ptr(c, c->in_ctx, 2);
    icc[1] = SLOT_FLAG | EP0_FLAG;
    sc[0] = (route & ROUTE_STRING_MASK) | ((u32)speed << 20) | LAST_CTX(1);
    sc[1] = (u32)root_port << 16;

    if (tt_slot && (speed == 1 || speed == 2)) {
        sc[2] = (u32)tt_slot | ((u32)tt_port << 8);
    }

    u32 init_mps = speed == 2 ? 8u : speed == 1 ? 8u : speed == 3 ? 64u : 512u;
    ep0[1] = ERROR_COUNT(3) | EP_TYPE(CTRL_EP) | MAX_PACKET(init_mps);
    u64 ep0_pa = (u64)ep0_page | EP_CTX_CYCLE_MASK;
    ep0[2] = (u32)ep0_pa;
    ep0[3] = (u32)(ep0_pa >> 32);
    ep0[4] = 8u;

    int fail_step = 0;

    if (!xhci_cmd(c, (u64)c->in_ctx, 0, TRB_TYPE(TRB_ADDR_DEV) | ((u32)slot << 24), NULL)) {
        fail_step = 1;
        goto fail_slot;
    }

    sleep_ms(10);

    u8 ddesc[USB_DT_DEVICE_SIZE];
    memset(ddesc, 0, sizeof ddesc);

    if (!xhci_ctrl_xfer(c, slot, USB_DIR_IN, USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8, 0, ddesc,
                        8)) {
        fail_step = 2;
        goto fail_slot;
    }

    u32 real_mps =
        speed >= 4 ? (1u << ddesc[USB_DEVDESC_OFF_MAXPKT0]) : (u32)ddesc[USB_DEVDESC_OFF_MAXPKT0];
    if (real_mps >= 8 && real_mps != init_mps) {
        memset(c->in_ctx, 0, PAGE_SIZE);
        icc[1] = EP0_FLAG;
        memcpy(ep0, ctx_slot_ptr(c, dctx, 1), c->csz ? 64u : 32u);
        ep0[1] = (ep0[1] & 0x0000FFFFu) | MAX_PACKET(real_mps);
        xhci_cmd(c, (u64)c->in_ctx, 0, TRB_TYPE(TRB_EVAL_CTX) | ((u32)slot << 24), NULL);
    }

    if (!xhci_ctrl_xfer(c, slot, USB_DIR_IN, USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8, 0, ddesc,
                        USB_DT_DEVICE_SIZE)) {
        fail_step = 3;
        goto fail_slot;
    }

    u16 vid = (u16)(ddesc[USB_DEVDESC_OFF_VENDOR] | (ddesc[USB_DEVDESC_OFF_VENDOR + 1] << 8));
    u16 pid = (u16)(ddesc[USB_DEVDESC_OFF_PRODUCT] | (ddesc[USB_DEVDESC_OFF_PRODUCT + 1] << 8));
    u8 dev_cls = ddesc[USB_DEVDESC_OFF_CLASS];

    u8 hdr[USB_DT_CONFIG_SIZE];

    if (!xhci_ctrl_xfer(c, slot, USB_DIR_IN, USB_REQ_GET_DESCRIPTOR, USB_DT_CONFIG << 8, 0, hdr,
                        USB_DT_CONFIG_SIZE)) {
        fail_step = 4;
        goto fail_slot;
    }

    u16 tot = (u16)(hdr[USB_CFGDESC_OFF_TOTLEN] | (hdr[USB_CFGDESC_OFF_TOTLEN + 1] << 8));
    u8 cfg_val = hdr[USB_CFGDESC_OFF_CFGVAL];

    if (tot < USB_DT_CONFIG_SIZE) {
        fail_step = 5;
        goto fail_slot;
    }

    if (tot > PAGE_SIZE) {
        tot = PAGE_SIZE;
    }

    u8 *cfg = (u8 *)page_alloc();
    if (!cfg) {
        fail_step = 6;
        goto fail_slot;
    }

    if (!xhci_ctrl_xfer(c, slot, USB_DIR_IN, USB_REQ_GET_DESCRIPTOR, USB_DT_CONFIG << 8, 0, cfg,
                        tot)) {
        page_free(cfg);
        fail_step = 7;
        goto fail_slot;
    }

    XhciUacCandidate uac_cand;
    uac_parse_cfg(cfg, tot, &uac_cand);

    int is_hub = (dev_cls == USB_CLASS_HUB);
    struct {
        u8 iface, proto, ep_addr, interval;
        u16 mps, rdesc_len;
    } found[4];
    int nfound = 0;
    int has_msc = 0;
    u8 msc_iface = 0, msc_in = 0, msc_out = 0;
    u16 msc_mps_in = 0, msc_mps_out = 0;

    u8 cur_iface = 0, cur_proto = 0;
    u16 cur_rdesc_len = 0;
    int cur_mode = 0; /* 1 = HID boot, 2 = MSC BOT */

    for (u16 off = 0; off + 2 <= tot;) {
        u8 dlen = cfg[off], dtype = cfg[off + 1];
        if (dlen < 2 || off + dlen > tot) {
            break;
        }

        if (dtype == USB_DT_INTERFACE && dlen >= USB_DT_INTERFACE_SIZE) {
            u8 icls = cfg[off + USB_IFDESC_OFF_CLASS], isub = cfg[off + USB_IFDESC_OFF_SUBCLASS],
               ipro = cfg[off + USB_IFDESC_OFF_PROTO];
            if (icls == USB_CLASS_HUB) {
                is_hub = 1;
            }

            cur_iface = cfg[off + USB_IFDESC_OFF_NUM];
            cur_proto = ipro;
            cur_rdesc_len = 0;

            if (icls == USB_CLASS_HID && isub == USB_INTERFACE_SUBCLASS_BOOT &&
                (ipro == USB_INTERFACE_PROTOCOL_KEYBOARD || ipro == USB_INTERFACE_PROTOCOL_MOUSE)) {
                cur_mode = 1;
            } else if (icls == USB_CLASS_MASS_STORAGE && isub == USB_SC_SCSI &&
                       ipro == USB_PR_BULK && !has_msc) {
                cur_mode = 2;
                msc_iface = cur_iface;
                msc_in = msc_out = 0;
            } else {
                cur_mode = 0;
            }
        } else if (dtype == HID_DT_HID && dlen >= 9 && cur_mode == 1) {
            cur_rdesc_len = (u16)(cfg[off + USB_HIDDESC_OFF_RPTLEN] |
                                  (cfg[off + USB_HIDDESC_OFF_RPTLEN + 1] << 8));
        } else if (dtype == USB_DT_ENDPOINT && dlen >= USB_DT_ENDPOINT_SIZE && cur_mode != 0) {
            u8 addr = cfg[off + USB_EPDESC_OFF_ADDR], attr = cfg[off + USB_EPDESC_OFF_ATTR];
            u16 emps =
                (u16)(cfg[off + USB_EPDESC_OFF_MAXP] | (cfg[off + USB_EPDESC_OFF_MAXP + 1] << 8)) &
                USB_ENDPOINT_MAXP_MASK;
            u8 iv = cfg[off + USB_EPDESC_OFF_INTERVAL];

            if (cur_mode == 1 && (attr & USB_ENDPOINT_XFERTYPE_MASK) == USB_ENDPOINT_XFER_INT &&
                (addr & USB_ENDPOINT_DIR_MASK) && nfound < 4) {
                found[nfound].iface = cur_iface;
                found[nfound].proto = cur_proto;
                found[nfound].ep_addr = addr;
                found[nfound].mps = emps;
                found[nfound].interval = iv;
                found[nfound].rdesc_len = cur_rdesc_len;
                nfound++;
                cur_mode = 0;
            } else if (cur_mode == 2 &&
                       (attr & USB_ENDPOINT_XFERTYPE_MASK) == USB_ENDPOINT_XFER_BULK) {
                if (addr & USB_ENDPOINT_DIR_MASK) {
                    msc_in = addr;
                    msc_mps_in = emps;
                } else {
                    msc_out = addr;
                    msc_mps_out = emps;
                }

                if (msc_in && msc_out) {
                    has_msc = 1;
                    cur_mode = 0;
                }
            }
        }

        off = (u16)(off + dlen);
    }
    page_free(cfg);

    if (is_hub && depth < 3) {
        xhci_enum_hub(c, ctrl_idx, slot, root_port, route, speed, cfg_val, tt_slot, tt_port, depth);
        return;
    }

    if (nfound > 0 || has_msc || uac_cand.found) {
        if (!xhci_ctrl_xfer(c, slot, 0x00, USB_REQ_SET_CONFIGURATION, cfg_val, 0, NULL, 0)) {
            goto fail_slot;
        }

        int attached = 0;
        for (int i = 0; i < nfound; i++) {
            attached += xhci_config_hid_ep(c, ctrl_idx, root_port, slot, speed, vid, pid,
                                           found[i].iface, found[i].proto, found[i].ep_addr,
                                           found[i].mps, found[i].interval, found[i].rdesc_len);
        }

        if (has_msc) {
            attached += xhci_setup_msc(c, ctrl_idx, root_port, slot, speed, vid, pid, msc_iface,
                                       msc_in, msc_mps_in, msc_out, msc_mps_out);
        }

        if (uac_cand.found) {
            attached += xhci_setup_uac(c, ctrl_idx, root_port, slot, speed, vid, pid,
                                       ddesc[USB_DEVDESC_OFF_IPRODUCT], &uac_cand);
        }

        if (attached > 0) {
            return;
        }
    }

fail_slot:
    (void)fail_step;
    xhci_cmd(c, 0, 0, TRB_TYPE(TRB_DISABLE_SLOT) | ((u32)slot << 24), NULL);
    c->dcbaa[slot] = 0;
    c->dev_ctx[slot] = NULL;
    page_free(dctx);
    page_free(ep0_page);
}

static void xhci_probe_root_port(XhciCtrl *c, int ctrl_idx, u8 p)
{
    u32 sc = rd32(c->op, OP_PORTSC(p));
    if (!(sc & PORTSC_CCS)) {
        return;
    }

    if (!(sc & PORTSC_PP)) {
        wr32(c->op, OP_PORTSC(p), (sc & PORTSC_PRESERVE) | PORTSC_PP);
        sleep_ms(20);

        sc = rd32(c->op, OP_PORTSC(p));
        if (!(sc & PORTSC_CCS)) {
            return;
        }
    }

    u8 speed = (u8)((sc >> 10) & 0xFu);

    /* Always reset USB 2.0/1.x ports (speed < 4) before Address Device even if PED=1;
       SuperSpeed ports (speed >= 4) transition directly to Enabled without a host reset. */
    if (!(sc & PORTSC_PED) || speed < 4) {
        wr32(c->op, OP_PORTSC(p), (sc & PORTSC_PRESERVE) | PORTSC_PR);
        int reset_done = 0;
        for (int i = 0; i < 40; i++) {
            sleep_ms(5);

            sc = rd32(c->op, OP_PORTSC(p));
            if ((sc & PORTSC_PRC) || ((sc & PORTSC_PED) && !(sc & PORTSC_PR))) {
                reset_done = 1;
                break;
            }
        }

        if (!reset_done) {
            kprintf("usb: ctrl %d p%u reset timeout sc=0x%08x\n", ctrl_idx, p, sc);
            return;
        }

        wr32(c->op, OP_PORTSC(p), (sc & PORTSC_PRESERVE) | PORTSC_W1C);
        sleep_ms(10);

        sc = rd32(c->op, OP_PORTSC(p));
        if (sc & PORTSC_W1C) {
            wr32(c->op, OP_PORTSC(p), (sc & PORTSC_PRESERVE) | (sc & PORTSC_W1C));
        }

        if (!(sc & PORTSC_CCS) || !(sc & PORTSC_PED)) {
            kprintf("usb: ctrl %d p%u post-reset not enabled sc=0x%08x\n", ctrl_idx, p, sc);
            return;
        }

        speed = (u8)((sc >> 10) & 0xFu);
    } else {
        wr32(c->op, OP_PORTSC(p), (sc & PORTSC_PRESERVE) | PORTSC_W1C);
    }

    if (speed >= 1 && speed <= 5) {
        xhci_enum_device(c, ctrl_idx, p, 0, speed, 0, 0, 0);
    }
}

/* ------------------------------------------- runtime USB hotplug thread */

typedef struct DetachedMsc {
    int disk_idx;
    int msc_idx;
} DetachedMsc;

static void xhci_detach_port(XhciCtrl *c, int ctrl_idx, u8 port, DetachedMsc *detached_disks,
                             int *ndetached, int max_detached)
{
    for (int i = 0; i < XHCI_MAX_HID; i++) {
        XhciHid *h = &s_hids[i];
        if (!h->used || h->ctrl_idx != ctrl_idx || h->root_port != port) {
            continue;
        }

        u8 slot = h->slot_id;
        h->used = 0;
        h->rep_usage = 0;
        h->need_reset = 0;

        if (c->hids > 0) {
            c->hids--;
        }

        /* Disable the slot BEFORE freeing transfer ring and DMA report buffer
           so the controller cannot DMA a HID report into a freed kernel page. */
        if (slot && c->dev_ctx[slot]) {
            xhci_cmd(c, 0, 0, TRB_TYPE(TRB_DISABLE_SLOT) | ((u32)slot << 24), NULL);
            c->dcbaa[slot] = 0;
            page_free(c->dev_ctx[slot]);
            c->dev_ctx[slot] = NULL;

            if (c->ep0[slot].trbs) {
                page_free(c->ep0[slot].trbs);
                c->ep0[slot].trbs = NULL;
            }
        }

        if (h->ring.trbs) {
            page_free(h->ring.trbs);
        }

        if (h->buf) {
            page_free(h->buf);
        }

        h->ring.trbs = NULL;
        h->buf = NULL;
    }
    for (int i = 0; i < XHCI_MAX_MSC; i++) {
        XhciMsc *m = &s_mscs[i];
        if (!m->used || m->ctrl_idx != ctrl_idx || m->root_port != port) {
            continue;
        }

        u8 slot = m->slot_id;

        int didx = m->disk_idx;
        if (didx >= 0) {
            m->detaching = 1;
        }

        m->used = 0;
        m->dev.present = 0;
        m->disk_idx = -1;

        if (s_nmscs > 0) {
            s_nmscs--;
        }

        if (c->mscs > 0) {
            c->mscs--;
        }

        if (didx >= 0) {
            /* Mark offline immediately (non-blocking); full unmount happens after releasing
             * s_xhci_lock. */
            disk_mark_offline(didx);

            if (detached_disks && ndetached && *ndetached < max_detached) {
                detached_disks[*ndetached].disk_idx = didx;
                detached_disks[*ndetached].msc_idx = i;
                (*ndetached)++;
            }
        }

        if (slot && c->dev_ctx[slot]) {
            xhci_cmd(c, 0, 0, TRB_TYPE(TRB_DISABLE_SLOT) | ((u32)slot << 24), NULL);
            c->dcbaa[slot] = 0;
            page_free(c->dev_ctx[slot]);
            c->dev_ctx[slot] = NULL;

            if (c->ep0[slot].trbs) {
                page_free(c->ep0[slot].trbs);
                c->ep0[slot].trbs = NULL;
            }
        }

        if (m->ring_in.trbs) {
            page_free(m->ring_in.trbs);
        }

        if (m->ring_out.trbs) {
            page_free(m->ring_out.trbs);
        }

        m->ring_in.trbs = NULL;
        m->ring_out.trbs = NULL;
        kprintf("usb: detached MSC usb%d (ctrl %d port %u)\n", i, ctrl_idx, port);
    }
    uac_detach_port(c, ctrl_idx, port);
}

static void xhci_hotplug_thread(void *arg)
{
    (void)arg;
    for (;;) {
        int any = 0;
        for (int i = 0; i < s_nctrls; i++) {
            XhciCtrl *c = &s_ctrls[i];
            if (!c->hotplug_mask || c->failed) {
                continue;
            }

            any = 1;
            u64 mask = c->hotplug_mask;
            c->hotplug_mask = 0;
            DetachedMsc detached[XHCI_MAX_MSC];
            int ndetached = 0;
            u64 probe_mask = 0;

            /* Phase 1: detach disconnected or changed ports under s_xhci_lock. */
            kmutex_lock(&s_xhci_lock);
            for (u8 p = 1; p <= c->max_ports && p < 64; p++) {
                if (!((mask >> p) & 1ull)) {
                    continue;
                }

                u32 sc = rd32(c->op, OP_PORTSC(p));
                int now_conn = (sc & PORTSC_CCS) != 0;
                int csc = (sc & PORTSC_CSC) != 0;
                wr32(c->op, OP_PORTSC(p), (sc & PORTSC_PRESERVE) | PORTSC_W1C);

                /* Ignore PRC/PLC/WRC-only transitions from our own port reset. */
                if (!csc && now_conn == (int)c->port_conn[p]) {
                    continue;
                }

                c->port_conn[p] = (u8)now_conn;
                xhci_detach_port(c, i, p, detached, &ndetached, XHCI_MAX_MSC);

                if (now_conn) {
                    probe_mask |= (1ull << p);
                }
            }
            kmutex_unlock(&s_xhci_lock);

            /* Drain unmounts OUTSIDE s_xhci_lock (lock order: g_fs -> s_xhci_lock),
               then allow detached MSC slots to be reused only after callers drain. */
            for (int d = 0; d < ndetached; d++) {
                disk_handle_detach(detached[d].disk_idx);
                kmutex_lock(&s_xhci_lock);
                s_mscs[detached[d].msc_idx].detaching = 0;
                kmutex_unlock(&s_xhci_lock);
            }

            /* Phase 2: debounce and probe newly connected ports. */
            if (probe_mask && !c->failed) {
                kmutex_lock(&s_xhci_lock);
                sleep_ms(100);
                for (u8 p = 1; p <= c->max_ports && p < 64; p++) {
                    if (!((probe_mask >> p) & 1ull)) {
                        continue;
                    }

                    xhci_probe_root_port(c, i, p);
                    u32 sc2 = rd32(c->op, OP_PORTSC(p));
                    c->port_conn[p] = (u8)((sc2 & PORTSC_CCS) != 0);

                    if (!(sc2 & PORTSC_CSC)) {
                        c->hotplug_mask &= ~(1ull << p);
                    }
                }
                kmutex_unlock(&s_xhci_lock);

                if (disk_hotplug_ready()) {
                    int added = xhci_register_disks();
                    if (added > 0) {
                        if (!fs_mounted()) {
                            disk_probe_exfat();
                        } else {
                            disk_probe_bootstate();
                        }

                        exfat_ro_probe();
                    }
                }
            }
        }
        /* Recover HID interrupt endpoints that hit transfer errors. */
        for (int j = 0; j < XHCI_MAX_HID; j++) {
            XhciHid *h = &s_hids[j];
            if (!h->used || !h->need_reset) {
                continue;
            }

            any = 1;
            kmutex_lock(&s_xhci_lock);

            if (h->used && h->need_reset) {
                h->need_reset = 0;

                XhciCtrl *hc = &s_ctrls[h->ctrl_idx];
                if (xhci_ctrl_ok(hc) && h->slot_id && h->ring.trbs && h->buf) {
                    xhci_cmd(hc, 0, 0,
                             TRB_TYPE(TRB_RESET_EP) | ((u32)h->dci << 16) | ((u32)h->slot_id << 24),
                             NULL);
                    u64 deq = ((u64)&h->ring.trbs[h->ring.idx]) | (h->ring.pcs & 1u);
                    xhci_cmd(hc, deq, 0,
                             TRB_TYPE(TRB_SET_DEQ) | ((u32)h->dci << 16) | ((u32)h->slot_id << 24),
                             NULL);

                    if (h->used && xhci_ctrl_ok(hc)) {
                        hid_queue_in(hc, h);
                    }
                }
            }

            kmutex_unlock(&s_xhci_lock);
        }

        if (!any) {
            sched_block(&s_hotplug_wait, 0);
        }
    }
}

/* ------------------------------------------- controller bring-up */

static void xhci_bios_handoff(XhciCtrl *c, u32 hcc1, u64 maplen)
{
    u32 xecp = (hcc1 >> 16) & 0xFFFFu;
    if (!xecp) {
        return;
    }

    u32 off = xecp << 2;
    for (int guard = 0; off && off + 8 <= maplen && guard < 64; guard++) {
        u32 cap = rd32(c->regs, off);
        u8 id = (u8)(cap & 0xFFu);
        u8 next = (u8)((cap >> 8) & 0xFFu);

        if (id == XHCI_EXT_CAPS_LEGACY) {
            if (cap & XHCI_HC_BIOS_OWNED) {
                wr32(c->regs, off, cap | XHCI_HC_OS_OWNED);
                for (int i = 0; i < 100; i++) {
                    if (!(rd32(c->regs, off) & XHCI_HC_BIOS_OWNED)) {
                        break;
                    }

                    sleep_ms(10);
                }
            }

            u32 ctl = rd32(c->regs, off + XHCI_LEGACY_CONTROL_OFFSET);
            wr32(c->regs, off + XHCI_LEGACY_CONTROL_OFFSET,
                 (ctl & 0x000E0000u) | XHCI_LEGACY_SMI_EVENTS);
            return;
        }

        if (!next) {
            break;
        }

        off += (u32)next << 2;
    }
}

static int xhci_init_one(const PciDev *d, int ctrl_idx)
{
    XhciCtrl *c = &s_ctrls[ctrl_idx];
    memset(c, 0, sizeof *c);
    c->pci = *d;
    c->vector = -1;

    /* Enable PCI Memory Space only while halting and resetting the controller. */
    pci_enable_mem(d);
    u64 barsize, bar = pci_bar(d, 0, &barsize);

    if (!bar || barsize < 0x100) {
        return 0;
    }

    u64 maplen = barsize > 0x100000 ? 0x100000 : barsize;

    c->regs = (volatile u8 *)mmio_map(bar, maplen);
    if (!c->regs) {
        return 0;
    }

    u32 cap0 = rd32(c->regs, 0x00);
    c->caplen = HC_LENGTH(cap0);
    c->version = (u16)(cap0 >> 16);

    if (c->caplen < 0x20 || c->caplen + 0x40 > maplen) {
        return 0;
    }

    u32 hcs1 = rd32(c->regs, 0x04);
    u32 hcs2 = rd32(c->regs, 0x08);
    u32 hcc1 = rd32(c->regs, XHCI_HCC_PARAMS_OFFSET);
    u32 dboff = rd32(c->regs, 0x14) & DBOFF_MASK;

    u32 rtsoff = rd32(c->regs, 0x18) & RTSOFF_MASK;
    if (dboff + 1024 > maplen || rtsoff + 0x40 > maplen) {
        return 0;
    }

    c->op = c->regs + c->caplen;
    c->db = (volatile u32 *)(c->regs + dboff);
    c->rt = c->regs + rtsoff + 0x20;
    c->max_slots = (u8)(hcs1 & HCS_SLOTS_MASK);
    c->max_ports = (u8)((hcs1 >> 24) & 0xFFu);
    c->max_scratch = HCS_MAX_SCRATCHPAD(hcs2);
    c->csz = (u8)((hcc1 >> 2) & 1u);
    c->ac64 = (u8)(hcc1 & HCC_64BIT_ADDR);

    c->nslots = c->max_slots < XHCI_MAX_SLOTS ? c->max_slots : XHCI_MAX_SLOTS;
    if (!c->nslots || !c->max_ports) {
        return 0;
    }

    xhci_bios_handoff(c, hcc1, maplen);

    /* Intel 7/8/9-series & C610/X99 PCH (e.g. 8086:8d31): route shared USB 2.0/3.0
       ports from EHCI to xHCI via PCI config XUSB2PR/XUSB2PRM and
       USB3_PSSEN/USB3PRM (Intel PCH datasheet; FreeBSD xhci_pci.c). */
    if (d->vendor == 0x8086u) {
        u32 u3mask = pci_read32(d, USB_INTEL_USB3PRM);
        u32 u2mask = pci_read32(d, USB_INTEL_USB2PRM);

        if (u3mask && u3mask != 0xFFFFFFFFu) {
            pci_write32(d, USB_INTEL_USB3_PSSEN, u3mask);
        }

        if (u2mask && u2mask != 0xFFFFFFFFu) {
            pci_write32(d, USB_INTEL_XUSB2PR, u2mask);
        }
    }

    u32 cmd = rd32(c->op, OP_USBCMD);
    wr32(c->op, OP_USBCMD, cmd & ~(USBCMD_RS | USBCMD_INTE));
    for (int i = 0; i < 50; i++) {
        if (rd32(c->op, OP_USBSTS) & USBSTS_HCH) {
            break;
        }

        sleep_ms(2);
    }

    wr32(c->op, OP_USBCMD, USBCMD_HCRST);
    int reset_ok = 0;
    for (int i = 0; i < 100; i++) {
        if (!(rd32(c->op, OP_USBCMD) & USBCMD_HCRST) && !(rd32(c->op, OP_USBSTS) & USBSTS_CNR)) {
            reset_ok = 1;
            break;
        }

        sleep_ms(5);
    }

    if (!reset_ok || !(rd32(c->op, OP_PAGESIZE) & 1u)) {
        return 0;
    }

    /* Controller is halted and reset; safe to enable PCI Bus Master now. */
    pci_enable(d);

    c->dcbaa = (u64 *)page_alloc();
    XhciTrb *cmd_page = (XhciTrb *)page_alloc();
    c->evt = (XhciTrb *)page_alloc();
    c->erst = (XhciErst *)page_alloc();
    c->in_ctx = (u8 *)page_alloc();

    c->ep0_buf = (u8 *)page_alloc();
    if (!c->dcbaa || !cmd_page || !c->evt || !c->erst || !c->in_ctx || !c->ep0_buf) {
        return 0;
    }

    if (c->max_scratch > 0) {
        u32 n = c->max_scratch > 512 ? 512 : c->max_scratch;

        u64 *sarr = (u64 *)page_alloc();
        if (!sarr) {
            return 0;
        }

        for (u32 i = 0; i < n; i++) {
            void *p = page_alloc();
            if (!p) {
                return 0;
            }

            sarr[i] = (u64)p;
        }
        c->dcbaa[0] = (u64)sarr;
    }

    ring_init(&c->cmd, cmd_page);
    c->evt_idx = 0;
    c->evt_ccs = 1;
    c->erst[0].base = (u64)c->evt;
    c->erst[0].size = EVT_TRBS;
    c->erst[0].rsvd = 0;

    wr32(c->op, OP_CONFIG, c->nslots);
    wr64(c->op, OP_DCBAAP, (u64)c->dcbaa);
    wr64(c->op, OP_CRCR, (u64)cmd_page | CMD_RING_CYCLE);

    wr32(c->rt, IR_ERSTSZ, 1);
    wr64(c->rt, IR_ERDP, (u64)c->evt | ERST_EHB);
    wr64(c->rt, IR_ERSTBA, (u64)c->erst);
    wr32(c->rt, IR_IMOD, 40);
    wr32(c->rt, IR_IMAN, IMAN_IP | IMAN_IE);

    c->vector = pci_setup_irq(d, xhci_irq, c);

    wr32(c->op, OP_USBCMD, USBCMD_RS | USBCMD_INTE);
    int started = 0;
    for (int i = 0; i < 50; i++) {
        if (!(rd32(c->op, OP_USBSTS) & USBSTS_HCH)) {
            started = 1;
            break;
        }

        sleep_ms(2);
    }

    if (!started) {
        return 0;
    }

    c->present = 1;
    sleep_ms(100);

    for (u8 p = 1; p <= c->max_ports; p++) {
        xhci_probe_root_port(c, ctrl_idx, p);

        if (p < 64) {
            c->port_conn[p] = (u8)((rd32(c->op, OP_PORTSC(p)) & PORTSC_CCS) != 0);
        }
    }

    return 1;
}

void xhci_kexec_quiesce(void)
{
    s_hotplug_ready = 0;
    for (int i = 0; i < s_nctrls; i++) {
        XhciCtrl *c = &s_ctrls[i];
        if (!c->present || !c->op) {
            continue;
        }

        c->present = 0;

        u32 cmd = rd32(c->op, OP_USBCMD);
        if (cmd == 0xFFFFFFFFu) {
            continue;
        }

        wr32(c->op, OP_USBCMD, cmd & ~(USBCMD_RS | USBCMD_INTE));
        for (int t = 0; t < 100; t++) {
            if (rd32(c->op, OP_USBSTS) & USBSTS_HCH) {
                break;
            }

            udelay(1000);
        }
        wr32(c->op, OP_USBCMD, USBCMD_HCRST);
        for (int t = 0; t < 100; t++) {
            if (!(rd32(c->op, OP_USBCMD) & USBCMD_HCRST)) {
                break;
            }

            udelay(1000);
        }
    }
}

void xhci_init(void)
{
    PciDev d;
    for (int idx = 0;
         s_nctrls < XHCI_MAX_CTRL &&
         pci_find_class(PCI_CLASS_SERIAL_USB >> 8, PCI_CLASS_SERIAL_USB & 0xFF, idx, &d);
         idx++) {
        if (d.prog_if != 0x30) {
            continue;
        }

        if (xhci_init_one(&d, s_nctrls)) {
            s_nctrls++;
        }
    }

    if (s_nctrls > 0) {
        for (int i = 0; i < s_nctrls; i++) {
            xhci_poll_ctrl(&s_ctrls[i]);
            s_ctrls[i].hotplug_mask = 0;
        }
        s_hotplug_ready = 1;
        thread_create("usbhotplug", xhci_hotplug_thread, NULL, NULL, as_kernel(), 0);
        int kbds = 0, mice = 0, hubs = 0;
        for (int i = 0; i < s_nctrls; i++) {
            hubs += s_ctrls[i].hubs;
        }
        for (int i = 0; i < XHCI_MAX_HID; i++) {
            if (!s_hids[i].used) {
                continue;
            }

            if (s_hids[i].proto == USB_INTERFACE_PROTOCOL_KEYBOARD) {
                kbds++;
            } else if (s_hids[i].proto == USB_INTERFACE_PROTOCOL_MOUSE) {
                mice++;
            }
        }
        kprintf("usb: %d xHCI controller(s), %d hub(s), %d keyboard(s), %d mouse(s), %d storage, "
                "%d audio\n",
                s_nctrls, hubs, kbds, mice, s_nmscs, s_nuacs);
    }
}

void xhci_list(void)
{
    if (!s_nctrls) {
        kprintf("  no xHCI USB controller found\n");
        return;
    }

    for (int i = 0; i < s_nctrls; i++) {
        XhciCtrl *c = &s_ctrls[i];
        kprintf("  xHCI %d: %02x:%02x.%u (%04x:%04x) v%x.%02x, %u ports, %uB ctx, %u scratch, ", i,
                c->pci.bus, c->pci.dev, c->pci.fn, c->pci.vendor, c->pci.device, c->version >> 8,
                c->version & 0xFF, c->max_ports, c->csz ? 64 : 32, c->max_scratch);

        if (c->vector >= 0) {
            kprintf("IRQ vec %d (%llu irqs)\n", c->vector, c->irqs);
        } else {
            kprintf("polling\n");
        }
    }
    for (int i = 0; i < XHCI_MAX_HID; i++) {
        XhciHid *h = &s_hids[i];
        if (!h->used) {
            continue;
        }

        kprintf("    HID %d: ctrl %d slot %u ep 0x%02x %s (%04x:%04x) mps %u boot=%u, %llu packets",
                i, h->ctrl_idx, h->slot_id, USB_DIR_IN | (h->dci / 2),
                h->proto == USB_INTERFACE_PROTOCOL_KEYBOARD ? "keyboard" : "mouse", h->vid, h->pid,
                h->mps, h->boot_ok, h->packets);
        for (u8 j = 0; j < h->nfmts; j++) {
            if (h->fmts[j].mod_off == 0xFFu) {
                kprintf(" [rid=%02x %s m=- k=%u+%u]", h->fmts[j].rid,
                        h->fmts[j].is_nkro ? "NKRO" : "6KRO", h->fmts[j].key_off,
                        h->fmts[j].key_len);
            } else {
                kprintf(" [rid=%02x %s m=%u k=%u+%u]", h->fmts[j].rid,
                        h->fmts[j].is_nkro ? "NKRO" : "6KRO", h->fmts[j].mod_off,
                        h->fmts[j].key_off, h->fmts[j].key_len);
            }
        }

        if (h->last_len > 0) {
            kprintf(" raw(%u)[", h->last_len);
            for (u8 k = 0; k < h->last_len && k < 12; k++) {
                kprintf("%s%02x", k ? " " : "", h->last_raw[k]);
            }
            kprintf("]");
        }

        kprintf("\n");
    }
    for (int i = 0; i < XHCI_MAX_MSC; i++) {
        XhciMsc *m = &s_mscs[i];
        if (!m->used) {
            continue;
        }

        kprintf("    MSC %d: ctrl %d slot %u %s (%04x:%04x), %llu MB, %uB blocks\n", i, m->ctrl_idx,
                m->slot_id, m->dev.model, m->vid, m->pid,
                (m->dev.nblocks * m->dev.block_size) >> 20, m->dev.block_size);
    }
    for (int i = 0; i < XHCI_MAX_UAC; i++) {
        XhciUac *u = &s_uacs[i];
        if (!u->used) {
            continue;
        }

        kprintf("    UAC %d: ctrl %d slot %u \"%s\" (%04x:%04x) UAC%u %uHz %uch %u-bit pkts=%llu "
                "errs=%llu\n",
                i, u->ctrl_idx, u->slot_id, u->name, u->vid, u->pid, u->uac_ver, u->rate,
                u->channels, u->bits, u->pkts_done, u->errs);
    }
}

void xhci_enum_devices(void (*cb)(const char *name, const char *bus, const char *detail,
                                  const char *status, int active, void *ctx),
                       void *ctx)
{
    if (!cb) {
        return;
    }

    char name[64], bus[32], detail[80], status[24];
    for (int i = 0; i < s_nctrls; i++) {
        XhciCtrl *c = &s_ctrls[i];
        ksnprintf(name, sizeof name, "xHCI USB %x.%02x Controller #%d", c->version >> 8,
                  c->version & 0xFF, i);
        ksnprintf(bus, sizeof bus, "PCI %02x:%02x.%u (%04x:%04x)", c->pci.bus, c->pci.dev,
                  c->pci.fn, c->pci.vendor, c->pci.device);

        if (c->vector >= 0) {
            ksnprintf(detail, sizeof detail, "%u ports, IRQ vec %d (%llu IRQs)", c->max_ports,
                      c->vector, c->irqs);
        } else {
            ksnprintf(detail, sizeof detail, "%u ports, polling mode", c->max_ports);
        }

        ksnprintf(status, sizeof status, "%s", c->failed ? "Offline" : "Active");
        cb(name, bus, detail, status, !c->failed, ctx);
    }
    for (int i = 0; i < XHCI_MAX_UAC; i++) {
        XhciUac *u = &s_uacs[i];
        if (!u->used) {
            continue;
        }

        ksnprintf(name, sizeof name, "%s", u->name);
        ksnprintf(bus, sizeof bus, "USB %04x:%04x (xHCI %d)", u->vid, u->pid, u->ctrl_idx);
        ksnprintf(detail, sizeof detail, "UAC%u Audio, %u Hz, %uch, %u-bit (%llu pkts)", u->uac_ver,
                  u->rate, u->channels, u->bits, u->pkts_done);
        ksnprintf(status, sizeof status, "%s", u->running ? "Streaming" : "Ready");
        cb(name, bus, detail, status, 1, ctx);
    }
    for (int i = 0; i < XHCI_MAX_HID; i++) {
        XhciHid *h = &s_hids[i];
        if (!h->used) {
            continue;
        }

        ksnprintf(name, sizeof name, "USB HID %s",
                  h->proto == USB_INTERFACE_PROTOCOL_KEYBOARD ? "Keyboard" : "Mouse");
        ksnprintf(bus, sizeof bus, "USB %04x:%04x (xHCI %d)", h->vid, h->pid, h->ctrl_idx);
        ksnprintf(detail, sizeof detail, "EP 0x%02x, MPS %uB, %llu reports",
                  USB_DIR_IN | (h->dci / 2), h->mps, h->packets);
        cb(name, bus, detail, "Active", 1, ctx);
    }
    for (int i = 0; i < XHCI_MAX_MSC; i++) {
        XhciMsc *m = &s_mscs[i];
        if (!m->used) {
            continue;
        }

        ksnprintf(name, sizeof name, "%s", m->dev.model[0] ? m->dev.model : "USB Mass Storage");
        ksnprintf(bus, sizeof bus, "USB %04x:%04x (xHCI %d)", m->vid, m->pid, m->ctrl_idx);
        ksnprintf(detail, sizeof detail, "Mass Storage, %llu MB (%uB blocks)",
                  (m->dev.nblocks * m->dev.block_size) >> 20, m->dev.block_size);
        cb(name, bus, detail, m->dev.present ? "Mounted" : "Offline", m->dev.present, ctx);
    }
}
