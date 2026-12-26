/* dev.h -- opt-in LAN development and remote test mode (dev on / dev off).
 *
 * Off by default at boot: no socket is open and no background thread runs
 * until the user runs "dev on" at the local console. Every TCP connection
 * authenticates with HMAC-SHA256 challenge-response before any operation.
 */
#pragma once
#include "kernel.h"

#define DEV_DEFAULT_PORT 7777u
#define DEV_PROTO_VER    1u
#define DEV_MAGIC        0x56454450u    /* "PDEV" little-endian */
#define DEV_MAX_FRAME    32768u         /* max payload per protocol frame */

/* Protocol opcodes (shared with tools/dev_client.py). */
enum {
    DEV_OP_CHALLENGE = 0x01,    /* S->C: flags=proto_ver, 16-byte nonce */
    DEV_OP_AUTH      = 0x02,    /* C->S: 32-byte HMAC-SHA256(key, nonce) */
    DEV_OP_OK        = 0x03,    /* S->C: command succeeded, optional payload */
    DEV_OP_ERR       = 0x04,    /* S->C: UTF-8 error text */
    DEV_OP_DATA      = 0x05,    /* bidirectional raw data chunk */

    DEV_OP_PING      = 0x10,    /* C->S: status query */
    DEV_OP_PUT_BEGIN = 0x11,    /* C->S: u64 size, u8 sha256[32], char path[] (C:\ only) */
    DEV_OP_PUT_END   = 0x12,    /* C->S: finalize upload, verify SHA-256, rename */
    DEV_OP_GET       = 0x13,    /* C->S: char path[] (read-only C:/X:/W:) */

    DEV_OP_EXEC      = 0x20,    /* C->S: char cmdline[] */
    DEV_OP_ABORT     = 0x21,    /* C->S: interrupt running EXEC (Ctrl+C) */
    DEV_OP_OUTPUT    = 0x22,    /* S->C: streamed console output chunk */
    DEV_OP_EXEC_DONE = 0x23,    /* S->C: u32 exit_code */

    DEV_OP_SCREEN    = 0x30,    /* C->S: encode live desktop PNG -> DATA + OK(w,h,sz,sha) */
    DEV_OP_WM        = 0x31,    /* C->S: structured window list */
    DEV_OP_INPUT     = 0x32,    /* C->S: synthetic mouse/keyboard event */

    DEV_OP_RELOAD    = 0x40,    /* C->S: hot kernel reload (kexec) from path on C: */
};

#define DEV_RELOAD_KEEP_DEV     0x01u   /* resume Dev Mode with same key/port after reload */
#define DEV_RELOAD_OVERLAY_BOOT 0x02u   /* overlay files in C:\boot\ onto X: RAM disk */

/* Input sub-commands inside DEV_OP_INPUT payload[0]. */
enum {
    DEV_IN_MOUSE_MOVE  = 1,     /* i32 x, i32 y */
    DEV_IN_MOUSE_CLICK = 2,     /* i32 x, i32 y, u8 button (0=L,1=R,2=M), u8 count (1..2) */
    DEV_IN_MOUSE_BTN   = 3,     /* i32 x, i32 y, u8 buttons_mask (bit 0=L,1=R,2=M) */
    DEV_IN_MOUSE_WHEEL = 4,     /* i32 x, i32 y, i16 delta */
    DEV_IN_KEY         = 5,     /* u8 vk, u8 ch, u8 action (0=up,1=down,2=tap), u8 mods */
    DEV_IN_TEXT        = 6,     /* u16 len, u8 ascii[len] */
};

typedef struct DevHdr {
    u32 magic;
    u16 op;
    u16 flags;
    u32 seq;
    u32 len;
} DevHdr;

typedef char dev_hdr_size_assert[(sizeof(DevHdr) == 16) ? 1 : -1];

/* Exit code of an EXEC in which the shell refused at least one line (a script
   line, for example) because of the policy for remote commands. */
#define DEV_EXIT_BLOCKED 126u

void dev_cmd(const char *args);     /* shell command "dev [on|off|status|key]" */
int  dev_is_on(void);               /* 1 while Dev Mode listener is active */
int  dev_allow_hw(void);            /* 1 if Dev Mode runs with --allow-hw */
/* Input injected by DEV_OP_INPUT. The shell and the desktop use these to tell
   a line or a menu choice that a remote client may have made from one the user made. */
u32  dev_inject_seq(void);          /* number of injected events so far */
int  dev_injected_within(u64 ticks);/* 1 if one was injected in the last `ticks` timer ticks */
void dev_note_inject(void);         /* mark synthetic/agent input for shell remote-input policy */

/* kmain.c: the policy for shell lines that a remote client caused. NULL if the
   line may run, else the reason. local = 1 for a line typed at a console after
   injected input (there "dev off" and "dev status" stay allowed), 0 for EXEC. */
const char *shell_remote_reject(const char *line, int local);
void dev_request_stop(void);        /* non-blocking stop signal (safe from WM thread) */
void dev_stop(void);                /* stop Dev Mode and wait for listener exit */
void dev_status_text(char *out, usize cap);
void dev_fill_kexec(BootInfo *bi);  /* copy active Dev Mode session into kexec BootInfo */
void dev_resume_kexec(void);        /* re-arm Dev Mode after kexec if preserved in g_boot */
