/* sync32.c -- kernel32 threads, waitable objects, critical sections, SRW
 * locks, condition variables and TLS (the list is in sync.h).
 *
 * Kernel code is never preempted and never runs on two CPUs at once, so an
 * operation that does not block is atomic and needs no lock. A thread loses
 * the CPU here only in sched_block()/sched_yield(); after that everything is
 * re-checked: the object may have been closed (Obj.serial), the user memory
 * unmapped (w32_uok again), and the wake-up may be spurious (every wait is a
 * loop that re-tests its condition and recomputes the time left from g_ticks).
 * A killed thread never comes back from sched_block, so nothing is left
 * half-done across a block: kernel state is consistent before every one.
 *
 * Where the state lives:
 *   - Threads, events, semaphores, mutexes: Obj table in the per-process
 *     SyncProc (Process.sync_state, allocated on first use, freed by
 *     sync_proc_exit). Handle = SYNC_HANDLE0 + 4*index; the lowest free slot
 *     is reused, Obj.serial tells a waiter that its object was closed.
 *     Waiters of one object block on the Obj, waiters of several on
 *     SyncProc.wchan; every state change wakes both (changed()).
 *   - Critical sections and SRW locks: entirely in the user's structure
 *     (free = all zero, LockCount -1, as on Windows). Waiters block on
 *     uchan(address), which is never a kernel pointer and differs between
 *     processes. The contents are never trusted: garbage written by the
 *     program can confuse (or hang) that program, nothing else.
 *   - Condition variables: the user word is only a key. Each sleeper takes a
 *     CvWait entry (FIFO by sequence number) and blocks on it; Wake marks the
 *     entries it picks, so a wake-up cannot be lost and wake-one wakes one.
 *   - TLS: the bitmap of allocated slots is in SyncProc, the values in each
 *     thread's TEB (proc_teb() + TEB_TLS).
 */
#include "sync.h"
#include "handles.h"

int proc_thread_tebs(u64 *tebs, int max); /* proc.c: TEBs of the live threads of g_proc */

#define ERROR_NOT_OWNER      288
#define ERROR_TOO_MANY_POSTS 298

#define WAIT_OBJECT_0      0x000u
#define WAIT_ABANDONED_0   0x080u
#define MAX_WAIT           64 /* MAXIMUM_WAIT_OBJECTS */
#define CREATE_SUSPENDED   4
#define THREAD_PRIO_ERROR  0x7FFFFFFF /* THREAD_PRIORITY_ERROR_RETURN */
#define BG_BEGIN           0x10000    /* THREAD_MODE_BACKGROUND_BEGIN / END */
#define BG_END             0x20000
#define SA_SIZE            24 /* SECURITY_ATTRIBUTES */
#define NAME_MAX           260
#define STACK_LIMIT        0x40000000ull /* larger stack requests fail up front */
#define TLS_SLOTS          64
#define TLS_EXP_SLOTS      1024 /* expansion slots 64..1087 (user TEB+0x1780) */
#define TLS_TOTAL_SLOTS    (TLS_SLOTS + TLS_EXP_SLOTS)
#define FLS_SLOTS          64
#define TLS_OUT_OF_INDEXES 0xFFFFFFFFu
#define FLS_OUT_OF_INDEXES 0xFFFFFFFFu

#define MAX_OBJ 4096
#define NEVER   (~0ull) /* deadline of an INFINITE wait */

enum { O_FREE, O_THREAD, O_EVENT, O_SEM, O_MUTEX, O_TIMER };

typedef struct Obj {
    u8 type;          /* O_*                              */
    u8 manual;        /* event/timer: manual reset        */
    u8 abandoned;     /* mutex: owner ended holding it    */
    u8 done;          /* thread: has ended                */
    u32 serial;       /* +1 on every close of this slot   */
    u32 tid;          /* thread: its id                   */
    u32 owner;        /* mutex: owning thread id, 0 = free */
    u32 count;        /* event/timer: signaled; semaphore: count; mutex: recursion */
    u32 max;          /* semaphore: maximum count         */
    u32 code;         /* thread: exit code (STILL_ACTIVE while it runs) */
    i32 prio;         /* thread: what SetThreadPriority stored */
    u64 due_tick;     /* timer: next fire tick (0 = inactive) */
    u32 period_ticks; /* timer: periodic interval in ticks */
    u32 handles;      /* open handle refcount (DuplicateHandle) */
    char name[64];    /* optional kernel object name      */
} Obj;

typedef struct ProcWaitObj {
    u8 used;
    u8 exited;
    u32 pid;
    u32 exit_code;
    u32 refcount;
    Process *proc; /* NULL once proc_exit() runs       */
} ProcWaitObj;

#define MAX_PROC_WAIT 256
typedef char proc_handles_fit[(H_PROC_END <= 0x61000ull && H_PROC_END <= H_SNAP0) ? 1 : -1];
static ProcWaitObj s_pwo[MAX_PROC_WAIT];

typedef struct ProcHandle {
    u8 used;
    u32 serial;  /* +1 on every close of this slot   */
    u32 handles; /* open handle refcount             */
    int pwo_idx; /* index in s_pwo[]                 */
    u32 access;  /* granted PROCESS_* access mask    */
} ProcHandle;

typedef struct SyncProc {
    u8 wchan;                             /* channel of multi-object waits    */
    u32 multi_waiters;                    /* threads blocked on &wchan        */
    u32 msg_waiters;                      /* of them in MsgWaitForMultipleObjectsEx */
    u64 tls;                              /* bit i: TLS slot i allocated      */
    u64 tls_exp_mask[TLS_EXP_SLOTS / 64]; /* bits 64..1087                  */
    u64 fls_mask;                         /* bit i: FLS slot i allocated      */
    u64 fls_cb[FLS_SLOTS];                /* FLS destructor callbacks         */
    ProcHandle procs[H_PROC_MAX];         /* waitable process handles (H_PROC0) */
    Obj objs[MAX_OBJ];
} SyncProc;
#define SP_PAGES ((sizeof(SyncProc) + PAGE_SIZE - 1) / PAGE_SIZE)

/* ------------------------------------------------------------ helpers */

#define uok w32_uok
static u64 fail(u32 e)
{
    w32_set_err(e);
    return 0;
}
static u64 fail_u32(u32 e)
{
    w32_set_err(e);
    return 0xFFFFFFFFu;
}

static SyncProc *sp_cur(void) { return g_proc->sync_state; }

static SyncProc *sp_get(void)
{
    if (!g_proc->sync_state) {
        g_proc->sync_state = pages_alloc(SP_PAGES, 1);
    }

    return g_proc->sync_state;
}

/* Channel for waiters on the CS / SRW lock at user address addr: bit 63 set
   and bit 62 clear make it non-canonical (no kernel pointer collides), bits
   47..61 are the process id so that equal addresses in two processes do not
   share waiters (pids equal modulo 2^15 only cause spurious wake-ups). */
static void *uchan(u64 addr)
{
    return (void *)(1ull << 63 | (u64)(g_proc->pid & 0x7FFF) << 47 | (addr & ((1ull << 47) - 1)));
}

/* Absolute tick at which a wait of ms milliseconds times out, NEVER for
   INFINITE. ms = 0 gives "now", so the first check times out without blocking. */
static u64 deadline(u32 ms)
{
    return ms == INFINITE ? NEVER : g_ticks + ((u64)ms * HZ + 999) / 1000;
}

/* Block on chan until woken or until tick end. 0 (without blocking) if end
   has passed. Callers loop: a return of 1 says nothing about their condition. */
