/* boot.c -- UEFI entry point. Picks a GOP framebuffer, shows the boot screen
   (bootscreen.c), loads every root-directory file of the boot volume into
   RAM, fetches the memory map, exits boot services and enters kmain() on the kernel boot stack.
   Everything it leaves for the kernel (g_boot, file data, the memory map) is below 4 GB and in
   EfiLoaderCode/EfiLoaderData memory, which mm_init() keeps. */
#include "kernel.h"
#include "efi.h"
#include "pe.h"
#include "bootscreen.h"

#define BELOW_4GB     0xFFFFFFFFull /* AllocateMaxAddress limit     */
#define MAX_FILE_SIZE (64ull << 20)
#define READ_CHUNK    (1ull << 20)   /* bytes per Read() call        */
#define MAX_SUB_BYTES (256ull << 20) /* all files in folders together */
#define MAX_DEPTH     8              /* folder levels below the root  */
#define DIR_BUF_SIZE  1024           /* FAT names <= 255 chars: 80 + 512 bytes */
#define FB_MAX_W      3840
#define FB_MAX_H      2160
#define MMAP_SLACK    2 /* extra pages (~80+ descriptors) */
#define EXIT_ATTEMPTS 8
#define NO_MODE       0xFFFFFFFFu

BootInfo g_boot;

static EFI_SYSTEM_TABLE *g_st;
static EFI_BOOT_SERVICES *g_bs;

static const EFI_GUID g_loaded_image_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static const EFI_GUID g_devpath_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
static const EFI_GUID g_sfs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
static const EFI_GUID g_gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
/* Configuration table entries: ACPI 2.0+ (XSDT) and ACPI 1.0 (RSDT) root pointers. */
static const EFI_GUID g_acpi2_guid = {
    0x8868E871, 0xE4F1, 0x11D3, {0xBC, 0x22, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81}};
static const EFI_GUID g_acpi1_guid = {
    0xEB9D2D30, 0x2D88, 0x11D3, {0x9A, 0x16, 0x00, 0x90, 0x27, 0x3F, 0xC1, 0x4D}};

/* ------------------------------------------------------------ console */

/* Text output of the firmware. It would be drawn over the boot screen, so
   there is none while that is shown. */
static void print(const CHAR16 *s)
{
    if (g_boot_screen) {
        return;
    }

    g_st->ConOut->OutputString(g_st->ConOut, s);
}

static void print_num(u64 v, u32 base)
{
    CHAR16 buf[24];
    int i = ARRAY_LEN(buf) - 1;
    buf[i] = 0;
    do {
        buf[--i] = L"0123456789ABCDEF"[v % base];
        v /= base;
    } while (v);
    print(buf + i);
}

/* Print "<msg> (status 0x...)" and return the status. */
static EFI_STATUS report(const CHAR16 *msg, EFI_STATUS s)
{
    print(msg);
    print(L" (status 0x");
    print_num(s, 16);
    print(L")\r\n");
    return s;
}

/* Allocate pages of EfiLoaderData entirely below 4 GB. */
static EFI_STATUS alloc_low(u64 pages, EFI_PHYSICAL_ADDRESS *addr)
{
    *addr = BELOW_4GB;
    return g_bs->AllocatePages(AllocateMaxAddress, EfiLoaderData, pages, addr);
}

/* Copy a UEFI file name to ASCII; anything else becomes '?'. */
static void ascii_name(char *out, const CHAR16 *in)
{
    u32 i;
    for (i = 0; i < MAX_NAME - 1 && in[i]; i++) {
        out[i] = (in[i] >= 0x20 && in[i] < 0x7F) ? (char)in[i] : '?';
    }
    out[i] = 0;
}

/* -------------------------------------------------------- boot screen */

static EFI_PHYSICAL_ADDRESS s_screen_mem; /* what bootscreen.c draws in, 0 = none */
static u64 s_screen_pages;

/* The next key pressed, or 0 if there is none. */
static int read_key(EFI_INPUT_KEY *key)
{
    return g_st->ConIn && !EFI_ERROR(g_st->ConIn->ReadKeyStroke(g_st->ConIn, key));
}

