/* perf.c -- where the time goes: the shell command "perf".
 *
 *     perf [seconds]     measure for that long (10 s if not given, Ctrl+C ends it), then print
 *     perf start         measure until "perf stop"
 *     perf stop          end the measurement and print
 *
 * Measured, from the first to the last moment of the measurement:
 *   - each CPU: time idle, under the kernel lock, waiting for the kernel lock, the rest
 *     (ring 3 and the few kernel paths without the lock)
 *   - the kernel lock: how often taken, how often with waiting, the longest hold and what held it
 *   - each system call: number of calls, time in the kernel, time blocked, the longest call
 *   - how long a woken thread waited for a CPU, how late timeouts fired
 *   - page faults, waits for kernel mutexes (the file system has one), interrupts
 *   - where programs compute: the address in ring 3 at every timer tick, by program, DLL and thread
 *
 * The other files call the hooks below only while g_perf_on is set, so the cost without a
 * measurement is one test of that variable (docs/RULES.md 5.3). The numbers of a CPU are written
 * by that CPU only; everything else here runs under the kernel lock. A system call that has not
 * returned when the measurement ends is not counted.
 */
#include "kernel.h"
#include "pe.h"
#include "../gui/gui.h"
#include "../fs/disk.h"

#define PERF_SYS    2048     /* system call numbers counted */
#define PERF_IRQ    0x10000u /* tag: an interrupt, + its vector */
#define TOP_KERNEL  24
#define TOP_BLOCKED 10

volatile int g_perf_on;
static u32 s_gen;      /* number of the measurement */
static u64 s_t0, s_t1; /* its start and end (perf_now) */
static u64 s_hz;       /* TSC ticks per second */

typedef struct __declspec(align(64)) PerfCpu {
    u32 gen; /* differs from s_gen: the numbers are of an older measurement */
    u32 tag; /* what runs under the lock: system call number + 1, PERF_IRQ + vector, 0 = other */
    u64 lock_t0;   /* TSC of this CPU when it got the lock, 0 = not known */
    u64 idle_t0;   /* perf_now() when it went idle, 0 = it is not idle */
    u64 idle_base; /* hold + wait at that moment */
    u64 run_t0;    /* perf_now() when its thread got it, 0 = before the measurement */
    u64 hold, wait, idle;
    u64 hold_kind[3]; /* system calls, interrupts, other (kernel threads, scheduler) */
    u64 hold_max, wait_max;
    u32 hold_max_tag;
    char hold_max_name[16];
    u32 locks, waits, hold_1ms, hold_10ms, switches;
} PerfCpu;
static PerfCpu s_cpu[MAX_CPUS];

typedef struct PerfSys {
    u64 own, blocked, max;
    u32 n;
} PerfSys;
static PerfSys s_sys[PERF_SYS];
static u8 s_mark[PERF_SYS];
static u64 s_sys_other; /* calls with a number outside the table */

static u32 s_ran[5], s_late[5], s_irq[256];
static u64 s_ran_n, s_ran_sum, s_ran_max, s_late_max, s_gap_n, s_gap_max;
static char s_ran_max_name[MAX_NAME];
static u64 s_km_n, s_km_sum, s_km_max, s_pf_n, s_pf_sum, s_pf_max;
static struct {
    u64 n, bytes, sum, max;
} s_disk[3]; /* reads, writes, flushes */
static struct KThr {
    char name[16];
    u64 cpu;
} s_kthr[24]; /* CPU time of kernel threads, by name */
static int s_nkthr;

u64 perf_now(void) { return (u64)((i64)__rdtsc() - this_cpu()->tsc_off); }

static PerfCpu *mine(void)
{
    PerfCpu *p = &s_cpu[this_cpu()->index];
    if (p->gen != s_gen) {
        memset(p, 0, sizeof *p);
        p->gen = s_gen;
    }

    return p;
}

static void max_name(char *dst, usize cap)
{
    const Process *p = g_proc;
    kstrlcpy(dst, p ? p->name : g_thread->name, cap);
}

/* ------------------------------------------------------------ kernel lock, idle (cpu.c) */

void perf_lock_waited(u64 tsc)
{
    PerfCpu *p = mine();
    p->wait += tsc;
    p->waits++;

    if (tsc > p->wait_max) {
        p->wait_max = tsc;
    }
}

void perf_locked(void)
{
    PerfCpu *p = mine();
    p->lock_t0 = __rdtsc();
    p->locks++;
}

