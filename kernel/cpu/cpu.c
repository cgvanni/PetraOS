/* cpu.c -- per-CPU descriptor tables and GS, the big kernel lock, local
   APIC and IPIs, 8259 PIC + PIT, FPU/AVX state, trap dispatch. Starting the
   other CPUs is in smp.c. */
#include "kernel.h"

/* arch.asm (private to cpu.c) */
extern const u64 trap_stubs[];                /* [v] = handler of vector v */
void syscall_entry(void);                     /* LSTAR target */
void syscall_compat_reject(void);             /* CSTAR target (AMD compat-mode SYSCALL) */
void gdt_load(const void *gdtr);              /* lgdt; CS=08 SS=10 DS/ES/FS/GS=23; ltr 30 */
void cpu_halt(void);                          /* sti; hlt; cli */
void cpu_mwait(volatile int *addr, u32 hint); /* monitor/mwait with ECX=1 */
void trap_dispatch(TrapFrame *tf);            /* called by the arch.asm trap stubs */

/* Private to cpu.c and smp.c */
int g_ncpus = 1; /* g_cpus[0 .. g_ncpus-1] are online */
void cpu_init_ap(Cpu *c);
int cpu_ist_init(Cpu *c);
u32 lapic_id(void);
int lapic_ok(void);
void lapic_ipi(u32 apic_id, u32 icr_lo);
void lapic_timer_calibrate(void);
void udelay(u64 us);

volatile u64 g_ticks;
Cpu g_cpus[MAX_CPUS];

static u64 s_tsc0, s_tsc_tick;        /* TSC at boot and per tick; 0 = TSC not usable */
static u64 s_boot_unix_us, s_boot_us; /* unified wall clock anchor at boot */

#pragma pack(push, 1)
typedef struct DescPtr {
    u16 limit;
    u64 base;
} DescPtr;
typedef struct Tss { /* 64-bit TSS, 104 bytes (Cpu.tss) */
    u32 rsvd0;
    u64 rsp0, rsp1, rsp2; /* +0x04 */
    u64 rsvd1;
    u64 ist[7]; /* +0x24 IST1..IST7 */
    u64 rsvd2;
    u16 rsvd3;
    u16 iopb; /* +0x66 I/O bitmap offset */
} Tss;
#pragma pack(pop)
#define TSS(c) ((Tss *)(c)->tss)

typedef struct IdtGate { /* 16 bytes, naturally aligned */
    u16 off_lo, sel;
    u8 ist, attr;
    u16 off_mid;
    u32 off_hi, rsvd;
} IdtGate;

__declspec(align(16)) static IdtGate g_idt[256]; /* shared by all CPUs */

/* Segment descriptor: limit[15:0] | base[23:0] << 16 | access << 40 |
   limit[19:16] << 48 | flags (G, D/B, L, AVL) << 52 | base[31:24] << 56.
   Access 9A = P, DPL0, S, code exec/read; 92 = P, DPL0, S, data read/write;
   FA/F2 = the same with DPL3. Flags A = G|L (64-bit code), C = G|D/B (data).
   Base and limit are ignored in 64-bit mode except for the TSS. Each CPU has
   a copy (Cpu.gdt) because the TSS descriptor points to its own TSS. */
static const u64 k_gdt[10] = {
    0,
    0x00AF9A000000FFFFull, /* 0x08 kernel code64 */
    0x00CF92000000FFFFull, /* 0x10 kernel data   */
    0x00CFFA000000FFFFull, /* 0x18 user code32 (compatibility mode, STAR base for SYSRET) */
    0x00CFF2000000FFFFull, /* 0x20 user data     */
    0x00AFFA000000FFFFull, /* 0x28 user code64   */
    0,
    0,                     /* 0x30 TSS (16 bytes), filled per CPU */
    0x0040F20000001FFFull, /* 0x40 user FS32 (TEB32, base updated per WoW64 thread) */
    0                      /* 0x48 reserved */
};
static int s_dmap_ready; /* 1 once DMAP_BASE + 0..4GB is mapped (after mm_init) */

#define MSR_EFER                  0xC0000080
#define MSR_STAR                  0xC0000081
#define MSR_LSTAR                 0xC0000082
#define MSR_CSTAR                 0xC0000083
#define MSR_SFMASK                0xC0000084
#define MSR_SYSENTER_CS           0x174
#define MSR_GS_BASE               0xC0000101
#define MSR_KERNEL_GS_BASE        0xC0000102
#define MSR_IA32_PERF_STATUS      0x198
#define MSR_IA32_PERF_CTL         0x199
#define MSR_IA32_MISC_ENABLE      0x1A0
#define MSR_TURBO_RATIO_LIMIT     0x1AD
#define MSR_IA32_ENERGY_PERF_BIAS 0x1B0
#define EFER_SCE                  1ull
/* RFLAGS bits cleared on SYSCALL: TF, IF, DF, NT, AC. NT is not in the original
   spec: a user-set NT would otherwise survive into the kernel and make a later
   IRETQ (enter_user) raise #GP. */
#define SFMASK_BITS               ((1ull << 8) | (1ull << 9) | (1ull << 10) | (1ull << 14) | (1ull << 18))

#define PIC1_CMD            0x20
#define PIC1_DATA           0x21
#define PIC2_CMD            0xA0
#define PIC2_DATA           0xA1
#define PIC_EOI             0x20
#define PIT_TICK_RATE       1193182
#define PIT_CH0             0x40
#define PIT_CH2             0x42
#define PIT_MODE            0x43
#define PIT_DIV             ((PIT_TICK_RATE + HZ / 2) / HZ)
#define ACPI_PM_MASK        0x00FFFFFFu
#define PMTMR_TICKS_PER_SEC 3579545
#define RTC_SECONDS         0
#define RTC_MINUTES         2
#define RTC_HOURS           4
#define RTC_DAY_OF_MONTH    7
#define RTC_MONTH           8
#define RTC_YEAR            9
#define RTC_REG_A           0x0A
#define RTC_REG_B           0x0B
#define RTC_UIP             0x80
#define RTC_24H             0x02
#define RTC_DM_BINARY       0x04

/* Vectors: 0..31 exceptions, 0x20..0x2F the PICs' IRQs (boot CPU), 48..79
   device MSIs (irq_alloc, boot CPU), then the local APIC's own: */
#define VEC_DEV0    48
#define NDEV        32
#define VEC_RESCHED 0xF0 /* IPI: reschedule / leave ring 3 */
#define VEC_REQ     0xF1 /* IPI: handle Cpu.req */
#define VEC_TIMER   0xF2 /* local APIC timer of the other CPUs */
#define VEC_SPUR    0xFF /* spurious: no EOI */
#define IST_PAGES   2    /* IST1 = NMI, IST2 = #DF (8 KB each) */

/* ------------------------------------------------------------ local APIC
   xAPIC (registers in a 4 KB MMIO page at the address in MSR APIC_BASE, the
   same for every CPU) or x2APIC (MSR 0x800 + offset/16), whichever the
   firmware left the boot CPU in; the others are put into the same mode. */
#define MSR_APIC_BASE 0x1B
#define LAPIC_ID      0x20 /* registers (xAPIC byte offsets) */
#define LAPIC_TPR     0x80
#define LAPIC_EOI     0xB0
#define LAPIC_SVR     0xF0
#define LAPIC_ICR     0x300 /* x2APIC: one 64-bit MSR; xAPIC: low, high at 0x310 */
#define LAPIC_TIMER   0x320
#define LAPIC_LINT0   0x350
#define LAPIC_LINT1   0x360
#define LAPIC_TICR    0x380  /* timer initial count */
#define LAPIC_TCCR    0x390  /* timer current count */
#define LAPIC_TDCR    0x3E0  /* timer divide configuration */
#define ICR_FIXED     0x4000 /* level = assert, fixed delivery */
#define ICR_NMI       0x4400