/* Show the boot screen if there is a framebuffer and enough memory. */
static void screen_begin(void)
{
    EFI_INPUT_KEY key;
    u64 size = bootscreen_memory();

    s_screen_pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (!size || EFI_ERROR(g_bs->AllocatePages(AllocateAnyPages, EfiLoaderData, s_screen_pages,
                                               &s_screen_mem))) {
        s_screen_mem = 0;
        return;
    }

    /* Keys pressed earlier, for example to open the firmware's boot menu. */
    for (int i = 0; i < 64 && read_key(&key); i++) {
    }
    bootscreen_begin((void *)(usize)s_screen_mem);
}

/* Esc switches between the ring and the list of files. */
static void screen_keys(void)
{
    EFI_INPUT_KEY key;

    if (g_boot_screen && read_key(&key) && key.ScanCode == SCAN_ESC) {
        bootscreen_toggle_details();
    }
}

/* Everything is loaded: fade to the wallpaper. If the list of files is open,
   the text of the kernel follows instead, until the desktop starts. */
static void screen_end(void)
{
    if (!g_boot_screen) {
        return;
    }

    bootscreen_done();

    if (bootscreen_details()) {
        g_boot_screen = 0;
        return;
    }

    for (int level = 224; level >= 0; level -= 32) {
        bootscreen_fade((u32)level);
        g_bs->Stall(30000);
    }
}

static void screen_free(void)
{
    if (s_screen_mem) {
        g_bs->FreePages(s_screen_mem, s_screen_pages);
    }

    s_screen_mem = 0;
}

/* PetraOS cannot start: show `text` and "<msg> (status 0x...)" on the boot
   screen until a key is pressed, or print the message if it is not shown.
   Returns the status, which goes back to the firmware. */
static EFI_STATUS fatal(const char *text, const CHAR16 *msg, EFI_STATUS s)
{
    if (g_boot_screen) {
        char name[MAX_NAME], code[MAX_NAME + 40];
        EFI_INPUT_KEY key;
        ascii_name(name, msg);
        ksnprintf(code, sizeof code, "%s (status 0x%llX)", name, s);
        bootscreen_fail(text, code);
        for (;;) {
            if (read_key(&key)) {
                if (key.UnicodeChar == '\r') {
                    g_st->RuntimeServices->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
                }

                if (key.ScanCode == SCAN_ESC) {
                    break;
                }
            } else {
                g_bs->Stall(20000);
            }
        }
        g_boot_screen = 0;
    }

    screen_free();
    print(L"ERROR: ");
    return report(msg, s);
}

/* -------------------------------------------------------------- files */

static int name_is(const CHAR16 *a, const char *b)
{
    for (; *b; a++, b++) {
        if ((*a >= 'a' && *a <= 'z' ? *a - 32 : *a) != (CHAR16)*b) {
            return 0;
        }
    }
    return *a == 0;
}

/* Read one regular file of the open directory `root` into *bf. Returns 1;
   a file that cannot be read is skipped with a message and gives 0.
   folder: name of the folder it is in, or NULL for the root. Without the boot
   screen, only files of the root get a line of text. */
static int load_file(EFI_FILE_PROTOCOL *root, EFI_FILE_INFO *info, BootFile *bf, const char *folder)
{
    EFI_FILE_PROTOCOL *f;
    EFI_PHYSICAL_ADDRESS addr = 0;
    u64 size = info->FileSize;
    u64 pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    u64 done = 0;
    char label[2 * MAX_NAME];

    ascii_name(bf->name, info->FileName);
    ksnprintf(label, sizeof label, "%s%s%s", folder ? folder : "", folder ? "\\" : "", bf->name);
    bootscreen_file(label, size);

    EFI_STATUS s = root->Open(root, &f, info->FileName, EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR(s)) {
        s = alloc_low(pages, &addr);
        if (!EFI_ERROR(s)) {
            while (done < size) {
                UINTN n = size - done < READ_CHUNK ? size - done : READ_CHUNK;

                s = f->Read(f, &n, (u8 *)(usize)addr + done);
                if (!EFI_ERROR(s) && n == 0) {
                    s = EFI_DEVICE_ERROR; /* file shorter than reported */
                }

                if (EFI_ERROR(s)) {
                    break;
                }

                done += n;
                bootscreen_read(n);
                screen_keys();
            }

            if (EFI_ERROR(s)) {
                g_bs->FreePages(addr, pages);
            }
        }

        f->Close(f);
    }

    if (EFI_ERROR(s)) {
        print(L"  skipped ");
        print(info->FileName);
        report(L": read error", s);
        bootscreen_skip(label, "could not be read");
        return 0;
    }

    bootscreen_loaded();
    bf->data = (u8 *)(usize)addr;
    bf->size = size;

    if (folder) {
        return 1;
    }

    print(L"  ");
    print(info->FileName);
    print(L" (");
    print_num(size, 10);
    print(L" bytes)\r\n");
    return 1;
}

