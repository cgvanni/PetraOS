/* smp.c -- find the other CPUs (ACPI MADT) and start them.
 *
 * Each application processor (AP) is started with INIT and two STARTUP
 * IPIs at a real-mode trampoline copied to a page of conventional memory
 * below 1 MB (mm.c never hands out RAM there). The trampoline switches to
 * protected mode, enables PAE, long mode and NX, loads the kernel's PML4
 * (below 4 GB, which is identity mapped) and far-jumps to ap_entry64 in
 * arch.asm, which takes the stack in g_ap_rsp and calls ap_main(). APs are
 * started one at a time: the trampoline and g_ap_rsp are shared.
 */
#include "kernel.h"
#include "efi.h"
#include "gpudev.h"

/* arch.asm */
void ap_entry64(void);
extern u64 g_ap_rsp;
void ap_main(void);

/* cpu.c (private to cpu.c and smp.c) */
extern int g_ncpus;
void cpu_init_ap(Cpu *c);
int cpu_ist_init(Cpu *c);
u32 lapic_id(void);
int lapic_ok(void);
void lapic_ipi(u32 apic_id, u32 icr_lo);
void lapic_timer_calibrate(void);
void udelay(u64 us);

#define TRAMP_PREF 0x8000ull /* preferred trampoline page */
#define ICR_INIT   0x4500    /* INIT, level assert */
#define ICR_SIPI   0x4600    /* STARTUP, vector = page number */

/* ------------------------------------------------------------- ACPI */

static int acpi_sum(const u8 *p, u32 n)
{
    u8 s = 0;
    for (u32 i = 0; i < n; i++) {
        s += p[i];
    }
    return s == 0;
}

static const u8 *acpi_map(u64 a, u64 size)
{
    if (!a || !size || a + size < a) {
        return NULL;
    }

    if (a + size <= LOW_END) {
        return (const u8 *)a;
    }

    return (const u8 *)mmio_map(a, size);
}

/* A system description table at physical address a with this signature,
   length and checksum ok. Tables above 4 GB are mapped through mmio_map(). */
static const u8 *acpi_table(u64 a, const char *sig)
{
    if (!a) {
        return NULL;
    }

    const u8 *hdr = acpi_map(a, 36);
    if (!hdr) {
        return NULL;
    }

    u32 len = *(const u32 *)(hdr + 4);
    if (memcmp(hdr, sig, 4) || len < 36 || len > 0x400000) {
        return NULL;
    }

    const u8 *t = (a + len <= LOW_END) ? (const u8 *)a : acpi_map(a, len);
    if (!t || !acpi_sum(t, len)) {
        return NULL;
    }

    return t;
}

static const u8 *s_acpi_root;
static int s_acpi_x, s_acpi_probed;

static void acpi_init_root(void)
{
    if (s_acpi_probed) {
        return;
    }

    s_acpi_probed = 1;

    if (!g_boot.acpi_rsdp) {
        return;
    }

    const u8 *rsdp = acpi_map(g_boot.acpi_rsdp, 36);
    if (!rsdp || memcmp(rsdp, "RSD PTR ", 8) || !acpi_sum(rsdp, 20)) {
        return;
    }

    if (rsdp[15] >= 2 && *(const u32 *)(rsdp + 20) >= 36 && acpi_sum(rsdp, 36)) {
        s_acpi_root = acpi_table(*(const u64 *)(rsdp + 24), "XSDT");
        if (s_acpi_root) {
            s_acpi_x = 1;
            return;
        }
    }

    s_acpi_root = acpi_table(*(const u32 *)(rsdp + 16), "RSDT");
    s_acpi_x = 0;
}

const u8 *acpi_find(const char *sig)
{
    acpi_init_root();

    if (!s_acpi_root) {
        return NULL;
    }

    u32 len = *(const u32 *)(s_acpi_root + 4), esz = s_acpi_x ? 8 : 4;
    for (u32 off = 36; off + esz <= len; off += esz) {
        u64 a = s_acpi_x ? *(const u64 *)(s_acpi_root + off) : *(const u32 *)(s_acpi_root + off);

        const u8 *t = acpi_table(a, sig);
        if (t) {
            return t;
        }
    }
    return NULL;
}

