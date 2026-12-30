/* tcc.c - command-line driver for the TinyCC C compiler on PetraOS (and Windows).

   The compiler is libtcc.dll from the TinyCC 0.9.27 Windows release
   ("petra setup" fetches it; it is not part of this repository). This
   program is the part written here: it loads libtcc.dll, passes the options
   on, and asks for an .exe, a .dll, an object file, or a run in memory.

   Why the release's own tcc.exe is not used: it is linked at address
   0x400000 with no relocations, and PetraOS has no user memory below 4 GB.
   For the same reason this driver sets the image base of every .exe it
   produces to 0x140000000 (-Wl,-image-base=... on the command line wins).

   TinyCC 0.9.27 computes section addresses in 32 bits, so with an image base
   above 4 GB every absolute pointer in the .exe (a pointer in initialized
   data, such as a table of strings) lacks the upper half of its address.
   The .exe has no relocation table that would say where these pointers are.
   The driver therefore links twice, at 0x140000000 and at 0x150000000, and
   compares the two files: outside the header they differ exactly in byte 3
   of each such pointer. It adds the missing 0x100000000 to each one. A
   difference it cannot explain makes the link fail; nothing is guessed.

   tcc [options] file...               compile and link; the default output is
                                       the first file's name with .exe
   tcc [options] -run file [args...]   compile and run in memory; the exit
                                       code is the value main() returns
   options: -o FILE   -c (object file)   -shared (DLL)   -v   -h
            -I DIR  -D SYM[=VAL]  -U SYM  -L DIR  -l LIB, and every other
            option of TinyCC, passed on unchanged (-Wall, -g, -Wl,..., ...)

   libtcc.dll is looked for next to this program, in its subfolder tcc (on
   PetraOS that is X:\tcc, where build.cmd puts TinyCC), and in C:\tcc.
   TinyCC takes its headers and libraries from the folder that holds
   libtcc.dll (include\, lib\). */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OUT_EXE    2 /* TCC_OUTPUT_* of libtcc.h */
#define OUT_DLL    3
#define OUT_OBJ    4
#define OUT_MEMORY 1
#define MAX_ITEMS  256            /* source files, libraries, options: each */
#define BASE_A     0x140000000ull /* image base of the .exe files this driver makes */
#define BASE_B     0x150000000ull /* second link, only to find the absolute pointers */
#define OPT_BASE_A "-Wl,-image-base=0x140000000"
#define OPT_BASE_B "-Wl,-image-base=0x150000000"

typedef struct TCCState TCCState;

static struct {
    TCCState *(*new_state)(void);
    void (*delete_state)(TCCState *);
    void (*set_options)(TCCState *, const char *);
    int (*set_output_type)(TCCState *, int);
    int (*add_file)(TCCState *, const char *);
    int (*add_library)(TCCState *, const char *);
    int (*output_file)(TCCState *, const char *);
    int (*run)(TCCState *, int, char **);
} T;

static char g_dll_path[MAX_PATH + 32];
static int g_verbose; /* -v */

static void usage(void)
{
    puts("usage: tcc [options] file...               compile and link (default output: <first "
         "file>.exe)\n"
         "       tcc [options] -run file [args...]   compile and run in memory\n"
         "options: -o FILE  -c (object file)  -shared (DLL)  -v  -h\n"
         "         -I DIR  -D SYM[=VAL]  -U SYM  -L DIR  -l LIB\n"
         "         other TinyCC options are passed on (-Wall, -g, -Wl,-subsystem=gui, ...)");
}

