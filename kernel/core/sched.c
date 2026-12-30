/* sched.c -- threads and the scheduler.
 *
 * Several CPUs, one big kernel lock (cpu.c): every function here runs with
 * IF=0 on the CPU that holds the BKL, so the lists below need no other
 * lock; a thread loses its CPU only inside schedule(). User threads are
 * preempted on the way out of a timer/IPI/device interrupt (sched_preempt)
 * and after each system call. A runnable thread at a higher priority level
 * (PRIO_*, kernel.h) always runs before one at a lower level; each CPU has
 * its own idle thread (priority -1), which runs when nothing else can.
 *
 * Lists (doubly linked through Thread.qnext/qprev; a thread is in at most
 * one of them), so that every operation costs time in proportion to the
 * threads it concerns, not to MAX_THREADS:
 *   s_ready[level]  runnable threads that no CPU runs, oldest first; bit
 *                   `level` of s_ready_bits says the list is not empty
 *   s_wait[hash]    blocked threads, by wait channel, oldest first
 *   s_dead, s_free  exited threads until reap() frees them; unused slots
 * and through Thread.tnext/tprev:
 *   s_timers        blocked threads with a timeout, earliest first
 * A running thread is in none of the ready lists; Thread.cpu says where it
 * runs.
 *
 * A thread that becomes runnable gets a CPU through kick_cpu(), among the
 * CPUs in its affinity mask: its last CPU if that is idle, else this CPU if
 * idle, else an idle CPU whose SMT sibling is idle too, else any idle CPU,
 * else the CPU running the least urgent thread of a lower level. A thread
 * that was woken (not one put back after preemption) may also take the CPU
 * of a thread of its own level that has run for WAKE_GRAN_US; if none has,
 * the one that started first is preempted at the next tick. That CPU gets
 * need_resched, Cpu.want = the thread, and a reschedule IPI if it is not
 * this one.
 *
 * A CPU that reschedules (pick) takes Cpu.want if it is still waiting and
 * not less urgent, else the highest level with a thread allowed on this
 * CPU; within the level the oldest thread that last ran on this CPU (or
 * never ran), unless the oldest allowed thread has waited two slices. So
 * busy threads keep their CPU instead of moving at every slice end. A
 * thread preempted before its slice ended goes to the front of its list.
 */
#include "pe.h"

#define MAX_THREADS  1024 /* of all programs and of the kernel */
#define KSTACK_PAGES 16
#define KSTACK_SIZE  (KSTACK_PAGES * PAGE_SIZE)
#define KSTACK_KEEP  16        /* kernel stacks + FPU areas cached for user threads */
#define SLICE        (HZ / 50) /* 20 ms */
#define WAKE_GRAN_US 1000      /* a woken thread may preempt one of its level that ran this long */
#define STARVE_TICKS HZ        /* runnable this long without a CPU: PRIO_BOOST for one turn */
#define WAIT_BITS    7         /* 128 wait-channel lists */

enum { T_FREE, T_RUNNABLE, T_BLOCKED, T_SUSPENDED, T_DEAD };

typedef struct TList {
    Thread *head, *tail;
} TList;

static Thread g_threads[MAX_THREADS]; /* [0] is the boot CPU's idle thread */
static u32 s_unused = 1;              /* g_threads[s_unused..] have never been used */
static Thread *s_free, *s_dead;       /* through qnext */
static TList s_ready[PRIO_LEVELS];
static u32 s_ready_bits;
static TList s_wait[1 << WAIT_BITS];
static TList s_timers; /* through tnext/tprev, by wake_tick */
static struct {
    u8 *kstack;
    void *fpu;
} s_keep[KSTACK_KEEP];
static int s_nkeep;

/* ------------------------------------------------------------ lists */

static void q_add(TList *l, Thread *t, int front)
{
    if (front) {
        t->qprev = NULL;
        t->qnext = l->head;

        if (l->head) {
            l->head->qprev = t;
        } else {
            l->tail = t;
        }

        l->head = t;
    } else {
        t->qnext = NULL;
        t->qprev = l->tail;

        if (l->tail) {
            l->tail->qnext = t;
        } else {
            l->head = t;
        }

        l->tail = t;
    }
}

