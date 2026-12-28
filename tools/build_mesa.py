"""Build Mesa 26.3.1 RADV + ACO (vulkan_radeon.dll) for PetraOS.

Syncs the tracked PetraOS winsys files from user/radv_petra/ into
third_party/mesa/src/amd/vulkan/winsys/petra/, runs Meson configure if
build/mesa-radv does not yet exist, compiles vulkan_radeon.dll, and copies
it to build/esp/vulkan_radeon.dll when build/esp is present.
"""
import argparse, json, os, shutil, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fetch

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MESA_SRC = os.path.join(ROOT, "third_party", "mesa")
WINSYS_SRC = os.path.join(ROOT, "user", "radv_petra")
WINSYS_DST = os.path.join(MESA_SRC, "src", "amd", "vulkan", "winsys", "petra")
ABI_SRC = os.path.join(ROOT, "kernel", "gpu", "petragpu_abi.h")
NVK_WINSYS_SRC = os.path.join(ROOT, "user", "nvk_petra")
NVK_WINSYS_DST = os.path.join(MESA_SRC, "src", "nouveau", "vulkan", "nvkmd", "petra")
NVK_ABI_SRC = os.path.join(ROOT, "kernel", "gpu", "petranv_abi.h")

ARCH_CFG = {
    "x64": dict(
        build_dir=os.path.join(ROOT, "build", "mesa-radv"),
        nvk_build_dir=os.path.join(ROOT, "build", "mesa-nvk"),
        esp_dll=os.path.join(ROOT, "build", "esp", "vulkan_radeon.dll"),
        nvk_esp_dll=os.path.join(ROOT, "build", "esp", "vulkan_nouveau.dll"),
        env_cache=os.path.join(ROOT, "build", "env.json"),
        vcvars="vcvars64.bat",
    ),
    "x86": dict(
        build_dir=os.path.join(ROOT, "build", "mesa-radv-x86"),
        nvk_build_dir=os.path.join(ROOT, "build", "mesa-nvk-x86"),
        esp_dll=os.path.join(ROOT, "build", "esp", "SysWOW64", "vulkan_radeon.dll"),
        nvk_esp_dll=os.path.join(ROOT, "build", "esp", "SysWOW64", "vulkan_nouveau.dll"),
        env_cache=os.path.join(ROOT, "build", "env-x86.json"),
        vcvars="vcvarsamd64_x86.bat",
    ),
}

MESON_OPTS = [
    "-Dbuildtype=release",
    "-Dvulkan-drivers=amd",
    "-Dgallium-drivers=",
    "-Dllvm=disabled",
    "-Dplatforms=windows",
    "-Dopengl=false",
    "-Dgles1=disabled",
    "-Dgles2=disabled",
    "-Degl=disabled",
    "-Dglx=disabled",
    "-Dshader-cache=disabled",
    "-Dvideo-codecs=",
    "-Db_vscrt=mt",
    "-Dwrap_mode=forcefallback",
    "-Dc_args=/wd4189",
    "-Dcpp_args=/wd4189",
    "-Dzlib:default_library=static",
]


def _load_vs_env(cfg):
    env_cache = cfg["env_cache"]
    if os.path.exists(env_cache):
        with open(env_cache, encoding="utf-8") as f:
            return {k.upper(): v for k, v in json.load(f)["env"].items()}
    import ninja_gen
    vs = ninja_gen.find_visual_studio()
    if not vs:
        raise RuntimeError("Visual Studio not found for %s" % cfg["vcvars"])
    bat = os.path.join(vs, "VC", "Auxiliary", "Build", cfg["vcvars"])
    out = subprocess.run('"%s" >nul && set' % bat, shell=True, capture_output=True, text=True)
    if out.returncode:
        raise RuntimeError("failed to run " + bat)
    vs_env = dict(line.split("=", 1) for line in out.stdout.splitlines() if "=" in line[1:])
    vs_env = {k.upper(): v for k, v in vs_env.items() if os.environ.get(k) != v}
    vs_env["VSLANG"] = "1033"
    os.makedirs(os.path.dirname(env_cache), exist_ok=True)
    with open(env_cache, "w", encoding="utf-8") as f:
        json.dump({"env": vs_env}, f)
    return vs_env