/* Load libtcc.dll and its functions. 0 with a message if it cannot be used. */
static int load_libtcc(void)
{
    static const char *const names[8] = {
        "tcc_new",      "tcc_delete",      "tcc_set_options", "tcc_set_output_type",
        "tcc_add_file", "tcc_add_library", "tcc_output_file", "tcc_run"};
    char dir[MAX_PATH], tried[3][MAX_PATH + 32];
    HMODULE h = NULL;
    DWORD n = GetModuleFileNameA(NULL, dir, sizeof dir);
    int i;

    if (n == 0 || n >= sizeof dir) {
        dir[0] = 0;
    }

    for (i = (int)strlen(dir); i > 0 && dir[i - 1] != '\\' && dir[i - 1] != '/'; i--) {
    }
    dir[i] = 0; /* keeps the trailing separator */
    snprintf(tried[0], sizeof tried[0], "%slibtcc.dll", dir);
    snprintf(tried[1], sizeof tried[1], "%stcc\\libtcc.dll", dir);
    snprintf(tried[2], sizeof tried[2], "C:\\tcc\\libtcc.dll");
    for (i = 0; i < 3 && !h; i++) {
        if (GetFileAttributesA(tried[i]) == INVALID_FILE_ATTRIBUTES) {
            continue;
        }

        h = LoadLibraryA(tried[i]);
        if (h) {
            strcpy(g_dll_path, tried[i]);
        } else {
            fprintf(stderr, "tcc: %s cannot be loaded (error %lu)\n", tried[i], GetLastError());
            return 0;
        }
    }

    if (!h) {
        fprintf(stderr,
                "tcc: libtcc.dll not found. Looked for:\n  %s\n  %s\n  %s\n"
                "It comes from the TinyCC release: run petra setup and then build.cmd, which puts "
                "it on the boot volume.\n",
                tried[0], tried[1], tried[2]);
        return 0;
    }

    for (i = 0; i < 8; i++) {
        FARPROC p = GetProcAddress(h, names[i]);
        if (!p) {
            fprintf(stderr, "tcc: %s has no function %s\n", g_dll_path, names[i]);
            return 0;
        }

        ((FARPROC *)&T)[i] = p; /* T holds 8 function pointers in the order of names[] */
    }
    return 1;
}

/* Pass one option to TinyCC. Its option string is split at spaces; quotes
   keep an option with spaces together, and a backslash is an escape only
   before a quote or another backslash. */
static void set_option(TCCState *s, const char *a, const char *b)
{
    size_t la = strlen(a), lb = b ? strlen(b) : 0, i, j = 0;

    char *q = (char *)malloc(2 * (la + lb) + 4);
    if (!q) {
        return;
    }

    q[j++] = '"';
    for (i = 0; i < la + lb; i++) {
        char c = i < la ? a[i] : b[i - la];

        char next = i + 1 < la ? a[i + 1] : i + 1 < la + lb ? b[i + 1 - la] : '"';
        if (c == '"' || (c == '\\' && (next == '"' || next == '\\'))) {
            q[j++] = '\\';
        }

        q[j++] = c;
    }
    q[j++] = '"';
    q[j] = 0;
    T.set_options(s, q);
    free(q);
}

/* name with its extension replaced by ext, without its folder (TinyCC's default output name). */
static void default_output(const char *name, const char *ext, char *out, size_t cap)
{
    const char *base = name, *p, *dot = NULL;
    for (p = name; *p; p++) {
        if (*p == '\\' || *p == '/' || *p == ':') {
            base = p + 1;
        }
    }
    for (p = base; *p; p++) {
        if (*p == '.') {
            dot = p;
        }
    }
    snprintf(out, cap, "%.*s%s", (int)(dot ? dot - base : (int)strlen(base)), base, ext);
}

static const char *g_files[MAX_ITEMS], *g_libs[MAX_ITEMS], *g_opt_a[MAX_ITEMS], *g_opt_b[MAX_ITEMS];
static int g_nfiles, g_nlibs, g_nopts, g_prog_argc;
static char **g_prog_argv;

/* One compilation of the files on the command line. type OUT_MEMORY runs the
   program and returns its exit code; the other types write outfile and return
   0, or 1 after an error (TinyCC has printed it). */