void perf_unlock(void)
{
    PerfCpu *p = mine();
    if (p->lock_t0) {
        u64 d = __rdtsc() - p->lock_t0, ms = s_hz / 1000;
        p->lock_t0 = 0;
        p->hold += d;
        p->hold_kind[!p->tag ? 2 : p->tag >= PERF_IRQ ? 1 : 0] += d;

        if (d > ms) {
            p->hold_1ms++;
        }

        if (d > 10 * ms) {
            p->hold_10ms++;
        }

        if (d > p->hold_max) {
            p->hold_max = d;
            p->hold_max_tag = p->tag;
            max_name(p->hold_max_name, sizeof p->hold_max_name);
        }
    }

    p->tag = 0;
}

void perf_idle_enter(void)
{
    PerfCpu *p = mine();
    p->idle_base = p->hold + p->wait;
    p->idle_t0 = perf_now();
}

void perf_idle_leave(void)
{
    PerfCpu *p = &s_cpu[this_cpu()->index];

    u64 now = perf_now(), d, busy;
    if (p->gen != s_gen) { /* idle since before the measurement began */
        p = mine();
        p->idle = now > s_t0 ? now - s_t0 : 0;
        return;
    }

    if (!p->idle_t0) {
        return;
    }

    d = now - p->idle_t0;
    busy = p->hold + p->wait - p->idle_base; /* interrupts it handled meanwhile */
    p->idle_t0 = 0;
    p->idle += d > busy ? d - busy : 0;
}

/* ------------------------------------------------------------ system calls (win32_table.c, proc.c)
 */

static Process *row(Process *p)
{
    if (p->perf_gen != s_gen) {
        p->perf_gen = s_gen;
        p->perf_calls = 0;
        p->perf_own = p->perf_blocked = p->perf_cpu = 0;
    }

    return p;
}

void perf_sys_enter(PerfCall *c, Thread *t, u64 nr)
{
    c->gen = s_gen;
    c->prev = t->perf_nr;
    c->blocked = t->perf_blocked;
    c->out = t->perf_out;
    t->perf_nr = (u32)nr + 1;
    mine()->tag = t->perf_nr;
    c->t0 = perf_now();
}

void perf_sys_leave(PerfCall *c, Thread *t, u64 nr)
{
    u64 all = perf_now() - c->t0, away = (t->perf_blocked - c->blocked) + (t->perf_out - c->out);
    u64 own = all > away ? all - away : 0, blocked = t->perf_blocked - c->blocked;
    Process *p = t->proc;
    t->perf_nr = c->prev;

    if (c->gen != s_gen) {
        return;
    }

    if (nr < PERF_SYS) {
        PerfSys *s = &s_sys[nr];
        s->n++;
        s->own += own;
        s->blocked += blocked;

        if (own > s->max) {
            s->max = own;
        }
    } else {
        s_sys_other++;
    }

    if (p) {
        row(p)->perf_calls++;
        p->perf_own += own;
        p->perf_blocked += blocked;
    }
}

/* The thread runs in the kernel again (after a thread switch or a callback to ring 3). */
void perf_resumed(Thread *t, int switched)
{
    PerfCpu *p = mine();
    p->tag = t->perf_nr;
    p->switches += (u32)switched;
}

/* ------------------------------------------------------------ scheduler (sched.c) */

static int bucket(u64 v, u64 unit)
{
    return v < unit ? 0 : v < 10 * unit ? 1 : v < 100 * unit ? 2 : v < 1000 * unit ? 3 : 4;
}

/* t had a CPU for tsc ticks. */
static void ran_for(Thread *t, u64 tsc)
{
    if (t->proc) {
        row(t->proc)->perf_cpu += tsc;
        return;
    }

    for (int i = 0; i < s_nkthr; i++) {
        if (!kstrcmp(s_kthr[i].name, t->name)) {
            s_kthr[i].cpu += tsc;
            return;
        }
    }

    if (s_nkthr < (int)(sizeof s_kthr / sizeof s_kthr[0])) {
        kstrlcpy(s_kthr[s_nkthr].name, t->name, sizeof s_kthr[0].name);
        s_kthr[s_nkthr++].cpu = tsc;
    }
}

void perf_switch(Thread *o)
{
    PerfCpu *p = mine();

    u64 now = perf_now(), from = p->run_t0 ? p->run_t0 : s_t0;
    if (o != this_cpu()->idle && now > from) {
        ran_for(o, now - from);
    }

    p->run_t0 = now;
}