static void q_del(TList *l, Thread *t)
{
    if (t->qprev) {
        t->qprev->qnext = t->qnext;
    } else {
        l->head = t->qnext;
    }

    if (t->qnext) {
        t->qnext->qprev = t->qprev;
    } else {
        l->tail = t->qprev;
    }

    t->qnext = t->qprev = NULL;
}

static void ready_add(Thread *t, int front)
{
    t->ready_since = g_ticks;
    q_add(&s_ready[t->prio], t, front);
    s_ready_bits |= 1u << t->prio;
}

static void ready_del(Thread *t)
{
    q_del(&s_ready[t->prio], t);

    if (!s_ready[t->prio].head) {
        s_ready_bits &= ~(1u << t->prio);
    }
}

/* Runnable and not running: on a ready list. */
static int is_ready(const Thread *t) { return t->state == T_RUNNABLE && t->cpu < 0; }

static TList *wait_list(void *chan)
{
    return &s_wait[((u64)chan * 0x9E3779B97F4A7C15ull) >> (64 - WAIT_BITS)];
}

/* New timeouts are mostly the latest ones: search from the end. */
static void timer_add(Thread *t)
{
    Thread *p = s_timers.tail;
    while (p && p->wake_tick > t->wake_tick) {
        p = p->tprev;
    }
    t->tprev = p;

    t->tnext = p ? p->tnext : s_timers.head;
    if (t->tnext) {
        t->tnext->tprev = t;
    } else {
        s_timers.tail = t;
    }

    if (p) {
        p->tnext = t;
    } else {
        s_timers.head = t;
    }
}

static void timer_del(Thread *t)
{
    if (t->tprev) {
        t->tprev->tnext = t->tnext;
    } else {
        s_timers.head = t->tnext;
    }

    if (t->tnext) {
        t->tnext->tprev = t->tprev;
    } else {
        s_timers.tail = t->tprev;
    }

    t->tnext = t->tprev = NULL;
}

/* ------------------------------------------------------- the scheduler */

/* Free the stacks of threads that have exited (or keep them for the next
   new user thread). A dead thread's CPU stops using its stack in ctx_switch,
   before the BKL is released; cpu < 0 says that has happened. */
static void reap(void)
{
    Thread **pp = &s_dead;
    while (*pp) {
        Thread *t = *pp;
        if (t->cpu >= 0) {
            pp = &t->qnext;
            continue;
        }

        *pp = t->qnext;

        if (s_nkeep < KSTACK_KEEP) {
            s_keep[s_nkeep].kstack = t->kstack;
            s_keep[s_nkeep++].fpu = t->fpu;
        } else {
            pages_free(t->kstack, KSTACK_PAGES);
            fpu_free(t->fpu);
        }

        t->state = T_FREE;
        t->qnext = s_free;
        s_free = t;
    }
}

/* The thread c runs next (see the top of this file), NULL for its idle
   thread. A yield takes the oldest allowed thread of the highest level. */
static Thread *pick(Cpu *c, int yield)
{
    u64 me = 1ull << c->index;
    u32 bits = s_ready_bits;
    while (bits) {
        unsigned long lv;
        Thread *own = NULL, *first = NULL;
        _BitScanReverse(&lv, bits);
        bits &= ~(1u << lv);
        for (Thread *t = s_ready[lv].head; t && !own; t = t->qnext) {
            if (!(t->affinity & me)) {
                continue;
            }

            if (!first) {
                first = t;
            }

            if (t->last_cpu == (int)c->index || t->last_cpu < 0) {
                own = t;
            }
        }

        if (first && (!own || yield || g_ticks - first->ready_since >= 2 * SLICE)) {
            return first;
        }

        if (own) {
            return own;
        }
    }
    return NULL;
}