static u64 s_dirbuf[DIR_BUF_SIZE / sizeof(u64)]; /* one directory entry; u64: 8-byte aligned */
static u64 s_sub_bytes;                          /* bytes loaded from folders so far */
static int s_sub_full;                           /* a folder limit was reached: load no more */

/* Load the folder `name` of the open directory `parent` and the folders in
   it: every regular file goes to g_boot.sub[], every folder to g_boot.dirs[].
   parent_id: 0 = the root, else index in g_boot.dirs[] plus 1. Files are
   not listed on the screen; the caller prints a count. A folder that would
   exceed a limit (MAX_DIRS, MAX_SUBFILES, MAX_SUB_BYTES, MAX_DEPTH) ends the
   loading of folders with a message; what was loaded stays. */
static void load_dir(EFI_FILE_PROTOCOL *parent, const CHAR16 *name, u32 parent_id, int depth)
{
    EFI_FILE_INFO *info = (EFI_FILE_INFO *)s_dirbuf;
    EFI_FILE_PROTOCOL *dir;
    const CHAR16 *why = NULL;
    char label[MAX_NAME];

    if (depth > MAX_DEPTH) {
        why = L": folders nested deeper than 8 levels are not loaded\r\n";
    } else if (g_boot.ndirs == MAX_DIRS) {
        why = L": folder limit (64) reached, loading no more folders\r\n";
    }

    if (why) {
        print(L"  skipped folder ");
        print(name);
        print(why);
        ascii_name(label, name);
        bootscreen_skip(label,
                        depth > MAX_DEPTH ? "is nested too deep" : "exceeds the folder limit");
        s_sub_full = g_boot.ndirs == MAX_DIRS;
        return;
    }

    if (EFI_ERROR(parent->Open(parent, &dir, (CHAR16 *)name, EFI_FILE_MODE_READ, 0))) {
        print(L"  skipped folder ");
        print(name);
        print(L": cannot be opened\r\n");
        ascii_name(label, name);
        bootscreen_skip(label, "could not be opened");
        return;
    }

    u32 id = ++g_boot.ndirs; /* index + 1 */
    ascii_name(g_boot.dirs[id - 1].name, name);
    g_boot.dirs[id - 1].parent = parent_id;

    while (!s_sub_full) {
        UINTN n = sizeof s_dirbuf;

        EFI_STATUS s = dir->Read(dir, &n, info);
        if (EFI_ERROR(s) || n == 0) { /* error (too large an entry included) or the end */
            break;
        }

        if (info->Attribute & EFI_FILE_DIRECTORY) {
            if (!name_is(info->FileName, ".") && !name_is(info->FileName, "..")) {
                load_dir(dir, info->FileName, id, depth + 1); /* overwrites *info */
            }

            continue;
        }

        if (info->FileSize == 0 || info->FileSize > MAX_FILE_SIZE) {
            continue;
        }

        if (g_boot.nsub == MAX_SUBFILES || s_sub_bytes + info->FileSize > MAX_SUB_BYTES) {
            print(g_boot.nsub == MAX_SUBFILES ? L"  limit of 448 files in folders reached"
                                              : L"  limit of 256 MB in folders reached");
            print(L", loading no more of them\r\n");
            bootscreen_skip("Further files in folders", "exceed the limit");
            s_sub_full = 1;
            break;
        }

        u64 size = info->FileSize;

        if (load_file(dir, info, &g_boot.sub[g_boot.nsub], g_boot.dirs[id - 1].name)) {
            g_boot.sub_dir[g_boot.nsub++] = (u16)id;
            s_sub_bytes += size;
        }
    }
    dir->Close(dir);
}

