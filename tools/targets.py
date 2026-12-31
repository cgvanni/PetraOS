"""What PetraOS is built from. This is the file to edit when a program is added.

To add a program, put its source below apps/ or tests/programs/ and add one line
to PROGRAMS. Sources are named without a folder and found by name, so a name can
be used once only. The kernel is every .c and .asm file below kernel/. Headers need no entry: Ninja
records which files each source includes.

kind     meaning
tiny     C, no C runtime library, entry point entry() (apps/shared/mini.h)
crt      C, Microsoft's static C runtime
cpp      C++, Microsoft's static C runtime
"""


def program(name, kind="tiny", **options):
    """options: sources    other source files, or (file, dict of options) for special flags
                libs       import libraries besides those of the kind
                flags      more compiler flags for all sources of the program
                replace    {flag of the kind: flag to use instead}
                window     True for a program with windows (no console)
                fast       True compiles a tiny program for speed (/O2) instead of size (/O1)
                link       more linker flags
                dll        True builds <name>.dll and an import library
                imports    names of programs with dll=True whose import library it links
                packages   packages of third_party/ it uses when they are present
                test_only  True excludes the program from release USB images (built for petra test)"""
    return dict(options, name=name, kind=kind)


def window(name, **options):
    return program(name, window=True, libs=["gdi32.lib"], **options)


