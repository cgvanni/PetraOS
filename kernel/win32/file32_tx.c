/* file32_tx.c -- Kernel-enforced Transactional Agent Sandboxes (tx run).
 *
 * Processes launched via `tx run` (and all of their descendants) inherit
 * `Process.tx_id`. While inside a transaction:
 *   - Writes, creates, deletes, mkdirs, and renames on C: are redirected to
 *     isolated per-transaction staging files under C:\Temp\.tx\tx<id>\ so the
 *     real C: filesystem stays completely untouched until explicit `tx commit`.
 *   - Protected system paths (is_sys_protected) and C:\Temp\.tx itself remain
 *     strictly inaccessible/immutable both inside the sandbox and on commit.
 *   - Outbound sockets and DNS are gated by the transaction's network policy
 *     (--net=none by default, or --net=allow:<ip>:<port>, or --net=all).
 *   - When all processes in the transaction exit, state transitions to TX_READY
 *     and the desktop taskbar pill updates for 1-click diff / Commit / Discard.
 */
#include "file32_int.h"
#include "sync.h"
#include "gui.h"
#include "net.h"

#define MAX_TX         8
#define TX_CHUNK       128 /* entries per block, allocated when needed */
#define TX_CHUNKS      32
#define MAX_TX_ENTRIES (TX_CHUNK * TX_CHUNKS)

enum {
    TX_FREE = 0,
    TX_RUNNING = 1,
    TX_READY = 2,
    TX_COMMITTED = 3,
    TX_DISCARDED = 4,
    TX_COMMITTING = 5,
};

enum {
    TX_NET_NONE = 0,
    TX_NET_ALLOWLIST = 1,
    TX_NET_ALL = 2,
};

enum {
    TX_OP_CREATE = 1,
    TX_OP_MODIFY = 2,
    TX_OP_DELETE = 3,
    TX_OP_MKDIR = 4,
};

typedef struct TxEntry {
    u8 used;
    u8 kind;
    u64 orig_size;
    char orig[VFS_PATH];
    char stage[VFS_PATH];
} TxEntry;

typedef struct TxBox {
    u8 state;
    u8 net_policy;
    u32 id;
    u32 root_pid;
    u32 live_procs;
    u32 exit_code;
    u32 net_blocked_cnt;
    u32 allow_ip;
    u16 allow_port;
    u32 next_seq;
    char label[48];
    char stage_dir[VFS_PATH];
    TxEntry *chunk[TX_CHUNKS]; /* blocks never move: pointers to entries stay valid */
    u32 nentries;
    u32 applied;   /* changes already on C: after a commit that failed part-way */
    u8 auto_close; /* started by PetraTxOp: closes itself when nothing was changed */
} TxBox;

static TxBox s_tx[MAX_TX];
static u32 s_tx_next_id = 1;

#define TX_CHUNK_PAGES (((usize)TX_CHUNK * sizeof(TxEntry) + PAGE_SIZE - 1) / PAGE_SIZE)

static __inline TxEntry *tx_ent(const TxBox *tx, u32 i)
{
    return &tx->chunk[i / TX_CHUNK][i % TX_CHUNK];
}

static void tx_free_entries(TxBox *tx)
{
    tx->nentries = 0;
    for (u32 i = 0; i < TX_CHUNKS; i++) {
        if (tx->chunk[i]) {
            pages_free(tx->chunk[i], TX_CHUNK_PAGES);
        }

        tx->chunk[i] = NULL;
    }
}

static int tx_is_internal_path(const char *full)
{
    if (!full || up(full[0]) != 'C' || full[1] != ':' || full[2] != '\\') {
        return 0;
    }

    if (kstrnicmp(full + 3, "Temp\\.tx", 8) == 0 && (full[11] == 0 || full[11] == '\\')) {
        return 1;
    }

    return 0;
}

static TxBox *tx_find(u32 id)
{
    if (!id) {
        return NULL;
    }

    for (int i = 0; i < MAX_TX; i++) {
        if (s_tx[i].state != TX_FREE && s_tx[i].id == id) {
            return &s_tx[i];
        }
    }
    return NULL;
}

static TxEntry *tx_find_entry(TxBox *tx, const char *full)
{
    if (!tx || !full) {
        return NULL;
    }

    for (u32 i = 0; i < tx->nentries; i++) {
        if (tx_ent(tx, i)->used && vfs_same_path(tx_ent(tx, i)->orig, full)) {
            return tx_ent(tx, i);
        }
    }
    return NULL;
}

static u32 tx_free_slots(const TxBox *tx)
{
    u32 free_used = 0;
    for (u32 i = 0; i < tx->nentries; i++) {
        if (!tx_ent(tx, i)->used) {
            free_used++;
        }
    }
    return free_used + (MAX_TX_ENTRIES - tx->nentries);
}

static TxEntry *tx_alloc_entry(TxBox *tx, const char *full)
{
    for (u32 i = 0; i < tx->nentries; i++) {
        if (!tx_ent(tx, i)->used) {
            memset(tx_ent(tx, i), 0, sizeof(TxEntry));
            tx_ent(tx, i)->used = 1;
            kstrlcpy(tx_ent(tx, i)->orig, full, sizeof tx_ent(tx, i)->orig);
            return tx_ent(tx, i);
        }
    }

    if (tx->nentries >= MAX_TX_ENTRIES) {
        return NULL;
    }

    u32 ci = tx->nentries / TX_CHUNK;
    if (!tx->chunk[ci] && !(tx->chunk[ci] = (TxEntry *)pages_alloc(TX_CHUNK_PAGES, 0))) {
        return NULL;
    }

    TxEntry *e = tx_ent(tx, tx->nentries++);
    memset(e, 0, sizeof *e);
    e->used = 1;
    kstrlcpy(e->orig, full, sizeof e->orig);
    return e;
}