/* t was made runnable at t->perf_ready and gets a CPU now. */
void perf_ran(Thread *t)
{
    u64 now = perf_now(), d = now > t->perf_ready ? now - t->perf_ready : 0;
    s_ran[bucket(d, s_hz / 10000)]++; /* under 0.1 ms, 1 ms, 10 ms, 100 ms, longer */
    s_ran_n++;
    s_ran_sum += d;

    if (d > s_ran_max) {
        s_ran_max = d;
        kstrlcpy(s_ran_max_name, t->proc ? t->proc->name : t->name, sizeof s_ran_max_name);
    }
}

/* A timeout fired `late` ticks after its time. */
void perf_timer(u64 late)
{
    s_late[late == 0 ? 0 : late == 1 ? 1 : late < 10 ? 2 : late < 100 ? 3 : 4]++;

    if (late > s_late_max) {
        s_late_max = late;
    }
}

/* The clock went on by more than one tick between two ticks of CPU 0. */
void perf_tick_gap(u64 ticks)
{
    s_gap_n++;

    if (ticks > s_gap_max) {
        s_gap_max = ticks;
    }
}

void perf_kmutex(u64 tsc)
{
    s_km_n++;
    s_km_sum += tsc;

    if (tsc > s_km_max) {
        s_km_max = tsc;
    }
}

void perf_fault(u64 tsc)
{
    s_pf_n++;
    s_pf_sum += tsc;

    if (tsc > s_pf_max) {
        s_pf_max = tsc;
    }
}

void perf_disk(int what, u64 bytes, u64 tsc)
{
    s_disk[what].n++;
    s_disk[what].bytes += bytes;
    s_disk[what].sum += tsc;

    if (tsc > s_disk[what].max) {
        s_disk[what].max = tsc;
    }
}

void perf_irq(u32 vector)
{
    s_irq[vector & 255]++;
    mine()->tag = PERF_IRQ + (vector & 255);
}

/* ------------------------------------------------------------ samples of ring 3 (cpu.c: the timer
 * tick) */

/* Every CPU's timer tick that interrupts ring 3 notes the address the program was at. A tick comes
   every millisecond, so the number of samples of a thread is the milliseconds it computed outside
   the kernel. Called without the kernel lock; a CPU writes only its own buffer. */
#define SMP_MAX   262144u /* samples kept per CPU: 262 s of a CPU that only runs programs */
#define SMP_PAGES ((SMP_MAX * sizeof(Sample) + PAGE_SIZE - 1) / PAGE_SIZE)
#define M_NONE    MAX_MODULES       /* in no module: generated code */
#define M_STUB    (MAX_MODULES + 1) /* the system call stubs */
#define M_COUNT   (MAX_MODULES + 2)
#define PLACES    8192
#define THREADS   1024

typedef struct Sample {
    u64 rip;
    u32 tid, pid;
} Sample;
static Sample *volatile s_smp[MAX_CPUS];
static volatile u32 s_nsmp[MAX_CPUS];
static u32 s_smp_lost[MAX_CPUS];
static u32 s_pmod[MAX_PROCS][M_COUNT]; /* samples per program and module */
static struct Place {
    u64 key;
    u32 n;
} s_place[PLACES]; /* key: program << 56 | module << 48 | offset / 64, + 1 */
static struct ThrRow {
    u32 tid, n;
    int pi;
} s_thr[THREADS];
static u64 s_place_over, s_thr_over;
#define S_DONE 0xFFFFFFFFu /* Sample.pid: counted when its program ended */
#define ENDED  16
static struct Ended {
    char name[MAX_NAME];
    u32 pid, total, n[4];
    char mod[4][MAX_NAME];
} s_ended[ENDED];
static u32 s_nended, s_ended_more;
static u64 s_fl_n, s_fl_full, s_fl_ipi; /* changes of mappings that flush the TLB */
static u64 us(u64 tsc);

void perf_sample(u64 rip)
{
    Cpu *c = this_cpu();
    Sample *b = s_smp[c->index];
    u32 n = s_nsmp[c->index];

    if (!b) {
        return;
    }

    if (n >= SMP_MAX) {
        s_smp_lost[c->index]++;
        return;
    }

    b[n].rip = rip;
    b[n].tid = c->thread->tid;
    b[n].pid = c->proc ? c->proc->pid : 0;
    s_nsmp[c->index] = n + 1;
}

static int proc_of(u32 pid)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i] && g_procs[i]->pid == pid) {
            return i;
        }
    }
    return -1;
}

/* Module of the program that holds rip, M_STUB or M_NONE; *off = offset in it (the address for
 * M_NONE). */
