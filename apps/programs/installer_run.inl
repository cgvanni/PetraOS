/* installer_run.inl -- 5-step install engine, progress reporting, failure
 * diagnosis, and USB log saving for installer.exe.
 */

enum {
    STEP_ERASE = 0,
    STEP_COPY_SYS = 1,
    STEP_COPY_FW = 2,
    STEP_VERIFY = 3,
    STEP_BOOTABLE = 4,
    STEP_COUNT = 5
};

enum { ST_PENDING = 0, ST_ACTIVE = 1, ST_DONE = 2, ST_FAILED = 3 };

typedef struct InstallRunState {
    CRITICAL_SECTION cs;
    int running;
    int finished;
    int succeeded;
    int drive_erased; /* 1 once first destructive write was sent */
    int step_state[STEP_COUNT];
    int failed_step;
    u32 err_code;
    u64 sys_done_bytes;
    u64 sys_total_bytes;
    int pct; /* 0..100 */
    u64 start_ms;
    char eta_text[64];
    char fail_headline[160];
    char fail_meaning[200];
    char drive_label[64];
    char log_buf[16384];
    int log_len;
    PetraInstallDriveAbi target;
    HWND notify_hwnd;
} InstallRunState;

static InstallRunState g_run;

static void run_log(const char *fmt, ...)
{
    char line[320];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 2, fmt, ap);
    va_end(ap);

    if (n < 0) {
        n = 0;
    }

    if (n > (int)sizeof line - 2) {
        n = (int)sizeof line - 2;
    }

    line[n++] = '\n';
    line[n] = 0;

    EnterCriticalSection(&g_run.cs);

    if (g_run.log_len + n < (int)sizeof g_run.log_buf - 1) {
        memcpy(g_run.log_buf + g_run.log_len, line, (size_t)n);
        g_run.log_len += n;
        g_run.log_buf[g_run.log_len] = 0;
    }

    LeaveCriticalSection(&g_run.cs);
}

static void run_notify(void)
{
    if (g_run.notify_hwnd) {
        PostMessageA(g_run.notify_hwnd, WM_APP + 1, 0, 0);
    }
}

static void run_update_pct(int pct)
{
    if (pct < 0) {
        pct = 0;
    }

    if (pct > 100) {
        pct = 100;
    }

    u64 elapsed = GetTickCount64() - g_run.start_ms;
    char eta[64];

    if (pct <= 2 || elapsed < 1500) {
        snprintf(eta, sizeof eta, "%d%%, estimating time left", pct);
    } else if (pct >= 99) {
        snprintf(eta, sizeof eta, "%d%%, finishing up", pct);
    } else {
        u64 rem_ms = (elapsed * (u64)(100 - pct)) / (u64)pct;

        u64 rem_s = (rem_ms + 500) / 1000;
        if (rem_s < 60) {
            snprintf(eta, sizeof eta, "%d%%, less than a minute left", pct);
        } else {
            snprintf(eta, sizeof eta, "%d%%, about %llu minute%s left", pct,
                     (unsigned long long)((rem_s + 30) / 60), ((rem_s + 30) / 60) == 1 ? "" : "s");
        }
    }

    EnterCriticalSection(&g_run.cs);
    g_run.pct = pct;
    snprintf(g_run.eta_text, sizeof g_run.eta_text, "%s", eta);
    LeaveCriticalSection(&g_run.cs);
    run_notify();
}

static void run_set_step(int step, int st)
{
    EnterCriticalSection(&g_run.cs);
    g_run.step_state[step] = st;
    LeaveCriticalSection(&g_run.cs);
    run_notify();
}

/* Record failure details without publishing finished/running yet; the caller
   releases the drive claim and frees all resources first so "Try again" cannot
   race with cleanup. */
