/* file32_mapping.c -- kernel32.dll: file mappings.
 *
 * Known gaps:
 *   - Coherent cross-process file-backed shared memory (ShmObj) caps each
 *     mapping at MAX_FSHM_BYTES (16 MB); larger writable file views use private
 *     pages that are written back on FlushViewOfFile, UnmapViewOfFile, and
 *     process exit.
 *   - Named file mappings (lpName) are not shared by name across processes.
 */
#include "file32_int.h"

#define ERROR_WRITE_FAULT      29
#define ERROR_READ_FAULT       30
#define ERROR_FILE_INVALID     1006
#define ERROR_MAPPED_ALIGNMENT 1132
#define MAX_SHMS               8192
#define MAX_PROC_SHMS          4096
#define MAX_SHM_BYTES          (64ull << 20)
#define MAX_FSHM_BYTES         (16ull << 20)

typedef struct ShmObj {
    u8 used;
    u32 refs;
    u32 owner_pid;
    u64 phys;
    void *va;
    u64 npages;
    u64 fkey;   /* 0 = anonymous pagefile shm; >0 = exFAT Entry.key */
    u64 foff;   /* file byte offset (64 KB aligned) */
    u64 fbytes; /* active file-backed byte length */
} ShmObj;

static ShmObj s_shms[MAX_SHMS];
static int s_shm_hi;      /* 1 + highest used slot in s_shms */
static u32 s_fshm_active; /* count of live file-backed ShmObj entries */

static int shm_alloc_slot(void)
{
    u32 pid = g_proc ? g_proc->pid : 0;
    int slot = -1;
    u32 proc_used = 0;
    for (int i = 0; i < s_shm_hi; i++) {
        if (!s_shms[i].used) {
            if (slot < 0) {
                slot = i;
            }
        } else if (pid && s_shms[i].owner_pid == pid) {
            proc_used++;
        }
    }

    if (slot < 0 && s_shm_hi < MAX_SHMS) {
        slot = s_shm_hi;
    }

    if (proc_used >= MAX_PROC_SHMS) {
        static u64 s_last_proc_log;

        u64 now = time_us();
        if (now - s_last_proc_log >= 5000000ull) {
            s_last_proc_log = now;
            kprintf("file32: process %s (pid %u) reached per-process shm cap (%u)\n",
                    g_proc ? g_proc->name : "?", pid, MAX_PROC_SHMS);
        }

        return -1;
    }

    if (slot < 0) {
        static u64 s_last_glob_log;

        u64 now = time_us();
        if (now - s_last_glob_log >= 5000000ull) {
            s_last_glob_log = now;
            kprintf("file32: global ShmObj table full (%u)\n", MAX_SHMS);
        }

        return -1;
    }

    return slot;
}

static int shm_create(u64 size)
{
    if (!size || size > MAX_SHM_BYTES) {
        return -1;
    }

    u64 np = (size + PAGE_SIZE - 1) / PAGE_SIZE;

    int slot = shm_alloc_slot();
    if (slot < 0) {
        return -1;
    }

    u64 phys = 0;

    void *va = dma_alloc(np, 1, DMA_HIGH | DMA_ZERO, &phys);
    if (!va) {
        return -1;
    }

    memset(&s_shms[slot], 0, sizeof s_shms[slot]);
    s_shms[slot].used = 1;
    s_shms[slot].refs = 1;
    s_shms[slot].owner_pid = g_proc ? g_proc->pid : 0;
    s_shms[slot].phys = phys;
    s_shms[slot].va = va;
    s_shms[slot].npages = np;

    if (slot + 1 > s_shm_hi) {
        s_shm_hi = slot + 1;
    }

    return slot;
}

/* Look up or allocate a coherent file-backed ShmObj for exFAT file (fkey, off, len).
   Records the slot in v->shm BEFORE blocking in fs_read so killing the thread
   mid-read still releases the ShmObj cleanly in file32_proc_exit (no leak).
   When create_if_missing == 0, only attaches to an existing active backing. */
