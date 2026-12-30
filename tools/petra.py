#!/usr/bin/env python3
"""PetraOS commands. Started by petra.cmd, build.cmd and run.cmd.

  petra setup                check the tools and fetch the packages of third_party/
  petra build [target ...]   build everything, or only the named programs ("kernel" is the kernel)
  petra check [options]      run static source checks (--all, --self-test, --update-baseline, --accept-baseline)
  petra run [QEMU options]   start PetraOS in QEMU
  petra test [options]       run the checks; petra test --help lists the options
  petra usb <drive>          check the boot files and copy them to a FAT32 USB stick
  petra usb-img [out.img]    build a Live or Installer (--mode installer) GPT USB image
  petra system-img [out.img] build the standalone ready-made FAT32 system partition image
  petra release [options]    build all release files into local/release/<version>/
  petra ping|push|pull|exec|screen|wm|input|reload|push-os   control/update a PetraOS machine ('dev on')
  petra clean                delete what the build and the tests made
  petra help [command]       this text, or more about a command

Folders:
  build/        generated files only; build/esp is the boot ramdisk (C:\\PetraOS\\system\\)
  third_party/  fetched packages (tools/packages.json)
  local/        your files: disk.img (drive C: in QEMU), boot/ (copied onto the boot volume),
                fonts/ (Inter and JetBrains Mono for tools/mkfont.ps1), firmware/,
                settings.txt (lines NAME=value, for example QEMU_DIR=D:\\qemu)
"""
import hashlib, json, os, re, shutil, subprocess, sys, time

import check_rules, dev_client, fetch, ninja_gen, targets

ROOT = ninja_gen.ROOT
BUILD = ninja_gen.BUILD
ESP = os.path.join(BUILD, "esp")
LOCAL = os.path.join(ROOT, "local")
LOCAL_BOOT = os.path.join(LOCAL, "boot")
MANIFEST = os.path.join(BUILD, "esp-files.json")

# Limits of the boot loader (kernel.h, boot.c)
MAX_FILES, MAX_DIRS, MAX_SUBFILES, MAX_SUB_BYTES = 128, 64, 448, 256 << 20

# What build and tests put below build/. "petra clean" deletes these and nothing else.
GENERATED = ("esp", "out", "obj", "appobj", "build.ninja", ".ninja_log", ".ninja_deps", "env.json",
             "esp-files.json", "kernel.map", "kernel-release.map", "vars.fd", "vars-test.fd", "testimg", "test-disk.img",
             "test-ntfs.img", "test-grab.ppm", "test-shot.png", "browser-check.ppm")

HELP_RUN = """petra run [QEMU options]

The machine has 4 CPUs (QEMU's "max" model, which has AVX2), 2 GB of RAM, a display of 1360x768, an NVMe
disk and an Intel 82574L network card. The terminal is the serial console. PetraOS gets the
address 10.0.2.15 and reaches this computer at 10.0.2.2; nothing can connect into it.

Environment variables, or lines of local/settings.txt:
  PETRA_CPUS=8           number of CPUs
  PETRA_MEM=8G           RAM
  PETRA_VGAMEM=16        display memory in MB; more offers larger displays
  PETRA_DISK=path.img    another disk image, or 0 for none. Default: local/disk.img, made empty
                         (8 GB, a sparse file) when it does not exist. tools/mkdisk.py makes others.
  PETRA_USB_DISK=1       attach the disk as a USB flash drive
  PETRA_NET=0            no network card
  PETRA_DEV_FWD=7777     forward host 127.0.0.1:<port> to guest port 7777 (for 'dev on')
  QEMU_DIR=path          folder of QEMU, default C:\\Program Files\\qemu"""

HELP_DEV = """petra <ping|push|pull|exec|screen|wm|input> [--host <ip[:port]>] [--key <token>] ...

Controls a running PetraOS machine where 'dev on' has been started at the console.
Defaults can be stored in local/settings.txt:
  PETRA_DEV_HOST=192.168.1.100
  PETRA_DEV_PORT=7777
  PETRA_DEV_KEY=<token or contents of C:\\PetraOS\\dev.key>

Commands:
  petra ping                                     query status, IP, free RAM/disk, GPU
  petra push [--build] <file|target> [C:\\dest]  upload file to C: with SHA-256 verify
  petra pull <remote> [local]                    download file from C: or W: (system files under C:\\PetraOS\\system\\)
  petra exec <command...>                        run command/program and stream output
  petra screen [out.png]                         capture live desktop PNG over LAN
  petra wm [--json]                              list open windows and screen/cursor state
  petra input <move|click|wheel|key|type|wait>... inject chained mouse/keyboard input
  petra reload [C:\\BOOTX64.EFI] [--no-overlay]  hot-reload kernel in RAM (kexec)
  petra push-os [--all] [--no-build]             build, push kernel + DLLs/apps, and hot-reload"""


