"""Writes build/build.ninja from tools/targets.py, and finds the compiler and Ninja."""
import datetime, glob, hashlib, json, os, shutil, subprocess, sys

import targets as T
import vpx_gen

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
VSWHERE = os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe")
VC_COMPONENT = "Microsoft.VisualStudio.Component.VC.Tools.x86.x64"


class SetupError(Exception):
    pass


# ------------------------------------------------------------------ tools

def find_visual_studio():
    """Folder of the newest Visual Studio or Build Tools that has the x64 C++ compiler, or None."""
    if not os.path.exists(VSWHERE):
        return None
    out = subprocess.run([VSWHERE, "-products", "*", "-latest", "-requires", VC_COMPONENT,
                          "-property", "installationPath"], capture_output=True, text=True).stdout.strip()
    return out.splitlines()[0] if out else None


def find_ninja(vs):
    for p in (os.environ.get("NINJA"), shutil.which("ninja"),
              vs and os.path.join(vs, "Common7", "IDE", "CommonExtensions", "Microsoft", "CMake",
                                  "Ninja", "ninja.exe")):
        if p and os.path.exists(p):
            return p
    return None


def find_nasm():
    for p in (os.environ.get("NASM"), shutil.which("nasm"),
              os.path.expandvars(r"%LOCALAPPDATA%\bin\NASM\nasm.exe"),
              r"C:\Program Files\NASM\nasm.exe",
              r"C:\Program Files (x86)\NASM\nasm.exe"):
        if p and os.path.exists(p):
            return p
    return None


def compiler_environment(vs):
    """The environment that vcvars64.bat sets. It takes seconds to run, so the result is kept
    in build/env.json until Visual Studio changes."""
    bat = os.path.join(vs, "VC", "Auxiliary", "Build", "vcvars64.bat")
    version = os.path.join(vs, "VC", "Auxiliary", "Build", "Microsoft.VCToolsVersion.default.txt")
    key = [bat, os.path.getmtime(version), os.environ.get("PATH", "")]
    cache = os.path.join(BUILD, "env.json")
    try:
        with open(cache, encoding="utf-8") as f:
            saved = json.load(f)
        if saved["key"] == key:
            return dict(os.environ, **saved["env"])
    except (OSError, ValueError, KeyError):
        pass
    out = subprocess.run('"%s" >nul && set' % bat, shell=True, capture_output=True, text=True)
    # Names in capitals, as in os.environ: "Path" and "PATH" must not both be passed on.
    env = dict(line.split("=", 1) for line in out.stdout.splitlines() if "=" in line[1:])
    env = {k.upper(): v for k, v in env.items() if os.environ.get(k) != v}
    if out.returncode or "INCLUDE" not in env:
        raise SetupError("the compiler environment cannot be set up with " + bat)
    env["VSLANG"] = "1033"                  # English messages: Ninja reads those of /showIncludes
    os.makedirs(BUILD, exist_ok=True)
    with open(cache, "w", encoding="utf-8") as f:
        json.dump({"key": key, "env": env}, f)
    return dict(os.environ, **env)


# ------------------------------------------------------------------ build.ninja

def esc(path):
    return path.replace("\\", "/").replace("$", "$$").replace(":", "$:").replace(" ", "$ ")


class Sources:
    """Finds source files by name below some folders."""

    def __init__(self, *folders):
        self.folders, self.files = folders, {}
        for folder in folders:
            for d, _, names in os.walk(os.path.join(ROOT, folder)):
                for n in names:
                    if n.lower().endswith((".c", ".cpp", ".asm", ".def")):
                        path = os.path.relpath(os.path.join(d, n), ROOT).replace("\\", "/")
                        if n.lower() in self.files:
                            raise SetupError("two files are named %s: %s and %s" % (n, self.files[n.lower()], path))
                        self.files[n.lower()] = path

    def find(self, name):
        if name.lower() not in self.files:
            raise SetupError("%s: no such file below %s (tools/targets.py)" % (name, ", ".join(self.folders)))
        return self.files[name.lower()]