static int tx_ensure_stage_dir(TxBox *tx)
{
    if (!fs_mounted()) {
        return 0;
    }

    FsStat st;

    if (fs_stat("\\Temp", &st) != FS_OK) {
        fs_mkdir("\\Temp");
    }

    if (fs_stat("\\Temp\\.tx", &st) != FS_OK) {
        fs_mkdir("\\Temp\\.tx");
    }

    if (fs_stat(tx->stage_dir + 2, &st) != FS_OK) {
        if (fs_mkdir(tx->stage_dir + 2) != FS_OK) {
            return 0;
        }
    }

    return 1;
}

static void tx_ensure_parent_dirs_raw(const char *full)
{
    char tmp[VFS_PATH];
    kstrlcpy(tmp, full, sizeof tmp);
    for (char *p = tmp + 3; *p; p++) {
        if (*p == '\\') {
            *p = 0;
            FsStat st;

            if (fs_stat(tmp + 2, &st) != FS_OK) {
                fs_mkdir(tmp + 2);
            }

            *p = '\\';
        }
    }
}

/* Raw exFAT file copy bypassing any tx interception (for COW staging & commit). */
static int tx_copy_raw(const char *src_full, const char *dst_full)
{
    FsFile *sf = NULL, *df = NULL;

    int e = fs_open(src_full + 2, 0, &sf);
    if (e != FS_OK) {
        return e;
    }

    e = fs_open(dst_full + 2, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC, &df);
    if (e != FS_OK) {
        fs_close(sf);
        return e;
    }

    u64 pages = 8;

    void *kb = io_buf(&pages);
    if (!kb) {
        fs_close(sf);
        fs_close(df);
        return FS_ENOMEM;
    }

    u64 off = 0, sz = fs_size(sf);
    while (off < sz) {
        u64 want = sz - off;
        if (want > pages * PAGE_SIZE) {
            want = pages * PAGE_SIZE;
        }

        i64 r = fs_read(sf, off, kb, want);
        if (r <= 0) {
            e = r < 0 ? (int)r : FS_EIO;
            break;
        }

        i64 w = fs_write(df, off, kb, (u64)r);
        if (w != r) {
            e = w < 0 ? (int)w : FS_EIO;
            break;
        }

        off += (u64)r;
    }
    pages_free(kb, pages);
    fs_close(sf);
    fs_close(df);
    return e;
}

/* ------------------------------------------- Process lifecycle & Net hooks */

void tx_proc_attach(Process *p)
{
    if (!p || !p->tx_id) {
        return;
    }

    TxBox *tx = tx_find(p->tx_id);
    if (!tx) {
        return;
    }

    tx->live_procs++;

    if (!tx->root_pid) {
        tx->root_pid = p->pid;
    }

    desktop_tx_changed();
}

void tx_proc_exit(Process *p)
{
    if (!p || !p->tx_id) {
        return;
    }

    TxBox *tx = tx_find(p->tx_id);
    if (!tx) {
        return;
    }

    if (p->pid == tx->root_pid) {
        tx->exit_code = p->exit_code;
    }

    if (tx->live_procs > 0) {
        tx->live_procs--;
    }

    if (tx->live_procs == 0 && tx->state == TX_RUNNING) {
        int changed = 0;
        for (u32 i = 0; i < tx->nentries; i++) {
            changed |= tx_ent(tx, i)->used;
        }
        tx->state = (tx->auto_close && !changed) ? TX_DISCARDED : TX_READY;
        sched_wake(tx);
        desktop_tx_changed();
    }
}