def fail(text):
    raise SystemExit("petra: " + text)


def load_settings():
    path = os.path.join(LOCAL, "settings.txt")
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            for line in f:
                name, eq, value = line.strip().partition("=")
                if eq and not name.startswith("#"):
                    os.environ.setdefault(name.strip(), value.strip())


def files_below(folder):
    """Relative paths with / of all files below folder."""
    for d, _, names in os.walk(folder):
        for n in names:
            yield os.path.relpath(os.path.join(d, n), folder).replace("\\", "/")


# ------------------------------------------------------------------ personal files

def move_personal_files(known):
    """Before local/ existed, the disk image and files added by hand were below build/. Moves them
    to local/. known: the files of the boot volume that the build makes or made."""
    old_disk, disk = os.path.join(BUILD, "disk.img"), os.path.join(LOCAL, "disk.img")
    if os.path.exists(old_disk) and not os.path.exists(disk):
        os.makedirs(LOCAL, exist_ok=True)
        try:
            os.rename(old_disk, disk)
        except OSError as e:
            fail("build\\disk.img cannot be moved to local\\disk.img: %s. Close QEMU and try again." % e)
        print("moved build\\disk.img to local\\disk.img")
    elif os.path.exists(old_disk):
        print("note: build\\disk.img is not used, because local\\disk.img exists")
    for name in ("fonts", "firmware"):      # sources of tools/mkfont.ps1; graphics card firmware
        old, new = os.path.join(BUILD, name), os.path.join(LOCAL, name)
        if os.path.isdir(old) and not os.path.exists(new):
            os.makedirs(LOCAL, exist_ok=True)
            os.rename(old, new)
            print("moved build\\%s to local\\%s" % (name, name))
    if not os.path.isdir(ESP):
        return
    moved = set()
    for f in sorted(files_below(ESP)):
        if f in known or f == "NvVars":     # NvVars: settings that the UEFI firmware writes
            continue
        target = os.path.join(LOCAL_BOOT, f)
        if os.path.exists(target):
            continue
        os.makedirs(os.path.dirname(target), exist_ok=True)
        shutil.move(os.path.join(ESP, f), target)
        moved.add(f.split("/")[0])
    for name in sorted(moved):
        print("moved build\\esp\\%s to local\\boot: it is not made by the build" % name)


# ------------------------------------------------------------------ boot volume

def boot_volume(made):
    """{file below build/esp: source}: the files the build makes, fetched files, local/boot."""
    result = {}
    for name, source in made.items():
        result[name] = os.path.join(ROOT, source)
    for name, source, without in targets.BOOT_FILES:
        path = os.path.join(ROOT, source)
        if os.path.isdir(path):
            for f in files_below(path):
                if f.split("/")[0] not in without and f != fetch.STAMP:
                    result[name + "/" + f] = os.path.join(path, f)
        elif os.path.exists(path):
            result[name] = path
    return result


def read_manifest():
    try:
        with open(MANIFEST, encoding="utf-8") as f:
            return set(json.load(f))
    except (OSError, ValueError):
        return set()


def copy_file(source, target):
    for attempt in range(20):               # a virus scanner can hold a new program for a moment
        try:
            shutil.copy2(source, target)
            return
        except PermissionError:
            time.sleep(0.25)
    fail("%s cannot be written. Is it in use (QEMU)?" % target)


