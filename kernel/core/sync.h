/* sync.h -- threads and synchronisation objects of the Win32 layer.
 *
 * sync32.c implements the kernel32 functions in SYNC32_LIST on top of the
 * scheduler: each is `u64 Name(u64 *a)` like every other API (a[0..11] are
 * the caller's arguments, see kernel.h), non-static, listed here so that
 * win32_table.c can put them into the system call table.
 */
#pragma once
#include "pe.h"
#include "handles.h"

/* ------------------------------------------------------------------ */
/* Provided by proc.c / sched.c / cpu.c                                 */
/* ------------------------------------------------------------------ */
/* A new thread in the CURRENT process. It gets its own user stack
   (stack_size bytes, rounded up; 0 = 1 MB) and TEB and starts in ring 3 at
   entry(arg) -- a Win32 LPTHREAD_START_ROUTINE. When entry returns, the
   thread ends as if it had called ExitThread(return value). If suspended is
   non-zero the thread does not run until proc_thread_resume(tid).
   Returns its thread id (never 0), or 0 if there is no memory or no free
   thread slot (at most MAX_PROC_THREADS threads per process, defined in pe.h). */
u32 proc_thread_create(u64 entry, u64 arg, u64 stack_size, int suspended);
/* Start a thread created suspended. 1 if it was suspended, 0 otherwise. */
int proc_thread_resume(u32 tid);
/* End the calling thread. When the last thread of a process ends, the
   process exits with that thread's code. Does not return. */
NORETURN void proc_thread_exit(u32 code);
u32 proc_thread_id(void); /* id of the calling thread          */
/* User address of the calling thread's TEB: two pages, writable by the
   kernel and by user code. Offsets as in Windows x64: 0x30 Self, 0x48
   thread id, 0x68 LastErrorValue, 0x1480 TlsSlots[64] (zero in a new thread). */
u64 proc_teb(void);
/* The TEB addresses of all living threads of the current process (at most
   max of them); returns how many. */
int proc_thread_tebs(u64 *tebs, int max);

/* Child process creation options for CreateProcess (proc.c). */
typedef struct ProcSpawnOpts {
    struct Process *parent; /* parent process (NULL = inherit from shell) */
    const char *cwd;        /* optional initial cwd (NULL = inherit parent/shell) */
    const char *env;        /* optional double-NUL env block (NULL = inherit parent) */
    usize env_len;          /* bytes in env including double-NUL */
    int use_std;            /* STARTF_USESTDHANDLES */
    u64 h_in, h_out, h_err; /* parent handles to inherit when use_std != 0 */
    u64 pcon_id;            /* ConPTY slot+1 from PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE */
    u32 pcon_gen;           /* ConPTY generation matching pcon_id (CON-8) */
    u32 create_flags;       /* CreateProcess dwCreationFlags (CON-1, CON-4) */
    u32 tx_id;              /* >0: launch inside transactional sandbox */
    int inherit_all;        /* bInheritHandles && no PROC_THREAD_ATTRIBUTE_HANDLE_LIST */
    u32 n_inherit;          /* explicit handles from PROC_THREAD_ATTRIBUTE_HANDLE_LIST */
    u64 inherit_handles[64];
} ProcSpawnOpts;

/* Start a PE32+ program with optional inherited cwd, environment, and std handles. */
struct Process *proc_spawn_ex(const char *filename, const char *cmdline, const ProcSpawnOpts *opts);
/* Set a child process's working directory and/or environment block (double-NUL, <= PAGE_SIZE). */
void proc_set_env_cwd(struct Process *p, const char *cwd, const char *env_block, usize env_len);

/* ------------------------------------------------------------------ */
/* Implemented by sync32.c, called by proc.c and win32_*.c              */
/* ------------------------------------------------------------------ */
/* A thread of p (identified by tid; it may be the calling thread) has
   ended with exit code `code`. Called for every thread that ends while its
   process lives on, in the context of some thread of the kernel (not
   necessarily one of p). Must not block and must not touch user memory. */
void sync_thread_exit(struct Process *p, u32 tid, u32 code);
/* Called on the exiting thread itself (while its user stack and TEB are still
   valid) to invoke FLS destructor callbacks before tearing the thread down. */
void sync_thread_fls_exit(void);
/* Process p is being destroyed: all its threads are gone. Free everything
   sync32.c holds for it (p->sync_state). Must not block or touch user memory. */