static volatile u32 *s_lapic;   /* xAPIC registers */
static int s_x2apic, s_apic_ok; /* s_apic_ok = 0: no local APIC, one CPU, no device vectors */
static int s_boot_lapic_timer;  /* 1: CPU 0 runs its tick from LAPIC timer instead of 8259 IRQ0 */
static u32 s_timer_count;       /* APIC timer counts per tick (divide by 16), 0 = not calibrated */
static u16 s_pmtmr_port;        /* ACPI PM timer I/O port (3.579545 MHz), 0 if MMIO/none */
static volatile u32 *s_pmtmr_mmio; /* ACPI PM timer MMIO register, NULL if I/O/none */
static u32 s_pmtmr_mask;           /* 0x00FFFFFF (24-bit) or 0xFFFFFFFF (32-bit) */
static struct {
    void (*fn)(void *);
    void *arg;
} s_dev_irq[NDEV];
static int s_ndev_irq;
static struct {
    void (*fn)(void *);
    void *arg;
} s_pic_irq[16];                     /* irq_legacy() */
static volatile int s_halt_all;      /* panic: every CPU halts on the NMI */
static int s_mwait_ok;               /* 1: MONITOR/MWAIT with ECX=1 (IRQ break) supported */
static u32 s_mwait_c1, s_mwait_deep; /* MWAIT EAX hints: C1 and deepest supported C-state */

static void timers_calibrate(void);
static void cpu_pstate_init(int boot);
static void cpu_mwait_init(void);
static void cpu_load_tables(Cpu *c);

static u32 lapic_rd(u32 reg)
{
    return s_x2apic ? (u32)__readmsr(0x800 + (reg >> 4)) : s_lapic[reg >> 2];
}

static void lapic_wr(u32 reg, u32 v)
{
    if (s_x2apic) {
        __writemsr(0x800 + (reg >> 4), v);
    } else {
        s_lapic[reg >> 2] = v;
    }
}

int lapic_ok(void) { return s_apic_ok; }
u32 lapic_id(void) { return s_x2apic ? lapic_rd(LAPIC_ID) : lapic_rd(LAPIC_ID) >> 24; }
static void lapic_eoi(void) { lapic_wr(LAPIC_EOI, 0); }

/* Send an IPI (ICR low word: vector | delivery mode | level). Only the BKL
   holder sends, except panic's NMIs, so no two CPUs race for one ICR. */
void lapic_ipi(u32 apic_id, u32 icr_lo)
{
    if (!s_apic_ok) {
        return;
    }

    if (s_x2apic) {
        __writemsr(0x800 + (LAPIC_ICR >> 4), (u64)apic_id << 32 | icr_lo);
        return;
    }

    while (s_lapic[LAPIC_ICR / 4] & (1 << 12)) {
        _mm_pause(); /* delivery status: previous one pending */
    }
    s_lapic[(LAPIC_ICR + 0x10) / 4] = apic_id << 24;
    s_lapic[LAPIC_ICR / 4] = icr_lo;
}

/* Per CPU. LINT0 carries the 8259s' INTR ("virtual wire") and is used on the
   boot CPU only, so legacy IRQs and device MSIs all arrive there. The other
   CPUs get the periodic local timer for their time slices. */
static void lapic_setup(int boot)
{
    lapic_wr(LAPIC_TPR, 0);
    lapic_wr(LAPIC_LINT0, boot ? 0x700 : 0x10000); /* ExtINT : masked */
    lapic_wr(LAPIC_LINT1, 0x400);                  /* NMI */
    lapic_wr(LAPIC_SVR, 0x100 | VEC_SPUR);         /* enable */
    /* Drain any stale in-service vectors left by firmware or kexec so PPR starts at 0. */
    for (int tries = 0; tries < 256; tries++) {
        u32 any = 0;
        for (int i = 0; i < 8; i++) {
            any |= lapic_rd(0x100u + (u32)i * 0x10u);
        }

        if (!any) {
            break;
        }

        lapic_eoi();
    }

    if (!boot && s_timer_count) {
        lapic_wr(LAPIC_TDCR, 3);                    /* divide by 16 */
        lapic_wr(LAPIC_TIMER, 0x20000 | VEC_TIMER); /* periodic */
        lapic_wr(LAPIC_TICR, s_timer_count);
    }
}

void irq_init(void)
{
    int r[4];
    u64 base = __readmsr(MSR_APIC_BASE);
    /* mm_init() has now mapped DMAP_BASE + 0..4GB: relocate IDT/GDT/TSS/GS/LSTAR
       into the upper half so WoW64 ring-3 traps work seamlessly across CR3. */
    s_dmap_ready = 1;
    for (int v = 0; v < 256; v++) {
        u64 h = DMAP_BASE + trap_stubs[v];
        g_idt[v].off_lo = (u16)h;
        g_idt[v].off_mid = (u16)(h >> 16);
        g_idt[v].off_hi = (u32)(h >> 32);
    }
    cpu_load_tables(&g_cpus[0]);
    cpu_set_kstack(g_cpus[0].kstack_top);

    if (!cpu_ist_init(&g_cpus[0])) {
        panic("no memory for the NMI stack");
    }

    g_idt[2].ist = 1; /* NMI: may hit before syscall_entry has switched stacks */
    g_idt[8].ist = 2; /* #DF: e.g. a kernel stack overflow */
    __cpuid(r, 1);

    if ((r[3] & (1 << 9)) && (base & (1 << 11))) {
        if (base & (1 << 10)) {
            s_x2apic = 1;
        } else {
            s_lapic = mmio_map(base & 0x000FFFFFFFFFF000ull, PAGE_SIZE);
        }

        if (s_x2apic || s_lapic) {
            s_apic_ok = 1;
            g_cpus[0].apic_id = lapic_id();
            lapic_setup(1);
        }
    }

    timers_calibrate();

    /* Prefer the boot CPU's own LAPIC timer over legacy 8259 PIC IRQ0 so
       UEFI-only bare-metal boards without PIC/PIT routing still tick. */
    if (s_apic_ok && s_timer_count) {
        lapic_wr(LAPIC_TDCR, 3);
        lapic_wr(LAPIC_TIMER, 0x20000 | VEC_TIMER);
        lapic_wr(LAPIC_TICR, s_timer_count);
        s_boot_lapic_timer = 1;
        __outbyte(PIC1_DATA, 0xF9); /* mask PIT IRQ0; keep IRQ1 keyboard, IRQ2 cascade */
    }

    cpu_pstate_init(1);
    cpu_mwait_init();
}

int irq_alloc(void (*handler)(void *arg), void *arg)
{
    if (!s_apic_ok || s_ndev_irq == NDEV) {
        return -1;
    }

    s_dev_irq[s_ndev_irq].fn = handler;
    s_dev_irq[s_ndev_irq].arg = arg;
    return VEC_DEV0 + s_ndev_irq++;
}

#define ELCR1 0x4D0 /* edge/level control of the 8259 inputs 0-7, 8-15 */
#define ELCR2 0x4D1

int irq_legacy(u32 irq, void (*handler)(void *arg), void *arg)
{
    if (irq < 3 || irq > 15 || irq == 8 || irq == 12 || s_pic_irq[irq].fn) {
        return 0;
    }

    s_pic_irq[irq].fn = handler;
    s_pic_irq[irq].arg = arg;
    u16 elcr = irq < 8 ? ELCR1 : ELCR2, data = irq < 8 ? PIC1_DATA : PIC2_DATA;
    u8 bit = (u8)(1u << (irq & 7));
    __outbyte(elcr, (u8)(__inbyte(elcr) | bit));  /* PCI INTx is level-triggered */
    __outbyte(data, (u8)(__inbyte(data) & ~bit)); /* unmask */
    return 1;
}

void irq_legacy_mask(u32 irq)
{
    if (irq < 3 || irq > 15 || !s_pic_irq[irq].fn) {
        return;
    }

    u16 data = irq < 8 ? PIC1_DATA : PIC2_DATA;
    __outbyte(data, (u8)(__inbyte(data) | (1u << (irq & 7))));
    s_pic_irq[irq].fn = NULL;
}

u32 irq_msi_addr(void) { return 0xFEE00000u | (s_apic_ok ? (g_cpus[0].apic_id & 0xFF) << 12 : 0); }