def stage(files):
    """Makes build/esp hold exactly files and those of local/boot."""
    local = {}
    for f in files_below(LOCAL_BOOT):
        if f in files:
            print("local\\boot\\%s is not used: the build makes a file of this name" % f.replace("/", "\\"))
        else:
            local[f] = os.path.join(LOCAL_BOOT, f)
    wanted = {f: s for f, s in dict(files, **local).items() if os.path.exists(s)}
    for f in read_manifest() - set(wanted) - set(files):
        if os.path.exists(os.path.join(ESP, f)):
            os.remove(os.path.join(ESP, f))
    for f, source in wanted.items():
        target = os.path.join(ESP, f)
        st = os.stat(source)
        if os.path.exists(target):
            old = os.stat(target)
            if old.st_size == st.st_size and abs(old.st_mtime - st.st_mtime) < 2.1:
                continue
        os.makedirs(os.path.dirname(target), exist_ok=True)
        copy_file(source, target)
    for d, dirs, names in os.walk(ESP, topdown=False):
        if d != ESP and not os.listdir(d):
            os.rmdir(d)
    with open(MANIFEST, "w", encoding="utf-8") as f:
        json.dump(sorted(wanted), f, indent=0)
    root = [f for f in wanted if "/" not in f]
    sub = [f for f in wanted if "/" in f and not f.startswith("EFI/")]
    folders = {os.path.dirname(f) for f in sub}
    folders |= {"/".join(d.split("/")[:i]) for d in folders for i in range(1, d.count("/") + 1)}
    size = sum(os.path.getsize(wanted[f]) for f in sub)
    for text, n, limit in (("files in the root", len(root), MAX_FILES), ("folders", len(folders), MAX_DIRS),
                           ("files in folders", len(sub), MAX_SUBFILES), ("bytes in folders", size, MAX_SUB_BYTES)):
        if n > limit:
            print("WARNING: the boot volume has %d %s; the boot loader reads %d" % (n, text, limit))
    return len(wanted)


# ------------------------------------------------------------------ commands

def qemu_dir():
    return os.environ.get("QEMU_DIR", r"C:\Program Files\qemu")


def cmd_setup(args):
    ok = True

    def report(name, found, hint):
        print("  %-8s %-22s %s" % ("ok" if found else "MISSING", name, found or hint))
        return bool(found)

    print("Tools:")
    report("Python", sys.version.split()[0], "")
    vs = ninja_gen.find_visual_studio()
    ok &= report("C++ Build Tools", vs, 'winget install Microsoft.VisualStudio.2022.BuildTools --override '
                 '"--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"')
    if vs:
        env = ninja_gen.compiler_environment(vs)
        ok &= report("  compiler", env.get("VCTOOLSVERSION"), "")
        ok &= report("  Windows SDK", env.get("WINDOWSSDKVERSION", "").strip("\\"), "add it in the Visual Studio Installer")
        ok &= report("  Ninja", ninja_gen.find_ninja(vs), "winget install Ninja-build.Ninja")
    qemu = os.path.join(qemu_dir(), "qemu-system-x86_64.exe")
    if os.path.exists(qemu):
        version = subprocess.run([qemu, "--version"], capture_output=True, text=True).stdout.splitlines()[0]
    else:
        version = None
    report("QEMU (run, test)", version, "winget install SoftwareFreedomConservancy.QEMU, or set QEMU_DIR")
    print("Packages (third_party):")
    failed = fetch.fetch_all(renew_certificates="--update-certificates" in args)
    for text in failed:
        print("  FAILED " + text)
    if not failed:
        print("  ok       %d packages" % len(fetch.packages()))
    print("Ready: build.cmd builds PetraOS." if ok and not failed else "Not complete, see above.")
    return 0 if ok and not failed else 1


def cmd_check(args):
    return check_rules.main(args)


def cmd_build(args):
    errors, warnings = check_rules.run_checks()
    for w in warnings:
        print("WARNING: " + w)
    if errors:
        for e in errors:
            print("ERROR: " + e)
        print("\nBuild FAILED (%d source check error(s))" % len(errors))
        return 1
    vs = ninja_gen.find_visual_studio()
    ninja = ninja_gen.find_ninja(vs)
    if not vs or not ninja:
        fail("the compiler or Ninja is missing; petra setup says how to install it")
    for text in fetch.fetch_all():
        print("note: built without a package: " + text)
    env = ninja_gen.compiler_environment(vs)
    made = ninja_gen.write(env)
    files = boot_volume(made)
    move_personal_files(set(files) | read_manifest())
    names = [a for a in args if not a.startswith("-")]
    options = [a for a in args if a.startswith("-")]
    r = subprocess.run([ninja, "-f", "build/build.ninja"] + options + (names or ["all"]), cwd=ROOT,
                       env=env)
    if r.returncode:
        print("\nBuild FAILED")
        return r.returncode
    n = stage(files)
    print("Build OK: build\\esp (%d files)" % n)
    return 0