static int aml_read_int(const u8 *p, u32 *pos, u32 end, u16 *out)
{
    if (*pos >= end) {
        return 0;
    }

    u8 op = p[*pos];
    if (op == 0x00) {
        *out = 0;
        (*pos)++;
        return 1;
    }

    if (op == 0x01) {
        *out = 1;
        (*pos)++;
        return 1;
    }

    if (op == 0x0A && *pos + 2 <= end) {
        *out = p[*pos + 1];
        *pos += 2;
        return 1;
    }

    if (op == 0x0B && *pos + 3 <= end) {
        *out = (u16)(p[*pos + 1] | (p[*pos + 2] << 8));
        *pos += 3;
        return 1;
    }

    if (op == 0x0C && *pos + 5 <= end) {
        *out = (u16)(p[*pos + 1] | (p[*pos + 2] << 8));
        *pos += 5;
        return 1;
    }

    return 0;
}

static int acpi_find_s5(const u8 *dsdt, u16 *typa_out, u16 *typb_out)
{
    if (!dsdt) {
        return 0;
    }

    u32 len = *(const u32 *)(dsdt + 4);
    for (u32 i = 36; i + 8 < len; i++) {
        if (dsdt[i] != '_' || dsdt[i + 1] != 'S' || dsdt[i + 2] != '5' || dsdt[i + 3] != '_') {
            continue;
        }

        /* Must be preceded by NameOp (0x08) or NameOp + root/parent prefix (\ or ^). */
        int ok_pre = (i >= 1 && dsdt[i - 1] == 0x08) ||
                     (i >= 2 && (dsdt[i - 1] == '\\' || dsdt[i - 1] == '^') && dsdt[i - 2] == 0x08);
        if (!ok_pre) {
            continue;
        }

        u32 p = i + 4;
        if (p >= len || dsdt[p] != 0x12) {
            continue; /* PackageOp */
        }

        p++;

        if (p >= len) {
            continue;
        }

        u32 pkg_hdr = 1u + ((dsdt[p] >> 6) & 3u); /* PkgLength bytes */
        p += pkg_hdr + 1u;                        /* + NumElements */

        u16 a = 0, b = 0;
        if (!aml_read_int(dsdt, &p, len, &a)) {
            continue;
        }

        if (!aml_read_int(dsdt, &p, len, &b)) {
            b = a;
        }

        *typa_out = (u16)(a & 7u);
        *typb_out = (u16)(b & 7u);
        return 1;
    }
    return 0;
}

NORETURN void acpi_shutdown(void)
{
    const u8 *fadt = acpi_find("FACP");
    if (fadt) {
        u32 flen = *(const u32 *)(fadt + 4);
        u32 smi_cmd = flen >= 52 ? *(const u32 *)(fadt + 48) : 0;
        u8 acpi_en = flen >= 53 ? fadt[52] : 0;
        u32 pm1a = flen >= 68 ? *(const u32 *)(fadt + 64) : 0;
        u32 pm1b = flen >= 72 ? *(const u32 *)(fadt + 68) : 0;

        if (!pm1a && flen >= 184 && fadt[172] == 1) {
            pm1a = (u32)(*(const u64 *)(fadt + 176));
        }

        if (!pm1b && flen >= 196 && fadt[184] == 1) {
            pm1b = (u32)(*(const u64 *)(fadt + 188));
        }

        u64 dsdt_pa = 0;

        if (flen >= 148) {
            dsdt_pa = *(const u64 *)(fadt + 140);
        }

        if (!dsdt_pa && flen >= 44) {
            dsdt_pa = *(const u32 *)(fadt + 40);
        }

        const u8 *dsdt = dsdt_pa ? acpi_table(dsdt_pa, "DSDT") : NULL;

        u16 typa = 7, typb = 7;
        int have_s5 = acpi_find_s5(dsdt, &typa, &typb);

        if (pm1a && smi_cmd && acpi_en && !(__inword((u16)pm1a) & 1u)) {
            __outbyte((u16)smi_cmd, acpi_en);
            for (int t = 0; t < 300; t++) {
                if (__inword((u16)pm1a) & 1u) {
                    break;
                }

                udelay(1000);
            }
        }

        if (pm1a) {
            __outword((u16)pm1a, (u16)((typa << 10) | (1u << 13)));

            if (pm1b) {
                __outword((u16)pm1b, (u16)((typb << 10) | (1u << 13)));
            }

            udelay(50000);

            if (!have_s5) {
                /* Fallback SLP_TYP values (5 = QEMU/ICH9, 7 = Intel PCH). */
                __outword((u16)pm1a, (u16)((5u << 10) | (1u << 13)));

                if (pm1b) {
                    __outword((u16)pm1b, (u16)((5u << 10) | (1u << 13)));
                }

                udelay(50000);
            }
        }
    }

    __outword(0x604, 0x2000);  /* QEMU Q35 / PIIX4 poweroff */
    __outword(0xB004, 0x2000); /* legacy Bochs / QEMU */
    _disable();
    for (;;) {
        __halt();
    }
}