static void run_fail(int step, u32 rc, const char *detail)
{
    EnterCriticalSection(&g_run.cs);
    g_run.step_state[step] = ST_FAILED;
    g_run.failed_step = step;
    g_run.err_code = rc;
    g_run.succeeded = 0;

    if (detail && detail[0]) {
        snprintf(g_run.fail_headline, sizeof g_run.fail_headline, "%s", detail);
    } else if (rc == INST_RC_SRC_READ) {
        snprintf(g_run.fail_headline, sizeof g_run.fail_headline,
                 "The USB drive stopped responding while reading installation files.");
    } else if (rc == INST_RC_VERIFY_MISMATCH) {
        snprintf(g_run.fail_headline, sizeof g_run.fail_headline,
                 "A copied file did not match the original on the USB drive.");
    } else {
        const char *what = (step == STEP_ERASE)      ? "while erasing the drive"
                           : (step == STEP_COPY_SYS) ? "while files were being copied"
                           : (step == STEP_COPY_FW)  ? "while firmware was being copied"
                           : (step == STEP_VERIFY)   ? "while checking the copied files"
                                                     : "while making the drive bootable";
        snprintf(g_run.fail_headline, sizeof g_run.fail_headline, "The %s didn't answer %s.",
                 g_run.drive_label, what);
    }

    if (rc == INST_RC_GPT_CLEANUP_FAILED) {
        snprintf(g_run.fail_meaning, sizeof g_run.fail_meaning,
                 "The drive was erased and partition tables may be incomplete. Restarting from it "
                 "may fail. No other drive was changed.");
    } else if (g_run.drive_erased) {
        snprintf(g_run.fail_meaning, sizeof g_run.fail_meaning,
                 "The drive was already erased, so nothing on it can start yet. No other drive was "
                 "changed.");
    } else {
        snprintf(g_run.fail_meaning, sizeof g_run.fail_meaning,
                 "Nothing on the drive was changed. Your existing files were not touched.");
    }

    LeaveCriticalSection(&g_run.cs);

    run_log("FAILED at step %d (rc=%u, erased=%d): %s", step, rc, g_run.drive_erased,
            g_run.fail_headline);
}

static void fw_copy_cb(u64 done, u64 total, void *ctx)
{
    (void)ctx;
    int sub = total ? (int)(done * 15ull / total) : 15;
    run_update_pct(55 + sub);
}

static void fw_verify_cb(u64 done, u64 total, void *ctx)
{
    (void)ctx;
    int sub = total ? (int)(done * 6ull / total) : 6;
    run_update_pct(84 + sub);
}

static const char *install_err_name(u32 rc)
{
    switch (rc) {
    case PETRA_INST_OK: return "ok";
    case PETRA_INST_ERR_DENIED: return "access denied";
    case PETRA_INST_ERR_BOOT_DISK: return "refused boot disk";
    case PETRA_INST_ERR_MOUNTED: return "refused mounted drive";
    case PETRA_INST_ERR_CHANGED: return "drive changed or disconnected";
    case PETRA_INST_ERR_TOO_SMALL: return "drive too small";
    case PETRA_INST_ERR_BAD_SECTOR: return "unsupported sector size (not 512B)";
    case PETRA_INST_ERR_BOUNDS: return "out of bounds";
    case PETRA_INST_ERR_IO: return "disk I/O or verification error";
    case PETRA_INST_ERR_BUSY: return "another install is in progress";
    case PETRA_INST_ERR_INVAL: return "invalid parameter";
    }
    return "unknown error";
}