def build_env(arch):
    env = {k.upper(): v for k, v in os.environ.items()}
    env.update(_load_vs_env(ARCH_CFG[arch]))
    tools = os.path.join(ROOT, "third_party", "mesa-tools")
    cargo_bin = os.path.join(os.path.expanduser("~"), ".cargo", "bin")
    local_libclang = os.path.join(tools, "libclang", "clang", "native")
    llvm_bin = r"C:\Program Files\LLVM\bin"
    extra = [
        tools,
        os.path.join(tools, "glslang", "bin"),
        os.path.join(tools, "winflexbison"),
        cargo_bin,
        local_libclang,
        llvm_bin,
        os.path.dirname(sys.executable),
        os.path.join(os.path.dirname(sys.executable), "Scripts"),
    ]
    existing = [p for p in extra if os.path.isdir(p)]
    env["PATH"] = os.pathsep.join(existing + [env.get("PATH", "")])
    if "LIBCLANG_PATH" not in env:
        if os.path.isfile(os.path.join(local_libclang, "libclang.dll")):
            env["LIBCLANG_PATH"] = local_libclang
        elif os.path.isdir(llvm_bin):
            env["LIBCLANG_PATH"] = llvm_bin
    return env


def _copy_if_changed(sp, dp):
    with open(sp, "rb") as f:
        data = f.read()
    if os.path.exists(dp):
        with open(dp, "rb") as f:
            if f.read() == data:
                return False
    with open(dp, "wb") as f:
        f.write(data)
    return True


def sync_winsys():
    os.makedirs(WINSYS_DST, exist_ok=True)
    changed = 0
    for fn in sorted(os.listdir(WINSYS_SRC)):
        sp = os.path.join(WINSYS_SRC, fn)
        dp = os.path.join(WINSYS_DST, fn)
        if not os.path.isfile(sp):
            continue
        if _copy_if_changed(sp, dp):
            changed += 1
    if os.path.isfile(ABI_SRC):
        if _copy_if_changed(ABI_SRC, os.path.join(WINSYS_DST, "petragpu_abi.h")):
            changed += 1
    if changed:
        print("build_mesa: synced %d file(s) into winsys/petra/" % changed)


def sync_nvk_winsys():
    if not os.path.isdir(NVK_WINSYS_SRC):
        return
    os.makedirs(NVK_WINSYS_DST, exist_ok=True)
    changed = 0
    for fn in sorted(os.listdir(NVK_WINSYS_SRC)):
        sp = os.path.join(NVK_WINSYS_SRC, fn)
        dp = os.path.join(NVK_WINSYS_DST, fn)
        if not os.path.isfile(sp):
            continue
        if _copy_if_changed(sp, dp):
            changed += 1
    if os.path.isfile(NVK_ABI_SRC):
        if _copy_if_changed(NVK_ABI_SRC, os.path.join(NVK_WINSYS_DST, "petranv_abi.h")):
            changed += 1
    if changed:
        print("build_mesa: synced %d file(s) into nvkmd/petra/" % changed)


def _rust_remap_args(env):
    """Return rustc --remap-path-prefix flags that strip host user/toolchain paths."""
    home = os.path.expanduser("~")
    rustup = env.get("RUSTUP_HOME") or os.path.join(home, ".rustup")
    cargo = env.get("CARGO_HOME") or os.path.join(home, ".cargo")
    pairs = [
        (rustup, "/rustup"),
        (cargo, "/cargo"),
        (home, "/user"),
        (ROOT, "/src"),
    ]
    args = []
    seen = set()
    for src, dst in pairs:
        if not src:
            continue
        for variant in (os.path.normpath(src), os.path.normpath(src).replace("\\", "/")):
            if variant and variant not in seen:
                seen.add(variant)
                args.append(f"--remap-path-prefix={variant}={dst}")
    return args