void irq_diag(void)
{
    u64 abase = __readmsr(MSR_APIC_BASE);
    kprintf("  APIC_BASE=0x%llx x2apic=%d apic_ok=%d cpu0_apic=%u cur_cpu=%d ndev=%d\n", abase,
            s_x2apic, s_apic_ok, g_cpus[0].apic_id, cpu_index(), s_ndev_irq);

    if (s_apic_ok) {
        u32 svr = lapic_rd(LAPIC_SVR), tpr = lapic_rd(LAPIC_TPR), ppr = lapic_rd(0xA0);
        kprintf("  LAPIC SVR=0x%x TPR=0x%x PPR=0x%x LINT0=0x%x LINT1=0x%x\n", svr, tpr, ppr,
                lapic_rd(LAPIC_LINT0), lapic_rd(LAPIC_LINT1));
        kprintf("  LAPIC ISR:");
        for (int i = 0; i < 8; i++) {
            kprintf(" %08x", lapic_rd(0x100u + (u32)i * 0x10u));
        }
        kprintf("\n  LAPIC IRR:");
        for (int i = 0; i < 8; i++) {
            kprintf(" %08x", lapic_rd(0x200u + (u32)i * 0x10u));
        }
        kprintf("\n");
    }

    const u8 *dmar = acpi_find("DMAR");
    if (!dmar) {
        kprintf("  ACPI DMAR: none\n");
    } else {
        u32 dlen = *(const u32 *)(dmar + 4);
        kprintf("  ACPI DMAR: len=%u haw=%u flags=0x%02x\n", dlen, dmar[36], dmar[37]);
        for (u32 off = 48; off + 4 <= dlen;) {
            u16 typ = *(const u16 *)(dmar + off);

            u16 elen = *(const u16 *)(dmar + off + 2);
            if (elen < 4 || off + elen > dlen) {
                break;
            }

            if (typ == 0 && elen >= 16) {
                u64 rbase = *(const u64 *)(dmar + off + 8);

                volatile u32 *r = (volatile u32 *)mmio_map(rbase, PAGE_SIZE);
                if (r) {
                    u32 ver = r[0], gsts = r[7];
                    u64 cap = *(volatile u64 *)(r + 2), ecap = *(volatile u64 *)(r + 4);
                    kprintf("    DRHD base=0x%llx ver=0x%x GSTS=0x%08x (TES=%u IRES=%u) CAP=0x%llx "
                            "ECAP=0x%llx\n",
                            rbase, ver, gsts, (gsts >> 31) & 1u, (gsts >> 25) & 1u, cap, ecap);
                    mmio_unmap((void *)r, PAGE_SIZE);
                }
            }

            off += elen;
        }
    }
}

int cpu_count(void) { return g_ncpus; }
int cpu_index(void) { return (int)this_cpu()->index; }

/* --------------------------------------------------- big kernel lock
   A ticket lock: CPUs get it in the order they asked, so none starves. A
   waiter has interrupts off; it keeps handling the requests posted to it,
   because the holder may be waiting for exactly that (TLB shootdown).
   Each word sits on its own 64-byte cache line so waiters polling
   s_bkl_serving do not bounce the line holding s_bkl_next. */
__declspec(align(64)) static volatile long s_bkl_next;
__declspec(align(64)) static volatile long s_bkl_serving;
__declspec(align(64)) static volatile int s_bkl_cpu = -1;

void bkl_lock(void)
{
    long t = _InterlockedExchangeAdd(&s_bkl_next, 1);
    if (s_bkl_serving != t) {
        u64 w0 = g_perf_on ? __rdtsc() : 0;
        while (s_bkl_serving != t) {
            cpu_poll_requests();
            _mm_pause();
        }

        if (w0) {
            perf_lock_waited(__rdtsc() - w0);
        }
    }

    s_bkl_cpu = (int)this_cpu()->index;

    if (g_perf_on) {
        perf_locked();
    }
}

void bkl_unlock(void)
{
    if (g_perf_on) {
        perf_unlock();
    }

    s_bkl_cpu = -1;
    _ReadWriteBarrier();
    s_bkl_serving = (long)((unsigned long)s_bkl_serving +
                           1); /* wraps like the ticket; a volatile store is a release on x86 */
}

int bkl_held(void) { return s_bkl_cpu == (int)this_cpu()->index; }

/* ---------------------------------------------------- per-CPU requests */
#define REQ_TLB   1 /* reload CR3 (flush this CPU's TLB) */
#define REQ_LEAVE 2 /* switch to the kernel address space if s_leave_as is loaded */
static u64 *volatile s_leave_as;

/* Runs without the BKL (IPI handler, BKL spin, schedule): touches only
   this CPU's state. Bits are cleared after the work, which is the ack. */
void cpu_poll_requests(void)
{
    Cpu *c = this_cpu();

    long r = c->req;
    if (!r) {
        return;
    }

    if ((r & REQ_LEAVE) && c->as == s_leave_as) {
        as_switch(as_kernel()); /* loads CR3: flushes non-global entries as well */
    } else if (r & REQ_TLB) {
        __writecr3(
            __readcr3()); /* flushes user and MMIO entries; permanent kernel maps are global */
    }

    _InterlockedAnd(&c->req, ~r);
}

static void wait_acks(u64 mask, long bit)
{
    for (int i = 0; i < g_ncpus; i++) {
        if (mask >> i & 1) {
            while (g_cpus[i].req & bit) {
                _mm_pause();
            }
        }
    }
}

/* A CPU whose running thread belongs to the current process (so it may be
   in ring 3 using these mappings right now) is interrupted and waited for.
   One that only has the address space loaded lazily (idle, or a kernel
   thread -- which cannot be running, we hold the BKL) gets the bit without
   an IPI: schedule() handles it before it could run a thread of this
   process again. */
void cpu_tlb_shootdown(u64 *as)
{
    Cpu *me = this_cpu();
    u64 wait = 0;
    for (int i = 0; i < g_ncpus; i++) {
        Cpu *c = &g_cpus[i];
        if (c == me) {
            continue;
        }

        if (as && c->as != as) {
            continue;
        }

        _InterlockedOr(&c->req, REQ_TLB);

        if (!as || (c->proc && c->proc == me->proc)) {
            lapic_ipi(c->apic_id, ICR_FIXED | VEC_REQ);
            wait |= 1ull << i;

            if (g_perf_on) {
                perf_flush_ipi(1);
            }
        }
    }
    wait_acks(wait, REQ_TLB);
}

void cpu_leave_as(u64 *as)
{
    Cpu *me = this_cpu();
    u64 wait = 0;
    s_leave_as = as;
    for (int i = 0; i < g_ncpus; i++) {
        Cpu *c = &g_cpus[i];
        if (c == me || c->as != as) {
            continue;
        }

        _InterlockedOr(&c->req, REQ_LEAVE);
        lapic_ipi(c->apic_id, ICR_FIXED | VEC_REQ);
        wait |= 1ull << i;
    }
    wait_acks(wait, REQ_LEAVE);
    s_leave_as = NULL;
}

void cpu_resched(int cpu) { lapic_ipi(g_cpus[cpu].apic_id, ICR_FIXED | VEC_RESCHED); }

/* Without GS: panic may come from anywhere. */
void cpu_stop_others(void)
{
    u32 me = s_apic_ok ? lapic_id() : 0;
    s_halt_all = 1;
    for (int i = 0; i < g_ncpus; i++) {
        if (g_cpus[i].apic_id != me) {
            lapic_ipi(g_cpus[i].apic_id, ICR_NMI);
        }
    }
}

void cpu_kexec_quiesce(void)
{
    _disable();

    if (g_ncpus > 1 && s_apic_ok) {
        u32 me = lapic_id();
        cpu_stop_others();
        udelay(5000);
        for (int i = 0; i < g_ncpus; i++) {
            if (g_cpus[i].apic_id != me) {
                lapic_ipi(g_cpus[i].apic_id, 0x4500u); /* ICR_INIT: park AP in Wait-for-SIPI */
            }
        }
        udelay(10000);
    }

    if (s_apic_ok) {
        lapic_wr(LAPIC_TIMER, 0x10000u); /* mask LAPIC timer */
        lapic_wr(LAPIC_TICR, 0);
    }

    __outbyte(PIC1_DATA, 0xFF); /* mask legacy 8259 PIC */
    __outbyte(PIC2_DATA, 0xFF);
}

/* Intel P-state / turbo / energy-performance bias setup.
   Skipped when running under a hypervisor (CPUID.1:ECX[31]) or on non-Intel
   CPUs so unimplemented MSRs never raise #GP. Does not clear IA32_MISC_ENABLE
   bit 38 (firmware turbo-disable); reports its value at boot. */