/* Execute the full 5-step install synchronously (called from worker thread or --headless). */
static int execute_install_sync(const char *sys_img_path, const char *bootsel_path,
                                const char *ver_str)
{
    int claimed = 0;
    u8 *buf1 = NULL, *buf2 = NULL, *bootsel_buf = NULL;
    u32 bootsel_len = 0;
    HANDLE hf_sys = INVALID_HANDLE_VALUE;
    ExPlan ex;
    memset(&ex, 0, sizeof ex);

    const u64 chunk_secs = INST_IO_CHUNK / INST_SECTOR;
    InstallLayout ly;
    u32 rc = PETRA_INST_OK;

    run_log("Starting PetraOS %s install onto %s (%s, %llu sectors)", ver_str, g_run.target.name,
            g_run.target.model, (unsigned long long)g_run.target.nblocks);

    /* Validate source files on USB BEFORE claiming or touching the target drive. */
    hf_sys = CreateFileA(sys_img_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (hf_sys == INVALID_HANDLE_VALUE) {
        run_fail(STEP_ERASE, PETRA_INST_ERR_IO,
                 "The system image could not be found on this USB drive.");
        goto done;
    }

    LARGE_INTEGER sys_li;

    if (!GetFileSizeEx(hf_sys, &sys_li) || sys_li.QuadPart <= 0 ||
        (u64)sys_li.QuadPart > (PETRA_SYS_PART_MB << 20) ||
        ((u64)sys_li.QuadPart % INST_SECTOR) != 0) {
        run_fail(STEP_ERASE, PETRA_INST_ERR_INVAL,
                 "The system image on this USB drive is invalid or damaged.");
        goto done;
    }

    u64 sys_bytes = (u64)sys_li.QuadPart;
    EnterCriticalSection(&g_run.cs);
    g_run.sys_total_bytes = sys_bytes;
    g_run.sys_done_bytes = 0;
    LeaveCriticalSection(&g_run.cs);

    HANDLE hf_bs =
        CreateFileA(bootsel_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (hf_bs == INVALID_HANDLE_VALUE) {
        run_fail(STEP_ERASE, PETRA_INST_ERR_IO,
                 "The boot selector file could not be found on this USB drive.");
        goto done;
    }

    DWORD bs_sz = GetFileSize(hf_bs, NULL);
    if (bs_sz == INVALID_FILE_SIZE || bs_sz < 512 || bs_sz > (2u << 20)) {
        CloseHandle(hf_bs);
        run_fail(STEP_ERASE, PETRA_INST_ERR_INVAL,
                 "The boot selector file on this USB drive is invalid.");
        goto done;
    }

    bootsel_buf = (u8 *)malloc(bs_sz);

    DWORD bs_got = 0;
    if (!bootsel_buf || !ReadFile(hf_bs, bootsel_buf, bs_sz, &bs_got, NULL) || bs_got != bs_sz) {
        CloseHandle(hf_bs);
        run_fail(STEP_ERASE, PETRA_INST_ERR_IO,
                 "Could not read the boot selector from this USB drive.");
        goto done;
    }

    CloseHandle(hf_bs);
    bootsel_len = bs_sz;

    if (!compute_install_layout(g_run.target.nblocks, &ly)) {
        run_fail(STEP_ERASE, PETRA_INST_ERR_TOO_SMALL,
                 "This drive is too small to install PetraOS.");
        goto done;
    }

    /* Plan C: exFAT and verify all USB firmware/licence source files BEFORE
       claiming or erasing the target drive. */
    char bad_src[260];

    if (!exfat_prepare_plan(&ex, ly.data_start, ly.data_lbas, bad_src, sizeof bad_src)) {
        char msg[200];

        if (bad_src[0]) {
            snprintf(msg, sizeof msg, "Could not read a required file from the USB drive (%s).",
                     bad_src);
        } else {
            snprintf(msg, sizeof msg,
                     "Could not lay out the C: volume (not enough space or files unreadable).");
        }

        run_fail(STEP_ERASE, INST_RC_SRC_READ, msg);
        goto done;
    }

    buf1 = (u8 *)malloc(INST_IO_CHUNK);

    buf2 = (u8 *)malloc(INST_IO_CHUNK);
    if (!buf1 || !buf2) {
        run_fail(STEP_ERASE, PETRA_INST_ERR_IO, "Not enough memory to run the installer.");
        goto done;
    }

    /* ---------------- STEP 1: Claim & erase old tables/headers ---------------- */
    run_set_step(STEP_ERASE, ST_ACTIVE);
    run_update_pct(2);

    PetraInstallClaimAbi claim;
    memset(&claim, 0, sizeof claim);
    claim.disk_idx = g_run.target.disk_idx;
    claim.block_size = g_run.target.block_size;
    claim.sig_crc = g_run.target.sig_crc;
    claim.gen = g_run.target.gen;
    claim.nblocks = g_run.target.nblocks;

    rc = g_fn_claim(&claim);
    if (rc != PETRA_INST_OK) {
        char msg[160];

        if (rc == PETRA_INST_ERR_CHANGED) {
            snprintf(msg, sizeof msg, "The %s changed after you chose it. Please choose it again.",
                     g_run.drive_label);
        } else {
            snprintf(msg, sizeof msg, "Could not claim the %s (%s).", g_run.drive_label,
                     install_err_name(rc));
        }

        run_fail(STEP_ERASE, rc, msg);
        goto done;
    }

    claimed = 1;
    run_log("Claimed %s (gen=%llu)", g_run.target.name, (unsigned long long)claim.gen);

    /* First destructive write: mark drive_erased truthfully from this point on. */
    EnterCriticalSection(&g_run.cs);
    g_run.drive_erased = 1;
    LeaveCriticalSection(&g_run.cs);

    /* Zero primary MBR/GPT (first 1 MiB), backup GPT (last 1 MiB), and first 64 KB
       of Boot, State, System A, System B, and C:. Drive stays unbootable until Step 5. */
    rc = raw_zero_range(0, INST_ALIGN_LBAS, buf1, chunk_secs);
    if (rc == PETRA_INST_OK) {
        rc = raw_zero_range(ly.total_lbas - INST_ALIGN_LBAS, INST_ALIGN_LBAS, buf1, chunk_secs);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_zero_range(ly.boot_start, 128, buf1, chunk_secs);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_zero_range(ly.state_start, 128, buf1, chunk_secs);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_zero_range(ly.sys_a_start, 128, buf1, chunk_secs);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_zero_range(ly.sys_b_start, 128, buf1, chunk_secs);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_zero_range(ly.data_start, 128, buf1, chunk_secs);
    }

    if (rc == PETRA_INST_OK) {
        rc = g_fn_flush();
    }

    if (rc != PETRA_INST_OK) {
        run_fail(STEP_ERASE, rc, NULL);
        goto done;
    }

    run_set_step(STEP_ERASE, ST_DONE);
    run_update_pct(10);
    run_log("Step 1 complete: old partition tables and headers erased");

    /* ---------------- STEP 2: Copy the system (System A) ---------------- */
    run_set_step(STEP_COPY_SYS, ST_ACTIVE);
    {
        u64 lba = ly.sys_a_start;
        u64 done = 0;
        while (done < sys_bytes) {
            u64 rem = sys_bytes - done;
            DWORD want = (DWORD)(rem > INST_IO_CHUNK ? INST_IO_CHUNK : rem);

            DWORD got = 0;
            if (!ReadFile(hf_sys, buf1, want, &got, NULL) || got != want) {
                run_fail(STEP_COPY_SYS, PETRA_INST_ERR_IO,
                         "The USB drive stopped responding while copying the system.");
                goto done;
            }

            rc = raw_write_all(lba, buf1, want / INST_SECTOR);
            if (rc != PETRA_INST_OK) {
                run_fail(STEP_COPY_SYS, rc, NULL);
                goto done;
            }

            lba += want / INST_SECTOR;
            done += want;
            EnterCriticalSection(&g_run.cs);
            g_run.sys_done_bytes = done;
            LeaveCriticalSection(&g_run.cs);
            run_update_pct(10 + (int)(done * 45ull / sys_bytes));
        }

        rc = g_fn_flush();
        if (rc != PETRA_INST_OK) {
            run_fail(STEP_COPY_SYS, rc, NULL);
            goto done;
        }
    }
    run_set_step(STEP_COPY_SYS, ST_DONE);
    run_update_pct(55);
    run_log("Step 2 complete: copied %llu MB system image to System A",
            (unsigned long long)(sys_bytes >> 20));

    /* ---------------- STEP 3: Build C: exFAT & copy firmware ---------------- */
    run_set_step(STEP_COPY_FW, ST_ACTIVE);
    run_log("Step 3: exFAT C: cluster=%u B, %u clusters, %d entries, %llu KB firmware/licences",
            ex.clus_bytes, ex.cc, ex.nnodes, (unsigned long long)(ex.total_file_bytes >> 10));
    {
        char fpath[260];

        rc = exfat_write_volume(&ex, buf1, chunk_secs, fw_copy_cb, NULL, fpath, sizeof fpath);
        if (rc != PETRA_INST_OK) {
            if (fpath[0]) {
                run_log("Step 3 failed on file: %s (rc=%u)", fpath, rc);
            }

            run_fail(STEP_COPY_FW, rc, NULL);
            goto done;
        }
    }
    run_set_step(STEP_COPY_FW, ST_DONE);
    run_update_pct(70);
    run_log("Step 3 complete: C: exFAT formatted and firmware/licences copied");

    /* ---------------- STEP 4: Read back and check every copied file ---------------- */
    run_set_step(STEP_VERIFY, ST_ACTIVE);
    {
        LARGE_INTEGER zero = {0};
        if (!SetFilePointerEx(hf_sys, zero, NULL, FILE_BEGIN)) {
            run_fail(STEP_VERIFY, INST_RC_SRC_READ, "Could not rewind the system image on USB.");
            goto done;
        }

        u64 lba = ly.sys_a_start;
        u64 done = 0;
        while (done < sys_bytes) {
            u64 rem = sys_bytes - done;
            DWORD want = (DWORD)(rem > INST_IO_CHUNK ? INST_IO_CHUNK : rem);

            DWORD got = 0;
            if (!ReadFile(hf_sys, buf1, want, &got, NULL) || got != want) {
                run_fail(STEP_VERIFY, INST_RC_SRC_READ,
                         "The USB drive stopped responding while checking the system.");
                goto done;
            }

            rc = raw_verify_buf(lba, buf1, want / INST_SECTOR, buf2, chunk_secs);
            if (rc != PETRA_INST_OK) {
                run_fail(STEP_VERIFY, rc,
                         rc == INST_RC_VERIFY_MISMATCH
                             ? "A copied system file did not match the original on the USB drive."
                             : NULL);
                goto done;
            }

            lba += want / INST_SECTOR;
            done += want;
            run_update_pct(70 + (int)(done * 14ull / sys_bytes));
        }
        char fpath[260];

        rc = exfat_verify_volume(&ex, buf1, buf2, chunk_secs, fw_verify_cb, NULL, fpath,
                                 sizeof fpath);
        if (rc != PETRA_INST_OK) {
            if (fpath[0]) {
                run_log("Step 4 failed on file: %s (rc=%u)", fpath, rc);
            }

            run_fail(STEP_VERIFY, rc, NULL);
            goto done;
        }
    }
    run_set_step(STEP_VERIFY, ST_DONE);
    run_update_pct(90);
    run_log("Step 4 complete: byte-for-byte readback check passed for System A and C:");

    /* ---------------- STEP 5: Make the drive bootable LAST ---------------- */
    run_set_step(STEP_BOOTABLE, ST_ACTIVE);

    rc = write_and_verify_boot_esp(&ly, bootsel_buf, bootsel_len, buf1, chunk_secs);
    if (rc != PETRA_INST_OK) {
        run_fail(STEP_BOOTABLE, rc, NULL);
        goto done;
    }

    run_update_pct(95);

    rc = write_and_verify_state(&ly, ver_str, buf1, chunk_secs);
    if (rc != PETRA_INST_OK) {
        run_fail(STEP_BOOTABLE, rc, NULL);
        goto done;
    }

    run_update_pct(98);

    rc = write_and_verify_gpt(&ly, buf1, chunk_secs);
    if (rc != PETRA_INST_OK) {
        run_fail(STEP_BOOTABLE, rc, NULL);
        goto done;
    }

    run_set_step(STEP_BOOTABLE, ST_DONE);
    run_update_pct(100);
    run_log("Step 5 complete: Boot ESP, dual-copy State, and GPT written and verified");

    EnterCriticalSection(&g_run.cs);
    g_run.succeeded = 1;
    LeaveCriticalSection(&g_run.cs);

done:
    if (claimed) {
        g_fn_release();
    }

    exfat_free_plan(&ex);

    if (hf_sys != INVALID_HANDLE_VALUE) {
        CloseHandle(hf_sys);
    }

    if (bootsel_buf) {
        free(bootsel_buf);
    }

    if (buf1) {
        free(buf1);
    }

    if (buf2) {
        free(buf2);
    }

    /* Publish finished AFTER claim release and resource cleanup so "Try again"
       can never race with the previous worker. */
    EnterCriticalSection(&g_run.cs);
    g_run.finished = 1;
    g_run.running = 0;
    int ok_ret = g_run.succeeded;
    u32 err_ret = g_run.err_code;
    LeaveCriticalSection(&g_run.cs);
    run_notify();
    return ok_ret ? 0 : (int)(err_ret ? err_ret : 1);
}

static int save_install_log_to_usb(char *out_path, size_t out_cap)
{
    const char *path = "C:\\PetraOS-install.log";

    if (out_path && out_cap) {
        snprintf(out_path, out_cap, "%s", path);
    }

    HANDLE hf =
        CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        return 0;
    }

    DWORD wr = 0;
    const char *hdr = "=== PetraOS Installer Log ===\r\n";
    WriteFile(hf, hdr, (DWORD)strlen(hdr), &wr, NULL);

    EnterCriticalSection(&g_run.cs);

    if (g_run.log_len > 0) {
        WriteFile(hf, g_run.log_buf, (DWORD)g_run.log_len, &wr, NULL);
    }

    LeaveCriticalSection(&g_run.cs);

    const char *dhdr = "\r\n=== Kernel dmesg ===\r\n";
    WriteFile(hf, dhdr, (DWORD)strlen(dhdr), &wr, NULL);

    if (g_fn_dmesg) {
        char *dm = (char *)malloc(32768);
        if (dm) {
            ULONGLONG n = g_fn_dmesg(dm, 32768);
            if (n != (ULONGLONG)-1 && n > 0) {
                WriteFile(hf, dm, (DWORD)n, &wr, NULL);
            }

            free(dm);
        }
    }

    FlushFileBuffers(hf);
    CloseHandle(hf);
    return 1;
}