/* t was just put on a ready list: find it a CPU. wake: it was woken or is
   new (not put back after preemption), so it may preempt its own level. */
static void kick_cpu(Thread *t, int wake)
{
    Cpu *me = this_cpu(), *best = NULL;
    int n = cpu_count(), score = 0;
    for (int i = 0; i < n; i++) { /* an idle CPU not yet asked */
        Cpu *c = &g_cpus[i];
        int s;

        if (!(t->affinity >> i & 1) || c->thread != c->idle || c->need_resched) {
            continue;
        }

        if (i == t->last_cpu) {
            s = 4;
        } else if (c == me) {
            s = 3;
        } else if (!c->sibling || g_cpus[c->sibling - 1].thread == g_cpus[c->sibling - 1].idle) {
            s = 2;
        } else {
            s = 1;
        }

        if (s > score) {
            score = s;
            best = c;
        }
    }

    if (!best) { /* the one running the least urgent lower level */
        for (int i = 0; i < n; i++) {
            Cpu *c = &g_cpus[i];

            int p = c->thread->prio;
            if (!(t->affinity >> i & 1) || c->need_resched || p >= t->prio) {
                continue;
            }

            if (!best || p < best->thread->prio || (p == best->thread->prio && i == t->last_cpu)) {
                best = c;
            }
        }
    }

    if (!best && wake) { /* the one of its level that has run longest */
        u64 now = time_us(), ran = 0;
        for (int i = 0; i < n; i++) {
            Cpu *c = &g_cpus[i];
            if (!(t->affinity >> i & 1) || c->need_resched || c->thread == c->idle ||
                c->thread->prio != t->prio) {
                continue;
            }

            if (!best || now - c->run_start_us > ran) {
                best = c;
                ran = now - c->run_start_us;
            }
        }

        if (best && ran < WAKE_GRAN_US) { /* at its next tick */
            if (best->slice_end > g_ticks + 1) {
                best->slice_end = g_ticks + 1;
            }

            best->want = t;
            return;
        }
    }

    if (!best) {
        return;
    }

    best->want = t;
    best->need_resched = 1;

    if (best != me) {
        cpu_resched((int)best->index);
    }
}

/* The CPU state switched here is: callee-saved registers and RSP
   (ctx_switch), the FPU/SSE/AVX state (fpu_save/fpu_restore), the kernel
   stack for ring-3 entries, the user GS base (TEB) and the address space.
   The kernel itself touches only xmm0-xmm5 (see kernel.h), so YMM/ZMM upper
   halves and mask registers of a user thread survive kernel code untouched
   and are saved only here. The BKL stays held across ctx_switch; no other
   CPU can look at o or n until o's state is completely saved. */
static int schedule(int yield)
{
    Cpu *c = this_cpu();
    Thread *o = c->thread, *n, *w = c->want;
    cpu_poll_requests(); /* e.g. a TLB flush posted while this CPU idled */
    c->need_resched = 0;
    c->want = NULL;

    if (o != c->idle) {
        if (!o->nlocks) {
            o->prio = o->base; /* a boost lasts one turn (unless holding a KMutex) */
        }

        if (o->state == T_RUNNABLE) { /* to the front if preempted before its slice ended */
            ready_add(o, !yield && g_ticks < c->slice_full);
        }
    }

    n = pick(c, yield);
    if (w && is_ready(w) && (w->affinity >> c->index & 1) && (!n || w->prio >= n->prio)) {
        n = w;
    }

    if (n) {
        ready_del(n);
    } else {
        n = c->idle;
    }

    c->slice_end = c->slice_full = g_ticks + SLICE;
    c->run_start_us = time_us();

    if (n->perf_ready) {
        if (g_perf_on) {
            perf_ran(n);
        }

        n->perf_ready = 0;
    }

    if (n == o) {
        return 0;
    }

    if (c->index != 0) {
        u64 now = g_ticks;
        if (o == c->idle && c->last_tick && now > c->last_tick) {
            c->idle_ticks += now - c->last_tick;
        }

        c->last_tick = now;
    }

    if (o != c->idle && o->state == T_RUNNABLE) {
        kick_cpu(o, 0); /* an idle CPU or a less urgent thread elsewhere */
    }

    if (o->state != T_DEAD) {
        fpu_save(o->fpu);
    }

    if (g_perf_on) {
        perf_switch(o);
    }

    o->cpu = -1;
    n->cpu = n->last_cpu = (int)c->index;
    c->thread = n;
    c->proc = n->proc;
    cpu_set_kstack(n->ktop);
    cpu_set_user_gs(n->teb);
    cpu_set_wow64((u64)n->wow64_as, n->wow64_as ? (u64)n->as : 0, n->wow64_as ? (u32)n->teb : 0);

    if (n->as != as_kernel()) { /* kernel threads run on whatever is loaded */
        as_switch(n->as);
    }

    ctx_switch(&o->rsp, n->rsp);

    /* Some time later, on this or another CPU: running as o again. */
    if (g_perf_on) {
        perf_resumed(o, 1);
    }

    fpu_restore(o->fpu);
    reap();
    return 1;
}