static void cpu_pstate_init(int boot)
{
    int r[4];
    __cpuid(r, 0);
    int max_leaf = r[0];
    int is_intel = (r[1] == 0x756E6547 && r[3] == 0x49656E69 && r[2] == 0x6C65746E);
    __cpuid(r, 1);

    int hypervisor = (r[2] >> 31) & 1;
    if (!is_intel || hypervisor) {
        return;
    }

    int eist = (r[2] >> 7) & 1;

    int family = (r[0] >> 8) & 0xF;
    if (family == 0xF) {
        family += (r[0] >> 20) & 0xFF;
    }

    int turbo = 0, epb = 0;

    if (max_leaf >= 6) {
        __cpuid(r, 6);
        turbo = (r[0] >> 1) & 1; /* CPUID.06H:EAX[1] Intel Turbo Boost */
        epb = (r[2] >> 3) & 1;   /* CPUID.06H:ECX[3] IA32_ENERGY_PERF_BIAS */
    }

    u64 perf_st = 0, perf_ctl = 0, perf_ctl_new = 0;
    u64 misc = 0, turbo_lim = 0, epb_old = 0, epb_new = 0;
    int turbo_dis = 0;

    if (eist) {
        misc = __readmsr(MSR_IA32_MISC_ENABLE);
        turbo_dis = (int)((misc >> 38) & 1);
        perf_st = __readmsr(MSR_IA32_PERF_STATUS);
        perf_ctl = __readmsr(MSR_IA32_PERF_CTL);
        perf_ctl_new = perf_ctl;

        if (turbo && family == 6) {
            turbo_lim = __readmsr(MSR_TURBO_RATIO_LIMIT);

            u8 max_ratio = (u8)(turbo_lim & 0xFF);
            if (max_ratio && !turbo_dis) {
                perf_ctl_new = (perf_ctl & ~0xFF00ull) | ((u64)max_ratio << 8);
                __writemsr(MSR_IA32_PERF_CTL, perf_ctl_new);
            }
        }
    }

    if (epb) {
        epb_old = __readmsr(MSR_IA32_ENERGY_PERF_BIAS);
        epb_new = epb_old & ~0xFull; /* 0 = maximum performance */
        __writemsr(MSR_IA32_ENERGY_PERF_BIAS, epb_new);
    }

    if (boot) {
        kprintf("cpu: pstate eist=%d turbo=%d epb=%d misc=0x%llx (turbo_dis=%d) "
                "perf_st=0x%llx perf_ctl=0x%llx->0x%llx turbo_lim=0x%llx epb=0x%llx->0x%llx\n",
                eist, turbo, epb, misc, turbo_dis, perf_st, perf_ctl, perf_ctl_new, turbo_lim,
                epb_old, epb_new);
    }
}

/* Detect MONITOR/MWAIT with interrupt-as-break-event support (CPUID.05H:ECX[1])
   and pick C1 and the deepest supported C-state hint from CPUID.05H:EDX. */
static void cpu_mwait_init(void)
{
    int r[4];
    __cpuid(r, 0);
    int max_leaf = r[0];
    __cpuid(r, 1);

    if ((r[2] & (1 << 31)) || !(r[2] & (1 << 3)) || max_leaf < 5) {
        return; /* hypervisor or no MONITOR/MWAIT */
    }

    __cpuid(r, 5);

    if ((r[2] & 3) != 3) { /* extensions + IRQ break-event */
        return;
    }

    u32 edx = (u32)r[3];
    s_mwait_c1 = 0x00;
    s_mwait_deep = 0x00;

    if ((edx >> 24) & 0xF) {
        s_mwait_deep = 0x50; /* C6 */
    } else if ((edx >> 12) & 0xF) {
        s_mwait_deep = 0x20; /* C3 */
    } else if ((edx >> 8) & 0xF) {
        s_mwait_deep = 0x10; /* C2 */
    }

    s_mwait_ok = 1;
}

void cpu_idle(void)
{
    Cpu *c = this_cpu(); /* the idle thread never changes CPU */
    if (c->need_resched) {
        return;
    }

    u64 start = g_ticks;
    u64 next = sched_next_timer();
    int use_mwait = s_mwait_ok;
    bkl_unlock();

    if (g_perf_on) {
        perf_idle_enter();
    }

    while (!c->need_resched) {
        if (use_mwait) {
            /* Conservative C-state selection: use C1 when a timer wake is due
               within 2 ticks or during the first 4 ms of idleness. */
            u64 now = g_ticks;
            int soon = (next && next <= now + 2) || (now - start < 4);
            cpu_mwait(&c->need_resched, soon ? s_mwait_c1 : s_mwait_deep);
        } else {
            cpu_halt(); /* interrupts are handled in there */
        }
    }

    if (g_perf_on) {
        perf_idle_leave();
    }

    bkl_lock();
}

u64 cpu_idle_ticks(void)
{
    u64 sum = 0;
    for (int i = 0; i < g_ncpus; i++) {
        sum += g_cpus[i].idle_ticks;
    }
    return sum / (u64)g_ncpus;
}

/* --------------------------------------------------- per-CPU tables */

void cpu_set_kstack(u64 top)
{
    Cpu *c = this_cpu();
    c->kstack_top = top;
    TSS(c)->rsp0 = s_dmap_ready ? (DMAP_BASE + top) : top;
}

void cpu_set_user_gs(u64 base) { __writemsr(MSR_KERNEL_GS_BASE, base); }

void cpu_set_wow64(u64 wow64_cr3, u64 kcr3, u32 teb32)
{
    Cpu *c = this_cpu();
    c->wow64_cr3 = wow64_cr3;
    c->kcr3 = kcr3;

    if (wow64_cr3 && teb32) {
        u64 lim = 0x1FFFull; /* 8 KB TEB32 */
        c->gdt[8] = (lim & 0xFFFF) | (((u64)teb32 & 0xFFFFFFull) << 16) | (0xF2ull << 40) |
                    (0x4ull << 52) | (((u64)teb32 >> 24) << 56);
        cpu_load_fs(SEL_UFS32);
    } else {
        cpu_load_fs(SEL_UDATA);
    }
}

int cpu_ist_init(Cpu *c)
{
    u8 *nmi = pages_alloc(IST_PAGES, 0), *df = pages_alloc(IST_PAGES, 0);
    if (!nmi || !df) {
        return 0;
    }

    u64 off = s_dmap_ready ? DMAP_BASE : 0;
    TSS(c)->ist[0] = off + (u64)nmi + IST_PAGES * PAGE_SIZE;
    TSS(c)->ist[1] = off + (u64)df + IST_PAGES * PAGE_SIZE;
    return 1;
}

/* GDT with this CPU's TSS, the shared IDT, GS base = c (after the GS
   selector load, which clears the base), SYSCALL MSRs. */
static void cpu_load_tables(Cpu *c)
{
    DescPtr dp;
    u64 dmap = s_dmap_ready ? DMAP_BASE : 0;
    u64 tss = dmap + (u64)c->tss, lim = sizeof(Tss) - 1;
    c->self = c;
    c->dmap_base = dmap;
    memcpy(c->gdt, k_gdt, sizeof c->gdt);
    TSS(c)->iopb = sizeof(Tss); /* beyond the limit: no I/O bitmap, all ports denied */
    /* TSS descriptor: access 89 = P, DPL0, S=0, type 9 (available 64-bit TSS);
       G=0, byte granular limit; the second qword holds base[63:32]. */
    c->gdt[6] = (lim & 0xFFFF) | ((tss & 0xFFFFFF) << 16) | (0x89ull << 40) |
                ((lim >> 16 & 0xF) << 48) | ((tss >> 24 & 0xFF) << 56);
    c->gdt[7] = tss >> 32;
    dp.limit = sizeof c->gdt - 1;
    dp.base = dmap + (u64)c->gdt;
    gdt_load(&dp);
    dp.limit = sizeof g_idt - 1;
    dp.base = dmap + (u64)g_idt;
    __lidt(&dp);
    __writemsr(MSR_GS_BASE, dmap + (u64)c);
    __writemsr(MSR_KERNEL_GS_BASE, 0);

    /* SYSCALL: CS = STAR[47:32] = 08, SS = 08+8 = 10.
       SYSRET (64-bit): CS = STAR[63:48]+16 = 2B, SS = STAR[63:48]+8 = 23.
       The base must carry RPL 3 itself: AMD CPUs do not force it on SS, and an
       SS of 20 makes the next IRETQ to ring 3 raise #GP(20) in the kernel. */
    __writemsr(MSR_EFER, __readmsr(MSR_EFER) | EFER_SCE);
    __writemsr(MSR_STAR, ((u64)SEL_UCODE32 << 48) | ((u64)SEL_KCODE << 32));
    __writemsr(MSR_LSTAR, dmap + (u64)syscall_entry);
    __writemsr(MSR_CSTAR, dmap + (u64)syscall_compat_reject);
    __writemsr(MSR_SFMASK, SFMASK_BITS);
    {
        int r[4];
        __cpuid(r, 1);

        if (r[3] & (1 << 11)) { /* SEP: disable SYSENTER (CS = 0 raises #GP) */
            __writemsr(MSR_SYSENTER_CS, 0);
        }
    }
}

