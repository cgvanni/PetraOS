/* file32.c -- the file functions of kernel32.dll: open, read, write, attributes, search, pipes.
 *
 * Known gaps:
 *   - `file32_pipe_get_peer_pid()` (backing `GetNamedPipeClientProcessId` /
 *     `GetNamedPipeServerProcessId`) supports named pipes (`NamedPipeInst`);
 *     anonymous pipes (`CreatePipe`) return `ERROR_INVALID_HANDLE`.
 *   - Byte-range file locks cap at 128 per process / 512 global active locks
 *     and 16 per process / 64 global pending overlapped locks.
 *   - IOCP packets (`IocpPkt` in `win32_iocp.c`) do not carry an NTSTATUS
 *     field (preexisting limitation shared with async pipes), so cancelled
 *     overlapped locks dequeue as TRUE from `GetQueuedCompletionStatus` with
 *     `STATUS_CANCELLED` stored in `OVERLAPPED.Internal`.
 *   - Blocking `LockFileEx` on a non-overlapped handle that conflicts solely
 *     with a lock on the same handle returns `ERROR_LOCK_VIOLATION` when the
 *     process has only one thread instead of deadlocking.
 *   - 32-bit overlapped pipe ReadFile/WriteFile still stages OVERLAPPED in TEB
 *     scratch (`wow64.c`), so 32-bit `GetOverlappedResult`/`CancelIoEx` match
 *     pending file locks by real 32-bit OVERLAPPED address but not pending pipe
 *     reads.
 *   - `MoveFileWithProgressA`/`W` and `CopyFileExW` ignore `lpProgressRoutine`
 *     and `lpData` (no progress callbacks are invoked).
 */
#include "file32_int.h"
#include "sync.h"
u64 SetEvent(u64 *a);
u64 ResetEvent(u64 *a);
int iocp_post_proc(struct Process *p, u64 port, u32 bytes, u64 key, u64 ov);

#define MAX_PIPE               1536
#define MAX_KPIPES             MAX_PIPE
#define MAX_NPIPES             512
#define MAX_DIR_WATCH          512
#define MAX_DIR_WATCH_PER_PROC 256
#define MAX_DIR_QUEUES         512
#define DW_QUEUE_CAP           16
#define DW_REL_MAX             VFS_PATH
#define PIPE_PAGES             16 /* 64 KB ring buffer per pipe      */
#define PIPE_CAP               (PIPE_PAGES * PAGE_SIZE)
#define ZC_BYTES               (8ull << 20) /* read straight into user pages: per file system call */

#define ERROR_NOT_READY       21
#define ERROR_FILE_EXISTS     80
#define ERROR_BAD_EXE_FORMAT  193
#define ERROR_PIPE_LISTENING  536
#define ERROR_REQUEST_ABORTED 1235

#define FILE_WRITE_DATA  0x2u
#define FILE_APPEND_DATA 0x4u
#define WRITE_ACCESS \
    (GENERIC_WRITE | GENERIC_ALL | 0x10000u /*DELETE*/ | FILE_WRITE_DATA | FILE_APPEND_DATA)
#define INVALID_ATTRS 0xFFFFFFFFull

typedef struct PendPipeRd {
    u8 active;
    Process *proc;
    PipeEnd *pe;
    u32 pe_serial;
    u64 buf;
    u32 len;
    u64 ov;
    u64 ev;
} PendPipeRd;

typedef struct PendPipeWr {
    u8 active;
    Process *proc;
    PipeEnd *pe;
    u32 pe_serial;
    u64 buf;
    u32 len;
    u32 done;
    u64 ov;
    u64 ev;
} PendPipeWr;

#define MAX_PIPE_PEND_WR 8

/* Global cross-process refcounted anonymous pipe buffer. */
typedef struct KernelPipe {
    u8 used;
    u8 detached;     /* 1: server disconnected this named pipe session */
    u8 private_data; /* 1: a process that had read protected content wrote into it */
    u8 pend_wr_cnt;  /* active entries in pend_wr[0..pend_wr_cnt-1] */
    u8 *buf;         /* PIPE_PAGES pages, freed when readers==0 && writers==0 */
    u32 rd, wr, len, cap;
    u32 readers, writers; /* open handle refcounts across all processes */
    u32 ov_wait;          /* wait channel for GetOverlappedResult(..., bWait) */
    u32 npipe_gen;        /* NamedPipeInst.gen when attached (0 for anonymous) */
    u16 pcon_in_slot1;    /* ConPTY input pipe slot+1, 0 = none (CON-8) */
    u32 pcon_in_gen;      /* ConPTY generation for pcon_in_slot1 */
    PendPipeRd pend_rd;
    PendPipeWr pend_wr[MAX_PIPE_PEND_WR];
} KernelPipe;

static KernelPipe s_kpipes[MAX_KPIPES];

/* Protected content can reach a program through the pipe of a command that read it. This does not
   block the reader; PetraPipePeerPrivacy tells it, and it tells the next pipe. */
static void pipe_note_write(KernelPipe *kp)
{
    if (g_proc && (g_proc->net_blocked || g_proc->pipe_private)) {
        kp->private_data = 1;
    }
}
static void pipe_note_read(const KernelPipe *kp, Process *reader)
{
    if (kp->private_data && !kp->npipe_gen && reader) {
        reader->pipe_private = 1;
    }
}

typedef struct NamedPipeInst {
    u8 used;
    u8 connected;
    u8 client_net_blocked;          /* 1 if connected client is privacy-tainted or sandboxed */
    u32 server_pid;                 /* PID of process that created the named pipe */
    u32 client_pid;                 /* PID of connected client (0 if none) */
    u32 client_tx_id;               /* >0 if connected client belongs to a tx sandbox */
    char client_privacy_reason[64]; /* privacy path reason from client */
    u32 inst_id;                    /* unique per CreateNamedPipe instance (FS-1) */
    u32 server_open;                /* open server PipeEnd refcount across all gens */
    u32 client_open;                /* open client refcount for current generation */
    u32 gen;                        /* monotonic generation; bumped on create & disconnect */
    int kp_c2s;                     /* client writes, server reads */
    int kp_s2c;                     /* server writes, client reads */
    u32 conn_wait;
    u64 ov_addr;
    u64 ov_event;
    PipeEnd *ov_pe;
    u32 ov_pe_serial;
    Process *ov_proc;
    char name[160];
} NamedPipeInst;

static NamedPipeInst s_npipes[MAX_NPIPES];
static u32 s_npipe_inst_id;

/* FS-6: shared open-file position for duplicated / inherited file handles. */
#define MAX_SHARED_POS 512
typedef struct SharedFilePos {
    u32 refs;
    u64 pos;
} SharedFilePos;
static SharedFilePos s_shared_pos[MAX_SHARED_POS];

static u64 ofile_pos_get(const OFile *f)
{
    if (f->spos_idx > 0 && f->spos_idx <= MAX_SHARED_POS && s_shared_pos[f->spos_idx - 1].refs) {
        return s_shared_pos[f->spos_idx - 1].pos;
    }

    return f->pos;
}

static void ofile_pos_set(OFile *f, u64 pos)
{
    f->pos = pos;

    if (f->spos_idx > 0 && f->spos_idx <= MAX_SHARED_POS && s_shared_pos[f->spos_idx - 1].refs) {
        s_shared_pos[f->spos_idx - 1].pos = pos;
    }
}

static int ofile_spos_share(OFile *pf)
{
    if (pf->spos_idx > 0 && pf->spos_idx <= MAX_SHARED_POS && s_shared_pos[pf->spos_idx - 1].refs) {
        s_shared_pos[pf->spos_idx - 1].refs++;
        return pf->spos_idx;
    }

    for (int i = 0; i < MAX_SHARED_POS; i++) {
        if (!s_shared_pos[i].refs) {
            s_shared_pos[i].refs = 2; /* parent + child/dup */
            s_shared_pos[i].pos = pf->pos;
            pf->spos_idx = i + 1;
            return pf->spos_idx;
        }
    }
    return 0;
}

void file32_spos_drop(int spos_idx)
{
    if (spos_idx > 0 && spos_idx <= MAX_SHARED_POS && s_shared_pos[spos_idx - 1].refs) {
        s_shared_pos[spos_idx - 1].refs--;
    }
}

/* ------------------------------------------- ReadDirectoryChangesW watchers */
#define FILE_ACTION_RENAMED_OLD_NAME 4u
#define FILE_ACTION_RENAMED_NEW_NAME 5u

typedef struct DirWatch {
    u8 active;
    u8 subtree;
    u8 sync_done; /* 0=waiting, 1=notified, 2=cancelled */
    u32 gen;      /* monotonic slot generation (CON-3) */
    u32 filter;
    u32 sync_bytes;
    Process *proc;
    int file_idx;
    u64 open_serial;
    u64 buf;
    u32 buf_len;
    u64 ov;
    u64 ev;
    u64 iocp_port;
    u64 iocp_key;
    char path[VFS_PATH];
} DirWatch;

typedef struct DirWatchEv {
    u32 action;
    char rel[DW_REL_MAX];
} DirWatchEv;

typedef struct DirWatchQ {
    u8 used;
    u8 subtree;
    u8 overflow;
    u32 filter;
    u32 head;
    u32 count;
    Process *proc;
    int file_idx;
    u64 open_serial;
    char path[VFS_PATH];
    DirWatchEv evs[DW_QUEUE_CAP];
} DirWatchQ;

#define DW_Q_PAGES ((sizeof(DirWatchQ) + PAGE_SIZE - 1) / PAGE_SIZE)

static DirWatch s_dir_watches[MAX_DIR_WATCH];
static DirWatchQ *s_dir_queues[MAX_DIR_QUEUES];
static u32 s_dir_watch_gen;