def cmd_run(args):
    qemu = os.path.join(qemu_dir(), "qemu-system-x86_64.exe")
    share = os.path.join(qemu_dir(), "share")
    if not os.path.exists(qemu):
        fail('QEMU not found in "%s": install it or set QEMU_DIR' % qemu_dir())
    if not os.path.exists(os.path.join(ESP, "EFI", "BOOT", "BOOTX64.EFI")):
        fail("build\\esp\\EFI\\BOOT\\BOOTX64.EFI not found: run build.cmd first")
    # A copy of the UEFI variable store, so that the firmware never writes to build/esp.
    if not os.path.exists(os.path.join(BUILD, "vars.fd")):
        shutil.copyfile(os.path.join(share, "edk2-i386-vars.fd"), os.path.join(BUILD, "vars.fd"))

    def option(name, default):
        return os.environ.get(name) or default

    disk = option("PETRA_DISK", os.path.join("local", "disk.img"))
    disk_args = []
    if disk != "0":
        if disk == os.path.join("local", "disk.img"):
            move_personal_files({f for f in files_below(ESP)})
            if not os.path.exists(os.path.join(ROOT, disk)):
                os.makedirs(LOCAL, exist_ok=True)
                subprocess.run([sys.executable, os.path.join("tools", "mkdisk.py"), disk, "--size", "8G",
                                "--add", next(s for t, s, _ in targets.BOOT_FILES if t == "readme.txt")],
                               cwd=ROOT, stdout=subprocess.DEVNULL)
        if not os.path.exists(os.path.join(ROOT, disk)):
            print('No disk: "%s" is missing' % disk)
        elif option("PETRA_USB_DISK", "0") == "1":
            disk_args = ["-device", "qemu-xhci,id=xhci", "-drive", "file=%s,format=raw,if=none,id=u0" % disk,
                         "-device", "usb-storage,bus=xhci.0,drive=u0"]
        else:
            disk_args = ["-drive", "file=%s,format=raw,if=none,id=nvm" % disk,
                         "-device", "nvme,drive=nvm,serial=petra1"]
    dev_fwd = option("PETRA_DEV_FWD", "")
    netdev = "user,id=n0" + ((",hostfwd=tcp:127.0.0.1:%s-:%d" % (dev_fwd, dev_client.DEV_DEFAULT_PORT)) if dev_fwd else "")
    net = [] if option("PETRA_NET", "1") == "0" else ["-netdev", netdev, "-device", "e1000e,netdev=n0"]
    command = [qemu, "-machine", "q35", "-cpu", "max", "-smp", option("PETRA_CPUS", "4"),
               "-m", option("PETRA_MEM", "2G"), "-net", "none"] + net + [
               "-rtc", "base=localtime", "-vga", "none",
               "-device", "VGA,vgamem_mb=" + option("PETRA_VGAMEM", "4"),
               "-drive", "if=pflash,format=raw,readonly=on,file=" + os.path.join(share, "edk2-x86_64-code.fd"),
               "-drive", "if=pflash,format=raw,file=build\\vars.fd",
               "-drive", "format=raw,file=fat:rw:build\\esp"] + disk_args + ["-serial", "mon:stdio"] + args
    process = subprocess.Popen(command, cwd=ROOT)
    while True:
        try:
            return process.wait()
        except KeyboardInterrupt:           # Ctrl+C goes to the serial console of PetraOS
            pass


def run_script(path, args):
    return subprocess.run([sys.executable, os.path.join(ROOT, *path.split("/"))] + args).returncode


def cmd_test(args):
    return run_script("tests/suite/test.py", args)


def cmd_usb(args):
    if len(args) < 1:
        fail("petra usb <drive>, for example: petra usb D:")
    drive = args[0] + "\\" if args[0].endswith(":") else args[0]
    return run_script("tools/prep_baremetal.py", ["--copy-usb", drive] + args[1:])


def read_petra_version():
    path = os.path.join(ROOT, "kernel", "core", "kernel.h")
    with open(path, encoding="utf-8") as f:
        m = re.search(r'#define\s+PETRA_VERSION\s+"([^"]+)"', f.read())
    if not m:
        fail("PETRA_VERSION not found in kernel\\core\\kernel.h")
    return m.group(1)


def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def cmd_usb_img(args):
    if not args or args[0].startswith("-"):
        mode = "live"
        for i, tok in enumerate(args):
            if tok == "--mode" and i + 1 < len(args):
                mode = args[i + 1]
            elif tok.startswith("--mode="):
                mode = tok.split("=", 1)[1]
        ver = read_petra_version()
        args = [os.path.join("local", f"PetraOS-{ver}-{mode}.img")] + list(args)
    return run_script("tools/mkusb_img.py", args)