static int fshm_acquire(View *v, OFile *f, u64 fkey, u64 off, u64 len, int create_if_missing,
                        u32 *err_out)
{
    if (err_out) {
        *err_out = 0;
    }

    if (!fkey || !len || len > MAX_FSHM_BYTES) {
        return -1;
    }

    for (int i = 0; i < s_shm_hi; i++) {
        ShmObj *o = &s_shms[i];
        if (!o->used || o->fkey != fkey) {
            continue;
        }

        if (o->foff == off && o->npages * PAGE_SIZE >= len) {
            o->refs++;
            v->shm = i;

            if (len > o->fbytes) {
                /* Read strictly beyond o->fbytes into trailing allocated pages. */
                u64 old_fb = o->fbytes;
                u64 extra = len - old_fb;

                i64 r = fs_read(f->v.d, off + old_fb, (u8 *)o->va + old_fb, extra);
                if (r < 0) {
                    v->shm = -1;
                    shm_drop(i);

                    if (err_out) {
                        *err_out = ERROR_READ_FAULT;
                    }

                    return -1;
                }

                if ((u64)r < extra) {
                    memset((u8 *)o->va + old_fb + (usize)r, 0, (usize)(extra - (u64)r));
                }

                if (len > o->fbytes) {
                    o->fbytes = len;
                }
            }

            return i;
        }
    }

    if (!create_if_missing) {
        return -1;
    }

    u64 np = (len + PAGE_SIZE - 1) / PAGE_SIZE;

    int slot = shm_alloc_slot();
    if (slot < 0) {
        return -1;
    }

    u64 phys = 0;

    void *va = dma_alloc(np, 1, DMA_HIGH | DMA_ZERO, &phys);
    if (!va) {
        return -1;
    }

    /* Reserve slot and bind to v->shm BEFORE blocking fs_read (fkey stays 0 until ready). */
    memset(&s_shms[slot], 0, sizeof s_shms[slot]);
    s_shms[slot].used = 1;
    s_shms[slot].refs = 1;
    s_shms[slot].owner_pid = g_proc ? g_proc->pid : 0;
    s_shms[slot].phys = phys;
    s_shms[slot].va = va;
    s_shms[slot].npages = np;

    if (slot + 1 > s_shm_hi) {
        s_shm_hi = slot + 1;
    }

    v->shm = slot;

    i64 r = fs_read(f->v.d, off, va, len);
    if (r < 0) {
        v->shm = -1;
        shm_drop(slot);

        if (err_out) {
            *err_out = ERROR_READ_FAULT;
        }

        return -1;
    }

    if ((u64)r < len) {
        memset((u8 *)va + (usize)r, 0, (usize)(len - (u64)r));
    }

    /* Re-check if another thread published a matching backing while we blocked in fs_read. */
    for (int i = 0; i < s_shm_hi; i++) {
        if (i == slot) {
            continue;
        }

        ShmObj *o = &s_shms[i];
        if (o->used && o->fkey == fkey && o->foff == off && o->npages * PAGE_SIZE >= len) {
            o->refs++;

            if (len > o->fbytes) {
                /* Copy freshly read tail beyond o->fbytes without clobbering live [0..o->fbytes).
                 */
                memcpy((u8 *)o->va + (usize)o->fbytes, (const u8 *)va + (usize)o->fbytes,
                       (usize)(len - o->fbytes));
                o->fbytes = len;
            }

            v->shm = i;
            shm_drop(slot);
            return i;
        }
    }
    s_shms[slot].fkey = fkey;
    s_shms[slot].foff = off;
    s_shms[slot].fbytes = len;
    s_fshm_active++;
    return slot;
}

void shm_transfer_owner(int idx, u32 from_pid, u32 to_pid)
{
    if (idx < 0 || idx >= MAX_SHMS || !s_shms[idx].used) {
        return;
    }

    if (s_shms[idx].owner_pid != from_pid || s_shms[idx].refs != 1u || !to_pid) {
        return;
    }

    u32 dst_used = 0;
    for (int i = 0; i < s_shm_hi; i++) {
        if (s_shms[i].used && s_shms[i].owner_pid == to_pid) {
            dst_used++;
        }
    }

    if (dst_used >= MAX_PROC_SHMS) {
        return;
    }

    s_shms[idx].owner_pid = to_pid;
}

void shm_addref(int idx)
{
    if (idx >= 0 && idx < MAX_SHMS && s_shms[idx].used) {
        s_shms[idx].refs++;
    }
}

void shm_drop(int idx)
{
    if (idx < 0 || idx >= MAX_SHMS || !s_shms[idx].used) {
        return;
    }

    if (--s_shms[idx].refs == 0) {
        if (s_shms[idx].fkey && s_fshm_active) {
            s_fshm_active--;
        }

        dma_free(s_shms[idx].va, s_shms[idx].npages);
        memset(&s_shms[idx], 0, sizeof s_shms[idx]);
        while (s_shm_hi > 0 && !s_shms[s_shm_hi - 1].used) {
            s_shm_hi--;
        }
    }
}

void file32_fshm_sync_read(u64 fkey, u64 pos, void *kbuf, u64 len)
{
    if (!s_fshm_active || !fkey || !len) {
        return;
    }

    u64 end = pos + len;
    for (int i = 0; i < s_shm_hi; i++) {
        const ShmObj *o = &s_shms[i];
        if (!o->used || o->fkey != fkey) {
            continue;
        }

        u64 oend = o->foff + o->fbytes;
        if (oend <= pos || o->foff >= end) {
            continue;
        }

        u64 a = pos > o->foff ? pos : o->foff;
        u64 b = end < oend ? end : oend;
        disk_copy_out((u8 *)kbuf + (usize)(a - pos), (const u8 *)o->va + (usize)(a - o->foff),
                      b - a);
    }
}