/* Folders of the root that are not loaded: "." and "..", the firmware's EFI
   folder (it holds this kernel), and names Windows keeps for itself on a volume. */
static int skip_root_folder(const CHAR16 *fn)
{
    return fn[0] == '.' || fn[0] == '$' || name_is(fn, "EFI") ||
           name_is(fn, "SYSTEM VOLUME INFORMATION");
}

/* Count the files load_files() will load from the open directory `dir` and
   the folders in it, and their bytes. depth: 0 = the root. Closes dir. */
static void count_files(EFI_FILE_PROTOCOL *dir, int depth, u32 *files, u64 *bytes)
{
    EFI_FILE_INFO *info = (EFI_FILE_INFO *)s_dirbuf;
    for (;;) {
        EFI_FILE_PROTOCOL *sub;
        const CHAR16 *fn = info->FileName;

        UINTN n = sizeof s_dirbuf;
        if (EFI_ERROR(dir->Read(dir, &n, info)) || n == 0) {
            break;
        }

        if (info->Attribute & EFI_FILE_DIRECTORY) {
            if (depth == MAX_DEPTH || name_is(fn, ".") || name_is(fn, "..") ||
                (!depth && skip_root_folder(fn))) {
                continue;
            }

            if (!EFI_ERROR(dir->Open(dir, &sub, info->FileName, EFI_FILE_MODE_READ, 0))) {
                count_files(sub, depth + 1, files, bytes); /* overwrites *info */
            }
        } else if (info->FileSize && info->FileSize <= MAX_FILE_SIZE) {
            ++*files;
            *bytes += info->FileSize;
        }
    }
    dir->Close(dir);
}

/* Load every regular file in the root directory of the boot volume, then
   the folders in it with everything below them. The root is the folder
   \PETRAOS if there is one, else the volume root. */