/* First code of every new thread (reached by ctx_switch's ret). */
static void thread_start(void)
{
    fpu_restore(g_thread->fpu);
    reap();
    g_thread->fn(g_thread->arg);
    thread_exit();
}

static Thread *new_thread(const char *name, int prio, int use_cache)
{
    Thread *t = s_free ? s_free : s_unused < MAX_THREADS ? &g_threads[s_unused] : NULL;
    u8 *stack;
    void *fpu;

    if (!t) {
        kprintf("sched: all %d thread slots are in use\n", MAX_THREADS);
        return NULL;
    }

    if (use_cache && s_nkeep) {
        s_nkeep--;
        stack = s_keep[s_nkeep].kstack;
        fpu = s_keep[s_nkeep].fpu;
        fpu_reset(fpu);
    } else {
        stack = pages_alloc(KSTACK_PAGES, 0);

        fpu = stack ? fpu_alloc() : NULL;
        if (!fpu) {
            if (stack) {
                pages_free(stack, KSTACK_PAGES);
            }

            return NULL;
        }
    }

    if (t == s_free) {
        s_free = t->qnext;
    } else {
        s_unused++;
    }

    memset(t, 0, sizeof *t);
    t->kstack = stack;
    t->fpu = fpu;
    t->ktop = (u64)(stack + KSTACK_SIZE);
    t->prio = t->base = prio;
    t->cpu = t->last_cpu = -1;
    t->affinity = ~0ull;
    t->as = as_kernel();
    kstrlcpy(t->name, name, sizeof t->name);
    return t;
}

void sched_init(void)
{
    Cpu *c = this_cpu();
    Thread *t = &g_threads[0];
    t->state = T_RUNNABLE;
    t->prio = t->base = -1;
    t->cpu = t->last_cpu = 0;
    t->affinity = 1;
    t->kstack = g_bootstack;
    t->ktop = (u64)(g_bootstack + BOOTSTACK_SIZE);
    t->as = as_kernel();

    if ((t->fpu = fpu_alloc()) == NULL) {
        panic("sched: out of memory");
    }

    kstrlcpy(t->name, "idle", sizeof t->name);
    c->idle = c->thread = t;
    /* Pre-populate the kernel-stack + FPU cache at boot so user thread
       creation reuses cached pages and memory usage stays constant across runs. */
    while (s_nkeep < KSTACK_KEEP) {
        u8 *stack = pages_alloc(KSTACK_PAGES, 0);

        void *fpu = stack ? fpu_alloc() : NULL;
        if (!fpu) {
            if (stack) {
                pages_free(stack, KSTACK_PAGES);
            }

            break;
        }

        s_keep[s_nkeep].kstack = stack;
        s_keep[s_nkeep++].fpu = fpu;
    }
}