/* Another CPU, on its idle thread's stack (smp.c ap_main), IF=0. Everything
   here is this CPU's own state, so it runs before the CPU takes the BKL. */
void cpu_init_ap(Cpu *c)
{
    cpu_load_tables(c);
    cpu_fpu_init();
    mm_init_cpu();

    if (s_x2apic && !(__readmsr(MSR_APIC_BASE) & (1 << 10))) {
        __writemsr(MSR_APIC_BASE, __readmsr(MSR_APIC_BASE) | (1 << 11) | (1 << 10));
    }

    lapic_setup(0);
    cpu_pstate_init(0);
}

/* ----------------------------------------------------------- PIC, PIT */

static void outb_wait(u16 port, u8 v)
{
    __outbyte(port, v);
    __outbyte(0x80, 0); /* POST port write: ~1 us delay for old PICs */
}

static void pic_init(void)
{
    outb_wait(PIC1_CMD, 0x11); /* ICW1: edge, cascade, ICW4 follows */
    outb_wait(PIC2_CMD, 0x11);
    outb_wait(PIC1_DATA, 0x20); /* ICW2: IRQ0..7  -> 0x20..0x27 */
    outb_wait(PIC2_DATA, 0x28); /*       IRQ8..15 -> 0x28..0x2F */
    outb_wait(PIC1_DATA, 0x04); /* ICW3: slave on IRQ2 */
    outb_wait(PIC2_DATA, 0x02); /*       slave identity 2 */
    outb_wait(PIC1_DATA, 0x01); /* ICW4: 8086 mode, normal EOI */
    outb_wait(PIC2_DATA, 0x01);
    __outbyte(PIC1_DATA, 0xF8); /* OCW1: IRQ0 timer, IRQ1 keyboard, IRQ2 cascade */
    __outbyte(PIC2_DATA, 0xEF); /*       IRQ12 mouse */
}

/* Wait 10 ms on PIT channel 2 (gated one-shot, output readable at port 0x61
   bit 5). 1 if the PIT behaved. */
static int pit_wait_10ms(void)
{
    u8 p61 = (u8)((__inbyte(0x61) & ~0x02) | 0x01); /* gate on, speaker off */
    u32 n = PIT_TICK_RATE / 100, i;
    __outbyte(0x61, p61 & ~0x01);
    __outbyte(PIT_MODE, 0xB0); /* channel 2, lobyte/hibyte, mode 0 */
    __outbyte(PIT_CH2, (u8)n);
    __outbyte(PIT_CH2, (u8)(n >> 8));
    __outbyte(0x61, p61); /* rising gate edge is not needed in mode 0, but harmless */
    for (i = 0; i < 50000000 && !(__inbyte(0x61) & 0x20); i++) {
    }
    return i < 50000000 && i > 16;
}

/* ACPI PM Timer (3,579,545 Hz) from FADT ("FACP"). Present on virtually all
   modern Intel/AMD boards and QEMU Q35, even when legacy PIT is absent. */
static void pmtmr_init(void)
{
    const u8 *fadt = acpi_find("FACP");
    if (!fadt) {
        return;
    }

    u32 len = *(const u32 *)(fadt + 4);
    if (len < 116) {
        return;
    }

    u32 flags = *(const u32 *)(fadt + 112);
    s_pmtmr_mask = (flags & (1u << 8)) ? 0xFFFFFFFFu : ACPI_PM_MASK;

    if (len >= 220) {
        u8 space = fadt[208];

        u64 addr = *(const u64 *)(fadt + 212);
        if (addr && space == 0) {
            s_pmtmr_mmio = (volatile u32 *)mmio_map(addr, 4);
            if (s_pmtmr_mmio) {
                return;
            }
        } else if (addr && addr <= 0xFFFF && space == 1) {
            s_pmtmr_port = (u16)addr;
            return;
        }
    }

    u32 blk = *(const u32 *)(fadt + 76);
    if (blk && blk <= 0xFFFF) {
        s_pmtmr_port = (u16)blk;
    }
}

static u32 pmtmr_read(void) { return s_pmtmr_mmio ? *s_pmtmr_mmio : __indword(s_pmtmr_port); }

static int pmtmr_wait_10ms(void)
{
    if (!s_pmtmr_mmio && !s_pmtmr_port) {
        return 0;
    }

    u32 t0 = pmtmr_read(), i;
    for (i = 0; i < 50000000; i++) {
        u32 dt = (pmtmr_read() - t0) & s_pmtmr_mask;
        if (dt >= PMTMR_TICKS_PER_SEC / 100) { /* 3,579,545 Hz / 100 = 10.000 ms */
            return i > 8;
        }
    }
    return 0;
}

/* Wait 10 ms using the best available reference clock (ACPI PM Timer, else PIT ch2). */
static int ref_wait_10ms(void) { return pmtmr_wait_10ms() || pit_wait_10ms(); }

/* Calibrate both TSC (preferring CPUID leaf 0x15 if populated) and the local
   APIC timer against one 10 ms reference interval. */
static void timers_calibrate(void)
{
    int r[4];
    __cpuid(r, 0);

    if (r[0] >= 0x15) {
        __cpuid(r, 0x15);

        if (r[0] && r[1] && r[2]) {
            u64 hz = (u64)(u32)r[2] * (u32)r[1] / (u32)r[0];
            if (hz >= 10000000) {
                s_tsc_tick = hz / HZ;
                s_tsc0 = __rdtsc();
            }
        }
    }

    pmtmr_init();

    if (s_apic_ok) {
        lapic_wr(LAPIC_TDCR, 3);
        lapic_wr(LAPIC_TIMER, 0x10000 | VEC_TIMER); /* masked one-shot */
        lapic_wr(LAPIC_TICR, 0xFFFFFFFF);
    }

    u64 t0 = __rdtsc();
    int ok = ref_wait_10ms();
    u64 dt = __rdtsc() - t0;
    u32 lapic_dt = 0;

    if (s_apic_ok) {
        lapic_dt = 0xFFFFFFFF - lapic_rd(LAPIC_TCCR);
        lapic_wr(LAPIC_TICR, 0);
    }

    if (ok) {
        if (!s_tsc_tick && dt > 100000) {
            s_tsc_tick = dt * 100 / HZ;
            s_tsc0 = __rdtsc();
        }

        if (s_apic_ok && lapic_dt > 100) {
            s_timer_count = (u32)((u64)lapic_dt * 100 / HZ);
        }
    }
}

void lapic_timer_calibrate(void)
{
    if (!s_timer_count) {
        timers_calibrate();
    }
}

void udelay(u64 us)
{
    if (s_tsc_tick) {
        u64 end = __rdtsc() + us * s_tsc_tick * HZ / 1000000;
        while (__rdtsc() < end) {
            _mm_pause();
        }
        return;
    }

    for (u64 i = 0; i < (us + 9999) / 10000; i++) {
        ref_wait_10ms();
    }
}

u64 cpu_tsc_hz(void) { return s_tsc_tick * HZ; }

int cpu_tsc_synced(void)
{
    for (int i = 0; i < g_ncpus; i++) {
        if (g_cpus[i].tsc_off) {
            return 0;
        }
    }
    return 1;
}

u64 time_us(void)
{
    static volatile i64 s_last_us;
    u64 us;

    if (!s_tsc_tick) {
        us = g_ticks * (1000000 / HZ);
    } else {
        i64 adj = (i64)__rdtsc() - this_cpu()->tsc_off;
        u64 now = adj > 0 ? (u64)adj : 0;
        u64 dt = now > s_tsc0 ? now - s_tsc0 : 0;
        u64 tick_us = 1000000 / HZ;
        us = (dt / s_tsc_tick) * tick_us + (dt % s_tsc_tick) * tick_us / s_tsc_tick;
    }

    for (;;) {
        i64 prev = s_last_us;
        if ((i64)us <= prev) {
            return (u64)prev;
        }

        if (_InterlockedCompareExchange64(&s_last_us, (i64)us, prev) == prev) {
            return us;
        }
    }
}

static u8 cmos(u8 reg)
{
    __outbyte(0x70, reg);
    return __inbyte(0x71);
}