def include_flags(*folders):
    """/I for every folder below folders that holds a header."""
    found = set()
    for folder in folders:
        for d, _, names in os.walk(os.path.join(ROOT, folder)):
            if any(n.endswith(".h") for n in names):
                found.add(os.path.relpath(d, ROOT).replace("\\", "/"))
    return ["/I" + d for d in sorted(found)]


def find_x86_toolchain(env):
    """Returns dict(cl, link, lib, libpaths) for the x86 MSVC cross-compiler, or None."""
    if not env:
        return None
    vc = env.get("VCTOOLSINSTALLDIR", "")
    sdk = env.get("WINDOWSSDKDIR", "")
    sdkver = env.get("WINDOWSSDKLIBVERSION", "").strip("\\/")
    bin32 = os.path.join(vc, "bin", "HostX64", "x86")
    cl32 = os.path.join(bin32, "cl.exe")
    ml32 = os.path.join(bin32, "ml.exe")
    link32 = os.path.join(bin32, "link.exe")
    lib32 = os.path.join(bin32, "lib.exe")
    if not (os.path.exists(cl32) and os.path.exists(ml32) and os.path.exists(link32) and os.path.exists(lib32)):
        return None
    libpaths = []
    for d in (os.path.join(sdk, "lib", sdkver, "um", "x86"),
              os.path.join(vc, "lib", "x86")):
        if os.path.isdir(d):
            libpaths.append('/LIBPATH:"%s"' % d)
    return dict(cl=cl32, ml=ml32, link=link32, lib=lib32, libpaths=libpaths)


class Writer:
    def __init__(self, nasm=None, x86=None):
        self.nasm = nasm
        self.x86 = x86
        self.lines = ["# Written by tools/ninja_gen.py from tools/targets.py. Do not edit.",
                      "ninja_required_version = 1.8", "builddir = build",
                      "msvc_deps_prefix = Note: including file:", "",
                      "rule cc", "  command = cl /showIncludes $flags /Fo$out $in", "  deps = msvc",
                      "  description = cc $in", "",
                      "rule asm", "  command = ml64 /nologo /c /W3 /Fo $out $in", "  description = asm $in", ""]
        if nasm:
            self.lines += ["rule nasm", '  command = "%s" -f win64 $flags -o $out $in' % nasm,
                           "  description = nasm $in", ""]
        self.lines += [
                      "rule link", "  command = link $flags /out:$target $in $libs",
                      "  restat = 1", "  description = link $target", "",
                      "rule lib", "  command = lib /nologo /OUT:$out @$out.rsp", "  rspfile = $out.rsp",
                      "  rspfile_content = $in_newline", "  description = lib $out", ""]
        if x86:
            lp = " ".join(x86["libpaths"])
            self.lines += [
                "rule cc32", '  command = "%s" /showIncludes $flags /Fo$out $in' % x86["cl"],
                "  deps = msvc", "  description = cc32 $in", "",
                "rule asm32", '  command = "%s" /nologo /c /W3 /Fo $out $in' % x86["ml"],
                "  description = asm32 $in", "",
                "rule link32", '  command = "%s" %s $flags /out:$target $in $libs' % (x86["link"], lp),
                "  restat = 1", "  description = link32 $target", "",
                "rule lib32", '  command = "%s" /nologo /OUT:$out @$out.rsp' % x86["lib"],
                "  rspfile = $out.rsp", "  rspfile_content = $in_newline",
                "  description = lib32 $out", ""]
        self.objects = {}
        self.boot = {}                      # file below build/esp -> file that the build makes

    def build(self, outputs, rule, inputs, extra=(), **variables):
        line = "build %s: %s %s" % (" ".join(map(esc, outputs)), rule, " ".join(map(esc, inputs)))
        if extra:
            line += " | " + " ".join(map(esc, extra))
        self.lines.append(line)
        for k, v in variables.items():
            self.lines.append("  %s = %s" % (k, v if isinstance(v, str) else " ".join(v)))

    def compile(self, source, obj, flags, rule=None):
        """One object; used by more than one program when the flags are the same."""
        obj = "build/obj/%s.obj" % obj
        if obj in self.objects:
            if self.objects[obj] != (source, flags, rule):
                raise SetupError("%s is made in two ways" % obj)
            return obj
        self.objects[obj] = (source, flags, rule)
        if rule == "nasm":
            extra = ("build/vpx_gen/vpx_config.asm",) if "libvpx/" in source else ()
            self.build([obj], "nasm", [source], extra=extra, flags=flags)
        elif rule == "asm32":
            self.build([obj], "asm32", [source])
        elif rule == "cc32":
            self.build([obj], "cc32", [source], flags=flags)
        elif source.endswith(".asm"):
            self.build([obj], "asm", [source])
        else:
            self.build([obj], "cc", [source], flags=flags)
        return obj