/* Its stack is where the CPU starts (smp.c); it is never on a ready list. */
Thread *sched_new_idle(int cpu)
{
    Thread *t = new_thread("idle", -1, 0);
    if (t) {
        t->state = T_RUNNABLE;
        t->cpu = t->last_cpu = cpu;
        t->affinity = 1ull << cpu;
        ksnprintf(t->name, sizeof t->name, "idle%d", cpu);
    }

    return t;
}

static void make_runnable(Thread *t, int woken)
{
    if (t->state == T_BLOCKED) {
        q_del(wait_list(t->chan), t);

        if (t->wake_tick) {
            timer_del(t);
        }
    }

    t->state = T_RUNNABLE;
    t->woken = woken;

    if (g_perf_on) {
        t->perf_ready = perf_now();
    }

    ready_add(t, 0);
    kick_cpu(t, 1);
}

Thread *thread_create_ex(const char *name, void (*fn)(void *), void *arg, struct Process *p,
                         u64 *as, int prio, int suspended)
{
    Thread *t = new_thread(name, prio ? PRIO_HIGH : PRIO_NORMAL, p != NULL);
    if (!t) {
        return NULL;
    }

    t->proc = p;
    t->as = as;
    t->fn = fn;
    t->arg = arg;
    /* Initial stack for ctx_switch: eight zero callee-saved registers,
       then thread_start as the return address. The slot above it stays
       0 so that thread_start sees RSP % 16 == 8, as after a call. */
    u64 *sp = (u64 *)t->ktop - 10;
    memset(sp, 0, 10 * 8);
    sp[8] = (u64)thread_start;
    t->rsp = (u64)sp;
    t->state = T_SUSPENDED;
    t->suspend_count = suspended ? 1u : 0u;

    if (!suspended) {
        make_runnable(t, 0);
    }

    return t;
}

Thread *thread_create(const char *name, void (*fn)(void *), void *arg, struct Process *p, u64 *as,
                      int prio)
{
    return thread_create_ex(name, fn, arg, p, as, prio, 0);
}

int sched_resume(Thread *t)
{
    if (!t || t->state != T_SUSPENDED) {
        return 0;
    }

    t->suspend_count = 0;
    t->suspend_pending = 0;
    make_runnable(t, 0);
    return 1;
}

void sched_check_suspend(void)
{
    Thread *t = g_thread;
    if (!t || !t->proc || t->nlocks > 0) {
        return;
    }

    while (t->suspend_count > 0 && !t->proc->killed && !t->proc->exiting) {
        t->suspend_pending = 0;
        t->state = T_SUSPENDED;
        sched_wake(&t->suspend_pending);
        u64 b0 = g_perf_on ? perf_now() : 0;
        schedule(0);

        if (b0) {
            t->perf_blocked += perf_now() - b0;
        }
    }
    t->suspend_pending = 0;
}

int sched_thread_suspend(Thread *t)
{
    if (!t || t->state == T_DEAD || t->state == T_FREE || t->prio < 0) {
        return -1;
    }

    if (t->suspend_count >= MAXIMUM_SUSPEND_COUNT) {
        return -1;
    }

    u32 prev = t->suspend_count++;

    if (t == g_thread) {
        sched_check_suspend();
        return (int)prev;
    }

    if (prev == 0) {
        if (is_ready(t)) {
            ready_del(t);
            t->state = T_SUSPENDED;
            t->suspend_pending = 0;
        } else if (t->state == T_RUNNABLE && t->cpu >= 0) {
            u32 target_tid = t->tid;
            t->suspend_pending = 1;

            if (t->cpu != cpu_index()) {
                cpu_resched(t->cpu);
            }

            /* Release the BKL via sched_sleep so the remote CPU can handle
               VEC_RESCHED and park t in T_SUSPENDED before returning. */
            u64 limit = g_ticks + 50;
            while (t->tid == target_tid && t->state == T_RUNNABLE && t->cpu >= 0 &&
                   t->suspend_count > 0 && (!g_proc || (!g_proc->killed && !g_proc->exiting)) &&
                   g_ticks < limit) {
                sched_sleep(&t->suspend_pending, 1);

                if (t->tid != target_tid) {
                    break;
                }

                if (is_ready(t) && t->suspend_count > 0) {
                    ready_del(t);
                    t->state = T_SUSPENDED;
                    t->suspend_pending = 0;
                    break;
                }

                if (t->state == T_RUNNABLE && t->cpu >= 0 && t->cpu != cpu_index()) {
                    cpu_resched(t->cpu);
                }
            }
        } else if (t->state == T_BLOCKED) {
            t->suspend_pending = 1;
        }
    }

    return (int)prev;
}