static EFI_STATUS load_files(EFI_HANDLE device)
{
    EFI_FILE_INFO *info = (EFI_FILE_INFO *)s_dirbuf;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
    EFI_FILE_PROTOCOL *root, *dir = NULL;
    int root_full = 0;
    char label[MAX_NAME];

    EFI_STATUS s = g_bs->HandleProtocol(device, &g_sfs_guid, (void **)&fs);
    if (EFI_ERROR(s)) {
        return fatal(
            "The boot drive could not be opened. Check that it is connected, then restart the PC.",
            L"boot device has no file system protocol", s);
    }

    s = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(s)) {
        return fatal(
            "The boot drive could not be opened. Check that it is connected, then restart the PC.",
            L"cannot open the boot volume", s);
    }

    /* Prefer a \PETRAOS\ subfolder if present so shared USB sticks stay clean;
       otherwise scan the volume root directory as before. */
    EFI_FILE_PROTOCOL *scan = root;

    if (!EFI_ERROR(root->Open(root, &dir, L"PETRAOS", EFI_FILE_MODE_READ, 0))) {
        scan = dir;
        print(L"Loading files from \\PETRAOS\\:\r\n");
    } else {
        print(L"Loading files from the boot volume:\r\n");
    }

    if (g_boot_screen) {
        /* A second handle: the position of `scan` stays at the first entry. */
        EFI_FILE_PROTOCOL *again;
        u32 files = 0;
        u64 bytes = 0;

        if (!EFI_ERROR(
                root->Open(root, &again, dir ? L"\\PETRAOS" : L"\\", EFI_FILE_MODE_READ, 0))) {
            count_files(again, 0, &files, &bytes);
        }

        bootscreen_total(dir ? "\\PETRAOS" : "\\", files, bytes);
    }

    for (;;) {
        UINTN n = sizeof s_dirbuf;

        s = scan->Read(scan, &n, info); /* one directory entry per call */
        if (s == EFI_BUFFER_TOO_SMALL) {
            /* The position does not advance, so this entry cannot be skipped. */
            report(L"  directory entry too large, stopping the directory scan", s);
            bootscreen_skip("The rest of the boot folder", "could not be read");
            break;
        }

        if (EFI_ERROR(s)) {
            report(L"  directory read error, stopping the directory scan", s);
            bootscreen_skip("The rest of the boot folder", "could not be read");
            break;
        }

        if (n == 0) {
            break; /* end of directory */
        }

        if (info->Attribute & EFI_FILE_DIRECTORY) {
            const CHAR16 *fn = info->FileName;
            if (skip_root_folder(fn) || s_sub_full) {
                continue;
            }

            u32 dirs0 = g_boot.ndirs, sub0 = g_boot.nsub;
            CHAR16 shown[MAX_NAME];
            u32 k;
            for (k = 0; k < MAX_NAME - 1 && fn[k]; k++) {
                shown[k] = fn[k];
            }
            shown[k] = 0;
            load_dir(scan, fn, 0, 1); /* overwrites *info */
            print(L"  ");
            print(shown);
            print(L"\\ (");
            print_num(g_boot.nsub - sub0, 10);
            print(L" files in ");
            print_num(g_boot.ndirs - dirs0, 10);
            print(L" folders)\r\n");
            continue;
        }

        if (info->FileSize == 0) {
            continue;
        }

        if (info->FileSize > MAX_FILE_SIZE) {
            print(L"  skipped ");
            print(info->FileName);
            print(L": larger than 64 MB\r\n");
            ascii_name(label, info->FileName);
            bootscreen_skip(label, "is larger than 64 MB");
            continue;
        }

        if (g_boot.nfiles == MAX_FILES) {
            if (!root_full) {
                print(L"  file limit reached, ignoring the remaining files of the root\r\n");
                bootscreen_skip("Further files of the boot folder", "exceed the limit");
            }

            root_full = 1; /* folders after this point are still loaded */
            continue;
        }

        if (load_file(scan, info, &g_boot.files[g_boot.nfiles], NULL)) {
            g_boot.nfiles++;
        }
    }

    if (dir) {
        dir->Close(dir);
    }

    root->Close(root);

    print_num(g_boot.nfiles + g_boot.nsub, 10);
    print(L" file(s) loaded\r\n");
    return EFI_SUCCESS;
}

/* -------------------------------------------------------- framebuffer */

static int usable_mode(const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi)
{
    if (!mi) {
        return 0;
    }

    if (mi->PixelFormat == PixelRedGreenBlueReserved8BitPerColor ||
        mi->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
        return 1;
    }

    if (mi->PixelFormat == PixelBitMask) {
        u32 r = mi->PixelInformation.RedMask;
        u32 g = mi->PixelInformation.GreenMask;

        u32 b = mi->PixelInformation.BlueMask;
        if ((r == 0x00FF0000u && g == 0x0000FF00u && b == 0x000000FFu) ||
            (r == 0x000000FFu && g == 0x0000FF00u && b == 0x00FF0000u)) {
            return 1;
        }
    }

    return 0;
}

/* Find a 32-bit RGB/BGR GOP mode and record the framebuffer. Not fatal:
   on failure fb_base/fb_width stay 0 and the kernel runs serial-only. */