def have(package):
    p = T.PACKAGES[package]
    if not os.path.exists(os.path.join(ROOT, "third_party", *p["needs"].split("/"))):
        return False
    return all((os.path.isdir(vpx_gen.VPX_DIR) if lib == "libvpx" else bool(library_sources(lib))) for lib in p["libs"])


def _glob_third_party(patterns):
    files = []
    exclude = set()
    for p in patterns:
        if p.startswith("!"):
            for f in glob.glob(os.path.join(ROOT, "third_party", *p[1:].split("/"))):
                exclude.add(os.path.normcase(os.path.abspath(f)))
        else:
            files += sorted(glob.glob(os.path.join(ROOT, "third_party", *p.split("/"))), key=str.upper)
    return [os.path.relpath(f, ROOT).replace("\\", "/") for f in files
            if os.path.normcase(os.path.abspath(f)) not in exclude]


def library_sources(lib, nasm=None):
    if lib == "libvpx":
        use_simd = bool(nasm)
        if not use_simd:
            print("WARNING: NASM not found; building libvpx without SIMD (VP9 encoding will be slow)",
                  file=sys.stderr)
        c_base, c_avx, c_avx2, asm_files = vpx_gen.generate(use_simd=use_simd)
        if not c_base:
            return []
        result = [("build/vpx_gen/vpx_config.c", list(T.VPX_BASE_FLAGS), None)]
        result += [("third_party/" + f, list(T.VPX_BASE_FLAGS), None) for f in c_base]
        result += [("third_party/" + f, list(T.VPX_BASE_FLAGS) + ["/arch:AVX"], None) for f in c_avx]
        result += [("third_party/" + f, list(T.VPX_BASE_FLAGS) + ["/arch:AVX2"], None) for f in c_avx2]
        result += [("third_party/" + f, list(T.VPX_NASM_FLAGS), "nasm") for f in asm_files]
        return result
    result = []
    extra_cpp = []
    nasm_spec = T.LIBRARIES_NASM.get(lib) if nasm else None
    nasm_files = []
    if nasm_spec:
        nasm_files = _glob_third_party(nasm_spec[0])
        if nasm_files:
            extra_cpp = list(nasm_spec[2])
    for patterns, flags in T.LIBRARIES[lib]:
        files = _glob_third_party(patterns)
        if not files:
            return []
        result += [(f, flags + extra_cpp, None) for f in files]
    if nasm_files:
        result += [(f, list(nasm_spec[1]), "nasm") for f in nasm_files]
    return result