static int block_until_ex(void *chan, u64 end, int alertable)
{
    if (end != NEVER && g_ticks >= end) {
        return 0;
    }

    u8 prev_alert = g_thread->alertable_wait;

    if (alertable) {
        g_thread->alertable_wait = 1;
    }

    sched_block(chan, end == NEVER ? 0 : end - g_ticks);
    g_thread->alertable_wait = prev_alert;
    return 1;
}

static int block_until(void *chan, u64 end) { return block_until_ex(chan, end, 0); }

/* Drain all queued user APCs on the calling thread in FIFO order. Returns 1
   if at least one APC ran, 0 if the queue was empty. */
static int drain_user_apcs(void)
{
    Thread *t = g_thread;
    if (!t || t->apc_count == 0) {
        return 0;
    }

    int ran = 0;
    while (t->apc_count > 0 && g_proc && !g_proc->killed && !g_proc->exiting) {
        u64 fn = t->apc_q[t->apc_head].fn;
        u64 arg = t->apc_q[t->apc_head].arg;
        t->apc_head = (u8)((t->apc_head + 1u) & 31u);
        t->apc_count--;
        ran = 1;
        user_call(fn, arg, 0, 0, 0);
        proc_check_kill();
    }
    return ran;
}

/* ------------------------------------------------------------ objects */

static Obj *obj(SyncProc *sp, u64 h, int type) /* type 0 = any */
{
    u64 i = (h - SYNC_HANDLE0) / 4;
    if (!sp || h < SYNC_HANDLE0 || (h & 3) || i >= MAX_OBJ) {
        return NULL;
    }

    Obj *o = &sp->objs[i];
    return o->type != O_FREE && (!type || o->type == type) ? o : NULL;
}

static u64 handle_of(Obj *o) { return SYNC_HANDLE0 + 4ull * (u64)(o - sp_cur()->objs); }

static Obj *obj_alloc(int type)
{
    SyncProc *sp = sp_get();
    for (u32 i = 0; sp && i < MAX_OBJ; i++) {
        Obj *o = &sp->objs[i];
        if (o->type != O_FREE) {
            continue;
        }

        u32 serial = o->serial;
        memset(o, 0, sizeof *o);
        o->serial = serial;
        o->type = (u8)type;
        o->handles = 1;
        limit_used(g_proc, LIM_SYNC, i + 1, MAX_OBJ);
        return o;
    }

    if (sp) {
        limit_full(g_proc, LIM_SYNC, MAX_OBJ);
    }

    return NULL;
}

static void changed(SyncProc *sp, Obj *o)
{
    if (!sp->multi_waiters && ((o->type == O_EVENT && !o->manual) || o->type == O_MUTEX ||
                               (o->type == O_SEM && o->count == 1))) {
        sched_wake_one(o);
        return;
    }

    sched_wake(o);

    if (sp->multi_waiters) {
        sched_wake(&sp->wchan);
    }
}

/* Free a slot. Its waiters see the new serial and fail. */
static void obj_free(SyncProc *sp, Obj *o)
{
    o->type = O_FREE;
    o->name[0] = 0;
    o->serial++;
    changed(sp, o);
}

static Obj *obj_find_named(SyncProc *sp, const char *name)
{
    if (!sp || !name || !name[0]) {
        return NULL;
    }

    for (u32 i = 0; i < MAX_OBJ; i++) {
        Obj *o = &sp->objs[i];
        if (o->type != O_FREE && o->name[0] && !kstrcmp(o->name, name)) {
            return o;
        }
    }
    return NULL;
}

/* Common part of the Create* functions: validates SECURITY_ATTRIBUTES and
   name. If a named object of the same type already exists in this process,
   bumps its handle count, sets *existed = 1, and sets ERROR_ALREADY_EXISTS. */
static Obj *obj_create(u64 sa, u64 name, int wide, int type, int *existed)
{
    char buf[NAME_MAX];
    Obj *o;
    int has_name = 0;

    if (existed) {
        *existed = 0;
    }

    if (sa && !uok(sa, SA_SIZE, 0)) {
        w32_set_err(ERROR_NOACCESS);
        return NULL;
    }

    if (name) {
        i64 n = w32_ucopy(name, wide, buf, sizeof buf);
        if (n == -1) {
            w32_set_err(ERROR_NOACCESS);
            return NULL;
        }

        has_name = n != 0;
    }

    if (has_name) {
        Obj *old = obj_find_named(sp_cur(), buf);
        if (old) {
            if (old->type != type) {
                w32_set_err(ERROR_INVALID_HANDLE);
                return NULL;
            }

            old->handles++;

            if (existed) {
                *existed = 1;
            }

            w32_set_err(ERROR_ALREADY_EXISTS);
            return old;
        }
    }

    if (!(o = obj_alloc(type))) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    if (has_name) {
        kstrlcpy(o->name, buf, sizeof o->name);
    }

    w32_set_err(0);
    return o;
}

static u64 open_named_obj(u64 *a, int wide, int type) /* (access, inherit, name) */
{
    char buf[NAME_MAX];

    if (!a[2]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i64 n = w32_ucopy(a[2], wide, buf, sizeof buf);
    if (n == -1) {
        return fail(ERROR_NOACCESS);
    }

    if (n == 0) {
        return fail(ERROR_FILE_NOT_FOUND);
    }

    Obj *o = obj_find_named(sp_cur(), buf);
    if (!o) {
        return fail(ERROR_FILE_NOT_FOUND);
    }

    if (o->type != type) {
        return fail(ERROR_INVALID_HANDLE);
    }

    o->handles++;
    return handle_of(o);
}

/* Can tid's wait be satisfied by o right now? */
static int ready(const Obj *o, u32 tid)
{
    switch (o->type) {
    case O_THREAD: return o->done;
    case O_EVENT:
    case O_SEM: return o->count != 0;
    case O_MUTEX: return !o->owner || o->owner == tid;
    case O_TIMER: return o->count != 0 || (o->due_tick != 0 && g_ticks >= o->due_tick);
    }
    return 0;
}

/* Consume what a satisfied wait takes from a ready object. 1 if it was an
   abandoned mutex (the caller owns it now and must be told). */
static int take(Obj *o, u32 tid)
{
    int ab = 0;

    if (o->type == O_EVENT && !o->manual) {
        o->count = 0;
    } else if (o->type == O_TIMER) {
        if (o->manual) {
            o->count = 1;
        } else {
            o->count = 0;
        }

        if (o->due_tick && g_ticks >= o->due_tick) {
            o->due_tick = o->period_ticks ? g_ticks + o->period_ticks : 0;
        }
    } else if (o->type == O_SEM) {
        o->count--;
    } else if (o->type == O_MUTEX) {
        if (o->owner == tid) {
            o->count++;
        } else {
            o->owner = tid;
            o->count = 1;
            ab = o->abandoned;
            o->abandoned = 0;
        }
    }

    return ab;
}

void sync_thread_exit(Process *p, u32 tid, u32 code)
{
    SyncProc *sp = p->sync_state;
    if (!sp) {
        return;
    }

    for (u32 i = 0; i < MAX_OBJ; i++) {
        Obj *o = &sp->objs[i];
        if (o->type == O_THREAD && o->tid == tid && !o->done) {
            o->done = 1;
            o->code = code;
            changed(sp, o);
        } else if (o->type == O_MUTEX && o->owner == tid) {
            o->owner = 0;
            o->count = 0;
            o->abandoned = 1;
            changed(sp, o);
        }
    }
}

/* -------------------------------------------------- process wait objects */

static int pwo_find_pid(u32 pid)
{
    for (int i = 0; i < MAX_PROC_WAIT; i++) {
        if (s_pwo[i].used && s_pwo[i].pid == pid) {
            return i;
        }
    }
    return -1;
}

static void pwo_wake_all(ProcWaitObj *wo)
{
    sched_wake(wo);
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i] && g_procs[i]->sync_state) {
            SyncProc *sp = (SyncProc *)g_procs[i]->sync_state;
            sched_wake(&sp->wchan);
        }
    }
}