int sched_thread_resume(Thread *t)
{
    if (!t || t->state == T_DEAD || t->state == T_FREE || t->prio < 0) {
        return -1;
    }

    u32 prev = t->suspend_count;
    if (prev == 0) {
        return 0;
    }

    t->suspend_count--;

    if (t->suspend_count == 0) {
        t->suspend_pending = 0;
        sched_wake(&t->suspend_pending);

        if (t->state == T_SUSPENDED) {
            make_runnable(t, 0);
        }
    }

    return (int)prev;
}

void sched_wake_alertable(Thread *t)
{
    if (t && t->state == T_BLOCKED && t->alertable_wait) {
        make_runnable(t, 1);
    }
}

/* Ask t's CPU to reschedule. */
static void resched_cpu_of(Thread *t)
{
    g_cpus[t->cpu].need_resched = 1;

    if (t->cpu != cpu_index()) {
        cpu_resched(t->cpu);
    }
}

void sched_set_prio(Thread *t, int level)
{
    if (!t || t->state == T_DEAD || t->state == T_FREE) {
        return;
    }

    if (level < 0) {
        level = 0;
    }

    if (level >= PRIO_LEVELS) {
        level = PRIO_LEVELS - 1;
    }

    int old = t->prio;
    int eff = (t->nlocks && t->prio > level) ? t->prio : level;

    if (is_ready(t)) {
        ready_del(t);
        t->base = level;
        t->prio = eff;
        ready_add(t, 0);
        kick_cpu(t, 0);
        return;
    }

    t->base = level;
    t->prio = eff;

    if (t->state == T_RUNNABLE && eff < old) {
        resched_cpu_of(t); /* a waiting thread may be more urgent now */
    }
}

int sched_get_prio(Thread *t) { return t ? t->base : PRIO_NORMAL; }

void sched_set_affinity(Thread *t, u64 mask)
{
    if (!t || t->state == T_DEAD || t->state == T_FREE) {
        return;
    }

    t->affinity = mask;

    if (is_ready(t)) {
        kick_cpu(t, 0);
    } else if (t->state == T_RUNNABLE && !(mask >> t->cpu & 1)) {
        resched_cpu_of(t); /* schedule() puts it back and kicks an allowed CPU */
    }
}

u64 sched_get_affinity(Thread *t) { return t ? t->affinity : ~0ull; }

NORETURN void thread_exit(void)
{
    Thread *t = g_thread;
    t->suspend_count = 0;
    t->suspend_pending = 0;
    sched_wake(&t->suspend_pending);
    t->state = T_DEAD;
    t->qnext = s_dead;
    s_dead = t;
    schedule(0);
    for (;;) {
    } /* not reached: a dead thread is never picked */
}

void sched_yield(void)
{
    u64 b0 = g_perf_on ? perf_now() : 0;
    schedule(1);

    if (b0) {
        g_thread->perf_blocked += perf_now() - b0;
    }
}

int sched_yield_other(void)
{
    Cpu *c = this_cpu();
    if (!s_ready_bits && !c->want && !c->need_resched) {
        cpu_poll_requests();
        return 0;
    }

    u64 b0 = g_perf_on ? perf_now() : 0;
    int switched = schedule(1);

    if (b0) {
        g_thread->perf_blocked += perf_now() - b0;
    }

    return switched;
}

int sched_is_idle(void)
{
    Cpu *c = this_cpu();
    return c->thread == c->idle;
}