def write_version(src):
    """Writes build/out/version.c with monotonic NT-style build number + kernel source hash.
    Only rewrites the file when the build number, dirty state, or any kernel source/header changes,
    so every distinct kernel build gets a fresh stamp without triggering spurious relinks."""
    build_num = "0"
    try:
        r = subprocess.run(["git", "rev-list", "--count", "HEAD"], cwd=ROOT,
                           capture_output=True, text=True, timeout=5)
        if r.returncode == 0 and r.stdout.strip().isdigit():
            build_num = r.stdout.strip()
            s = subprocess.run(["git", "status", "--porcelain", "--untracked-files=no"], cwd=ROOT,
                               capture_output=True, text=True, timeout=5)
            if s.returncode == 0 and s.stdout.strip():
                build_num += "+"
    except (OSError, subprocess.TimeoutExpired):
        pass

    h = hashlib.sha256()
    kfiles = []
    for d, _, names in os.walk(os.path.join(ROOT, "kernel")):
        for n in names:
            if n.lower().endswith((".c", ".h", ".inl", ".asm")):
                kfiles.append(os.path.relpath(os.path.join(d, n), ROOT).replace("\\", "/"))
    for rel in sorted(kfiles):
        h.update(rel.encode("utf-8") + b"\0")
        with open(os.path.join(ROOT, rel), "rb") as f:
            h.update(f.read().replace(b"\r\n", b"\n"))
    build_hash = h.hexdigest()[:8]

    os.makedirs(os.path.join(BUILD, "out"), exist_ok=True)
    out = os.path.join(BUILD, "out", "version.c")
    marker = "/* petra-version: %s %s */\n" % (build_num, build_hash)
    if os.path.exists(out):
        with open(out, encoding="utf-8") as f:
            if f.readline() == marker:
                return "build/out/version.c"

    now = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
    text = (
        marker +
        'const char g_petra_build[] = "%s";\n'
        'const char g_petra_build_hash[] = "%s";\n'
        'const char g_petra_build_date[] = "%s";\n'
    ) % (build_num, build_hash, now)
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    return "build/out/version.c"


def add_kernel(w):
    src = Sources("kernel")
    inc = include_flags("kernel")
    ver_c = write_version(src)
    # In the order of the file names, whatever the folder: the order decides the layout of the file.
    names = sorted((n for n in src.files if n.endswith(".c")), key=str.upper) \
        + sorted(n for n in src.files if n.endswith(".asm"))
    objs = []
    rel_objs = []
    for n in names:
        stem = os.path.splitext(n)[0]
        if n == "proc.c":
            o_test = w.compile(src.files[n], "kernel/" + stem, T.FLAGS_KERNEL + inc + ["/DPETRA_TEST_BUILD=1"])
            o_rel = w.compile(src.files[n], "kernel/" + stem + "_release", T.FLAGS_KERNEL + inc)
            objs.append(o_test)
            rel_objs.append(o_rel)
        else:
            o = w.compile(src.files[n], "kernel/" + stem, T.FLAGS_KERNEL + inc)
            objs.append(o)
            rel_objs.append(o)
    ver_obj = w.compile(ver_c, "kernel/version", T.FLAGS_KERNEL + inc)
    objs.append(ver_obj)
    rel_objs.append(ver_obj)
    out = "build/out/BOOTX64.EFI"
    w.build([out], "link", objs, flags=T.LINK_KERNEL + ["/map:build/kernel.map"], target=out)
    w.boot["EFI/BOOT/BOOTX64.EFI"] = out
    out_rel = "build/out/BOOTX64-release.EFI"
    w.build([out_rel], "link", rel_objs, flags=T.LINK_KERNEL + ["/map:build/kernel-release.map"], target=out_rel)
    return out_rel


def add_bootsel(w):
    """Minimal UEFI A/B boot selector (boot/bootsel.c -> build/out/bootsel.efi)."""
    obj = w.compile("boot/bootsel.c", "boot/bootsel", T.FLAGS_KERNEL + ["/Ikernel/core"])
    out = "build/out/bootsel.efi"
    w.build([out], "link", [obj], flags=T.LINK_KERNEL, target=out)
    return out