/* Reset the machine. Tried in this order: the ACPI reset register (what the
   firmware says works on this board), the chipset reset port 0xCF9, the 8042
   reset line, a triple fault. The 8042 comes late: on a board without one,
   port 0x64 belongs to the firmware's USB keyboard emulation, which no longer
   owns the USB controllers and can hang the machine in its SMI handler. */
NORETURN void acpi_reboot(void)
{
    static const u8 no_idt[10];
    const u8 *fadt = acpi_find("FACP");
    u32 flen = fadt ? *(const u32 *)(fadt + 4) : 0;
    u8 space = 0xFF, val = 0;
    u64 addr = 0;
    volatile u8 *mem = NULL;

    if (flen >= 129 && (*(const u32 *)(fadt + 112) & (1u << 10))) { /* RESET_REG_SUP */
        space = fadt[116];
        addr = *(const u64 *)(fadt + 120);
        val = fadt[128];

        if (space == 0 && addr) {
            u8 *page = (u8 *)mmio_map(addr & ~(u64)(PAGE_SIZE - 1), PAGE_SIZE);
            if (page) {
                mem = page + (addr & (PAGE_SIZE - 1));
            }
        }
    }

    _disable();
    gpudev_panic_restore_gop();

    if (space == 1 && addr && addr <= 0xFFFF) {
        __outbyte((u16)addr, val);
        udelay(50000);
    } else if (mem) {
        *mem = val;
        udelay(50000);
    }

    __outbyte(0xCF9, 0x02); /* chipset: select a hard reset, then trigger it */
    udelay(1000);
    __outbyte(0xCF9, 0x06);
    udelay(50000);
    __outbyte(0xCF9, 0x0E); /* the same with a power cycle */
    udelay(50000);
    /* Wait for 8042 input buffer empty (bit 1 clear), draining any output byte (bit 0). */
    for (int k = 0; k < 100000; k++) {
        u8 st = __inbyte(KBD_STATUS);
        if (st == 0xFF) {
            break; /* no 8042 controller present */
        }

        if (st & ST_OUT_FULL) {
            (void)__inbyte(KBD_DATA);
        }

        if (!(st & ST_IN_FULL)) {
            break;
        }
    }
    __outbyte(KBD_STATUS, 0xFE); /* pulse the CPU reset line via the 8042 */
    udelay(50000);
    __lidt((void *)no_idt); /* no handler for anything: the breakpoint ends in a triple fault */
    __debugbreak();
    for (;;) {
        __halt();
    }
}

/* APIC ids of the enabled processors: entries of type 0 (local APIC) and
   9 (x2APIC). Returns how many, 0 if the table is missing or odd. */
static int madt_cpus(u32 *ids, int max)
{
    const u8 *t = acpi_find("APIC");
    if (!t) {
        return 0;
    }

    u32 len = *(const u32 *)(t + 4), off = 44;
    int n = 0;
    while (off + 2 <= len) {
        const u8 *e = t + off;
        u32 id, el = e[1], on;

        if (el < 2 || off + el > len) {
            return 0;
        }

        if (e[0] == 0 && el >= 8) {
            id = e[3];
            on = *(const u32 *)(e + 4) & 1;
        } else if (e[0] == 9 && el >= 16) {
            id = *(const u32 *)(e + 4);
            on = *(const u32 *)(e + 8) & 1;
        } else {
            on = 0;
            id = 0;
        }

        off += el;

        if (!on) {
            continue;
        }

        int dup = 0;
        for (int i = 0; i < n; i++) {
            dup |= ids[i] == id;
        }

        if (!dup && n < max) {
            ids[n++] = id;
        }
    }
    return n;
}

