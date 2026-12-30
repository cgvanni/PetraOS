/* file32_int.h -- shared by the files file32*.c.
 */
/* files: drives, the current directory, and kernel32's file
 * functions (see file32.h for the name space).
 *
 * Rules that shape this code:
 *   - Disk I/O blocks, and while a thread is blocked the other threads of
 *     its process run: they may close the handle it is using or free the
 *     memory it reads into. So an open file is reference counted (a closed
 *     handle stays alive until the calls using it have returned), and file
 *     data never goes straight between the disk and user memory: it passes
 *     through a kernel buffer, and the user range is checked again, without
 *     blocking in between, at each copy.
 *   - The file system below (exfat.c) never sees a user pointer.
 */
#pragma once
#include "file32.h"
#include "handles.h"

#define MAX_OPEN       2048
#define MAX_FIND       64
#define MAX_MAP        4096
#define MAX_VIEW       4096
#define MAX_PIPE_ENDS  512
typedef char file_handles_fit[(H_FILE0 + 4ull * MAX_OPEN <= H_MAP0 && H_MAP0 + 4ull * MAX_MAP <= H_MAP_END &&
                               H_PIPE0 >= H_IOCP_END && H_PIPE0 + 4ull * MAX_PIPE_ENDS <= H_PIPE_END &&
                               H_FIND0 + 4ull * MAX_FIND <= 0x600) ? 1 : -1];
#define MAX_DLL_DIRS   16
#define IO_PAGES       256                      /* kernel buffer per call: 1 MB    */
#define VFS_EMAPPED                (-21)        /* file has an active user-mapped section */

typedef struct VFile {                          /* an open file of X:, C:, D:-K:, or W: */
    const BootFile *ram;
    FsFile         *d;
    NtfsFile       *ntfs;
    ExRoFile       *exro;
} VFile;

typedef struct OFile {                          /* a file handle                   */
    u8  used;                                   /* slot taken                      */
    u8  write, append, is_dir, delete_on_close;
    u8  inheritable, overlapped, skip_sync_iocp;
    u32 open;                                   /* open handle refcount; 0 = closed, kept by refs */
    u32 refs;                                   /* calls in progress + mappings + views */
    u64 open_serial;                            /* unique monotonic serial per open */
    u64 iocp_port;                              /* associated IOCP for ReadDirectoryChangesW */
    u64 iocp_key;                               /* completion key */
    VFile v;
    u64 pos;
    int spos_idx;                               /* 0 = private pos, >0 = slot+1 in shared pos table (FS-6) */
    char path[VFS_PATH];                        /* full path for GetFinalPathNameByHandle */
} OFile;

typedef struct Find {
    u8  used, done;
    u64 cookie;
    char dir[VFS_PATH];
    char pat[FS_NAME_MAX + 1];
} Find;

typedef struct Map {                            /* CreateFileMapping object        */
    u8  write;
    u8  exec;                                   /* PAGE_EXECUTE_*                  */
    u8  inheritable;
    u32 used;                                   /* open handle refcount            */
    int file;                                   /* index of its OFile, -1 = no file */
    int shm;                                    /* index in global s_shms[], -1 = none */
    u64 size;
} Map;

typedef struct View {                           /* MapViewOfFile: a private copy   */
    u64 base, size, off;
    int file;
    int shm;                                    /* index in global s_shms[], -1 = none */
    u8  wback;                                  /* write it back to the file when unmapped */
    u8  custom_va;                              /* mapped via vm_map (MapViewOfFileEx) */
    u8  unmapping;                              /* UnmapViewOfFile in progress on this slot */
    u32 flushing;                               /* active FlushViewOfFile calls on this slot */
} View;