def add_system_dlls(w):
    src = Sources("user")
    for dll in T.SYSTEM_DLLS:
        name = dll["name"]
        objs = []
        extra_flags = dll.get("flags", [])
        for entry in dll["sources"]:
            s, opt = entry if isinstance(entry, tuple) else (entry, {})
            if not dll["crt"]:
                flags = list(T.FLAGS_NTDLL) + ["/Iuser/ntdll", "/Iuser/ucrt"] + extra_flags + opt.get("flags", [])
                if s.endswith(".cpp"):
                    flags += ["/GR-", "/Zc:threadSafeInit-"]
            else:
                flags = (list(T.FLAGS_CPP) if s.endswith(".cpp") else list(T.FLAGS_CRT)) + extra_flags + opt.get("flags", [])
            objs.append(w.compile(src.find(s), "system/" + opt.get("object", os.path.splitext(s)[0]), flags))
        definition = src.find(name + ".def")
        out = "build/out/%s.dll" % name
        implib = "build/obj/system/%s.lib" % name
        flags = T.LINK_PROGRAM + ["/dll", "/base:0x%X" % dll["base"], "/def:" + definition,
                                  "/implib:" + implib]
        if not dll["crt"]:
            flags += ["/nodefaultlib", "/entry:DllMain"]
        deps = dll.get("imports", [])
        dep_libs = ["build/obj/system/%s.lib" % d for d in deps]
        libs = ([] if dll["crt"] else ["kernel32.lib"]) + dep_libs + dll.get("libs", [])
        w.build([out, implib], "link", objs, extra=[definition] + dep_libs, flags=flags, target=out,
                libs=libs)
        w.boot[name + ".dll"] = out


def add_system_dlls_32(w):
    if not w.x86:
        return
    src = Sources("user")
    for dll in T.SYSTEM_DLLS_32:
        name = dll["name"]
        objs = []
        extra_flags = dll.get("flags", [])
        for entry in dll["sources"]:
            s, opt = entry if isinstance(entry, tuple) else (entry, {})
            flags = list(T.FLAGS_NTDLL) + ["/Iuser/ntdll", "/Iuser/ucrt", "/Iuser/wow64"] + extra_flags + opt.get("flags", [])
            objs.append(w.compile(src.find(s), "system32/" + opt.get("object", os.path.splitext(s)[0]), flags, rule="cc32"))
        definition = src.find(dll.get("definition", name + ".def"))
        out = "build/out/SysWOW64/%s.dll" % name
        implib = "build/obj/system32/%s.lib" % name
        flags = T.LINK_PROGRAM_32 + ["/dll", "/base:0x%X" % dll["base"], "/def:" + definition,
                                     "/implib:" + implib, "/nodefaultlib", "/entry:DllMain@12"]
        deps = dll.get("imports", [])
        dep_libs = ["build/obj/system32/%s.lib" % d for d in deps]
        libs = ["kernel32.lib"] + dep_libs + dll.get("libs", [])
        w.build([out, implib], "link32", objs, extra=[definition] + dep_libs, flags=flags, target=out, libs=libs)
        w.boot["SysWOW64/" + name + ".dll"] = out


def add_crt0_32(w):
    """32-bit PetraOS /nodefaultlib startup library for WoW64 apps."""
    if not w.x86:
        return None
    c_flags = T.FLAGS_NTDLL
    core_objs = [
        w.compile("user/crt/petra_crt0.c", "crt32/petra_crt0", c_flags, rule="cc32"),
        w.compile("user/wow64/crt32_helpers.c", "crt32/crt32_helpers", c_flags, rule="cc32"),
        w.compile("user/wow64/crt32_tls.asm", "crt32/crt32_tls", [], rule="asm32"),
    ]
    main_obj = w.compile("user/crt/petra_crt0_main.c", "crt32/petra_crt0_main", c_flags, rule="cc32")
    winmain_obj = w.compile("user/crt/petra_crt0_winmain.c", "crt32/petra_crt0_winmain", c_flags, rule="cc32")
    w.build(["build/obj/crt32/petra_crt0.lib"], "lib32", core_objs)
    return dict(main=main_obj, winmain=winmain_obj, crt="build/obj/crt32/petra_crt0.lib",
                helpers=["build/obj/crt32/crt32_helpers.obj", "build/obj/crt32/crt32_tls.obj"])