/* --------------------------------------------------------- trampoline
   Hand-assembled (ml64 cannot emit 16/32-bit code). B = its physical base,
   page aligned below 1 MB; the AP starts in real mode at CS:IP = (B>>4):0. */
#define T_PM32 0x1D /* offset of the 32-bit code */
#define T_GDT  0x60 /* temporary GDT: null, code32, data32, code64 */
#define T_GDTR 0x80 /* limit (2 bytes), base (4 bytes) */
#define T_CR3  0x88
static const u8 k_tramp[0x58] = {
    /* 16-bit real mode */
    0xFA,                               /* 00 cli                                  */
    0x8C, 0xC8,                         /* 01 mov ax, cs                           */
    0x8E, 0xD8,                         /* 03 mov ds, ax                           */
    0x66, 0x0F, 0x01, 0x16, T_GDTR, 0,  /* 05 o32 lgdt [T_GDTR] (32-bit base)      */
    0x0F, 0x20, 0xC0,                   /* 0B mov eax, cr0                         */
    0x66, 0x83, 0xC8, 0x01,             /* 0E or eax, 1 (PE)                       */
    0x0F, 0x22, 0xC0,                   /* 12 mov cr0, eax                         */
    0x66, 0xEA, 0, 0, 0, 0, 0x08, 0x00, /* 15 jmp dword 08h:B+T_PM32 (patched)     */
    /* 32-bit protected mode, flat segments */
    0x66, 0xB8, 0x10, 0x00,       /* 1D mov ax, 10h                          */
    0x8E, 0xD8,                   /* 21 mov ds, ax                           */
    0x8E, 0xC0,                   /* 23 mov es, ax                           */
    0x8E, 0xD0,                   /* 25 mov ss, ax                           */
    0x0F, 0x20, 0xE0,             /* 27 mov eax, cr4                         */
    0x83, 0xC8, 0x20,             /* 2A or eax, 20h (PAE)                    */
    0x0F, 0x22, 0xE0,             /* 2D mov cr4, eax                         */
    0xA1, 0, 0, 0, 0,             /* 30 mov eax, [B+T_CR3] (patched)         */
    0x0F, 0x22, 0xD8,             /* 35 mov cr3, eax                         */
    0xB9, 0x80, 0x00, 0x00, 0xC0, /* 38 mov ecx, C0000080h (EFER)            */
    0x0F, 0x32,                   /* 3D rdmsr                                */
    0x0D, 0x00, 0x01, 0x00, 0x00, /* 3F or eax, 100h (LME) | 800h (NXE, patched) */
    0x0F, 0x30,                   /* 44 wrmsr                                */
    0x0F, 0x20, 0xC0,             /* 46 mov eax, cr0                         */
    0x0D, 0x01, 0x00, 0x00, 0x80, /* 49 or eax, 80000001h (PG | PE)          */
    0x0F, 0x22, 0xC0,             /* 4E mov cr0, eax: compatibility mode     */
    0xEA, 0, 0, 0, 0, 0x18, 0x00, /* 51 jmp 18h:ap_entry64 (patched; < 4 GB) */
};
static const u64 k_tramp_gdt[4] = {
    0, 0x00CF9A000000FFFFull, /* 08 code32 */
    0x00CF92000000FFFFull,    /* 10 data32 */
    0x00AF9A000000FFFFull,    /* 18 code64 */
};

/* A page below 1 MB that the memory map calls conventional memory. */
static u64 tramp_page(void)
{
    u64 best = 0;
    for (u64 off = 0; off + sizeof(EfiMemDesc) <= g_boot.mmap_size; off += g_boot.mmap_desc_size) {
        const EfiMemDesc *d = (const EfiMemDesc *)(g_boot.mmap + off);
        u64 lo = (d->phys_start + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1),
            hi = d->phys_start + d->num_pages * PAGE_SIZE;

        if (d->type != EfiConventionalMemory) {
            continue;
        }

        if (lo < 0x1000) {
            lo = 0x1000;
        }

        if (hi > 0x9F000) {
            hi = 0x9F000;
        }

        if (lo + PAGE_SIZE > hi) {
            continue;
        }

        if (lo <= TRAMP_PREF && TRAMP_PREF + PAGE_SIZE <= hi) {
            return TRAMP_PREF;
        }

        if (!best) {
            best = lo;
        }
    }
    return best;
}

static void put32(u8 *p, u64 v) { *(u32 *)p = (u32)v; }