static void setup_framebuffer(void)
{
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;

    EFI_STATUS s = g_bs->LocateProtocol(&g_gop_guid, NULL, (void **)&gop);
    if (EFI_ERROR(s) || !gop->Mode) {
        print(L"No graphics output, continuing with serial console only\r\n");
        return;
    }

    /* Scan all GOP modes and pick the largest usable 32-bit mode within
       FB_MAX_W x FB_MAX_H (e.g. native widescreen/ultrawide instead of 1024x768). */
    u32 best = NO_MODE, fallback = NO_MODE;
    u64 best_area = 0, fallback_area = ~0ull;
    g_boot.ngop_modes = 0;
    for (u32 m = 0; m < gop->Mode->MaxMode; m++) {
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi;
        UINTN mi_size;

        if (EFI_ERROR(gop->QueryMode(gop, m, &mi_size, &mi))) {
            continue;
        }

        if (g_boot.ngop_modes < ARRAY_LEN(g_boot.gop_modes)) {
            BootGopMode *gm = &g_boot.gop_modes[g_boot.ngop_modes++];
            gm->w = (u16)mi->HorizontalResolution;
            gm->h = (u16)mi->VerticalResolution;
            gm->fmt = (u8)mi->PixelFormat;
            gm->pad = 0;
        }

        if (usable_mode(mi)) {
            u64 area = (u64)mi->HorizontalResolution * mi->VerticalResolution;

            if (mi->HorizontalResolution <= FB_MAX_W && mi->VerticalResolution <= FB_MAX_H) {
                if (area > best_area) {
                    best_area = area;
                    best = m;
                }
            } else if (area < fallback_area) {
                fallback_area = area;
                fallback = m;
            }
        }

        g_bs->FreePool(mi);
    }

    if (best == NO_MODE) {
        best = fallback;
    }

    if (best != NO_MODE && best != gop->Mode->Mode) {
        if (EFI_ERROR(gop->SetMode(gop, best))) {
            /* Keep firmware's current mode if SetMode failed and it's usable. */
        }
    }

    if (!usable_mode(gop->Mode->Info)) {
        print(L"No 32-bit RGB graphics mode, continuing with serial console only\r\n");
        return;
    }

    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = gop->Mode->Info;
    g_boot.fb_base = gop->Mode->FrameBufferBase;
    g_boot.fb_width = info->HorizontalResolution;
    g_boot.fb_height = info->VerticalResolution;
    g_boot.fb_pitch = info->PixelsPerScanLine;
    g_boot.fb_bgr =
        info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor ||
        (info->PixelFormat == PixelBitMask && info->PixelInformation.RedMask == 0x00FF0000u);

    print(L"Framebuffer ");
    print_num(g_boot.fb_width, 10);
    print(L"x");
    print_num(g_boot.fb_height, 10);
    print(L" at 0x");
    print_num(g_boot.fb_base, 16);
    print(L"\r\n");
}

/* ------------------------------------------------ exit boot services */

/* Allocate the memory map buffer, then GetMemoryMap + ExitBootServices,
   retrying if the map changed in between. After the first failed
   ExitBootServices only GetMemoryMap/ExitBootServices may be called. */
static EFI_STATUS exit_boot_services(EFI_HANDLE image)
{
    EFI_PHYSICAL_ADDRESS addr;
    UINTN size = 0, key, desc_size, pages;
    UINT32 desc_ver;
    u32 attempt;

    print(L"Exiting boot services\r\n");

    /* Query the needed size; add slack since our own allocation (and
       firmware activity) can add descriptors before the final call. */
    EFI_STATUS s = g_bs->GetMemoryMap(&size, NULL, &key, &desc_size, &desc_ver);
    if (s != EFI_BUFFER_TOO_SMALL) {
        return fatal("The firmware did not provide what PetraOS needs to start. Restart the PC and "
                     "try again.",
                     L"cannot query the memory map size", EFI_ERROR(s) ? s : EFI_LOAD_ERROR);
    }

    pages = (size + PAGE_SIZE - 1) / PAGE_SIZE + MMAP_SLACK;

    s = alloc_low(pages, &addr);
    if (EFI_ERROR(s)) {
        return fatal("The firmware did not provide what PetraOS needs to start. Restart the PC and "
                     "try again.",
                     L"cannot allocate the memory map buffer", s);
    }

    g_boot.mmap = (u8 *)(usize)addr;
    screen_free(); /* before the map is read, so that it is free in it */

    int ebs_called = 0;
    for (attempt = 0; attempt < EXIT_ATTEMPTS; attempt++) {
        size = pages * PAGE_SIZE;

        s = g_bs->GetMemoryMap(&size, (EFI_MEMORY_DESCRIPTOR *)g_boot.mmap, &key, &desc_size,
                               &desc_ver);
        if (EFI_ERROR(s)) {
            break;
        }

        /* No output between the final GetMemoryMap and ExitBootServices. */
        ebs_called = 1;

        s = g_bs->ExitBootServices(image, key);
        if (!EFI_ERROR(s)) {
            g_boot.mmap_size = size;
            g_boot.mmap_desc_size = desc_size;
            return EFI_SUCCESS;
        }
    }

    /* Boot services may be partly shut down after a failed ExitBootServices,
       so never return to the boot selector (which calls ConOut/BlockIo/LoadImage).
       Cold-reset via Runtime Services so tries_left handles rollback cleanly. */
    if (ebs_called) {
        if (g_st && g_st->RuntimeServices && g_st->RuntimeServices->ResetSystem) {
            g_st->RuntimeServices->ResetSystem(EfiResetCold, s, 0, NULL);
        }

        for (;;) {
            __halt();
        }
    }

    g_boot_screen = 0;
    report(L"ERROR: cannot read the memory map", s);
    return s;
}

