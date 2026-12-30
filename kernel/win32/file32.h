/* file32.h -- files: the name space (drives, current directory) and the
 * kernel32 file functions on top of it. Implemented by file32*.c.
 *
 *   X:   the boot volume as the boot loader read it into RAM: one flat
 *        directory, read-only. Always there; the system's programs live here.
 *   C:   the exFAT volume on the disk (disk.h), if there is one. Read/write.
 *
 * A full path is "C:\dir\name" or "X:\name"; the root is "C:\". Whatever a
 * program or the user types ("name", "..\x", "\x", "c:/x") is made full
 * against the current directory: every process has one, inherited from the
 * shell's when the process starts.
 */
#pragma once
#include "pe.h"
#include "disk.h"

#define VFS_EROFS   (-20) /* besides the FS_E* codes: the volume is read-only */
#define VFS_EMAPPED (-21) /* file has an active user-mapped section */

/* in -> full path in out[VFS_PATH]. Resolves "." and "..", accepts both
   kinds of slash. 0 if the drive does not exist or the result is too long. */
int vfs_full(const char *in, char *out);
const char *vfs_cwd(void);       /* of the calling process, or the shell's */
int vfs_chdir(const char *path); /* FS_OK or an error code            */

/* The functions below take any path (they call vfs_full) and return FS_OK
   or a negative error code unless stated otherwise. They may block. */
int vfs_stat(const char *path, FsStat *st);
/* Like fs_readdir: *cookie = 0 to start; 1 = *st filled, 0 = end, < 0 = error. */
int vfs_readdir(const char *dir, u64 *cookie, FsStat *st);
/* Does name match the pattern? '*' = any run, '?' = any character; case-insensitive. */
int vfs_match(const char *pattern, const char *name);
int vfs_mkdir(const char *path);
/* dir: 0 = must be a file, 1 = must be a directory (and empty). */
int vfs_remove(const char *path, int dir);
int vfs_rename(const char *from, const char *to);
int vfs_replace(const char *dst, const char *src, const char *bak);
int vfs_same_path(const char *a, const char *b);
/* Copy a file; excl: fail with FS_EEXIST if `to` exists, else replace it. */
int vfs_copy(const char *from, const char *to, int excl, u64 *bytes);
/* Total and free bytes of the volume `path` is on. */
int vfs_usage(const char *path, u64 *total, u64 *free_bytes);
/* Read up to cap bytes of a file on any drive (C:, X:, W:) into buf. Returns bytes read or < 0. */
i64 vfs_read_file(const char *path, void *buf, usize cap);
/* Write buf[0..len) to a file on C:, creating or truncating it. Returns FS_OK or < 0. */
int vfs_write_file(const char *path, const void *buf, usize len);
/* Stream a file on any drive (C:, X:, W:) in chunks to cb. Returns FS_OK or < 0. */
int vfs_stream_read(const char *path, int (*cb)(void *ctx, const void *buf, u64 n), void *ctx,
                    u64 *out_size);
/* Search standard directories (exe dir, cwd, C:\Windows\System32, X:\) for a file
   (or resolve directly if `name` has a path). Full path -> out[VFS_PATH]; 1 = found. */
int vfs_search_file(const char *name, char *out);
/* Append a directory to the current process's DLL search list (used for private SxS assemblies). */
void vfs_add_dll_dir(const char *dir);
/* Set per-process default DLL search directory mask (SetDefaultDllDirectories). */
void vfs_set_default_dll_dirs(u32 flags);
/* The program a command names: `name` or `name`.exe in the standard search order
   (or wherever its path says). Full path -> out[VFS_PATH]; 1 = found. */
int vfs_find_program(const char *name, char *out);

/* Loading program images. fs_find() (kernel.h) returns files of the boot
   volume as they are; a file on the disk is read into kernel memory first,
   which is only possible between img_begin() and img_end(): img_begin waits
   until no other thread is loading (so it also serialises the PE loader),
   img_end frees the copies. Outside of that pair fs_find only sees X:. */
void img_begin(void);
void img_end(void);

/* Per-process state. file32_proc_init: in the new process, before anything
   else here is used; g_proc->path is the program's full path.
   file32_proc_exit: all threads of p are gone; closes what it left open. */
void file32_proc_init(void);
void file32_proc_exit(struct Process *p);
/* For win32_console.c: ReadFile/WriteFile on a handle that is not the console, and
   CloseHandle (1 if h was a file or mapping handle, now closed; else 0). */