static int module_of(const Process *p, u64 rip, u64 *off)
{
    static int last;
    *off = rip;

    if (rip >= THUNK_BASE && rip < THUNK_END) {
        return M_STUB;
    }

    if ((u32)last < p->nmods && rip - p->mods[last].base < p->mods[last].size) {
        *off = rip - p->mods[last].base;
        return last;
    }

    for (u32 i = 0; i < p->nmods; i++) {
        if (rip - p->mods[i].base < p->mods[i].size) {
            *off = rip - p->mods[i].base;
            return last = (int)i;
        }
    }
    return M_NONE;
}

static const char *module_name(const Process *p, int m)
{
    return m == M_NONE ? "generated code" : m == M_STUB ? "system call stubs" : p->mods[m].name;
}

static void count_place(int pi, int m, u64 off)
{
    u64 key = ((u64)pi << 56 | (u64)m << 48 |
               ((m == M_NONE ? off >> 12 : off >> 6) & 0xFFFFFFFFFFFFull)) +
              1;
    u32 h = (u32)((key * 0x9E3779B97F4A7C15ull) >> 51); /* 13 bits */
    for (u32 i = 0; i < 64; i++) {
        struct Place *e = &s_place[(h + i) & (PLACES - 1)];
        if (e->key == key || !e->key) {
            e->key = key;
            e->n++;
            return;
        }
    }
    s_place_over++;
}

static void count_thread(int pi, u32 tid)
{
    for (u32 i = 0; i < 64; i++) {
        struct ThrRow *e = &s_thr[(tid * 2654435761u + i) & (THREADS - 1)];
        if (e->tid == tid || !e->tid) {
            e->tid = tid;
            e->pi = pi;
            e->n++;
            return;
        }
    }
    s_thr_over++;
}

/* The share of a thread's samples per module: the three largest, into buf. */
static void thread_modules(const Process *p, u32 tid, u32 total, char *buf, usize cap)
{
    static u32 cnt[M_COUNT];
    int len = 0;
    u64 off;
    memset(cnt, 0, sizeof cnt);
    for (int c = 0; c < cpu_count(); c++) {
        for (u32 i = 0; s_smp[c] && i < s_nsmp[c]; i++) {
            if (s_smp[c][i].tid == tid) {
                cnt[module_of(p, s_smp[c][i].rip, &off)]++;
            }
        }
    }
    buf[0] = 0;
    for (int r = 0; r < 3; r++) {
        int best = -1;
        for (int m = 0; m < M_COUNT; m++) {
            if (cnt[m] && (best < 0 || cnt[m] > cnt[best])) {
                best = m;
            }
        }

        if (best < 0) {
            break;
        }

        len += ksnprintf(buf + len, cap - (usize)len, "%s%s %u%%", r ? ", " : "",
                         module_name(p, best), cnt[best] * 100 / total);
        cnt[best] = 0;
    }
}

/* A program ends (proc.c, before its Process is freed): its samples are counted per module now,
   while the list of its modules still exists. */
void perf_ended(const Process *p)
{
    static u32 cnt[M_COUNT];
    struct Ended *e;
    u32 total = 0;
    u64 off;

    if (!g_perf_on) {
        return;
    }

    memset(cnt, 0, sizeof cnt);
    for (int c = 0; c < cpu_count(); c++) {
        for (u32 i = 0; s_smp[c] && i < s_nsmp[c]; i++) {
            if (s_smp[c][i].pid == p->pid) {
                cnt[module_of(p, s_smp[c][i].rip, &off)]++;
                s_smp[c][i].pid = S_DONE;
                total++;
            }
        }
    }

    if (!total) {
        return;
    }

    if (s_nended == ENDED) {
        s_ended_more += total;
        return;
    }

    e = &s_ended[s_nended++];
    memset(e, 0, sizeof *e);
    ksnprintf(e->name, sizeof e->name, "%s", p->name);
    e->pid = p->pid;
    e->total = total;
    for (int r = 0; r < 4; r++) {
        int best = -1;
        for (int m = 0; m < M_COUNT; m++) {
            if (cnt[m] && (best < 0 || cnt[m] > cnt[best])) {
                best = m;
            }
        }

        if (best < 0) {
            break;
        }

        ksnprintf(e->mod[r], sizeof e->mod[r], "%s", module_name(p, best));
        e->n[r] = cnt[best];
        cnt[best] = 0;
    }
}

void perf_flush(int whole)
{
    s_fl_n++;
    s_fl_full += whole != 0;
}

void perf_flush_ipi(u32 cpus) { s_fl_ipi += cpus; }

