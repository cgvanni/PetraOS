/* win32_capture.c -- OS-level screen video + system audio loopback capture APIs
 * for PetraOS (exported from built-in kernel32.dll).
 *
 * Pure integer kernel code (zero FP). Uses non-blocking MEC0 BGRA->I420 + SDMA0
 * readback on AMD GPU or CPU framebuffer fallback on QEMU, plus kernel audio
 * mixer post-mix loopback (48 kHz stereo 16-bit PCM).
 */
#include "win32_int.h"
#include "audio.h"
#include "dev.h"

extern int wm_capture_release_sync(void);
extern u32 desktop_set_rec_owner(int active, u32 elapsed_sec);
extern int desktop_is_rec_pid(u32 pid);

typedef struct PetraCapInfo {
    u32 width;
    u32 height;
    u32 yuv_bytes;
    u32 audio_rate;
    u32 audio_channels;
    u32 gpu_accel;
    u32 audio_ok;
    u32 reserved;
} PetraCapInfo;

static Process *s_cap_owner = NULL;
static Process *s_cap_closing_owner = NULL;
static u8 *s_cap_stage = NULL;
static u64 s_cap_stage_pages = 0;
static u32 s_cap_stage_bytes = 0;
static u32 s_cap_scale_shift = 0;
static int s_cap_audio_on = 0;
static u32 s_cap_inflight = 0;
static int s_cap_closing = 0;
static u32 s_cap_gen = 0;
static int s_cap_stop_req = 0;
static u64 s_cap_stop_deadline = 0;

void win32_capture_request_stop(int immediate)
{
    if (!s_cap_owner || s_cap_closing) {
        return;
    }

    s_cap_stop_req = 1;
    s_cap_stop_deadline = immediate ? g_ticks : (g_ticks + 2ull * HZ);
}

static void capture_cleanup(Process *owner)
{
    /* RECK-4: serialize re-entrant cleanup across blocking waits. */
    if (s_cap_closing) {
        while (s_cap_closing) {
            sched_sleep(&s_cap_closing, 0);
        }
        return;
    }

    if (!s_cap_owner) {
        return;
    }

    if (owner && s_cap_owner != owner) {
        return;
    }

    Process *old_owner = s_cap_owner;
    s_cap_closing = 1;
    s_cap_closing_owner = old_owner;
    s_cap_owner = NULL;
    s_cap_gen++;
    s_cap_stop_req = 0;
    s_cap_stop_deadline = 0;

    if (s_cap_audio_on) {
        audio_loopback_stop(old_owner);
        s_cap_audio_on = 0;
    }

    desktop_set_rec_owner(0, 0);

    /* RECK-2: wait for all in-flight PetraCaptureFrame calls to leave wm_capture_i420
       before releasing GPU capture VRAM or freeing staging pages. */
    while (s_cap_inflight > 0u) {
        sched_sleep(&s_cap_inflight, 0);
    }

    u8 *stage = s_cap_stage;
    u64 npages = s_cap_stage_pages;
    s_cap_stage = NULL;
    s_cap_stage_pages = 0;
    s_cap_stage_bytes = 0;
    s_cap_scale_shift = 0;

    /* RECK-5: only free staging pages if GPU MEC0 + SDMA0 are confirmed idle;
       otherwise quarantine the stage pages to prevent late DMA into reused RAM. */
    int gpu_idle = wm_capture_release_sync();

    if (stage && npages) {
        if (gpu_idle) {
            pages_free(stage, npages);
        } else {
            static int s_stage_quarantine_logged;

            if (!s_stage_quarantine_logged) {
                s_stage_quarantine_logged = 1;
                kprintf(
                    "capture: GPU SDMA/MEC not idle at cleanup; quarantining %llu staging pages\n",
                    npages);
            }
        }
    }

    s_cap_closing_owner = NULL;
    s_cap_closing = 0;
    sched_wake(&s_cap_closing);
}

void win32_capture_proc_exit(Process *p)
{
    if (!p) {
        return;
    }

    if (s_cap_owner == p || (s_cap_closing && s_cap_closing_owner == p)) {
        capture_cleanup(p);
    }
}