def _write_nvk_x86_machine_files(mesa_build, env_x86, env_x64):
    """Write Meson cross/native files so x86 NVK compiles C/Rust for i686 while
    building Rust proc-macros (paste, nak_ir_proc, etc.) natively for x86_64."""
    os.makedirs(mesa_build, exist_ok=True)

    def _find(tool, env):
        p = shutil.which(tool, path=env.get("PATH", ""))
        if not p:
            raise RuntimeError("build_mesa (nvk/x86): %s not found in PATH" % tool)
        return p.replace("\\", "/")

    def _ini_list(items):
        return "[" + ", ".join("'" + s.replace("\\", "/").replace("'", "''") + "'" for s in items) + "]"

    def _ini_list_lit(items):
        return "[" + ", ".join("'" + s.replace("'", "''") + "'" for s in items) + "]"

    cl_x86 = _find("cl.exe", env_x86)
    lib_x86 = _find("lib.exe", env_x86)
    link_x86 = _find("link.exe", env_x86)
    cl_x64 = _find("cl.exe", env_x64)
    lib_x64 = _find("lib.exe", env_x64)
    link_x64 = _find("link.exe", env_x64)
    rustc = _find("rustc.exe", env_x64)

    x64_libpaths = [d for d in env_x64.get("LIB", "").split(os.pathsep) if d and os.path.isdir(d)]
    x64_incpaths = [d for d in env_x64.get("INCLUDE", "").split(os.pathsep) if d and os.path.isdir(d)]
    remap = _rust_remap_args(env_x64)
    rust_x64 = [rustc] + remap + ["-C", "linker=" + link_x64]
    for d in x64_libpaths:
        rust_x64 += ["-C", "link-arg=/LIBPATH:" + d.replace("\\", "/")]

    rust_x86 = [rustc, "--target=i686-pc-windows-msvc"] + remap + ["-C", "linker=" + link_x86]

    cross_path = os.path.join(mesa_build, "x86-cross.ini")
    native_path = os.path.join(mesa_build, "x64-native.ini")

    cross_txt = (
        "[binaries]\n"
        f"c = {_ini_list([cl_x86])}\n"
        f"cpp = {_ini_list([cl_x86])}\n"
        f"ar = {_ini_list([lib_x86])}\n"
        f"rust = {_ini_list_lit(rust_x86)}\n"
        "\n[properties]\n"
        "needs_exe_wrapper = false\n"
        "\n[host_machine]\n"
        "system = 'windows'\n"
        "cpu_family = 'x86'\n"
        "cpu = 'i686'\n"
        "endian = 'little'\n"
    )
    native_txt = (
        "[binaries]\n"
        f"c = {_ini_list([cl_x64])}\n"
        f"cpp = {_ini_list([cl_x64])}\n"
        f"ar = {_ini_list([lib_x64])}\n"
        f"rust = {_ini_list_lit(rust_x64)}\n"
        "\n[built-in options]\n"
        f"c_args = {_ini_list(['/I' + d for d in x64_incpaths])}\n"
        f"cpp_args = {_ini_list(['/I' + d for d in x64_incpaths])}\n"
        f"c_link_args = {_ini_list(['/LIBPATH:' + d for d in x64_libpaths])}\n"
        f"cpp_link_args = {_ini_list(['/LIBPATH:' + d for d in x64_libpaths])}\n"
    )
    with open(cross_path, "w", encoding="utf-8") as f:
        f.write(cross_txt)
    with open(native_path, "w", encoding="utf-8") as f:
        f.write(native_txt)
    return cross_path, native_path