PROGRAMS = [
    # Programs for the user
    window("calc"),
    window("clock"),
    program("edit", window=True, fast=True, libs=["gdi32.lib", "comdlg32.lib"]),
    window("files", fast=True, sources=["files_fs.c", "files_draw.c"]),
    window("images", fast=True),
    program("recorder", "cpp", window=True, link=["/STACK:4194304"],
            packages=["libvpx", "libopus"],
            libs=["user32.lib", "gdi32.lib"]),
    program("player", "cpp", window=True, link=["/STACK:4194304"],
            packages=["libvpx", "libopus"],
            libs=["user32.lib", "gdi32.lib", "winmm.lib", "comdlg32.lib"]),
    window("monitor"),
    window("paint"),
    program("settings", window=True, fast=True, libs=["gdi32.lib", "comdlg32.lib", "advapi32.lib"]),
    program("installer", "crt", window=True, libs=["gdi32.lib", "user32.lib", "advapi32.lib"]),
    program("updater", "crt", sources=["tls_crypto.c", "tls.c"], libs=["ws2_32.lib", "bcrypt.lib"]),
    program("chat", "crt", window=True, libs=["gdi32.lib", "user32.lib", "advapi32.lib"]),
    program("cat"),
    program("cmd", "crt"),
    program("dir"),
    program("zip", "crt"),
    program("tcc", "crt"),
    program("httpget", "crt", sources=["tls_crypto.c", "tls.c"], libs=["ws2_32.lib", "bcrypt.lib"]),
    program("ai", "crt", sources=["tls_crypto.c", "tls.c"], libs=["ws2_32.lib", "bcrypt.lib"]),
    program("cu", "crt", libs=["user32.lib"]),
    program("shimfix", "crt"),
    program("browser", "crt", window=True, link=["/STACK:4194304"],
            sources=["browser_tabs.c", "browser_fetch.c", "browser_paint.c", "browser_edit.c", "browser_dump.c",
                     "browser_net.c", "browser_doc.c",
                     ("browser_js.c", {"packages": ["quickjs"]}),
                     ("browser_lh.cpp", {"packages": ["litehtml"]}),
                     ("browser_font.cpp", {"packages": ["stb"]}),
                     ("browser_img.cpp", {"packages": ["lunasvg", "webp"]}),
                     "tls_crypto.c", "tls.c"],
            packages=["quickjs", "litehtml", "lunasvg", "webp"],
            libs=["user32.lib", "gdi32.lib", "ws2_32.lib", "bcrypt.lib"]),
    # The same source twice: for any x86-64 CPU and for CPUs with AVX2. petrallm_main.cpp
    # selects one at run time.
    program("petrallm", "cpp",
            sources=["petrallm_main.cpp",
                     ("petrallm.cpp", {"object": "petrallm_avx2", "flags": ["/arch:AVX2"]})]),

    # Demonstrations
    window("gdidemo"),
    window("plasma", fast=True),
    program("vkdemo", "cpp",
            flags=(["/DPETRA_HAVE_VULKAN=1", "/Ithird_party/mesa/include"]
                   if __import__("os").path.exists("third_party/mesa/include/vulkan/vulkan.h") else []),
            libs=["user32.lib", "gdi32.lib"]),
    program("d3d11demo", "cpp", libs=["user32.lib", "gdi32.lib"]),
    program("msgbox", window=True, test_only=True),
    program("args", test_only=True),
    program("colors", test_only=True),
    program("hello"),
    program("input", test_only=True),
    program("mandel"),

    # Test programs, run by the test suite
    program("apibench", test_only=True),
    program("avx", test_only=True),
    program("bigmem", test_only=True),
    program("crash", test_only=True),
    program("disktest", test_only=True),
    program("mylib", dll=True, test_only=True),
    program("dlltest", imports=["mylib"], test_only=True),
    program("fixed", link=["/FIXED", "/DYNAMICBASE:NO", "/BASE:0x140000000"], test_only=True),
    program("heap", test_only=True),
    program("heapstress", test_only=True),
    program("keystate", window=True, test_only=True),
    program("limtest", libs=["gdi32.lib", "user32.lib"], test_only=True),
    program("maptest", test_only=True),
    program("matmul", test_only=True),
    program("readtest", test_only=True),
    program("schedtest", test_only=True),
    program("spin", test_only=True),
    program("syncstress", test_only=True),
    program("threads", test_only=True),
    program("unimpl", test_only=True),
    program("vmtest", test_only=True),
    program("crttest", "crt", test_only=True),
    program("audiotest", "crt", libs=["ole32.lib", "winmm.lib"], test_only=True),
    program("nettest", "crt", libs=["ws2_32.lib"], test_only=True),
    program("sockblock", "crt", libs=["ws2_32.lib"], test_only=True),
    program("sqlitetest", "crt", test_only=True),
    program("compattest", "cpp", libs=["kernel32.lib", "user32.lib", "gdi32.lib", "advapi32.lib",
                                       "ws2_32.lib", "bcrypt.lib"], test_only=True),
    program("cpptest", "cpp", test_only=True),
    program("exctest", "cpp", replace={"/EHsc": "/EHa"}, test_only=True),
    program("ggufbench", "cpp", test_only=True),
    program("gpu3dprobe", "cpp", test_only=True),
    program("infertest", "cpp", test_only=True),
    program("mdtest", "cpp",
            libs=["kernel32.lib", "shell32.lib", "ole32.lib", "oleaut32.lib", "psapi.lib"], test_only=True),
    program("aitest", "cpp",
            libs=["kernel32.lib", "user32.lib", "gdi32.lib", "ws2_32.lib"], test_only=True),
    program("sectest", "cpp",
            libs=["kernel32.lib", "advapi32.lib"], test_only=True),

    # 32-bit (WoW64) test programs
    program("wow64dll", arch="x86", dll=True, test_only=True),
    program("wow64test", "crt", arch="x86", libs=["user32.lib", "advapi32.lib"], test_only=True),
    program("wow64cpp", "cpp", arch="x86", test_only=True),
    program("wow64gui", "crt", arch="x86", window=True, libs=["user32.lib", "gdi32.lib"], test_only=True),
]


def test_only_files():
    """Lowercase filenames of PROGRAMS entries marked test_only=True."""
    return {p["name"].lower() + (".dll" if p.get("dll") else ".exe")
            for p in PROGRAMS if p.get("test_only")}