static Cpu *volatile s_ap;     /* the AP being started */
static volatile u64 s_bsp_tsc; /* BSP TSC sync handshake */
static volatile u64 s_ap_tsc;  /* AP TSC reply */
static volatile i64 s_tsc_fix; /* cycles the AP takes off its TSC (request 2) */
static volatile int
    s_tsc_sync; /* 1: BSP requests sample, 2: BSP requests a correction, 0: AP replied, -1: done */
static int s_inv_tsc;    /* CPUID.80000007H:EDX[8] Invariant TSC */
static int s_tsc_adjust; /* CPUID.07H:EBX[1] IA32_TSC_ADJUST */

#define MSR_IA32_TSC_ADJUST 0x3B
#define TSC_CLOSE           100000 /* cycles: below this the TSCs count as equal */

/* First C code of an AP, on its idle thread's stack, IF=0, GS not yet set. */
void ap_main(void)
{
    Cpu *c = s_ap;
    cpu_init_ap(c);
    c->thread = c->idle;
    c->last_tick = g_ticks;
    c->tsc_off = 0;
    c->online = 1; /* before the lock: the boot CPU waits for this holding it */
    while (s_tsc_sync >= 0) {
        if (s_tsc_sync == 1) {
            s_ap_tsc = __rdtsc();
            _ReadWriteBarrier();
            s_tsc_sync = 0;
        } else if (s_tsc_sync == 2) {
            __writemsr(MSR_IA32_TSC_ADJUST, __readmsr(MSR_IA32_TSC_ADJUST) - (u64)s_tsc_fix);
            _ReadWriteBarrier();
            s_tsc_sync = 0;
        }

        _mm_pause();
    }
    s_tsc_sync = -2;
    bkl_lock();
    for (;;) { /* the idle loop, as on the boot CPU (kmain) */
        sched_yield();
        cpu_idle();
    }
}

/* The TSC of the AP being started minus the boot CPU's. The sample with the
   shortest round trip counts, so that a preempted emulator thread cannot
   poison the result. */
static i64 ap_tsc_offset(int samples)
{
    u64 best_rtt = ~0ull;
    i64 best_off = 0;
    for (int k = 0; k < samples; k++) {
        u64 t0 = __rdtsc();
        s_bsp_tsc = t0;
        _ReadWriteBarrier();
        s_tsc_sync = 1;
        while (s_tsc_sync == 1) {
            _mm_pause();
        }
        u64 t1 = __rdtsc();

        u64 rtt = t1 >= t0 ? t1 - t0 : ~0ull;
        if (rtt < best_rtt) {
            best_rtt = rtt;
            best_off = (i64)s_ap_tsc - (i64)(t0 + rtt / 2);
        }
    }
    return best_off;
}

/* Populate Cpu.sibling from CPUID leaf 0x0B (Extended Topology Enumeration)
   when the CPU reports more than one logical processor per core (SMT). */
static void smp_detect_smt(void)
{
    int r[4];
    __cpuid(r, 0);

    if (r[0] < 0x0B) {
        return;
    }

    __cpuidex(r, 0x0B, 0);

    if (((r[2] >> 8) & 0xFF) != 1) { /* level type 1 = SMT */
        return;
    }

    int smt_shift = r[0] & 0x1F;

    int smt_width = r[1] & 0xFFFF;
    if (smt_shift <= 0 || smt_width <= 1) {
        return;
    }

    for (int i = 0; i < g_ncpus; i++) {
        u32 core_i = g_cpus[i].apic_id >> smt_shift;
        for (int j = 0; j < g_ncpus; j++) {
            if (i != j && (g_cpus[j].apic_id >> smt_shift) == core_i) {
                g_cpus[i].sibling = j + 1;
                break;
            }
        }
    }
}