static int build(int type, const char *base_opt, const char *outfile)
{
    TCCState *s = T.new_state();
    int i, rc = 0;

    if (!s) {
        fprintf(stderr, "tcc: out of memory\n");
        return 1;
    }

    if (base_opt) {
        T.set_options(s, base_opt);
    }

    for (i = 0; i < g_nopts; i++) {
        set_option(s, g_opt_a[i], g_opt_b[i]);
    }
    T.set_output_type(s, type);
    for (i = 0; i < g_nfiles && !rc; i++) {
        if (T.add_file(s, g_files[i]) < 0) {
            rc = 1;
        }
    }
    for (i = 0; i < g_nlibs && !rc; i++) {
        if (T.add_library(s, g_libs[i]) < 0) {
            fprintf(stderr, "tcc: library '%s' not found\n", g_libs[i]);
            rc = 1;
        }
    }

    if (!rc) {
        if (type == OUT_MEMORY) {
            rc = T.run(s, g_prog_argc, g_prog_argv);
        } else if (T.output_file(s, outfile) < 0) {
            rc = 1;
        }
    }

    T.delete_state(s);
    return rc;
}

static unsigned char *read_file(const char *path, long *size)
{
    FILE *f = fopen(path, "rb");
    unsigned char *d = NULL;

    long n = -1;
    if (f && !fseek(f, 0, SEEK_END) && (n = ftell(f)) >= 0 && !fseek(f, 0, SEEK_SET) &&
        (d = (unsigned char *)malloc((size_t)n + 1)) != NULL &&
        fread(d, 1, (size_t)n, f) != (size_t)n) {
        free(d);
        d = NULL;
    }

    if (f) {
        fclose(f);
    }

    *size = n;
    return d;
}

static unsigned rd32(const unsigned char *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24;
}

/* exe_a was linked at BASE_A and exe_b at BASE_B from the same input. Give
   every absolute pointer in exe_a the upper half of its address (see the top
   of this file). 0 if done; 1 and a message if the files differ in any other way. */
static int fix_pointers(const char *exe_a, const char *exe_b)
{
    long na = 0, nb = 0, o, pe, skip0, skip1, sum0, fixed = 0;
    unsigned char *a = read_file(exe_a, &na), *b = read_file(exe_b, &nb);
    const char *why = NULL;
    FILE *f;

    if (!a || !b) {
        why = "the linked file cannot be read back";
    } else if (na != nb || na < 0x200) {
        why = "the two links differ in size";
    } else if ((pe = (long)rd32(a + 0x3C)) < 0 ||
               pe + (long)(sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER)) + 112 > na ||
               rd32(a + pe) != 0x4550 ||
               (a[pe + FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader)] |
                a[pe + FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader) + 1] << 8) != 0x20B) {
        why = "the output is not a 64-bit PE file";
    }

    for (o = 0; !why && o < na; o++) {
        long p = o - 3;
        unsigned long long v;

        if (a[o] == b[o]) {
            continue;
        }

        skip0 = pe + FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader.ImageBase);
        skip1 = skip0 + 8;

        sum0 = pe + FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader.CheckSum);
        if ((o >= skip0 && o < skip1) || (o >= sum0 && o < sum0 + 4)) {
            continue;
        }

        /* a 32-bit address that grew by BASE_B - BASE_A = 0x10000000 changes in byte 3 only */
        if (p < 0 || p + 8 > na || rd32(b + p) - rd32(a + p) != (unsigned)(BASE_B - BASE_A) ||
            rd32(a + p + 4) != 0 || rd32(b + p + 4) != 0 || rd32(a + p) < (unsigned)BASE_A) {
            fprintf(stderr,
                    "tcc: file offset 0x%lX holds an address this driver cannot correct for an "
                    "image base above 4 GB\n",
                    o);
            why = "link with -Wl,-image-base=0x400000 for an .exe that runs on Windows only";
            break;
        }

        v = BASE_A + (rd32(a + p) - (unsigned)BASE_A);
        a[p + 4] = (unsigned char)(v >> 32); /* bytes 5..7 stay 0: the base is below 2^40 */
        fixed++;
        o = p + 7;
    }

    if (!why) {
        long c = pe + FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader.CheckSum);
        a[c] = a[c + 1] = a[c + 2] = a[c + 3] =
            0; /* no checksum: neither loader checks one in an .exe */

        f = fopen(exe_a, "wb");
        if (!f || fwrite(a, 1, (size_t)na, f) != (size_t)na) {
            why = "the output file cannot be written";
        }

        if (f && fclose(f) && !why) {
            why = "the output file cannot be written";
        }
    }

    free(a);
    free(b);

    if (why) {
        fprintf(stderr, "tcc: %s\n", why);
        return 1;
    }

    if (g_verbose) {
        printf("tcc: %ld absolute pointers corrected for image base 0x%llX\n", fixed, BASE_A);
    }

    return 0;
}