/* ------------------------------------------------------- entry point */

/* The ACPI root pointer from the firmware's configuration table. */
static u64 find_rsdp(void)
{
    const struct {
        EFI_GUID guid;
        void *table;
    } *ct = g_st->ConfigurationTable;
    u64 v1 = 0;
    for (UINTN i = 0; i < g_st->NumberOfTableEntries; i++) {
        if (!memcmp(&ct[i].guid, &g_acpi2_guid, sizeof(EFI_GUID))) {
            return (u64)(usize)ct[i].table;
        }

        if (!memcmp(&ct[i].guid, &g_acpi1_guid, sizeof(EFI_GUID))) {
            v1 = (u64)(usize)ct[i].table;
        }
    }
    return v1;
}

/* The kernel must run below 4 GB (its identity map ends there), but on a
   machine with more RAM the firmware likes to load images at the top. Copy
   the image down and apply its base relocations again for the new address.
   Returns the new base, or 0. Nothing may have stored an address of the
   image anywhere yet. */
static u64 move_image_low(u64 base, u64 size)
{
    EFI_PHYSICAL_ADDRESS to = BELOW_4GB;
    const u8 *img = (const u8 *)base;
    /* PE header at [0x3C]; optional header 24 bytes in; its data directories
       at +112, 8 bytes each; number 5 is the base relocation table. */
    const u32 *dir =
        (const u32 *)(img + *(const u32 *)(img + 0x3C) + 24 + OPT64_FIXED + DIR_BASERELOC * 8);
    struct {
        u32 rva, size;
    } rel = {dir[0], dir[1]};

    if (!rel.rva || rel.rva + (u64)rel.size > size ||
        EFI_ERROR(g_bs->AllocatePages(AllocateMaxAddress, EfiLoaderCode,
                                      (size + PAGE_SIZE - 1) / PAGE_SIZE, &to))) {
        return 0;
    }

    memcpy((void *)to, img, size);
    /* Blocks of { u32 page_rva, block_size; u16 entry[] }, entry = type:4 offset:12. */
    for (u32 off = 0; off + IMAGE_SIZEOF_BASE_RELOCATION <= rel.size;) {
        const u32 *blk = (const u32 *)(img + rel.rva + off);
        if (blk[1] < IMAGE_SIZEOF_BASE_RELOCATION || off + blk[1] > rel.size) {
            break;
        }

        for (u32 i = 0; i < (blk[1] - IMAGE_SIZEOF_BASE_RELOCATION) / 2; i++) {
            u16 e = ((const u16 *)(blk + 2))[i];
            if (e >> 12 == IMAGE_REL_BASED_DIR64 && blk[0] + (e & 0xFFFu) + 8ull <= size) {
                *(u64 *)(to + blk[0] + (e & 0xFFF)) += to - base;
            }
        }
        off += blk[1];
    }
    return to;
}

static EFI_STATUS boot(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, EFI_LOADED_IMAGE_PROTOCOL *li,
                       u64 base);

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    EFI_LOADED_IMAGE_PROTOCOL *li;
    EFI_STATUS s;
    u64 base;

    g_st = st;
    g_bs = st->BootServices;
    print(L"PetraOS boot loader\r\n");
    g_bs->SetWatchdogTimer(0, 0, 0, NULL); /* no 5-minute reset */

    s = g_bs->HandleProtocol(image, &g_loaded_image_guid, (void **)&li);
    if (EFI_ERROR(s)) {
        return report(L"ERROR: no loaded image protocol", s);
    }

    base = (u64)(usize)li->ImageBase;
    if (base + li->ImageSize > BELOW_4GB + 1) {
        u64 low = move_image_low(base, li->ImageSize);
        if (!low) {
            return report(L"ERROR: kernel image is loaded above 4 GB and cannot be moved",
                          EFI_UNSUPPORTED);
        }

        /* Continue in the copy: same function, other address. */
        return ((EFI_STATUS(*)(EFI_HANDLE, EFI_SYSTEM_TABLE *, EFI_LOADED_IMAGE_PROTOCOL *, u64))(
            (u64)boot - base + low))(image, st, li, low);
    }

    return boot(image, st, li, base);
}