void file32_fshm_sync_write(u64 fkey, u64 pos, const void *kbuf, u64 len)
{
    if (!s_fshm_active || !fkey || !len) {
        return;
    }

    u64 end = pos + len;
    for (int i = 0; i < s_shm_hi; i++) {
        ShmObj *o = &s_shms[i];
        if (!o->used || o->fkey != fkey) {
            continue;
        }

        u64 oend = o->foff + o->fbytes;
        if (oend <= pos || o->foff >= end) {
            continue;
        }

        u64 a = pos > o->foff ? pos : o->foff;
        u64 b = end < oend ? end : oend;
        memcpy((u8 *)o->va + (usize)(a - o->foff), (const u8 *)kbuf + (usize)(a - pos),
               (usize)(b - a));
    }
}

u32 g_live_file_views;

u64 file32_fshm_min_size(u64 fkey)
{
    if (!fkey) {
        return 0;
    }

    u64 max_end = 0;

    if (s_fshm_active) {
        for (int i = 0; i < s_shm_hi; i++) {
            const ShmObj *o = &s_shms[i];
            if (!o->used || o->fkey != fkey) {
                continue;
            }

            u64 oend = o->foff + o->fbytes;
            if (oend > max_end) {
                max_end = oend;
            }
        }
    }

    /* FS-9: skip the MAX_PROCS * MAX_VIEW scan when no file-backed view exists. */
    if (!g_live_file_views) {
        return max_end;
    }

    /* Also scan active file-backed Views across all processes (covers private >16 MB
       write-back views, lazy read-only views, and ShmObj fallback views). */
    for (int pi = 0; pi < MAX_PROCS; pi++) {
        Process *p = g_procs[pi];
        if (!p || !p->file_state) {
            continue;
        }

        FState *fs = (FState *)p->file_state;
        for (int vi = 0; vi < MAX_VIEW; vi++) {
            const View *v = &fs->views[vi];
            if (!v->base || v->file < 0 || v->file >= MAX_OPEN) {
                continue;
            }

            const OFile *of = &fs->files[v->file];
            if (!of->used || !of->v.d) {
                continue;
            }

            if (fs_key(of->v.d) != fkey) {
                continue;
            }

            u64 vend = v->off + v->size;
            if (vend > max_end) {
                max_end = vend;
            }
        }
    }
    return max_end;
}

/* Duplicate a file-mapping handle, honoring dwDesiredAccess and DUPLICATE_SAME_ACCESS /
   DUPLICATE_CLOSE_SOURCE. Returns: 1 = duplicated (*out_h set), -1 = error set, 0 = not a map. */
int file32_dup_map(u64 h, u32 access, u32 opts, u64 *out_h)
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;

    u64 mi = (h - H_MAP0) / 4;
    if (!s || h < H_MAP0 || (h & 3) || mi >= MAX_MAP || !s->maps[mi].used) {
        return 0;
    }

    Map *m = &s->maps[mi];
    u8 new_write, new_exec;

    if (opts & DUPLICATE_SAME_ACCESS) {
        new_write = m->write;
        new_exec = m->exec;
    } else {
        int want_write = (access & (FILE_MAP_WRITE | GENERIC_WRITE | GENERIC_ALL)) != 0;

        int want_exec = (access & (FILE_MAP_EXECUTE | GENERIC_EXECUTE)) != 0;
        if ((want_write && !m->write) || (want_exec && !m->exec)) {
            if (opts & DUPLICATE_CLOSE_SOURCE) {
                file32_close(h);
            }

            fail(ERROR_ACCESS_DENIED);
            return -1;
        }

        new_write = (u8)(want_write ? 1 : 0);
        new_exec = (u8)(want_exec ? 1 : 0);
    }

    int ni = -1;
    for (int i = 0; i < MAX_MAP; i++) {
        if (!s->maps[i].used) {
            ni = i;
            break;
        }
    }

    if (ni < 0) {
        if ((opts & DUPLICATE_CLOSE_SOURCE) && m->used == 1) {
            m->write = new_write;
            m->exec = new_exec;
            *out_h = h;
            return 1;
        }

        limit_full(g_proc, LIM_MAPS, MAX_MAP);
        fail(ERROR_TOO_MANY_OPEN_FILES);
        return -1;
    }

    limit_used(g_proc, LIM_MAPS, (u32)ni + 1, MAX_MAP);
    s->maps[ni] = *m;
    s->maps[ni].used = 1;
    s->maps[ni].write = new_write;
    s->maps[ni].exec = new_exec;

    if (m->file >= 0) {
        s->files[m->file].refs++;
    }

    if (m->shm >= 0 && m->shm < MAX_SHMS && s_shms[m->shm].used) {
        s_shms[m->shm].refs++;
    }

    if (opts & DUPLICATE_CLOSE_SOURCE) {
        file32_close(h);
    }

    *out_h = H_MAP0 + 4ull * (u64)ni;
    return 1;
}

/* ---------------------------------------------------- file mappings */

/* A view is a private copy of the file's bytes. A read-only or copy-on-write
   view of a file is read a page at a time on first use (vm_map_lazy, with
   read-ahead); its pages are never written back. A writable view of a file
   is read when it is mapped and written back when it is unmapped or
   flushed. A view without a file is zero-filled committed memory. */