def add_libraries(w):
    for lib in T.LIBRARIES:
        sources = library_sources(lib, nasm=w.nasm)
        base_counts = {}
        for s, _, _ in sources:
            b = os.path.splitext(os.path.basename(s))[0].lower()
            base_counts[b] = base_counts.get(b, 0) + 1
        objs = []
        for s, flags, rule in sources:
            b = os.path.splitext(os.path.basename(s))[0]
            if base_counts[b.lower()] > 1:
                rel = os.path.splitext(os.path.relpath(s, "third_party"))[0].replace("\\", "/").replace("/", "_")
                obj_name = "packages/%s/%s" % (lib, rel)
            else:
                obj_name = "packages/%s/%s" % (lib, b)
            c_flags = flags if rule == "nasm" else (T.FLAGS_PACKAGE + flags)
            objs.append(w.compile(s, obj_name, c_flags, rule=rule))
        if objs:
            w.build(["build/obj/packages/%s.lib" % lib], "lib", objs)


def add_crt0(w):
    """PetraOS /nodefaultlib startup and C++ support library for user apps."""
    c_flags = T.FLAGS_NTDLL
    cpp_flags = T.FLAGS_NTDLL + ["/EHsc", "/std:c++17"]
    core_objs = [
        w.compile("user/crt/petra_crt0.c", "crt/petra_crt0", c_flags),
        w.compile("user/crt/petra_crt0_asm.asm", "crt/petra_crt0_asm", []),
    ]
    cxx_obj = w.compile("user/crt/petra_cxx.cpp", "crt/petra_cxx", cpp_flags)
    main_obj = w.compile("user/crt/petra_crt0_main.c", "crt/petra_crt0_main", c_flags)
    winmain_obj = w.compile("user/crt/petra_crt0_winmain.c", "crt/petra_crt0_winmain", c_flags)
    w.build(["build/obj/crt/petra_crt0.lib"], "lib", core_objs)
    w.build(["build/obj/crt/petra_cxx.lib"], "lib", [cxx_obj])
    return dict(main=main_obj, winmain=winmain_obj,
                crt="build/obj/crt/petra_crt0.lib", cxx="build/obj/crt/petra_cxx.lib")