int tx_check_net(u32 tx_id, u32 ip, u16 port)
{
    TxBox *tx = tx_find(tx_id);
    if (!tx) {
        return 0; /* fail-closed */
    }

    if (tx->net_policy == TX_NET_ALL) {
        return 1;
    }

    if (tx->net_policy == TX_NET_ALLOWLIST && ip != 0 && tx->allow_ip == ip &&
        (tx->allow_port == 0 || tx->allow_port == port)) {
        return 1;
    }

    tx->net_blocked_cnt++;

    if (tx->net_blocked_cnt <= 4) {
        if (ip == 0 && port == 53) {
            kprintf("tx #%u: blocked external DNS lookup\n", tx->id);
        } else {
            kprintf("tx #%u: blocked outbound %u.%u.%u.%u:%u\n", tx->id, (ip >> 24) & 255,
                    (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, (u32)port);
        }
    }

    return 0;
}

/* ------------------------------------------- VFS Interception */

int tx_intercept_stat(u32 tx_id, const char *full, FsStat *st, int *err_out)
{
    if (!tx_id || !full || full[0] != 'C') {
        return 0;
    }

    if (tx_is_internal_path(full)) {
        *err_out = FS_ENOENT;
        return 1;
    }

    TxBox *tx = tx_find(tx_id);
    if (!tx) {
        return 0;
    }

    TxEntry *e = tx_find_entry(tx, full);
    if (!e) {
        return 0;
    }

    if (e->kind == TX_OP_DELETE) {
        *err_out = FS_ENOENT;
        return 1;
    }

    if (e->kind == TX_OP_MKDIR) {
        char dir[VFS_PATH];
        memset(st, 0, sizeof *st);
        st->attr = FS_ATTR_DIR;
        kstrlcpy(st->name, split(full, dir), sizeof st->name);
        *err_out = FS_OK;
        return 1;
    }

    int r = fs_stat(e->stage + 2, st);
    if (r == FS_OK) {
        char dir[VFS_PATH];
        kstrlcpy(st->name, split(full, dir), sizeof st->name);
    }

    *err_out = r;
    return 1;
}

int tx_intercept_open(u32 tx_id, const char *full, u32 flags, int want_write, VFile *v,
                      int *err_out)
{
    if (!tx_id || !full || full[0] != 'C') {
        return 0;
    }

    if (tx_is_internal_path(full)) {
        *err_out = VFS_EROFS;
        return 1;
    }

    TxBox *tx = tx_find(tx_id);
    if (!tx) {
        *err_out = VFS_EROFS;
        return 1;
    }

    TxEntry *e = tx_find_entry(tx, full);
    int is_write = want_write || (flags & (FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC));

    if (!is_write) {
        if (!e) {
            return 0; /* fall through to real C: read-only */
        }

        if (e->kind == TX_OP_DELETE) {
            *err_out = FS_ENOENT;
            return 1;
        }

        if (e->kind == TX_OP_MKDIR) {
            *err_out = FS_EISDIR;
            return 1;
        }

        *err_out = fs_open(e->stage + 2, flags, &v->d);
        return 1;
    }

    if (!fs_mounted()) {
        *err_out = VFS_EROFS;
        return 1;
    }

    if (e && e->kind == TX_OP_MKDIR) {
        *err_out = FS_EISDIR;
        return 1;
    }

    if (e && e->kind != TX_OP_DELETE) {
        if (flags & FS_O_EXCL) {
            *err_out = FS_EEXIST;
            return 1;
        }

        *err_out = fs_open(e->stage + 2, (flags & ~FS_O_EXCL) | FS_O_WRITE, &v->d);
        return 1;
    }

    /* Creating or first-time modifying (or recreating a deleted file) */
    FsStat ost;

    int orig_exists = (fs_stat(full + 2, &ost) == FS_OK);
    if (orig_exists && (ost.attr & FS_ATTR_DIR)) {
        *err_out = FS_EISDIR;
        return 1;
    }

    int visible_exists = orig_exists && !(e && e->kind == TX_OP_DELETE);
    if (!visible_exists && !(flags & FS_O_CREATE)) {
        *err_out = FS_ENOENT;
        return 1;
    }

    if (visible_exists && (flags & FS_O_EXCL)) {
        *err_out = FS_EEXIST;
        return 1;
    }

    if (!tx_ensure_stage_dir(tx)) {
        *err_out = FS_EIO;
        return 1;
    }

    /* M22: copy-on-write into a private stage path BEFORE publishing the TxEntry
       so concurrent threads never observe a half-copied file. */
    char tmp_stage[VFS_PATH];
    ksnprintf(tmp_stage, sizeof tmp_stage, "%s\\f%u.bin", tx->stage_dir, tx->next_seq++);

    if (visible_exists && !(flags & FS_O_TRUNC)) {
        int ce = tx_copy_raw(full, tmp_stage);
        if (ce != FS_OK) {
            fs_remove(tmp_stage + 2);
            *err_out = ce;
            return 1;
        }
    }

    int op_err = fs_open(tmp_stage + 2, (flags & ~FS_O_EXCL) | FS_O_CREATE | FS_O_WRITE, &v->d);
    if (op_err != FS_OK) {
        fs_remove(tmp_stage + 2);
        *err_out = op_err;
        return 1;
    }

    /* Re-lookup in case another thread staged it while we blocked copying */
    e = tx_find_entry(tx, full);
    if (!e) {
        e = tx_alloc_entry(tx, full);
        if (!e) {
            fs_close(v->d);
            v->d = NULL;
            fs_remove(tmp_stage + 2);
            *err_out = FS_ENOMEM;
            return 1;
        }
    } else if (e->stage[0]) {
        fs_remove(e->stage + 2);
    }

    kstrlcpy(e->stage, tmp_stage, sizeof e->stage);
    e->kind = orig_exists ? TX_OP_MODIFY : TX_OP_CREATE;
    e->orig_size = orig_exists ? ost.size : 0;
    *err_out = FS_OK;
    return 1;
}

int tx_intercept_mkdir(u32 tx_id, const char *full, int *err_out)
{
    if (!tx_id || !full || full[0] != 'C') {
        return 0;
    }

    if (tx_is_internal_path(full)) {
        *err_out = VFS_EROFS;
        return 1;
    }

    TxBox *tx = tx_find(tx_id);
    if (!tx) {
        *err_out = VFS_EROFS;
        return 1;
    }

    TxEntry *e = tx_find_entry(tx, full);
    if (e && e->kind != TX_OP_DELETE) {
        *err_out = FS_EEXIST;
        return 1;
    }

    FsStat st;

    if (!e && fs_mounted() && fs_stat(full + 2, &st) == FS_OK) {
        *err_out = FS_EEXIST;
        return 1;
    }

    if (!e) {
        e = tx_alloc_entry(tx, full);
    }

    if (!e) {
        *err_out = FS_ENOMEM;
        return 1;
    }

    e->kind = TX_OP_MKDIR;
    e->stage[0] = 0;
    *err_out = FS_OK;
    return 1;
}

int tx_intercept_remove(u32 tx_id, const char *full, int dir, int *err_out)
{
    if (!tx_id || !full || full[0] != 'C') {
        return 0;
    }

    if (tx_is_internal_path(full)) {
        *err_out = VFS_EROFS;
        return 1;
    }

    TxBox *tx = tx_find(tx_id);
    if (!tx) {
        *err_out = VFS_EROFS;
        return 1;
    }

    FsStat st;
    int exists = 0;

    TxEntry *e = tx_find_entry(tx, full);
    if (e) {
        if (e->kind == TX_OP_DELETE) {
            *err_out = FS_ENOENT;
            return 1;
        }

        int is_d = (e->kind == TX_OP_MKDIR);
        if (is_d != !!dir) {
            *err_out = dir ? FS_ENOTDIR : FS_EISDIR;
            return 1;
        }

        if (e->stage[0]) {
            fs_remove(e->stage + 2);
        }

        if (e->kind == TX_OP_CREATE || e->kind == TX_OP_MKDIR) {
            e->used = 0;
        } else {
            e->kind = TX_OP_DELETE;
            e->stage[0] = 0;
        }

        *err_out = FS_OK;
        return 1;
    }

    if (fs_mounted() && fs_stat(full + 2, &st) == FS_OK) {
        exists = 1;
    }

    if (!exists) {
        *err_out = FS_ENOENT;
        return 1;
    }

    if (!!(st.attr & FS_ATTR_DIR) != !!dir) {
        *err_out = dir ? FS_ENOTDIR : FS_EISDIR;
        return 1;
    }

    e = tx_alloc_entry(tx, full);
    if (!e) {
        *err_out = FS_ENOMEM;
        return 1;
    }

    e->kind = TX_OP_DELETE;
    e->orig_size = st.size;
    e->stage[0] = 0;
    *err_out = FS_OK;
    return 1;
}

int tx_intercept_rename(u32 tx_id, const char *from, const char *to, int *err_out)
{
    if (!tx_id || !from || !to || from[0] != 'C' || to[0] != 'C') {
        return 0;
    }

    if (tx_is_internal_path(from) || tx_is_internal_path(to)) {
        *err_out = VFS_EROFS;
        return 1;
    }

    /* H8: case-only rename of the same path is a no-op (never record MODIFY+DELETE). */
    if (vfs_same_path(from, to)) {
        *err_out = FS_OK;
        return 1;
    }

    TxBox *tx = tx_find(tx_id);
    if (!tx || !fs_mounted()) {
        *err_out = VFS_EROFS;
        return 1;
    }

    if (!tx_ensure_stage_dir(tx)) {
        *err_out = FS_EIO;
        return 1;
    }

    TxEntry *ef = tx_find_entry(tx, from);
    TxEntry *et = tx_find_entry(tx, to);

    /* M19: verify we have room for up to 2 entries before mutating anything. */
    u32 need = (!ef ? 1u : 0u) + (!et ? 1u : 0u);
    if (tx_free_slots(tx) < need) {
        *err_out = FS_ENOMEM;
        return 1;
    }

    char src_stage[VFS_PATH];
    int from_was_real = 0;
    FsStat fst;

    if (ef) {
        if (ef->kind == TX_OP_DELETE) {
            *err_out = FS_ENOENT;
            return 1;
        }

        if (ef->kind == TX_OP_MKDIR) {
            *err_out = FS_EISDIR;
            return 1;
        }

        kstrlcpy(src_stage, ef->stage, sizeof src_stage);
        from_was_real = (ef->kind == TX_OP_MODIFY);
    } else {
        if (fs_stat(from + 2, &fst) != FS_OK) {
            *err_out = FS_ENOENT;
            return 1;
        }

        if (fst.attr & FS_ATTR_DIR) {
            *err_out = FS_EISDIR;
            return 1;
        }

        ksnprintf(src_stage, sizeof src_stage, "%s\\f%u.bin", tx->stage_dir, tx->next_seq++);

        int ce = tx_copy_raw(from, src_stage);
        if (ce != FS_OK) {
            fs_remove(src_stage + 2);
            *err_out = ce;
            return 1;
        }

        from_was_real = 1;
    }

    ef = tx_find_entry(tx, from);
    et = tx_find_entry(tx, to);
    FsStat tst;
    int to_orig = (fs_stat(to + 2, &tst) == FS_OK);

    if (!et) {
        et = tx_alloc_entry(tx, to);
        if (!et) {
            if (!ef) {
                fs_remove(src_stage + 2);
            }

            *err_out = FS_ENOMEM;
            return 1;
        }
    } else if (et->stage[0]) {
        fs_remove(et->stage + 2);
    }

    kstrlcpy(et->stage, src_stage, sizeof et->stage);
    et->kind = to_orig ? TX_OP_MODIFY : TX_OP_CREATE;
    et->orig_size = to_orig ? tst.size : 0;

    if (ef) {
        ef->stage[0] = 0;

        if (from_was_real) {
            ef->kind = TX_OP_DELETE;
        } else {
            ef->used = 0;
        }
    } else if (from_was_real) {
        TxEntry *ed = tx_alloc_entry(tx, from);
        if (ed) {
            ed->kind = TX_OP_DELETE;
            ed->orig_size = fst.size;
        }
    }

    *err_out = FS_OK;
    return 1;
}

/* H6: pure staged CopyFile inside a transaction (never touches real C: files). */
int tx_intercept_copy(u32 tx_id, const char *from, const char *to, int excl, u64 *bytes)
{
    if (bytes) {
        *bytes = 0;
    }

    if (tx_is_internal_path(from) || tx_is_internal_path(to)) {
        return VFS_EROFS;
    }

    TxBox *tx = tx_find(tx_id);
    if (!tx || !fs_mounted()) {
        return VFS_EROFS;
    }

    FsStat dst_st;

    int de = stat_full(to, &dst_st);
    if (de == FS_OK) {
        if (dst_st.attr & FS_ATTR_DIR) {
            return FS_EISDIR;
        }

        if (excl) {
            return FS_EEXIST;
        }
    } else if (de != FS_ENOENT) {
        return de;
    }

    VFile s, d;

    int e = open_full(from, 0, 0, &s);
    if (e != FS_OK) {
        return e;
    }

    e = open_full(to, FS_O_CREATE | FS_O_TRUNC | FS_O_WRITE, 1, &d);
    if (e != FS_OK) {
        vclose(&s);
        return e;
    }

    u64 pages = 8, off = 0;

    void *kb = io_buf(&pages);
    if (!kb) {
        vclose(&s);
        vclose(&d);
        return FS_ENOMEM;
    }

    i64 r = 0;
    while ((r = vread(&s, off, kb, pages * PAGE_SIZE)) > 0) {
        i64 w = fs_write(d.d, off, kb, (u64)r);
        if (w != r) {
            e = w < 0 ? (int)w : FS_ENOSPC;
            break;
        }

        off += (u64)r;
    }

    if (e == FS_OK && r < 0) {
        e = (int)r;
    }

    pages_free(kb, pages);
    vclose(&s);
    vclose(&d);

    if (bytes && e == FS_OK) {
        *bytes = off;
    }

    return e;
}

/* M17: hide deleted or overwritten real entries during sandboxed readdir. */
int tx_readdir_hidden(u32 tx_id, const char *dir, const char *name)
{
    TxBox *tx = tx_find(tx_id);
    if (!tx || !dir || !name) {
        return 0;
    }

    char child[VFS_PATH];

    if (!join(dir, name, child)) {
        return 0;
    }

    if (tx_is_internal_path(child)) {
        return 1;
    }

    TxEntry *e = tx_find_entry(tx, child);
    return e && e->kind == TX_OP_DELETE;
}

/* M17: emit staged newly-created files and directories belonging to `dir`. */
int tx_readdir_next(u32 tx_id, const char *dir, u64 *idx, FsStat *st)
{
    TxBox *tx = tx_find(tx_id);
    if (!tx || !dir || !idx || !st) {
        return 0;
    }

    for (u64 i = *idx; i < tx->nentries; i++) {
        const TxEntry *e = tx_ent(tx, (u32)i);
        if (!e->used || (e->kind != TX_OP_CREATE && e->kind != TX_OP_MKDIR)) {
            continue;
        }

        char pdir[VFS_PATH];
        const char *base = split(e->orig, pdir);

        if (!vfs_same_path(pdir, dir)) {
            continue;
        }

        memset(st, 0, sizeof *st);

        if (e->kind == TX_OP_MKDIR) {
            st->attr = FS_ATTR_DIR;
        } else {
            FsStat sst;

            if (e->stage[0] && fs_stat(e->stage + 2, &sst) == FS_OK) {
                *st = sst;
            }
        }

        kstrlcpy(st->name, base, sizeof st->name);
        *idx = i + 1;
        return 1;
    }
    return 0;
}

/* ------------------------------------------- Commit / Discard / Diff */

static void tx_cleanup_staging(TxBox *tx)
{
    for (u32 i = 0; i < tx->nentries; i++) {
        if (tx_ent(tx, i)->used && tx_ent(tx, i)->stage[0]) {
            fs_remove(tx_ent(tx, i)->stage + 2);
            tx_ent(tx, i)->stage[0] = 0;
        }
    }

    if (tx->stage_dir[0]) {
        fs_remove(tx->stage_dir + 2);
    }
}

/* The change is on C: now: forget it, so that a second commit does only what is left. */
static void tx_entry_applied(TxBox *tx, TxEntry *e)
{
    if (e->stage[0]) {
        fs_remove(e->stage + 2);
    }

    e->stage[0] = 0;
    e->used = 0;
    tx->applied++;
}

/* H7: safe copy-to-temp + backup/swap commit so a disk-full or I/O error
   never truncates/destroys the original file on C:. */
static int tx_commit_file_safe(const char *stage_full, const char *orig_full)
{
    char dir[VFS_PATH], tmp[VFS_PATH], bak[VFS_PATH], tname[32], bname[32];
    split(orig_full, dir);
    static u32 s_cseq;
    u32 seq = ++s_cseq;
    ksnprintf(tname, sizeof tname, ".ptx%04x", seq & 0xFFFFu);
    ksnprintf(bname, sizeof bname, ".pbx%04x", seq & 0xFFFFu);

    if (!join(dir, tname, tmp) || !join(dir, bname, bak)) {
        return tx_copy_raw(stage_full, orig_full);
    }

    int e = tx_copy_raw(stage_full, tmp);
    if (e != FS_OK) {
        fs_remove(tmp + 2);
        return e;
    }

    FsStat st;
    int had_orig = (fs_stat(orig_full + 2, &st) == FS_OK);
    int moved_bak = 0;

    if (had_orig) {
        e = fs_rename(orig_full + 2, bak + 2);
        if (e != FS_OK) {
            fs_remove(tmp + 2);
            return e;
        }

        moved_bak = 1;
    }

    e = fs_rename(tmp + 2, orig_full + 2);
    if (e == FS_OK) {
        if (moved_bak) {
            fs_remove(bak + 2);
        }

        return FS_OK;
    }

    if (moved_bak) {
        fs_rename(bak + 2, orig_full + 2);
    }

    fs_remove(tmp + 2);
    return e;
}

int tx_commit(u32 id)
{
    TxBox *tx = tx_find(id);
    if (!tx) {
        kprintf("tx: unknown transaction #%u\n", id);
        return 0;
    }

    if (tx->state != TX_READY) {
        kprintf("tx #%u: cannot commit (state=%u, live_procs=%u)\n", id, (u32)tx->state,
                tx->live_procs);
        return 0;
    }

    /* Security invariant: re-verify NO entry targets a protected system path. */
    for (u32 i = 0; i < tx->nentries; i++) {
        TxEntry *e = tx_ent(tx, i);
        if (!e->used) {
            continue;
        }

        if (vfs_is_sys_protected(e->orig) || tx_is_internal_path(e->orig)) {
            kprintf("tx #%u: REFUSED commit touching protected path %s\n", id, e->orig);
            return 0;
        }
    }
    /* M21: lock state against concurrent commit/discard/recycle while blocking on disk I/O. */
    tx->state = TX_COMMITTING;

    int applied = 0, failed = 0, apps_cfg = 0;
    for (u32 i = 0; i < tx->nentries; i++) {
        TxEntry *e = tx_ent(tx, i);
        if (!e->used || e->kind != TX_OP_MKDIR) {
            continue;
        }

        tx_ensure_parent_dirs_raw(e->orig);
        FsStat st;

        if (fs_stat(e->orig + 2, &st) != FS_OK) {
            if (fs_mkdir(e->orig + 2) != FS_OK) {
                failed++;
                continue;
            }

            applied++;
        }

        tx_entry_applied(tx, e);
    }
    for (u32 i = 0; i < tx->nentries; i++) {
        TxEntry *e = tx_ent(tx, i);
        if (!e->used || (e->kind != TX_OP_CREATE && e->kind != TX_OP_MODIFY)) {
            continue;
        }

        tx_ensure_parent_dirs_raw(e->orig);

        if (tx_commit_file_safe(e->stage, e->orig) == FS_OK) {
            applied++;
            file32_dir_watch_notify_ex(
                e->orig, e->kind == TX_OP_CREATE ? FILE_ACTION_ADDED : FILE_ACTION_MODIFIED, 0);

            if (vfs_same_path(e->orig, "C:\\Home\\.petra\\apps.cfg")) {
                apps_cfg = 1;
            }

            tx_entry_applied(tx, e);
        } else {
            kprintf("tx #%u: failed to commit %s (original preserved)\n", id, e->orig);
            failed++;
        }
    }
    for (u32 i = 0; i < tx->nentries; i++) {
        TxEntry *e = tx_ent(tx, i);
        if (!e->used || e->kind != TX_OP_DELETE) {
            continue;
        }

        int re = fs_remove(e->orig + 2);
        if (re == FS_OK || re == FS_ENOENT) {
            applied++;
            file32_dir_watch_notify_ex(e->orig, FILE_ACTION_REMOVED, 0);
            tx_entry_applied(tx, e);
        } else {
            failed++;
        }
    }

    if (apps_cfg) {
        desktop_reload_apps_cfg();
    }

    if (failed > 0) {
        /* H7: keep staging intact on partial failure so user data is never lost. */
        tx->state = TX_READY;
        desktop_tx_changed();
        kprintf("tx #%u: %d change(s) could not be saved, %d are on C: now; 'tx commit %u' tries "
                "the rest again\n",
                id, failed, applied, id);
        return 0;
    }

    tx_cleanup_staging(tx);
    tx_free_entries(tx);
    tx->state = TX_COMMITTED;
    desktop_tx_changed();
    kprintf("tx #%u: committed %d change(s) to C:\n", id, applied);
    return 1;
}

int tx_discard(u32 id)
{
    TxBox *tx = tx_find(id);
    if (!tx) {
        kprintf("tx: unknown transaction #%u\n", id);
        return 0;
    }

    if (tx->state != TX_READY) {
        kprintf("tx #%u: cannot discard (state=%u, live_procs=%u)\n", id, (u32)tx->state,
                tx->live_procs);
        return 0;
    }

    tx_cleanup_staging(tx);
    tx_free_entries(tx);
    tx->state = TX_DISCARDED;
    desktop_tx_changed();

    if (tx->applied) {
        kprintf("tx #%u: discarded the rest; %u change(s) of the earlier commit stay on C:\n", id,
                tx->applied);
    } else {
        kprintf("tx #%u: discarded all staged changes (C: untouched)\n", id);
    }

    return 1;
}

static void tx_count_changes(const TxBox *tx, int *nc, int *nm, int *nd)
{
    int c = 0, m = 0, d = 0;
    for (u32 i = 0; i < tx->nentries; i++) {
        if (!tx_ent(tx, i)->used) {
            continue;
        }

        if (tx_ent(tx, i)->kind == TX_OP_CREATE || tx_ent(tx, i)->kind == TX_OP_MKDIR) {
            c++;
        } else if (tx_ent(tx, i)->kind == TX_OP_MODIFY) {
            m++;
        } else if (tx_ent(tx, i)->kind == TX_OP_DELETE) {
            d++;
        }
    }

    if (nc) {
        *nc = c;
    }

    if (nm) {
        *nm = m;
    }

    if (nd) {
        *nd = d;
    }
}

int tx_desktop_summary(TxDesktopItem *items, int max_items)
{
    int n = 0;
    for (int i = 0; i < MAX_TX && n < max_items; i++) {
        const TxBox *tx = &s_tx[i];
        if (tx->state != TX_RUNNING && tx->state != TX_READY) {
            continue;
        }

        TxDesktopItem *it = &items[n++];
        it->id = tx->id;
        it->running = (tx->state == TX_RUNNING);
        it->net_blocked = tx->net_blocked_cnt;
        tx_count_changes(tx, &it->created, &it->modified, &it->deleted);
        kstrlcpy(it->label, tx->label, sizeof it->label);
    }
    return n;
}

int tx_format_diff_text(u32 id, char *out, usize cap)
{
    const TxBox *tx = tx_find(id);
    if (!tx || !out || !cap) {
        return 0;
    }

    usize p = 0;
    p += (usize)ksnprintf(out + p, cap - p, "TX #%u (%s)  net_blocked=%u\n", tx->id, tx->label,
                          tx->net_blocked_cnt);
    int any = 0;
    u32 more = 0;
    for (u32 i = 0; i < tx->nentries; i++) {
        const TxEntry *e = tx_ent(tx, i);
        if (!e->used) {
            continue;
        }

        any = 1;

        if (p + VFS_PATH + 80 >= cap) {
            more++;
            continue;
        }

        FsStat st;
        u64 nsz = (e->stage[0] && fs_stat(e->stage + 2, &st) == FS_OK) ? st.size : 0;

        if (e->kind == TX_OP_CREATE) {
            p += (usize)ksnprintf(out + p, cap - p, "  + CREATE %s (%llu B)\n", e->orig, nsz);
        } else if (e->kind == TX_OP_MODIFY) {
            p += (usize)ksnprintf(out + p, cap - p, "  ~ MODIFY %s (%llu -> %llu B)\n", e->orig,
                                  e->orig_size, nsz);
        } else if (e->kind == TX_OP_DELETE) {
            p += (usize)ksnprintf(out + p, cap - p, "  - DELETE %s (%llu B)\n", e->orig,
                                  e->orig_size);
        } else if (e->kind == TX_OP_MKDIR) {
            p += (usize)ksnprintf(out + p, cap - p, "  + MKDIR  %s\n", e->orig);
        }
    }

    if (more) {
        p += (usize)ksnprintf(out + p, cap - p, "  ... and %u more\n", more);
    }

    if (!any && p + 32 < cap) {
        p += (usize)ksnprintf(out + p, cap - p, "  (no filesystem changes)\n");
    }

    return (int)p;
}

/* ------------------------------------------- Shell command: tx */

static u32 parse_u32_dec(const char *s)
{
    u32 v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (u32)(*s - '0');
        s++;
    }
    return v;
}