void smp_init(void)
{
    u32 ids[MAX_CPUS], me;
    int r[4], n = lapic_ok() ? madt_cpus(ids, MAX_CPUS) : 0;
    int tsc_fixed = 0;
    i64 tsc_was = 0, tsc_left = 0;

    u64 b = n > 1 ? tramp_page() : 0;
    if (n > 1 && !b) {
        kprintf("smp: no page below 1 MB for the trampoline\n");
    }

    if (n <= 1 || !b) {
        kprintf("smp: 1 CPU\n");
        return;
    }

    u8 *t = (u8 *)b;
    memset(t, 0, PAGE_SIZE);
    memcpy(t, k_tramp, sizeof k_tramp);
    memcpy(t + T_GDT, k_tramp_gdt, sizeof k_tramp_gdt);
    *(u16 *)(t + T_GDTR) = sizeof k_tramp_gdt - 1;
    put32(t + T_GDTR + 2, b + T_GDT);
    put32(t + 0x17, b + T_PM32);
    put32(t + 0x31, b + T_CR3);
    put32(t + T_CR3, (u64)as_kernel());
    __cpuid(r, 0x80000000);

    if ((u32)r[0] >= 0x80000007u) {
        __cpuid(r, 0x80000007);
        s_inv_tsc = (r[3] >> 8) & 1;
    }

    __cpuid(r, 0);

    if (r[0] >= 7) {
        __cpuidex(r, 7, 0);
        s_tsc_adjust = (r[1] >> 1) & 1;
    }

    __cpuid(r, 0x80000001);

    if (r[3] & (1 << 20)) {
        t[0x41] |= (u8)(EFER_NXE >> 8); /* EFER.NXE: the kernel tables use NX */
    }

    put32(t + 0x52, (u64)ap_entry64);
    mm_set_kernel_exec(b, 1);
    lapic_timer_calibrate();

    me = lapic_id();
    for (int i = 0; i < n && g_ncpus < MAX_CPUS; i++) {
        if (ids[i] == me) {
            continue;
        }

        Cpu *c = &g_cpus[g_ncpus];
        if (!c->idle && ((c->idle = sched_new_idle(g_ncpus)) == NULL || !cpu_ist_init(c))) {
            kprintf("smp: out of memory\n");
            break;
        }

        c->index = (u32)g_ncpus;
        c->apic_id = ids[i];
        g_ap_rsp = c->idle->ktop;
        s_ap = c;
        s_tsc_sync = 0;
        lapic_ipi(ids[i], ICR_INIT);
        udelay(10000);
        for (int k = 0; k < 2 && !c->online; k++) {
            lapic_ipi(ids[i], ICR_SIPI | (u32)(b >> 12));
            udelay(200);
        }
        for (int ms = 0; ms < 3000 && !c->online; ms++) { /* generous: this may be an emulator */
            udelay(1000);
        }

        if (!c->online) {
            kprintf("smp: the CPU with APIC id %u does not answer\n", ids[i]);
            lapic_ipi(ids[i], ICR_INIT); /* park it: it must not run on later */
            udelay(10000);
            continue; /* its slot is reused for the next one */
        }

        /* Firmware may leave the TSCs of the CPUs apart (a different
           IA32_TSC_ADJUST per CPU). Programs turn RDTSC into time without a
           system call (the time page, win32_time.c), so the AP's TSC is moved onto
           the boot CPU's where the CPU allows it; what is left over after
           that is taken off in time_us() and switches the time page's RDTSC
           path off (cpu_tsc_synced). */
        i64 off = ap_tsc_offset(7), was = off;
        if (s_tsc_adjust && s_inv_tsc && (off <= -TSC_CLOSE || off >= TSC_CLOSE)) {
            s_tsc_fix = off;
            _ReadWriteBarrier();
            s_tsc_sync = 2;
            while (s_tsc_sync == 2) {
                _mm_pause();
            }
            off = ap_tsc_offset(32);
            tsc_fixed++;
        }

        c->tsc_off = (s_inv_tsc && off > -TSC_CLOSE && off < TSC_CLOSE) ? 0 : off;

        if (was < 0) {
            was = -was;
        }

        if (was > tsc_was) {
            tsc_was = was;
        }

        if (off < 0) {
            off = -off;
        }

        if (off > tsc_left) {
            tsc_left = off;
        }

        _ReadWriteBarrier();
        s_tsc_sync = -1;
        while (s_tsc_sync == -1) {
            _mm_pause();
        }
        g_ncpus++;
    }
    mm_set_kernel_exec(b, 0);
    smp_detect_smt();
    kprintf("smp: %d CPUs\n", g_ncpus);

    if (g_ncpus > 1) {
        kprintf("smp: TSC offsets to the boot CPU up to %lld cycles, %d CPU(s) corrected "
                "(IA32_TSC_ADJUST), %lld cycles left\n",
                tsc_was, tsc_fixed, tsc_left);
    }
}