static void pwo_release(int idx)
{
    if (idx < 0 || idx >= MAX_PROC_WAIT || !s_pwo[idx].used) {
        return;
    }

    if (s_pwo[idx].refcount > 1) {
        s_pwo[idx].refcount--;
        return;
    }

    memset(&s_pwo[idx], 0, sizeof s_pwo[idx]);
}

static ProcHandle *proc_handle_of(SyncProc *sp, u64 h)
{
    if (!sp || h < H_PROC0 || h >= H_PROC_END || ((h - H_PROC0) & 3)) {
        return NULL;
    }

    u64 i = (h - H_PROC0) / 4;
    return i < H_PROC_MAX && sp->procs[i].used ? &sp->procs[i] : NULL;
}

static u64 proc_handle_alloc(int pwo_idx, u32 access)
{
    SyncProc *sp = sp_get();
    if (!sp) {
        return 0;
    }

    for (u32 i = 0; i < H_PROC_MAX; i++) {
        ProcHandle *ph = &sp->procs[i];
        if (ph->used) {
            continue;
        }

        u32 ser = ph->serial;
        memset(ph, 0, sizeof *ph);
        ph->serial = ser;
        ph->used = 1;
        ph->handles = 1;
        ph->pwo_idx = pwo_idx;
        ph->access = access;
        s_pwo[pwo_idx].refcount++;
        return H_PROC0 + 4ull * (u64)i;
    }
    {
        static int s_proc_full_logged;
        static u64 s_proc_full_tick;
        static u32 s_proc_full_sup;

        if (!s_proc_full_logged || g_ticks - s_proc_full_tick >= 5000u) {
            kprintf("sync32: process handle table full (%u)%s\n", H_PROC_MAX,
                    s_proc_full_sup ? " (rate-limited)" : "");
            s_proc_full_logged = 1;
            s_proc_full_tick = g_ticks;
            s_proc_full_sup = 0;
        } else {
            s_proc_full_sup++;
        }
    }
    return 0;
}

void sync_proc_attach(Process *p)
{
    if (!p) {
        return;
    }

    for (int i = 0; i < MAX_PROC_WAIT; i++) {
        if (s_pwo[i].used) {
            continue;
        }

        memset(&s_pwo[i], 0, sizeof s_pwo[i]);
        s_pwo[i].used = 1;
        s_pwo[i].pid = p->pid;
        s_pwo[i].exit_code = STILL_ACTIVE;
        s_pwo[i].refcount = 1;
        s_pwo[i].proc = p;
        return;
    }
    kprintf("sync32: ProcWaitObj pool full (%u)\n", MAX_PROC_WAIT);
}

void sync_proc_signal(Process *p, u32 code)
{
    if (!p) {
        return;
    }

    int idx = pwo_find_pid(p->pid);
    if (idx < 0) {
        return;
    }

    s_pwo[idx].exited = 1;
    s_pwo[idx].exit_code = code;
    s_pwo[idx].proc = NULL;
    pwo_wake_all(&s_pwo[idx]);
}

void sync_proc_detach(u32 pid)
{
    int idx = pwo_find_pid(pid);
    if (idx < 0) {
        return;
    }

    s_pwo[idx].proc = NULL;

    if (!s_pwo[idx].exited) {
        s_pwo[idx].exited = 1;
        s_pwo[idx].exit_code = 0;
        pwo_wake_all(&s_pwo[idx]);
    }

    pwo_release(idx);
}

u64 sync_make_proc_handle(Process *p)
{
    if (!p) {
        return 0;
    }

    int idx = pwo_find_pid(p->pid);
    if (idx < 0) {
        return 0;
    }

    return proc_handle_alloc(idx, PROCESS_ALL_ACCESS);
}

u64 sync_open_proc_handle_ex(u32 pid, u32 access)
{
    int idx = pwo_find_pid(pid);
    if (idx < 0 || s_pwo[idx].exited || !s_pwo[idx].proc || s_pwo[idx].proc->state != P_RUNNING) {
        return 0;
    }

    if (access & GENERIC_ALL) {
        access |= PROCESS_ALL_ACCESS;
    }

    return proc_handle_alloc(idx, access);
}

u64 sync_open_proc_handle(u32 pid) { return sync_open_proc_handle_ex(pid, PROCESS_ALL_ACCESS); }

u32 sync_proc_handle_access(u64 h)
{
    if (h == H_PROCESS) {
        return PROCESS_ALL_ACCESS;
    }

    ProcHandle *ph = proc_handle_of(sp_cur(), h);
    return ph ? ph->access : 0;
}

int sync_get_exit_code(u64 h, u32 *code)
{
    ProcHandle *ph = proc_handle_of(sp_cur(), h);
    if (!ph) {
        return 0;
    }

    ProcWaitObj *wo = &s_pwo[ph->pwo_idx];

    if (code) {
        *code = wo->exited ? wo->exit_code : STILL_ACTIVE;
    }

    return 1;
}

int sync_terminate_proc(u64 h, u32 code)
{
    ProcHandle *ph = proc_handle_of(sp_cur(), h);
    if (!ph) {
        return 0;
    }

    ProcWaitObj *wo = &s_pwo[ph->pwo_idx];
    if (wo->pid == g_proc->pid) {
        proc_exit(code);
    }

    if (!wo->exited && wo->proc && wo->proc->state == P_RUNNING) {
        proc_kill(wo->proc, code);
    }

    return 1;
}

u32 sync_get_proc_id(u64 h)
{
    ProcHandle *ph = proc_handle_of(sp_cur(), h);
    if (!ph) {
        return 0;
    }

    return s_pwo[ph->pwo_idx].pid;
}

void sync_proc_exit(Process *p)
{
    SyncProc *sp = p->sync_state;
    if (sp) {
        for (u32 i = 0; i < H_PROC_MAX; i++) {
            if (!sp->procs[i].used) {
                continue;
            }

            pwo_release(sp->procs[i].pwo_idx);
            sp->procs[i].used = 0;
        }
        pages_free(sp, SP_PAGES);
    }

    p->sync_state = NULL;
}

int sync_dup(u64 h)
{
    SyncProc *sp = sp_cur();

    ProcHandle *ph = proc_handle_of(sp, h);
    if (ph) {
        ph->handles++;
        return 1;
    }

    Obj *o = obj(sp, h, 0);
    if (!o) {
        return 0;
    }

    o->handles++;
    return 1;
}

u64 sync_dup_self_thread(void)
{
    Obj *o = obj_alloc(O_THREAD);
    if (!o) {
        return 0;
    }

    o->tid = proc_thread_id();
    o->code = STILL_ACTIVE;
    return handle_of(o);
}