def build_arch(arch, reconfigure, cur_stamp, driver="radv"):
    cfg = ARCH_CFG[arch]
    if driver == "nvk":
        mesa_build = cfg["nvk_build_dir"]
        dll_out = os.path.join(mesa_build, "src", "nouveau", "vulkan", "vulkan_nouveau.dll")
        esp_dll = cfg["nvk_esp_dll"]
        opts = [("-Dvulkan-drivers=nouveau" if o == "-Dvulkan-drivers=amd" else o) for o in MESON_OPTS]
    else:
        mesa_build = cfg["build_dir"]
        dll_out = os.path.join(mesa_build, "src", "amd", "vulkan", "vulkan_radeon.dll")
        esp_dll = cfg["esp_dll"]
        opts = list(MESON_OPTS)
    stamp_file = os.path.join(mesa_build, ".mesa-stamp")

    if os.path.isdir(mesa_build):
        prev_stamp = None
        try:
            with open(stamp_file, encoding="utf-8") as f:
                prev_stamp = f.read()
        except OSError:
            pass
        if prev_stamp != cur_stamp:
            print("build_mesa (%s/%s): mesa source/patch stamp changed; wiping %s" % (driver, arch, mesa_build))
            shutil.rmtree(mesa_build)

    env = build_env(arch)
    if driver == "nvk":
        remap = _rust_remap_args(env)
        opts.append("-Drust_args=" + repr(remap))
        prev_rf = env.get("RUSTFLAGS", "").strip()
        env["RUSTFLAGS"] = (prev_rf + " " if prev_rf else "") + " ".join(remap)
    meson_cmd = [sys.executable, "-m", "mesonbuild.mesonmain"]

    if reconfigure or not os.path.exists(os.path.join(mesa_build, "build.ninja")):
        extra_files = []
        if driver == "nvk" and arch == "x86":
            env_x64 = build_env("x64")
            cross_path, native_path = _write_nvk_x86_machine_files(mesa_build, env, env_x64)
            extra_files = ["--cross-file", cross_path, "--native-file", native_path]
        cmd = meson_cmd + ["setup", mesa_build, MESA_SRC] + extra_files + opts
        if os.path.exists(os.path.join(mesa_build, "build.ninja")):
            cmd.append("--reconfigure")
        r = subprocess.run(cmd, env=env)
        if r.returncode != 0:
            return r.returncode
        with open(stamp_file, "w", encoding="utf-8") as f:
            f.write(cur_stamp)

    r = subprocess.run(meson_cmd + ["compile", "-C", mesa_build], env=env)
    if r.returncode != 0:
        return r.returncode

    os.makedirs(os.path.dirname(esp_dll), exist_ok=True)
    if os.path.isdir(os.path.dirname(esp_dll)):
        shutil.copy2(dll_out, esp_dll)
        print("build_mesa (%s/%s): copied %s (%d bytes)" % (driver, arch, esp_dll, os.path.getsize(esp_dll)))
    return 0


def main():
    ap = argparse.ArgumentParser(description="Build Mesa RADV/NVK for PetraOS")
    ap.add_argument("--reconfigure", action="store_true", help="re-run meson setup")
    ap.add_argument("--arch", choices=["x64", "x86", "both"], default="x64",
                    help="target architecture (default: x64)")
    ap.add_argument("--driver", choices=["radv", "nvk", "all"], default="radv",
                    help="Vulkan driver to build (default: radv)")
    args = ap.parse_args()

    if not os.path.isfile(os.path.join(MESA_SRC, "meson.build")):
        print("build_mesa: third_party/mesa missing; run 'petra setup' first", file=sys.stderr)
        return 1

    if not fetch.is_current("mesa"):
        print("build_mesa: third_party/mesa does not match tools/packages.json or tools/mesa.patch; "
              "run 'petra setup' first", file=sys.stderr)
        return 1

    sync_winsys()
    sync_nvk_winsys()
    cur_stamp = fetch.stamp("mesa")
    arches = ["x64", "x86"] if args.arch == "both" else [args.arch]
    drivers = ["radv", "nvk"] if args.driver == "all" else [args.driver]
    if "nvk" in drivers:
        env_chk = build_env("x64")
        missing = [t for t in ("rustc", "cbindgen", "bindgen") if not shutil.which(t, path=env_chk["PATH"])]
        if missing:
            print("build_mesa (nvk): missing host tools required by Mesa NVK/NAK: %s\n"
                  "  Install via: cargo install cbindgen bindgen-cli (and LLVM/libclang)\n"
                  "  nvkmd/petra C sources are synced at %s" % (", ".join(missing), NVK_WINSYS_DST),
                  file=sys.stderr)
            return 1
    for drv in drivers:
        for arch in arches:
            rc = build_arch(arch, args.reconfigure, cur_stamp, driver=drv)
            if rc != 0:
                return rc
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