static void samples_report(u64 win)
{
    u64 taken = 0, lost = 0, gone = 0, off, win_ms = us(win) / 1000;
    char mods[160];
    memset(s_pmod, 0, sizeof s_pmod);
    memset(s_place, 0, sizeof s_place);
    memset(s_thr, 0, sizeof s_thr);
    s_place_over = s_thr_over = 0;
    for (int c = 0; c < cpu_count(); c++) {
        lost += s_smp_lost[c];
        for (u32 i = 0; s_smp[c] && i < s_nsmp[c]; i++) {
            const Sample *s = &s_smp[c][i];
            int pi, m;
            taken++;

            if (s->pid == S_DONE) {
                continue;
            }

            pi = proc_of(s->pid);
            if (pi < 0) {
                gone++;
                continue;
            }

            m = module_of(g_procs[pi], s->rip, &off);
            s_pmod[pi][m]++;
            count_place(pi, m, off);
            count_thread(pi, s->tid);
        }
    }
    kprintf("Where programs compute (their address at every timer tick, 1 per ms and CPU): %llu "
            "samples",
            taken);

    if (lost) {
        kprintf(", %llu more did not fit", lost);
    }

    if (gone) {
        kprintf(", %llu of programs that ended before the measurement was running", gone);
    }

    kprintf("\n");
    for (u32 i = 0; i < s_nended; i++) {
        const struct Ended *e = &s_ended[i];
        kprintf("  %s (pid %u, ended): %u samples = ms computing outside the kernel; by DLL:",
                e->name, e->pid, e->total);
        for (int r = 0; r < 4 && e->n[r]; r++) {
            kprintf("%s %s %u (%u%%)", r ? "," : "", e->mod[r], e->n[r], e->n[r] * 100 / e->total);
        }
        kprintf("\n");
    }

    if (s_ended_more) {
        kprintf("  %u samples of further programs that ended\n", s_ended_more);
    }

    for (int pi = 0; pi < MAX_PROCS; pi++) {
        const Process *p = g_procs[pi];
        u32 total = 0;

        if (!p) {
            continue;
        }

        for (int m = 0; m < M_COUNT; m++) {
            total += s_pmod[pi][m];
        }

        if (!total) {
            continue;
        }

        kprintf("  %s (pid %u): %u samples = ms computing outside the kernel\n", p->name, p->pid,
                total);
        kprintf("    by DLL:");
        for (int r = 0; r < 8; r++) {
            int best = -1;
            for (int m = 0; m < M_COUNT; m++) {
                if (s_pmod[pi][m] && (best < 0 || s_pmod[pi][m] > s_pmod[pi][best])) {
                    best = m;
                }
            }

            if (best < 0) {
                break;
            }

            kprintf("%s %s %u (%u%%)", r ? "," : "", module_name(p, best), s_pmod[pi][best],
                    s_pmod[pi][best] * 100 / total);
            s_pmod[pi][best] = 0;
        }
        kprintf("\n");
        for (int r = 0; r < 6; r++) {
            struct ThrRow *best = NULL;
            for (int i = 0; i < THREADS; i++) {
                if (s_thr[i].tid && s_thr[i].pi == pi && s_thr[i].n &&
                    (!best || s_thr[i].n > best->n)) {
                    best = &s_thr[i];
                }
            }

            if (!best || (r && best->n * 100 < total)) {
                break;
            }

            thread_modules(p, best->tid, best->n, mods, sizeof mods);
            kprintf("    thread %u: %u ms, busy %llu%% of the time (%s)\n", best->tid, best->n,
                    win_ms ? (u64)best->n * 100 / win_ms : 0, mods);
            best->n = 0;
        }

        if (total < 200) {
            continue;
        }

        kprintf("    busiest places (DLL+offset, 64 bytes each; generated code: address, 4 KB "
                "each):\n");
        for (int r = 0; r < 24; r++) {
            struct Place *best = NULL;
            int m;
            for (int i = 0; i < PLACES; i++) {
                if (s_place[i].key && s_place[i].n && (int)((s_place[i].key - 1) >> 56) == pi &&
                    (!best || s_place[i].n > best->n)) {
                    best = &s_place[i];
                }
            }

            if (!best) {
                break;
            }

            m = (int)((best->key - 1) >> 48 & 0xFF);
            off = (best->key - 1) & 0xFFFFFFFFFFFFull;
            kprintf("%s%s+0x%llX %u%s", r % 3 ? "   " : "      ", module_name(p, m),
                    m == M_NONE ? off << 12 : off << 6, best->n, r % 3 == 2 ? "\n" : "");
            best->n = 0;
        }
        kprintf("\n");
    }

    if (s_place_over || s_thr_over) {
        kprintf(
            "  (%llu samples had no room in the table of places, %llu in the table of threads)\n",
            s_place_over, s_thr_over);
    }
}