def cmd_system_img(args):
    if not args or args[0].startswith("-"):
        args = [os.path.join("build", "out", "petraos-system.img")] + list(args)
    return run_script("tools/mkusb_img.py", [args[0], "--system-img"] + list(args[1:]))


HELP_RELEASE = """petra release [--out <dir>] [--no-build] [--keep-raw]

Builds all PetraOS release files in the right order and places them into one folder
(default: local\\release\\<version>\\):
  PetraOS-<version>-live.img.zip
  PetraOS-<version>-installer.img.zip
  petraos-system.img

Then prints the sign and verify commands so petraos-update.manifest lands in the same folder.
Options:
  --out <dir>   write release files to <dir> instead of local\\release\\<version>
  --no-build    skip 'petra build' (reuse existing build\\esp and build\\out binaries)
  --keep-raw    keep the uncompressed live and installer .img files alongside the .zip archives"""


def cmd_release(args):
    out_dir = None
    no_build = False
    keep_raw = False
    i = 0
    while i < len(args):
        a = args[i]
        if a in ("-h", "--help"):
            print(HELP_RELEASE)
            return 0
        elif a == "--no-build":
            no_build = True
            i += 1
        elif a == "--keep-raw":
            keep_raw = True
            i += 1
        elif a == "--out" and i + 1 < len(args):
            out_dir = args[i + 1]
            i += 2
        elif a.startswith("--out="):
            out_dir = a.split("=", 1)[1]
            i += 1
        else:
            fail(f"unknown option for release: {a} (use 'petra help release')")

    ver = read_petra_version()
    if ver.endswith("-dev"):
        print(f"WARNING: PETRA_VERSION is \"{ver}\" (still ends in -dev).")
    if os.path.isdir(LOCAL_BOOT) and os.listdir(LOCAL_BOOT):
        fail(f"{LOCAL_BOOT} is not empty; remove personal files from local\\boot before building a release")

    if not out_dir:
        out_dir = os.path.join(LOCAL, "release", ver)
    out_dir = os.path.abspath(out_dir)
    os.makedirs(out_dir, exist_ok=True)

    sys_img = os.path.join(out_dir, "petraos-system.img")
    live_img = os.path.join(out_dir, f"PetraOS-{ver}-live.img")
    inst_img = os.path.join(out_dir, f"PetraOS-{ver}-installer.img")
    live_zip = live_img + ".zip"
    inst_zip = inst_img + ".zip"
    manifest_path = os.path.join(out_dir, "petraos-update.manifest")

    # Remove all expected release outputs up front so a failed run never leaves mixed files.
    for old in (manifest_path, sys_img, live_img, inst_img, live_zip, inst_zip):
        if os.path.exists(old):
            os.remove(old)

    if not no_build:
        rc = cmd_build([])
        if rc:
            return rc

    # Verify required release files exist and the built release kernel matches PETRA_VERSION.
    rel_kernel = os.path.join(BUILD, "out", "BOOTX64-release.EFI")
    required = [
        rel_kernel,
        os.path.join(BUILD, "out", "bootsel.efi"),
        os.path.join(ESP, "certs.pem"),
        os.path.join(ESP, "updater.exe"),
        os.path.join(ESP, "settings.exe"),
        os.path.join(ESP, "installer.exe"),
        os.path.join(ESP, "browser.exe"),
        os.path.join(ESP, "vulkan_radeon.dll"),
        os.path.join(ESP, "SysWOW64", "vulkan_radeon.dll"),
    ]
    missing = [os.path.relpath(p, ROOT) for p in required if not os.path.isfile(p)]
    if missing:
        fail("release build is missing required file(s): " + ", ".join(missing))
    with open(rel_kernel, "rb") as f:
        kbytes = f.read()
    if f"PetraOS {ver} (Build".encode("ascii") not in kbytes:
        fail(f"build\\out\\BOOTX64-release.EFI does not match PETRA_VERSION \"{ver}\" (run without --no-build)")

    rc = run_script("tools/mkusb_img.py", [sys_img, "--system-img"])
    if rc:
        return rc
    rc = run_script("tools/mkusb_img.py", [live_img, "--mode", "live", "--zip"])
    if rc:
        return rc
    rc = run_script("tools/mkusb_img.py", [inst_img, "--mode", "installer",
                                           "--system-img-file", sys_img, "--zip"])
    if rc:
        return rc

    if not keep_raw:
        for raw, zf in ((live_img, live_zip), (inst_img, inst_zip)):
            if os.path.exists(zf) and os.path.exists(raw):
                os.remove(raw)

    rel_dir = os.path.relpath(out_dir, ROOT) if out_dir.lower().startswith(ROOT.lower()) else out_dir
    rel_sys = os.path.join(rel_dir, "petraos-system.img")
    rel_man = os.path.join(rel_dir, "petraos-update.manifest")

    print("")
    print(f"Release {ver} ready in: {rel_dir}")
    for p in (live_zip, inst_zip, sys_img):
        sz_mb = os.path.getsize(p) / (1024 * 1024)
        print(f"  {os.path.basename(p):<36s} {sz_mb:6.2f} MiB  sha256={_sha256_file(p)[:16]}...")
    print("")
    print("Next: sign and verify the update manifest (adds petraos-update.manifest to the same folder):")
    print(f'  python tools\\sign_release.py sign --key <private-key> --image "{rel_sys}" --version {ver} --notes "Main changes" --out "{rel_man}"')
    print(f'  python tools\\sign_release.py verify --pubkey apps\\shared\\update_pubkey.h --manifest "{rel_man}" --image "{rel_sys}"')
    return 0