int sync_close(u64 h)
{
    SyncProc *sp = sp_cur();

    ProcHandle *ph = proc_handle_of(sp, h);
    if (ph) {
        if (ph->handles > 1) {
            ph->handles--;
            return 1;
        }

        int idx = ph->pwo_idx;
        ph->used = 0;
        ph->serial++;
        sched_wake(&s_pwo[idx]);
        sched_wake(&sp->wchan);
        pwo_release(idx);
        return 1;
    }

    Obj *o = obj(sp, h, 0);
    if (!o) {
        return 0;
    }

    if (o->handles > 1) {
        o->handles--;
        return 1;
    }

    obj_free(sp, o);
    return 1;
}

/* ------------------------------------------------------------ waiting */

static u64 wait_fail(u32 e)
{
    w32_set_err(e);
    return WAIT_FAILED;
}

typedef struct WaitItem {
    Obj *o;
    ProcHandle *ph;
    u32 ser;
} WaitItem;

static int wait_item_ready(const WaitItem *it, u32 tid)
{
    if (it->o) {
        return ready(it->o, tid);
    }

    return s_pwo[it->ph->pwo_idx].exited != 0;
}

static int wait_item_take(WaitItem *it, u32 tid) { return it->o ? take(it->o, tid) : 0; }

/* The handles have been copied into the kernel (Windows captures them at the
   call too). Wait-all takes every object in one atomic step or none, so it
   never holds a part while blocked; duplicates make that ill-defined and are
   rejected like on Windows. */
static u64 wait_objs(const u64 *hs, u32 n, int all, u32 ms, int alertable)
{
    SyncProc *sp = sp_cur();
    WaitItem items[MAX_WAIT];
    u32 tid = proc_thread_id(), i, j;
    u64 end = deadline(ms);
    for (i = 0; i < n; i++) {
        items[i].o = obj(sp, hs[i], 0);

        items[i].ph = items[i].o ? NULL : proc_handle_of(sp, hs[i]);
        if (!items[i].o && !items[i].ph) {
            return wait_fail(ERROR_INVALID_HANDLE);
        }

        items[i].ser = items[i].o ? items[i].o->serial : items[i].ph->serial;
        for (j = 0; all && j < i; j++) {
            if ((items[i].o && items[j].o == items[i].o) ||
                (items[i].ph && items[j].ph == items[i].ph)) {
                return wait_fail(ERROR_INVALID_PARAMETER);
            }
        }
    }
    for (;;) {
        for (i = 0; i < n; i++) {
            u32 cur_ser = items[i].o ? items[i].o->serial : items[i].ph->serial;
            if (cur_ser != items[i].ser) {
                return wait_fail(ERROR_INVALID_HANDLE); /* closed meanwhile */
            }
        }

        if (all) {
            for (i = 0; i < n && wait_item_ready(&items[i], tid); i++) {
            }

            if (i == n) {
                int ab = -1;
                for (i = n; i-- > 0;) { /* reports the lowest abandoned index */
                    if (wait_item_take(&items[i], tid)) {
                        ab = (int)i;
                    }
                }
                return ab < 0 ? WAIT_OBJECT_0 : WAIT_ABANDONED_0 + (u32)ab;
            }
        } else {
            for (i = 0; i < n; i++) {
                if (wait_item_ready(&items[i], tid)) {
                    return (wait_item_take(&items[i], tid) ? WAIT_ABANDONED_0 : WAIT_OBJECT_0) + i;
                }
            }
        }

        if (alertable && drain_user_apcs()) {
            return WAIT_IO_COMPLETION;
        }

        u64 wake = end;
        for (i = 0; i < n; i++) {
            Obj *o = items[i].o;
            if (o && o->type == O_TIMER && !o->count && o->due_tick && o->due_tick < wake) {
                wake = o->due_tick;
            }
        }
        void *chan = (n == 1)
                         ? (items[0].o ? (void *)items[0].o : (void *)&s_pwo[items[0].ph->pwo_idx])
                         : (void *)&sp->wchan;

        if (n > 1) {
            sp->multi_waiters++;
        }

        int wres = block_until_ex(chan, wake, alertable);

        if (n > 1 && sp->multi_waiters) {
            sp->multi_waiters--;
        }

        if (alertable && g_thread->apc_count > 0 && drain_user_apcs()) {
            return WAIT_IO_COMPLETION;
        }

        if (!wres) {
            if (end != NEVER && g_ticks >= end) {
                return WAIT_TIMEOUT;
            }
        }
    }
}

u64 sync_poll_any(const u64 *hs, u32 n)
{
    if (!n || n > MAX_WAIT) {
        return wait_fail(ERROR_INVALID_PARAMETER);
    }

    return wait_objs(hs, n, 0, 0, 0);
}

int sync_block_msg_wait(const u64 *hs, u32 n, u64 timeout)
{
    SyncProc *sp = sp_get();
    if (!sp) {
        return sched_block((void *)&g_ticks, timeout ? timeout : 1);
    }

    for (u32 i = 0; i < n; i++) { /* a timer turns signalled without changed() */
        Obj *o = obj(sp, hs[i], O_TIMER);
        if (!o || o->count || !o->due_tick) {
            continue;
        }

        u64 d = o->due_tick > g_ticks ? o->due_tick - g_ticks : 1;
        if (!timeout || d < timeout) {
            timeout = d;
        }
    }
    sp->multi_waiters++;
    sp->msg_waiters++;
    int r = sched_block(&sp->wchan, timeout);

    if (sp->multi_waiters) {
        sp->multi_waiters--;
    }

    if (sp->msg_waiters) {
        sp->msg_waiters--;
    }

    return r;
}

void sync_wake_msg_waiters(struct Process *p)
{
    SyncProc *sp = p ? p->sync_state : NULL;
    if (sp && sp->msg_waiters) {
        sched_wake(&sp->wchan);
    }
}

u64 WaitForSingleObject(u64 *a) /* (h, ms) */ { return wait_objs(&a[0], 1, 0, (u32)a[1], 0); }

/* OpenThread(dwDesiredAccess, bInheritHandle, dwThreadId) */
u64 OpenThread(u64 *a)
{
    u32 tid = (u32)a[2];
    if (tid == proc_thread_id()) {
        return H_THREAD_SELF;
    }

    SyncProc *sp = sp_cur();
    for (u32 i = 0; i < MAX_OBJ; i++) {
        Obj *o = &sp->objs[i];
        if (o->type == O_THREAD && o->tid == tid && o->handles) {
            o->handles++;
            return SYNC_HANDLE0 + 4ull * i;
        }
    }
    return fail(ERROR_INVALID_PARAMETER);
}

u64 WaitForSingleObjectEx(u64 *a) /* (h, ms, alertable) */
{
    return wait_objs(&a[0], 1, 0, (u32)a[1], (u32)a[2] != 0);
}

static u64 wait_multiple(u64 *a, int alertable)
{
    u64 hs[MAX_WAIT];

    u32 n = (u32)a[0];
    if (!n || n > MAX_WAIT) {
        return wait_fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(a[1], 8ull * n, 0)) {
        return wait_fail(ERROR_NOACCESS);
    }

    memcpy(hs, (const void *)a[1], 8ull * n);
    return wait_objs(hs, n, (u32)a[2] != 0, (u32)a[3], alertable);
}

u64 WaitForMultipleObjects(u64 *a) /* (n, handles, waitAll, ms) */ { return wait_multiple(a, 0); }

u64 WaitForMultipleObjectsEx(u64 *a) /* (n, handles, waitAll, ms, alertable) */
{
    return wait_multiple(a, (u32)a[4] != 0);
}