int main(int argc, char **argv)
{
    int type = OUT_EXE, run = 0, version = 0, user_base = 0, i, rc;
    const char *outfile = NULL;
    char outbuf[MAX_PATH], tmp[MAX_PATH + 16];

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) {
            if (g_nfiles == MAX_ITEMS) {
                goto too_many;
            }

            g_files[g_nfiles++] = a;

            if (run) { /* the rest belongs to the program */
                g_prog_argc = argc - i;
                g_prog_argv = argv + i;
                break;
            }
        } else if (!strcmp(a, "-run")) {
            run = 1;
        } else if (!strcmp(a, "-c")) {
            type = OUT_OBJ;
        } else if (!strcmp(a, "-shared")) {
            type = OUT_DLL;
        } else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage();
            return 0;
        } else if (!strcmp(a, "-v") || !strcmp(a, "--version")) {
            version = g_verbose = 1;
        } else if (a[1] == 'o' || a[1] == 'l') {
            const char *v = a + 2;
            if (!*v) {
                if (i + 1 >= argc) {
                    goto no_value;
                }

                v = argv[++i];
            }

            if (a[1] == 'o') {
                outfile = v;
            } else {
                if (g_nlibs == MAX_ITEMS) {
                    goto too_many;
                }

                g_libs[g_nlibs++] = v;
            }
        } else {
            if (g_nopts == MAX_ITEMS) {
                goto too_many;
            }

            if (!strncmp(a, "-Wl,", 4) && strstr(a, "image-base")) {
                user_base = 1;
            }

            g_opt_a[g_nopts] = a;
            g_opt_b[g_nopts] = NULL;

            if (strchr("IDUL", a[1]) && !a[2]) { /* "-I dir": the value is the next argument */
                if (i + 1 >= argc) {
                    goto no_value;
                }

                g_opt_b[g_nopts] = argv[++i];
            }

            g_nopts++;
        }
    }

    if (!load_libtcc()) {
        return 1;
    }

    if (version) {
        printf("tcc: PetraOS driver for TinyCC, compiler in %s\n", g_dll_path);

        if (!g_nfiles) {
            return 0;
        }
    }

    if (!g_nfiles) {
        usage();
        return 1;
    }

    if (run && outfile) {
        fprintf(stderr, "tcc: -run and -o cannot be used together\n");
        return 1;
    }

    if (run) {
        fflush(stdout);
        return build(OUT_MEMORY, NULL, NULL);
    }

    if (!outfile) {
        default_output(g_files[0],
                       type == OUT_OBJ   ? ".o"
                       : type == OUT_DLL ? ".dll"
                                         : ".exe",
                       outbuf, sizeof outbuf);
        outfile = outbuf;
    }

    if (type != OUT_EXE || user_base) {
        return build(type, NULL, outfile);
    }

    /* an .exe at the default base: link twice and correct the absolute pointers */
    if (snprintf(tmp, sizeof tmp, "%s.tcc-tmp", outfile) >= (int)sizeof tmp) {
        fprintf(stderr, "tcc: the output name is too long\n");
        return 1;
    }

    rc = build(OUT_EXE, OPT_BASE_A, outfile);
    if (!rc) {
        rc = build(OUT_EXE, OPT_BASE_B, tmp);
    }

    if (!rc) {
        rc = fix_pointers(outfile, tmp);
    }

    remove(tmp);

    if (rc) {
        remove(outfile);
    }

    return rc;

too_many:
    fprintf(stderr, "tcc: more than %d files, libraries or options\n", MAX_ITEMS);
    return 1;
no_value:
    fprintf(stderr, "tcc: option %s needs a value\n", argv[i]);
    return 1;
}