typedef struct PipeEnd {                        /* per-process handle to one end of a KernelPipe */
    int kpipe;                                  /* anonymous pipe, or read-side KernelPipe for duplex named pipe */
    int wr_kpipe;                               /* >= 0 for duplex named pipe write-side KernelPipe; -1 for anonymous */
    int npipe_idx;                              /* >= 0 index in s_npipes[]; -1 for anonymous */
    u32 npipe_inst_id;                          /* NamedPipeInst.inst_id (survives DisconnectNamedPipe; FS-1) */
    u8  is_write;
    u8  is_server;
    u8  used;
    u8  overlapped;                             /* created/opened with FILE_FLAG_OVERLAPPED */
    u8  skip_sync_iocp;                         /* FILE_SKIP_COMPLETION_PORT_ON_SUCCESS */
    u8  inheritable;
    u8  listening;                              /* named-pipe server waiting for a client */
    i8  pcon_slot;                              /* -1 = normal pipe, >= 0 = ConPTY slot */
    u32 serial;                                 /* +1 on close, detects closed handle across block */
    u32 handles;                                /* DuplicateHandle refcount in this process */
    u64 iocp_port;                              /* associated IOCP handle, 0 = none */
    u64 iocp_key;                               /* completion key */
} PipeEnd;

typedef struct DllDirEntry {
    u8   used;
    u32  cookie;
    char path[VFS_PATH];
} DllDirEntry;

typedef struct FState {
    char        cwd[VFS_PATH];
    char        exedir[VFS_PATH];               /* full path of the program's directory */
    char        dlldir[VFS_PATH];               /* SetDllDirectory path ("" = none) */
    u8          dlldir_nocwd;                   /* SetDllDirectory("") skips cwd for DLLs */
    u32         default_dll_dirs;               /* SetDefaultDllDirectories mask (0 = standard) */
    u32         next_dll_cookie;
    DllDirEntry add_dirs[MAX_DLL_DIRS];         /* AddDllDirectory paths */
    OFile       files[MAX_OPEN];
    Find        finds[MAX_FIND];
    Map         maps[MAX_MAP];
    View        views[MAX_VIEW];
    PipeEnd     pipes[MAX_PIPE_ENDS];
} FState;
#define FS_ ((FState *)g_proc->file_state)

/* file32_mapping.c */
extern u32 g_live_file_views;                   /* live file-backed Views across all processes (FS-9) */
void shm_addref(int idx);
void shm_drop(int idx);
void shm_transfer_owner(int idx, u32 from_pid, u32 to_pid);
void file32_flush_view_exit(Process *p, FState *s, const View *v);
void file32_fshm_sync_read(u64 fkey, u64 pos, void *kbuf, u64 len);
void file32_fshm_sync_write(u64 fkey, u64 pos, const void *kbuf, u64 len);
u64  file32_fshm_min_size(u64 fkey);
void file32_spos_drop(int spos_idx);
int vfs_full_base(const char *cwd, const char *in, char *out);
const char *split(const char *full, char *dir);
int stat_full(const char *full, FsStat *st);
int open_full(const char *full, u32 flags, int want_write, VFile *v);
int vfs_ring3_may_delete(const char *full);
int vfs_is_sys_protected(const char *full);
int vfs_same_path(const char *a, const char *b);
int tx_intercept_stat(u32 tx_id, const char *full, FsStat *st, int *err_out);
int tx_intercept_open(u32 tx_id, const char *full, u32 flags, int want_write, VFile *v, int *err_out);
int tx_intercept_mkdir(u32 tx_id, const char *full, int *err_out);
int tx_intercept_remove(u32 tx_id, const char *full, int dir, int *err_out);
int tx_intercept_rename(u32 tx_id, const char *from, const char *to, int *err_out);
int tx_intercept_copy(u32 tx_id, const char *from, const char *to, int excl, u64 *bytes);
int tx_readdir_hidden(u32 tx_id, const char *dir, const char *name);
int tx_readdir_next(u32 tx_id, const char *dir, u64 *idx, FsStat *st);
i64 vread(const VFile *v, u64 off, void *buf, u64 n);
int readdir_full(const char *full, u64 *cookie, FsStat *st);