u64 sched_next_timer(void) { return s_timers.head ? s_timers.head->wake_tick : 0; }

u64 sched_ktop(void) { return g_thread->ktop; }

void sched_set_ktop(u64 top)
{
    g_thread->ktop = top;
    cpu_set_kstack(top);
}

/* The thread stops belonging to a process (which is being torn down). */
void sched_orphan(void)
{
    Thread *t = g_thread;
    t->proc = NULL;
    t->as = as_kernel();
    t->wow64_as = NULL;
    t->teb = 0;
    g_proc = NULL;
    cpu_set_user_gs(0);
    cpu_set_wow64(0, 0, 0);
    as_switch(as_kernel());
}

static int sleep_on(void *chan, u64 timeout)
{
    Thread *t = g_thread;
    t->chan = chan;
    t->woken = 0;
    t->state = T_BLOCKED;
    q_add(wait_list(chan), t, 0);
    t->wake_tick = 0;

    if (timeout) {
        t->wake_tick = g_ticks + timeout;
        timer_add(t);
    }

    u64 b0 = g_perf_on ? perf_now() : 0;
    schedule(0);

    if (b0) {
        t->perf_blocked += perf_now() - b0;
    }

    t->chan = NULL;
    return t->woken;
}

/* A thread of a dying process must not go to sleep: the thread tearing the
   process down waits for it. */
int sched_block(void *chan, u64 timeout)
{
    proc_check_kill();
    int r = sleep_on(chan, timeout);
    proc_check_kill();
    return r;
}

int sched_sleep(void *chan, u64 timeout) { return sleep_on(chan, timeout); }

/* Fair FIFO kernel mutex: unlock hands ownership directly to the oldest waiter
   so a looping holder (e.g. a 108 MB USB image read) cannot barge back in and
   starve other threads waiting on g_fs / g_ntfs / s_gpu_mtx. */
void kmutex_lock(KMutex *m)
{
    u64 k0 = (m->owner && m->owner != g_thread && g_perf_on) ? perf_now() : 0;
    while (m->owner && m->owner != g_thread) {
        Thread *own = m->owner;
        if (own->prio < g_thread->prio && g_thread->prio < PRIO_LEVELS) {
            if (is_ready(own)) {
                ready_del(own);
                own->prio = g_thread->prio;
                ready_add(own, 0);
                kick_cpu(own, 1);
            } else {
                own->prio = g_thread->prio;
            }
        }

        m->waiters++;
        sched_sleep(m, 0);
        m->waiters--;
    }

    if (k0) {
        perf_kmutex(perf_now() - k0);
    }

    if (m->owner != g_thread) {
        m->owner = g_thread;
        g_thread->nlocks++;
    }
}

int kmutex_lock_timeout(KMutex *m, u32 timeout_ms)
{
    if (m->owner == g_thread) {
        return 1;
    }

    u64 wait_ticks = ((u64)timeout_ms * (u64)HZ + 999ull) / 1000ull;
    if (timeout_ms && !wait_ticks) {
        wait_ticks = 1;
    }

    u64 deadline = g_ticks + wait_ticks;
    while (m->owner && m->owner != g_thread) {
        if (g_ticks >= deadline) {
            return 0;
        }

        Thread *own = m->owner;
        if (own->prio < g_thread->prio && g_thread->prio < PRIO_LEVELS) {
            if (is_ready(own)) {
                ready_del(own);
                own->prio = g_thread->prio;
                ready_add(own, 0);
                kick_cpu(own, 1);
            } else {
                own->prio = g_thread->prio;
            }
        }

        u64 rem = deadline - g_ticks;
        m->waiters++;
        sched_sleep(m, rem);
        m->waiters--;
    }

    if (m->owner != g_thread) {
        m->owner = g_thread;
        g_thread->nlocks++;
    }

    return 1;
}