u64 file32_read(u64 *a);
u64 file32_write(u64 *a);
int file32_close(u64 h);
int file32_close_in(struct Process *p, u64 h);
int file32_dup(u64 h);
int file32_dup_map(u64 h, u32 access, u32 opts, u64 *out_h);
int file32_dup_between(struct Process *src_p, struct Process *dst_p, u64 src_h, u32 access,
                       u32 opts, u64 *out_h);
void file32_inherit_handles(struct Process *parent, struct Process *child, int inherit_all,
                            const u64 *list, u32 n);
u64 file32_map_dib_section(u64 hSection, u32 offset, u64 bytes, u64 *out_view_base, u8 *out_ro);
void file32_unmap_dib_section(u64 view_base);
int file32_is_file(u64 h);
char file32_handle_drive(u64 h);
int file32_is_pipe(u64 h);
int file32_pipe_set_iocp(u64 h, u64 port, u64 key);
int file32_pipe_set_notify(u64 h, u32 flags);
int file32_pipe_cancel_io(u64 h, u64 ov);
int file32_pipe_ov_wait(u64 h, u64 ov);
int file32_flock_cancel_io(u64 h, u64 ov);
int file32_flock_ov_wait(u64 h, u64 ov);
u64 file32_lock_file_ex_w64(u64 h, u32 flags, u32 reserved, u32 len_lo, u32 len_hi, u64 ov32_va);
int file32_pipe_write_kbuf(u64 h, const void *kbuf, u32 n, u32 *written);
int file32_pipe_read_kbuf(u64 h, void *kbuf, u32 n, u32 *got);
int file32_pipe_set_pcon(u64 h, int slot);
int file32_pipe_set_pcon_in(u64 h, int slot, u32 gen);
int file32_pipe_get_pcon(u64 h);
u32 file32_pipe_get_peer_pid(u64 h, int want_client, u32 *pid_out);
u64 file32_read_dir_changes(u64 *a);
int file32_dir_watch_cancel(u64 h, u64 ov);
int file32_dir_ov_wait(u64 h, u64 ov, int wait, u32 *out_bytes);
void file32_dir_watch_notify(const char *full_path, u32 action);
void file32_dir_watch_notify_ex(const char *full_path, u32 action, int is_dir);
void file32_dir_watch_notify_rename(const char *from_path, const char *to_path, int is_dir);
int file32_cancel_sync_io(u64 hThread);
int file32_set_handle_info(u64 h, u32 mask, u32 flags);
int file32_set_handle_info_in(struct Process *p, u64 h, u32 mask, u32 flags);
int file32_get_handle_info(u64 h, u32 *flags);
/* Directory of the running program, "X:\" style with a trailing backslash. */
void file32_exe_dir(char *out);
/* Inherit parent's standard handles (pipes, open files, console/NUL) into child. */
int file32_inherit_std(struct Process *parent, struct Process *child, u64 hIn, u64 hOut, u64 hErr);
/* Copy parent's cwd (or resolve explicit cwd relative to parent) into child. */
void file32_copy_cwd(struct Process *parent, struct Process *child, const char *cwd);
/* Console stdin read honoring ENABLE_LINE_INPUT (0x02) and ENABLE_ECHO_INPUT (0x04). */
u32 file32_read_stdin(u64 buf, u32 n, int wide);

typedef struct TxDesktopItem {
    u32 id;
    int running;
    int created, modified, deleted;
    u32 net_blocked;
    char label[48];
} TxDesktopItem;

void tx_cmd(const char *arg);
int tx_commit(u32 id);
int tx_discard(u32 id);
int tx_desktop_summary(TxDesktopItem *items, int max_items);
int tx_format_diff_text(u32 id, char *out, usize cap);

/* kernel32 functions implemented by file32*.c: u64 Name(u64 *a).
   X: real function; XS: reviewed stub with reason; XSU: unreviewed stub. */