# The DLLs of the system. base: preferred load address; the four must not overlap.
SYSTEM_DLLS = [
    dict(name="ntdll", sources=["ntdll.c", "ntdll_thread.c", "ntdll_sync.c", "ntdll_heap.c", "ntdll_rtl.c", "ntdll_nt.c",
                                 "ntdll_path.c", "ntdll_compat.c", "ntdll_subclass.c", "ntdll_sec.c",
                                 "ntdll_asm.asm"], base=0x1E0000000, crt=False),
    dict(name="vcruntime140",
         sources=["vcruntime_eh.c", "vcruntime_rtti.c", "vcruntime_mem.c",
                  ("vcruntime_mem_avx2.c", {"flags": ["/arch:AVX2"]}),
                  "vcruntime_asm.asm"],
         base=0x1E2000000, crt=False),
    dict(name="ucrtbase", sources=["ucrt_core.c", "ucrt_str.c", "ucrt_io.c", "ucrt_stdio.c", "ucrt_math.c", "ucrt_time.c"],
         imports=["vcruntime140"], base=0x1E1000000, crt=False),
    dict(name="msvcrt", sources=["msvcrt.c"], imports=["ucrtbase", "vcruntime140"], base=0x1E3000000, crt=False),
    dict(name="dwrite", sources=["dwrite.cpp"], base=0x1E4000000, crt=False),
    dict(name="vulkan-1", sources=["vulkan_loader.c"], base=0x1E5000000, crt=False, libs=["advapi32.lib"]),
    dict(name="glu32", sources=["glu32.c"], base=0x1E6000000, crt=False),
    dict(name="sensapi", sources=["sensapi.c"], base=0x1E7000000, crt=False),
]

# 32-bit SysWOW64 system DLLs (staged to build/esp/SysWOW64/).
# Preferred bases live inside [WOW64_IMAGE_AREA, WOW64_HEAP_BASE) = [0x10000000, 0x1C000000).
SYSTEM_DLLS_32 = [
    dict(name="ntdll", definition="ntdll32.def",
         sources=["ntdll32.c", "ntdll_sec.c", "ntdll_compat.c", "ntdll_subclass.c",
                  "crt32_helpers.c"],
         base=0x1A000000, crt=False),
    dict(name="vcruntime140", definition="vcruntime32.def",
         sources=["vcruntime32.c", "vcruntime_mem.c", "crt32_helpers.c"],
         base=0x19000000, crt=False),
    dict(name="ucrtbase", definition="ucrtbase.def",
         sources=["ucrt_core.c", "ucrt_str.c", "ucrt_io.c", "ucrt_stdio.c",
                  "ucrt_math.c", "ucrt_time.c", "crt32_helpers.c"],
         imports=["vcruntime140"], base=0x1B000000, crt=False),
    dict(name="msvcrt", definition="msvcrt32.def",
         sources=["msvcrt.c", "crt32_helpers.c"],
         imports=["ucrtbase", "vcruntime140"], base=0x18000000, crt=False),
    dict(name="vulkan-1", definition="vulkan-1.def",
         sources=["vulkan_loader.c"],
         base=0x17000000, crt=False, libs=["advapi32.lib"]),
    dict(name="glu32", definition="glu32.def",
         sources=["glu32.c", "crt32_helpers.c"],
         base=0x19800000, crt=False),
    dict(name="sensapi", definition="sensapi.def",
         sources=["sensapi.c", "crt32_helpers.c"],
         base=0x19C00000, crt=False),
]