static u32 bcd(u8 v, int binary) { return binary ? v : (v >> 4) * 10u + (v & 15); }

/* Days since 1970-01-01 for Gregorian date (y, m 1..12, d 1..31) (Howard Hinnant). */
static i64 days_from_civil(i64 y, u32 m, u32 d)
{
    if (m <= 2) {
        y--;
    }

    i64 era = (y >= 0 ? y : y - 399) / 400;
    u32 yoe = (u32)(y - era * 400);                                  /* [0, 399] */
    u32 doy = (153u * (m > 2 ? m - 3u : m + 9u) + 2u) / 5u + d - 1u; /* [0, 365] */
    u32 doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;              /* [0, 146096] */
    return era * 146097 + (i64)doe - 719468;
}

/* Gregorian date and weekday (0=Sunday..6=Saturday) from days since 1970-01-01. */
static void civil_from_days(i64 z, u32 *year, u32 *month, u32 *day, u32 *weekday)
{
    i64 wd = (z + 4) % 7; /* 1970-01-01 was Thursday (4) */
    if (wd < 0) {
        wd += 7;
    }

    z += 719468;
    i64 era = (z >= 0 ? z : z - 146096) / 146097;
    u32 doe = (u32)(z - era * 146097);                                   /* [0, 146096] */
    u32 yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u; /* [0, 399] */
    i64 y = (i64)yoe + era * 400;
    u32 doy = doe - (365u * yoe + yoe / 4u - yoe / 100u); /* [0, 365] */
    u32 mp = (5u * doy + 2u) / 153u;                      /* [0, 11] */
    u32 d = doy - (153u * mp + 2u) / 5u + 1u;             /* [1, 31] */

    u32 m = mp < 10u ? mp + 3u : mp - 9u; /* [1, 12] */
    if (m <= 2u) {
        y++;
    }

    if (year) {
        *year = (u32)y;
    }

    if (month) {
        *month = m;
    }

    if (day) {
        *day = d;
    }

    if (weekday) {
        *weekday = (u32)wd;
    }
}

static void rtc_read(void)
{
    u8 b, hr, min, sec, d, m, y, hr2, min2, sec2, d2, m2, y2;
    int tries = 0;
    do {
        for (int i = 0; i < 100000 && (cmos(RTC_REG_A) & RTC_UIP); i++) {
        } /* update in progress */
        sec = cmos(RTC_SECONDS);
        min = cmos(RTC_MINUTES);
        hr = cmos(RTC_HOURS);
        d = cmos(RTC_DAY_OF_MONTH);
        m = cmos(RTC_MONTH);
        y = cmos(RTC_YEAR);
        for (int i = 0; i < 100000 && (cmos(RTC_REG_A) & RTC_UIP); i++) {
        }
        sec2 = cmos(RTC_SECONDS);
        min2 = cmos(RTC_MINUTES);
        hr2 = cmos(RTC_HOURS);
        d2 = cmos(RTC_DAY_OF_MONTH);
        m2 = cmos(RTC_MONTH);
        y2 = cmos(RTC_YEAR);
    } while ((sec != sec2 || min != min2 || hr != hr2 || d != d2 || m != m2 || y != y2) &&
             ++tries < 8);
    b = cmos(RTC_REG_B);
    int bin = b & RTC_DM_BINARY, pm = hr & 0x80;
    u32 h = bcd(hr & 0x7F, bin);

    if (!(b & RTC_24H)) {
        h = h % 12 + (pm ? 12 : 0); /* 12-hour mode */
    }

    u32 mn = bcd(min, bin), sc = bcd(sec, bin);
    u32 dy = bcd(d, bin), mo = bcd(m, bin), yr = 2000u + bcd(y, bin);

    if (h > 23u) {
        h = 0;
    }

    if (mn > 59u) {
        mn = 0;
    }

    if (sc > 59u) {
        sc = 0;
    }

    if (mo < 1u || mo > 12u) {
        mo = 1;
    }

    if (dy < 1u || dy > 31u) {
        dy = 1;
    }

    i64 days = days_from_civil((i64)yr, mo, dy);
    if (days < 0) {
        days = 0;
    }

    u64 unix_secs = (u64)days * 86400ull + (u64)h * 3600ull + (u64)mn * 60ull + (u64)sc;
    s_boot_unix_us = unix_secs * 1000000ull;
    s_boot_us = time_us();
}

u64 wall_unix_us(void)
{
    u64 now = time_us();
    return s_boot_unix_us + (now >= s_boot_us ? now - s_boot_us : 0);
}

u32 rtc_seconds_today(void) { return (u32)((wall_unix_us() / 1000000ull) % 86400ull); }

void rtc_date(u32 *year, u32 *month, u32 *day, u32 *weekday)
{
    u64 days = (wall_unix_us() / 1000000ull) / 86400ull;
    civil_from_days((i64)days, year, month, day, weekday);
}

/* IRQ7/IRQ15 with the ISR bit clear is spurious: no EOI to that PIC. */
static int pic_spurious(u32 irq)
{
    u16 cmd = irq < 8 ? PIC1_CMD : PIC2_CMD;
    __outbyte(cmd, 0x0B); /* OCW3: next read of cmd returns the ISR */
    return !(__inbyte(cmd) & 0x80);
}

void cpu_init(void)
{
    Cpu *c = &g_cpus[0];
    for (int v = 0; v < 256; v++) {
        u64 h = trap_stubs[v];
        g_idt[v].off_lo = (u16)h;
        g_idt[v].sel = SEL_KCODE;
        g_idt[v].ist = 0;
        g_idt[v].attr = 0x8E; /* P, DPL0, type E = 64-bit interrupt gate (clears IF) */
        g_idt[v].off_mid = (u16)(h >> 16);
        g_idt[v].off_hi = (u32)(h >> 32);
        g_idt[v].rsvd = 0;
    }
    /* Vector 3 (#BP / INT 3) and 0x80 (WoW64 32-bit syscall) must be DPL3. */
    g_idt[3].attr = 0xEE;
    g_idt[0x80].attr = 0xEE;
    cpu_load_tables(c);
    c->online = 1;
    cpu_set_kstack((u64)(g_bootstack + BOOTSTACK_SIZE));
    cpu_fpu_init();

    pic_init();
    __outbyte(PIT_MODE, 0x36); /* PIT ch0, lobyte/hibyte, mode 3, binary (fallback if no LAPIC) */
    __outbyte(PIT_CH0, (u8)(PIT_DIV & 0xFF));
    __outbyte(PIT_CH0, (u8)(PIT_DIV >> 8));
    rtc_read();
    bkl_lock(); /* all kernel code runs under it from here on */
}

/* ------------------------------------------------------- FPU/SSE/AVX state
   Each thread has a save area of s_fpu_size bytes, saved and restored only
   on a thread switch (sched.c). With XSAVE it covers every component enabled
   in XCR0: x87, SSE, and AVX / AVX-512 where the CPU has them; without it,
   FXSAVE's 512 bytes (x87 + SSE). */
#define CR0_MP         (1ull << 1)
#define CR0_EM         (1ull << 2)
#define CR0_TS         (1ull << 3)
#define CR0_NE         (1ull << 5)
#define CR4_OSFXSR     (1ull << 9)
#define CR4_OSXMMEXCPT (1ull << 10)
#define CR4_OSXSAVE    (1ull << 18)

static u64 s_xcr0; /* 0: no XSAVE, FXSAVE is used */
static u32 s_fpu_size = 512;
static int s_xsaveopt;

/* Every CPU: x87 and SSE on (CR0.EM off, MP and NE on, no lazy switching
   via TS), SSE exceptions reported as #XM; with XSAVE: CR4.OSXSAVE and
   XCR0 = x87 | SSE | AVX | AVX-512 as far as the CPU supports them. The
   boot CPU decides XCR0 and the area size, the others copy it. */