/* Extract the Hard Drive Media Device Path node (GPT Partition GUID or MBR
   disk signature + partition range) from `device` (li->DeviceHandle) into g_boot. */
static void read_boot_part(EFI_HANDLE device)
{
    EFI_DEVICE_PATH_PROTOCOL *dp = NULL;
    if (!device || EFI_ERROR(g_bs->HandleProtocol(device, &g_devpath_guid, (void **)&dp)) || !dp) {
        return;
    }

    const u8 *p = (const u8 *)dp;
    for (int step = 0; step < 64; step++) {
        u8 type = p[0], sub = p[1];

        u16 len = (u16)p[EFI_OFFSETOF(EFI_DEVICE_PATH_PROTOCOL, Length)] |
                  ((u16)p[EFI_OFFSETOF(EFI_DEVICE_PATH_PROTOCOL, Length) + 1] << 8);
        if (len < sizeof(EFI_DEVICE_PATH_PROTOCOL)) {
            break;
        }

        if (type == EFI_DP_TYPE_END && sub == EFI_DP_SUBTYPE_END_ENTIRE) {
            break;
        }

        if (type == EFI_DP_TYPE_MEDIA && sub == EFI_DP_SUBTYPE_HARDDRIVE &&
            len >= sizeof(EFI_HARDDRIVE_DEVICE_PATH)) {
            EFI_HARDDRIVE_DEVICE_PATH hd;
            memcpy(&hd, p, sizeof hd);

            if (hd.SignatureType == EFI_HD_SIG_MBR || hd.SignatureType == EFI_HD_SIG_GUID) {
                g_boot.boot_part_type = hd.SignatureType;
                g_boot.boot_part_lba = hd.PartitionStart;
                g_boot.boot_part_len = hd.PartitionSize;
                memcpy(g_boot.boot_part_sig, hd.Signature, sizeof g_boot.boot_part_sig);
            }
        }

        p += len;
    }
}

static EFI_STATUS boot(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, EFI_LOADED_IMAGE_PROTOCOL *li,
                       u64 base)
{
    EFI_STATUS s;

    g_st = st; /* again: this may be the moved copy */
    g_bs = st->BootServices;
    g_boot.kernel_base = base;
    g_boot.kernel_size = li->ImageSize;
    g_boot.acpi_rsdp = find_rsdp();
    read_boot_part(li->DeviceHandle);

    setup_framebuffer();
    screen_begin();

    s = load_files(li->DeviceHandle);
    if (EFI_ERROR(s)) {
        return s;
    }

    screen_end();

    s = exit_boot_services(image);
    if (EFI_ERROR(s)) {
        return s;
    }

    /* Firmware is gone: interrupts off, switch to the kernel stack. */
    _disable();
    stack_call(g_bootstack + BOOTSTACK_SIZE, kmain);
    for (;;) {
        __halt(); /* stack_call never returns */
    }
}

/* Entry point used by kexec (kernel/core/kexec.c) when hot-reloading a new
   BOOTX64.EFI in RAM after ExitBootServices has already happened. */
static NORETURN void petra_kexec_entry(const BootInfo *bi)
{
    _disable();
    memcpy(&g_boot, bi, sizeof g_boot);
    stack_call(g_bootstack + BOOTSTACK_SIZE, kmain);
    for (;;) {
        __halt();
    }
}

__declspec(align(16)) const KexecHeader g_kexec_hdr = {
    KEXEC_MAGIC0, KEXEC_MAGIC1, (u64)&petra_kexec_entry, (u32)sizeof(BootInfo), 0,
};