u64 SleepEx(u64 *a)
{
    u32 ms = (u32)a[0];

    int alertable = (u32)a[1] != 0;
    if (alertable && drain_user_apcs()) {
        return WAIT_IO_COMPLETION;
    }

    if (!ms) {
        sched_yield();

        if (alertable && drain_user_apcs()) {
            return WAIT_IO_COMPLETION;
        }

        return 0;
    }

    u64 end = deadline(ms);
    for (;;) {
        if (alertable && drain_user_apcs()) {
            return WAIT_IO_COMPLETION;
        }

        if (!block_until_ex((void *)&g_ticks, end, alertable)) {
            break;
        }
    }

    if (alertable && drain_user_apcs()) {
        return WAIT_IO_COMPLETION;
    }

    return 0;
}

/* ------------------------------------------------- events, semaphores, mutexes */

static u64 create_event(u64 *a, int wide) /* (sa, manual, initial, name) */
{
    int existed = 0;

    Obj *o = obj_create(a[0], a[3], wide, O_EVENT, &existed);
    if (!o) {
        return 0;
    }

    if (!existed) {
        o->manual = (u32)a[1] != 0;
        o->count = (u32)a[2] != 0;
    }

    return handle_of(o);
}
u64 CreateEventA(u64 *a) { return create_event(a, 0); }
u64 CreateEventW(u64 *a) { return create_event(a, 1); }

static u64 create_event_ex(u64 *a, int wide) /* (sa, name, flags, access) */
{
    u32 fl = (u32)a[2];
    u64 b[4] = {a[0], (fl & CREATE_EVENT_MANUAL_RESET) != 0, (fl & CREATE_EVENT_INITIAL_SET) != 0,
                a[1]};
    return create_event(b, wide);
}
u64 CreateEventExA(u64 *a) { return create_event_ex(a, 0); }
u64 CreateEventExW(u64 *a) { return create_event_ex(a, 1); }
u64 OpenEventA(u64 *a) { return open_named_obj(a, 0, O_EVENT); }
u64 OpenEventW(u64 *a) { return open_named_obj(a, 1, O_EVENT); }

static u64 set_event(u64 h, u32 state)
{
    SyncProc *sp = sp_cur();

    Obj *o = obj(sp, h, O_EVENT);
    if (!o) {
        return fail(ERROR_INVALID_HANDLE);
    }

    o->count = state;

    if (state) {
        changed(sp, o);
    }

    return 1;
}
u64 SetEvent(u64 *a) { return set_event(a[0], 1); }

int sync_event_set(Process *p, u64 h)
{
    SyncProc *sp = p->sync_state;

    Obj *o = obj(sp, h, O_EVENT);
    if (!o) {
        return 0;
    }

    o->count = 1;
    changed(sp, o);
    return 1;
}
u64 ResetEvent(u64 *a) { return set_event(a[0], 0); }

static u64 create_sem(u64 *a, int wide) /* (sa, initial, maximum, name) */
{
    i32 init = (i32)a[1], max = (i32)a[2];
    int existed = 0;
    Obj *o;

    if (max <= 0 || init < 0 || init > max) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!(o = obj_create(a[0], a[3], wide, O_SEM, &existed))) {
        return 0;
    }

    if (!existed) {
        o->count = (u32)init;
        o->max = (u32)max;
    }

    return handle_of(o);
}
u64 CreateSemaphoreA(u64 *a) { return create_sem(a, 0); }
u64 CreateSemaphoreW(u64 *a) { return create_sem(a, 1); }
u64 CreateSemaphoreExA(u64 *a) { return create_sem(a, 0); }
u64 CreateSemaphoreExW(u64 *a) { return create_sem(a, 1); }
u64 OpenSemaphoreA(u64 *a) { return open_named_obj(a, 0, O_SEM); }

/* ReleaseSemaphore(h, n, &prev): a release beyond the maximum changes
   nothing and writes nothing. */