void cpu_fpu_init(void)
{
    int r[4];
    __writecr0((__readcr0() & ~(CR0_EM | CR0_TS)) | CR0_MP | CR0_NE);
    u64 cr4 = __readcr4() | CR4_OSFXSR | CR4_OSXMMEXCPT;
    __cpuid(r, 1);

    if (!(r[2] & (1 << 26))) { /* ECX bit 26: XSAVE */
        __writecr4(cr4);
        return;
    }

    __writecr4(cr4 | CR4_OSXSAVE);

    if (!s_xcr0) {
        int avx = (r[2] >> 28) & 1, avx512 = 0;
        __cpuidex(r, 0, 0);

        if (r[0] >= 7) {
            __cpuidex(r, 7, 0);
            avx512 = (r[1] >> 16) & 1; /* EBX bit 16: AVX512F */
        }

        __cpuidex(r, 0xD, 0); /* EDX:EAX = components XCR0 may enable */

        u64 sup = (u32)r[0] | (u64)(u32)r[3] << 32, x = XCR0_X87 | XCR0_SSE;
        if (avx && (sup & XCR0_AVX)) {
            x |= XCR0_AVX;
        }

        if ((x & XCR0_AVX) && avx512 && (sup & XCR0_AVX512) == XCR0_AVX512) {
            x |= XCR0_AVX512;
        }

        _xsetbv(0, x);
        __cpuidex(r, 0xD, 0); /* EBX: area size for what XCR0 enables now */
        s_fpu_size = (u32)r[1];
        __cpuidex(r, 0xD, 1);
        s_xsaveopt = r[0] & 1; /* EAX bit 0: XSAVEOPT */
        s_xcr0 = x;
        return;
    }

    _xsetbv(0, s_xcr0);
}

u64 cpu_xcr0(void) { return s_xcr0; }

#define FPU_PAGES ((s_fpu_size + PAGE_SIZE - 1) / PAGE_SIZE)

/* A save area holding the processor's initial state. XRSTOR with XSTATE_BV
   = 0 (the zeroed header) puts every component into its init state but
   still loads MXCSR from the area, so that one must be set; the x87 control
   word is for FXRSTOR. Both are the values user_enter loads (fninit, ldmxcsr). */
void *fpu_alloc(void)
{
    u8 *a = pages_alloc(FPU_PAGES, 1);
    if (a) {
        *(u16 *)(a + 0) = 0x037F;         /* x87 control word: all exceptions masked */
        *(u32 *)(a + 24) = INITIAL_MXCSR; /* MXCSR: all exceptions masked */
    }

    return a;
}

void fpu_reset(void *a)
{
    memset(a, 0, s_fpu_size);
    *(u16 *)((u8 *)a + 0) = 0x037F;         /* x87 control word: all exceptions masked */
    *(u32 *)((u8 *)a + 24) = INITIAL_MXCSR; /* MXCSR: all exceptions masked */
}

void fpu_free(void *a) { pages_free(a, FPU_PAGES); }

/* XSAVEOPT may skip components that are unmodified since the last XRSTOR
   from the same area; that holds here because a CPU restores the incoming
   thread's area right after saving the outgoing one. */
void fpu_save(void *a)
{
    if (!s_xcr0) {
        _fxsave64(a);
    } else if (s_xsaveopt) {
        _xsaveopt64(a, s_xcr0);
    } else {
        _xsave64(a, s_xcr0);
    }
}

void fpu_restore(const void *a)
{
    if (!s_xcr0) {
        _fxrstor64(a);
    } else {
        _xrstor64(a, s_xcr0);
    }
}

/* Shell command "cpus". */
void cpu_list(void)
{
    kprintf("  CPU  APIC  IDLE  RUNNING\n");
    for (int i = 0; i < g_ncpus; i++) {
        Cpu *c = &g_cpus[i];
        u64 dt = g_ticks - c->stat_ticks, di = c->idle_ticks - c->stat_idle;
        u64 pct = dt ? (di >= dt ? 100 : di * 100 / dt) : 0;
        Thread *t = c->thread;
        kprintf("  %-4d %-5u %3llu%%  %s%s\n", i, c->apic_id, pct, t ? t->name : "?",
                t == c->idle   ? ""
                : t && t->proc ? " (user)"
                               : " (kernel)");
        c->stat_ticks = g_ticks;
        c->stat_idle = c->idle_ticks;
    }
    kprintf("  %d CPU%s, %d threads; idle %% since the previous 'cpus' or boot\n", g_ncpus,
            g_ncpus == 1 ? "" : "s", sched_count(NULL));
    kprintf("  saved per thread: x87 SSE%s%s (%s, %u bytes)\n", (s_xcr0 & XCR0_AVX) ? " AVX" : "",
            (s_xcr0 & XCR0_AVX512) ? " AVX-512" : "",
            !s_xcr0      ? "FXSAVE"
            : s_xsaveopt ? "XSAVEOPT"
                         : "XSAVE",
            s_fpu_size);
}

/* ------------------------------------------------------------- traps */

static const char *const k_exc_names[32] = {"#DE divide error",
                                            "#DB debug",
                                            "NMI",
                                            "#BP breakpoint",
                                            "#OF overflow",
                                            "#BR bound range",
                                            "#UD invalid opcode",
                                            "#NM device not available",
                                            "#DF double fault",
                                            "coprocessor segment overrun",
                                            "#TS invalid TSS",
                                            "#NP segment not present",
                                            "#SS stack fault",
                                            "#GP general protection",
                                            "#PF page fault",
                                            "reserved",
                                            "#MF x87 FP error",
                                            "#AC alignment check",
                                            "#MC machine check",
                                            "#XM SIMD FP error",
                                            "#VE virtualization",
                                            "#CP control protection",
                                            "reserved",
                                            "reserved",
                                            "reserved",
                                            "reserved",
                                            "reserved",
                                            "reserved",
                                            "#HV hypervisor injection",
                                            "#VC VMM communication",
                                            "#SX security",
                                            "reserved"};

/* Without GS (an NMI or fault may hit where GS is still the user's). */
static NORETURN void kernel_fault(const TrapFrame *tf, u64 cr2)
{
    kprintf("\n*** %s (vector %llu) in kernel on the CPU with APIC id %u, error code %llx\n",
            k_exc_names[tf->vector], tf->vector, s_apic_ok ? lapic_id() : 0, tf->error);
    kprintf("RIP %016llx  CS %04llx  RFLAGS %016llx\n", tf->rip, tf->cs, tf->rflags);
    kprintf("RSP %016llx  SS %04llx  CR2    %016llx\n", tf->rsp, tf->ss, cr2);
    kprintf("RAX %016llx  RBX %016llx  RCX %016llx\n", tf->rax, tf->rbx, tf->rcx);
    kprintf("RDX %016llx  RSI %016llx  RDI %016llx\n", tf->rdx, tf->rsi, tf->rdi);
    kprintf("RBP %016llx  R8  %016llx  R9  %016llx\n", tf->rbp, tf->r8, tf->r9);
    kprintf("R10 %016llx  R11 %016llx  R12 %016llx\n", tf->r10, tf->r11, tf->r12);
    kprintf("R13 %016llx  R14 %016llx  R15 %016llx\n", tf->r13, tf->r14, tf->r15);
    panic("unhandled CPU exception %llu at %p", tf->vector, (void *)tf->rip);
}

/* System tick on CPU 0 (called under the BKL from LAPIC VEC_TIMER or legacy PIT IRQ0). */
static void kuser_write_time(volatile u32 *ks, u64 val)
{
    u32 lo = (u32)val;
    u32 hi = (u32)(val >> 32);
    ks[2] = hi; /* High2Time */
    _ReadWriteBarrier();
    ks[0] = lo; /* LowPart */
    _ReadWriteBarrier();
    ks[1] = hi; /* High1Time */
}

static void kuser_update(void)
{
    u8 *ks = mm_kuser_shared();
    if (!ks) {
        return;
    }

    u64 it = time_us() * 10ull;
    u64 st = (wall_unix_us() + 11644473600000000ull) * 10ull;
    *(volatile u32 *)(ks + 0x000) = (u32)g_ticks;            /* TickCountLowDeprecated */
    kuser_write_time((volatile u32 *)(ks + 0x008), it);      /* InterruptTime */
    kuser_write_time((volatile u32 *)(ks + 0x014), st);      /* SystemTime */
    kuser_write_time((volatile u32 *)(ks + 0x320), g_ticks); /* TickCount */
    *(volatile u32 *)(ks + 0x3C0) = (u32)cpu_count();        /* ActiveProcessorCount */
}

static void boot_tick(int user)
{
    u64 now = s_tsc_tick ? (__rdtsc() - s_tsc0) / s_tsc_tick : g_ticks + 1;
    u64 d = now > g_ticks ? now - g_ticks : 0;
    g_ticks += d;
    kuser_update();

    if (d > 1 && g_perf_on) {
        perf_tick_gap(d);
    }

    if (!user && sched_is_idle()) {
        this_cpu()->idle_ticks += d;
    }

    input_poll_serial();
    sched_tick();
}