#define FILE32_LIST(X, XS, XSU)                                                                                                                   \
    X(CreateFileA)                                                                                                                                \
    X(CreateFileW)                                                                                                                                \
    X(CreateFile2)                                                                                                                                \
    X(ReOpenFile) X(GetFileSize) X(GetFileSizeEx) X(SetFilePointer) X(SetFilePointerEx) X(SetEndOfFile) X(                                        \
        GetFileInformationByHandle) X(GetFileInformationByHandleEx) X(SetFileInformationByHandle)                                                 \
        X(GetFileTime) XSU(SetFileTime) X(LockFile) X(UnlockFile) X(LockFileEx) X(UnlockFileEx) X(                                                \
            GetFileAttributesA) X(GetFileAttributesW) X(GetFileAttributesExA) X(GetFileAttributesExW)                                             \
            X(SetFileAttributesA) X(SetFileAttributesW) X(GetCompressedFileSizeA) X(                                                              \
                GetCompressedFileSizeW) X(CreatePipe) X(PeekNamedPipe) X(GetNamedPipeInfo)                                                        \
                X(GetNamedPipeHandleStateA) X(GetNamedPipeHandleStateW) X(SetNamedPipeHandleState) X(                                             \
                    CreateNamedPipeA) X(CreateNamedPipeW) X(ConnectNamedPipe) X(DisconnectNamedPipe)                                              \
                    X(WaitNamedPipeA) X(WaitNamedPipeW) X(FindFirstFileA) X(FindFirstFileW) X(                                                    \
                        FindFirstFileExA) X(FindFirstFileExW) X(FindNextFileA) X(FindNextFileW)                                                   \
                        X(FindClose) XSU(FindFirstVolumeW) XSU(FindNextVolumeW) XSU(FindVolumeClose) X(                                           \
                            DeleteFileA) X(DeleteFileW) X(CreateDirectoryA) X(CreateDirectoryW)                                                   \
                            X(RemoveDirectoryA) X(RemoveDirectoryW) X(MoveFileA) X(MoveFileW) X(                                                  \
                                MoveFileExA) X(MoveFileExW) X(ReplaceFileW) X(CopyFileA) X(CopyFileW)                                             \
                                X(CopyFileExA) X(CopyFileExW) X(CopyFile2) X(GetDiskFreeSpaceA) X(                                                \
                                    GetDiskFreeSpaceW) X(GetDiskFreeSpaceExA) X(GetDiskFreeSpaceExW)                                              \
                                    X(GetCurrentDirectoryA) X(GetCurrentDirectoryW) X(                                                            \
                                        SetCurrentDirectoryA) X(SetCurrentDirectoryW) X(GetFullPathNameA)                                         \
                                        X(GetFullPathNameW) X(GetTempPathA) X(GetTempPathW) X(                                                    \
                                            GetTempFileNameA) X(GetTempFileNameW) X(GetFinalPathNameByHandleW)                                    \
                                            X(GetVolumePathNameW) X(SearchPathA) X(SearchPathW) X(                                                \
                                                GetLogicalDrives) X(GetLogicalDriveStringsW)                                                      \
                                                X(GetDriveTypeA) X(GetDriveTypeW) X(                                                              \
                                                    GetBinaryTypeA) X(GetBinaryTypeW) X(CreateFileMappingA)                                       \
                                                    X(CreateFileMappingW) X(MapViewOfFile) X(                                                     \
                                                        MapViewOfFileEx) X(UnmapViewOfFile) X(FlushViewOfFile)                                    \
                                                        X(_PetraQuerySection) X(SetDllDirectoryA) X(SetDllDirectoryW) X(                          \
                                                            GetDllDirectoryA) X(GetDllDirectoryW)                                                 \
                                                            X(AddDllDirectory) X(RemoveDllDirectory) X(                                           \
                                                                ReadConsoleInputA) X(ReadConsoleInputW) X(PeekConsoleInputA)                      \
                                                                X(PeekConsoleInputW) XSU(WriteConsoleInputA) XSU(                                 \
                                                                    WriteConsoleInputW) X(GetConsoleProcessList) X(GetNumberOfConsoleInputEvents) \
                                                                    X(FlushConsoleInputBuffer) X(                                                 \
                                                                        FillConsoleOutputCharacterA) X(FillConsoleOutputCharacterW)               \
                                                                        X(FillConsoleOutputAttribute) X(                                          \
                                                                            GetConsoleCursorInfo) X(SetConsoleCursorInfo)                         \
                                                                            X(                                                                    \
                                                                                GetConsoleTitleA) X(GetConsoleTitleW)                             \
                                                                                X(SetConsoleScreenBufferSize) XSU(                                \
                                                                                    SetConsoleWindowInfo)                                         \
                                                                                    X(ScrollConsoleScreenBufferA) X(                              \
                                                                                        ScrollConsoleScreenBufferW)                               \
                                                                                        X(GetLargestConsoleWindowSize) X(                         \
                                                                                            GenerateConsoleCtrlEvent)                             \
                                                                                            X(PetraPrivacyQuery) X(                               \
                                                                                                PetraPipePeerPrivacy)                             \
                                                                                                X(PetraTxOp) X(                                   \
                                                                                                    PetraNtfsStatus)                              \
                                                                                                    X(PetraNtfsPromptMount)                       \
                                                                                                        X(PetraNtfsDisable)