/* ------------------------------------------------------------ the command */

static u64 us(u64 tsc) { return tsc / (s_hz / 1000000); }

/* "12.34" from microseconds, in milliseconds. */
static const char *ms(u64 tsc, char *buf, usize cap)
{
    u64 u = us(tsc);
    ksnprintf(buf, cap, "%llu.%02llu", u / 1000, u % 1000 / 10);
    return buf;
}

static const char *pct(u64 part, u64 all, char *buf, usize cap)
{
    u64 x = all ? part * 1000 / all : 0;
    if (x > 1000) {
        x = 1000;
    }

    ksnprintf(buf, cap, "%llu.%llu", x / 10, x % 10);
    return buf;
}

static const char *tag_name(u32 tag, char *buf, usize cap)
{
    if (!tag) {
        return "no system call";
    }

    if (tag >= PERF_IRQ) {
        ksnprintf(buf, cap, "interrupt %u", tag - PERF_IRQ);
        return buf;
    }

    return tag - 1 < g_nsyscalls ? g_syscalls[tag - 1].name : "?";
}

static void start(void)
{
    u64 unused;
    memset(s_sys, 0, sizeof s_sys);
    memset(s_ran, 0, sizeof s_ran);
    memset(s_late, 0, sizeof s_late);
    memset(s_irq, 0, sizeof s_irq);
    s_sys_other = s_ran_n = s_ran_sum = s_ran_max = s_late_max = s_gap_n = s_gap_max = 0;
    s_km_n = s_km_sum = s_km_max = s_pf_n = s_pf_sum = s_pf_max = 0;
    s_ran_max_name[0] = 0;
    memset(s_disk, 0, sizeof s_disk);
    s_nkthr = 0;
    wm_perf(1, &unused, &unused, &unused);
    for (int i = 0; i < cpu_count(); i++) {
        s_nsmp[i] = 0;
        s_smp_lost[i] = 0;

        if (!s_smp[i]) {
            s_smp[i] = pages_alloc(SMP_PAGES, 0);
        }

        if (!s_smp[i]) {
            kprintf("perf: no memory for the samples of CPU %d\n", i);
        }
    }
    s_nended = s_ended_more = 0;
    s_fl_n = s_fl_full = s_fl_ipi = 0;
    s_gen++;
    s_t0 = perf_now();
    g_perf_on = 1;
}

static void top(int by_blocked, int rows)
{
    char a[24], b[24], c[24];
    memset(s_mark, 0, sizeof s_mark);
    for (int r = 0; r < rows; r++) {
        int best = -1;
        for (int i = 0; i < PERF_SYS; i++) {
            u64 v = by_blocked ? s_sys[i].blocked : s_sys[i].own;
            if (s_mark[i] || !v) {
                continue;
            }

            if (best < 0 || v > (by_blocked ? s_sys[best].blocked : s_sys[best].own)) {
                best = i;
            }
        }

        if (best < 0) {
            break;
        }

        s_mark[best] = 1;
        kprintf("  %-32s %9u %11s %9s %11s\n",
                (u32)best < g_nsyscalls ? g_syscalls[best].name : "?", s_sys[best].n,
                ms(s_sys[best].own, a, sizeof a), ms(s_sys[best].max, b, sizeof b),
                ms(s_sys[best].blocked, c, sizeof c));
    }
}