u64 ReleaseSemaphore(u64 *a)
{
    SyncProc *sp = sp_cur();
    Obj *o = obj(sp, a[0], O_SEM);
    i32 n = (i32)a[1];

    if (!o) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (n <= 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (a[2] && !uok(a[2], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if ((u64)o->count + (u32)n > o->max) {
        return fail(ERROR_TOO_MANY_POSTS);
    }

    if (a[2]) {
        *(u32 *)a[2] = o->count;
    }

    o->count += (u32)n;
    changed(sp, o);
    return 1;
}

static u64 create_mutex(u64 *a, int wide) /* (sa, initialOwner, name) */
{
    int existed = 0;

    Obj *o = obj_create(a[0], a[2], wide, O_MUTEX, &existed);
    if (!o) {
        return 0;
    }

    if (!existed && (u32)a[1]) {
        o->owner = proc_thread_id();
        o->count = 1;
    }

    return handle_of(o);
}
u64 CreateMutexA(u64 *a) { return create_mutex(a, 0); }
u64 CreateMutexW(u64 *a) { return create_mutex(a, 1); }
static u64 create_mutex_ex(u64 *a, int wide) /* (sa, name, flags, access) */
{
    u64 b[3] = {a[0], ((u32)a[2] & CREATE_MUTEX_INITIAL_OWNER) != 0, a[1]};
    return create_mutex(b, wide);
}
u64 CreateMutexExA(u64 *a) { return create_mutex_ex(a, 0); }
u64 CreateMutexExW(u64 *a) { return create_mutex_ex(a, 1); }
u64 OpenMutexA(u64 *a) { return open_named_obj(a, 0, O_MUTEX); }
u64 OpenMutexW(u64 *a) { return open_named_obj(a, 1, O_MUTEX); }

u64 ReleaseMutex(u64 *a)
{
    SyncProc *sp = sp_cur();

    Obj *o = obj(sp, a[0], O_MUTEX);
    if (!o) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (o->owner != proc_thread_id()) {
        return fail(ERROR_NOT_OWNER);
    }

    if (--o->count == 0) {
        o->owner = 0;
        changed(sp, o);
    }

    return 1;
}

/* Dispatch SignalObjectAndWait's signal step on the handle's actual sync type. */
int sync_signal_object(u64 h)
{
    SyncProc *sp = sp_cur();

    Obj *o = obj(sp, h, 0);
    if (!o) {
        w32_set_err(ERROR_INVALID_HANDLE);
        return 0;
    }

    if (o->type == O_EVENT) {
        o->count = 1;
        changed(sp, o);
        return 1;
    }

    if (o->type == O_MUTEX) {
        if (o->owner != proc_thread_id()) {
            w32_set_err(ERROR_NOT_OWNER);
            return 0;
        }

        if (--o->count == 0) {
            o->owner = 0;
            changed(sp, o);
        }

        return 1;
    }

    if (o->type == O_SEM) {
        if ((u64)o->count + 1ull > o->max) {
            w32_set_err(ERROR_TOO_MANY_POSTS);
            return 0;
        }

        o->count++;
        changed(sp, o);
        return 1;
    }

    w32_set_err(ERROR_INVALID_HANDLE);
    return 0;
}

static u64 create_timer(u64 sa, u64 manual, u64 name, int wide)
{
    int existed = 0;

    Obj *o = obj_create(sa, name, wide, O_TIMER, &existed);
    if (!o) {
        return 0;
    }

    if (!existed) {
        o->manual = (u32)manual != 0;
    }

    return handle_of(o);
}
u64 CreateWaitableTimerA(u64 *a) { return create_timer(a[0], a[1], a[2], 0); }
u64 CreateWaitableTimerW(u64 *a) { return create_timer(a[0], a[1], a[2], 1); }
u64 CreateWaitableTimerExW(u64 *a) { return create_timer(a[0], ((u32)a[2] & 1) != 0, a[1], 1); }

/* SetWaitableTimer(hTimer, pDueTime, lPeriod, pfnCompletion, lpArg, fResume) */
u64 SetWaitableTimer(u64 *a)
{
    SyncProc *sp = sp_cur();

    Obj *o = obj(sp, a[0], O_TIMER);
    if (!o) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (!uok(a[1], 8, 0)) {
        return fail(ERROR_NOACCESS);
    }

    i64 due = *(const i64 *)a[1];

    i32 period = (i32)a[2];
    if (period < 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    o->period_ticks = period ? (u32)(((u64)period * HZ + 999) / 1000) : 0;

    if (due < 0) {
        u64 ms = (u64)(-due) / 10000ull;

        u64 dt = (ms * HZ + 999) / 1000;
        if (!dt) {
            o->count = 1;
            o->due_tick = o->period_ticks ? g_ticks + o->period_ticks : 0;
        } else {
            o->count = 0;
            o->due_tick = g_ticks + dt;
        }
    } else {
        o->count = 1;
        o->due_tick = o->period_ticks ? g_ticks + o->period_ticks : 0;
    }

    changed(sp, o);
    return 1;
}

/* SetWaitableTimerEx(hTimer, pDueTime, lPeriod, pfnCompletion, lpArg, WakeContext, TolerableDelay)
 */
u64 SetWaitableTimerEx(u64 *a)
{
    u64 b[6] = {a[0], a[1], a[2], a[3], a[4], 0};
    return SetWaitableTimer(b);
}

u64 CancelWaitableTimer(u64 *a)
{
    Obj *o = obj(sp_cur(), a[0], O_TIMER);
    if (!o) {
        return fail(ERROR_INVALID_HANDLE);
    }

    o->due_tick = 0;
    o->period_ticks = 0;
    return 1;
}

/* ------------------------------------------------------------ threads */

/* CreateThread(sa, stackSize, start, param, flags, &tid). The new thread
   cannot run before this returns (kernel code is not preempted and
   proc_thread_create does not block), so its Obj is complete before
   sync_thread_exit can look for it. */
u64 CreateThread(u64 *a)
{
    Obj *o;
    u32 tid;

    if ((a[0] && !uok(a[0], SA_SIZE, 0)) || (a[5] && !uok(a[5], 4, 1))) {
        return fail(ERROR_NOACCESS);
    }

    if (a[1] > STACK_LIMIT || !(o = obj_alloc(O_THREAD))) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    tid = proc_thread_create(a[2], a[3], a[1], ((u32)a[4] & CREATE_SUSPENDED) != 0);
    if (!tid) {
        obj_free(sp_cur(), o);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    o->tid = tid;
    o->code = STILL_ACTIVE;

    if (a[5]) {
        *(u32 *)a[5] = tid;
    }

    return handle_of(o);
}

u64 CreateRemoteThread(u64 *a)
{
    if (a[0] != H_PROCESS) {
        return fail(ERROR_NOT_SUPPORTED);
    }

    u64 ta[6] = {a[1], a[2], a[3], a[4], a[5], a[6]};
    return CreateThread(ta);
}

u64 CreateRemoteThreadEx(u64 *a)
{
    if (a[0] != H_PROCESS) {
        return fail(ERROR_NOT_SUPPORTED);
    }

    u64 ta[6] = {a[1], a[2], a[3], a[4], a[5], a[7]};
    return CreateThread(ta);
}

u64 ExitThread(u64 *a) { proc_thread_exit((u32)a[0]); }
u64 FreeLibraryAndExitThread(u64 *a) { proc_thread_exit((u32)a[1]); }

u64 SwitchToThread(u64 *a)
{
    (void)a;

    if (sched_yield_other()) {
        return 1;
    }

    /* No other runnable thread is waiting. Pause briefly outside the BKL so
       spinning user thread pools (e.g. SwiftShader/marl) do not serialize all
       CPUs on bkl_lock. */
    bkl_unlock();
    _enable();
    for (int i = 0; i < 256; i++) {
        _mm_pause();
    }
    _disable();
    bkl_lock();
    return 0;
}

/* Thread object behind h. For GetCurrentThread() *self is set and the result
   is the calling thread's object if it has one (else NULL); for anything
   else that is not a thread handle: NULL with ERROR_INVALID_HANDLE. */
static Obj *thread_of(u64 h, int *self)
{
    SyncProc *sp = sp_cur();

    *self = h == H_THREAD_SELF;
    if (!*self) {
        Obj *o = obj(sp, h, O_THREAD);
        if (!o) {
            w32_set_err(ERROR_INVALID_HANDLE);
        }

        return o;
    }

    for (u32 i = 0; sp && i < MAX_OBJ; i++) {
        if (sp->objs[i].type == O_THREAD && sp->objs[i].tid == proc_thread_id() &&
            !sp->objs[i].done) {
            return &sp->objs[i];
        }
    }
    return NULL;
}

u64 GetExitCodeThread(u64 *a) /* (h, &code) */
{
    int self;

    ProcHandle *ph = proc_handle_of(sp_cur(), a[0]);
    if (ph) {
        if (!uok(a[1], 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        ProcWaitObj *pw = &s_pwo[ph->pwo_idx];
        *(u32 *)a[1] = pw->exited ? pw->exit_code : STILL_ACTIVE;
        return 1;
    }

    Obj *o = thread_of(a[0], &self);
    if (!o && !self) {
        return 0;
    }

    if (!uok(a[1], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    *(u32 *)a[1] = self ? STILL_ACTIVE : o->code;
    return 1;
}

static Thread *sched_thread_of(Obj *o, int self)
{
    if (self) {
        return g_thread;
    }

    return (o && !o->done) ? proc_thread_by_tid(o->tid) : NULL;
}

u64 ResumeThread(u64 *a)
{
    int self;

    if (proc_handle_of(sp_cur(), a[0])) {
        return 0;
    }

    Obj *o = thread_of(a[0], &self);
    if (!o && !self) {
        return 0xFFFFFFFFu;
    }

    if (!self && o->done) {
        return 0;
    }

    Thread *t = sched_thread_of(o, self);
    if (!t) {
        return 0;
    }

    int prev = sched_thread_resume(t);
    return prev < 0 ? 0u : (u64)(u32)prev;
}

u64 SuspendThread(u64 *a)
{
    int self;

    Obj *o = thread_of(a[0], &self);
    if (!o && !self) {
        return 0xFFFFFFFFu;
    }

    Thread *t = sched_thread_of(o, self);
    if (!t) {
        return fail_u32(ERROR_INVALID_HANDLE);
    }

    int prev = sched_thread_suspend(t);
    if (prev < 0) {
        return fail_u32(ERROR_SIGNAL_REFUSED);
    }

    return (u64)(u32)prev;
}

u64 QueueUserAPC(u64 *a) /* (pfnAPC, hThread, dwData) */
{
    u64 fn = a[0];
    u64 h = a[1];
    u64 arg = a[2];
    int self;

    Obj *o = thread_of(h, &self);
    if (!o && !self) {
        return 0;
    }

    Thread *t = sched_thread_of(o, self);
    if (!t) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (!fn) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (t->apc_count >= ARRAY_LEN(t->apc_q)) {
        static int s_apc_full_logged;
        static u64 s_apc_full_tick;
        static u32 s_apc_full_sup;

        if (!s_apc_full_logged || g_ticks - s_apc_full_tick >= 5000u) {
            kprintf("sync32: thread %u APC queue full (%u)%s\n", t->tid, (u32)ARRAY_LEN(t->apc_q),
                    s_apc_full_sup ? " (rate-limited)" : "");
            s_apc_full_logged = 1;
            s_apc_full_tick = g_ticks;
            s_apc_full_sup = 0;
        } else {
            s_apc_full_sup++;
        }

        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    t->apc_q[t->apc_tail].fn = fn;
    t->apc_q[t->apc_tail].arg = arg;
    t->apc_tail = (u8)((t->apc_tail + 1u) & 31u);
    t->apc_count++;
    sched_wake_alertable(t);
    return 1;
}

/* Map Win32 normal-class thread priority (-15, -2..2, +15) to scheduler
   priority level (1..15, PRIO_NORMAL = 8) and back. */
static int w32_prio_to_sched(i32 p)
{
    if (p == THREAD_PRIORITY_IDLE) {
        return 1;
    }

    if (p == THREAD_PRIORITY_TIME_CRITICAL) {
        return 15;
    }

    return PRIO_NORMAL + p;
}

static i32 sched_prio_to_w32(int lv)
{
    if (lv <= 1) {
        return THREAD_PRIORITY_IDLE;
    }

    if (lv >= 15) {
        return THREAD_PRIORITY_TIME_CRITICAL;
    }

    return lv - PRIO_NORMAL;
}

Thread *sync_thread_of(u64 h)
{
    int self;

    Obj *o = thread_of(h, &self);
    if (!o && !self) {
        return NULL;
    }

    return sched_thread_of(o, self);
}
u64 GetThreadPriority(u64 *a)
{
    int self;

    Obj *o = thread_of(a[0], &self);
    if (!o && !self) {
        return THREAD_PRIO_ERROR;
    }

    Thread *t = sched_thread_of(o, self);
    if (t) {
        return (u32)sched_prio_to_w32(sched_get_prio(t));
    }

    return o ? (u32)o->prio : 0;
}

u64 SetThreadPriority(u64 *a) /* (h, prio) */
{
    int self;
    Obj *o = thread_of(a[0], &self);
    i32 p = (i32)a[1];

    if (!o && !self) {
        return 0;
    }

    if (p == BG_BEGIN || p == BG_END) { /* allowed for the calling thread only */
        return self || o->tid == proc_thread_id() ? 1 : fail(ERROR_INVALID_PARAMETER);
    }

    if ((p < THREAD_PRIORITY_LOWEST || p > THREAD_PRIORITY_HIGHEST) && p != THREAD_PRIORITY_IDLE &&
        p != THREAD_PRIORITY_TIME_CRITICAL) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (o) {
        o->prio = p;
    }

    Thread *t = sched_thread_of(o, self);
    if (t) {
        sched_set_prio(t, w32_prio_to_sched(p));
    }

    return 1;
}

u64 SetThreadAffinityMask(u64 *a) /* (h, mask) */
{
    int self, n = cpu_count();
    u64 all = n >= 64 ? ~0ull : n <= 1 ? 1 : (1ull << n) - 1;

    Obj *o = thread_of(a[0], &self);
    if (!o && !self) {
        return 0;
    }

    if (!a[1] || (a[1] & ~all)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    Thread *t = sched_thread_of(o, self);
    u64 prev = t ? (sched_get_affinity(t) & all) : all;

    if (t) {
        sched_set_affinity(t, a[1]);
    }

    return prev;
}

u64 GetThreadId(u64 *a)
{
    int self;

    Obj *o = thread_of(a[0], &self);
    if (!o && !self) {
        return 0;
    }

    return self ? proc_thread_id() : o->tid;
}

u64 SetThreadIdealProcessor(u64 *a) /* (hThread, dwIdealProcessor) */
{
    int self;

    Obj *o = thread_of(a[0], &self);
    if (!o && !self) {
        return 0xFFFFFFFFu;
    }

    u32 cpu = (u32)a[1];
    if (cpu != MAXIMUM_PROCESSORS && cpu >= (u32)cpu_count()) {
        w32_set_err(ERROR_INVALID_PARAMETER);
        return 0xFFFFFFFFu;
    }

    return 0;
}

/* GetThreadContext(hThread, LPCONTEXT): fills x64 CONTEXT (0x4D0 bytes) with the
   thread's last saved ring-3 RIP/RSP and standard user segment/flag state. */
u64 GetThreadContext(u64 *a)
{
    int self;

    Obj *o = thread_of(a[0], &self);
    if (!o && !self) {
        return 0;
    }

    if (!a[1] || !w32_uok(a[1], sizeof(WinContext), 1)) {
        return fail(ERROR_NOACCESS);
    }

    Thread *t = sched_thread_of(o, self);
    u32 flags = *(const u32 *)(a[1] + 0x30);
    u8 *ctx = (u8 *)a[1];
    memset(ctx, 0, sizeof(WinContext));
    *(u32 *)(ctx + 0x30) = flags;         /* ContextFlags */
    *(u32 *)(ctx + 0x34) = INITIAL_MXCSR; /* MxCsr */
    *(u16 *)(ctx + 0x38) = 0x33u;         /* SegCs */
    *(u16 *)(ctx + 0x42) = 0x2Bu;         /* SegSs */
    *(u32 *)(ctx + 0x44) = 0x202u;        /* EFlags */

    if (t) {
        *(u64 *)(ctx + 0x98) = t->user_rsp; /* Rsp */
        *(u64 *)(ctx + 0xF8) = t->user_rip; /* Rip */
    }

    return 1;
}

u64 SetThreadContext(u64 *a)
{
    int self;

    Obj *o = thread_of(a[0], &self);
    if (!o && !self) {
        return 0;
    }

    if (!a[1] || !w32_uok(a[1], sizeof(WinContext), 0)) {
        return fail(ERROR_NOACCESS);
    }

    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

/* ------------------------------------------------------------------ TLS */

/* Only the TLS_MINIMUM_AVAILABLE slots in the TEB exist (no expansion slots). */
static u64 *tls_slot(u64 teb, u32 i)
{
    u64 p = teb + TEB_TLS + 8ull * i;
    return uok(p, 8, 1) ? (u64 *)p : NULL;
}

/* Zero slot i in every living thread of the process, so that a slot always
   reads 0 when TlsAlloc hands it out (TlsSetValue does not check that a
   slot is allocated, so even a free slot may have been written). */
static void tls_zero_all(u32 i)
{
    u64 tebs[MAX_PROC_THREADS];
    int n = proc_thread_tebs(tebs, MAX_PROC_THREADS);
    for (int k = 0; k < n && k < MAX_PROC_THREADS; k++) {
        if (IS_WOW64) {
            u64 p = tebs[k] + TEB32_TLS + 4ull * i;
            if (uok(p, 4, 1)) {
                *(u32 *)p = 0;
            }
        } else {
            u64 *s = tls_slot(tebs[k], i);
            if (s) {
                *s = 0;
            }
        }
    }
}

/* Zero expansion slot e in every living thread that has allocated TlsExpansionSlots. */
static void tls_exp_zero_all(u32 e)
{
    u64 tebs[MAX_PROC_THREADS];
    int n = proc_thread_tebs(tebs, MAX_PROC_THREADS);
    for (int k = 0; k < n && k < MAX_PROC_THREADS; k++) {
        if (IS_WOW64) {
            u64 p = tebs[k] + TEB32_TLS_EXP;
            if (!uok(p, 4, 0)) {
                continue;
            }

            u32 exp32 = *(const u32 *)p;
            if (exp32 && uok(WOW64_BASE + exp32 + 4ull * e, 4, 1)) {
                *(u32 *)(WOW64_BASE + exp32 + 4ull * e) = 0;
            }
        } else {
            u64 p = tebs[k] + TEB_TLS_EXP;
            if (!uok(p, 8, 0)) {
                continue;
            }

            u64 exp = *(const u64 *)p;
            if (exp && uok(exp + 8ull * e, 8, 1)) {
                *(u64 *)(exp + 8ull * e) = 0;
            }
        }
    }
}

u64 TlsAlloc(u64 *a)
{
    SyncProc *sp = sp_get();
    if (!sp) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return TLS_OUT_OF_INDEXES;
    }

    for (u32 i = 0; i < TLS_SLOTS; i++) {
        if (sp->tls >> i & 1) {
            continue;
        }

        sp->tls |= 1ull << i;
        tls_zero_all(i);
        return i;
    }
    for (u32 e = 0; e < TLS_EXP_SLOTS; e++) {
        if (sp->tls_exp_mask[e >> 6] >> (e & 63) & 1) {
            continue;
        }

        sp->tls_exp_mask[e >> 6] |= 1ull << (e & 63);
        tls_exp_zero_all(e);
        return TLS_SLOTS + e;
    }
    w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
    return TLS_OUT_OF_INDEXES;
}

u64 TlsFree(u64 *a)
{
    SyncProc *sp = sp_cur();

    u32 i = (u32)a[0];
    if (!sp || i >= TLS_TOTAL_SLOTS) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (i < TLS_SLOTS) {
        if (!(sp->tls >> i & 1)) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        sp->tls &= ~(1ull << i);
        tls_zero_all(i);
        return 1;
    }

    u32 e = i - TLS_SLOTS;
    if (!(sp->tls_exp_mask[e >> 6] >> (e & 63) & 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    sp->tls_exp_mask[e >> 6] &= ~(1ull << (e & 63));
    tls_exp_zero_all(e);
    return 1;
}

/* ------------------------------------------------------------------ FLS */

static u64 *fls_slot(u64 teb, u32 i)
{
    u64 p = teb + TEB_FLS_SLOTS + 8ull * i;
    return uok(p, 8, 1) ? (u64 *)p : NULL;
}

static void fls_zero_all(u32 i)
{
    u64 tebs[MAX_PROC_THREADS];
    int n = proc_thread_tebs(tebs, MAX_PROC_THREADS);
    for (int k = 0; k < n && k < MAX_PROC_THREADS; k++) {
        if (IS_WOW64) {
            u64 p = tebs[k] + TEB32_FLS_SLOTS + 4ull * i;
            if (uok(p, 4, 1)) {
                *(u32 *)p = 0;
            }
        } else {
            u64 *s = fls_slot(tebs[k], i);
            if (s) {
                *s = 0;
            }
        }
    }
}

static void fls_sync_mask(u64 mask)
{
    if (uok(INFO_FLS_MASK, 8, 1)) {
        *(u64 *)INFO_FLS_MASK = mask;
    }
}

u64 FlsAlloc(u64 *a) /* (lpCallback) */
{
    SyncProc *sp = sp_get();
    for (u32 i = 0; sp && i < FLS_SLOTS; i++) {
        if (sp->fls_mask >> i & 1) {
            continue;
        }

        sp->fls_mask |= 1ull << i;
        sp->fls_cb[i] = a[0];
        fls_zero_all(i);
        fls_sync_mask(sp->fls_mask);
        return i;
    }
    w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
    return FLS_OUT_OF_INDEXES;
}

u64 FlsFree(u64 *a)
{
    SyncProc *sp = sp_cur();

    u32 i = (u32)a[0];
    if (!sp || i >= FLS_SLOTS || !(sp->fls_mask >> i & 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 cb = sp->fls_cb[i];
    u64 val = 0;

    if (IS_WOW64) {
        u64 p = proc_teb() + TEB32_FLS_SLOTS + 4ull * i;
        if (uok(p, 4, 0)) {
            val = *(const u32 *)p;
        }
    } else {
        u64 *cur = fls_slot(proc_teb(), i);
        val = cur ? *cur : 0;
    }

    sp->fls_mask &= ~(1ull << i);
    sp->fls_cb[i] = 0;
    fls_zero_all(i);
    fls_sync_mask(sp->fls_mask);

    if (cb && val) {
        user_call(cb, val, 0, 0, 0);
    }

    return 1;
}

void sync_thread_fls_exit(void)
{
    SyncProc *sp = sp_cur();
    u64 teb = proc_teb();

    if (sp) {
        for (u32 i = 0; i < FLS_SLOTS; i++) {
            if (!(sp->fls_mask >> i & 1)) {
                continue;
            }

            u64 cb = sp->fls_cb[i];
            u64 val = 0;

            if (IS_WOW64) {
                u64 p = teb + TEB32_FLS_SLOTS + 4ull * i;
                if (uok(p, 4, 1)) {
                    val = *(u32 *)p;
                    *(u32 *)p = 0;
                }
            } else {
                u64 *s = fls_slot(teb, i);
                val = s ? *s : 0;

                if (s) {
                    *s = 0;
                }
            }

            if (cb && val) {
                user_call(cb, val, 0, 0, 0);
            }
        }
    }

    /* Free per-thread TLS expansion array allocated in user mode, if any. */
    if (IS_WOW64) {
        if (uok(teb + TEB32_TLS_EXP, 4, 1)) {
            u32 exp32 = *(u32 *)(teb + TEB32_TLS_EXP);
            if (exp32) {
                *(u32 *)(teb + TEB32_TLS_EXP) = 0;
                w32_vfree(WOW64_BASE + exp32);
            }
        }
    } else if (uok(teb + TEB_TLS_EXP, 8, 1)) {
        u64 exp = *(u64 *)(teb + TEB_TLS_EXP);
        if (exp) {
            *(u64 *)(teb + TEB_TLS_EXP) = 0;
            w32_vfree(exp);
        }
    }
}

/* --------------------------------------------------- WaitOnAddress API */

static u64 addr_load_atomic(u64 addr, u64 sz)
{
    if (sz == 1) {
        return *(const volatile u8 *)addr;
    }

    if (sz == 2) {
        return *(const volatile u16 *)addr;
    }

    if (sz == 4) {
        return *(const volatile u32 *)addr;
    }

    return *(const volatile u64 *)addr;
}

/* WaitOnAddress(Address, CompareAddress, AddressSize, dwMilliseconds) */
u64 WaitOnAddress(u64 *a)
{
    u64 addr = a[0], cmp = a[1], sz = a[2];
    u64 end = deadline((u32)a[3]);

    if (sz != 1 && sz != 2 && sz != 4 && sz != 8) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(cmp, sz, 0)) {
        return fail(ERROR_NOACCESS);
    }

    u64 cmp_val = addr_load_atomic(cmp, sz); /* copy compare value once (RULES 3.3) */
    for (;;) {
        if (!uok(addr, sz, 0)) {
            return fail(ERROR_NOACCESS);
        }

        if (addr_load_atomic(addr, sz) != cmp_val) {
            return 1;
        }

        if (!block_until(uchan(addr), end)) {
            w32_set_err(ERROR_TIMEOUT);
            return 0;
        }
    }
}

u64 WakeByAddressSingle(u64 *a)
{
    if (a[0]) {
        sched_wake_one(uchan(a[0]));
    }

    return 0;
}

u64 WakeByAddressAll(u64 *a)
{
    if (a[0]) {
        sched_wake(uchan(a[0]));
    }

    return 0;
}