/* CreateFileMapping(hFile, sa, protect, sizeHigh, sizeLow, name) */
static u64 create_mapping(u64 *a)
{
    FState *s = g_proc->file_state;
    u64 size = (a[3] << 32) | (u32)a[4];
    u32 prot = (u32)a[2] & 0xFF;
    OFile *f = NULL;
    int i;
    int is_write = (prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE);
    int is_exec = (prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE ||
                   prot == PAGE_EXECUTE_WRITECOPY);
    u8 inh = sa_inheritable(a[1]);

    if (prot != PAGE_READONLY && prot != PAGE_READWRITE && prot != PAGE_WRITECOPY &&
        prot != PAGE_EXECUTE_READ && prot != PAGE_EXECUTE_READWRITE &&
        prot != PAGE_EXECUTE_WRITECOPY) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!s) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    for (i = 0; i < MAX_MAP && s->maps[i].used; i++) {
    }

    if (i == MAX_MAP) {
        limit_full(g_proc, LIM_MAPS, MAX_MAP);
        return fail(ERROR_TOO_MANY_OPEN_FILES);
    }

    limit_used(g_proc, LIM_MAPS, (u32)i + 1, MAX_MAP);

    if (a[0] != INVALID_HANDLE_VAL) {
        if ((f = file_of(a[0])) == NULL) {
            return fail(ERROR_INVALID_HANDLE);
        }

        if (is_write && (!f->write || f->v.ram || f->v.ntfs || f->v.exro)) {
            return fail(ERROR_ACCESS_DENIED);
        }

        f->refs++; /* the mapping keeps the file open */
        u64 fsz = vsize(&f->v);

        if (!size) {
            size = fsz;
        }

        if (size > fsz && (!is_write || !f->v.d || fs_truncate(f->v.d, size) != FS_OK)) {
            file_put(f);
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }

        if (s->maps[i].used) { /* lost the slot while blocked */
            file_put(f);
            return fail(ERROR_TOO_MANY_OPEN_FILES);
        }
    }

    if (!size) {
        if (f) {
            file_put(f);
        }

        return fail(f ? ERROR_FILE_INVALID : ERROR_INVALID_PARAMETER);
    }

    int shm_idx = -1;

    if (!f) {
        shm_idx = shm_create(size);
        if (shm_idx < 0) {
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }
    }

    s->maps[i].used = 1;
    s->maps[i].write = (u8)is_write;
    s->maps[i].exec = (u8)is_exec;
    s->maps[i].inheritable = inh;
    s->maps[i].file = f ? (int)(f - s->files) : -1;
    s->maps[i].shm = shm_idx;
    s->maps[i].size = size;
    w32_set_err(0);
    return H_MAP0 + 4ull * (u64)i;
}

/* _PetraQuerySection(hMap, &out_size, &out_attr, &out_access) -> 1 if section, 0 otherwise
   (when a[3] is non-NULL and h is an open file handle, still fills *out_access for NtQueryObject).
 */
u64 _PetraQuerySection(u64 *a)
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;
    if (!s) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u64 mi = (a[0] - H_MAP0) / 4;
    if (a[0] >= H_MAP0 && !(a[0] & 3) && mi < MAX_MAP && s->maps[mi].used) {
        if (a[1] && w32_uok(a[1], 8, 1)) {
            *(u64 *)a[1] = s->maps[mi].size;
        }

        if (a[2] && w32_uok(a[2], 4, 1)) {
            *(u32 *)a[2] = SEC_COMMIT;
        }

        if (a[3] && w32_uok(a[3], 4, 1)) {
            u32 acc = s->maps[mi].write
                          ? (STANDARD_RIGHTS_REQUIRED | SECTION_QUERY | SECTION_MAP_WRITE |
                             SECTION_MAP_READ | SECTION_EXTEND_SIZE)
                          : (STANDARD_RIGHTS_READ | SECTION_QUERY | SECTION_MAP_READ);

            if (s->maps[mi].exec) {
                acc |= SECTION_MAP_EXECUTE;
            }

            *(u32 *)a[3] = acc;
        }

        return 1;
    }

    OFile *f = file_of(a[0]);
    if (f && a[3] && w32_uok(a[3], 4, 1)) {
        *(u32 *)a[3] = f->write ? (FILE_GENERIC_READ | FILE_GENERIC_WRITE) : FILE_GENERIC_READ;
    }

    if (!f && a[0] >= H_PIPE0 && !(a[0] & 3)) {
        u64 pi = (a[0] - H_PIPE0) / 4;
        if (pi < MAX_PIPE_ENDS && s->pipes[pi].used) {
            const PipeEnd *pe = &s->pipes[pi];

            if (a[2] && w32_uok(a[2], 4, 1)) {
                *(u32 *)a[2] = pe->overlapped ? 1u : 2u;
            }

            if (a[3] && w32_uok(a[3], 4, 1)) {
                u32 acc = (pe->wr_kpipe >= 0)
                              ? (FILE_GENERIC_READ | FILE_GENERIC_WRITE)
                              : (pe->is_write ? FILE_GENERIC_WRITE : FILE_GENERIC_READ);
                *(u32 *)a[3] = acc;
            }
        }
    }

    return fail(ERROR_INVALID_HANDLE);
}