def cmd_clean(args):
    if not os.path.isdir(BUILD):
        return 0
    move_personal_files(set(boot_volume(ninja_gen.write())) | read_manifest())
    for name in GENERATED:
        path = os.path.join(BUILD, name)
        if os.path.isdir(path):
            shutil.rmtree(path)
        elif os.path.exists(path):
            os.remove(path)
    left = os.listdir(BUILD)
    if left:
        print("kept in build\\, not made by the build: " + ", ".join(left))
    else:
        os.rmdir(BUILD)
    return 0


def cmd_ping(args):
    return dev_client.cli_ping(args)


def cmd_push(args):
    return dev_client.cli_push(args, ROOT, ESP, build_fn=cmd_build)


def cmd_pull(args):
    return dev_client.cli_pull(args)


def cmd_exec(args):
    return dev_client.cli_exec(args)


def cmd_screen(args):
    return dev_client.cli_screen(args, os.path.join(BUILD, "remote-screen.png"))


def cmd_wm(args):
    return dev_client.cli_wm(args)


def cmd_input(args):
    return dev_client.cli_input(args)


def cmd_reload(args):
    return dev_client.cli_reload(args)


def cmd_push_os(args):
    return dev_client.cli_push_os(args, ESP, build_fn=cmd_build)


def cmd_help(args):
    if args[:1] == ["run"]:
        print(HELP_RUN)
    elif args[:1] == ["release"]:
        print(HELP_RELEASE)
    elif args[:1] in (["dev"], ["push"], ["pull"], ["exec"], ["screen"], ["wm"], ["input"],
                      ["ping"], ["reload"], ["push-os"]):
        print(HELP_DEV)
    else:
        print(__doc__.strip())
    return 0


COMMANDS = {"setup": cmd_setup, "build": cmd_build, "check": cmd_check, "run": cmd_run, "test": cmd_test,
            "usb": cmd_usb, "usb-img": cmd_usb_img, "system-img": cmd_system_img,
            "release": cmd_release,
            "ping": cmd_ping, "push": cmd_push, "pull": cmd_pull, "exec": cmd_exec,
            "screen": cmd_screen, "wm": cmd_wm, "input": cmd_input,
            "reload": cmd_reload, "push-os": cmd_push_os,
            "clean": cmd_clean, "help": cmd_help}


def started_by_double_click():
    """The Explorer starts a script as: cmd.exe /c ""<path>" ". (petra.cmd writes ' for ".)"""
    return "/c ''" in os.environ.get("PETRA_STARTED_BY", "") and sys.stdin is not None and sys.stdin.isatty()


def main():
    name = sys.argv[1] if len(sys.argv) > 1 else "help"
    if name in ("-h", "--help"):
        name = "help"
    if name not in COMMANDS:
        fail('unknown command "%s"; petra help lists the commands' % name)
    load_settings()
    sys.stdout.reconfigure(line_buffering=True, errors="backslashreplace")
    code = 1
    try:
        code = COMMANDS[name](sys.argv[2:])
    except (ninja_gen.SetupError, fetch.FetchError, dev_client.DevError, OSError) as e:
        print("petra: %s" % e)
    except SystemExit as e:
        print(e.code)
    except KeyboardInterrupt:
        print("stopped")
    if name in ("build", "run") and started_by_double_click() and (name == "build" or code):
        input("Press Enter to close this window.")
    return code


if __name__ == "__main__":
    sys.exit(main())