void kmutex_unlock(KMutex *m)
{
    Thread *cur = g_thread;
    int top_prio = cur->prio;
    int dropped = 0;
    cur->nlocks--;

    if (!cur->nlocks && cur->prio != cur->base) {
        cur->prio = cur->base;
        dropped = 1;
    }

    if (m->waiters) {
        Thread *first = NULL;
        for (Thread *t = wait_list(m)->head; t; t = t->qnext) {
            if (t->chan != m) {
                continue;
            }

            if (!first) {
                first = t;
            }

            if (t->prio > top_prio) {
                top_prio = t->prio;
            }
        }

        if (first) {
            m->owner = first;
            first->nlocks++;

            if (first->prio < top_prio && top_prio < PRIO_LEVELS) {
                first->prio = top_prio;
            }

            make_runnable(first, 1);

            if (dropped && cur->prio >= 0 && cur->prio + 1 < PRIO_LEVELS &&
                (s_ready_bits >> (cur->prio + 1))) {
                resched_cpu_of(cur);
            }

            return;
        }
    }

    m->owner = NULL;

    if (dropped && cur->prio >= 0 && cur->prio + 1 < PRIO_LEVELS &&
        (s_ready_bits >> (cur->prio + 1))) {
        resched_cpu_of(cur);
    }
}

/* chan is only compared, never dereferenced (it may be any value). */
void sched_wake(void *chan)
{
    Thread *t = wait_list(chan)->head, *next;
    for (; t; t = next) {
        next = t->qnext;

        if (t->chan == chan) {
            make_runnable(t, 1);
        }
    }
}

int sched_wake_one(void *chan)
{
    for (Thread *t = wait_list(chan)->head; t; t = t->qnext) {
        if (t->chan == chan) {
            make_runnable(t, 1);
            return 1;
        }
    }
    return 0;
}

void sched_kick(Thread *t)
{
    t->suspend_count = 0;
    t->suspend_pending = 0;
    sched_wake(&t->suspend_pending);

    if (t->state == T_BLOCKED || t->state == T_SUSPENDED) {
        make_runnable(t, 0);
    } else if (t->state == T_RUNNABLE && t->cpu >= 0 && t->cpu != cpu_index()) {
        cpu_resched(t->cpu); /* in ring 3 there (or on its way): make it enter the kernel */
    }
}

/* The boot CPU's tick: timeouts of all threads, threads starving on a
   ready list, and its own time slice (the other CPUs check theirs in their
   local timer interrupt). */
void sched_tick(void)
{
    Cpu *c = this_cpu();
    int ncpu = cpu_count();
    for (int i = 0; i < ncpu; i++) {
        Thread *rt = g_cpus[i].thread;
        if (rt && rt->proc) {
            rt->cpu_ticks++;
        }
    }
    u32 low = s_ready_bits & ((1u << PRIO_BOOST) - 1);
    while (s_timers.head && s_timers.head->wake_tick <= g_ticks) {
        if (g_perf_on) {
            perf_timer(g_ticks - s_timers.head->wake_tick);
        }

        make_runnable(s_timers.head, 0);
    }
    while (low) { /* the oldest thread of each level below PRIO_BOOST */
        unsigned long lv;
        Thread *t;
        _BitScanForward(&lv, low);
        low &= low - 1;

        t = s_ready[lv].head;
        if (g_ticks - t->ready_since >= STARVE_TICKS) {
            ready_del(t);
            t->prio = PRIO_BOOST;
            ready_add(t, 0);
            kick_cpu(t, 0);
        }
    }

    if (g_ticks >= c->slice_end) {
        c->need_resched = 1;
    }
}

void sched_preempt(void)
{
    sched_check_suspend();

    if (this_cpu()->need_resched) {
        schedule(0);
    }

    sched_check_suspend();
}

/* Shell command "ps": threads of p (0 if p is NULL: all threads in use). */
int sched_count(struct Process *p)
{
    int n = 0;
    for (u32 i = 0; i < s_unused; i++) {
        if (g_threads[i].state != T_FREE && g_threads[i].state != T_DEAD &&
            (!p || g_threads[i].proc == p)) {
            n++;
        }
    }
    return n;
}