/* BOOL PetraCaptureStart(DWORD scale_shift, DWORD want_audio, PetraCapInfo *out_info) */
u64 PetraCaptureStart(u64 *a)
{
    u32 scale_shift = (u32)a[0];
    u32 want_audio = (u32)a[1];
    u64 info_va = a[2];

    if (scale_shift > 1u) {
        scale_shift = 1u;
    }

    /* RECK-3 / CAPGPU-4 / CAPGPU-5: allow screen + system audio capture ONLY for the
       kernel-launched untainted ramdisk recorder process, triggered either synchronously
       from a real local hardware click/key inside the recorder window or by a kernel-
       issued local hotkey/pill autostart token. */
    int user_triggered = (g_thread && g_thread->in_hw_input > 0u) ||
                         (g_proc && desktop_consume_rec_autostart(g_proc->pid));
    if (!g_proc || !desktop_is_rec_pid(g_proc->pid) ||
        !proc_has_trust_cap(g_proc, TRUST_CAP_RECORDER) || !user_triggered) {
        kprintf("capture: denied PetraCaptureStart for pid %u (%s, rec_pid=%d cap=%d trig=%d)\n",
                g_proc ? g_proc->pid : 0u, g_proc ? g_proc->name : "?",
                g_proc ? desktop_is_rec_pid(g_proc->pid) : 0,
                proc_has_trust_cap(g_proc, TRUST_CAP_RECORDER), user_triggered);
        set_err(ERROR_ACCESS_DENIED);
        return 0;
    }

    if (s_cap_closing) {
        set_err(ERROR_ACCESS_DENIED);
        return 0;
    }

    if (info_va && !vm_user_ok(info_va, sizeof(PetraCapInfo), 1)) {
        set_err(ERROR_NOACCESS);
        return 0;
    }

    if (s_cap_owner && s_cap_owner != g_proc) {
        set_err(ERROR_ACCESS_DENIED);
        return 0;
    }

    if (s_cap_owner == g_proc) {
        capture_cleanup(g_proc);

        if (s_cap_closing || s_cap_owner != NULL) {
            set_err(ERROR_ACCESS_DENIED);
            return 0;
        }
    }

    u32 sw = (u32)(g_scr_w > 0 ? g_scr_w : 0);
    u32 sh = (u32)(g_scr_h > 0 ? g_scr_h : 0);
    u32 ow = (sw >> scale_shift) & ~7u;

    u32 oh = (sh >> scale_shift) & ~1u;
    if (ow < 16u || oh < 16u) {
        set_err(ERROR_NOT_SUPPORTED);
        return 0;
    }

    u64 yuv_bytes = (u64)ow * (u64)oh * 3ull / 2ull;
    if (yuv_bytes == 0 || yuv_bytes > (32ull << 20)) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    u64 npages = (yuv_bytes + 4095ull) / 4096ull;

    u8 *stage = (u8 *)pages_alloc(npages, 1);
    if (!stage) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    s_cap_owner = g_proc;
    s_cap_stage = stage;
    s_cap_stage_pages = npages;
    s_cap_stage_bytes = (u32)(npages * 4096ull);
    s_cap_scale_shift = scale_shift;
    s_cap_audio_on = 0;
    s_cap_gen++;
    s_cap_stop_req = 0;
    s_cap_stop_deadline = 0;

    int audio_ok = 0;

    if (want_audio) {
        if (audio_loopback_start(g_proc)) {
            s_cap_audio_on = 1;
            audio_ok = 1;
        }
    }

    /* RECK-3: kernel immediately activates the taskbar REC indicator on capture start. */
    desktop_set_rec_owner(1, 0);

    if (info_va) {
        if (!vm_user_ok(info_va, sizeof(PetraCapInfo), 1)) {
            capture_cleanup(g_proc);
            set_err(ERROR_NOACCESS);
            return 0;
        }

        PetraCapInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.width = ow;
        ci.height = oh;
        ci.yuv_bytes = (u32)yuv_bytes;
        ci.audio_rate = AUDIO_MIX_RATE;
        ci.audio_channels = AUDIO_MIX_CHANNELS;
        ci.gpu_accel = amdgpu_disp_is_active() ? 1u : 0u;
        ci.audio_ok = (u32)audio_ok;
        memcpy((void *)info_va, &ci, sizeof ci);
    }

    return 1;
}

/* BOOL PetraCaptureFrame(void *user_yuv, DWORD cap_bytes, ULONGLONG *out_ts_us, DWORD *out_w, DWORD
 * *out_h) */