u64 CreateFileMappingA(u64 *a) { return create_mapping(a); }

u64 CreateFileMappingW(u64 *a) { return create_mapping(a); }

/* Read (write = 0) or write back the bytes of a view. Win32 error or 0. */
static u32 view_io(FState *s, const View *v, int write)
{
    OFile *f = &s->files[v->file];
    if (write && v->shm >= 0 && v->shm < MAX_SHMS && s_shms[v->shm].used && s_shms[v->shm].fkey &&
        f->v.d) {
        const ShmObj *o = &s_shms[v->shm];

        u64 rel = (v->off >= o->foff) ? (v->off - o->foff) : 0;
        if (rel + v->size <= o->npages * PAGE_SIZE) {
            i64 r = fs_write(f->v.d, v->off, (const u8 *)o->va + (usize)rel, v->size);
            return r < 0 ? ERROR_WRITE_FAULT : 0;
        }
    }

    u64 done;

    if (!f->v.ram) {
        return disk_io(f, v->off, v->base, v->size, write, &done);
    }

    if (!write) {
        vread(&f->v, v->off, (void *)v->base, v->size);
    }

    return 0;
}

/* Write back only dirty pages of a private (non-ShmObj) writable view so
   untouched pages cannot overwrite newer writes made through other handles.
   When clear_before is set (FlushViewOfFile), PTE_D is cleared BEFORE copying
   and writing each run so concurrent stores during disk_io set PTE_D again
   instead of being erased; on write error PTE_D is restored. */