static void report(void)
{
    char a[24], b[24], c[24], d[24], e[40];
    u64 win = s_t1 > s_t0 ? s_t1 - s_t0 : 1, t_idle = 0, t_hold = 0, t_wait = 0,
        kind[3] = {0, 0, 0};
    u64 locks = 0, waits = 0, h1 = 0, h10 = 0, sw = 0, calls = 0, own = 0, frames, frame_us,
        frame_max;
    int n = cpu_count(), hmax = -1, wmax = -1, first = 1;
    kprintf("perf: %s s measured, %d CPUs. Percent of the time:\n", ms(win / 1000, a, sizeof a), n);
    kprintf("  CPU     idle   kernel  waiting for the kernel lock   programs and the rest\n");
    for (int i = 0; i < n; i++) {
        PerfCpu *p = &s_cpu[i];
        u64 idle, hold, wait, rest;

        if (p->gen != s_gen) { /* it did nothing in the kernel: idle or in ring 3 all the time */
            idle = g_cpus[i].thread == g_cpus[i].idle ? win : 0;
            hold = wait = 0;
        } else {
            idle = p->idle;
            hold = p->hold;
            wait = p->wait;

            if (p->idle_t0 && s_t1 > p->idle_t0) {
                idle += s_t1 - p->idle_t0; /* still idle */
            }

            locks += p->locks;
            waits += p->waits;
            h1 += p->hold_1ms;
            h10 += p->hold_10ms;
            sw += p->switches;
            for (int k = 0; k < 3; k++) {
                kind[k] += p->hold_kind[k];
            }

            if (hmax < 0 || p->hold_max > s_cpu[hmax].hold_max) {
                hmax = i;
            }

            if (wmax < 0 || p->wait_max > s_cpu[wmax].wait_max) {
                wmax = i;
            }
        }

        if (g_cpus[i].thread != g_cpus[i].idle) { /* the thread it runs now */
            u64 from = p->gen == s_gen && p->run_t0 ? p->run_t0 : s_t0;
            if (s_t1 > from) {
                ran_for(g_cpus[i].thread, s_t1 - from);
            }
        }

        if (idle > win) {
            idle = win;
        }

        rest = win > idle + hold + wait ? win - idle - hold - wait : 0;
        t_idle += idle;
        t_hold += hold;
        t_wait += wait;
        kprintf("  %3d  %7s  %7s  %7s                       %7s\n", i, pct(idle, win, a, sizeof a),
                pct(hold, win, b, sizeof b), pct(wait, win, c, sizeof c),
                pct(rest, win, d, sizeof d));
    }
    kprintf("Kernel lock: held %s%% of the time (system calls %s, interrupts %s, kernel threads "
            "and scheduler %s).\n",
            pct(t_hold, win, a, sizeof a), pct(kind[0], win, b, sizeof b),
            pct(kind[1], win, c, sizeof c), pct(kind[2], win, d, sizeof d));
    kprintf("  taken %llu times, %llu after waiting; held over 1 ms: %llu times, over 10 ms: %llu "
            "times\n",
            locks, waits, h1, h10);

    if (hmax >= 0) {
        kprintf("  longest hold %s ms (%s, %s); longest wait %s ms\n",
                ms(s_cpu[hmax].hold_max, a, sizeof a), s_cpu[hmax].hold_max_name,
                tag_name(s_cpu[hmax].hold_max_tag, e, sizeof e),
                ms(wmax >= 0 ? s_cpu[wmax].wait_max : 0, b, sizeof b));
    }

    kprintf("Woken threads, time until they ran: %llu in all, average %s ms, longest %s ms (%s)\n",
            s_ran_n, ms(s_ran_n ? s_ran_sum / s_ran_n : 0, a, sizeof a), ms(s_ran_max, b, sizeof b),
            s_ran_max_name[0] ? s_ran_max_name : "-");
    kprintf("  under 0.1 ms: %u, to 1 ms: %u, to 10 ms: %u, to 100 ms: %u, longer: %u; thread "
            "switches %llu\n",
            s_ran[0], s_ran[1], s_ran[2], s_ran[3], s_ran[4], sw);
    kprintf("Timeouts: on time %u, 1 ms late %u, 2-9 ms %u, 10-99 ms %u, 100 ms or more %u; latest "
            "%llu ms\n",
            s_late[0], s_late[1], s_late[2], s_late[3], s_late[4], s_late_max);
    kprintf("  clock tick of CPU 0 came late %llu times, longest gap %llu ms\n", s_gap_n,
            s_gap_max);
    kprintf("Page faults: %llu, %s ms in all, longest %s ms. Waits for a kernel mutex: %llu, %s ms "
            "in all, longest %s ms\n",
            s_pf_n, ms(s_pf_sum, a, sizeof a), ms(s_pf_max, b, sizeof b), s_km_n,
            ms(s_km_sum, c, sizeof c), ms(s_km_max, d, sizeof d));
    kprintf("Changes of memory mappings that empty the address cache (TLB): %llu, of them %llu "
            "emptied all of it; "
            "other CPUs interrupted for it %llu times\n",
            s_fl_n, s_fl_full, s_fl_ipi);
    kprintf("Disk %s: %llu reads, %llu KB, %s ms in all, longest %s ms; %llu writes, %llu KB, %s "
            "ms in all, longest %s ms;\n",
            disk_active_name(), s_disk[0].n, s_disk[0].bytes >> 10, ms(s_disk[0].sum, a, sizeof a),
            ms(s_disk[0].max, b, sizeof b), s_disk[1].n, s_disk[1].bytes >> 10,
            ms(s_disk[1].sum, c, sizeof c), ms(s_disk[1].max, d, sizeof d));
    kprintf("  %llu flushes, %s ms in all, longest %s ms\n", s_disk[2].n,
            ms(s_disk[2].sum, a, sizeof a), ms(s_disk[2].max, b, sizeof b));
    kprintf("Interrupts (vector: number):");
    for (int v = 0; v < 256; v++) {
        if (s_irq[v]) {
            kprintf("%s %d: %u", first ? "" : ",", v, s_irq[v]);
            first = 0;
        }
    }
    kprintf("%s\n", first ? " none" : "");
    wm_perf(0, &frames, &frame_us, &frame_max);
    kprintf("Screen: %llu frames, %llu.%02llu ms in all, longest %llu.%02llu ms\n", frames,
            frame_us / 1000, frame_us % 1000 / 10, frame_max / 1000, frame_max % 1000 / 10);
    kprintf("Kernel threads, CPU ms:");
    for (int i = 0; i < s_nkthr; i++) {
        kprintf("%s %s %s", i ? "," : "", s_kthr[i].name, ms(s_kthr[i].cpu, a, sizeof a));
    }
    kprintf("%s\n", s_nkthr ? "" : " none ran");
    kprintf("Programs that still run:              CPU ms     calls  working ms    WAITED ms\n");
    for (int i = 0; i < MAX_PROCS; i++) {
        const Process *p = g_procs[i];
        if (!p || p->perf_gen != s_gen) {
            continue;
        }

        kprintf("  %-30s %11s %9u %11s %12s\n", p->name, ms(p->perf_cpu, c, sizeof c),
                p->perf_calls, ms(p->perf_own, a, sizeof a), ms(p->perf_blocked, b, sizeof b));
    }
    for (int i = 0; i < PERF_SYS; i++) {
        calls += s_sys[i].n;
        own += s_sys[i].own;
    }
    kprintf("System calls: %llu (%llu per second), %s ms in the kernel.\n", calls + s_sys_other,
            (calls + s_sys_other) * 1000000 / (us(win) ? us(win) : 1), ms(own, a, sizeof a));
    kprintf("Columns: calls = how often; working = ms it computed in the kernel, all calls "
            "together; longest = the longest\n"
            "single call, ms; WAITED = ms it stood still (for the disk, the network, an event, a "
            "timeout), all calls together.\n");
    kprintf("The calls that worked most:\n");
    kprintf("  name                                 calls     working   longest      WAITED\n");
    top(0, TOP_KERNEL);
    kprintf("The calls that waited most:\n");
    kprintf("  name                                 calls     working   longest      WAITED\n");
    top(1, TOP_BLOCKED);
    samples_report(win);
    kprintf("To keep this: dmesg save \\perf.log\n");
}