def add_programs(w, crt0, crt0_32=None):
    src = Sources("apps", "tests/programs")
    inc = include_flags("apps", "tests/programs") + ["/Ikernel/gpu"]        # petragpu_abi.h
    for p in T.PROGRAMS:
        name, kind = p["name"], p["kind"]
        is_x86 = (p.get("arch") == "x86")
        if is_x86 and not w.x86:
            continue
        cc_rule = "cc32" if is_x86 else None
        link_rule = "link32" if is_x86 else "link"
        obj_dir = "apps32/" if is_x86 else "apps/"
        base = {"tiny": T.FLAGS_TINY + ["/O2" if p.get("fast") else "/O1"],
                "crt": T.FLAGS_CRT, "cpp": T.FLAGS_CPP}[kind]
        main = name + (".cpp" if kind == "cpp" else ".c")
        objs = []
        uses_cpp = (kind == "cpp")
        for entry in [main] + p.get("sources", []):
            s, opt = entry if isinstance(entry, tuple) else (entry, {})
            if s.endswith(".cpp"):
                uses_cpp = True
            flags = list(T.FLAGS_CPP + ["/std:c++17"] if s.endswith(".cpp") and kind == "crt" else base)
            flags = [p.get("replace", {}).get(f, f) for f in flags]
            flags += p.get("flags", []) + opt.get("flags", []) + inc
            src_pkgs = opt.get("packages", [])
            if not src_pkgs and not any(isinstance(x, tuple) and "packages" in x[1] for x in p.get("sources", [])):
                src_pkgs = p.get("packages", [])
            for pkg in src_pkgs:
                if have(pkg):
                    flags += T.PACKAGES[pkg]["use"]
            objs.append(w.compile(src.find(s), obj_dir + opt.get("object", os.path.splitext(s)[0]), flags, rule=cc_rule))
        out = "build/out/" + name + (".dll" if p.get("dll") else ".exe")
        link = list(T.LINK_PROGRAM_32 if is_x86 else T.LINK_PROGRAM)
        outputs, libs = [out], []
        extra = []
        if kind == "tiny":
            if is_x86:
                objs += crt0_32["helpers"]
                entry_sym = "DllMain@12" if p.get("dll") else "entry"
            else:
                entry_sym = "DllMain" if p.get("dll") else "entry"
            link += ["/nodefaultlib", "/entry:" + entry_sym]
            libs = ["kernel32.lib"] if p.get("dll") else ["kernel32.lib", "user32.lib"]
        else:
            c0 = crt0_32 if is_x86 else crt0
            sys_dir = "system32" if is_x86 else "system"
            entry_obj = c0["winmain"] if p.get("window") else c0["main"]
            entry_sym = "petra_WinMainCRTStartup" if p.get("window") else "petra_mainCRTStartup"
            objs.append(entry_obj)
            link += ["/nodefaultlib", "/entry:" + entry_sym]
            crt_libs = [c0["crt"], "build/obj/%s/ucrtbase.lib" % sys_dir, "build/obj/%s/vcruntime140.lib" % sys_dir]
            if uses_cpp and not is_x86:
                crt_libs.insert(0, c0["cxx"])
            extra += crt_libs
            libs = crt_libs + ["kernel32.lib"]
        link.append("/subsystem:" + ("windows" if p.get("window") or p.get("dll") else "console"))
        if p.get("dll"):
            implib = "build/obj/%s%s.lib" % (obj_dir, name)
            link += ["/dll", "/implib:" + implib]
            outputs.append(implib)
        files = ["build/obj/%s%s.lib" % (obj_dir, n) for n in p.get("imports", [])]
        for pkg in p.get("packages", []):
            if have(pkg):
                files += ["build/obj/packages/%s.lib" % lib for lib in T.PACKAGES[pkg]["libs"]]
        w.build(outputs, link_rule, objs, extra=extra + files, flags=link + p.get("link", []), target=out,
                libs=libs + files + p.get("libs", []))
        w.boot[os.path.basename(out)] = out


def write(env=None):
    """Writes build/build.ninja. Returns {file of the boot volume: file made by the build}."""
    if env is None:
        vs = find_visual_studio()
        if vs:
            env = compiler_environment(vs)
    w = Writer(nasm=find_nasm(), x86=find_x86_toolchain(env))
    kernel_release = add_kernel(w)
    bootsel = add_bootsel(w)
    add_system_dlls(w)
    add_system_dlls_32(w)
    crt0 = add_crt0(w)
    crt0_32 = add_crt0_32(w)
    add_libraries(w)
    add_programs(w, crt0, crt0_32)
    for target, out in sorted(w.boot.items()):
        name = os.path.splitext(os.path.basename(target))[0]
        if target.startswith("SysWOW64/"):
            phony = "syswow64_" + name
        elif name == "BOOTX64":
            phony = "kernel"
        else:
            phony = name
        w.build([phony], "phony", [out])
    w.build(["kernel-release"], "phony", [kernel_release])
    w.build(["bootsel"], "phony", [bootsel])
    w.build(["all"], "phony", sorted(w.boot.values()) + [kernel_release, bootsel])
    w.lines += ["default all", ""]
    os.makedirs(os.path.join(BUILD, "out"), exist_ok=True)
    os.makedirs(os.path.join(BUILD, "out", "SysWOW64"), exist_ok=True)
    text = "\n".join(w.lines)
    path = os.path.join(BUILD, "build.ninja")
    old = open(path, encoding="utf-8").read() if os.path.exists(path) else None
    if old != text:
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
    return w.boot