static TxBox *tx_alloc_box(const char *label, u8 net_policy, u32 allow_ip, u16 allow_port)
{
    int slot = -1;
    for (int i = 0; i < MAX_TX; i++) {
        if (s_tx[i].state == TX_FREE) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        /* Recycle oldest committed/discarded slot */
        u32 best_id = ~0u;
        for (int i = 0; i < MAX_TX; i++) {
            if ((s_tx[i].state == TX_COMMITTED || s_tx[i].state == TX_DISCARDED) &&
                s_tx[i].id < best_id) {
                best_id = s_tx[i].id;
                slot = i;
            }
        }
    }

    if (slot < 0) {
        return NULL;
    }

    TxBox *tx = &s_tx[slot];
    tx_free_entries(tx);
    memset(tx, 0, sizeof *tx);
    tx->id = s_tx_next_id++;
    tx->state = TX_RUNNING;
    tx->net_policy = net_policy;
    tx->allow_ip = allow_ip;
    tx->allow_port = allow_port;
    kstrlcpy(tx->label, label, sizeof tx->label);
    ksnprintf(tx->stage_dir, sizeof tx->stage_dir, "C:\\Temp\\.tx\\tx%u", tx->id);
    return tx;
}

void tx_cmd(const char *arg)
{
    while (arg && (*arg == ' ' || *arg == '\t')) {
        arg++;
    }

    if (!arg || !*arg || kstricmp(arg, "list") == 0) {
        static const char *const st_names[6] = {"free",      "running",   "ready",
                                                "committed", "discarded", "committing"};
        int any = 0;
        for (int i = 0; i < MAX_TX; i++) {
            const TxBox *tx = &s_tx[i];
            if (tx->state == TX_FREE) {
                continue;
            }

            if (!any) {
                kprintf("  ID  STATE      CHANGES          NET_BLK  LABEL\n");
            }

            int nc, nm, nd;
            tx_count_changes(tx, &nc, &nm, &nd);
            kprintf("  %-3u %-10s +%d ~%d -%d        %-8u %s\n", tx->id, st_names[tx->state], nc,
                    nm, nd, tx->net_blocked_cnt, tx->label);
            any = 1;
        }

        if (!any) {
            kprintf("tx: no transactions (usage: tx run [--net=none|all|allow:ip:port] <cmd>)\n");
        }

        return;
    }

    if (kstrnicmp(arg, "diff", 4) == 0 && (arg[4] == ' ' || arg[4] == '\t')) {
        const char *p = arg + 5;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        u32 id = parse_u32_dec(p);
        char buf[2048];

        if (!tx_format_diff_text(id, buf, sizeof buf)) {
            kprintf("tx: unknown transaction #%u\n", id);
            return;
        }

        kprintf("%s", buf);
        return;
    }

    if (kstrnicmp(arg, "commit", 6) == 0 && (arg[6] == ' ' || arg[6] == '\t')) {
        const char *p = arg + 7;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        tx_commit(parse_u32_dec(p));
        return;
    }

    if (kstrnicmp(arg, "discard", 7) == 0 && (arg[7] == ' ' || arg[7] == '\t')) {
        const char *p = arg + 8;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        tx_discard(parse_u32_dec(p));
        return;
    }

    if (kstrnicmp(arg, "run", 3) == 0 && (arg[3] == ' ' || arg[3] == '\t')) {
        if (!privacy_tx_enabled()) {
            kprintf("tx: transactional sandboxes are disabled (enable in Settings -> Security or "
                    "'privacy sandbox on')\n");
            return;
        }

        const char *p = arg + 4;
        u8 net_pol = TX_NET_NONE;
        u32 allow_ip = 0;
        u16 allow_port = 0;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        while (kstrnicmp(p, "--net=", 6) == 0) {
            p += 6;
            const char *end = p;
            while (*end && *end != ' ' && *end != '\t') {
                end++;
            }
            char opt[64];

            usize olen = (usize)(end - p);
            if (olen >= sizeof opt) {
                olen = sizeof opt - 1;
            }

            memcpy(opt, p, olen);
            opt[olen] = 0;

            if (!kstricmp(opt, "all")) {
                net_pol = TX_NET_ALL;
            } else if (!kstricmp(opt, "none")) {
                net_pol = TX_NET_NONE;
            } else if (kstrnicmp(opt, "allow:", 6) == 0) {
                const char *ips = opt + 6;
                const char *ep = NULL;

                allow_ip = net_parse_ip(ips, &ep);
                if (!allow_ip) {
                    kprintf("tx run: invalid allowlist IP '%s'\n", opt);
                    return;
                }

                if (ep && *ep == ':') {
                    u32 prt = parse_u32_dec(ep + 1);
                    if (prt == 0 || prt > 65535u) {
                        kprintf("tx run: invalid allowlist port in '%s'\n", opt);
                        return;
                    }

                    allow_port = (u16)prt;
                }

                net_pol = TX_NET_ALLOWLIST;
            }

            p = end;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
        }

        if (!*p) {
            kprintf("usage: tx run [--net=none|all|allow:ip:port] <program> [args...]\n");
            return;
        }

        char prog[260], resolved[VFS_PATH];
        usize n = 0;

        if (p[0] == '"') {
            usize qi = 1;
            while (p[qi] && p[qi] != '"' && n < sizeof prog - 1) {
                prog[n++] = p[qi++];
            }
        } else {
            while (p[n] && p[n] != ' ' && p[n] != '\t' && n < sizeof prog - 1) {
                prog[n] = p[n];
                n++;
            }
        }

        prog[n] = 0;

        if (!vfs_find_program(prog, resolved)) {
            kprintf("tx run: %s: file not found\n", prog);
            return;
        }

        TxBox *tx = tx_alloc_box(prog, net_pol, allow_ip, allow_port);
        if (!tx) {
            kprintf("tx run: too many active transactions (commit or discard one first)\n");
            return;
        }

        ProcSpawnOpts opts;
        memset(&opts, 0, sizeof opts);
        opts.tx_id = tx->id;
        kprintf("tx #%u: starting '%s' (net=%s)\n", tx->id, p,
                net_pol == TX_NET_ALL         ? "all"
                : net_pol == TX_NET_ALLOWLIST ? "allowlist"
                                              : "none");

        Process *proc = proc_spawn_ex(resolved, p, &opts);
        if (!proc) {
            tx->state = TX_DISCARDED;
            desktop_tx_changed();
            return;
        }

        input_set_fg(proc);
        u32 code = proc_wait(proc);
        input_set_fg(NULL);
        /* Wait briefly if any child process is still exiting inside the transaction (M24: honor
         * Ctrl+C/hangup). */
        while (tx->live_procs > 0 && tx->state == TX_RUNNING) {
            if (input_interrupted() || input_hung_up(con_current_id())) {
                break;
            }

            sched_sleep(tx, HZ / 10);
        }

        if (tx->state == TX_RUNNING) {
            /* A child still runs: it could go on writing after the changes were looked at, so the
               transaction gets ready (tx_proc_exit) only when the last process is gone. */
            kprintf("\n[tx #%u: %u process(es) still running; review it when they have ended]\n",
                    tx->id, tx->live_procs);
            return;
        }

        int nc, nm, nd;
        tx_count_changes(tx, &nc, &nm, &nd);
        kprintf("\n[tx #%u finished (exit %u): +%d created, ~%d modified, -%d deleted, %u net "
                "blocked]\n",
                tx->id, code, nc, nm, nd, tx->net_blocked_cnt);
        kprintf("[tx #%u: run 'tx diff %u', 'tx commit %u', or 'tx discard %u']\n", tx->id, tx->id,
                tx->id, tx->id);
        return;
    }

    kprintf("usage: tx <run [--net=none|all|allow:ip:port] cmd | list | diff id | commit id | "
            "discard id>\n");
}