# Compiler flags. Errors instead of warnings: a function without a declaration (C4013), sizeof of
# an array without a size (C4034). Zero Microsoft CRT (/Zl /GS- /Gs1048576 + /nodefaultlib).
COMMON = ["/nologo", "/c", "/W3", "/we4013", "/we4034"]
FLAGS_KERNEL = COMMON + ["/O2", "/Oi", "/GS-", "/Gs1048576", "/Zl"]
FLAGS_NTDLL = COMMON + ["/O2", "/Oi", "/GS-", "/Gs1048576", "/Zl"]
FLAGS_TINY = COMMON + ["/GS-", "/Zl"]
FLAGS_CRT = COMMON + ["/O2", "/GS-", "/Gs1048576", "/Zl"]
FLAGS_CPP = COMMON + ["/O2", "/GS-", "/Gs1048576", "/Zl", "/EHsc"]

# Linker flags. /Brepro replaces time stamps by a check sum: the same sources give the same
# files, so two builds can be compared.
LINK_COMMON = ["/nologo", "/machine:x64", "/Brepro"]
LINK_KERNEL = LINK_COMMON + ["/subsystem:efi_application", "/entry:efi_main", "/nodefaultlib"]
LINK_PROGRAM = LINK_COMMON + ["/incremental:no", "/manifest:no"]
LINK_COMMON_32 = ["/nologo", "/machine:x86", "/Brepro", "/safeseh:no"]
LINK_PROGRAM_32 = LINK_COMMON_32 + ["/incremental:no", "/manifest:no"]

# Static libraries made from third_party/. sources: patterns; a leading "!" leaves files out.
# The package is used by a program only when the file "needs" exists.
WEBP_DSP = ("alpha_processing alpha_processing_sse2 alpha_processing_sse41 cpu dec dec_clip_tables "
            "dec_sse2 dec_sse41 filters filters_sse2 lossless lossless_sse2 lossless_sse41 "
            "lossless_avx2 rescaler rescaler_sse2 upsampling upsampling_sse2 upsampling_sse41 "
            "yuv yuv_sse2 yuv_sse41").split()
WEBP_UTILS = ("bit_reader_utils color_cache_utils filters_utils huffman_utils palette "
              "quant_levels_dec_utils random_utils rescaler_utils thread_utils utils").split()