static char dw_low(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

/* Match full_path against watched directory wdir (no trailing '\' except "C:\").
   If matched, writes pointer to relative path inside full_path into *rel_out and returns 1. */
static int dir_watch_match(const char *wdir, int subtree, const char *full_path,
                           const char **rel_out)
{
    usize wlen = kstrlen(wdir);
    if (!wlen || !full_path || !full_path[0]) {
        return 0;
    }

    /* Strip trailing '\' from wdir for comparison (handle root "C:\"). */
    int is_root = (wlen == 3 && wdir[1] == ':' && wdir[2] == '\\');
    usize cmp_len = is_root ? 3 : wlen;
    while (!is_root && cmp_len > 3 && wdir[cmp_len - 1] == '\\') {
        cmp_len--;
    }
    for (usize i = 0; i < cmp_len; i++) {
        if (dw_low(full_path[i]) != dw_low(wdir[i])) {
            return 0;
        }
    }
    const char *rel;

    if (is_root) {
        rel = full_path + 3;
    } else {
        if (full_path[cmp_len] != '\\') {
            return 0;
        }

        rel = full_path + cmp_len + 1;
    }

    if (!rel[0]) {
        return 0;
    }

    if (!subtree) {
        for (const char *p = rel; *p; p++) {
            if (*p == '\\') {
                return 0;
            }
        }
    }

    *rel_out = rel;
    return 1;
}

/* Check dwNotifyFilter against (action, is_dir):
   FILE_NAME=0x01, DIR_NAME=0x02, ATTRIBUTES=0x04, SIZE=0x08, LAST_WRITE=0x10,
   LAST_ACCESS=0x20, CREATION=0x40, SECURITY=0x100. */
static int dir_watch_filter_ok(u32 filter, u32 action, int is_dir)
{
    if (!filter) {
        return 1;
    }

    if (action == FILE_ACTION_MODIFIED) {
        return (filter & (FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE |
                          FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_LAST_ACCESS |
                          FILE_NOTIFY_CHANGE_CREATION | FILE_NOTIFY_CHANGE_SECURITY)) != 0;
    }

    if (is_dir > 0) {
        return (filter & FILE_NOTIFY_CHANGE_DIR_NAME) != 0;
    }

    if (is_dir == 0) {
        return (filter & FILE_NOTIFY_CHANGE_FILE_NAME) != 0;
    }

    return (filter & (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME)) != 0;
}

static void dir_watch_q_push(DirWatchQ *q, const char *rel, u32 action)
{
    usize rlen = kstrlen(rel);
    if (rlen == 0) {
        return;
    }

    if (q->overflow || q->count >= DW_QUEUE_CAP || rlen >= DW_REL_MAX) {
        q->overflow = 1;
        return;
    }

    u32 tail = (q->head + q->count) % DW_QUEUE_CAP;
    q->evs[tail].action = action;
    kstrlcpy(q->evs[tail].rel, rel, DW_REL_MAX);
    q->count++;
}

/* Pack queued events from q into user buffer buf[buf_len] in tp's address space.
   Returns 1 on success (*bytes_out set; 0 indicates overflow per Win32 RDCW spec),
   0 if buf is not writable. */
static int pipe_uok_proc(const Process *p, u64 va, u64 len, int write);

static int dir_watch_deliver_q(DirWatchQ *q, Process *tp, u64 buf, u32 buf_len, u64 ov,
                               u32 *bytes_out)
{
    if (!tp || tp->exiting || !tp->as) {
        return 0;
    }

    u64 saved_fva = g_thread->fill_va;
    u64 saved_flen = g_thread->fill_len;
    u64 *saved_as = this_cpu()->as;
    int switched = (tp->as != saved_as);
    g_thread->fill_va = 0;
    g_thread->fill_len = 0;

    if (switched) {
        as_switch(tp->as);
    }

    int wrote = 0;
    u32 total = 0;

    if (pipe_uok_proc(tp, buf, buf_len, 1)) {
        u8 *dst = (u8 *)buf;

        if (q->overflow) {
            /* Buffer overflow: clear queue and report 0 bytes so caller rescans. */
            q->overflow = 0;
            q->head = 0;
            q->count = 0;
            total = 0;
        } else {
            u32 off = 0, prev_off = 0, prev_stride = 0, packed = 0;
            while (q->count > 0) {
                DirWatchEv *ev = &q->evs[q->head];
                usize rlen = kstrlen(ev->rel);
                u32 fn_bytes = (u32)(rlen * 2u);
                u32 rec_len = (u32)WIN_OFF(WinFileNotifyInfo, file_name) + fn_bytes;

                u32 next_off = packed ? (prev_off + prev_stride) : 0u;
                if (next_off + rec_len > buf_len) {
                    if (packed == 0) {
                        /* First event exceeds caller buffer: report 0-byte overflow. */
                        q->head = 0;
                        q->count = 0;
                        q->overflow = 0;
                        off = 0;
                    }

                    break;
                }

                if (packed > 0) {
                    *(u32 *)(dst + prev_off) = prev_stride;

                    if (next_off > off) {
                        memset(dst + off, 0, next_off - off);
                    }
                }

                *(u32 *)(dst + next_off + 0) = 0;
                *(u32 *)(dst + next_off + 4) = ev->action;
                *(u32 *)(dst + next_off + 8) = fn_bytes;
                u16 *fn = (u16 *)(dst + next_off + WIN_OFF(WinFileNotifyInfo, file_name));
                for (usize k = 0; k < rlen; k++) {
                    fn[k] = (u8)ev->rel[k];
                }
                prev_off = next_off;
                prev_stride = (rec_len + 3u) & ~3u;
                off = next_off + rec_len;
                packed++;
                q->head = (q->head + 1u) % DW_QUEUE_CAP;
                q->count--;
            }
            total = off;
        }

        wrote = 1;

        if (ov && pipe_uok_proc(tp, ov, sizeof(WinOverlapped), 1)) {
            *(u64 *)(ov + 0) = 0; /* STATUS_SUCCESS */
            *(u64 *)(ov + 8) = total;
        }
    }

    if (switched) {
        as_switch(saved_as);
    }

    g_thread->fill_va = saved_fva;
    g_thread->fill_len = saved_flen;

    if (wrote && bytes_out) {
        *bytes_out = total;
    }

    return wrote;
}

static void dir_watch_flush_q(DirWatchQ *q)
{
    if (!q || !q->used || (!q->count && !q->overflow)) {
        return;
    }

    for (int i = 0; i < MAX_DIR_WATCH; i++) {
        DirWatch *w = &s_dir_watches[i];
        if (!w->active || w->proc != q->proc || w->file_idx != q->file_idx ||
            w->open_serial != q->open_serial) {
            continue;
        }

        if (!w->ov && w->sync_done) {
            continue;
        }

        u32 total = 0;
        if (!dir_watch_deliver_q(q, w->proc, w->buf, w->buf_len, w->ov, &total)) {
            continue;
        }

        Process *tp = w->proc;

        u64 ov = w->ov, ev = w->ev, port = w->iocp_port, key = w->iocp_key;
        if (ov) {
            w->active = 0;

            if (ev & ~1ull) {
                sync_event_set(tp, ev & ~1ull);
            }

            if (port && !(ev & 1ull)) {
                iocp_post_proc(tp, port, total, key, ov);
            }

            sched_wake(&w->sync_done);
        } else {
            /* Keep w->active = 1 for sync watches until waiter wakes & clears it (CON-3). */
            w->sync_bytes = total;
            w->sync_done = 1;
            sched_wake(&w->sync_done);
        }

        if (!q->count && !q->overflow) {
            break;
        }
    }
}

void file32_dir_watch_notify_ex(const char *full_path, u32 action, int is_dir)
{
    if (!full_path || !full_path[0]) {
        return;
    }

    for (int i = 0; i < MAX_DIR_QUEUES; i++) {
        DirWatchQ *q = s_dir_queues[i];
        if (!q || !q->used || !q->proc || q->proc->exiting || !q->proc->as) {
            continue;
        }

        if (!dir_watch_filter_ok(q->filter, action, is_dir)) {
            continue;
        }

        const char *rel = NULL;
        if (!dir_watch_match(q->path, q->subtree, full_path, &rel)) {
            continue;
        }

        dir_watch_q_push(q, rel, action);
        dir_watch_flush_q(q);
    }
}

void file32_dir_watch_notify(const char *full_path, u32 action)
{
    file32_dir_watch_notify_ex(full_path, action, -1);
}

void file32_dir_watch_notify_rename(const char *from_path, const char *to_path, int is_dir)
{
    if ((!from_path || !from_path[0]) && (!to_path || !to_path[0])) {
        return;
    }

    for (int i = 0; i < MAX_DIR_QUEUES; i++) {
        DirWatchQ *q = s_dir_queues[i];
        if (!q || !q->used || !q->proc || q->proc->exiting || !q->proc->as) {
            continue;
        }

        if (!dir_watch_filter_ok(q->filter, FILE_ACTION_RENAMED_OLD_NAME, is_dir)) {
            continue;
        }

        const char *rel_old = NULL, *rel_new = NULL;
        int m_old = (from_path && from_path[0]) &&
                    dir_watch_match(q->path, q->subtree, from_path, &rel_old);

        int m_new =
            (to_path && to_path[0]) && dir_watch_match(q->path, q->subtree, to_path, &rel_new);
        if (!m_old && !m_new) {
            continue;
        }

        /* Enqueue both OLD_NAME and NEW_NAME before flushing so both arrive in one buffer. */
        if (m_old && m_new) {
            dir_watch_q_push(q, rel_old, FILE_ACTION_RENAMED_OLD_NAME);
            dir_watch_q_push(q, rel_new, FILE_ACTION_RENAMED_NEW_NAME);
        } else if (m_old) {
            dir_watch_q_push(q, rel_old, FILE_ACTION_REMOVED);
        } else {
            dir_watch_q_push(q, rel_new, FILE_ACTION_ADDED);
        }

        dir_watch_flush_q(q);
    }
}

static int dir_watch_cancel_proc(Process *p, int file_idx, u64 ov, int closing, int exiting)
{
    int cancelled = 0;

    if (closing || exiting) {
        for (int i = 0; i < MAX_DIR_QUEUES; i++) {
            DirWatchQ *q = s_dir_queues[i];
            if (!q || !q->used || q->proc != p) {
                continue;
            }

            if (file_idx >= 0 && q->file_idx != file_idx) {
                continue;
            }

            s_dir_queues[i] = NULL;
            pages_free(q, DW_Q_PAGES);
        }
    }

    for (int i = 0; i < MAX_DIR_WATCH; i++) {
        DirWatch *w = &s_dir_watches[i];
        if (!w->active || w->proc != p) {
            continue;
        }

        if (file_idx >= 0 && w->file_idx != file_idx) {
            continue;
        }

        if (ov && w->ov != ov) {
            continue;
        }

        if (!exiting && !w->ov && w->sync_done) {
            continue;
        }

        u64 wov = w->ov, wev = w->ev, port = w->iocp_port, key = w->iocp_key;
        cancelled = 1;

        if (wov) {
            w->active = 0;

            if (!exiting && p->as) {
                u64 saved_fva = g_thread->fill_va;
                u64 saved_flen = g_thread->fill_len;
                u64 *saved_as = this_cpu()->as;
                int switched = (p->as != saved_as);
                g_thread->fill_va = 0;
                g_thread->fill_len = 0;

                if (switched) {
                    as_switch(p->as);
                }

                if (pipe_uok_proc(p, wov, sizeof(WinOverlapped), 1)) {
                    *(u64 *)(wov + 0) = STATUS_CANCELLED;
                    *(u64 *)(wov + 8) = 0;
                }

                if (switched) {
                    as_switch(saved_as);
                }

                g_thread->fill_va = saved_fva;
                g_thread->fill_len = saved_flen;

                if (wev & ~1ull) {
                    sync_event_set(p, wev & ~1ull);
                }

                if (port && !(wev & 1ull)) {
                    iocp_post_proc(p, port, 0, key, wov);
                }
            }

            sched_wake(&w->sync_done);
        } else {
            if (exiting) {
                w->active = 0;
            }

            w->sync_bytes = 0;
            w->sync_done = 2;
            sched_wake(&w->sync_done);
        }
    }
    return cancelled;
}

int file32_dir_watch_cancel(u64 h, u64 ov)
{
    if (!g_proc || !g_proc->file_state) {
        return 0;
    }

    OFile *f = file_of(h);
    if (!f || !f->is_dir) {
        return 0;
    }

    int fidx = (int)(f - FS_->files);
    return dir_watch_cancel_proc(g_proc, fidx, ov, 0, 0);
}

/* Wait for an overlapped ReadDirectoryChangesW request matching (h, ov).
   Returns: 1 = waited & completed, -1 = still pending (wait == 0), 0 = no matching watch. */
int file32_dir_ov_wait(u64 h, u64 ov, int wait, u32 *out_bytes)
{
    if (!g_proc || !g_proc->file_state || !ov) {
        return 0;
    }

    OFile *f = file_of(h);
    if (!f || !f->is_dir) {
        return 0;
    }

    int fidx = (int)(f - FS_->files);
    u64 oser = f->open_serial;
    DirWatch *w = NULL;
    for (int i = 0; i < MAX_DIR_WATCH; i++) {
        DirWatch *c = &s_dir_watches[i];
        if (c->active && c->proc == g_proc && c->file_idx == fidx && c->open_serial == oser &&
            c->ov == ov) {
            w = c;
            break;
        }
    }

    if (!w) {
        return 0;
    }

    if (!wait) {
        return -1;
    }

    u32 my_gen = w->gen;
    while (w->active && w->gen == my_gen) {
        proc_check_kill();
        sched_block(&w->sync_done, 0);
        proc_check_kill();
    }

    if (out_bytes && w32_uok(ov, sizeof(WinOverlapped), 0)) {
        *out_bytes = (u32) * (const u64 *)(ov + 8);
    }

    return 1;
}

static DirWatchQ *dir_watch_q_get(OFile *f, int fidx, int subtree, u32 filter)
{
    int free_idx = -1;
    u32 proc_cnt = 0;
    for (int i = 0; i < MAX_DIR_QUEUES; i++) {
        DirWatchQ *q = s_dir_queues[i];
        if (q && q->used) {
            if (q->proc == g_proc && q->file_idx == fidx && q->open_serial == f->open_serial) {
                q->subtree = (u8)subtree;
                q->filter = filter;
                return q;
            }

            if (q->proc == g_proc) {
                proc_cnt++;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }

    if (proc_cnt >= MAX_DIR_WATCH_PER_PROC) {
        kprintf("file32: dir watch queue cap (%u) reached by %s (pid %u)\n", MAX_DIR_WATCH_PER_PROC,
                g_proc ? g_proc->name : "?", g_proc ? g_proc->pid : 0);
        return NULL;
    }

    if (free_idx < 0) {
        kprintf("file32: global dir watch queue table full (%u)\n", MAX_DIR_QUEUES);
        return NULL;
    }

    DirWatchQ *q = (DirWatchQ *)pages_alloc(DW_Q_PAGES, 1);
    if (!q) {
        return NULL;
    }

    s_dir_queues[free_idx] = q;
    q->used = 1;
    q->subtree = (u8)subtree;
    q->filter = filter;
    q->proc = g_proc;
    q->file_idx = fidx;
    q->open_serial = f->open_serial;
    kstrlcpy(q->path, f->path, sizeof q->path);
    return q;
}

/* ReadDirectoryChangesW(hDir, lpBuffer, nBufLen, bWatchSubtree, dwNotifyFilter,
                         lpBytesReturned, lpOverlapped, lpCompletionRoutine) */
u64 file32_read_dir_changes(u64 *a)
{
    OFile *f = file_of(a[0]);
    if (!f || !f->is_dir || !f->path[0]) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u64 buf = a[1];
    u32 len = (u32)a[2];
    int subtree = (u32)a[3] != 0;
    u32 filter = (u32)a[4];
    u64 pret = a[5];
    u64 ov = a[6];

    if (!buf || len < sizeof(WinFileNotifyInfo) || !w32_uok(buf, len, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (ov && !w32_uok(ov, sizeof(WinOverlapped), 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (!ov && pret && !w32_uok(pret, 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    int fidx = (int)(f - FS_->files);

    DirWatchQ *q = dir_watch_q_get(f, fidx, subtree, filter);
    if (!q) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    /* If events were already queued (or overflowed) since the last read, deliver now. */
    if (q->count > 0 || q->overflow) {
        u32 total = 0;
        if (!dir_watch_deliver_q(q, g_proc, buf, len, ov, &total)) {
            return fail(ERROR_NOACCESS);
        }

        if (ov) {
            u64 ev = *(const u64 *)(ov + 24);
            if (ev & ~1ull) {
                sync_event_set(g_proc, ev & ~1ull);
            }

            if (f->iocp_port && !(ev & 1ull)) {
                iocp_post_proc(g_proc, f->iocp_port, total, f->iocp_key, ov);
            }
        } else if (pret && w32_uok(pret, 4, 1)) {
            *(u32 *)pret = total;
        }

        return 1;
    }

    int slot = -1;
    u32 proc_cnt = 0;
    for (int i = 0; i < MAX_DIR_WATCH; i++) {
        if (!s_dir_watches[i].active) {
            if (slot < 0) {
                slot = i;
            }
        } else if (s_dir_watches[i].proc == g_proc) {
            proc_cnt++;
        }
    }

    if (proc_cnt >= MAX_DIR_WATCH_PER_PROC) {
        kprintf("file32: dir watch per-process cap (%u) reached by %s (pid %u)\n",
                MAX_DIR_WATCH_PER_PROC, g_proc ? g_proc->name : "?", g_proc ? g_proc->pid : 0);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (slot < 0) {
        kprintf("file32: global dir watch table full (%u)\n", MAX_DIR_WATCH);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    DirWatch *w = &s_dir_watches[slot];
    memset(w, 0, sizeof *w);

    u32 my_gen = ++s_dir_watch_gen;
    if (!my_gen) {
        my_gen = ++s_dir_watch_gen;
    }

    w->active = 1;
    w->gen = my_gen;
    w->subtree = (u8)subtree;
    w->filter = filter;
    w->proc = g_proc;
    w->file_idx = fidx;
    w->open_serial = f->open_serial;
    w->buf = buf;
    w->buf_len = len;
    w->ov = ov;
    w->iocp_port = f->iocp_port;
    w->iocp_key = f->iocp_key;
    kstrlcpy(w->path, f->path, sizeof w->path);

    if (ov) {
        u64 ev = *(const u64 *)(ov + 24);
        w->ev = ev;
        *(u64 *)(ov + 0) = STATUS_PENDING;
        *(u64 *)(ov + 8) = 0;

        if (ev & ~1ull) {
            u64 rb[1] = {ev & ~1ull};
            ResetEvent(rb);
        }

        return 1;
    }

    while (w->active && w->gen == my_gen && !w->sync_done) {
        proc_check_kill();
        sched_block(&w->sync_done, 0);
        proc_check_kill();
    }
    u8 done = (w->gen == my_gen) ? w->sync_done : 2u;
    u32 bytes = (w->gen == my_gen) ? w->sync_bytes : 0u;

    if (w->gen == my_gen) {
        w->active = 0;
    }

    if (pret && w32_uok(pret, 4, 1)) {
        *(u32 *)pret = bytes;
    }

    if (done == 1) {
        return 1;
    }

    return fail(ERROR_OPERATION_ABORTED);
}
static u32 s_npipe_gen;
static u64 g_ofile_serial;
#define FSTATE_PAGES ((sizeof(FState) + PAGE_SIZE - 1) / PAGE_SIZE)

static u64 next_ofile_serial(void)
{
    if (!++g_ofile_serial) {
        ++g_ofile_serial;
    }

    return g_ofile_serial;
}

/* Current directory of each terminal's shell (kernel threads have no FState). */
char s_shell_cwd[MAX_CONSOLES][VFS_PATH];

/* ---------------------------------------------------- process state */

static int pipe_uok_proc(const Process *p, u64 va, u64 len, int write)
{
    if (va + len < va) {
        return 0;
    }

    if (p && p->is_wow64 && len &&
        (va < WOW64_BASE || va >= WOW64_USER_MAX || len > WOW64_USER_MAX - va)) {
        return 0;
    }

    return vm_user_ok(va, len, write);
}

static void pipe_note_npipe_write(const PipeEnd *pe, const Process *p)
{
    if (!pe || !p || !(p->net_blocked || p->tx_id)) {
        return;
    }

    if (pe->npipe_idx < 0 || pe->npipe_idx >= MAX_NPIPES || pe->is_server) {
        return;
    }

    NamedPipeInst *wnp = &s_npipes[pe->npipe_idx];
    if (wnp->used && wnp->connected && wnp->inst_id == pe->npipe_inst_id) {
        wnp->client_net_blocked = 1;

        if (p->tx_id && !wnp->client_tx_id) {
            wnp->client_tx_id = p->tx_id;
        }

        if (!wnp->client_privacy_reason[0]) {
            kstrlcpy(wnp->client_privacy_reason, p->net_blocked ? p->privacy_reason : "tx_sandbox",
                     sizeof wnp->client_privacy_reason);
        }
    }
}

static void pipe_finish_ov(Process *proc, PipeEnd *pe, u64 ov, u64 ev, u32 bytes, u64 status)
{
    if (!proc || proc->state != P_RUNNING || !proc->as) {
        return;
    }

    u64 *saved_as = this_cpu()->as;
    int switched = (proc->as != saved_as);
    u64 saved_fva = g_thread->fill_va, saved_flen = g_thread->fill_len;
    g_thread->fill_va = 0;
    g_thread->fill_len = 0;

    if (switched) {
        as_switch(proc->as);
    }

    if (ov && pipe_uok_proc(proc, ov, sizeof(WinOverlapped), 1)) {
        *(u64 *)(ov + 0) = status;
        *(u64 *)(ov + 8) = bytes;
    }

    if (switched) {
        as_switch(saved_as);
    }

    g_thread->fill_va = saved_fva;
    g_thread->fill_len = saved_flen;

    if (ev & ~1ull) {
        sync_event_set(proc, ev & ~1ull);
    }

    if (pe && pe->used && pe->iocp_port && !(ev & 1ull)) {
        iocp_post_proc(proc, pe->iocp_port, bytes, pe->iocp_key, ov);
    }
}

static int pipe_pend_rd_cancel(KernelPipe *kp, Process *proc, const PipeEnd *pe, u64 ov)
{
    if (!kp || !kp->pend_rd.active) {
        return 0;
    }

    if (proc && kp->pend_rd.proc != proc) {
        return 0;
    }

    if (pe && kp->pend_rd.pe != pe) {
        return 0;
    }

    if (ov && kp->pend_rd.ov != ov) {
        return 0;
    }

    PendPipeRd pr = kp->pend_rd;
    kp->pend_rd.active = 0;

    if (pr.pe && pr.pe->used && pr.pe->serial == pr.pe_serial) {
        pipe_finish_ov(pr.proc, pr.pe, pr.ov, pr.ev, 0, STATUS_CANCELLED);
    }

    sched_wake(&kp->ov_wait);
    return 1;
}

static int npipe_cancel_ov_connect(NamedPipeInst *np, Process *proc, const PipeEnd *pe, u64 ov)
{
    if (!np || !np->used || !np->ov_addr) {
        return 0;
    }

    if (proc && np->ov_proc != proc) {
        return 0;
    }

    if (pe && (np->ov_pe != pe || np->ov_pe_serial != pe->serial)) {
        return 0;
    }

    if (ov && np->ov_addr != ov) {
        return 0;
    }

    u64 ov_addr = np->ov_addr, ov_ev = np->ov_event;
    PipeEnd *ov_pe = np->ov_pe;
    u32 ov_ser = np->ov_pe_serial;
    Process *ov_proc = np->ov_proc;
    np->ov_addr = 0;
    np->ov_event = 0;
    np->ov_pe = NULL;
    np->ov_pe_serial = 0;
    np->ov_proc = NULL;
    PipeEnd *iocp_pe = (ov_pe && ov_pe->used && ov_pe->serial == ov_ser) ? ov_pe : NULL;
    pipe_finish_ov(ov_proc, iocp_pe, ov_addr, ov_ev, 0, STATUS_CANCELLED);
    sched_wake(&np->conn_wait);
    return 1;
}

static int pipe_pend_wr_cancel(KernelPipe *kp, Process *proc, const PipeEnd *pe, u64 ov, int silent)
{
    if (!kp || !kp->pend_wr_cnt) {
        return 0;
    }

    int cancelled = 0;
    for (u32 i = 0; i < kp->pend_wr_cnt;) {
        PendPipeWr *pw = &kp->pend_wr[i];

        int match = (!proc || pw->proc == proc) && (!pe || pw->pe == pe) && (!ov || pw->ov == ov);
        if (!match) {
            i++;
            continue;
        }

        PendPipeWr done_pw = *pw;
        for (u32 j = i + 1; j < kp->pend_wr_cnt; j++) {
            kp->pend_wr[j - 1] = kp->pend_wr[j];
        }
        kp->pend_wr_cnt--;

        if (!silent && done_pw.pe && done_pw.pe->used && done_pw.pe->serial == done_pw.pe_serial) {
            pipe_finish_ov(done_pw.proc, done_pw.pe, done_pw.ov, done_pw.ev, done_pw.done,
                           STATUS_CANCELLED);
        }

        cancelled++;
    }

    if (cancelled) {
        sched_wake(&kp->wr);
        sched_wake(&kp->ov_wait);
    }

    return cancelled;
}

static void pipe_complete_pend_wr(KernelPipe *kp, int broken)
{
    if (!kp || !kp->pend_wr_cnt) {
        return;
    }

    while (kp->pend_wr_cnt > 0 && (broken || kp->len < kp->cap)) {
        PendPipeWr *pw = &kp->pend_wr[0];
        Process *pw_proc = pw->proc;

        PipeEnd *pw_pe = pw->pe;
        if (!pw_proc || pw_proc->state != P_RUNNING || !pw_proc->as || !pw_pe || !pw_pe->used ||
            pw_pe->serial != pw->pe_serial) {
            for (u32 j = 1; j < kp->pend_wr_cnt; j++) {
                kp->pend_wr[j - 1] = kp->pend_wr[j];
            }
            kp->pend_wr_cnt--;
            sched_wake(&kp->wr);
            sched_wake(&kp->ov_wait);
            continue;
        }

        u64 *saved_as = this_cpu()->as;
        int switched = (pw_proc->as != saved_as);
        u64 saved_fva = g_thread->fill_va, saved_flen = g_thread->fill_len;
        g_thread->fill_va = 0;
        g_thread->fill_len = 0;

        if (switched) {
            as_switch(pw_proc->as);
        }

        int buf_ok = 1, wrote = 0;

        if (!broken && pw->done < pw->len && kp->len < kp->cap) {
            u32 avail = kp->cap - kp->len;

            u32 chunk = pw->len - pw->done;
            if (chunk > avail) {
                chunk = avail;
            }

            if (pipe_uok_proc(pw_proc, pw->buf + pw->done, chunk, 0)) {
                u32 first = kp->cap - kp->wr;
                if (first > chunk) {
                    first = chunk;
                }

                memcpy(kp->buf + kp->wr, (const u8 *)(pw->buf + pw->done), first);

                if (chunk > first) {
                    memcpy(kp->buf, (const u8 *)(pw->buf + pw->done) + first, chunk - first);
                }

                kp->wr = (kp->wr + chunk) % kp->cap;
                kp->len += chunk;
                pw->done += chunk;
                wrote = 1;
            } else {
                buf_ok = 0;
            }
        }

        int finish = broken || !buf_ok || pw->done >= pw->len;
        PendPipeWr done_pw;

        if (finish) {
            done_pw = *pw;
            for (u32 j = 1; j < kp->pend_wr_cnt; j++) {
                kp->pend_wr[j - 1] = kp->pend_wr[j];
            }
            kp->pend_wr_cnt--;

            if (done_pw.ov && pipe_uok_proc(pw_proc, done_pw.ov, sizeof(WinOverlapped), 1)) {
                *(u64 *)(done_pw.ov + 0) =
                    broken ? STATUS_PIPE_BROKEN : (buf_ok ? 0ull : STATUS_ACCESS_VIOLATION);
                *(u64 *)(done_pw.ov + 8) = done_pw.done;
            }
        }

        if (switched) {
            as_switch(saved_as);
        }

        g_thread->fill_va = saved_fva;
        g_thread->fill_len = saved_flen;

        if (wrote) {
            if (pw_proc->net_blocked || pw_proc->pipe_private) {
                kp->private_data = 1;
            }

            pipe_note_npipe_write(pw_pe, pw_proc);
            sched_wake(&kp->rd);
        }

        if (finish) {
            if (done_pw.ev & ~1ull) {
                sync_event_set(pw_proc, done_pw.ev & ~1ull);
            }

            if (done_pw.pe->iocp_port && !(done_pw.ev & 1ull)) {
                iocp_post_proc(pw_proc, done_pw.pe->iocp_port, done_pw.done, done_pw.pe->iocp_key,
                               done_pw.ov);
            }

            sched_wake(&kp->wr);
            sched_wake(&kp->ov_wait);
        } else {
            break;
        }
    }
}

static void pipe_complete_pend_rd(KernelPipe *kp, int broken)
{
    if (!kp || !kp->pend_rd.active) {
        return;
    }

    if (!broken && kp->len == 0) {
        return;
    }

    PendPipeRd pr = kp->pend_rd;
    kp->pend_rd.active = 0;

    if (!pr.proc || pr.proc->state != P_RUNNING || !pr.proc->as) {
        sched_wake(&kp->rd);
        sched_wake(&kp->ov_wait);
        return;
    }

    if (!pr.pe || !pr.pe->used || pr.pe->serial != pr.pe_serial) {
        return;
    }

    u64 *saved_as = this_cpu()->as;
    int switched = (pr.proc->as != saved_as);
    u64 saved_fva = g_thread->fill_va, saved_flen = g_thread->fill_len;
    g_thread->fill_va = 0;
    g_thread->fill_len = 0;

    if (switched) {
        as_switch(pr.proc->as);
    }

    u32 take = 0;
    int buf_ok = 1;

    if (!broken && pr.len && kp->len) {
        take = pr.len < kp->len ? pr.len : kp->len;
        if (pipe_uok_proc(pr.proc, pr.buf, take, 1)) {
            u32 first = kp->cap - kp->rd;
            if (first > take) {
                first = take;
            }

            memcpy((void *)pr.buf, kp->buf + kp->rd, first);

            if (take > first) {
                memcpy((u8 *)pr.buf + first, kp->buf, take - first);
            }

            kp->rd = (kp->rd + take) % kp->cap;
            kp->len -= take;
            pipe_note_read(kp, pr.proc);
            sched_wake(&kp->wr);
        } else {
            take = 0;
            buf_ok = 0;
        }
    }

    if (pr.ov && pipe_uok_proc(pr.proc, pr.ov, sizeof(WinOverlapped), 1)) {
        *(u64 *)(pr.ov + 0) =
            broken ? STATUS_PIPE_BROKEN : (buf_ok ? 0ull : STATUS_ACCESS_VIOLATION);
        *(u64 *)(pr.ov + 8) = take;
    }

    if (switched) {
        as_switch(saved_as);
    }

    g_thread->fill_va = saved_fva;
    g_thread->fill_len = saved_flen;

    if (pr.ev & ~1ull) {
        sync_event_set(pr.proc, pr.ev & ~1ull);
    }

    if (pr.pe->iocp_port && !(pr.ev & 1ull)) {
        iocp_post_proc(pr.proc, pr.pe->iocp_port, take, pr.pe->iocp_key, pr.ov);
    }

    if (take > 0) {
        pipe_complete_pend_wr(kp, 0);
    }

    sched_wake(&kp->rd);
    sched_wake(&kp->ov_wait);
}

static void kpipe_drop(int kidx, int is_write, u32 count)
{
    if (kidx < 0 || kidx >= MAX_KPIPES || !s_kpipes[kidx].used) {
        return;
    }

    KernelPipe *kp = &s_kpipes[kidx];

    if (is_write) {
        kp->writers = kp->writers > count ? kp->writers - count : 0;
    } else {
        kp->readers = kp->readers > count ? kp->readers - count : 0;
    }

    if (is_write && kp->writers == 0 && kp->len == 0) {
        pipe_complete_pend_rd(kp, 1);
    }

    if (!is_write && kp->readers == 0) {
        pipe_complete_pend_wr(kp, 1);
    }

    sched_wake(&kp->rd);
    sched_wake(&kp->wr);
    sched_wake(&kp->ov_wait);

    if (!kp->readers && !kp->writers) {
        if (kp->buf) {
            pages_free(kp->buf, PIPE_PAGES);
        }

        memset(kp, 0, sizeof *kp);
    }
}

void file32_proc_init(void)
{
    FState *s = pages_alloc(FSTATE_PAGES, 1);
    g_proc->file_state = s;

    if (!s) {
        return; /* every file function then fails */
    }

    kstrlcpy(s->cwd, shell_cwd(), VFS_PATH);

    if (g_proc->path[0]) {
        split(g_proc->path, s->exedir);
    }
}

static void npipe_release_end(int ni, int is_server, u32 inst_id, u32 gen)
{
    if (ni < 0 || ni >= MAX_NPIPES || !s_npipes[ni].used) {
        return;
    }

    NamedPipeInst *np = &s_npipes[ni];

    /* FS-1: match by stable inst_id (survives DisconnectNamedPipe). Server handles
       always decrement server_open regardless of gen so stale copies after
       DisconnectNamedPipe never leak a zombie NamedPipeInst; client handles match gen. */
    if (!inst_id || np->inst_id != inst_id) {
        return;
    }

    if (is_server) {
        if (np->server_open > 0) {
            np->server_open--;
        }
    } else {
        if (np->gen != gen) {
            return;
        }

        if (np->client_open > 0) {
            np->client_open--;
        }
    }

    sched_wake(&np->conn_wait);

    if (!np->server_open && !np->client_open) {
        memset(np, 0, sizeof *np);
    }
}

static void flock_cancel_owner(Process *p, u64 oser);
static void flock_release_owner(u32 pid, u64 oser);
static int flock_check_io(const OFile *f, u64 pos, u64 len, int write);

void file32_proc_exit(Process *p)
{
    FState *s = p->file_state;
    if (!s) {
        return;
    }

    flock_cancel_owner(p, 0);
    dir_watch_cancel_proc(p, -1, 0, 1, 1);
    for (int i = 0; i < MAX_VIEW; i++) {
        if (s->views[i].base >= USER_MIN) {
            file32_flush_view_exit(p, s, &s->views[i]);
        }

        if (s->views[i].base && s->views[i].file >= 0 && g_live_file_views) {
            g_live_file_views--;
        }

        if (s->views[i].base && s->views[i].shm >= 0) {
            shm_drop(s->views[i].shm);
        }
    }
    /* Release byte-range locks AFTER flushing writable views so waiting
       processes cannot overwrite or observe stale data before writeback finishes. */
    flock_release_owner(p->pid, 0);
    for (int i = 0; i < MAX_MAP; i++) {
        if (s->maps[i].used && s->maps[i].shm >= 0) {
            shm_drop(s->maps[i].shm);
        }
    }
    for (int i = 0; i < MAX_OPEN; i++) {
        if (s->files[i].used) {
            if (s->files[i].spos_idx > 0) {
                file32_spos_drop(s->files[i].spos_idx);
                s->files[i].spos_idx = 0;
            }

            vclose(&s->files[i].v);
        }
    }
    for (int i = 0; i < MAX_NPIPES; i++) {
        if (s_npipes[i].used && s_npipes[i].ov_proc == p) {
            s_npipes[i].ov_addr = 0;
            s_npipes[i].ov_event = 0;
            s_npipes[i].ov_pe = NULL;
            s_npipes[i].ov_proc = NULL;
        }
    }
    for (int i = 0; i < MAX_KPIPES; i++) {
        if (s_kpipes[i].used && s_kpipes[i].pend_rd.active && s_kpipes[i].pend_rd.proc == p) {
            s_kpipes[i].pend_rd.active = 0;
        }

        if (s_kpipes[i].used && s_kpipes[i].pend_wr_cnt) {
            pipe_pend_wr_cancel(&s_kpipes[i], p, NULL, 0, 1);
        }
    }
    for (int i = 0; i < MAX_PIPE_ENDS; i++) {
        if (s->pipes[i].used) {
            int rki = s->pipes[i].kpipe;
            int wki = s->pipes[i].wr_kpipe >= 0 ? s->pipes[i].wr_kpipe : rki;

            if (rki >= 0 && rki < MAX_KPIPES && s_kpipes[rki].pend_rd.active &&
                s_kpipes[rki].pend_rd.pe == &s->pipes[i]) {
                s_kpipes[rki].pend_rd.active = 0;
            }

            if (wki >= 0 && wki < MAX_KPIPES && s_kpipes[wki].pend_wr_cnt) {
                pipe_pend_wr_cancel(&s_kpipes[wki], NULL, &s->pipes[i], 0, 1);
            }

            if (s->pipes[i].wr_kpipe >= 0) {
                u32 kp_gen = (rki >= 0 && rki < MAX_KPIPES && s_kpipes[rki].used)
                                 ? s_kpipes[rki].npipe_gen
                                 : 0;
                u32 inst_id = s->pipes[i].npipe_inst_id;
                kpipe_drop(s->pipes[i].kpipe, 0, s->pipes[i].handles);
                kpipe_drop(s->pipes[i].wr_kpipe, 1, s->pipes[i].handles);
                npipe_release_end(s->pipes[i].npipe_idx, s->pipes[i].is_server, inst_id, kp_gen);
            } else {
                kpipe_drop(s->pipes[i].kpipe, s->pipes[i].is_write, s->pipes[i].handles);
            }

            s->pipes[i].used = 0;
            s->pipes[i].serial++;
        }
    }
    p->file_state = NULL;
    pages_free(s, FSTATE_PAGES);
}

void file32_exe_dir(char *out)
{
    const char *d = g_proc->file_state && FS_->exedir[0] ? FS_->exedir : "C:\\PetraOS\\system";

    usize n = kstrlcpy(out, d, VFS_PATH - 1);
    if (n > 3) {
        kstrlcpy(out + n, "\\", 2);
    }
}

void file32_copy_cwd(Process *parent, Process *child, const char *cwd)
{
    FState *cs = child ? (FState *)child->file_state : NULL;
    FState *ps = parent ? (FState *)parent->file_state : NULL;
    const char *base = ps && ps->cwd[0] ? ps->cwd : shell_cwd();

    if (!cs) {
        return;
    }

    if (cwd && cwd[0]) {
        char full[VFS_PATH];
        FsStat st;

        if (vfs_full_base(base, cwd, full) && stat_full(full, &st) == FS_OK &&
            (st.attr & FS_ATTR_DIR)) {
            kstrlcpy(cs->cwd, full, VFS_PATH);
            return;
        }
    }

    kstrlcpy(cs->cwd, base, VFS_PATH);
}

static PipeEnd *pipe_end_in(FState *s, u64 h)
{
    if (!s || h < H_PIPE0 || (h & 3)) {
        return NULL;
    }

    u64 idx = (h - H_PIPE0) / 4;
    if (idx >= MAX_PIPE_ENDS || !s->pipes[idx].used) {
        return NULL;
    }

    return &s->pipes[idx];
}

static OFile *file_in(FState *s, u64 h)
{
    if (!s || h < H_FILE0 || (h & 3)) {
        return NULL;
    }

    u64 idx = (h - H_FILE0) / 4;
    if (idx >= MAX_OPEN || !s->files[idx].open) {
        return NULL;
    }

    return &s->files[idx];
}

static int same_ofile(const OFile *a, const OFile *b, u8 need_write)
{
    if (!a->used || !b->used || a->is_dir != b->is_dir) {
        return 0;
    }

    if (need_write && !b->write) {
        return 0;
    }

    if (a->v.d && b->v.d) {
        u64 ka = fs_key(a->v.d), kb = fs_key(b->v.d);
        if (ka && kb) {
            return ka == kb;
        }
    }

    if (a->v.ram || b->v.ram) {
        return a->v.ram && b->v.ram && a->v.ram == b->v.ram;
    }

    if (a->v.ntfs || b->v.ntfs) {
        return a->v.ntfs && b->v.ntfs && a->path[0] && b->path[0] && !kstricmp(a->path, b->path);
    }

    if (a->v.exro || b->v.exro) {
        return a->v.exro && b->v.exro && a->path[0] && b->path[0] && !kstricmp(a->path, b->path);
    }

    return a->path[0] && b->path[0] && !kstricmp(a->path, b->path);
}

/* Duplicate parent->files[pfi] into child->files[cfi] (or a fresh free slot if cfi < 0).
   Blocking open_full runs into a local VFile so no foreign FState slot is touched across a block.
   Returns 1 on success (*out_cfi set), -1 if child's file table is full, 0 on other failure. */
static int inherit_file_into(Process *parent, Process *child, int pfi, int cfi, int *out_cfi)
{
    FState *ps = parent ? (FState *)parent->file_state : NULL;

    FState *cs = child ? (FState *)child->file_state : NULL;
    if (!ps || !cs || pfi < 0 || pfi >= MAX_OPEN) {
        return 0;
    }

    if (parent != child && parent->tx_id != child->tx_id) {
        return 0;
    }

    OFile *pf = &ps->files[pfi];
    if (!pf->used) {
        return 0;
    }

    if (parent != child && (parent->net_blocked || privacy_is_path(pf->path))) {
        if (privacy_is_path(pf->path)) {
            privacy_mark_proc(child, pf->path);
        } else if (parent->net_blocked && !child->net_blocked) {
            child->net_blocked = 1;
            kstrlcpy(child->privacy_reason, parent->privacy_reason, sizeof child->privacy_reason);
            file32_pipe_mark_client_privacy(child->pid, child->privacy_reason);
        }
    }

    if (cfi >= 0) {
        if (cfi >= MAX_OPEN) {
            return 0;
        }

        if (cs->files[cfi].used) {
            if (out_cfi) {
                *out_cfi = cfi;
            }

            return 1;
        }
    }

    u8 is_dir = pf->is_dir;
    u8 write = pf->write;
    u8 append = pf->append;
    u8 del = pf->delete_on_close;
    u8 inh = pf->inheritable;
    u8 overlapped = pf->overlapped;
    u8 skip_sync_iocp = pf->skip_sync_iocp;
    u64 pos = ofile_pos_get(pf);
    int spos = !is_dir ? ofile_spos_share(pf) : 0;
    char path[VFS_PATH];
    kstrlcpy(path, pf->path, sizeof path);

    VFile lv;
    memset(&lv, 0, sizeof lv);

    if (!is_dir) {
        if (pf->v.d) {
            /* Duplicate the open exFAT FsFile directly (same Node*, no path lookup: FIXFS-5). */
            FsFile *orig_d = pf->v.d;
            pf->refs++;
            lv.d = fs_dup(orig_d);
            file_put(pf);

            if (!lv.d) {
                if (spos > 0) {
                    file32_spos_drop(spos);
                }

                return 0;
            }
        } else if (pf->v.ram) {
            lv.ram = pf->v.ram;
        } else {
            int had_ntfs = pf->v.ntfs != NULL;
            int had_exro = pf->v.exro != NULL;

            if (open_full(path, write ? FS_O_WRITE : 0, write, &lv) != FS_OK) {
                if (spos > 0) {
                    file32_spos_drop(spos);
                }

                return 0;
            }

            if ((had_ntfs && !lv.ntfs) || (had_exro && !lv.exro)) {
                vclose(&lv);

                if (spos > 0) {
                    file32_spos_drop(spos);
                }

                return 0;
            }
        }
    }

    cs = (FState *)child->file_state;
    if (!cs) {
        vclose(&lv);

        if (spos > 0) {
            file32_spos_drop(spos);
        }

        return 0;
    }

    int dst_idx = cfi;
    if (dst_idx < 0) {
        for (int i = 0; i < MAX_OPEN; i++) {
            if (!cs->files[i].used) {
                dst_idx = i;
                break;
            }
        }

        if (dst_idx < 0) {
            vclose(&lv);

            if (spos > 0) {
                file32_spos_drop(spos);
            }

            limit_full(child, LIM_FILES, MAX_OPEN);
            return -1;
        }
    } else if (cs->files[dst_idx].used) {
        vclose(&lv);

        if (spos > 0) {
            file32_spos_drop(spos);
        }

        return 0;
    }

    OFile *cf = &cs->files[dst_idx];
    memset(cf, 0, sizeof *cf);
    cf->used = 1;
    cf->is_dir = is_dir;
    cf->write = write;
    cf->append = append;
    cf->delete_on_close = del;
    cf->inheritable = inh;
    cf->overlapped = overlapped;
    cf->skip_sync_iocp = skip_sync_iocp;
    cf->v = lv;
    cf->pos = pos;
    cf->spos_idx = spos;
    cf->open_serial = next_ofile_serial();
    kstrlcpy(cf->path, path, sizeof cf->path);
    cf->open = 1;
    limit_used(child, LIM_FILES, (u32)dst_idx + 1, MAX_OPEN);

    if (out_cfi) {
        *out_cfi = dst_idx;
    }

    return 1;
}

static int inherit_pipe_into(FState *ps, FState *cs, Process *child, int ppi, int cpi)
{
    PipeEnd *ppe = &ps->pipes[ppi];
    if (!ppe->used) {
        return 0;
    }

    int ki = ppe->kpipe;
    if (ki < 0 || ki >= MAX_KPIPES || !s_kpipes[ki].used) {
        return 0;
    }

    PipeEnd *cpe = &cs->pipes[cpi];
    if (cpe->used) {
        return 1;
    }

    memset(cpe, 0, sizeof *cpe);
    cpe->kpipe = ki;
    cpe->wr_kpipe = ppe->wr_kpipe;
    cpe->npipe_idx = -1;
    cpe->is_write = ppe->is_write;
    cpe->is_server = ppe->is_server;
    cpe->overlapped = ppe->overlapped;
    cpe->skip_sync_iocp = ppe->skip_sync_iocp;
    cpe->inheritable = ppe->inheritable;
    cpe->listening = 0;
    cpe->pcon_slot = ppe->pcon_slot;
    cpe->used = 1;
    cpe->handles = 1;

    if (ppe->wr_kpipe >= 0) {
        s_kpipes[ki].readers++;

        if (ppe->wr_kpipe < MAX_KPIPES && s_kpipes[ppe->wr_kpipe].used) {
            s_kpipes[ppe->wr_kpipe].writers++;
        }

        if (ppe->npipe_idx >= 0 && ppe->npipe_idx < MAX_NPIPES) {
            NamedPipeInst *np = &s_npipes[ppe->npipe_idx];
            if (np->used && ppe->npipe_inst_id && np->inst_id == ppe->npipe_inst_id &&
                np->gen == s_kpipes[ki].npipe_gen) {
                cpe->npipe_idx = ppe->npipe_idx;
                cpe->npipe_inst_id = ppe->npipe_inst_id;
                cpe->listening = ppe->listening;

                if (ppe->is_server) {
                    np->server_open++;
                } else {
                    np->client_open++;
                }
            }
        }
    } else if (ppe->is_write) {
        s_kpipes[ki].writers++;
    } else {
        s_kpipes[ki].readers++;
    }

    limit_used(child, LIM_PIPES, (u32)cpi + 1, MAX_PIPE_ENDS);
    return 1;
}

static int inherit_map_into(Process *parent, Process *child, int pmi, int cmi, u8 new_write,
                            u8 new_exec, int for_dup, int *out_cmi)
{
    FState *ps = parent ? (FState *)parent->file_state : NULL;

    FState *cs = child ? (FState *)child->file_state : NULL;
    if (!ps || !cs || pmi < 0 || pmi >= MAX_MAP) {
        return 0;
    }

    Map *pm = &ps->maps[pmi];
    if (!pm->used) {
        return 0;
    }

    if (cmi >= 0) {
        if (cmi >= MAX_MAP) {
            return 0;
        }

        if (cs->maps[cmi].used) {
            if (out_cmi) {
                *out_cmi = cmi;
            }

            return 1;
        }
    }

    int pfi = pm->file;
    int mshm = pm->shm;
    u64 msize = pm->size;
    u8 minh = pm->inheritable;

    if (mshm >= 0) {
        shm_addref(mshm);
    }

    int cfi = -1;

    if (pfi >= 0) {
        if (pfi >= MAX_OPEN || !ps->files[pfi].used) {
            if (mshm >= 0) {
                shm_drop(mshm);
            }

            return 0;
        }

        if (!for_dup && !cs->files[pfi].used) {
            int fr = inherit_file_into(parent, child, pfi, pfi, &cfi);
            if (fr <= 0) {
                if (mshm >= 0) {
                    shm_drop(mshm);
                }

                return fr;
            }

            cs = (FState *)child->file_state;
            cs->files[cfi].open = 0; /* backing ref only unless file handle itself is inherited */
            cs->files[cfi].refs++;
        } else if ((!for_dup || parent == child) && cs->files[pfi].used &&
                   same_ofile(&ps->files[pfi], &cs->files[pfi], new_write)) {
            cs->files[pfi].refs++;
            cfi = pfi;
        } else {
            int fr = inherit_file_into(parent, child, pfi, -1, &cfi);
            if (fr <= 0) {
                if (mshm >= 0) {
                    shm_drop(mshm);
                }

                return fr;
            }

            cs = (FState *)child->file_state;
            cs->files[cfi].open = 0;
            cs->files[cfi].refs++;
        }
    }

    cs = (FState *)child->file_state;
    if (!cs) {
        if (mshm >= 0) {
            shm_drop(mshm);
        }

        return 0;
    }

    int dst_idx = cmi;
    if (dst_idx < 0) {
        for (int i = 0; i < MAX_MAP; i++) {
            if (!cs->maps[i].used) {
                dst_idx = i;
                break;
            }
        }

        if (dst_idx < 0) {
            if (cfi >= 0) {
                file_put(&cs->files[cfi]);
            }

            if (mshm >= 0) {
                shm_drop(mshm);
            }

            limit_full(child, LIM_MAPS, MAX_MAP);
            return -1;
        }
    } else if (cs->maps[dst_idx].used) {
        if (cfi >= 0) {
            file_put(&cs->files[cfi]);
        }

        if (mshm >= 0) {
            shm_drop(mshm);
        }

        return 0;
    }

    Map *cm = &cs->maps[dst_idx];
    cm->write = new_write;
    cm->exec = new_exec;
    cm->inheritable = minh;
    cm->used = 1;
    cm->file = cfi;
    cm->shm = mshm;
    cm->size = msize;
    limit_used(child, LIM_MAPS, (u32)dst_idx + 1, MAX_MAP);

    if (out_cmi) {
        *out_cmi = dst_idx;
    }

    return 1;
}

static void inherit_same_slot(Process *parent, Process *child, u64 h)
{
    FState *ps = parent ? (FState *)parent->file_state : NULL;

    FState *cs = child ? (FState *)child->file_state : NULL;
    if (!ps || !cs || !h || h == INVALID_HANDLE_VAL) {
        return;
    }

    if (h >= H_MAP0 && h < H_MAP_END && !(h & 3)) {
        u64 mi = (h - H_MAP0) / 4;
        if (mi < MAX_MAP && ps->maps[mi].used) {
            inherit_map_into(parent, child, (int)mi, (int)mi, ps->maps[mi].write, ps->maps[mi].exec,
                             0, NULL);
        }

        return;
    }

    if (h >= H_PIPE0 && h < H_PIPE_END && !(h & 3)) {
        u64 pi = (h - H_PIPE0) / 4;
        if (pi < MAX_PIPE_ENDS && ps->pipes[pi].used) {
            inherit_pipe_into(ps, cs, child, (int)pi, (int)pi);
        }

        return;
    }

    if (h >= H_FILE0 && h < H_MAP0 && !(h & 3)) {
        u64 fi = (h - H_FILE0) / 4;
        if (fi < MAX_OPEN && ps->files[fi].used && ps->files[fi].open) {
            if (!cs->files[fi].used) {
                inherit_file_into(parent, child, (int)fi, (int)fi, NULL);
            } else if (!cs->files[fi].open) {
                cs->files[fi].open = 1;

                if (!cs->files[fi].open_serial) {
                    cs->files[fi].open_serial = next_ofile_serial();
                }
            }
        }

        return;
    }
}

void file32_inherit_handles(Process *parent, Process *child, int inherit_all, const u64 *list,
                            u32 n)
{
    FState *ps = parent ? (FState *)parent->file_state : NULL;

    FState *cs = child ? (FState *)child->file_state : NULL;
    if (!ps || !cs) {
        return;
    }

    if (n > 0 && list) {
        for (u32 i = 0; i < n; i++) {
            inherit_same_slot(parent, child, list[i]);
        }
        return;
    }

    if (!inherit_all) {
        return;
    }

    /* FS-8: inherit inheritable H_FILE handles too (not only pipes and maps). */
    for (int i = 0; i < MAX_OPEN; i++) {
        if (ps->files[i].used && ps->files[i].open && ps->files[i].inheritable) {
            inherit_file_into(parent, child, i, i, NULL);
            ps = parent ? (FState *)parent->file_state : NULL;

            cs = child ? (FState *)child->file_state : NULL;
            if (!ps || !cs) {
                return;
            }
        }
    }
    for (int i = 0; i < MAX_PIPE_ENDS; i++) {
        if (ps->pipes[i].used && ps->pipes[i].inheritable) {
            inherit_pipe_into(ps, cs, child, i, i);
        }
    }
    for (int i = 0; i < MAX_MAP; i++) {
        if (ps->maps[i].used && ps->maps[i].inheritable) {
            inherit_map_into(parent, child, i, i, ps->maps[i].write, ps->maps[i].exec, 0, NULL);
        }
    }
}

static u64 inherit_one_handle(Process *parent, Process *child, u64 h)
{
    FState *ps = parent ? (FState *)parent->file_state : NULL;
    FState *cs = child ? (FState *)child->file_state : NULL;

    if (h == 0 || h == INVALID_HANDLE_VAL || h == H_STDIN || h == H_STDOUT || h == H_STDERR ||
        h == H_NUL) {
        return h;
    }

    if (!ps || !cs) {
        return INVALID_HANDLE_VAL;
    }

    PipeEnd *ppe = pipe_end_in(ps, h);
    if (ppe) {
        int ppi = (int)((h - H_PIPE0) / 4);
        if (cs->pipes[ppi].used && cs->pipes[ppi].kpipe == ppe->kpipe) {
            return h; /* already inherited at exact same slot via HANDLE_LIST */
        }

        int ki = ppe->kpipe;
        if (ki < 0 || ki >= MAX_KPIPES || !s_kpipes[ki].used) {
            return INVALID_HANDLE_VAL;
        }

        int slot = !cs->pipes[ppi].used ? ppi : -1;
        for (int i = 0; slot < 0 && i < MAX_PIPE_ENDS; i++) {
            if (!cs->pipes[i].used) {
                slot = i;
            }
        }

        if (slot < 0) {
            limit_full(child, LIM_PIPES, MAX_PIPE_ENDS);
            return INVALID_HANDLE_VAL;
        }

        return inherit_pipe_into(ps, cs, child, ppi, slot) ? H_PIPE0 + 4ull * (u64)slot
                                                           : INVALID_HANDLE_VAL;
    }

    OFile *pf = file_in(ps, h);
    if (pf) {
        int pfi = (int)((h - H_FILE0) / 4);
        if (cs->files[pfi].used && cs->files[pfi].open) {
            return h;
        }

        int slot = !cs->files[pfi].used ? pfi : -1;
        int out_fi = -1;
        return inherit_file_into(parent, child, pfi, slot, &out_fi) > 0
                   ? H_FILE0 + 4ull * (u64)out_fi
                   : INVALID_HANDLE_VAL;
    }

    return INVALID_HANDLE_VAL;
}

int file32_dup_between(Process *src_p, Process *dst_p, u64 src_h, u32 access, u32 opts, u64 *out_h)
{
    if (!src_p || !dst_p) {
        return 0;
    }

    int pin_src = (src_p != g_proc);
    int pin_dst = (dst_p != g_proc && dst_p != src_p);

    if (pin_src && !proc_pin(src_p)) {
        return 0;
    }

    if (pin_dst && !proc_pin(dst_p)) {
        if (pin_src) {
            proc_unpin(src_p);
        }

        return 0;
    }

    int ret = 0;
    FState *ss = (FState *)src_p->file_state;

    FState *ds = (FState *)dst_p->file_state;
    if (!ss || !ds) {
        goto out;
    }

    if (src_h >= H_MAP0 && src_h < H_MAP_END && !(src_h & 3)) {
        u64 mi = (src_h - H_MAP0) / 4;
        if (mi < MAX_MAP && ss->maps[mi].used) {
            Map *m = &ss->maps[mi];
            u8 nw = m->write, ne = m->exec;

            if (!(opts & DUPLICATE_SAME_ACCESS)) {
                int ww = (access & (FILE_MAP_WRITE | GENERIC_WRITE | GENERIC_ALL)) != 0;

                int we = (access & (FILE_MAP_EXECUTE | GENERIC_EXECUTE)) != 0;
                if ((ww && !m->write) || (we && !m->exec)) {
                    if (opts & 1u) {
                        file32_close_in(src_p, src_h);
                    }

                    fail(ERROR_ACCESS_DENIED);
                    ret = -1;
                    goto out;
                }

                nw = (u8)(ww ? 1 : 0);
                ne = (u8)(we ? 1 : 0);
            }

            int mshm = m->shm;
            int ni = -1;

            int mr = inherit_map_into(src_p, dst_p, (int)mi, -1, nw, ne, 1, &ni);
            if (mr < 0) {
                fail(ERROR_TOO_MANY_OPEN_FILES);
                ret = -1;
                goto out;
            }

            if (mr == 0) {
                fail(ERROR_NOT_ENOUGH_MEMORY);
                ret = -1;
                goto out;
            }

            if (opts & 1u) {
                file32_close_in(src_p, src_h);

                if (mshm >= 0 && src_p != dst_p) {
                    shm_transfer_owner(mshm, src_p->pid, dst_p->pid);
                }
            }

            *out_h = H_MAP0 + 4ull * (u64)ni;
            ret = 1;
            goto out;
        }
    }

    if (src_h >= H_PIPE0 && src_h < H_PIPE_END && !(src_h & 3)) {
        u64 pi = (src_h - H_PIPE0) / 4;
        if (pi < MAX_PIPE_ENDS && ss->pipes[pi].used &&
            !(src_p == dst_p && ss->pipes[pi].npipe_idx >= 0)) {
            int ni = -1;
            for (int i = 0; i < MAX_PIPE_ENDS; i++) {
                if (!ds->pipes[i].used) {
                    ni = i;
                    break;
                }
            }

            if (ni < 0) {
                limit_full(dst_p, LIM_PIPES, MAX_PIPE_ENDS);
                fail(ERROR_TOO_MANY_OPEN_FILES);
                ret = -1;
                goto out;
            }

            if (!inherit_pipe_into(ss, ds, dst_p, (int)pi, ni)) {
                fail(ERROR_INVALID_HANDLE);
                ret = -1;
                goto out;
            }

            if (opts & 1u) {
                file32_close_in(src_p, src_h);
            }

            *out_h = H_PIPE0 + 4ull * (u64)ni;
            ret = 1;
            goto out;
        }
    }

    if (src_h >= H_FILE0 && src_h < H_MAP0 && !(src_h & 3)) {
        u64 fi = (src_h - H_FILE0) / 4;
        if (fi < MAX_OPEN && ss->files[fi].used && ss->files[fi].open) {
            int ni = -1;

            int fr = inherit_file_into(src_p, dst_p, (int)fi, -1, &ni);
            if (fr < 0) {
                fail(ERROR_TOO_MANY_OPEN_FILES);
                ret = -1;
                goto out;
            }

            if (fr == 0) {
                fail(ERROR_INVALID_HANDLE);
                ret = -1;
                goto out;
            }

            if (opts & 1u) {
                file32_close_in(src_p, src_h);
            }

            *out_h = H_FILE0 + 4ull * (u64)ni;
            ret = 1;
            goto out;
        }
    }

out:
    if (pin_dst) {
        proc_unpin(dst_p);
    }

    if (pin_src) {
        proc_unpin(src_p);
    }

    return ret;
}

int file32_inherit_std(Process *parent, Process *child, u64 hIn, u64 hOut, u64 hErr)
{
    if (!child) {
        return 0;
    }

    child->w.std_in = inherit_one_handle(parent, child, hIn);
    child->w.std_out = inherit_one_handle(parent, child, hOut);
    child->w.std_err = inherit_one_handle(parent, child, hErr);
    return 1;
}

/* ------------------------------------------------- Win32 call helpers */

static u64 fail_a(u32 e)
{
    w32_set_err(e);
    return INVALID_ATTRS;
}

static u32 fs_err(int e)
{
    switch (e) {
    case FS_ENOENT: return ERROR_FILE_NOT_FOUND;
    case FS_EEXIST: return ERROR_ALREADY_EXISTS;
    case FS_ENOSPC: return ERROR_DISK_FULL;
    case FS_EINVAL: return ERROR_INVALID_NAME;
    case FS_ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case FS_EISDIR: return ERROR_ACCESS_DENIED;
    case FS_ENOTEMPTY: return ERROR_DIR_NOT_EMPTY;
    case FS_EBUSY: return ERROR_SHARING_VIOLATION;
    case FS_ENOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    case FS_ENODEV: return ERROR_PATH_NOT_FOUND;
    case VFS_EROFS: return ERROR_ACCESS_DENIED;
    case VFS_EMAPPED: return ERROR_USER_MAPPED_FILE;
    }
    return ERROR_IO_DEVICE;
}

/* Win32 tells a missing file (2) from a missing directory on the way to it (3). */
static u32 open_err(int e, const char *full)
{
    char dir[VFS_PATH];
    FsStat st;

    if (e == FS_EEXIST) {
        return ERROR_FILE_EXISTS;
    }

    if (e != FS_ENOENT) {
        return fs_err(e);
    }

    split(full, dir);
    return stat_full(dir, &st) == FS_OK && (st.attr & FS_ATTR_DIR) ? ERROR_FILE_NOT_FOUND
                                                                   : ERROR_PATH_NOT_FOUND;
}

/* A path argument -> full[VFS_PATH]. Returns 0 on success or a Win32 error code. */
static u32 upath_e(u64 p, int wide, char *full)
{
    char name[MAX_PATH];

    i64 n = w32_ucopy(p, wide, name, MAX_PATH);
    if (n < 0) {
        return n == -2 ? ERROR_FILENAME_EXCED_RANGE : ERROR_NOACCESS;
    }

    if (!n || !vfs_full(name, full)) {
        return ERROR_PATH_NOT_FOUND;
    }

    return 0;
}

/* A path argument -> full[VFS_PATH]. Sets the error and returns 0 on failure. */
static int upath(u64 p, int wide, char *full)
{
    u32 err = upath_e(p, wide, full);
    if (!err) {
        return 1;
    }

    w32_set_err(err);
    return 0;
}

static PipeEnd *pipe_of(u64 h, KernelPipe **kp_out)
{
    PipeEnd *pe = pipe_end_in(g_proc ? (FState *)g_proc->file_state : NULL, h);
    if (!pe || pe->kpipe < 0 || pe->kpipe >= MAX_KPIPES || !s_kpipes[pe->kpipe].used) {
        return NULL;
    }

    if (kp_out) {
        *kp_out = &s_kpipes[pe->kpipe];
    }

    return pe;
}

int file32_is_file(u64 h) { return file_of(h) != NULL; }

char file32_handle_drive(u64 h)
{
    OFile *f = file_of(h);
    return (f && f->path[0]) ? up(f->path[0]) : 0;
}

int file32_is_pipe(u64 h) { return pipe_of(h, NULL) != NULL; }

int file32_dup(u64 h)
{
    FState *s = g_proc->file_state;
    OFile *f = file_of(h);
    KernelPipe *kp = NULL;
    PipeEnd *pe = pipe_of(h, &kp);
    u64 i = (h - H_MAP0) / 4;

    if (f) {
        f->open++;
        return 1;
    }

    if (pe) {
        pe->handles++;

        if (pe->wr_kpipe >= 0) {
            kp->readers++;

            if (pe->wr_kpipe < MAX_KPIPES && s_kpipes[pe->wr_kpipe].used) {
                s_kpipes[pe->wr_kpipe].writers++;
            }
        } else if (pe->is_write) {
            kp->writers++;
        } else {
            kp->readers++;
        }

        return 1;
    }

    if (s && h >= H_MAP0 && !(h & 3) && i < MAX_MAP && s->maps[i].used) {
        s->maps[i].used++;
        return 1;
    }

    return 0;
}

int file32_set_handle_info_in(Process *p, u64 h, u32 mask, u32 flags)
{
    FState *s = p ? (FState *)p->file_state : NULL;
    if (!s) {
        return 0;
    }

    u8 inh = (flags & 1u) != 0 ? 1 : 0;

    OFile *f = file_in(s, h);
    if (f) {
        if (mask & 1u) {
            f->inheritable = inh;
        }

        return 1;
    }

    PipeEnd *pe = pipe_end_in(s, h);
    if (pe) {
        if (mask & 1u) {
            pe->inheritable = inh;
        }

        return 1;
    }

    if (h >= H_MAP0 && !(h & 3)) {
        u64 mi = (h - H_MAP0) / 4;
        if (mi < MAX_MAP && s->maps[mi].used) {
            if (mask & 1u) {
                s->maps[mi].inheritable = inh;
            }

            return 1;
        }
    }

    return 0;
}

int file32_set_handle_info(u64 h, u32 mask, u32 flags)
{
    return file32_set_handle_info_in(g_proc, h, mask, flags);
}

int file32_get_handle_info(u64 h, u32 *flags)
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;
    if (!s || !flags) {
        return 0;
    }

    OFile *f = file_in(s, h);
    if (f) {
        *flags = f->inheritable ? 1u : 0u;
        return 1;
    }

    PipeEnd *pe = pipe_end_in(s, h);
    if (pe) {
        *flags = pe->inheritable ? 1u : 0u;
        return 1;
    }

    if (h >= H_MAP0 && !(h & 3)) {
        u64 mi = (h - H_MAP0) / 4;
        if (mi < MAX_MAP && s->maps[mi].used) {
            *flags = s->maps[mi].inheritable ? 1u : 0u;
            return 1;
        }
    }

    return 0;
}

int file32_cancel_sync_io(u64 hThread)
{
    w32_set_err(ERROR_NOT_FOUND);

    Thread *t = sync_thread_of(hThread);
    if (!t) {
        return 0;
    }

    if (!t->sync_io_chan) {
        return 0;
    }

    t->sync_io_cancel = 1;
    sched_wake(t->sync_io_chan);
    w32_set_err(0);
    return 1;
}

static int s_flock_wait;

int file32_close_in(Process *p, u64 h)
{
    if (!p) {
        return 0;
    }

    int pinned = 0;

    if (p != g_proc) {
        if (!proc_pin(p)) {
            return 0;
        }

        pinned = 1;
    }

    int ret = 0;

    FState *s = (FState *)p->file_state;
    if (!s) {
        goto out;
    }

    OFile *f = file_in(s, h);
    PipeEnd *pe = pipe_end_in(s, h);
    u64 i = (h - H_MAP0) / 4;

    if (f) {
        if (--f->open == 0) {
            flock_cancel_owner(p, f->open_serial);
            flock_release_owner(p->pid, f->open_serial);
            /* Always wake synchronous LockFileEx waiters in case one was blocked on this handle. */
            sched_wake(&s_flock_wait);

            if (f->is_dir) {
                dir_watch_cancel_proc(p, (int)(f - s->files), 0, 1, 0);
            }

            f->refs++;
            file_put(f);
        }

        ret = 1;
        goto out;
    }

    if (pe) {
        int ki = pe->kpipe, wki = pe->wr_kpipe, wr = pe->is_write;
        int ni = pe->npipe_idx, srv = pe->is_server;
        int last = (pe->handles <= 1);

        if (pe->handles > 1) {
            pe->handles--;
        } else {
            int wki_eff = wki >= 0 ? wki : ki;

            if (ki >= 0 && ki < MAX_KPIPES) {
                pipe_pend_rd_cancel(&s_kpipes[ki], NULL, pe, 0);
            }

            if (wki_eff >= 0 && wki_eff < MAX_KPIPES && s_kpipes[wki_eff].pend_wr_cnt) {
                pipe_pend_wr_cancel(&s_kpipes[wki_eff], p, pe, 0, 0);
            }

            if (srv && ni >= 0 && ni < MAX_NPIPES) {
                npipe_cancel_ov_connect(&s_npipes[ni], NULL, pe, 0);
            }

            pe->used = 0;
            pe->handles = 0;
            pe->iocp_port = 0;
            pe->listening = 0;
            pe->pcon_slot = -1;
            pe->serial++;
        }

        if (wki >= 0) {
            u32 kp_gen =
                (ki >= 0 && ki < MAX_KPIPES && s_kpipes[ki].used) ? s_kpipes[ki].npipe_gen : 0;
            u32 inst_id = pe->npipe_inst_id;
            kpipe_drop(ki, 0, 1);
            kpipe_drop(wki, 1, 1);

            if (last) {
                npipe_release_end(ni, srv, inst_id, kp_gen);
            }
        } else {
            kpipe_drop(ki, wr, 1);
        }

        ret = 1;
        goto out;
    }

    if (h >= H_MAP0 && !(h & 3) && i < MAX_MAP && s->maps[i].used) {
        if (--s->maps[i].used == 0) {
            int mfile = s->maps[i].file;
            int mshm = s->maps[i].shm;
            s->maps[i].file = -1;
            s->maps[i].shm = -1;

            if (mshm >= 0) {
                shm_drop(mshm);
            }

            if (mfile >= 0) {
                file_put(&s->files[mfile]);
            }
        }

        ret = 1;
        goto out;
    }

out:
    if (pinned) {
        proc_unpin(p);
    }

    return ret;
}

int file32_close(u64 h) { return file32_close_in(g_proc, h); }

/* Move n bytes between user memory at ubuf and the open disk file f, which
   the caller holds a reference to. Returns a Win32 error code (0 = ok) and
   the number of bytes done. */
u32 disk_io(OFile *f, u64 pos, u64 ubuf, u64 n, int write, u64 *done)
{
    u64 pages;
    u32 err = 0;
    void *kb;
    *done = 0;

    if (!n) {
        return 0;
    }

    /* A read goes from the device straight into the caller's pages. They are
       pinned meanwhile, so they stay this process's memory while the thread
       blocks; the file systems and drivers store into them only by DMA or
       disk_copy_out(), which does not fault on a page made read-only
       meanwhile. In parts of ZC_BYTES, so that other threads can use the
       volume in between. Without a free pin slot: a kernel buffer. */
    while (!write && *done < n) {
        u64 va = ubuf + *done, c = n - *done < ZC_BYTES ? n - *done : ZC_BYTES,
            first = va & ~(u64)(PAGE_SIZE - 1);
        if (!vm_user_fill(va, c, 1)) {
            return ERROR_NOACCESS;
        }

        int pin = vm_pin(first, (va + c - first + PAGE_SIZE - 1) / PAGE_SIZE, 1);
        if (!pin) {
            break;
        }

        i64 r = vread(&f->v, pos + *done, (void *)va, c);
        if (r > 0) {
            if (f->v.d) {
                u64 fkey = fs_key(f->v.d);
                if (fkey) {
                    file32_fshm_sync_read(fkey, pos + *done, (void *)va, (u64)r);
                }
            }

            /* DMA and disk_copy_out bypass user PTE writes; set PTE_D so private
               writable file views write back pages filled by ReadFile. */
            vm_mark_dirty(first, (va + (u64)r - first + PAGE_SIZE - 1) / PAGE_SIZE);
        }

        vm_unpin(pin);

        if (r < 0) {
            return fs_err((int)r);
        }

        *done += (u64)r;

        if ((u64)r < c) {
            return 0; /* end of file */
        }
    }

    if (*done == n) {
        return 0;
    }

    pages = n - *done < IO_PAGES * PAGE_SIZE ? (n - *done + PAGE_SIZE - 1) / PAGE_SIZE : IO_PAGES;
    if ((kb = io_buf(&pages)) == NULL) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    while (*done < n) {
        u64 c = n - *done < pages * PAGE_SIZE ? n - *done : pages * PAGE_SIZE;
        i64 r;

        if (write) {
            if (f->v.ntfs || f->v.exro) {
                err = ERROR_ACCESS_DENIED;
                break;
            }

            if (!vm_user_fill(ubuf + *done, c, 0)) {
                err = ERROR_NOACCESS;
                break;
            }

            memcpy(kb, (const void *)(ubuf + *done), c);

            r = fs_write(f->v.d, pos + *done, kb, c);
            if (r > 0 && f->v.d) {
                u64 fkey = fs_key(f->v.d);
                if (fkey) {
                    file32_fshm_sync_write(fkey, pos + *done, kb, (u64)r);
                }
            }
        } else {
            r = vread(&f->v, pos + *done, kb, c);
            if (r > 0) { /* the memory may be gone since we blocked */
                if (f->v.d) {
                    u64 fkey = fs_key(f->v.d);
                    if (fkey) {
                        file32_fshm_sync_read(fkey, pos + *done, kb, (u64)r);
                    }
                }

                if (!vm_user_fill(ubuf + *done, (u64)r, 1)) {
                    err = ERROR_NOACCESS;
                    break;
                }

                memcpy((void *)(ubuf + *done), kb, (u64)r);
            }
        }

        if (r < 0) {
            err = fs_err((int)r);
            break;
        }

        *done += (u64)r;

        if ((u64)r < c) {
            break; /* end of file (or disk full) */
        }
    }
    pages_free(kb, pages);
    return err;
}

static u64 file_size(OFile *f)
{
    if (f->v.ram) {
        return f->v.ram->size;
    }

    f->refs++;
    u64 s = vsize(&f->v);
    file_put(f);
    return s;
}

/* ------------------------------------------------ open, read, write */

static u64 open_named_pipe(const char *pname, int overlapped, u8 inheritable);

/* CreateFileA/W(name, access, share, sa, disposition, flags, template) */
static u64 create_file(u64 *a, int wide)
{
    static const u32 k_flags[6] = {
        0, FS_O_CREATE | FS_O_EXCL, FS_O_CREATE | FS_O_TRUNC, 0, FS_O_CREATE, FS_O_TRUNC};
    char raw[MAX_PATH], full[VFS_PATH];
    FState *s = g_proc->file_state;
    u32 access = (u32)a[1], disp = (u32)a[4];
    int write = (access & WRITE_ACCESS) != 0, i, e, existed;
    u8 inh = sa_inheritable(a[3]);
    FsStat st;
    OFile *f;

    i64 rn = w32_ucopy(a[0], wide, raw, sizeof raw);
    if (rn > 0) {
        const char *dn = raw;
        if (dn[0] == '\\' && dn[1] == '\\' && (dn[2] == '.' || dn[2] == '?') && dn[3] == '\\') {
            dn += 4;
        }

        if (!kstrnicmp(dn, "pipe\\", 5)) {
            return open_named_pipe(dn + 5, ((u32)a[5] & FILE_FLAG_OVERLAPPED) != 0, inh);
        }

        if (!kstricmp(dn, "CONIN$")) {
            w32_set_err(0);
            return (g_proc && g_proc->w.pcon_id) ? g_proc->w.std_in : H_STDIN;
        }

        if (!kstricmp(dn, "CONOUT$")) {
            w32_set_err(0);
            return (g_proc && g_proc->w.pcon_id) ? g_proc->w.std_out : H_STDOUT;
        }

        if (!kstricmp(dn, "CON")) {
            w32_set_err(0);
            return write ? ((g_proc && g_proc->w.pcon_id) ? g_proc->w.std_out : H_STDOUT)
                         : ((g_proc && g_proc->w.pcon_id) ? g_proc->w.std_in : H_STDIN);
        }

        if (!kstricmp(dn, "NUL")) {
            w32_set_err(0);
            return H_NUL;
        }
    }

    if (!upath(a[0], wide, full)) {
        return INVALID_HANDLE_VAL;
    }

    if (disp < CREATE_NEW || disp > TRUNCATE_EXISTING) {
        return fail_h(ERROR_INVALID_PARAMETER);
    }

    if (!s) {
        return fail_h(ERROR_NOT_ENOUGH_MEMORY);
    }

    for (i = 0; i < MAX_OPEN && s->files[i].used; i++) {
    }

    if (i == MAX_OPEN) {
        limit_full(g_proc, LIM_FILES, MAX_OPEN);
        return fail_h(ERROR_TOO_MANY_OPEN_FILES);
    }

    limit_used(g_proc, LIM_FILES, (u32)i + 1, MAX_OPEN);
    f = &s->files[i];
    f->used = 1; /* reserved: what follows may block */
    /* Only CREATE_ALWAYS and OPEN_ALWAYS report whether the file existed. */
    existed = (disp == 2 || disp == 4) && stat_full(full, &st) == FS_OK;

    if ((k_flags[disp] & FS_O_TRUNC) && full[0] == 'C') {
        /* Open without truncating first so we can check active file mappings (FSCACHE-3). */
        e = open_full(full, (k_flags[disp] & ~FS_O_TRUNC) | FS_O_WRITE, 1, &f->v);
        if (e == FS_OK && f->v.d) {
            u64 fkey = fs_key(f->v.d);
            if (fkey && file32_fshm_min_size(fkey) > 0) {
                vclose(&f->v);
                memset(f, 0, sizeof *f);
                return fail_h(ERROR_USER_MAPPED_FILE);
            }

            if (fs_size(f->v.d) > 0) {
                e = fs_truncate_checked(f->v.d, 0, file32_fshm_min_size);
                if (e != FS_OK) {
                    vclose(&f->v);
                    memset(f, 0, sizeof *f);
                    return fail_h(e == FS_EBUSY ? ERROR_USER_MAPPED_FILE : open_err(e, full));
                }
            }
        }
    } else {
        e = open_full(full, k_flags[disp], write, &f->v);
    }

    if (e == FS_EISDIR && ((u32)a[5] & 0x02000000u) &&
        (disp == OPEN_EXISTING || disp == OPEN_ALWAYS)) {
        /* FILE_FLAG_BACKUP_SEMANTICS: open existing directory as a metadata handle. */
        int c_rw = write && (full[0] == 'C' || full[0] == 'c');
        f->is_dir = 1;
        f->write = (u8)c_rw;
        f->append = 0;
        f->delete_on_close = (((u32)a[5] & 0x04000000u) != 0 && c_rw) ? 1 : 0;
        f->inheritable = inh;
        f->pos = 0;
        f->open_serial = next_ofile_serial();
        kstrlcpy(f->path, full, sizeof f->path);
        f->open = 1;
        w32_set_err(disp == OPEN_ALWAYS ? ERROR_ALREADY_EXISTS : 0);
        return H_FILE0 + 4ull * (u64)i;
    }

    if (e != FS_OK) {
        memset(f, 0, sizeof *f);
        return fail_h(open_err(e, full));
    }

    f->write = (u8)write;
    f->append =
        (access & FILE_APPEND_DATA) && !(access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA));

    f->delete_on_close = (((u32)a[5] & 0x04000000u) != 0 && write && !f->v.ram && !f->v.ntfs &&
                          !f->v.exro && vfs_ring3_may_delete(full))
                             ? 1
                             : 0;
    if (f->delete_on_close && f->v.d) {
        fs_mark_delete_on_close(f->v.d, 1);
    }

    f->inheritable = inh;
    f->overlapped = (((u32)a[5] & FILE_FLAG_OVERLAPPED) != 0) ? 1 : 0;
    f->pos = 0;
    f->open_serial = next_ofile_serial();
    kstrlcpy(f->path, full, sizeof f->path);
    f->open = 1;

    if (!existed && write) {
        file32_dir_watch_notify_ex(full, FILE_ACTION_ADDED, 0);
    } else if (existed && (disp == CREATE_ALWAYS || disp == TRUNCATE_EXISTING)) {
        file32_dir_watch_notify_ex(full, FILE_ACTION_MODIFIED, 0);
    }

    w32_set_err((disp == CREATE_ALWAYS || disp == OPEN_ALWAYS) && existed ? ERROR_ALREADY_EXISTS
                                                                          : 0);
    return H_FILE0 + 4ull * (u64)i;
}

u64 CreateFileA(u64 *a) { return create_file(a, 0); }

u64 CreateFileW(u64 *a) { return create_file(a, 1); }

/* ReOpenFile(hOriginalFile, dwDesiredAccess, dwShareMode, dwFlagsAndAttributes) */
u64 ReOpenFile(u64 *a)
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;

    OFile *orig = file_of(a[0]);
    if (!s || !orig || !orig->path[0]) {
        return fail_h(ERROR_INVALID_HANDLE);
    }

    char full[VFS_PATH];
    kstrlcpy(full, orig->path, sizeof full);
    int was_dir = orig->is_dir;
    u32 access = (u32)a[1];
    int write = (access & WRITE_ACCESS) != 0;
    int i;
    for (i = 0; i < MAX_OPEN && s->files[i].used; i++) {
    }

    if (i == MAX_OPEN) {
        limit_full(g_proc, LIM_FILES, MAX_OPEN);
        return fail_h(ERROR_TOO_MANY_OPEN_FILES);
    }

    limit_used(g_proc, LIM_FILES, (u32)i + 1, MAX_OPEN);
    OFile *f = &s->files[i];
    f->used = 1;

    if (was_dir) {
        f->is_dir = 1;
        f->write = 0;
        f->append = 0;
        f->pos = 0;
        f->open_serial = next_ofile_serial();
        kstrlcpy(f->path, full, sizeof f->path);
        f->open = 1;
        w32_set_err(0);
        return H_FILE0 + 4ull * (u64)i;
    }

    int e = open_full(full, write ? FS_O_WRITE : 0, write, &f->v);
    if (e != FS_OK) {
        memset(f, 0, sizeof *f);
        return fail_h(open_err(e, full));
    }

    f->write = (u8)write;
    f->append =
        (access & FILE_APPEND_DATA) && !(access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA));
    f->overlapped = (((u32)a[3] & FILE_FLAG_OVERLAPPED) != 0) ? 1 : 0;
    f->pos = 0;
    f->open_serial = next_ofile_serial();
    kstrlcpy(f->path, full, sizeof f->path);
    f->open = 1;
    w32_set_err(0);
    return H_FILE0 + 4ull * (u64)i;
}

/* ReadFile / WriteFile(h, buf, n, &done, overlapped) on a file handle. With
   an OVERLAPPED the offset comes from it and the file position stays. */
static u64 file_rw(u64 *a, int write)
{
    u64 buf = a[1], pn = a[3], ov = a[4], pos, done = 0;
    u32 n = (u32)a[2], err = 0;
    /* Committed pages of the buffer get their memory (and file-view pages
       are read) before any state is taken: this may release the BKL. The
       range is checked below, in the order of the errors. */
    vm_user_fill(buf, n, !write);

    OFile *f = file_of(a[0]);
    if (!f) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (f->is_dir) {
        return fail(ERROR_ACCESS_DENIED);
    }

    if (!w32_uok(buf, n, !write) || (pn && !w32_uok(pn, 4, 1)) ||
        (ov && !w32_uok(ov, sizeof(WinOverlapped), 1))) {
        return fail(ERROR_NOACCESS);
    }

    if (write && (!f->write || f->v.ram || f->v.ntfs || f->v.exro)) {
        return fail(ERROR_ACCESS_DENIED);
    }

    pos = ov ? *(const u64 *)(ov + 16) : ofile_pos_get(f);
    f->refs++;

    if (write && (f->append || pos == ~0ull)) {
        pos = vsize(&f->v);
    }

    if (flock_check_io(f, pos, n, write)) {
        file_put(f);

        if (pn && w32_uok(pn, 4, 1)) {
            *(u32 *)pn = 0;
        }

        if (ov && w32_uok(ov, sizeof(WinOverlapped), 1)) {
            WinOverlapped *wov = (WinOverlapped *)ov;
            wov->internal = STATUS_FILE_LOCK_CONFLICT;
            wov->internal_high = 0;
        }

        return fail(ERROR_LOCK_VIOLATION);
    }

    if (f->v.ram) {
        done = (u64)vread(&f->v, pos, (void *)buf, n);
    } else {
        err = disk_io(f, pos, buf, n, write, &done);
    }

    if (!ov) {
        ofile_pos_set(f, pos + done);
    }

    char wpath[VFS_PATH];

    int notify_wr = (write && !err && done > 0 && f->path[0]);
    if (notify_wr) {
        kstrlcpy(wpath, f->path, sizeof wpath);
    }

    file_put(f);

    if (notify_wr) {
        file32_dir_watch_notify_ex(wpath, FILE_ACTION_MODIFIED, 0);
    }

    if (pn && w32_uok(pn, 4, 1)) {
        *(u32 *)pn = (u32)done;
    }

    int is_eof = (!err && ov && !write && !done && n);

    if (ov && w32_uok(ov, sizeof(WinOverlapped), 1)) {
        WinOverlapped *wov = (WinOverlapped *)ov;
        wov->internal = err ? STATUS_UNSUCCESSFUL : (is_eof ? STATUS_END_OF_FILE : 0);
        wov->internal_high = done;
    }

    if (err) {
        return fail(err);
    }

    if (is_eof) {
        return fail(ERROR_HANDLE_EOF);
    }

    return 1;
}

static PipeEnd *pipe_rw_end(u64 h, int write, KernelPipe **kp_out)
{
    KernelPipe *kp = NULL;

    PipeEnd *pe = pipe_of(h, &kp);
    if (!pe) {
        return NULL;
    }

    if (pe->wr_kpipe >= 0) {
        int ki = write ? pe->wr_kpipe : pe->kpipe;
        if (ki < 0 || ki >= MAX_KPIPES || !s_kpipes[ki].used) {
            return NULL;
        }

        if (kp_out) {
            *kp_out = &s_kpipes[ki];
        }

        return pe;
    }

    if ((int)pe->is_write != write) {
        return NULL;
    }

    if (kp_out) {
        *kp_out = kp;
    }

    return pe;
}

static u64 pipe_broken(u64 pn, u64 ov, u32 done)
{
    if (pn && w32_uok(pn, 4, 1)) {
        *(u32 *)pn = done;
    }

    if (ov && w32_uok(ov, sizeof(WinOverlapped), 1)) {
        *(u64 *)(ov + 0) = STATUS_PIPE_BROKEN;
        *(u64 *)(ov + 8) = done;
    }

    return fail(ERROR_BROKEN_PIPE);
}

static NamedPipeInst *npipe_server_of(PipeEnd *pe);

static int pipe_is_listening(PipeEnd *pe)
{
    if (!pe || !pe->is_server) {
        return 0;
    }

    NamedPipeInst *np = npipe_server_of(pe);
    if (np) {
        int lst = (np->used && np->server_open && !np->connected) ? 1 : 0;
        pe->listening = (u8)lst;
        return lst;
    }

    return 0;
}

static u64 pipe_rw(u64 *a, int write)
{
    u64 h = a[0], buf = a[1], pn = a[3], ov = a[4];
    u32 n = (u32)a[2], done = 0;
    KernelPipe *kp = NULL;

    PipeEnd *pe = pipe_rw_end(h, write, &kp);
    if (!pe) {
        return fail(ERROR_ACCESS_DENIED);
    }

    u32 ser = pe->serial;

    if (!w32_uok(buf, n, !write) || (pn && !w32_uok(pn, 4, 1)) ||
        (ov && !w32_uok(ov, sizeof(WinOverlapped), 1))) {
        return fail(ERROR_NOACCESS);
    }

    if (pipe_is_listening(pe)) {
        return fail(ERROR_PIPE_LISTENING);
    }

    if (kp->detached) {
        return pipe_broken(pn, ov, 0);
    }

    if (!write) {
        if (ov && (pe->overlapped || pe->iocp_port)) {
            if (kp->len == 0) {
                if (!kp->writers) {
                    return pipe_broken(pn, ov, 0);
                }

                u64 ev = *(const u64 *)(ov + 24);
                kp->pend_rd.active = 1;
                kp->pend_rd.proc = g_proc;
                kp->pend_rd.pe = pe;
                kp->pend_rd.pe_serial = ser;
                kp->pend_rd.buf = buf;
                kp->pend_rd.len = n;
                kp->pend_rd.ov = ov;
                kp->pend_rd.ev = ev;
                *(u64 *)(ov + 0) = STATUS_PENDING;
                *(u64 *)(ov + 8) = 0;

                if (ev & ~1ull) {
                    u64 eb[1] = {ev & ~1ull};
                    ResetEvent(eb);
                }

                return fail(ERROR_IO_PENDING);
            }
        }

        g_thread->sync_io_cancel = 0;
        for (;;) {
            pe = pipe_rw_end(h, 0, &kp);
            if (!pe || pe->serial != ser) {
                return fail(ERROR_INVALID_HANDLE);
            }

            if (pipe_is_listening(pe)) {
                return fail(ERROR_PIPE_LISTENING);
            }

            if (kp->detached) {
                return pipe_broken(pn, ov, 0);
            }

            if (kp->len > 0) {
                break;
            }

            if (!kp->writers) {
                return pipe_broken(pn, ov, 0);
            }

            g_thread->sync_io_chan = &kp->rd;
            sched_block(&kp->rd, 0);
            g_thread->sync_io_chan = NULL;
            proc_check_kill();

            if (g_thread->sync_io_cancel) {
                g_thread->sync_io_cancel = 0;
                return fail(ERROR_OPERATION_ABORTED);
            }
        }

        u32 take = n < kp->len ? n : kp->len;
        if (take) {
            if (!w32_uok(buf, take, 1)) {
                return fail(ERROR_NOACCESS);
            }

            u32 first = kp->cap - kp->rd;
            if (first > take) {
                first = take;
            }

            memcpy((void *)buf, kp->buf + kp->rd, first);

            if (take > first) {
                memcpy((u8 *)buf + first, kp->buf, take - first);
            }

            kp->rd = (kp->rd + take) % kp->cap;
            kp->len -= take;
            pipe_note_read(kp, g_proc);
            done = take;
            pipe_complete_pend_wr(kp, 0);
            sched_wake(&kp->wr);
        }

        if (pn && w32_uok(pn, 4, 1)) {
            *(u32 *)pn = done;
        }

        if (ov && w32_uok(ov, sizeof(WinOverlapped), 1)) {
            *(u64 *)(ov + 0) = 0;
            *(u64 *)(ov + 8) = done;

            u64 ev = *(const u64 *)(ov + 24);
            if (ev & ~1ull) {
                u64 eb[1] = {ev & ~1ull};
                SetEvent(eb);
            }

            if (pe->iocp_port && !pe->skip_sync_iocp && !(ev & 1ull)) {
                iocp_post_proc(g_proc, pe->iocp_port, done, pe->iocp_key, ov);
            }
        }

        return 1;
    }

    g_thread->sync_io_cancel = 0;
    /* M6: propagate writer's privacy/tx taint onto named pipe even on inherited/duplicated handles.
     */
    pipe_note_npipe_write(pe, g_proc);
    int async_wr =
        (ov && !g_proc->is_wow64 && (pe->overlapped || pe->iocp_port) && !kp->pcon_in_slot1);
    int pcon_cc_sent = 0;

    if (kp->pcon_in_slot1 && n > 0) {
        extern int pcon_on_ctrl_c_write(int slot, u32 gen);

        if (w32_uok(buf, n, 0)) {
            const u8 *src = (const u8 *)buf;
            for (u32 ci = 0; ci < n; ci++) {
                if (src[ci] == 0x03u) {
                    if (pcon_on_ctrl_c_write((int)kp->pcon_in_slot1 - 1, kp->pcon_in_gen)) {
                        pcon_cc_sent = 1;
                    }

                    break;
                }
            }
        }
    }

    while (done < n) {
        pe = pipe_rw_end(h, 1, &kp);
        if (!pe || pe->serial != ser) {
            return fail(ERROR_INVALID_HANDLE);
        }

        if (pipe_is_listening(pe)) {
            return fail(ERROR_PIPE_LISTENING);
        }

        if (kp->detached || !kp->readers) {
            return pipe_broken(pn, ov, done);
        }

        u32 avail = kp->cap - kp->len;
        if (kp->pend_wr_cnt > 0 || !avail) {
            if (async_wr) {
                if (!w32_uok(ov, sizeof(WinOverlapped), 1)) {
                    return fail(ERROR_NOACCESS);
                }

                if (kp->pend_wr_cnt >= MAX_PIPE_PEND_WR) {
                    return fail(ERROR_NOT_ENOUGH_MEMORY);
                }

                u64 ev = *(const u64 *)(ov + 24);
                PendPipeWr *pw = &kp->pend_wr[kp->pend_wr_cnt++];
                pw->active = 1;
                pw->proc = g_proc;
                pw->pe = pe;
                pw->pe_serial = ser;
                pw->buf = buf;
                pw->len = n;
                pw->done = done;
                pw->ov = ov;
                pw->ev = ev;
                *(u64 *)(ov + 0) = STATUS_PENDING;
                *(u64 *)(ov + 8) = 0;

                if (ev & ~1ull) {
                    u64 eb[1] = {ev & ~1ull};
                    ResetEvent(eb);
                }

                return fail(ERROR_IO_PENDING);
            }

            g_thread->sync_io_chan = &kp->wr;
            sched_block(&kp->wr, 0);
            g_thread->sync_io_chan = NULL;
            proc_check_kill();

            if (g_thread->sync_io_cancel) {
                g_thread->sync_io_cancel = 0;

                if (pn && w32_uok(pn, 4, 1)) {
                    *(u32 *)pn = done;
                }

                if (ov && w32_uok(ov, sizeof(WinOverlapped), 1)) {
                    *(u64 *)(ov + 0) = STATUS_CANCELLED;
                    *(u64 *)(ov + 8) = done;
                }

                return fail(ERROR_OPERATION_ABORTED);
            }

            continue;
        }

        u32 chunk = n - done;
        if (chunk > avail) {
            chunk = avail;
        }

        if (!w32_uok(buf + done, chunk, 0)) {
            return fail(ERROR_NOACCESS);
        }

        /* CON-8: strip 0x03 bytes already delivered as Ctrl+C above. */
        if (pcon_cc_sent) {
            const u8 *src = (const u8 *)buf + done;
            for (u32 ci = 0; ci < chunk; ci++) {
                if (src[ci] == 0x03u) {
                    continue;
                }

                kp->buf[kp->wr] = src[ci];
                kp->wr = (kp->wr + 1) % kp->cap;
                kp->len++;
            }
            done += chunk;
            pipe_complete_pend_rd(kp, 0);
            sched_wake(&kp->rd);
            continue;
        }

        u32 first = kp->cap - kp->wr;
        if (first > chunk) {
            first = chunk;
        }

        memcpy(kp->buf + kp->wr, (const u8 *)buf + done, first);

        if (chunk > first) {
            memcpy(kp->buf, (const u8 *)buf + done + first, chunk - first);
        }

        kp->wr = (kp->wr + chunk) % kp->cap;
        kp->len += chunk;
        pipe_note_write(kp);
        done += chunk;
        pipe_complete_pend_rd(kp, 0);
        sched_wake(&kp->rd);
    }

    if (pn && w32_uok(pn, 4, 1)) {
        *(u32 *)pn = done;
    }

    if (ov && w32_uok(ov, sizeof(WinOverlapped), 1)) {
        *(u64 *)(ov + 0) = 0;
        *(u64 *)(ov + 8) = done;

        u64 ev = *(const u64 *)(ov + 24);
        if (ev & ~1ull) {
            u64 eb[1] = {ev & ~1ull};
            SetEvent(eb);
        }

        if (pe->iocp_port && !pe->skip_sync_iocp && !(ev & 1ull)) {
            iocp_post_proc(g_proc, pe->iocp_port, done, pe->iocp_key, ov);
        }
    }

    return 1;
}

static void pipe_end_init(PipeEnd *pe, int rki, int wki, int ni, int is_wr, int is_srv, int ov,
                          u8 inh)
{
    pe->kpipe = rki;
    pe->wr_kpipe = wki;
    pe->npipe_idx = ni;
    pe->is_write = (u8)is_wr;
    pe->is_server = (u8)is_srv;
    pe->overlapped = ov != 0;
    pe->skip_sync_iocp = 0;
    pe->inheritable = inh;
    pe->listening = 0;
    pe->pcon_slot = -1;
    pe->iocp_port = 0;
    pe->iocp_key = 0;
    pe->used = 1;
    pe->handles = 1;
}

static void kpipe_log_full(void)
{
    static int s_logged;
    static u64 s_tick;
    static u32 s_sup;

    if (!s_logged || g_ticks - s_tick >= 5000u) {
        kprintf("file32: global KernelPipe pool full (%u)%s\n", MAX_KPIPES,
                s_sup ? " (rate-limited)" : "");
        s_logged = 1;
        s_tick = g_ticks;
        s_sup = 0;
    } else {
        s_sup++;
    }
}

u64 CreatePipe(u64 *a) /* (&hRead, &hWrite, sa, nSize) */
{
    FState *s = g_proc->file_state;

    if (!w32_uok(a[0], 8, 1) || !w32_uok(a[1], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (!s) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    u8 inh = sa_inheritable(a[2]);
    int ki = -1, ri = -1, wi = -1;
    for (int i = 0; i < MAX_KPIPES; i++) {
        if (!s_kpipes[i].used) {
            ki = i;
            break;
        }
    }

    if (ki < 0) {
        kpipe_log_full();
        return fail(ERROR_TOO_MANY_OPEN_FILES);
    }

    for (int i = 0; i < MAX_PIPE_ENDS; i++) {
        if (s->pipes[i].used) {
            continue;
        }

        if (ri < 0) {
            ri = i;
        } else {
            wi = i;
            break;
        }
    }

    if (ri < 0 || wi < 0) {
        limit_full(g_proc, LIM_PIPES, MAX_PIPE_ENDS);
        return fail(ERROR_TOO_MANY_OPEN_FILES);
    }

    limit_used(g_proc, LIM_PIPES, (u32)wi + 1, MAX_PIPE_ENDS);

    u8 *buf = pages_alloc(PIPE_PAGES, 0);
    if (!buf) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    KernelPipe *kp = &s_kpipes[ki];
    memset(kp, 0, sizeof *kp);
    kp->used = 1;
    kp->buf = buf;
    kp->cap = PIPE_CAP;
    kp->readers = 1;
    kp->writers = 1;
    pipe_end_init(&s->pipes[ri], ki, -1, -1, 0, 0, 0, inh);
    pipe_end_init(&s->pipes[wi], ki, -1, -1, 1, 0, 0, inh);
    *(u64 *)a[0] = H_PIPE0 + 4ull * (u64)ri;
    *(u64 *)a[1] = H_PIPE0 + 4ull * (u64)wi;
    return 1;
}

/* PeekNamedPipe(hPipe, lpBuf, nBufSize, lpBytesRead, lpTotalAvail, lpLeftThisMsg) */
u64 PeekNamedPipe(u64 *a)
{
    KernelPipe *kp = NULL;

    PipeEnd *pe = pipe_of(a[0], &kp);
    if (!pe) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (pipe_is_listening(pe)) {
        return fail(ERROR_PIPE_LISTENING);
    }

    if (kp->detached || (kp->len == 0 && !kp->writers)) {
        return fail(ERROR_BROKEN_PIPE);
    }

    u32 want = (u32)a[2];
    if (a[1] && want && !w32_uok(a[1], want, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (a[3] && !w32_uok(a[3], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (a[4] && !w32_uok(a[4], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (a[5] && !w32_uok(a[5], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 copy = (a[1] && want) ? (want < kp->len ? want : kp->len) : 0;
    if (copy) {
        u32 first = kp->cap - kp->rd;
        if (first > copy) {
            first = copy;
        }

        memcpy((void *)a[1], kp->buf + kp->rd, first);

        if (copy > first) {
            memcpy((u8 *)a[1] + first, kp->buf, copy - first);
        }
    }

    if (a[3]) {
        *(u32 *)a[3] = copy;
    }

    if (a[4]) {
        *(u32 *)a[4] = kp->len;
    }

    if (a[5]) {
        *(u32 *)a[5] = kp->len;
    }

    return 1;
}

/* GetNamedPipeInfo(hNamedPipe, lpFlags, lpOutBufferSize, lpInBufferSize, lpMaxInstances) */
u64 GetNamedPipeInfo(u64 *a)
{
    PipeEnd *pe = pipe_of(a[0], NULL);
    if (!pe) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if ((a[1] && !w32_uok(a[1], 4, 1)) || (a[2] && !w32_uok(a[2], 4, 1)) ||
        (a[3] && !w32_uok(a[3], 4, 1)) || (a[4] && !w32_uok(a[4], 4, 1))) {
        return fail(ERROR_NOACCESS);
    }

    if (a[1]) {
        *(u32 *)a[1] = pe->is_server ? PIPE_SERVER_END : PIPE_CLIENT_END; /* PIPE_TYPE_BYTE */
    }

    if (a[2]) {
        *(u32 *)a[2] = PIPE_CAP;
    }

    if (a[3]) {
        *(u32 *)a[3] = PIPE_CAP;
    }

    if (a[4]) {
        *(u32 *)a[4] = PIPE_UNLIMITED_INSTANCES;
    }

    return 1;
}

/* GetNamedPipeHandleStateA/W(hPipe, lpState, lpCurInstances, lpMaxCollectionCount,
   lpCollectDataTimeout, lpUserName, nMaxUserNameSize). Needed by python314.dll. */
static u64 get_named_pipe_state(u64 *a, int wide)
{
    if (!pipe_of(a[0], NULL)) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if ((a[1] && !w32_uok(a[1], 4, 1)) || (a[2] && !w32_uok(a[2], 4, 1)) ||
        (a[3] && !w32_uok(a[3], 4, 1)) || (a[4] && !w32_uok(a[4], 4, 1))) {
        return fail(ERROR_NOACCESS);
    }

    u32 ucap = (u32)a[6];
    if (a[5] && ucap && !w32_uok(a[5], wide ? 2 : 1, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (a[1]) {
        *(u32 *)a[1] = PIPE_WAIT | PIPE_READMODE_BYTE;
    }

    if (a[2]) {
        *(u32 *)a[2] = 1; /* current instances */
    }

    if (a[3]) {
        *(u32 *)a[3] = 0;
    }

    if (a[4]) {
        *(u32 *)a[4] = 0;
    }

    if (a[5] && ucap) {
        if (wide) {
            *(u16 *)a[5] = 0;
        } else {
            *(char *)a[5] = 0;
        }
    }

    return 1;
}

u64 GetNamedPipeHandleStateA(u64 *a) { return get_named_pipe_state(a, 0); }

u64 GetNamedPipeHandleStateW(u64 *a) { return get_named_pipe_state(a, 1); }

/* SetNamedPipeHandleState(hPipe, lpMode, lpMaxCollectionCount, lpCollectDataTimeout).
   Needed by python314.dll: validates pipe handle and pointers; mode changes have no effect. */
u64 SetNamedPipeHandleState(u64 *a)
{
    if (!pipe_of(a[0], NULL)) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if ((a[1] && !w32_uok(a[1], 4, 0)) || (a[2] && !w32_uok(a[2], 4, 0)) ||
        (a[3] && !w32_uok(a[3], 4, 0))) {
        return fail(ERROR_NOACCESS);
    }

    return 1;
}

static int alloc_kpipe(u32 readers, u32 writers)
{
    for (int i = 0; i < MAX_KPIPES; i++) {
        if (s_kpipes[i].used) {
            continue;
        }

        u8 *buf = pages_alloc(PIPE_PAGES, 0);
        if (!buf) {
            return -1;
        }

        memset(&s_kpipes[i], 0, sizeof s_kpipes[i]);
        s_kpipes[i].used = 1;
        s_kpipes[i].buf = buf;
        s_kpipes[i].cap = PIPE_CAP;
        s_kpipes[i].readers = readers;
        s_kpipes[i].writers = writers;
        return i;
    }
    kpipe_log_full();
    return -1;
}

static const char *strip_pipe_prefix(const char *raw)
{
    const char *p = raw;
    if (p[0] == '\\' && p[1] == '\\' && (p[2] == '.' || p[2] == '?') && p[3] == '\\') {
        p += 4;
    }

    if (!kstrnicmp(p, "pipe\\", 5)) {
        return p + 5;
    }

    return NULL;
}

static u64 create_named_pipe(u64 *a, int wide)
{
    char raw[MAX_PATH];

    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;
    if (!s) {
        return fail_h(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (w32_ucopy(a[0], wide, raw, sizeof raw) <= 0) {
        return fail_h(ERROR_INVALID_NAME);
    }

    const char *pname = strip_pipe_prefix(raw);
    if (!pname || !*pname) {
        return fail_h(ERROR_INVALID_NAME);
    }

    int ni = -1, pei = -1;
    for (int i = 0; i < MAX_NPIPES; i++) {
        if (!s_npipes[i].used) {
            ni = i;
            break;
        }
    }

    if (ni < 0) {
        static int s_npipe_full_logged;
        static u64 s_npipe_full_tick;
        static u32 s_npipe_full_sup;

        if (!s_npipe_full_logged || g_ticks - s_npipe_full_tick >= 5000u) {
            kprintf("file32: NamedPipeInst table full (%u)%s\n", MAX_NPIPES,
                    s_npipe_full_sup ? " (rate-limited)" : "");
            s_npipe_full_logged = 1;
            s_npipe_full_tick = g_ticks;
            s_npipe_full_sup = 0;
        } else {
            s_npipe_full_sup++;
        }

        return fail_h(ERROR_TOO_MANY_OPEN_FILES);
    }

    for (int i = 0; i < MAX_PIPE_ENDS; i++) {
        if (!s->pipes[i].used) {
            pei = i;
            break;
        }
    }

    if (pei < 0) {
        limit_full(g_proc, LIM_PIPES, MAX_PIPE_ENDS);
        return fail_h(ERROR_TOO_MANY_OPEN_FILES);
    }

    int k_c2s = alloc_kpipe(1, 0);

    int k_s2c = k_c2s >= 0 ? alloc_kpipe(0, 1) : -1;
    if (k_c2s < 0 || k_s2c < 0) {
        if (k_c2s >= 0) {
            kpipe_drop(k_c2s, 0, 1);
        }

        return fail_h(ERROR_NOT_ENOUGH_MEMORY);
    }

    u32 gen = ++s_npipe_gen;
    if (!gen) {
        gen = ++s_npipe_gen;
    }

    u32 inst_id = ++s_npipe_inst_id;
    if (!inst_id) {
        inst_id = ++s_npipe_inst_id;
    }

    NamedPipeInst *np = &s_npipes[ni];
    memset(np, 0, sizeof *np);
    np->used = 1;
    np->inst_id = inst_id;
    np->server_pid = g_proc ? g_proc->pid : 0;
    np->server_open = 1;
    np->gen = gen;
    np->kp_c2s = k_c2s;
    np->kp_s2c = k_s2c;
    s_kpipes[k_c2s].npipe_gen = gen;
    s_kpipes[k_s2c].npipe_gen = gen;
    kstrlcpy(np->name, pname, sizeof np->name);
    u8 inh = sa_inheritable(a[7]);
    pipe_end_init(&s->pipes[pei], k_c2s, k_s2c, ni, 0, 1, ((u32)a[1] & FILE_FLAG_OVERLAPPED) != 0,
                  inh);
    s->pipes[pei].npipe_inst_id = inst_id;
    s->pipes[pei].listening = 1;
    limit_used(g_proc, LIM_PIPES, (u32)pei + 1, MAX_PIPE_ENDS);
    w32_set_err(0);
    return H_PIPE0 + 4ull * (u64)pei;
}

static u64 open_named_pipe(const char *pname, int overlapped, u8 inheritable)
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;
    if (!s || !pname || !*pname) {
        return fail_h(ERROR_FILE_NOT_FOUND);
    }

    int ni = -1;
    for (int i = 0; i < MAX_NPIPES; i++) {
        NamedPipeInst *cand = &s_npipes[i];
        if (!cand->used || !cand->server_open || cand->connected || kstricmp(cand->name, pname)) {
            continue;
        }

        /* FS-1: verify kpipe ownership, live server endpoints, and generation match
           so a zombie instance can never attach a client to another process's pipe. */
        int c2s = cand->kp_c2s, s2c = cand->kp_s2c;
        if (c2s < 0 || c2s >= MAX_KPIPES || s2c < 0 || s2c >= MAX_KPIPES) {
            continue;
        }

        if (!s_kpipes[c2s].used || !s_kpipes[s2c].used) {
            continue;
        }

        if (s_kpipes[c2s].npipe_gen != cand->gen || s_kpipes[s2c].npipe_gen != cand->gen) {
            continue;
        }

        if (!s_kpipes[c2s].readers || !s_kpipes[s2c].writers) {
            continue;
        }

        ni = i;
        break;
    }

    if (ni < 0) {
        return fail_h(ERROR_FILE_NOT_FOUND);
    }

    int pei = -1;
    for (int i = 0; i < MAX_PIPE_ENDS; i++) {
        if (!s->pipes[i].used) {
            pei = i;
            break;
        }
    }

    if (pei < 0) {
        limit_full(g_proc, LIM_PIPES, MAX_PIPE_ENDS);
        return fail_h(ERROR_TOO_MANY_OPEN_FILES);
    }

    NamedPipeInst *np = &s_npipes[ni];
    np->connected = 1;
    np->client_open++;
    np->client_pid = g_proc ? g_proc->pid : 0;
    np->client_tx_id = g_proc ? g_proc->tx_id : 0;
    np->client_net_blocked = (g_proc && (g_proc->net_blocked || g_proc->tx_id)) ? 1 : 0;

    if (g_proc && g_proc->net_blocked) {
        kstrlcpy(np->client_privacy_reason, g_proc->privacy_reason,
                 sizeof np->client_privacy_reason);
    } else if (g_proc && g_proc->tx_id) {
        kstrlcpy(np->client_privacy_reason, "tx_sandbox", sizeof np->client_privacy_reason);
    } else {
        np->client_privacy_reason[0] = 0;
    }

    s_kpipes[np->kp_c2s].writers++;
    s_kpipes[np->kp_s2c].readers++;
    pipe_end_init(&s->pipes[pei], np->kp_s2c, np->kp_c2s, ni, 0, 0, overlapped, inheritable);
    s->pipes[pei].npipe_inst_id = np->inst_id;
    limit_used(g_proc, LIM_PIPES, (u32)pei + 1, MAX_PIPE_ENDS);

    sched_wake(&np->conn_wait);

    if (np->ov_addr && np->ov_proc && np->ov_proc->state == P_RUNNING && np->ov_proc->as) {
        u64 ov_addr = np->ov_addr, ov_ev = np->ov_event;
        PipeEnd *ov_pe = np->ov_pe;
        u32 ov_ser = np->ov_pe_serial;
        Process *ov_proc = np->ov_proc;
        np->ov_addr = 0;
        np->ov_event = 0;
        np->ov_pe = NULL;
        np->ov_pe_serial = 0;
        np->ov_proc = NULL;

        int pe_alive = (ov_pe && ov_pe->used && ov_pe->serial == ov_ser);
        if (pe_alive) {
            ov_pe->listening = 0;
        }

        u64 *saved_as = this_cpu()->as;
        int switched = (ov_proc->as != saved_as);
        u64 saved_fva = g_thread->fill_va, saved_flen = g_thread->fill_len;
        g_thread->fill_va = 0;
        g_thread->fill_len = 0;

        if (switched) {
            as_switch(ov_proc->as);
        }

        if (pipe_uok_proc(ov_proc, ov_addr, sizeof(WinOverlapped), 1)) {
            *(u64 *)(ov_addr + 0) = 0;
            *(u64 *)(ov_addr + 8) = 0;
        }

        if (switched) {
            as_switch(saved_as);
        }

        g_thread->fill_va = saved_fva;
        g_thread->fill_len = saved_flen;

        if (ov_ev & ~1ull) {
            sync_event_set(ov_proc, ov_ev & ~1ull);
        }

        if (pe_alive && ov_pe->iocp_port && !(ov_ev & 1ull)) {
            iocp_post_proc(ov_proc, ov_pe->iocp_port, 0, ov_pe->iocp_key, ov_addr);
        }
    }

    w32_set_err(0);
    return H_PIPE0 + 4ull * (u64)pei;
}

u64 CreateNamedPipeA(u64 *a) { return create_named_pipe(a, 0); }
u64 CreateNamedPipeW(u64 *a) { return create_named_pipe(a, 1); }

static NamedPipeInst *npipe_server_of(PipeEnd *pe)
{
    if (!pe || !pe->is_server || pe->npipe_idx < 0 || pe->npipe_idx >= MAX_NPIPES) {
        return NULL;
    }

    NamedPipeInst *np = &s_npipes[pe->npipe_idx];
    if (!np->used || !np->server_open || pe->kpipe != np->kp_c2s || pe->wr_kpipe != np->kp_s2c) {
        return NULL;
    }

    return np;
}

u64 ConnectNamedPipe(u64 *a)
{
    PipeEnd *pe = pipe_of(a[0], NULL);

    NamedPipeInst *np = npipe_server_of(pe);
    if (!np) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (np->connected) {
        pe->listening = 0;
        return fail(ERROR_PIPE_CONNECTED);
    }

    if (a[1]) {
        if (!w32_uok(a[1], sizeof(WinOverlapped), 1)) {
            return fail(ERROR_NOACCESS);
        }

        u64 ev = *(const u64 *)(a[1] + 24);
        *(u64 *)(a[1] + 0) = STATUS_PENDING;
        *(u64 *)(a[1] + 8) = 0;
        np->ov_addr = a[1];
        np->ov_event = ev;
        np->ov_pe = pe;
        np->ov_pe_serial = pe->serial;
        np->ov_proc = g_proc;

        if (ev & ~1ull) {
            u64 eb[1] = {ev & ~1ull};
            ResetEvent(eb);
        }

        return fail(ERROR_IO_PENDING);
    }

    u32 ser = pe->serial;
    u32 gen = np->gen;
    g_thread->sync_io_cancel = 0;
    while (np->used && np->gen == gen && !np->connected) {
        g_thread->sync_io_chan = &np->conn_wait;
        sched_block(&np->conn_wait, 0);
        g_thread->sync_io_chan = NULL;
        proc_check_kill();

        if (g_thread->sync_io_cancel) {
            g_thread->sync_io_cancel = 0;
            return fail(ERROR_OPERATION_ABORTED);
        }
    }

    if (np->used && np->gen == gen && np->connected) {
        pe = pipe_of(a[0], NULL);
        if (pe && pe->serial == ser) {
            pe->listening = 0;
        }

        return 1;
    }

    return fail(ERROR_BROKEN_PIPE);
}

u64 DisconnectNamedPipe(u64 *a)
{
    PipeEnd *pe = pipe_of(a[0], NULL);

    NamedPipeInst *np = npipe_server_of(pe);
    if (!np) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u32 hcnt = pe->handles ? pe->handles : 1u;
    int new_c2s = alloc_kpipe(hcnt, 0);

    int new_s2c = new_c2s >= 0 ? alloc_kpipe(0, hcnt) : -1;
    if (new_c2s < 0 || new_s2c < 0) {
        if (new_c2s >= 0) {
            kpipe_drop(new_c2s, 0, hcnt);
        }

        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    int old_c2s = np->kp_c2s, old_s2c = np->kp_s2c;

    u32 new_gen = ++s_npipe_gen;
    if (!new_gen) {
        new_gen = ++s_npipe_gen;
    }

    np->gen = new_gen;
    s_kpipes[new_c2s].npipe_gen = new_gen;
    s_kpipes[new_s2c].npipe_gen = new_gen;

    if (old_c2s >= 0 && old_c2s < MAX_KPIPES && s_kpipes[old_c2s].used) {
        s_kpipes[old_c2s].detached = 1;
        pipe_pend_rd_cancel(&s_kpipes[old_c2s], NULL, pe, 0);
        pipe_complete_pend_wr(&s_kpipes[old_c2s], 1);
    }

    if (old_s2c >= 0 && old_s2c < MAX_KPIPES && s_kpipes[old_s2c].used) {
        s_kpipes[old_s2c].detached = 1;
        pipe_complete_pend_wr(&s_kpipes[old_s2c], 1);
        pipe_complete_pend_rd(&s_kpipes[old_s2c], 1);
    }

    npipe_cancel_ov_connect(np, NULL, NULL, 0);
    np->kp_c2s = new_c2s;
    np->kp_s2c = new_s2c;
    np->connected = 0;
    np->client_open = 0;
    np->client_pid = 0;
    np->client_tx_id = 0;
    np->client_net_blocked = 0;
    np->client_privacy_reason[0] = 0;
    np->ov_addr = np->ov_event = 0;
    np->ov_pe = NULL;
    np->ov_pe_serial = 0;
    np->ov_proc = NULL;
    pe->kpipe = new_c2s;
    pe->wr_kpipe = new_s2c;
    pe->listening = 1;
    kpipe_drop(old_c2s, 0, hcnt);
    kpipe_drop(old_s2c, 1, hcnt);
    sched_wake(&np->conn_wait);
    return 1;
}

void file32_pipe_mark_client_privacy(u32 pid, const char *reason)
{
    if (!pid) {
        return;
    }

    for (int i = 0; i < MAX_NPIPES; i++) {
        NamedPipeInst *np = &s_npipes[i];
        if (np->used && np->connected && np->client_pid == pid) {
            np->client_net_blocked = 1;

            if (reason && *reason && !np->client_privacy_reason[0]) {
                kstrlcpy(np->client_privacy_reason, reason, sizeof np->client_privacy_reason);
            }
        }
    }
}

/* PetraPrivacyQuery(u32 *out_blocked, char *out_reason, u32 cap) -> 0 or 1 */
u64 PetraPrivacyQuery(u64 *a)
{
    u32 blk = (g_proc && g_proc->net_blocked) ? 1u : 0u;

    if (a[0]) {
        if (!w32_uok(a[0], 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u32 *)a[0] = blk;
    }

    if (a[1] && (u32)a[2] > 0) {
        u32 cap = (u32)a[2];
        if (cap > 256) {
            cap = 256;
        }

        if (!w32_uok(a[1], cap, 1)) {
            return fail(ERROR_NOACCESS);
        }

        kstrlcpy((char *)a[1], (g_proc && blk) ? g_proc->privacy_reason : "", cap);
    }

    w32_set_err(0);
    return blk;
}

/* PetraPipePeerPrivacy(HANDLE hPipe, char *out_reason, u32 cap) -> 0 (clean), 1 (tainted), -1
   (error) Server end of a named pipe: its client. Anonymous pipe: what was written into it so far.
 */
u64 PetraPipePeerPrivacy(u64 *a)
{
    KernelPipe *kp = NULL;
    PipeEnd *pe = pipe_of(a[0], &kp);
    NamedPipeInst *np = npipe_server_of(pe);

    if (pe && kp && !kp->npipe_gen) {
        if (a[1] && (u32)a[2] > 0) {
            if (!w32_uok(a[1], 1, 1)) {
                return fail(ERROR_NOACCESS) - 1;
            }

            *(char *)a[1] = 0;
        }

        w32_set_err(0);
        return kp->private_data;
    }

    if (!np || !np->connected) {
        w32_set_err(ERROR_INVALID_HANDLE);
        return ~0ull;
    }

    u32 blk = (np->client_net_blocked || np->client_tx_id) ? 1u : 0u;
    if (!blk && np->client_pid) {
        Process *cp = proc_by_pid(np->client_pid);
        if (cp && (cp->net_blocked || cp->tx_id)) {
            blk = 1u;
            np->client_net_blocked = 1;
            np->client_tx_id = cp->tx_id;
            kstrlcpy(np->client_privacy_reason, cp->net_blocked ? cp->privacy_reason : "tx_sandbox",
                     sizeof np->client_privacy_reason);
        }
    }

    if (a[1] && (u32)a[2] > 0) {
        u32 cap = (u32)a[2];
        if (cap > 256) {
            cap = 256;
        }

        if (!w32_uok(a[1], cap, 1)) {
            w32_set_err(ERROR_NOACCESS);
            return ~0ull;
        }

        kstrlcpy((char *)a[1], blk ? np->client_privacy_reason : "", cap);
    }

    w32_set_err(0);
    return blk;
}

/* Query client or server PID of a named pipe handle. Returns 0 on success or a Win32 error code. */
u32 file32_pipe_get_peer_pid(u64 h, int want_client, u32 *pid_out)
{
    PipeEnd *pe = pipe_of(h, NULL);
    if (!pe || pe->npipe_idx < 0 || pe->npipe_idx >= MAX_NPIPES) {
        return ERROR_INVALID_HANDLE;
    }

    NamedPipeInst *np = &s_npipes[pe->npipe_idx];
    if (!np->used || np->inst_id != pe->npipe_inst_id) {
        return ERROR_INVALID_HANDLE;
    }

    if (pe->is_server) {
        if (!np->server_open || pe->kpipe != np->kp_c2s || pe->wr_kpipe != np->kp_s2c) {
            return ERROR_INVALID_HANDLE;
        }
    } else {
        if (pe->kpipe != np->kp_s2c || pe->wr_kpipe != np->kp_c2s) {
            return ERROR_NOT_FOUND;
        }
    }

    if (want_client) {
        if (!np->connected || !np->client_pid) {
            return ERROR_NOT_FOUND;
        }

        *pid_out = np->client_pid;
        return 0;
    }

    if (!np->server_pid) {
        return ERROR_NOT_FOUND;
    }

    *pid_out = np->server_pid;
    return 0;
}

int file32_pipe_set_iocp(u64 h, u64 port, u64 key)
{
    PipeEnd *pe = pipe_of(h, NULL);
    if (pe) {
        pe->iocp_port = port;
        pe->iocp_key = key;
        return 1;
    }

    OFile *f = file_of(h);
    if (f) {
        f->iocp_port = port;
        f->iocp_key = key;
        return 1;
    }

    return 0;
}

int file32_pipe_set_notify(u64 h, u32 flags)
{
    PipeEnd *pe = pipe_of(h, NULL);
    if (pe) {
        if (flags & FILE_SKIP_COMPLETION_PORT_ON_SUCCESS) {
            pe->skip_sync_iocp = 1;
        }

        return 1;
    }

    OFile *f = file_of(h);
    if (f) {
        if (flags & FILE_SKIP_COMPLETION_PORT_ON_SUCCESS) {
            f->skip_sync_iocp = 1;
        }

        return 1;
    }

    return 0;
}

int file32_pipe_cancel_io(u64 h, u64 ov)
{
    KernelPipe *kp = NULL;

    PipeEnd *pe = pipe_of(h, &kp);
    if (!pe) {
        return 0;
    }

    int cancelled = 0;

    if (kp && pipe_pend_rd_cancel(kp, g_proc, pe, ov)) {
        cancelled = 1;
    }

    {
        KernelPipe *wkp = NULL;

        if (pe->wr_kpipe >= 0 && pe->wr_kpipe < MAX_KPIPES && s_kpipes[pe->wr_kpipe].used) {
            wkp = &s_kpipes[pe->wr_kpipe];
        } else if (pe->is_write) {
            wkp = kp;
        }

        if (wkp && pipe_pend_wr_cancel(wkp, g_proc, pe, ov, 0)) {
            cancelled = 1;
        }
    }

    if (pe->is_server && pe->npipe_idx >= 0 && pe->npipe_idx < MAX_NPIPES) {
        NamedPipeInst *np = &s_npipes[pe->npipe_idx];
        if (np->used && kp && np->gen == kp->npipe_gen &&
            npipe_cancel_ov_connect(np, g_proc, NULL, ov)) {
            cancelled = 1;
        }
    }

    return cancelled;
}

int file32_pipe_ov_wait(u64 h, u64 ov)
{
    KernelPipe *kp = NULL;

    PipeEnd *pe = pipe_of(h, &kp);
    if (!pe) {
        return 0;
    }

    if (pe->is_server && pe->npipe_idx >= 0 && pe->npipe_idx < MAX_NPIPES) {
        NamedPipeInst *np = &s_npipes[pe->npipe_idx];
        u32 gen = kp ? kp->npipe_gen : 0;
        while (np->used && np->gen == gen && np->ov_addr == ov && !np->connected) {
            sched_block(&np->conn_wait, 0);
            proc_check_kill();
        }
    }

    if (kp) {
        while (kp->used && kp->pend_rd.active && kp->pend_rd.ov == ov) {
            if (kp->detached || kp->len > 0 || !kp->writers) {
                pipe_complete_pend_rd(kp, kp->detached || (kp->len == 0 && !kp->writers));
                break;
            }

            sched_block(&kp->ov_wait, 0);
            proc_check_kill();
        }
    }

    {
        KernelPipe *wkp = NULL;

        if (pe->wr_kpipe >= 0 && pe->wr_kpipe < MAX_KPIPES && s_kpipes[pe->wr_kpipe].used) {
            wkp = &s_kpipes[pe->wr_kpipe];
        } else if (pe->is_write) {
            wkp = kp;
        }

        if (wkp) {
            for (;;) {
                int found = 0;

                if (wkp->used) {
                    for (u32 i = 0; i < wkp->pend_wr_cnt; i++) {
                        if (wkp->pend_wr[i].ov == ov) {
                            found = 1;
                            break;
                        }
                    }
                }

                if (!found) {
                    break;
                }

                if (wkp->detached || !wkp->readers || wkp->len < wkp->cap) {
                    pipe_complete_pend_wr(wkp, wkp->detached || !wkp->readers);
                    continue;
                }

                sched_block(&wkp->ov_wait, 0);
                proc_check_kill();
            }
        }
    }
    return 1;
}

static u64 wait_named_pipe(u64 *a, int wide)
{
    char raw[MAX_PATH];

    if (w32_ucopy(a[0], wide, raw, sizeof raw) <= 0) {
        return fail(ERROR_INVALID_NAME);
    }

    const char *pname = strip_pipe_prefix(raw);
    if (!pname || !*pname) {
        return fail(ERROR_FILE_NOT_FOUND);
    }

    for (int i = 0; i < MAX_NPIPES; i++) {
        if (s_npipes[i].used && s_npipes[i].server_open && !s_npipes[i].connected &&
            !kstricmp(s_npipes[i].name, pname)) {
            return 1;
        }
    }
    return fail(ERROR_FILE_NOT_FOUND);
}

u64 WaitNamedPipeA(u64 *a) { return wait_named_pipe(a, 0); }
u64 WaitNamedPipeW(u64 *a) { return wait_named_pipe(a, 1); }

u64 file32_read(u64 *a) { return pipe_of(a[0], NULL) ? pipe_rw(a, 0) : file_rw(a, 0); }

u64 file32_write(u64 *a) { return pipe_of(a[0], NULL) ? pipe_rw(a, 1) : file_rw(a, 1); }

int file32_pipe_write_kbuf(u64 h, const void *kbuf, u32 n, u32 *written)
{
    if (written) {
        *written = 0;
    }

    KernelPipe *kp = NULL;

    PipeEnd *pe = pipe_rw_end(h, 1, &kp);
    if (!pe || !kp) {
        return 0;
    }

    u32 ser = pe->serial, done = 0;
    const u8 *src = (const u8 *)kbuf;
    while (done < n) {
        pe = pipe_rw_end(h, 1, &kp);
        if (!pe || pe->serial != ser || kp->detached || !kp->readers) {
            break;
        }

        u32 avail = kp->cap - kp->len;
        if (avail == 0 || kp->pend_wr_cnt > 0) {
            sched_block(&kp->wr, 0);
            proc_check_kill();
            continue;
        }

        u32 take = n - done;
        if (take > avail) {
            take = avail;
        }

        u32 first = kp->cap - kp->wr;
        if (first > take) {
            first = take;
        }

        memcpy(kp->buf + kp->wr, src + done, first);

        if (take > first) {
            memcpy(kp->buf, src + done + first, take - first);
        }

        kp->wr = (kp->wr + take) % kp->cap;
        kp->len += take;
        pipe_note_write(kp);
        done += take;
        pipe_complete_pend_rd(kp, 0);
        sched_wake(&kp->rd);
    }

    if (written) {
        *written = done;
    }

    return done > 0 || n == 0;
}

int file32_pipe_read_kbuf(u64 h, void *kbuf, u32 n, u32 *got)
{
    if (got) {
        *got = 0;
    }

    if (!n) {
        return 1;
    }

    KernelPipe *kp = NULL;

    PipeEnd *pe = pipe_rw_end(h, 0, &kp);
    if (!pe || !kp) {
        return 0;
    }

    u32 ser = pe->serial;
    for (;;) {
        pe = pipe_rw_end(h, 0, &kp);
        if (!pe || pe->serial != ser || kp->detached) {
            return 0;
        }

        if (kp->len > 0) {
            break;
        }

        if (!kp->writers) {
            return 0;
        }

        sched_block(&kp->rd, 0);
        proc_check_kill();
    }
    u32 take = n < kp->len ? n : kp->len;

    u32 first = kp->cap - kp->rd;
    if (first > take) {
        first = take;
    }

    memcpy(kbuf, kp->buf + kp->rd, first);

    if (take > first) {
        memcpy((u8 *)kbuf + first, kp->buf, take - first);
    }

    kp->rd = (kp->rd + take) % kp->cap;
    kp->len -= take;
    pipe_note_read(kp, g_proc);
    pipe_complete_pend_wr(kp, 0);
    sched_wake(&kp->wr);

    if (got) {
        *got = take;
    }

    return 1;
}

int file32_pipe_set_pcon(u64 h, int slot)
{
    PipeEnd *pe = pipe_of(h, NULL);
    if (!pe) {
        return 0;
    }

    pe->pcon_slot = (i8)slot;
    return 1;
}

int file32_pipe_set_pcon_in(u64 h, int slot, u32 gen)
{
    KernelPipe *kp = NULL;

    PipeEnd *pe = pipe_of(h, &kp);
    if (!pe || !kp) {
        return 0;
    }

    kp->pcon_in_slot1 = (u16)(slot + 1);
    kp->pcon_in_gen = gen;
    return 1;
}

int file32_pipe_get_pcon(u64 h)
{
    PipeEnd *pe = pipe_of(h, NULL);
    if (!pe) {
        return -1;
    }

    return (int)pe->pcon_slot;
}

u64 GetFileSize(u64 *a)
{
    OFile *f = file_of(a[0]);
    if (!f) {
        return fail_a(ERROR_INVALID_HANDLE);
    }

    u64 s = file_size(f);

    if (a[1]) {
        if (!w32_uok(a[1], 4, 1)) {
            return fail_a(ERROR_NOACCESS);
        }

        *(u32 *)a[1] = (u32)(s >> 32);
    }

    w32_set_err(0);
    return (u32)s;
}

u64 GetFileSizeEx(u64 *a)
{
    OFile *f = file_of(a[0]);
    if (!f) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u64 s = file_size(f);

    if (!w32_uok(a[1], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    *(u64 *)a[1] = s;
    return 1;
}

/* New position for a seek, or ~0 with the error set. */
static u64 seek(u64 h, i64 dist, u32 method)
{
    OFile *f = file_of(h);
    u64 base, np;

    if (!f) {
        w32_set_err(ERROR_INVALID_HANDLE);
        return ~0ull;
    }

    if (method > FILE_END) {
        w32_set_err(ERROR_INVALID_PARAMETER);
        return ~0ull;
    }

    base = method == FILE_BEGIN ? 0 : method == FILE_CURRENT ? ofile_pos_get(f) : file_size(f);

    np = base + (u64)dist; /* wraps negative on overflow */
    if ((i64)np < 0) {
        w32_set_err(ERROR_NEGATIVE_SEEK);
        return ~0ull;
    }

    if ((f = file_of(h)) != NULL) {
        ofile_pos_set(f, np); /* file_size may have blocked */
    }

    return np;
}

/* SetFilePointer(h, lDistance, lpDistanceHigh, method) -> low 32 bits of the
   new position; the high part goes back through lpDistanceHigh. */
u64 SetFilePointer(u64 *a)
{
    u64 ph = a[2], np;
    i64 dist = (i32)a[1];

    if (ph) {
        if (!w32_uok(ph, 4, 1)) {
            return fail_a(ERROR_NOACCESS);
        }

        dist = (i64)(((u64) * (const u32 *)ph << 32) | (u32)a[1]);
    }

    if ((np = seek(a[0], dist, (u32)a[3])) == ~0ull) {
        return INVALID_ATTRS;
    }

    if (ph && w32_uok(ph, 4, 1)) {
        *(u32 *)ph = (u32)(np >> 32);
    }

    w32_set_err(0);
    return (u32)np;
}

/* SetFilePointerEx(h, distance, &newpos, method) */
u64 SetFilePointerEx(u64 *a)
{
    u64 np;

    if (a[2] && !w32_uok(a[2], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if ((np = seek(a[0], (i64)a[1], (u32)a[3])) == ~0ull) {
        return 0;
    }

    if (a[2] && w32_uok(a[2], 8, 1)) {
        *(u64 *)a[2] = np;
    }

    return 1;
}

u64 SetEndOfFile(u64 *a)
{
    OFile *f = file_of(a[0]);
    int e;

    if (!f) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (!f->write || f->v.ram || f->v.ntfs || f->v.exro) {
        return fail(ERROR_ACCESS_DENIED);
    }

    u64 target_pos = ofile_pos_get(f);

    if (f->v.d) {
        u64 fkey = fs_key(f->v.d);
        if (fkey && target_pos < file32_fshm_min_size(fkey)) {
            return fail(ERROR_USER_MAPPED_FILE);
        }
    }

    char epath[VFS_PATH];
    epath[0] = 0;

    if (f->path[0]) {
        kstrlcpy(epath, f->path, sizeof epath);
    }

    f->refs++;
    e = fs_truncate_checked(f->v.d, target_pos, file32_fshm_min_size);
    file_put(f);

    if (e == FS_OK && epath[0]) {
        file32_dir_watch_notify_ex(epath, FILE_ACTION_MODIFIED, 0);
    }

    return e == FS_OK ? 1 : fail(e == FS_EBUSY ? ERROR_USER_MAPPED_FILE : fs_err(e));
}

/* --------------------------------------------- attributes, directories */

/* WIN32_FILE_ATTRIBUTE_DATA (36 bytes), also the head of WIN32_FIND_DATA. */
static void put_attr_data(u8 *d, const FsStat *st)
{
    *(u32 *)(d + 0) = st->attr ? st->attr : FILE_ATTRIBUTE_NORMAL;
    *(u64 *)(d + 4) = *(u64 *)(d + 12) = *(u64 *)(d + 20) =
        st->mtime; /* created, accessed, written */
    *(u32 *)(d + 28) = (u32)(st->size >> 32);
    *(u32 *)(d + 32) = (u32)st->size;
}

static u64 get_attrs(u64 *a, int wide, int ex)
{
    char full[VFS_PATH];
    FsStat st;
    u8 d[36];
    int e;

    if (!upath(a[0], wide, full)) {
        return ex ? 0 : INVALID_ATTRS;
    }

    if ((e = stat_full(full, &st)) != FS_OK) {
        w32_set_err(open_err(e, full));
        return ex ? 0 : INVALID_ATTRS;
    }

    put_attr_data(d, &st);

    if (!ex) {
        return *(u32 *)d;
    }

    if (a[1] != GetFileExInfoStandard) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!w32_uok(a[2], sizeof d, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy((void *)a[2], d, sizeof d);
    return 1;
}

u64 GetFileAttributesA(u64 *a) { return get_attrs(a, 0, 0); }

u64 GetFileAttributesW(u64 *a) { return get_attrs(a, 1, 0); }

u64 GetFileAttributesExA(u64 *a) { return get_attrs(a, 0, 1); }

u64 GetFileAttributesExW(u64 *a) { return get_attrs(a, 1, 1); }

static u64 set_attrs(u64 *a, int wide)
{
    char full[VFS_PATH];
    FsStat st;
    int e;

    if (!upath(a[0], wide, full)) {
        return 0;
    }

    if ((e = stat_full(full, &st)) != FS_OK) {
        return fail(open_err(e, full));
    }

    return 1;
}

u64 SetFileAttributesA(u64 *a) { return set_attrs(a, 0); }

u64 SetFileAttributesW(u64 *a) { return set_attrs(a, 1); }

/* GetCompressedFileSizeA/W(lpFileName, lpFileSizeHigh). Needed by WinRAR.exe. */
static u64 get_compressed_file_size(u64 *a, int wide)
{
    char full[VFS_PATH];
    FsStat st;
    int e;

    if (a[1] && !w32_uok(a[1], 4, 1)) {
        return fail_a(ERROR_NOACCESS);
    }

    if (!upath(a[0], wide, full)) {
        return INVALID_ATTRS;
    }

    if ((e = stat_full(full, &st)) != FS_OK) {
        return fail_a(open_err(e, full));
    }

    if (a[1] && !w32_uok(a[1], 4, 1)) {
        return fail_a(ERROR_NOACCESS);
    }

    if (a[1]) {
        *(u32 *)a[1] = (u32)(st.size >> 32);
    }

    w32_set_err(0);
    return (u32)st.size;
}

u64 GetCompressedFileSizeA(u64 *a) { return get_compressed_file_size(a, 0); }

u64 GetCompressedFileSizeW(u64 *a) { return get_compressed_file_size(a, 1); }

/* GetFileInformationByHandle(h, BY_HANDLE_FILE_INFORMATION *): 52 bytes */
u64 GetFileInformationByHandle(u64 *a)
{
    OFile *f = file_of(a[0]);
    u8 d[52];

    if (!f) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u32 attr = f->is_dir
                   ? FS_ATTR_DIR
                   : ((f->v.ram || f->v.ntfs || f->v.exro) ? FS_ATTR_READONLY : FS_ATTR_ARCHIVE);
    u64 size = f->is_dir ? 0 : file_size(f);
    memset(d, 0, sizeof d);
    *(u32 *)(d + 0) = attr;
    *(u32 *)(d + 32) = (u32)(size >> 32);
    *(u32 *)(d + 36) = (u32)size;
    *(u32 *)(d + 40) = 1; /* links */

    if (!w32_uok(a[1], sizeof d, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy((void *)a[1], d, sizeof d);
    return 1;
}

/* GetFileInformationByHandleEx(h, cls, buf, sz) */
u64 GetFileInformationByHandleEx(u64 *a)
{
    OFile *f = file_of(a[0]);
    u32 cls = (u32)a[1], sz = (u32)a[3];

    if (!f) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (!w32_uok(a[2], sz, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (cls == FileBasicInfo) {
        if (sz < (u32)sizeof(WinFileBasicInfo)) {
            return fail(ERROR_INSUFFICIENT_BUFFER);
        }

        u8 d[sizeof(WinFileBasicInfo)];
        memset(d, 0, sizeof d);
        *(u64 *)(d + 0) = *(u64 *)(d + 8) = *(u64 *)(d + 16) = *(u64 *)(d + 24) =
            132539328000000000ull;
        *(u32 *)(d + 32) =
            f->is_dir ? FS_ATTR_DIR
                      : ((f->v.ram || f->v.ntfs || f->v.exro) ? FS_ATTR_READONLY : FS_ATTR_ARCHIVE);
        memcpy((void *)a[2], d, sizeof d);
        return 1;
    }

    if (cls == FileStandardInfo) {
        if (sz < (u32)sizeof(WinFileStandardInfo)) {
            return fail(ERROR_INSUFFICIENT_BUFFER);
        }

        u64 fsz = f->is_dir ? 0 : file_size(f);
        u8 d[sizeof(WinFileStandardInfo)];
        memset(d, 0, sizeof d);
        *(u64 *)(d + 0) = (fsz + 4095) & ~4095ull;
        *(u64 *)(d + 8) = fsz;
        *(u32 *)(d + 16) = 1; /* NumberOfLinks */
        d[WIN_OFF(WinFileStandardInfo, directory)] = f->is_dir ? 1 : 0;

        if (!w32_uok(a[2], sizeof d, 1)) {
            return fail(ERROR_NOACCESS);
        }

        memcpy((void *)a[2], d, sizeof d);
        return 1;
    }

    if (cls == 0x7001u) { /* FilePetraOpenSerialInformation: 8 bytes */
        if (sz < 8) {
            return fail(ERROR_INSUFFICIENT_BUFFER);
        }

        *(u64 *)a[2] = f->open_serial;
        return 1;
    }

    return fail(ERROR_INVALID_PARAMETER);
}

/* SetFileInformationByHandle(h, cls, buf, sz) */
u64 SetFileInformationByHandle(u64 *a)
{
    OFile *f = file_of(a[0]);
    u32 cls = (u32)a[1], sz = (u32)a[3];

    if (!f) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (!w32_uok(a[2], sz, 0)) {
        return fail(ERROR_NOACCESS);
    }

    if (cls == FileBasicInfo) {
        if (sz < (u32)sizeof(WinFileBasicInfo)) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        return 1;
    }

    if (cls == FileDispositionInfo ||
        cls == 21) { /* FileDispositionInfo (1B) / FileDispositionInfoEx (4B) */
        if (sz < (cls == 21 ? 4u : 1u)) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        int del = (cls == 21) ? ((*(const u32 *)a[2] & FILE_DISPOSITION_FLAG_DELETE) != 0)
                              : (*(const u8 *)a[2] != 0);

        if (!f->write || f->v.ram || f->v.ntfs || f->v.exro || !vfs_ring3_may_delete(f->path)) {
            return fail(ERROR_ACCESS_DENIED);
        }

        if (del && f->is_dir) {
            /* Hold a ref across blocking readdir_full and re-validate f->open + access
               after wakeup so a concurrent CloseHandle+reopen cannot retarget the flags. */
            char dpath[VFS_PATH];
            kstrlcpy(dpath, f->path, sizeof dpath);
            f->refs++;
            u64 cookie = 0;
            FsStat st;
            int rr = readdir_full(dpath, &cookie, &st);

            if (!f->open || !f->write || f->v.ram || f->v.ntfs || f->v.exro ||
                !vfs_ring3_may_delete(f->path)) {
                file_put(f);
                return fail(ERROR_INVALID_HANDLE);
            }

            if (rr == 1) {
                file_put(f);
                return fail(ERROR_DIR_NOT_EMPTY);
            }

            if (rr < 0) {
                file_put(f);
                return fail(fs_err(rr));
            }

            f->delete_on_close = 1;
            file_put(f);
            return 1;
        }

        f->delete_on_close = (u8)(del ? 1 : 0);

        if (f->v.d) {
            fs_mark_delete_on_close(f->v.d, del ? 1 : 0);
        }

        return 1;
    }

    if (cls == FileAllocationInfo) {
        if (sz < 8) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        if (!f->write || f->v.ram || f->v.ntfs || f->v.exro) {
            return fail(ERROR_ACCESS_DENIED);
        }

        return 1;
    }

    if (cls == FileEndOfFileInfo) {
        if (sz < 8) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        if (!f->write || f->v.ram || f->v.ntfs || f->v.exro) {
            return fail(ERROR_ACCESS_DENIED);
        }

        u64 nsz = *(const u64 *)a[2];

        if (f->v.d) {
            u64 fkey = fs_key(f->v.d);
            if (fkey && nsz < file32_fshm_min_size(fkey)) {
                return fail(ERROR_USER_MAPPED_FILE);
            }
        }

        char epath[VFS_PATH];
        epath[0] = 0;

        if (f->path[0]) {
            kstrlcpy(epath, f->path, sizeof epath);
        }

        f->refs++;
        int e = fs_truncate_checked(f->v.d, nsz, file32_fshm_min_size);
        file_put(f);

        if (e == FS_OK && epath[0]) {
            file32_dir_watch_notify_ex(epath, FILE_ACTION_MODIFIED, 0);
        }

        return e == FS_OK ? 1 : fail(e == FS_EBUSY ? ERROR_USER_MAPPED_FILE : fs_err(e));
    }

    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 GetFileTime(u64 *a)
{
    OFile *f = file_of(a[0]);
    if (!f) {
        return fail(ERROR_INVALID_HANDLE);
    }

    for (int i = 1; i <= 3; i++) {
        if (!a[i]) {
            continue;
        }

        if (!w32_uok(a[i], 8, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u64 *)a[i] = 132539328000000000ull; /* 2021-01-01 default FILETIME */
    }
    return 1;
}

u64 SetFileTime(u64 *a)
{
    if (!file_of(a[0])) {
        return fail(ERROR_INVALID_HANDLE);
    }

    return 1;
}

#define MAX_FILE_LOCKS      512
#define MAX_PROC_FILE_LOCKS 128
#define MAX_PEND_LOCKS      64
#define MAX_PROC_PEND_LOCKS 16

typedef struct FileLock {
    u8 used;
    u8 exclusive;
    u32 pid;
    u64 fkey;
    u64 owner_serial;
    u64 start;
    u64 len;
} FileLock;

typedef struct PendLock {
    u8 used;
    u8 exclusive;
    u8 is_wow64;
    u32 pid;
    Process *proc;
    OFile *f;
    u64 fkey;
    u64 owner_serial;
    u64 start;
    u64 len;
    u64 ov_addr;
    u64 ov_event;
} PendLock;

static FileLock s_flocks[MAX_FILE_LOCKS];
static int s_flock_hi;
static PendLock s_pend_locks[MAX_PEND_LOCKS];
static int s_pend_lock_cnt;

static u64 ofile_lock_key(const OFile *f)
{
    if (!f) {
        return 0;
    }

    if (f->v.d) {
        u64 k = fs_key(f->v.d);
        if (k) {
            return k;
        }
    }

    if (!f->path[0]) {
        return 0;
    }

    u64 h = 14695981039346656037ull;
    for (const char *p = f->path; *p; p++) {
        h ^= (u8)up(*p);
        h *= 1099511628211ull;
    }
    return h | (1ull << 63);
}

static int flock_range_overlaps(u64 s1, u64 l1, u64 s2, u64 l2)
{
    if (!l1 || !l2) {
        return 0;
    }

    return (s1 <= s2) ? ((s2 - s1) < l1) : ((s1 - s2) < l2);
}

static int flock_conflicts(u64 fkey, u64 oser, u64 start, u64 len, int exclusive,
                           int *same_owner_only)
{
    int hit = 0, other = 0;
    for (int i = 0; i < s_flock_hi; i++) {
        const FileLock *l = &s_flocks[i];
        if (!l->used || l->fkey != fkey || !flock_range_overlaps(l->start, l->len, start, len)) {
            continue;
        }

        if (exclusive || (l->exclusive && l->owner_serial != oser)) {
            hit = 1;

            if (l->owner_serial != oser) {
                other = 1;
            }
        }
    }

    if (same_owner_only) {
        *same_owner_only = hit && !other;
    }

    return hit;
}

static int flock_check_io(const OFile *f, u64 pos, u64 len, int write)
{
    if (!s_flock_hi || !len) {
        return 0;
    }

    u64 fkey = ofile_lock_key(f);
    if (!fkey) {
        return 0;
    }

    for (int i = 0; i < s_flock_hi; i++) {
        const FileLock *l = &s_flocks[i];
        if (!l->used || l->fkey != fkey || !flock_range_overlaps(l->start, l->len, pos, len)) {
            continue;
        }

        if (write) {
            if (!l->exclusive || l->owner_serial != f->open_serial) {
                return 1;
            }
        } else {
            if (l->exclusive && l->owner_serial != f->open_serial) {
                return 1;
            }
        }
    }
    return 0;
}

static int flock_alloc_slot(u32 pid, const char *pname)
{
    int slot = -1;
    u32 proc_used = 0;
    for (int i = 0; i < s_flock_hi; i++) {
        if (!s_flocks[i].used) {
            if (slot < 0) {
                slot = i;
            }
        } else if (pid && s_flocks[i].pid == pid) {
            proc_used++;
        }
    }

    if (slot < 0 && s_flock_hi < MAX_FILE_LOCKS) {
        slot = s_flock_hi;
    }

    if (proc_used >= MAX_PROC_FILE_LOCKS) {
        static u64 s_last_proc_log;

        u64 now = time_us();
        if (now - s_last_proc_log >= 5000000ull) {
            s_last_proc_log = now;
            kprintf("file32: process %s (pid %u) reached per-process file lock cap (%u)\n",
                    pname ? pname : "?", pid, MAX_PROC_FILE_LOCKS);
        }

        return -1;
    }

    if (slot < 0) {
        static u64 s_last_glob_log;

        u64 now = time_us();
        if (now - s_last_glob_log >= 5000000ull) {
            s_last_glob_log = now;
            kprintf("file32: global file lock table full (%u)\n", MAX_FILE_LOCKS);
        }

        return -1;
    }

    return slot;
}

static void flock_complete_pend(PendLock *pl, u32 status)
{
    Process *pr = pl->proc;
    OFile *f = pl->f;
    u64 oser = pl->owner_serial;
    u64 ov_addr = pl->ov_addr, ov_ev = pl->ov_event;
    u8 is_w64 = pl->is_wow64;
    u64 iocp_port = (f && f->used && f->open_serial == oser) ? f->iocp_port : 0;
    u64 iocp_key = iocp_port ? f->iocp_key : 0;
    pl->used = 0;

    if (s_pend_lock_cnt > 0) {
        s_pend_lock_cnt--;
    }

    if (pr && pr->state == P_RUNNING && pr->as) {
        u64 *saved_as = this_cpu()->as;
        int switched = (pr->as != saved_as);
        u64 saved_fva = g_thread->fill_va, saved_flen = g_thread->fill_len;
        g_thread->fill_va = 0;
        g_thread->fill_len = 0;

        if (switched) {
            as_switch(pr->as);
        }

        if (is_w64) {
            if (pipe_uok_proc(pr, ov_addr, sizeof(WinOverlapped32), 1)) {
                WinOverlapped32 *o32 = (WinOverlapped32 *)ov_addr;
                o32->internal = status;
                o32->internal_high = 0;
            }
        } else {
            if (pipe_uok_proc(pr, ov_addr, sizeof(WinOverlapped), 1)) {
                WinOverlapped *o64 = (WinOverlapped *)ov_addr;
                o64->internal = status;
                o64->internal_high = 0;
            }
        }

        if (switched) {
            as_switch(saved_as);
        }

        g_thread->fill_va = saved_fva;
        g_thread->fill_len = saved_flen;

        if (ov_ev & ~1ull) {
            sync_event_set(pr, ov_ev & ~1ull);
        }

        if (iocp_port && !(ov_ev & 1ull)) {
            iocp_post_proc(pr, iocp_port, 0, iocp_key, ov_addr);
        }
    }

    sched_wake(&s_flock_wait);
}

static void flock_pump_pending(void)
{
    if (!s_pend_lock_cnt) {
        return;
    }

    for (int i = 0; i < MAX_PEND_LOCKS; i++) {
        PendLock *pl = &s_pend_locks[i];
        if (!pl->used) {
            continue;
        }

        if (!pl->proc || pl->proc->state != P_RUNNING || !pl->f || !pl->f->open ||
            pl->f->open_serial != pl->owner_serial) {
            flock_complete_pend(pl, STATUS_CANCELLED);
            continue;
        }

        if (flock_conflicts(pl->fkey, pl->owner_serial, pl->start, pl->len, pl->exclusive, NULL)) {
            continue;
        }

        int slot = flock_alloc_slot(pl->pid, pl->proc->name);
        if (slot < 0) {
            continue;
        }

        s_flocks[slot].used = 1;
        s_flocks[slot].exclusive = pl->exclusive;
        s_flocks[slot].pid = pl->pid;
        s_flocks[slot].fkey = pl->fkey;
        s_flocks[slot].owner_serial = pl->owner_serial;
        s_flocks[slot].start = pl->start;
        s_flocks[slot].len = pl->len;

        if (slot + 1 > s_flock_hi) {
            s_flock_hi = slot + 1;
        }

        flock_complete_pend(pl, 0);
    }
}

static void flock_cancel_owner(Process *p, u64 oser)
{
    if (!s_pend_lock_cnt) {
        return;
    }

    for (int i = 0; i < MAX_PEND_LOCKS; i++) {
        PendLock *pl = &s_pend_locks[i];
        if (!pl->used || pl->proc != p) {
            continue;
        }

        if (oser && pl->owner_serial != oser) {
            continue;
        }

        flock_complete_pend(pl, STATUS_CANCELLED);
    }
}

int file32_flock_cancel_io(u64 h, u64 ov)
{
    if (!s_pend_lock_cnt) {
        return 0;
    }

    OFile *f = file_of(h);
    if (!f) {
        return 0;
    }

    int cancelled = 0;
    for (int i = 0; i < MAX_PEND_LOCKS; i++) {
        PendLock *pl = &s_pend_locks[i];
        if (!pl->used || pl->proc != g_proc || pl->owner_serial != f->open_serial) {
            continue;
        }

        if (ov && pl->ov_addr != ov) {
            continue;
        }

        flock_complete_pend(pl, STATUS_CANCELLED);
        cancelled = 1;
    }
    return cancelled;
}

int file32_flock_ov_wait(u64 h, u64 ov)
{
    OFile *f = file_of(h);
    if (!f) {
        return 0;
    }

    int matched = 0;
    for (;;) {
        int found = 0;
        for (int i = 0; i < MAX_PEND_LOCKS; i++) {
            const PendLock *pl = &s_pend_locks[i];
            if (pl->used && pl->proc == g_proc && pl->owner_serial == f->open_serial &&
                pl->ov_addr == ov) {
                found = 1;
                matched = 1;
                break;
            }
        }

        if (!found) {
            break;
        }

        sched_block(&s_flock_wait, 0);
        proc_check_kill();
    }
    return matched;
}

static void flock_release_owner(u32 pid, u64 oser)
{
    if (!s_flock_hi) {
        return;
    }

    int removed = 0;
    for (int i = 0; i < s_flock_hi; i++) {
        FileLock *l = &s_flocks[i];
        if (!l->used || l->pid != pid) {
            continue;
        }

        if (oser && l->owner_serial != oser) {
            continue;
        }

        l->used = 0;
        removed = 1;
    }
    while (s_flock_hi > 0 && !s_flocks[s_flock_hi - 1].used) {
        s_flock_hi--;
    }

    if (removed) {
        flock_pump_pending();
        sched_wake(&s_flock_wait);
    }
}

static u64 do_lock_file(u64 h, u64 off, u64 len, int exclusive, int fail_imm, u64 ov_addr,
                        u64 ov_event, int is_wow64)
{
    OFile *f = file_of(h);
    if (!f || f->is_dir) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (len > 0 && (len - 1) > ~0ull - off) {
        return fail(ERROR_INVALID_LOCK_RANGE);
    }

    if (f->overlapped && ov_addr && (ov_event & ~1ull)) {
        u64 eb[1] = {ov_event & ~1ull};
        ResetEvent(eb);
    }

    if (!len) {
        if (f->overlapped && ov_addr) {
            if (is_wow64) {
                WinOverlapped32 *o32 = (WinOverlapped32 *)ov_addr;
                o32->internal = 0;
                o32->internal_high = 0;
            } else {
                WinOverlapped *o64 = (WinOverlapped *)ov_addr;
                o64->internal = 0;
                o64->internal_high = 0;
            }

            if (ov_event & ~1ull) {
                u64 eb[1] = {ov_event & ~1ull};
                SetEvent(eb);
            }

            if (f->iocp_port && !f->skip_sync_iocp && !(ov_event & 1ull)) {
                iocp_post_proc(g_proc, f->iocp_port, 0, f->iocp_key, ov_addr);
            }
        }

        return 1;
    }

    u64 fkey = ofile_lock_key(f);
    if (!fkey) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u64 oser = f->open_serial;
    u32 pid = g_proc ? g_proc->pid : 0;
    for (;;) {
        int same_only = 0;
        if (!flock_conflicts(fkey, oser, off, len, exclusive, &same_only)) {
            int slot = flock_alloc_slot(pid, g_proc ? g_proc->name : "?");
            if (slot < 0) {
                return fail(ERROR_NOT_ENOUGH_MEMORY);
            }

            s_flocks[slot].used = 1;
            s_flocks[slot].exclusive = (u8)(exclusive ? 1 : 0);
            s_flocks[slot].pid = pid;
            s_flocks[slot].fkey = fkey;
            s_flocks[slot].owner_serial = oser;
            s_flocks[slot].start = off;
            s_flocks[slot].len = len;

            if (slot + 1 > s_flock_hi) {
                s_flock_hi = slot + 1;
            }

            if (f->overlapped && ov_addr) {
                if (is_wow64) {
                    if (w32_uok(ov_addr, sizeof(WinOverlapped32), 1)) {
                        WinOverlapped32 *o32 = (WinOverlapped32 *)ov_addr;
                        o32->internal = 0;
                        o32->internal_high = 0;
                    }
                } else if (w32_uok(ov_addr, sizeof(WinOverlapped), 1)) {
                    WinOverlapped *o64 = (WinOverlapped *)ov_addr;
                    o64->internal = 0;
                    o64->internal_high = 0;
                }

                if (ov_event & ~1ull) {
                    u64 eb[1] = {ov_event & ~1ull};
                    SetEvent(eb);
                }

                if (f->iocp_port && !f->skip_sync_iocp && !(ov_event & 1ull)) {
                    iocp_post_proc(g_proc, f->iocp_port, 0, f->iocp_key, ov_addr);
                }
            }

            return 1;
        }

        if (fail_imm) {
            return fail(ERROR_LOCK_VIOLATION);
        }

        if (f->overlapped && ov_addr) {
            int pslot = -1;
            u32 proc_pend = 0;
            for (int i = 0; i < MAX_PEND_LOCKS; i++) {
                if (!s_pend_locks[i].used) {
                    if (pslot < 0) {
                        pslot = i;
                    }
                } else if (pid && s_pend_locks[i].pid == pid) {
                    proc_pend++;
                }
            }

            if (proc_pend >= MAX_PROC_PEND_LOCKS) {
                static u64 s_last_ppend_log;

                u64 now = time_us();
                if (now - s_last_ppend_log >= 5000000ull) {
                    s_last_ppend_log = now;
                    kprintf(
                        "file32: process %s (pid %u) reached pending overlapped lock cap (%u)\n",
                        g_proc ? g_proc->name : "?", pid, MAX_PROC_PEND_LOCKS);
                }

                return fail(ERROR_NOT_ENOUGH_MEMORY);
            }

            if (pslot < 0) {
                static u64 s_last_pend_log;

                u64 now = time_us();
                if (now - s_last_pend_log >= 5000000ull) {
                    s_last_pend_log = now;
                    kprintf("file32: pending overlapped lock table full (%u)\n", MAX_PEND_LOCKS);
                }

                return fail(ERROR_NOT_ENOUGH_MEMORY);
            }

            if (is_wow64) {
                WinOverlapped32 *o32 = (WinOverlapped32 *)ov_addr;
                o32->internal = STATUS_PENDING;
                o32->internal_high = 0;
            } else {
                WinOverlapped *o64 = (WinOverlapped *)ov_addr;
                o64->internal = STATUS_PENDING;
                o64->internal_high = 0;
            }

            PendLock *pl = &s_pend_locks[pslot];
            pl->used = 1;
            pl->exclusive = (u8)(exclusive ? 1 : 0);
            pl->is_wow64 = (u8)(is_wow64 ? 1 : 0);
            pl->pid = pid;
            pl->proc = g_proc;
            pl->f = f;
            pl->fkey = fkey;
            pl->owner_serial = oser;
            pl->start = off;
            pl->len = len;
            pl->ov_addr = ov_addr;
            pl->ov_event = ov_event;
            s_pend_lock_cnt++;
            return fail(ERROR_IO_PENDING);
        }

        if (same_only && (!g_proc || g_proc->nthreads <= 1)) {
            return fail(ERROR_LOCK_VIOLATION);
        }

        g_thread->sync_io_cancel = 0;
        g_thread->sync_io_chan = &s_flock_wait;
        sched_block(&s_flock_wait, 0);
        g_thread->sync_io_chan = NULL;
        proc_check_kill();

        if (g_thread->sync_io_cancel) {
            g_thread->sync_io_cancel = 0;
            return fail(ERROR_OPERATION_ABORTED);
        }

        OFile *f2 = file_of(h);
        if (!f2 || f2->open_serial != oser) {
            return fail(ERROR_INVALID_HANDLE);
        }

        f = f2;
    }
}

static u64 do_unlock_file(u64 h, u64 off, u64 len)
{
    OFile *f = file_of(h);
    if (!f || f->is_dir) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (len > 0 && (len - 1) > ~0ull - off) {
        return fail(ERROR_INVALID_LOCK_RANGE);
    }

    if (!len) {
        return 1;
    }

    u64 fkey = ofile_lock_key(f);
    if (!fkey) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u64 oser = f->open_serial;
    /* Release an exclusive lock before a shared lock when both cover the same range. */
    int hit = -1;
    for (int i = 0; i < s_flock_hi; i++) {
        FileLock *l = &s_flocks[i];
        if (l->used && l->fkey == fkey && l->owner_serial == oser && l->start == off &&
            l->len == len) {
            if (l->exclusive) {
                hit = i;
                break;
            }

            if (hit < 0) {
                hit = i;
            }
        }
    }

    if (hit >= 0) {
        s_flocks[hit].used = 0;
        while (s_flock_hi > 0 && !s_flocks[s_flock_hi - 1].used) {
            s_flock_hi--;
        }
        flock_pump_pending();
        sched_wake(&s_flock_wait);
        return 1;
    }

    return fail(ERROR_NOT_LOCKED);
}

u64 LockFile(u64 *a)
{
    u64 off = ((u64)(u32)a[2] << 32) | (u32)a[1];
    u64 len = ((u64)(u32)a[4] << 32) | (u32)a[3];
    return do_lock_file(a[0], off, len, 1, 1, 0, 0, 0);
}

u64 UnlockFile(u64 *a)
{
    u64 off = ((u64)(u32)a[2] << 32) | (u32)a[1];
    u64 len = ((u64)(u32)a[4] << 32) | (u32)a[3];
    return do_unlock_file(a[0], off, len);
}

u64 LockFileEx(u64 *a)
{
    u32 flags = (u32)a[1];

    if ((u32)a[2] != 0 || !a[5]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!w32_uok(a[5], sizeof(WinOverlapped), 1)) {
        return fail(ERROR_NOACCESS);
    }

    const WinOverlapped *ov = (const WinOverlapped *)a[5];
    u64 off = ((u64)ov->offset_high << 32) | ov->offset;
    u64 len = ((u64)(u32)a[4] << 32) | (u32)a[3];
    return do_lock_file(a[0], off, len, (flags & LOCKFILE_EXCLUSIVE_LOCK) != 0,
                        (flags & LOCKFILE_FAIL_IMMEDIATELY) != 0, a[5], ov->event, 0);
}

u64 file32_lock_file_ex_w64(u64 h, u32 flags, u32 reserved, u32 len_lo, u32 len_hi, u64 ov32_va)
{
    if (reserved != 0 || !ov32_va) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!w32_uok(ov32_va, sizeof(WinOverlapped32), 1)) {
        return fail(ERROR_NOACCESS);
    }

    const WinOverlapped32 *ov = (const WinOverlapped32 *)ov32_va;
    u64 off = ((u64)ov->offset_high << 32) | ov->offset;
    u64 len = ((u64)len_hi << 32) | len_lo;
    u64 ev = (ov->event >= 0xFFFFFFF0u) ? (u64)(i64)(i32)ov->event : (u64)ov->event;
    return do_lock_file(h, off, len, (flags & LOCKFILE_EXCLUSIVE_LOCK) != 0,
                        (flags & LOCKFILE_FAIL_IMMEDIATELY) != 0, ov32_va, ev, 1);
}

u64 UnlockFileEx(u64 *a)
{
    if ((u32)a[1] != 0 || !a[4]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!w32_uok(a[4], sizeof(WinOverlapped), 0)) {
        return fail(ERROR_NOACCESS);
    }

    const WinOverlapped *ov = (const WinOverlapped *)a[4];
    u64 off = ((u64)ov->offset_high << 32) | ov->offset;
    u64 len = ((u64)(u32)a[3] << 32) | (u32)a[2];
    return do_unlock_file(a[0], off, len);
}

static u64 remove_path(u64 *a, int wide, int dir)
{
    char full[VFS_PATH];
    int e;

    if (!upath(a[0], wide, full)) {
        return 0;
    }

    if ((e = vfs_remove(full, dir)) == FS_OK) {
        file32_dir_watch_notify_ex(full, FILE_ACTION_REMOVED, dir);
        return 1;
    }

    return fail(e == FS_ENOTDIR && dir ? ERROR_DIRECTORY : fs_err(e));
}

u64 DeleteFileA(u64 *a) { return remove_path(a, 0, 0); }

u64 DeleteFileW(u64 *a) { return remove_path(a, 1, 0); }

u64 RemoveDirectoryA(u64 *a) { return remove_path(a, 0, 1); }

u64 RemoveDirectoryW(u64 *a) { return remove_path(a, 1, 1); }

static u64 create_dir(u64 *a, int wide)
{
    char full[VFS_PATH];
    int e;

    if (!upath(a[0], wide, full)) {
        return 0;
    }

    e = vfs_mkdir(full);
    if (e == FS_OK) {
        file32_dir_watch_notify_ex(full, FILE_ACTION_ADDED, 1);
        return 1;
    }

    return fail(e == FS_ENOENT ? ERROR_PATH_NOT_FOUND : fs_err(e)); /* EEXIST -> 183 */
}

u64 CreateDirectoryA(u64 *a) { return create_dir(a, 0); }

u64 CreateDirectoryW(u64 *a) { return create_dir(a, 1); }

/* MoveFile(from, to) / MoveFileEx(from, to, flags): bit 0 = replace an existing file. */
static u64 move_file(u64 *a, int wide, u32 flags)
{
    char from[VFS_PATH], to[VFS_PATH];
    int e;

    if (!upath(a[0], wide, from) || !upath(a[1], wide, to)) {
        return 0;
    }

    if (from[0] != to[0]) {
        return fail(ERROR_NOT_SAME_DEVICE);
    }

    e = vfs_rename(from, to);
    if (e == FS_EEXIST && (flags & 1) && !vfs_same_path(from, to)) {
        e = vfs_replace(to, from, NULL);
    }

    if (e == FS_OK) {
        FsStat st;
        int is_dir = (stat_full(to, &st) == FS_OK && (st.attr & FS_ATTR_DIR)) ? 1 : 0;
        file32_dir_watch_notify_rename(from, to, is_dir);
        return 1;
    }

    return fail(fs_err(e));
}

u64 MoveFileA(u64 *a) { return move_file(a, 0, 0); }

u64 MoveFileW(u64 *a) { return move_file(a, 1, 0); }

u64 MoveFileExA(u64 *a) { return move_file(a, 0, (u32)a[2]); }

u64 MoveFileExW(u64 *a) { return move_file(a, 1, (u32)a[2]); }

u64 MoveFileWithProgressA(u64 *a) { return move_file(a, 0, (u32)a[4]); }

u64 MoveFileWithProgressW(u64 *a) { return move_file(a, 1, (u32)a[4]); }

/* ReplaceFileW(lpReplacedFileName, lpReplacementFileName, lpBackupFileName, flags, excl, res) */
u64 ReplaceFileW(u64 *a)
{
    char dst[VFS_PATH], src[VFS_PATH], bak[VFS_PATH];

    if (!upath(a[0], 1, dst) || !upath(a[1], 1, src)) {
        return 0;
    }

    if (a[2] && !upath(a[2], 1, bak)) {
        return 0;
    }

    if (src[0] != dst[0] || (a[2] && dst[0] != bak[0])) {
        return fail(ERROR_NOT_SAME_DEVICE);
    }

    if (dst[0] != 'C') {
        return fail(ERROR_ACCESS_DENIED);
    }

    int e = vfs_replace(dst, src, a[2] ? bak : NULL);
    if (e == FS_OK) {
        file32_dir_watch_notify_ex(src, FILE_ACTION_REMOVED, 0);
        file32_dir_watch_notify_ex(dst, FILE_ACTION_MODIFIED, 0);

        if (a[2]) {
            file32_dir_watch_notify_ex(bak, FILE_ACTION_ADDED, 0);
        }

        return 1;
    }

    return fail(e == FS_ENOENT ? open_err(e, src) : fs_err(e));
}

/* CopyFile(from, to, bFailIfExists) / CopyFileEx(from, to, cb, data, pbCancel, flags) */
static u64 copy_file_impl(u64 pfrom, u64 pto, int wide, int excl)
{
    char from[VFS_PATH], to[VFS_PATH];
    FsStat st;
    int e;

    if (!upath(pfrom, wide, from) || !upath(pto, wide, to)) {
        return 0;
    }

    int existed = (stat_full(to, &st) == FS_OK);

    e = vfs_copy(from, to, excl, NULL);
    if (e == FS_OK) {
        file32_dir_watch_notify_ex(to, existed ? FILE_ACTION_MODIFIED : FILE_ACTION_ADDED, 0);
        return 1;
    }

    return fail(e == FS_EEXIST ? ERROR_FILE_EXISTS : fs_err(e));
}

u64 CopyFileA(u64 *a) { return copy_file_impl(a[0], a[1], 0, (u32)a[2] != 0); }

u64 CopyFileW(u64 *a) { return copy_file_impl(a[0], a[1], 1, (u32)a[2] != 0); }

static u64 copy_file_ex(u64 *a, int wide)
{
    if (a[4]) {
        if (!w32_uok(a[4], 4, 0)) {
            return fail(ERROR_NOACCESS);
        }

        if (*(const u32 *)a[4]) {
            return fail(ERROR_REQUEST_ABORTED);
        }
    }

    return copy_file_impl(a[0], a[1], wide, ((u32)a[5] & COPY_FILE_FAIL_IF_EXISTS) != 0);
}

u64 CopyFileExA(u64 *a) { return copy_file_ex(a, 0); }

u64 CopyFileExW(u64 *a) { return copy_file_ex(a, 1); }

/* CopyFile2(pwszExistingFileName, pwszNewFileName, pExtendedParameters) -> HRESULT */
u64 CopyFile2(u64 *a)
{
    char from[VFS_PATH], to[VFS_PATH];
    u32 err, flags = 0;

    if (!a[0] || !a[1]) {
        return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
    }

    if (a[2]) {
        if (!w32_uok(a[2], 8, 0)) {
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }

        u32 cb = *(const u32 *)(a[2] + 0);
        if (cb < (u32)sizeof(WinCopyFile2ExtParams)) {
            return HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
        }

        flags = *(const u32 *)(a[2] + 4);
    }

    if ((err = upath_e(a[0], 1, from)) != 0 || (err = upath_e(a[1], 1, to)) != 0) {
        return HRESULT_FROM_WIN32(err);
    }

    FsStat st;
    int existed = (stat_full(to, &st) == FS_OK);

    int e = vfs_copy(from, to, (flags & COPY_FILE_FAIL_IF_EXISTS) != 0, NULL);
    if (e == FS_OK) {
        file32_dir_watch_notify_ex(to, existed ? FILE_ACTION_MODIFIED : FILE_ACTION_ADDED, 0);
        return S_OK;
    }

    err = (e == FS_EEXIST) ? ERROR_FILE_EXISTS : fs_err(e);
    return HRESULT_FROM_WIN32(err);
}

/* GetDiskFreeSpaceEx(dir or NULL, &free_for_caller, &total, &total_free) */
static u64 disk_free(u64 *a, int wide)
{
    char full[VFS_PATH];
    u64 total, avail;

    if (!a[0]) {
        kstrlcpy(full, vfs_cwd(), VFS_PATH);
    } else if (!upath(a[0], wide, full)) {
        return 0;
    }

    if (vfs_usage(full, &total, &avail) != FS_OK) {
        return fail(ERROR_NOT_READY);
    }

    for (int i = 1; i <= 3; i++) {
        if (!a[i]) {
            continue;
        }

        if (!w32_uok(a[i], 8, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u64 *)a[i] = i == 2 ? total : avail;
    }
    return 1;
}

u64 GetDiskFreeSpaceExA(u64 *a) { return disk_free(a, 0); }

u64 GetDiskFreeSpaceExW(u64 *a) { return disk_free(a, 1); }

/* GetDiskFreeSpaceA/W(root, &spc, &bps, &free_clusters, &total_clusters) */
static u64 disk_free_legacy(u64 *a, int wide)
{
    char full[VFS_PATH];
    u64 total = 0, avail = 0;

    if (!a[0]) {
        kstrlcpy(full, vfs_cwd(), VFS_PATH);
    } else if (!upath(a[0], wide, full)) {
        return 0;
    }

    if (vfs_usage(full, &total, &avail) != FS_OK) {
        return fail(ERROR_NOT_READY);
    }

    const u32 bps = 512u, spc = 64u; /* 32 KB clusters */
    const u64 bpc = (u64)bps * spc;

    u64 fc = avail / bpc, tc = total / bpc;
    if (fc > 0xFFFFFFFFull) {
        fc = 0xFFFFFFFFull;
    }

    if (tc > 0xFFFFFFFFull) {
        tc = 0xFFFFFFFFull;
    }

    u32 vals[4] = {spc, bps, (u32)fc, (u32)tc};
    for (int i = 0; i < 4; i++) {
        if (!a[i + 1]) {
            continue;
        }

        if (!w32_uok(a[i + 1], 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u32 *)a[i + 1] = vals[i];
    }
    return 1;
}

u64 GetDiskFreeSpaceA(u64 *a) { return disk_free_legacy(a, 0); }

u64 GetDiskFreeSpaceW(u64 *a) { return disk_free_legacy(a, 1); }

u64 GetLogicalDrives(u64 *a)
{
    (void)a;
    return (1u << ('C' - 'A')) | exfat_ro_drive_mask() | (ntfs_mounted() ? 1u << ('W' - 'A') : 0u);
}

/* GetLogicalDriveStringsW(nBufferLength, lpBuffer). Needed by python314.dll. */
u64 GetLogicalDriveStringsW(u64 *a)
{
    u32 mask = (u32)GetLogicalDrives(a);
    char buf[26 * 4 + 1];
    u32 total = 0;
    for (int i = 0; i < 26; i++) {
        if (!(mask & (1u << i))) {
            continue;
        }

        buf[total++] = (char)('A' + i);
        buf[total++] = ':';
        buf[total++] = '\\';
        buf[total++] = 0;
    }
    buf[total++] = 0; /* final double-NUL */

    u32 cap = (u32)a[0];
    if (cap < total) {
        return total;
    }

    if (!a[1] || !w32_uok(a[1], (u64)total * 2ull, 1)) {
        return fail(ERROR_NOACCESS);
    }

    for (u32 i = 0; i < total; i++) {
        ((u16 *)a[1])[i] = (u8)buf[i];
    }
    return total - 1; /* WCHARs excl. final NUL */
}

static u64 drive_type(u64 *a, int wide)
{
    char full[VFS_PATH];

    if (!a[0]) {
        kstrlcpy(full, vfs_cwd(), VFS_PATH);
    } else if (!upath(a[0], wide, full)) {
        return DRIVE_NO_ROOT_DIR;
    }

    if (full[0] == 'W') {
        return ntfs_mounted() ? DRIVE_FIXED : DRIVE_NO_ROOT_DIR;
    }

    if (full[0] >= 'D' && full[0] <= 'K') {
        if (!exfat_ro_is_mounted(full[0])) {
            return DRIVE_NO_ROOT_DIR;
        }

        return exfat_ro_is_removable(full[0]) ? DRIVE_REMOVABLE : DRIVE_FIXED;
    }

    return fs_mounted() ? DRIVE_FIXED : DRIVE_RAMDISK;
}

u64 GetDriveTypeA(u64 *a) { return drive_type(a, 0); }

u64 GetDriveTypeW(u64 *a) { return drive_type(a, 1); }

/* GetBinaryTypeA/W(lpApplicationName, lpBinaryType). Needed by cargo.exe. */
static u64 get_binary_type(u64 *a, int wide)
{
    char full[VFS_PATH];
    FsStat st;
    u8 hdr[512];
    int e;

    if (!a[1] || !w32_uok(a[1], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (!upath(a[0], wide, full)) {
        return 0;
    }

    if ((e = stat_full(full, &st)) != FS_OK) {
        return fail(open_err(e, full));
    }

    if (st.attr & FS_ATTR_DIR) {
        return fail(ERROR_BAD_EXE_FORMAT);
    }

    i64 got = vfs_read_file(full, hdr, sizeof hdr);
    u32 btype = SCS_64BIT_BINARY;
    int is_exe = 0;

    if (got >= (i64)sizeof(WinImageDosHeader) && hdr[0] == 'M' && hdr[1] == 'Z') {
        is_exe = 1;

        u32 lfa = *(const u32 *)(hdr + 0x3C);
        if ((u64)lfa + 26ull <= (u64)got && memcmp(hdr + lfa, "PE\0\0", 4) == 0) {
            u16 magic = *(const u16 *)(hdr + lfa + WIN_OFF(WinImageNtHeaders64, optional_header));
            if (magic == 0x10B) {
                btype = SCS_32BIT_BINARY;
            }
        }
    } else {
        usize len = kstrlen(full);
        if (len >= 4 && !kstricmp(full + len - 4, ".exe")) {
            is_exe = 1;
        }
    }

    if (!is_exe) {
        return fail(ERROR_BAD_EXE_FORMAT);
    }

    if (!w32_uok(a[1], 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    *(u32 *)a[1] = btype;
    return 1;
}

u64 GetBinaryTypeA(u64 *a) { return get_binary_type(a, 0); }

u64 GetBinaryTypeW(u64 *a) { return get_binary_type(a, 1); }

/* ------------------------------------------------ current directory */

/* Copy the string s to the user buffer buf[n] (chars; UTF-16 if wide) the
   way GetCurrentDirectory and friends do: returns its length if it fits,
   else the size needed including the terminator. */
static u64 put_str(const char *s, u64 buf, u64 n, int wide)
{
    u64 len = kstrlen(s), sz = wide ? 2 : 1;
    if (len + 1 > n) {
        return len + 1;
    }

    if (!w32_uok(buf, (len + 1) * sz, 1)) {
        return fail(ERROR_NOACCESS);
    }

    for (u64 i = 0; i <= len; i++) {
        if (wide) {
            ((u16 *)buf)[i] = (u8)s[i];
        } else {
            ((char *)buf)[i] = s[i];
        }
    }
    return len;
}

u64 GetCurrentDirectoryA(u64 *a) { return put_str(vfs_cwd(), a[1], (u32)a[0], 0); }

u64 GetCurrentDirectoryW(u64 *a) { return put_str(vfs_cwd(), a[1], (u32)a[0], 1); }

static u64 set_cwd(u64 *a, int wide)
{
    char full[VFS_PATH];
    int e;

    if (!upath(a[0], wide, full)) {
        return 0;
    }

    if (!g_proc->file_state) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if ((e = vfs_chdir(full)) == FS_OK) {
        return 1;
    }

    return fail(e == FS_ENOTDIR ? ERROR_DIRECTORY : fs_err(e));
}

u64 SetCurrentDirectoryA(u64 *a) { return set_cwd(a, 0); }

u64 SetCurrentDirectoryW(u64 *a) { return set_cwd(a, 1); }

/* GetFullPathName(name, n, buf, &file_part) */
static u64 full_path(u64 *a, int wide)
{
    char full[VFS_PATH], dir[VFS_PATH];
    u64 r, sz = wide ? 2 : 1;

    if (!upath(a[0], wide, full)) {
        return 0;
    }

    if (a[3] && !w32_uok(a[3], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    r = put_str(full, a[2], (u32)a[1], wide);
    if (r && r == kstrlen(full) && a[3] && w32_uok(a[3], 8, 1)) {
        const char *last = split(full, dir);
        *(u64 *)a[3] = *last ? a[2] + (u64)(last - full) * sz : 0;
    }

    return r;
}

u64 GetFullPathNameA(u64 *a) { return full_path(a, 0); }

u64 GetFullPathNameW(u64 *a) { return full_path(a, 1); }

static u32 s_tmp_seq = 1;

enum {
    TEMP_FILE_PREFIX_LEN = 3,
    TEMP_FILE_SUFFIX_RESERVE = 14,
    TEMP_FILE_UNIQUE_MASK = 0xFFFFu,
    TEMP_FILE_MAX_ATTEMPTS = 4096u,
};

static u64 get_temp_filename(u64 *a, int wide) /* (path, prefix, unique, out) */
{
    char dir[VFS_PATH];
    char prefix[16];
    char full_path[VFS_PATH];

    if (!upath(a[0], wide, dir)) {
        return 0;
    }

    if (w32_ucopy(a[1], wide, prefix, sizeof prefix) < 0) {
        return fail(ERROR_NOACCESS);
    }

    prefix[TEMP_FILE_PREFIX_LEN] = 0;

    usize dir_len = kstrlen(dir);
    if (dir_len > MAX_PATH - TEMP_FILE_SUFFIX_RESERVE) {
        return fail(ERROR_BUFFER_OVERFLOW);
    }

    const char *separator = (dir_len && dir[dir_len - 1] == '\\') ? "" : "\\";
    u32 unique = (u32)a[2] & TEMP_FILE_UNIQUE_MASK;
    int created = 0;

    if (unique != 0u) {
        ksnprintf(full_path, sizeof full_path, "%s%s%s%04X.tmp", dir, separator, prefix, unique);
    } else {
        u32 base = (s_tmp_seq++ ^ (u32)g_ticks) & TEMP_FILE_UNIQUE_MASK;

        for (u32 attempt = 0; attempt < TEMP_FILE_MAX_ATTEMPTS; attempt++) {
            u32 candidate = (base + attempt) & TEMP_FILE_UNIQUE_MASK;
            if (!candidate) {
                candidate = 1u;
            }

            ksnprintf(full_path, sizeof full_path, "%s%s%s%04X.tmp", dir, separator, prefix,
                      candidate);

            VFile file;

            int err = open_full(full_path, FS_O_CREATE | FS_O_EXCL | FS_O_WRITE, 1, &file);
            if (err == FS_OK) {
                vclose(&file);
                unique = candidate;
                s_tmp_seq = candidate + 1u;
                created = 1;
                break;
            }

            if (err != FS_EEXIST) {
                return fail(fs_err(err));
            }
        }

        if (!created) {
            return fail(ERROR_FILE_EXISTS);
        }
    }

    usize len = kstrlen(full_path);
    if (len >= MAX_PATH) {
        len = MAX_PATH - 1;
    }

    if (!w32_uok(a[3], (len + 1) << wide, 1)) {
        if (created) {
            vfs_remove(full_path, 0);
        }

        return fail(ERROR_NOACCESS);
    }

    for (usize i = 0; i < len; i++) {
        if (wide) {
            ((u16 *)a[3])[i] = (u8)full_path[i];
        } else {
            ((char *)a[3])[i] = full_path[i];
        }
    }

    if (wide) {
        ((u16 *)a[3])[len] = 0;
    } else {
        ((char *)a[3])[len] = 0;
    }

    return unique;
}

u64 GetTempFileNameA(u64 *a) { return get_temp_filename(a, 0); }

u64 GetTempFileNameW(u64 *a) { return get_temp_filename(a, 1); }

/* GetFinalPathNameByHandleW(hFile, lpszFilePath, cchFilePath, dwFlags) */
u64 GetFinalPathNameByHandleW(u64 *a)
{
    OFile *f = file_of(a[0]);
    if (!f) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u32 vol = (u32)a[3] & (VOLUME_NAME_NONE | VOLUME_NAME_NT | VOLUME_NAME_GUID);
    if (vol == VOLUME_NAME_NONE) {
        const char *p = (f->path[0] && f->path[1] == ':') ? f->path + 2 : f->path;
        return put_str(p, a[1], (u32)a[2], 1);
    }

    char out[VFS_PATH + 4];
    ksnprintf(out, sizeof out, "\\\\?\\%s", f->path);
    return put_str(out, a[1], (u32)a[2], 1);
}

u64 GetVolumePathNameW(u64 *a) /* (file, volOut, cch) */
{
    char full[VFS_PATH], root[4] = "C:\\";

    if (!upath(a[0], 1, full)) {
        return 0;
    }

    root[0] = full[0];
    return put_str(root, a[1], (u32)a[2], 1) < (u32)a[2] ? 1 : 0;
}

static u64 search_path(u64 *a, int wide) /* (path, file, ext, cch, buf, &filePart) */
{
    char fn[MAX_PATH], ext[32], full[VFS_PATH], dir[VFS_PATH];

    if (w32_ucopy(a[1], wide, fn, sizeof fn) <= 0) {
        return fail(ERROR_FILE_NOT_FOUND);
    }

    if (a[2] && w32_ucopy(a[2], wide, ext, sizeof ext) > 0) {
        int has_dot = 0;
        for (const char *p = fn; *p; p++) {
            if (*p == '.') {
                has_dot = 1;
            }
        }

        if (!has_dot) {
            kstrlcpy(fn + kstrlen(fn), ext, sizeof fn - kstrlen(fn));
        }
    }

    int found = 0;

    if (a[0]) {
        char sp[VFS_PATH];

        if (w32_ucopy(a[0], wide, sp, sizeof sp) > 0 && vfs_full(sp, dir)) {
            found = join(dir, fn, full) && is_file(full);
        }
    } else {
        found = vfs_search_file(fn, full) || (join("C:\\", fn, full) && is_file(full));
    }

    if (!found) {
        return fail(ERROR_FILE_NOT_FOUND);
    }

    u64 r = put_str(full, a[4], (u32)a[3], wide);

    if (a[5] && w32_uok(a[5], 8, 1)) {
        if (r && r == kstrlen(full)) {
            const char *last = split(full, dir);
            *(u64 *)a[5] = *last ? a[4] + (u64)(last - full) * (wide ? 2ull : 1ull) : 0;
        } else {
            *(u64 *)a[5] = 0;
        }
    }

    return r;
}

u64 SearchPathA(u64 *a) { return search_path(a, 0); }

u64 SearchPathW(u64 *a) { return search_path(a, 1); }

/* ----------------------------------------------------------- find */

/* Wildcard match, ASCII case-insensitive: '*' any run, '?' any one char. */
int vfs_match(const char *p, const char *s)
{
    const char *star = NULL, *back = NULL;
    for (;;) {
        if (*p == '*') {
            star = ++p;
            back = s;
        } else if (!*s) {
            return !*p;
        } else if (*p == '?' || up(*p) == up(*s)) {
            p++;
            s++;
        } else if (star) {
            p = star;
            s = ++back;
        } else {
            return 0;
        }
    }
}

/* The next match of a find -> WIN32_FIND_DATAA (320 bytes) or W (592) at p.
   1 = stored, 0 = no more, < 0 = FS error, -100 = p is not writable. */
static int find_next(Find *fi, u64 p, int wide)
{
    FsStat st;
    u8 fd[sizeof(WinFindDataW)];
    int r;
    for (;;) {
        if (fi->done) {
            return 0;
        }

        if ((r = readdir_full(fi->dir, &fi->cookie, &st)) <= 0) {
            fi->done = 1;
            return r;
        }

        if (vfs_match(fi->pat, st.name)) {
            break;
        }
    }
    memset(fd, 0, sizeof fd);
    put_attr_data(fd, &st);
    for (u32 i = 0; i < MAX_PATH - 1 && st.name[i]; i++) {
        if (wide) {
            *(u16 *)(fd + WIN_OFF(WinFindDataW, file_name) + 2 * i) = (u8)st.name[i];
        } else {
            fd[(u32)WIN_OFF(WinFindDataA, file_name) + i] = (u8)st.name[i];
        }
    }

    if (!w32_uok(p, wide ? sizeof(WinFindDataW) : sizeof(WinFindDataA), 1)) {
        return -100; /* again: readdir blocked */
    }

    memcpy((void *)p, fd, wide ? sizeof(WinFindDataW) : sizeof(WinFindDataA));
    return 1;
}

static u64 find_first_impl(u64 pname, u64 pdata, int wide)
{
    char full[VFS_PATH];
    FState *s = g_proc->file_state;
    const char *pat;
    Find *fi;
    int i, r;

    if (!upath(pname, wide, full)) {
        return INVALID_HANDLE_VAL;
    }

    if (!w32_uok(pdata, wide ? sizeof(WinFindDataW) : sizeof(WinFindDataA), 1)) {
        return fail_h(ERROR_NOACCESS);
    }

    if (!s) {
        return fail_h(ERROR_NOT_ENOUGH_MEMORY);
    }

    for (i = 0; i < MAX_FIND && s->finds[i].used; i++) {
    }

    if (i == MAX_FIND) {
        limit_full(g_proc, LIM_FINDS, MAX_FIND);
        return fail_h(ERROR_TOO_MANY_OPEN_FILES);
    }

    limit_used(g_proc, LIM_FINDS, (u32)i + 1, MAX_FIND);
    fi = &s->finds[i];
    memset(fi, 0, sizeof *fi);
    fi->used = 1; /* reserved: the search blocks */
    pat = split(full, fi->dir);
    kstrlcpy(fi->pat, !kstrcmp(pat, "*.*") ? "*" : pat, sizeof fi->pat);

    r = *pat ? find_next(fi, pdata, wide) : 0;
    if (r == 1) {
        return H_FIND0 + 4ull * (u64)i;
    }

    fi->used = 0;
    return fail_h(r == 0                              ? ERROR_FILE_NOT_FOUND
                  : r == -100                         ? ERROR_NOACCESS
                  : r == FS_ENOENT || r == FS_ENOTDIR ? ERROR_PATH_NOT_FOUND
                                                      : fs_err(r));
}

u64 FindFirstFileA(u64 *a) { return find_first_impl(a[0], a[1], 0); }

u64 FindFirstFileW(u64 *a) { return find_first_impl(a[0], a[1], 1); }

u64 FindFirstFileExA(u64 *a) { return find_first_impl(a[0], a[2], 0); }

u64 FindFirstFileExW(u64 *a) { return find_first_impl(a[0], a[2], 1); }

static Find *find_of(u64 h)
{
    FState *s = g_proc->file_state;
    u64 i = (h - H_FIND0) / 4;
    return s && h >= H_FIND0 && !(h & 3) && i < MAX_FIND && s->finds[i].used ? &s->finds[i] : NULL;
}

static u64 find_more(u64 *a, int wide)
{
    Find *fi = find_of(a[0]);
    int r;

    if (!fi) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (!w32_uok(a[1], wide ? sizeof(WinFindDataW) : sizeof(WinFindDataA), 1)) {
        return fail(ERROR_NOACCESS);
    }

    r = find_next(fi, a[1], wide);
    return r == 1 ? 1 : fail(r == 0 ? ERROR_NO_MORE_FILES : r == -100 ? ERROR_NOACCESS : fs_err(r));
}

u64 FindNextFileA(u64 *a) { return find_more(a, 0); }

u64 FindNextFileW(u64 *a) { return find_more(a, 1); }

u64 FindClose(u64 *a)
{
    Find *fi = find_of(a[0]);
    if (!fi) {
        return fail(ERROR_INVALID_HANDLE);
    }

    fi->used = 0;
    return 1;
}

/* Volume enumeration stubs needed by python314.dll. */
u64 FindFirstVolumeW(u64 *a)
{
    (void)a;
    return fail_h(ERROR_NO_MORE_FILES);
}

u64 FindNextVolumeW(u64 *a)
{
    (void)a;
    return fail(ERROR_NO_MORE_FILES);
}

u64 FindVolumeClose(u64 *a)
{
    (void)a;
    return 1;
}

/* ----------------------------------------------------- DLL directories */

static u64 set_dll_dir(u64 p, int wide)
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;
    char raw[MAX_PATH], full[VFS_PATH];

    if (!s) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (!p) {
        s->dlldir[0] = 0;
        s->dlldir_nocwd = 0;
        return 1;
    }

    i64 n = w32_ucopy(p, wide, raw, sizeof raw);
    if (n < 0) {
        return fail(n == -2 ? ERROR_FILENAME_EXCED_RANGE : ERROR_NOACCESS);
    }

    if (!n) {
        s->dlldir[0] = 0;
        s->dlldir_nocwd = 1;
        return 1;
    }

    s->dlldir_nocwd = 0;

    if (vfs_full(raw, full)) {
        kstrlcpy(s->dlldir, full, VFS_PATH);
    } else {
        kstrlcpy(s->dlldir, raw, VFS_PATH);
    }

    return 1;
}

u64 SetDllDirectoryA(u64 *a) { return set_dll_dir(a[0], 0); }

u64 SetDllDirectoryW(u64 *a) { return set_dll_dir(a[0], 1); }

static u64 get_dll_dir(u64 *a, int wide)
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;
    u32 cap = (u32)a[0];

    if (!s || !s->dlldir[0]) {
        if (cap && a[1]) {
            if (!w32_uok(a[1], wide ? 2 : 1, 1)) {
                return fail(ERROR_NOACCESS);
            }

            if (wide) {
                *(u16 *)a[1] = 0;
            } else {
                *(char *)a[1] = 0;
            }
        }

        w32_set_err(0);
        return 0;
    }

    return put_str(s->dlldir, a[1], cap, wide);
}

u64 GetDllDirectoryA(u64 *a) { return get_dll_dir(a, 0); }

u64 GetDllDirectoryW(u64 *a) { return get_dll_dir(a, 1); }

u64 AddDllDirectory(u64 *a) /* (PCWSTR NewDirectory) -> cookie */
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;
    char raw[MAX_PATH], full[VFS_PATH];

    if (!s) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (!a[0]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i64 n = w32_ucopy(a[0], 1, raw, sizeof raw);
    if (n <= 0) {
        return fail(n == -1 ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER);
    }

    if (!vfs_full(raw, full)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    for (int i = 0; i < MAX_DLL_DIRS; i++) {
        if (s->add_dirs[i].used) {
            continue;
        }

        u32 ck = ++s->next_dll_cookie;
        if (!ck) {
            ck = ++s->next_dll_cookie;
        }

        s->add_dirs[i].used = 1;
        s->add_dirs[i].cookie = ck;
        kstrlcpy(s->add_dirs[i].path, full, VFS_PATH);
        return (u64)ck;
    }
    kprintf("file32: AddDllDirectory table full (%u)\n", MAX_DLL_DIRS);
    return fail(ERROR_NOT_ENOUGH_MEMORY);
}

u64 RemoveDllDirectory(u64 *a) /* (DLL_DIRECTORY_COOKIE) */
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;
    if (!s || !a[0] || a[0] > 0xFFFFFFFFull) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u32 ck = (u32)a[0];
    for (int i = 0; i < MAX_DLL_DIRS; i++) {
        if (s->add_dirs[i].used && s->add_dirs[i].cookie == ck) {
            s->add_dirs[i].used = 0;
            return 1;
        }
    }
    return fail(ERROR_INVALID_PARAMETER);
}
