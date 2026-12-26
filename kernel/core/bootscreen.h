/* bootscreen.h -- the picture on the screen while boot.c loads the boot files.
 *
 * Used before mm_init() and before ExitBootServices: nothing here allocates
 * memory or calls the firmware. boot.c supplies the memory and reads the keys.
 */
#pragma once
#include "kernel.h"

/* 1: boot.c showed the boot screen, and its background, which is the desktop
   wallpaper, is still on the framebuffer. con_init() then draws no text there. */
extern int g_boot_screen;

/* Bytes bootscreen_begin() needs in mem, or 0 if the desktop cannot run in
   the display mode of g_boot (then the loader prints text instead). */
u64  bootscreen_memory(void);
void bootscreen_begin(void *mem);
int  bootscreen_details(void);                      /* 1: the list of files is shown */

/* These do nothing if the boot screen is not shown. */
/* What will be loaded, and from which folder ("\\PETRAOS" or "\\"). */
void bootscreen_total(const char *folder, u32 files, u64 bytes);
void bootscreen_file(const char *name, u64 size);   /* starts reading this file */
void bootscreen_read(u64 bytes);                    /* this many more bytes of it are read */
void bootscreen_loaded(void);                       /* it is complete */
/* The file being read, or name if there is none, is left out: "<name> <why>". */
void bootscreen_skip(const char *name, const char *why);
void bootscreen_toggle_details(void);
void bootscreen_done(void);                         /* everything is loaded */
void bootscreen_fade(u32 level);                    /* 255: all visible, 0: the wallpaper only */
/* PetraOS cannot start: what to tell the user, and the message with its status code. */
void bootscreen_fail(const char *text, const char *code);