FLAGS_PACKAGE = ["/nologo", "/c", "/O2", "/GS-", "/Gs1048576", "/Zl", "/w", "/D_CRT_SECURE_NO_WARNINGS"]
PACKAGES = {
    "quickjs": dict(
        needs="quickjs-ng/quickjs.h", libs=["quickjs"],
        use=["/DPETRA_HAVE_QUICKJS=1", "/Ithird_party/quickjs-ng"]),
    "litehtml": dict(
        needs="litehtml/include/litehtml.h", libs=["litehtml"],
        use=["/DPETRA_HAVE_LITEHTML=1", "/Ithird_party/litehtml/include",
             "/Ithird_party/litehtml/include/litehtml", "/Ithird_party/litehtml/src/gumbo/include"]),
    "stb": dict(
        needs="stb/stb_truetype.h", libs=[],
        use=["/DPETRA_HAVE_STB_TRUETYPE=1", "/Ithird_party/stb"]),
    "lunasvg": dict(
        needs="lunasvg/include/lunasvg.h", libs=["lunasvg", "plutovg"],
        use=["/DPETRA_HAVE_LUNASVG=1", "/DLUNASVG_BUILD_STATIC", "/DPLUTOVG_BUILD_STATIC",
             "/Ithird_party/lunasvg/include", "/Ithird_party/plutovg/include"]),
    "webp": dict(
        needs="libwebp/src/webp/decode.h", libs=["webp"],
        use=["/DPETRA_HAVE_WEBP=1", "/Ithird_party/libwebp/src"]),
    "vulkan": dict(
        needs="mesa/include/vulkan/vulkan.h", libs=[],
        use=["/DPETRA_HAVE_VULKAN=1", "/Ithird_party/mesa/include"]),
    "libvpx": dict(
        needs="libvpx/vpx/vpx_encoder.h", libs=["libvpx"],
        use=["/DPETRA_HAVE_LIBVPX=1", "/Ithird_party/libvpx", "/Ibuild/vpx_gen"]),
    "libopus": dict(
        needs="libopus/include/opus.h", libs=["libopus"],
        use=["/DPETRA_HAVE_LIBOPUS=1", "/Ithird_party/libopus/include"]),
}
VPX_BASE_FLAGS = [
    "/DWIN32", "/D_WIN32", "/D_WIN32_WINNT=0x0601", "/DWIN32_LEAN_AND_MEAN",
    "/DNOMINMAX", "/DUSE_CREATE_THREAD",
    "/Ibuild/vpx_gen", "/Ithird_party/libvpx",
]
VPX_NASM_FLAGS = [
    "-Ibuild/vpx_gen/", "-Ithird_party/libvpx/", "-Ithird_party/libvpx/vpx_ports/",
]
OPUS_FLAGS = [
    "/d2Qvec-mathlib-",
    "/DOPUS_BUILD", "/DUSE_ALLOCA", "/DFLOATING_POINT",
    "/DHAVE_LRINTF", "/DHAVE_LRINT", "/DWIN32", "/D_WIN32",
    "/Ithird_party/libopus", "/Ithird_party/libopus/include",
    "/Ithird_party/libopus/celt", "/Ithird_party/libopus/silk",
    "/Ithird_party/libopus/silk/float",
]
LIBRARIES = {
    "quickjs": [
        (["quickjs-ng/%s.c" % n for n in ("cutils", "libregexp", "libunicode", "quickjs", "xsum")],
         ["/std:c11", "/experimental:c11atomics", "/D_GNU_SOURCE", "/DWIN32_LEAN_AND_MEAN",
          "/D_WIN32_WINNT=0x0601", "/Ithird_party/quickjs-ng"])],
    "litehtml": [
        (["litehtml/src/*.cpp"],
         ["/EHsc", "/std:c++17", "/utf-8", "/permissive-", "/Ithird_party/litehtml/include",
          "/Ithird_party/litehtml/include/litehtml", "/Ithird_party/litehtml/src/gumbo/include",
          "/Ithird_party/litehtml/src/gumbo/include/gumbo"]),
        (["litehtml/src/gumbo/*.c"],
         ["/Ithird_party/litehtml/src/gumbo/include", "/Ithird_party/litehtml/src/gumbo/include/gumbo",
          "/Ithird_party/litehtml/src/gumbo/visualc/include"])],
    "plutovg": [
        (["plutovg/source/*.c"],
         ["/DPLUTOVG_BUILD_STATIC", "/DPLUTOVG_BUILD", "/DWIN32_LEAN_AND_MEAN",
          "/Ithird_party/plutovg/include", "/Ithird_party/plutovg/source"])],
    "lunasvg": [
        (["lunasvg/source/*.cpp"],
         ["/EHsc", "/std:c++17", "/DLUNASVG_BUILD_STATIC", "/DLUNASVG_BUILD", "/DPLUTOVG_BUILD_STATIC",
          "/Ithird_party/lunasvg/include", "/Ithird_party/lunasvg/source", "/Ithird_party/plutovg/include"])],
    "webp": [
        (["libwebp/src/dec/*.c"] + ["libwebp/src/dsp/%s.c" % n for n in WEBP_DSP]
         + ["libwebp/src/utils/%s.c" % n for n in WEBP_UTILS],
         ["/DWEBP_USE_THREAD", "/Ithird_party/libwebp", "/Ithird_party/libwebp/src"])],
    "libvpx": [],  # populated dynamically from third_party/libvpx/*.mk via tools/vpx_gen.py
    "libopus": [
        (["libopus/src/*.c", "!libopus/src/opus_compare.c", "!libopus/src/opus_demo.c",
          "!libopus/src/repacketizer_demo.c",
          "libopus/celt/*.c", "!libopus/celt/opus_custom_demo.c",
          "libopus/silk/*.c", "libopus/silk/float/*.c"],
         OPUS_FLAGS)],
}
LIBRARIES_NASM = {}