/* file32.c */
extern char s_shell_cwd[MAX_CONSOLES][VFS_PATH];
u32 disk_io(OFile *f, u64 pos, u64 ubuf, u64 n, int write, u64 *done);
u64 CreateFileW(u64 *a);
void file32_dir_watch_notify_ex(const char *full_path, u32 action, int is_dir);

static inline char *shell_cwd(void)
{
    char *d = s_shell_cwd[con_current_id()];
    if (!d[0]) kstrlcpy(d, "C:\\", VFS_PATH);
    return d;
}

static inline char up(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 32) : c; }

/* dir + "\" + name -> out[VFS_PATH]; 0 if too long. */
static inline int join(const char *dir, const char *name, char *out)
{
    usize n = kstrlen(dir);
    int root = n == 3;
    if (n + !root + kstrlen(name) >= VFS_PATH) return 0;
    ksnprintf(out, VFS_PATH, root ? "%s%s" : "%s\\%s", dir, name);
    return 1;
}

static inline void vclose(VFile *v)
{
    if (v->d) fs_close(v->d);
    if (v->ntfs) ntfs_close(v->ntfs);
    if (v->exro) exfat_ro_close(v->exro);
    v->d = NULL;
    v->ntfs = NULL;
    v->exro = NULL;
    v->ram = NULL;
}

static inline u64 vsize(const VFile *v)
{
    if (v->ram)  return v->ram->size;
    if (v->ntfs) return ntfs_size(v->ntfs);
    if (v->exro) return exfat_ro_size(v->exro);
    return fs_size(v->d);
}

/* A kernel buffer of up to *pages pages (fewer if memory is tight). */
static inline void *io_buf(u64 *pages)
{
    void *p;
    while ((p = pages_alloc(*pages, 0)) == NULL && *pages > 1)
        *pages = *pages > 16 ? 16 : 1;
    return p;
}

static inline int is_file(const char *full)
{
    FsStat st;
    return stat_full(full, &st) == FS_OK && !(st.attr & FS_ATTR_DIR);
}

static inline u64 fail(u32 e) { w32_set_err(e); return 0; }

static inline u64 fail_h(u32 e) { w32_set_err(e); return INVALID_HANDLE_VAL; }

static inline u8 sa_inheritable(u64 sa)
{
    if (!sa || !w32_uok(sa, 20, 0)) return 0;
    return *(const u32 *)(sa + 16) != 0 ? 1 : 0;
}

static inline OFile *file_of(u64 h)
{
    FState *s = g_proc->file_state;
    u64 i = (h - H_FILE0) / 4;
    if (!s || h < H_FILE0 || (h & 3) || i >= MAX_OPEN || !s->files[i].open) return NULL;
    return &s->files[i];
}

/* Drop a reference. The file is closed for good when the handle is closed
   and nothing uses it any more. *f may be gone afterwards. */
static inline void file_put(OFile *f)
{
    if (--f->refs || f->open) return;
    int del = f->delete_on_close;
    int is_dir = f->is_dir;
    int spos = f->spos_idx;
    char dpath[VFS_PATH];
    dpath[0] = 0;
    if (del && f->path[0]) kstrlcpy(dpath, f->path, sizeof dpath);
    VFile lv = f->v;
    int had_exfat_d = (lv.d != NULL);
    f->v.d = NULL;
    f->v.ntfs = NULL;
    f->v.exro = NULL;
    f->v.ram = NULL;
    f->spos_idx = 0;
    if (spos > 0) file32_spos_drop(spos);
    vclose(&lv);                                /* may block: the slot stays taken until it is done */
    memset(f, 0, sizeof *f);
    if (del && dpath[0]) {
        /* FS-7: exFAT file delete-on-close ran by Node inside fs_close() above (no path lookup).
           Directory handles still unlink by path. */
        if (had_exfat_d)
            file32_dir_watch_notify_ex(dpath, FILE_ACTION_REMOVED, 0);
        else if (vfs_remove(dpath, is_dir) == FS_OK)
            file32_dir_watch_notify_ex(dpath, FILE_ACTION_REMOVED, is_dir);
    }
}