static u64 tx_start_sandboxed(u64 ucmd)
{
    if (!privacy_tx_enabled()) {
        return fail(ERROR_SERVICE_DISABLED);
    }

    if (!g_proc || g_proc->tx_id) {
        return fail(ERROR_ACCESS_DENIED); /* a child is in the sandbox already */
    }

    char cmd[512], prog[260], resolved[VFS_PATH];

    if (w32_ucopy(ucmd, 0, cmd, sizeof cmd) <= 0) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    const char *p = cmd;
    char stop = ' ';

    if (*p == '"') {
        p++;
        stop = '"';
    }

    usize n = 0;
    while (p[n] && p[n] != stop && n < sizeof prog - 1) {
        prog[n] = p[n];
        n++;
    }
    prog[n] = 0;

    if (!vfs_find_program(prog, resolved)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    char dir[VFS_PATH];

    TxBox *tx = tx_alloc_box(split(resolved, dir), TX_NET_NONE, 0, 0);
    if (!tx) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    tx->auto_close = 1;
    u32 id = tx->id;
    ProcSpawnOpts opts;
    memset(&opts, 0, sizeof opts);
    opts.tx_id = id;

    Process *proc = proc_spawn_ex(resolved, cmd, &opts);
    if (!proc) {
        tx->state = TX_DISCARDED;
        desktop_tx_changed();
        return fail(ERROR_INVALID_PARAMETER);
    }

    proc_detach(proc);
    w32_set_err(0);
    return id;
}

/* PetraTxOp(u32 op, u32 tx_id, char *buf, u32 cap):
   Introspection for ring-3 UI/CLI (op 0 = list, op 1 = diff text), and op 2 = start the command
   line in buf in a new sandbox without network; returns its id. That only takes rights away.
   Commit and discard remain kernel-only (shell / taskbar popup) so a sandboxed
   or untrusted ring-3 process can never commit its own sandbox. */
u64 PetraTxOp(u64 *a)
{
    u32 op = (u32)a[0], id = (u32)a[1], cap = (u32)a[3];

    u64 ubuf = a[2];
    if (!ubuf || cap < 2) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (cap > 16384u) {
        cap = 16384u;
    }

    if (op == 2u) {
        return tx_start_sandboxed(ubuf);
    }

    if (!w32_uok(ubuf, cap, 1)) {
        return fail(ERROR_NOACCESS);
    }

    char *kbuf = pages_alloc(((usize)cap + PAGE_SIZE - 1) / PAGE_SIZE, 0);
    if (!kbuf) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    usize n = 0;

    if (op == 0u) {
        n += (usize)ksnprintf(kbuf + n, cap - n, "[");
        int cnt = 0;
        for (int i = 0; i < MAX_TX; i++) {
            const TxBox *tx = &s_tx[i];
            if (tx->state == TX_FREE) {
                continue;
            }

            int nc, nm, nd;
            tx_count_changes(tx, &nc, &nm, &nd);
            char elbl[96];
            usize eo = 0;
            for (const char *lp = tx->label; *lp && eo + 2 < sizeof elbl; lp++) {
                if (*lp == '"' || *lp == '\\') {
                    elbl[eo++] = '\\';
                }

                elbl[eo++] = (u8)*lp >= 0x20 ? *lp : ' ';
            }
            elbl[eo] = 0;
            n += (usize)ksnprintf(kbuf + n, cap - n,
                                  "%s{\"id\":%u,\"state\":%u,\"label\":\"%s\",\"created\":%d,"
                                  "\"modified\":%d,\"deleted\":%d,\"net_blocked\":%u}",
                                  cnt++ ? "," : "", tx->id, (u32)tx->state, elbl, nc, nm, nd,
                                  tx->net_blocked_cnt);
        }
        n += (usize)ksnprintf(kbuf + n, cap - n, "]");
    } else if (op == 1u) {
        n = (usize)tx_format_diff_text(id, kbuf, cap);
    } else {
        pages_free(kbuf, ((usize)cap + PAGE_SIZE - 1) / PAGE_SIZE);
        return fail(ERROR_ACCESS_DENIED);
    }

    usize copy = n < (usize)cap - 1 ? n : (usize)cap - 1;
    memcpy((void *)ubuf, kbuf, copy);
    ((char *)ubuf)[copy] = 0;
    pages_free(kbuf, ((usize)cap + PAGE_SIZE - 1) / PAGE_SIZE);
    w32_set_err(0);
    return copy;
}