# Other files of the boot volume X: (target below build/esp, source). A folder is copied with
# everything below it, without the names in the third entry. Missing sources are left out.
BOOT_FILES = [
    ("readme.txt", "assets/boot/readme.txt", ()),
    ("LICENSE", "LICENSE", ()),
    ("THIRD_PARTY_NOTICES.md", "THIRD_PARTY_NOTICES.md", ()),
    ("licenses", "licenses", ()),
    ("brave.cmd", "assets/boot/brave.cmd", ()),
    ("vscode.cmd", "assets/boot/vscode.cmd", ()),
    ("certs.pem", "third_party/certs/certs.pem", ()),
    ("vulkan_radeon.dll", "build/mesa-radv/src/amd/vulkan/vulkan_radeon.dll", ()),
    ("radeon_icd.x86_64.json", "assets/boot/radeon_icd.x86_64.json", ()),
    ("vulkan_nouveau.dll", "build/mesa-nvk/src/nouveau/vulkan/vulkan_nouveau.dll", ()),
    ("nouveau_icd.x86_64.json", "assets/boot/nouveau_icd.x86_64.json", ()),
    ("dxgi.dll", "third_party/dxvk/x64/dxgi.dll", ()),
    ("d3d11.dll", "third_party/dxvk/x64/d3d11.dll", ()),
    ("d3d10core.dll", "third_party/dxvk/x64/d3d10core.dll", ()),
    ("d3d9.dll", "third_party/dxvk/x64/d3d9.dll", ()),
    ("d3d8.dll", "third_party/dxvk/x64/d3d8.dll", ()),
    ("SysWOW64/vulkan_radeon.dll", "build/mesa-radv-x86/src/amd/vulkan/vulkan_radeon.dll", ()),
    ("SysWOW64/radeon_icd.i686.json", "assets/boot/radeon_icd.i686.json", ()),
    ("SysWOW64/vulkan_nouveau.dll", "build/mesa-nvk-x86/src/nouveau/vulkan/vulkan_nouveau.dll", ()),
    ("SysWOW64/nouveau_icd.i686.json", "assets/boot/nouveau_icd.i686.json", ()),
    ("SysWOW64/dxgi.dll", "third_party/dxvk/x32/dxgi.dll", ()),
    ("SysWOW64/d3d11.dll", "third_party/dxvk/x32/d3d11.dll", ()),
    ("SysWOW64/d3d10core.dll", "third_party/dxvk/x32/d3d10core.dll", ()),
    ("SysWOW64/d3d9.dll", "third_party/dxvk/x32/d3d9.dll", ()),
    ("SysWOW64/d3d8.dll", "third_party/dxvk/x32/d3d8.dll", ()),
    ("tcc", "third_party/tcc", ("doc",)),
] + [("fonts/Liberation%s.ttf" % n, "third_party/liberation-fonts/Liberation%s.ttf" % n, ()) for n in
     ("Sans-Regular", "Sans-Bold", "Sans-Italic", "Sans-BoldItalic", "Serif-Regular", "Serif-Bold",
      "Serif-Italic", "Mono-Regular", "Mono-Bold")] + [
    ("fonts/DejaVuSans.ttf",               "third_party/dejavu-fonts/ttf/DejaVuSans.ttf", ()),
    ("fonts/DejaVuSansMono.ttf",           "third_party/dejavu-fonts/ttf/DejaVuSansMono.ttf", ()),
    ("fonts/NotoSansSymbols2-Regular.ttf", "third_party/noto-symbols2/NotoSansSymbols2-Regular.ttf", ()),
    ("fonts/NotoEmoji-Regular.ttf",        "third_party/noto-emoji/NotoEmoji-Regular.ttf", ()),
    ("fonts/Unifont.otf",                  "third_party/unifont/unifont-16.0.02.otf", ()),
]