void sync_proc_exit(struct Process *p);
/* CloseHandle(h) of the current process: 1 if h was one of sync32.c's
   handles (it is now closed), 0 if it is not one of them. */
int sync_close(u64 h);
/* DuplicateHandle(h): bump open handle count on a sync32.c handle (1 if matched). */
int sync_dup(u64 h);
/* DuplicateHandle(GetCurrentThread()): allocate a real waitable thread handle for the calling
 * thread. */
u64 sync_dup_self_thread(void);
/* Signal event h of process p (SetEvent) from any context, also a thread of
   another process or the "net" thread (sock32.c: WSAEventSelect). Does not
   block or touch user memory. 1 if h is an event of p. */
int sync_event_set(struct Process *p, u64 h);
/* MsgWaitForMultipleObjectsEx (user32_window.c), hs[0..n-1] (n <= 64) copied into the
   kernel. sync_poll_any: WaitForMultipleObjects(n, hs, FALSE, 0).
   sync_block_msg_wait: block for at most timeout ticks (0 = no limit) and not
   past the due tick of a waitable timer in hs, until any object of the current
   process changes, as a wait on several objects does, or until
   sync_wake_msg_waiters() for this process. */
u64 sync_poll_any(const u64 *hs, u32 n);
int sync_block_msg_wait(const u64 *hs, u32 n, u64 timeout);
/* A message was posted to a thread of p: wake its MsgWaitForMultipleObjectsEx
   callers. Does not block or touch user memory. */
void sync_wake_msg_waiters(struct Process *p);

/* Waitable process handles (H_PROC0 .. H_PROC_END). Backed by a refcounted
   ProcWaitObj pool so Process slots are freed at exit while parents can still
   wait on and query exit codes of exited children. */
void sync_proc_attach(struct Process *p);
void sync_proc_signal(struct Process *p, u32 code);
void sync_proc_detach(u32 pid);
u64 sync_make_proc_handle(struct Process *p);
u64 sync_open_proc_handle(u32 pid);
int sync_get_exit_code(u64 h, u32 *code);
int sync_terminate_proc(u64 h, u32 code);
u32 sync_get_proc_id(u64 h);

/* Handles of sync32.c's objects (threads, events, semaphores, mutexes) are
   SYNC_HANDLE0 + 4*i (range defined in handles.h).
   X: real function; XS: reviewed stub with reason; XSU: unreviewed stub. */

#define SYNC32_LIST(X, XS, XSU)                                                                    \
    X(CreateThread)                                                                                \
    X(CreateRemoteThread)                                                                          \
    X(CreateRemoteThreadEx)                                                                        \
    X(OpenThread) X(ExitThread) X(FreeLibraryAndExitThread) X(GetExitCodeThread) X(ResumeThread)   \
        X(SuspendThread) X(SwitchToThread) X(GetThreadPriority) X(SetThreadPriority) X(            \
            SetThreadAffinityMask) X(GetThreadId) XSU(SetThreadIdealProcessor) X(GetThreadContext) \
            XSU(SetThreadContext) X(QueueUserAPC) X(WaitForSingleObject) X(WaitForSingleObjectEx)  \
                X(WaitForMultipleObjects) X(WaitForMultipleObjectsEx) X(SleepEx) X(CreateEventA)   \
                    X(CreateEventW) X(CreateEventExA) X(CreateEventExW) X(OpenEventA)              \
                        X(OpenEventW) X(SetEvent) X(ResetEvent) X(CreateSemaphoreA)                \
                            X(CreateSemaphoreW) X(CreateSemaphoreExA) X(CreateSemaphoreExW)        \
                                X(OpenSemaphoreA) X(ReleaseSemaphore) X(CreateMutexA)              \
                                    X(CreateMutexW) X(CreateMutexExA) X(CreateMutexExW)            \
                                        X(OpenMutexA) X(OpenMutexW) X(ReleaseMutex)                \
                                            X(CreateWaitableTimerA) X(CreateWaitableTimerW)        \
                                                X(CreateWaitableTimerExW) X(SetWaitableTimer)      \
                                                    X(SetWaitableTimerEx) X(CancelWaitableTimer)   \
                                                        X(WaitOnAddress) X(WakeByAddressSingle)    \
                                                            X(WakeByAddressAll) X(TlsAlloc)        \
                                                                X(TlsFree) X(FlsAlloc) X(FlsFree)