static void stop(void)
{
    if (!g_perf_on) {
        kprintf("perf: no measurement is running\n");
        return;
    }

    g_perf_on = 0;
    s_t1 = perf_now();
    /* Every other CPU answers an interrupt before this returns. A timer tick that was writing a
       sample has ended by then, and a later one sees g_perf_on == 0, so the buffers can be freed
       below. */
    cpu_tlb_shootdown(NULL);
    report();
    for (int i = 0; i < MAX_CPUS; i++) {
        Sample *b = s_smp[i];
        s_smp[i] = NULL;

        if (b) {
            pages_free(b, SMP_PAGES);
        }
    }
}

void perf_cmd(const char *args)
{
    u64 sec = 10, end;
    while (*args == ' ') {
        args++;
    }

    s_hz = cpu_tsc_hz();
    if (s_hz < 1000000) {
        kprintf("perf: the CPU's time stamp counter is not calibrated\n");
        return;
    }

    if (!kstrcmp(args, "stop")) {
        stop();
        return;
    }

    if (g_perf_on) {
        kprintf("perf: a measurement is running (perf stop ends it)\n");
        return;
    }

    if (!kstrcmp(args, "start")) {
        start();
        kprintf("perf: measuring until \"perf stop\"\n");
        return;
    }

    if (*args) {
        sec = 0;
        for (; *args >= '0' && *args <= '9'; args++) {
            sec = sec * 10 + (u64)(*args - '0');
        }

        if (*args || !sec || sec > 600) {
            kprintf("usage: perf [seconds, 1 to 600] | perf start | perf stop\n");
            return;
        }
    }

    kprintf("perf: measuring for %llu s (Ctrl+C ends it earlier)\n", sec);
    start();
    end = g_ticks + sec * HZ;
    while (g_ticks < end && !input_interrupted()) {
        sched_block((void *)perf_cmd, end - g_ticks);
    }
    stop();
}