/* The local APIC's own vectors. Handled without the BKL as far as
   possible: an AP's timer tick takes the lock only when its thread in
   ring 3 is due to be switched, so ticks never queue up on the lock. */
static void local_vector(const TrapFrame *tf, u64 v, int user)
{
    Cpu *c = this_cpu();

    if (v == VEC_REQ) {
        cpu_poll_requests();
        lapic_eoi();
        return;
    }

    if (v == VEC_TIMER) {
        lapic_eoi();

        if (user && g_perf_on) {
            perf_sample(tf->rip);
        }

        if (c->index == 0 && s_boot_lapic_timer) {
            bkl_lock();
            boot_tick(user);

            if (user) {
                if (g_thread && g_thread->proc) {
                    g_thread->user_rsp =
                        g_thread->wow64_as ? (WOW64_BASE + (u64)(u32)tf->rsp) : tf->rsp;
                    g_thread->user_rip =
                        g_thread->wow64_as ? (WOW64_BASE + (u64)(u32)tf->rip) : tf->rip;
                }

                sched_preempt();
                proc_check_kill();
            }

            bkl_unlock();
            return;
        }

        u64 now = g_ticks;

        if (!user) {
            if (c->thread == c->idle) {
                u64 d = (c->last_tick && now > c->last_tick) ? (now - c->last_tick) : 1;
                c->idle_ticks += d;
            }

            c->last_tick = now;
            return;
        }

        c->last_tick = now;

        if (g_ticks >= c->slice_end || (c->thread && c->thread->suspend_pending)) {
            c->need_resched = 1;
        }

        if (!c->need_resched) {
            return;
        }
    } else if (v == VEC_RESCHED) {
        lapic_eoi();

        if (!user) {
            return; /* woke the idle halt: cpu_idle sees need_resched */
        }
    } else {
        return; /* spurious (no EOI) or unknown */
    }

    /* Leaving ring 3: switch threads if due, park if suspended, die if dying. */
    bkl_lock();

    if (g_thread && g_thread->proc) {
        g_thread->user_rsp = g_thread->wow64_as ? (WOW64_BASE + (u64)(u32)tf->rsp) : tf->rsp;
        g_thread->user_rip = g_thread->wow64_as ? (WOW64_BASE + (u64)(u32)tf->rip) : tf->rip;
    }

    sched_preempt();
    proc_check_kill();
    bkl_unlock();
}

static int apic_cpu_index(void)
{
    if (!s_apic_ok) {
        return 0;
    }

    u32 id = lapic_id();
    for (int i = 0; i < g_ncpus; i++) {
        if (g_cpus[i].apic_id == id) {
            return i;
        }
    }
    return 0;
}

void trap_dispatch(TrapFrame *tf)
{
    u64 v = tf->vector;
    int user = (tf->cs & 3) == 3, took;

    if (v == 2) { /* NMI */
        if (s_halt_all) {
            for (;;) {
                __halt(); /* another CPU panicked; NMIs stay blocked */
            }
        }

        int ci = apic_cpu_index();
        u64 gs = __readmsr(MSR_GS_BASE);

        int gs_ok = (gs >= (u64)g_cpus && gs < (u64)(g_cpus + MAX_CPUS)) ||
                    (gs >= DMAP_BASE + (u64)g_cpus && gs < DMAP_BASE + (u64)(g_cpus + MAX_CPUS));
        if (gs_ok) {
            kprintf("cpu%d: NMI received (rip=%llx)\n", ci, tf->rip);
        } else {
            /* GS may still be the user's (e.g. syscall_entry before swapgs):
               log via COM1 without touching this_cpu(). */
            char msg[64];
            int n = ksnprintf(msg, sizeof msg, "cpu%d: NMI received (rip=%llx)\n", ci, tf->rip);
            for (int i = 0; i < n; i++) {
                if (msg[i] == '\n') {
                    serial_putc('\r');
                }

                serial_putc(msg[i]);
            }
        }

        return;
    }

    if (v >= VEC_RESCHED) {
        local_vector(tf, v, user);
        return;
    }

    /* The lock is not held when the interrupt came from ring 3 or from the
       idle halt. A fault in kernel code without it (the few lock-free paths)
       is a kernel bug. */
    took = !bkl_held();
    if (took) {
        if (v < 32 && !user) {
            kernel_fault(tf, __readcr2());
        }

        bkl_lock();
    }

    if (v == 0x80) {
        if (user && g_proc_active && g_thread->wow64_as &&
            (tf->cs & ~3ull) == (SEL_UCODE32 & ~3ull)) {
            wow64_syscall(tf);
            goto resume;
        }

        if (user && g_proc_active) {
            proc_on_fault(tf, 0);
        }

        goto out;
    }

    if (v < 32) {
        u64 cr2 = __readcr2();

        /* A committed page without memory yet: give it, run the instruction again.
           A WoW64 thread faulting at cr2 >= 4 GB (e.g. after a far jump to 64-bit CS)
           must not demand-commit pages in Process.as; treat as access violation. */
        if (v == 14 && user && g_proc_active && !(g_thread->wow64_as && cr2 >= LOW_END)) {
            u64 fva = (g_thread->wow64_as && cr2 < LOW_END) ? (WOW64_BASE + cr2) : cr2;
            u64 f0 = g_perf_on ? perf_now() : 0;
            int given = vm_fault(fva, tf->error);

            if (f0) {
                perf_fault(perf_now() - f0);
            }

            if (given) {
                goto resume;
            }
        }

        /* Ring-3 CPU faults go to ntdll!KiUserExceptionDispatcher when loaded. */
        if (g_proc_active && user && proc_try_deliver_fault(tf, cr2)) {
            goto out;
        }

        /* In ring 3, or in a system call on the process's behalf (a pointer
           that passed the checks and then went away): the process ends. With
           a KMutex held the kernel's own state is half-updated: no way on. */
        if (g_proc_active && (user || !g_thread->nlocks)) {
            proc_on_fault(tf, cr2);
        }

        kernel_fault(tf, cr2);
    }

    if (v >= 0x20 && g_perf_on) {
        perf_irq((u32)v);
    }

    if (v >= 0x20 && v < 0x30) { /* IRQ 0..15, boot CPU only */
        u32 irq = (u32)(v - 0x20);
        if ((irq == 7 || irq == 15) && pic_spurious(irq)) {
            if (irq == 15) {
                __outbyte(PIC1_CMD, PIC_EOI); /* the master did see IRQ2 */
            }

            goto out;
        }

        if (irq == 0) {
            if (!s_boot_lapic_timer) {
                if (user && g_perf_on) {
                    perf_sample(tf->rip);
                }

                boot_tick(user);
            }
        } else if (irq == 1) {
            kbd_irq();
        } else if (irq == 12) {
            mouse_irq();
        } else if (s_pic_irq[irq].fn) {
            s_pic_irq[irq].fn(s_pic_irq[irq].arg);
        }

        if (irq >= 8) {
            __outbyte(PIC2_CMD, PIC_EOI);
        }

        __outbyte(PIC1_CMD, PIC_EOI);
    } else if (v >= VEC_DEV0 && v < (u64)(VEC_DEV0 + NDEV)) {
        /* Always EOI device MSI vectors even if a stray/late MSI arrived before
           its driver registered, so LAPIC ISR/PPR can never wedge. */
        if (v < (u64)(VEC_DEV0 + s_ndev_irq) && s_dev_irq[v - VEC_DEV0].fn) {
            s_dev_irq[v - VEC_DEV0].fn(s_dev_irq[v - VEC_DEV0].arg);
        }

        lapic_eoi();
    } else {
        goto out; /* spurious */
    }

    /* Interrupts only arrive in ring 3 or in the idle thread's hlt, so
       the kernel itself is never preempted. A user thread is switched
       out here when its slice is over or a more urgent thread woke up,
       and a killed process dies on its way back to ring 3. This thread
       may continue on another CPU, which then holds the BKL: `took` is
       still right. */
resume:
    if (user) {
        if (v != 0x80 && g_thread && g_thread->proc) {
            g_thread->user_rsp = g_thread->wow64_as ? (WOW64_BASE + (u64)(u32)tf->rsp) : tf->rsp;
            g_thread->user_rip = g_thread->wow64_as ? (WOW64_BASE + (u64)(u32)tf->rip) : tf->rip;
        }

        sched_preempt();
        proc_check_kill();
    }

out:
    if (took) {
        bkl_unlock();
    }
}