u64 PetraCaptureFrame(u64 *a)
{
    u64 dst_va = a[0];
    u32 cap_bytes = (u32)a[1];
    u64 ts_va = a[2];
    u64 w_va = a[3];
    u64 h_va = a[4];

    if (s_cap_closing || !s_cap_owner || s_cap_owner != g_proc || !s_cap_stage) {
        set_err(ERROR_INVALID_HANDLE);
        return 0;
    }

    if (s_cap_stop_req && g_ticks >= s_cap_stop_deadline) {
        set_err(ERROR_INVALID_HANDLE);
        return 0;
    }

    if (!dst_va || !cap_bytes) {
        set_err(ERROR_INVALID_PARAMETER);
        return 0;
    }

    /* RECK-2: pin staging buffer via s_cap_inflight and snapshot local fields
       BEFORE blocking in wm_capture_i420. */
    u8 *stage = s_cap_stage;
    u32 stage_bytes = s_cap_stage_bytes;
    u32 scale_shift = s_cap_scale_shift;
    u32 cap_gen = s_cap_gen;
    s_cap_inflight++;

    /* Capture into kernel contiguous staging buffer first (may block on GPU fence). */
    u32 ow = 0, oh = 0;
    int gpu_used = 0;
    u32 max_b = cap_bytes < stage_bytes ? cap_bytes : stage_bytes;
    u64 ts_us = time_us();
    int ok = wm_capture_i420(stage, max_b, scale_shift, &ow, &oh, &gpu_used);
    (void)gpu_used;

    u64 ret = 0;

    /* Re-validate capture ownership, generation, and ALL user pointers AFTER blocking. */
    if (!ok || s_cap_closing || s_cap_owner != g_proc || s_cap_gen != cap_gen ||
        (s_cap_stop_req && g_ticks >= s_cap_stop_deadline)) {
        set_err(ERROR_NOT_SUPPORTED);
        goto out;
    }

    u64 need = (u64)ow * (u64)oh * 3ull / 2ull;
    if (need == 0 || need > (u64)cap_bytes || need > (u64)stage_bytes) {
        set_err(ERROR_INSUFFICIENT_BUFFER);
        goto out;
    }

    if (!vm_user_ok(dst_va, need, 1) || (ts_va && !vm_user_ok(ts_va, sizeof(u64), 1)) ||
        (w_va && !vm_user_ok(w_va, sizeof(u32), 1)) ||
        (h_va && !vm_user_ok(h_va, sizeof(u32), 1))) {
        set_err(ERROR_NOACCESS);
        goto out;
    }

    memcpy((void *)dst_va, stage, (usize)need);

    if (ts_va) {
        *(u64 *)ts_va = ts_us;
    }

    if (w_va) {
        *(u32 *)w_va = ow;
    }

    if (h_va) {
        *(u32 *)h_va = oh;
    }

    ret = 1;

out:
    if (--s_cap_inflight == 0u) {
        sched_wake(&s_cap_inflight);
    }

    return ret;
}

/* BOOL PetraCaptureAudio(void *user_pcm, DWORD max_frames, DWORD *out_frames) */
u64 PetraCaptureAudio(u64 *a)
{
    u64 dst_va = a[0];
    u32 max_frames = (u32)a[1];
    u64 out_va = a[2];

    if (s_cap_closing || !s_cap_owner || s_cap_owner != g_proc) {
        set_err(ERROR_INVALID_HANDLE);
        return 0;
    }

    if (s_cap_stop_req && g_ticks >= s_cap_stop_deadline) {
        set_err(ERROR_INVALID_HANDLE);
        return 0;
    }

    if (max_frames > 32768u) {
        max_frames = 32768u;
    }

    u64 bytes = (u64)max_frames * 4ull;
    if ((bytes && !vm_user_ok(dst_va, bytes, 1)) ||
        (out_va && !vm_user_ok(out_va, sizeof(u32), 1))) {
        set_err(ERROR_NOACCESS);
        return 0;
    }

    u32 got =
        (s_cap_audio_on && bytes) ? audio_loopback_read(g_proc, (i16 *)dst_va, max_frames) : 0u;

    if (out_va) {
        *(u32 *)out_va = got;
    }

    return 1;
}

/* BOOL PetraCaptureStop(void) */
u64 PetraCaptureStop(u64 *a)
{
    (void)a;

    if (s_cap_closing && s_cap_closing_owner == g_proc) {
        while (s_cap_closing) {
            sched_sleep(&s_cap_closing, 0);
        }
    }

    if (s_cap_owner == g_proc) {
        capture_cleanup(g_proc);
    }

    return 1;
}

/* DWORD PetraCaptureSetState(DWORD active, DWORD elapsed_sec) -> returns taskbar toggle seq */
u64 PetraCaptureSetState(u64 *a)
{
    u32 active = (u32)a[0];
    u32 elapsed = (u32)a[1];
    (void)active;

    /* RECK-3: only the active capture owner may update elapsed_sec while recording;
       no caller can hide the REC pill while capture is active or fake it while idle. */
    if (!s_cap_closing && s_cap_owner != NULL && s_cap_owner == g_proc) {
        return (u64)desktop_set_rec_state(1, elapsed);
    }

    return (u64)desktop_get_rec_toggle_seq();
}