static u32 view_writeback_dirty(FState *s, const View *v, u64 full_view_end, int clear_before,
                                int *wrote_any)
{
    if (wrote_any) {
        *wrote_any = 0;
    }

    OFile *f = &s->files[v->file];
    if (f->v.ram) {
        return 0;
    }

    if (!v->size) {
        return 0;
    }

    u64 pstart = v->base & ~(PAGE_SIZE - 1);
    u64 pend = (v->base + v->size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    u64 npages = (pend - pstart) / PAGE_SIZE;
    u64 i = 0;
    while (i < npages) {
        while (i < npages && !vm_page_dirty(pstart + i * PAGE_SIZE)) {
            i++;
        }

        if (i >= npages) {
            break;
        }

        u64 j = i + 1;
        while (j < npages && vm_page_dirty(pstart + j * PAGE_SIZE)) {
            j++;
        }
        u64 rva0 = pstart + i * PAGE_SIZE;
        u64 rva1 = pstart + j * PAGE_SIZE;

        if (rva0 < v->base) {
            rva0 = v->base;
        }

        if (rva1 > v->base + v->size) {
            rva1 = v->base + v->size;
        }

        u64 c0 = 0, cnp = 0;

        if (clear_before) {
            c0 = (rva0 + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

            /* When the flushed range reaches the end of the view, the tail of
               that final page is beyond the view, so round c1 up to mark it clean. */
            u64 c1 = (rva1 == full_view_end) ? ((rva1 + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
                                             : (rva1 & ~(PAGE_SIZE - 1));
            if (c1 > c0) {
                cnp = (c1 - c0) / PAGE_SIZE;
                vm_clear_dirty(c0, cnp);
            }
        }

        u64 done = 0;

        u32 err = disk_io(f, v->off + (rva0 - v->base), rva0, rva1 - rva0, 1, &done);
        if (err) {
            if (cnp) {
                vm_mark_dirty(c0, cnp);
            }

            return err;
        }

        if (wrote_any) {
            *wrote_any = 1;
        }

        i = j;
    }
    return 0;
}

static void log_writeback_err(const char *op, u32 err, const char *path, u32 pid)
{
    static u64 s_last_wb_log;

    u64 now = time_us();
    if (now - s_last_wb_log >= 5000000ull) {
        s_last_wb_log = now;
        kprintf("file32: %s writeback failed (err=%u) for %s (pid %u)\n", op, err,
                (path && path[0]) ? path : "?", pid);
    }
}

void file32_flush_view_exit(Process *p, FState *s, const View *v)
{
    if (!p || !s || !v || !v->wback || v->file < 0 || v->file >= MAX_OPEN ||
        !s->files[v->file].used) {
        return;
    }

    int is_fshm = (v->shm >= 0 && v->shm < MAX_SHMS && s_shms[v->shm].used && s_shms[v->shm].fkey);
    if (!is_fshm && (p != g_proc || !p->as || this_cpu()->as != p->as)) {
        return;
    }

    OFile *f = &s->files[v->file];
    char wpath[VFS_PATH];
    wpath[0] = 0;

    if (f->path[0]) {
        kstrlcpy(wpath, f->path, sizeof wpath);
    }

    int wrote_any = 0;

    u32 err =
        is_fshm ? view_io(s, v, 1) : view_writeback_dirty(s, v, v->base + v->size, 0, &wrote_any);
    if (err != 0) {
        log_writeback_err("exit", err, wpath, p->pid);
    } else if ((is_fshm || wrote_any) && wpath[0]) {
        file32_dir_watch_notify_ex(wpath, FILE_ACTION_MODIFIED, 0);
    }
}

/* VmFill of a view read on first use (mm.c calls it from the page fault or
   vm_fill_pending, and it blocks). The view holds a reference to the file;
   this read takes its own, so the file stays open if the view is unmapped
   meanwhile. */
static i64 view_fill(void *ctx, u64 off, void *dst, u64 len)
{
    OFile *f = (OFile *)ctx;
    f->refs++;

    i64 r = vread(&f->v, off, dst, len);
    if (r > 0 && f->v.d && s_fshm_active) {
        u64 fkey = fs_key(f->v.d);
        if (fkey) {
            file32_fshm_sync_read(fkey, off, dst, (u64)r);
        }
    }

    file_put(f);
    return r;
}

/* MapViewOfFile / MapViewOfFileEx(hMap, access, offHi, offLo, bytes[, base]) */
static u64 map_view_impl(u64 *a, u64 req_base)
{
    FState *s = g_proc->file_state;
    u64 mi = (a[0] - H_MAP0) / 4, off = (a[2] << 32) | (u32)a[3], len = a[4];
    u32 access = (u32)a[1], err = 0;
    View *v = NULL;
    Map m;

    if (!s || a[0] < H_MAP0 || (a[0] & 3) || mi >= MAX_MAP || !s->maps[mi].used) {
        return fail(ERROR_INVALID_HANDLE);
    }

    m = s->maps[mi]; /* a copy: the handle may be closed while we read */

    if (off & 0xFFFF) {
        return fail(ERROR_MAPPED_ALIGNMENT);
    }

    if (off >= m.size || len > m.size - off) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if ((access & FILE_MAP_WRITE) && !m.write) {
        return fail(ERROR_ACCESS_DENIED);
    }

    if ((access & FILE_MAP_EXECUTE) && !m.exec) {
        return fail(ERROR_ACCESS_DENIED);
    }

    if (!len) {
        len = m.size - off;
    }

    u64 npages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    u64 pte_fl = ((access & (FILE_MAP_COPY | FILE_MAP_WRITE)) ? PTE_W : 0) |
                 ((access & FILE_MAP_EXECUTE) ? 0 : PTE_NX);
    int is_cow = ((access & (FILE_MAP_COPY | FILE_MAP_WRITE)) ==
                  FILE_MAP_COPY); /* FILE_MAP_COPY only (not FILE_MAP_ALL_ACCESS) */
    int lazy = m.file >= 0 && !(access & FILE_MAP_WRITE); /* FILE_MAP_READ or FILE_MAP_COPY */
    int use_shm = (m.file < 0 && m.shm >= 0 && m.shm < MAX_SHMS && s_shms[m.shm].used &&
                   off + npages * PAGE_SIZE <= s_shms[m.shm].npages * PAGE_SIZE);

    if (req_base) {
        if (req_base & 0xFFFF) {
            return fail(ERROR_MAPPED_ALIGNMENT);
        }

        if (!pe_va_ok(req_base, npages * PAGE_SIZE, 0) ||
            w32_region_overlaps(req_base, npages * PAGE_SIZE)) {
            return fail(ERROR_INVALID_ADDRESS);
        }
    }

    for (int i = 0; i < MAX_VIEW; i++) {
        if (!s->views[i].base) {
            v = &s->views[i];
            break;
        }
    }

    if (!v) {
        limit_full(g_proc, LIM_VIEWS, MAX_VIEW);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    limit_used(g_proc, LIM_VIEWS, (u32)(v - s->views) + 1, MAX_VIEW);

    /* Reserve the view slot and hold the file/shm reference BEFORE any blocking
       allocation, zeroing, or file read so thread kill cannot leak or drop refs. */
    v->base = 1;
    v->size = len;
    v->off = off;
    v->file = m.file;
    v->shm = use_shm ? m.shm : -1;
    v->wback = (access & 0x02u) && m.file >= 0;
    v->custom_va = req_base ? 1 : 0;

    if (m.file >= 0) {
        s->files[m.file].refs++;
        g_live_file_views++;
    }

    if (use_shm) {
        s_shms[m.shm].refs++;
    }

    int fshm_idx = -1;

    if (m.file >= 0 && s->files[m.file].v.d && !is_cow) {
        u64 fkey = fs_key(s->files[m.file].v.d);

        int want_wr = (access & 0x02u) != 0;
        if (fkey && (want_wr || s_fshm_active)) {
            u32 ferr = 0;
            fshm_idx = fshm_acquire(v, &s->files[m.file], fkey, off, len, want_wr, &ferr);

            if (ferr) {
                err = ferr;
                goto fail_map;
            }

            if (fshm_idx >= 0) {
                use_shm = 1;
                lazy = 0;
            }
        }
    }

    int shm_idx = v->shm;
    u64 shm_off = fshm_idx >= 0 ? 0 : off;

    /* Re-validate req_base if fshm_acquire blocked in fs_read. */
    if (req_base && fshm_idx >= 0 &&
        (!pe_va_ok(req_base, npages * PAGE_SIZE, 0) ||
         w32_region_overlaps(req_base, npages * PAGE_SIZE))) {
        err = ERROR_INVALID_ADDRESS;
        goto fail_map;
    }

    u64 va = 0;

    if (req_base) {
        if (use_shm) {
            if (!vm_map_phys(req_base, s_shms[shm_idx].phys + shm_off, npages,
                             pte_fl | VM_CACHE_WB)) {
                err = ERROR_INVALID_ADDRESS;
                goto fail_map;
            }
        } else if (!lazy ||
                   !vm_map_lazy(req_base, len, pte_fl, view_fill, &s->files[m.file], off)) {
            lazy = 0;

            if (!vm_map(req_base, npages, PTE_W | PTE_NX)) {
                err = ERROR_INVALID_ADDRESS;
                goto fail_map;
            }
        }

        va = req_base;
    } else {
        u32 rprot = (access & FILE_MAP_WRITE)
                        ? ((access & FILE_MAP_EXECUTE) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE)
                    : is_cow
                        ? ((access & FILE_MAP_EXECUTE) ? PAGE_EXECUTE_WRITECOPY : PAGE_WRITECOPY)
                        : ((access & FILE_MAP_EXECUTE) ? PAGE_EXECUTE_READ : PAGE_READONLY);

        if (use_shm) {
            va = w32_vreserve(len, rprot);
            if (!va) {
                err = ERROR_NOT_ENOUGH_MEMORY;
                goto fail_map;
            }

            if (!vm_map_phys(va, s_shms[shm_idx].phys + shm_off, npages, pte_fl | VM_CACHE_WB)) {
                w32_vfree(va);
                err = ERROR_NOT_ENOUGH_MEMORY;
                goto fail_map;
            }
        } else {
            va = lazy ? w32_vreserve(len, rprot) : 0;
            if (va && !vm_map_lazy(va, len, pte_fl, view_fill, &s->files[m.file], off)) {
                w32_vfree(va);
                va = 0;
            }

            if (!va) {
                lazy = 0;
                va = w32_valloc(len);
            }

            if (!va) {
                err = ERROR_NOT_ENOUGH_MEMORY;
                goto fail_map;
            }
        }
    }

    if (m.file >= 0 && !lazy && !use_shm) {
        View tmp = *v;
        tmp.base = va;

        if ((err = view_io(s, &tmp, 0)) != 0) {
            if (v->custom_va) {
                vm_unmap(va, npages);
            } else {
                w32_vfree(va);
            }

            goto fail_map;
        }

        if (v->wback) {
            vm_clear_dirty(va, npages);
        }
    }

    if (!lazy && !use_shm && pte_fl != (PTE_W | PTE_NX)) {
        vm_protect(va, npages, pte_fl);
    }

    if (g_proc && (access & 0x20u)) {
        proc_taint_code(g_proc);
    }

    v->base = va;
    return va;

fail_map:
    if (m.file >= 0) {
        if (g_live_file_views) {
            g_live_file_views--;
        }

        file_put(&s->files[m.file]);
    }

    if (v->shm >= 0) {
        shm_drop(v->shm);
    }

    v->base = 0;
    v->custom_va = 0;
    v->file = -1;
    v->shm = -1;
    v->wback = 0;
    return fail(err);
}

u64 MapViewOfFile(u64 *a) { return map_view_impl(a, 0); }

u64 MapViewOfFileEx(u64 *a) { return map_view_impl(a, a[5]); }

/* Map a byte range [offset, offset + bytes) of a file-mapping handle for CreateDIBSection.
   Returns the pixel pointer (view_base + delta) and stores the view base for UnmapViewOfFile
   in *out_view_base, and *out_ro = 1 if mapped read-only. Returns 0 on failure. */
u64 file32_map_dib_section(u64 hSection, u32 offset, u64 bytes, u64 *out_view_base, u8 *out_ro)
{
    FState *s = g_proc ? (FState *)g_proc->file_state : NULL;

    u64 mi = (hSection - H_MAP0) / 4;
    if (!s || hSection < H_MAP0 || (hSection & 3) || mi >= MAX_MAP || !s->maps[mi].used) {
        return 0;
    }

    u64 base_off = (u64)offset & ~0xFFFFull;
    u64 delta = (u64)offset - base_off;

    u64 map_len = delta + bytes;
    if (base_off >= s->maps[mi].size || map_len > s->maps[mi].size - base_off) {
        return 0;
    }

    u8 is_wr = s->maps[mi].write;
    u64 ma[5] = {hSection, is_wr ? (FILE_MAP_WRITE | FILE_MAP_READ) : FILE_MAP_READ, base_off >> 32,
                 (u32)base_off, map_len};

    u64 vbase = map_view_impl(ma, 0);
    if (!vbase) {
        return 0;
    }

    if (out_view_base) {
        *out_view_base = vbase;
    }

    if (out_ro) {
        *out_ro = is_wr ? 0 : 1;
    }

    return vbase + delta;
}

static View *view_of(u64 base)
{
    FState *s = g_proc->file_state;
    if (!s || base < USER_MIN) {
        return NULL;
    }

    for (int i = 0; i < MAX_VIEW; i++) {
        if (s->views[i].base == base) {
            return &s->views[i];
        }
    }
    return NULL;
}

static int s_view_flush_wait;

/* FlushViewOfFile(base, bytes): flush [base, base+bytes) (or to end of view
   when bytes == 0) back to the file. */
u64 FlushViewOfFile(u64 *a)
{
    FState *s = g_proc->file_state;
    u64 addr = a[0], len = a[1];
    View *v = NULL;
    for (int i = 0; s && addr >= USER_MIN && i < MAX_VIEW; i++) {
        if (s->views[i].base >= USER_MIN && !s->views[i].unmapping && addr >= s->views[i].base &&
            addr < s->views[i].base + s->views[i].size) {
            v = &s->views[i];
            break;
        }
    }

    if (!v) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!v->wback) {
        return 1;
    }

    u64 delta = addr - v->base;

    u64 max_len = v->size - delta;
    if (!len || len > max_len) {
        len = max_len;
    }

    u64 full_view_end = v->base + v->size;
    View sub = *v;
    sub.base = addr;
    sub.off = v->off + delta;
    sub.size = len;
    OFile *f = sub.file >= 0 ? &s->files[sub.file] : NULL;
    char wpath[VFS_PATH];
    wpath[0] = 0;

    if (f) {
        if (f->path[0]) {
            kstrlcpy(wpath, f->path, sizeof wpath);
        }

        f->refs++;
    }

    v->flushing++;
    int is_fshm =
        (sub.shm >= 0 && sub.shm < MAX_SHMS && s_shms[sub.shm].used && s_shms[sub.shm].fkey);
    int wrote_any = 0;
    u32 err =
        is_fshm ? view_io(s, &sub, 1) : view_writeback_dirty(s, &sub, full_view_end, 1, &wrote_any);

    if (--v->flushing == 0) {
        sched_wake(&s_view_flush_wait);
    }

    if (f) {
        file_put(f);
    }

    if (!err && (is_fshm || wrote_any) && wpath[0]) {
        file32_dir_watch_notify_ex(wpath, FILE_ACTION_MODIFIED, 0);
    }

    return err ? fail(err) : 1;
}

u64 UnmapViewOfFile(u64 *a)
{
    FState *s = g_proc->file_state;

    View *v = view_of(a[0]), c;
    if (!v || v->unmapping) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    v->unmapping = 1;
    while (v->flushing) {
        sched_block(&s_view_flush_wait, 0);
        proc_check_kill();
    }
    c = *v;
    v->base = 1; /* taken, but no longer findable */
    char wpath[VFS_PATH];
    wpath[0] = 0;
    int wb_ok = 0;

    if (c.wback) {
        if (c.file >= 0 && c.file < MAX_OPEN && s->files[c.file].path[0]) {
            kstrlcpy(wpath, s->files[c.file].path, sizeof wpath);
        }

        int is_fshm = (c.shm >= 0 && c.shm < MAX_SHMS && s_shms[c.shm].used && s_shms[c.shm].fkey);
        int wrote_any = 0;

        u32 werr = is_fshm ? view_io(s, &c, 1)
                           : view_writeback_dirty(s, &c, c.base + c.size, 0, &wrote_any);
        if (werr != 0) {
            log_writeback_err("unmap", werr, wpath, g_proc ? g_proc->pid : 0);
        }

        wb_ok = (werr == 0 && (is_fshm || wrote_any));
    }

    u64 npages = (c.size + PAGE_SIZE - 1) / PAGE_SIZE;

    if (c.custom_va) {
        if (!vm_unmap(c.base, npages)) {
            *v = c;
            v->unmapping = 0;
            return fail(vm_range_pinned(c.base, npages) ? ERROR_BUSY : ERROR_INVALID_ADDRESS);
        }
    } else {
        if (!w32_vfree(c.base)) {
            *v = c;
            v->unmapping = 0;
            return 0; /* w32_vfree set last error */
        }
    }

    if (c.file >= 0) {
        if (g_live_file_views) {
            g_live_file_views--;
        }

        file_put(&s->files[c.file]);
    }

    if (c.shm >= 0) {
        shm_drop(c.shm);
    }

    v->base = 0;
    v->custom_va = 0;
    v->unmapping = 0;
    v->flushing = 0;
    v->file = -1;
    v->shm = -1;
    v->wback = 0;

    if (wb_ok && wpath[0]) {
        file32_dir_watch_notify_ex(wpath, FILE_ACTION_MODIFIED, 0);
    }

    return 1;
}

void file32_unmap_dib_section(u64 view_base)
{
    u64 a[1] = {view_base};
    UnmapViewOfFile(a);
}
