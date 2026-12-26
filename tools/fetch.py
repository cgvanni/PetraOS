"""Fetches the packages of tools/packages.json into third_party/ (not part of the repository).

An archive is accepted only with the SHA-256 of the list, and is kept in third_party/downloads,
so it is downloaded once. The file .petra-package in the folder of a package names the archive and
the patch it was made from; a package whose entry or patch changed is unpacked again."""
import base64, hashlib, json, os, re, shutil, ssl, stat, sys, tarfile, urllib.request, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TP = os.path.join(ROOT, "third_party")
DOWNLOADS = os.path.join(TP, "downloads")
OLD_DOWNLOADS = [os.path.join(TP, d) for d in ("webengine-download", "tcc-download")]
STAMP = ".petra-package"
MAX_DOWNLOAD = 128 << 20


class FetchError(Exception):
    pass


def packages():
    with open(os.path.join(ROOT, "tools", "packages.json"), encoding="utf-8") as f:
        return json.load(f)


def package(name):
    for pkg in packages():
        if pkg["name"] == name:
            return pkg
    raise FetchError("unknown package: %s" % name)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def stamp(pkg):
    if isinstance(pkg, str):
        pkg = package(pkg)
    text = pkg.get("sha256", "") + "\n"
    if "patch" in pkg:
        with open(os.path.join(ROOT, pkg["patch"]), "rb") as f:
            text += hashlib.sha256(f.read().replace(b"\r\n", b"\n")).hexdigest() + "\n"
    # mesa's user/radv_petra/ overlay is synced incrementally by tools/build_mesa.py
    # without wiping third_party/mesa, so exclude it from the extraction stamp.
    if "overlay" in pkg and pkg.get("name") != "mesa":
        src_dir = os.path.join(ROOT, pkg["overlay"]["src"])
        h = hashlib.sha256()
        for fn in sorted(os.listdir(src_dir)):
            p = os.path.join(src_dir, fn)
            if os.path.isfile(p):
                h.update(fn.encode("utf-8") + b"\0")
                with open(p, "rb") as f:
                    h.update(f.read().replace(b"\r\n", b"\n"))
        text += h.hexdigest() + "\n"
    return text


def is_current(pkg):
    if isinstance(pkg, str):
        pkg = package(pkg)
    dest = os.path.join(TP, pkg["name"])
    if pkg["name"] == "certs":
        return os.path.exists(os.path.join(dest, pkg["file"]))
    try:
        with open(os.path.join(dest, STAMP), encoding="utf-8") as f:
            return f.read() == stamp(pkg)
    except OSError:
        return False


def download(url):
    req = urllib.request.Request(url, headers={"User-Agent": "petra-fetch/1.0"})
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            data = r.read(MAX_DOWNLOAD + 1)
    except OSError as e:
        raise FetchError("download of %s failed: %s" % (url, e))
    if len(data) > MAX_DOWNLOAD:
        raise FetchError("%s has more than %d bytes" % (url, MAX_DOWNLOAD))
    return data


def archive(pkg):
    """Path of the archive of pkg, downloaded when no copy with the right SHA-256 exists."""
    path = os.path.join(DOWNLOADS, pkg["file"])
    for folder in [DOWNLOADS] + OLD_DOWNLOADS:
        old = os.path.join(folder, pkg["file"])
        if os.path.exists(old) and sha256(old) == pkg["sha256"]:
            if old != path:
                os.makedirs(DOWNLOADS, exist_ok=True)
                shutil.copyfile(old, path)
            return path
    print("downloading %s %s from %s" % (pkg["name"], pkg["version"], pkg["url"]))
    data = download(pkg["url"])
    got = hashlib.sha256(data).hexdigest()
    if got != pkg["sha256"]:
        raise FetchError("SHA-256 of %s is %s, expected %s; the file is not used" % (pkg["url"], got, pkg["sha256"]))
    os.makedirs(DOWNLOADS, exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    return path


def check_names(names, path):
    """The one folder that holds everything in the archive."""
    roots = set()
    for n in names:
        parts = [p for p in n.replace("\\", "/").split("/") if p and p != "."]
        if n.startswith(("/", "\\")) or ".." in parts or ":" in n:
            raise FetchError("unsafe path in %s: %r" % (path, n))
        if parts:
            roots.add(parts[0])
    if len(roots) != 1:
        raise FetchError("%s: expected one folder at the top, found %s" % (path, sorted(roots)))
    return roots.pop()


def unpack(path, dest):
    if path.endswith(".zip"):
        with zipfile.ZipFile(path) as z:
            top = check_names(z.namelist(), path)
            z.extractall(dest)
    else:
        mode = "r:xz" if path.endswith(".xz") else "r:gz"
        with tarfile.open(path, mode) as t:
            top = check_names([m.name for m in t.getmembers()], path)
            t.extractall(dest, filter="data")
    return os.path.join(dest, top)


def apply_patch(patch, dest):
    """Applies a unified diff (paths a/..., b/...) to the files in dest. Every context and
    removed line must match at the stated position."""
    with open(patch, encoding="utf-8") as f:
        lines = f.read().split("\n")
    i = 0
    while i < len(lines):
        if not (lines[i].startswith("--- a/") and lines[i + 1].startswith("+++ b/")):
            i += 1
            continue
        name = lines[i + 1][6:].strip()
        path = os.path.join(dest, *name.split("/"))
        with open(path, encoding="utf-8", newline="") as f:
            old = f.read().split("\n")
        new, pos = [], 0
        i += 2
        while i < len(lines) and lines[i].startswith("@@ "):
            m = re.match(r"@@ -(\d+)(?:,(\d+))? \+\d+(?:,(\d+))? @@", lines[i])
            start = int(m[1]) - 1
            left_old, left_new = int(m[2] or 1), int(m[3] or 1)
            new += old[pos:start]
            pos = start
            i += 1
            while left_old or left_new:
                op, text = lines[i][:1], lines[i][1:]
                if op in (" ", "-"):
                    if old[pos] != text:
                        raise FetchError("%s: %s line %d does not match" % (patch, name, pos + 1))
                    pos += 1
                    left_old -= 1
                if op in (" ", "+"):
                    new.append(text)
                    left_new -= 1
                i += 1
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write("\n".join(new + old[pos:]))


def windows_certificates():
    pems = ["-----BEGIN CERTIFICATE-----\n" + base64.encodebytes(der).decode("ascii") + "-----END CERTIFICATE-----\n"
            for der, encoding, _ in ssl.enum_certificates("ROOT") if encoding == "x509_asn"]
    if not pems:
        raise FetchError("the Windows certificate store holds no certificates")
    return "".join(pems).encode("ascii")


def fetch_certificates(pkg):
    """Mozilla's list of root certificates or, without a connection, that of Windows."""
    try:
        data = download(pkg["url"])
        if data.count(b"-----BEGIN CERTIFICATE-----") < 50:
            raise FetchError("%s: not a list of certificates" % pkg["url"])
    except FetchError as e:
        print("%s; using the certificates of Windows" % e)
        data = windows_certificates()
    dest = os.path.join(TP, pkg["name"])
    os.makedirs(dest, exist_ok=True)
    with open(os.path.join(dest, pkg["file"]), "wb") as f:
        f.write(data)


def _rmtree_readonly(func, path, _exc):
    os.chmod(path, stat.S_IWRITE | stat.S_IREAD)
    func(path)


def _rmtree(path):
    if os.path.isdir(path):
        if sys.version_info >= (3, 12):
            shutil.rmtree(path, onexc=_rmtree_readonly)
        else:
            shutil.rmtree(path, onerror=_rmtree_readonly)


def _warn_mesa_local_edits(dest):
    stamp_path = os.path.join(dest, STAMP)
    if not os.path.isfile(stamp_path):
        print("warning: third_party/mesa has no %s stamp; replacing directory" % STAMP)
        return
    try:
        cutoff = os.path.getmtime(stamp_path) + 2.0
    except OSError:
        return
    skip_dirs = (
        os.path.normcase(os.path.join(dest, "src", "amd", "vulkan", "winsys", "petra")),
        os.path.normcase(os.path.join(dest, "subprojects")),
    )
    skip_names = ("__pycache__", ".git")
    modified = []
    for root, dirs, files in os.walk(dest):
        norm_root = os.path.normcase(root)
        if any(norm_root == s or norm_root.startswith(s + os.sep) for s in skip_dirs):
            dirs[:] = []
            continue
        dirs[:] = [d for d in dirs if d not in skip_names]
        for fn in files:
            if root == dest and fn == STAMP:
                continue
            p = os.path.join(root, fn)
            try:
                if os.path.getmtime(p) > cutoff:
                    modified.append(os.path.relpath(p, dest).replace("\\", "/"))
            except OSError:
                pass
    if modified:
        sample = ", ".join(modified[:5])
        if len(modified) > 5:
            sample += ", ... (+%d more)" % (len(modified) - 5)
        print("warning: third_party/mesa has %d file(s) modified after unpack outside winsys/petra/ (%s); replacing directory"
              % (len(modified), sample))


def fetch(pkg):
    if pkg["name"] == "certs":
        return fetch_certificates(pkg)
    path = archive(pkg)
    dest = os.path.join(TP, pkg["name"])
    tmp = os.path.join(TP, ".tmp-" + pkg["name"])
    shutil.rmtree(tmp, ignore_errors=True)
    os.makedirs(tmp)
    if path.endswith((".zip", ".gz", ".xz")):
        inner = unpack(path, tmp)
    else:
        inner = os.path.join(tmp, pkg["name"])
        os.makedirs(inner)
        shutil.copyfile(path, os.path.join(inner, pkg["file"]))
    for name in pkg.get("remove", []):
        if os.path.exists(os.path.join(inner, name)):
            os.remove(os.path.join(inner, name))
    if "patch" in pkg:
        apply_patch(os.path.join(ROOT, pkg["patch"]), inner)
    if "overlay" in pkg:
        src_dir = os.path.join(ROOT, pkg["overlay"]["src"])
        dst_dir = os.path.join(inner, *pkg["overlay"]["dst"].split("/"))
        os.makedirs(dst_dir, exist_ok=True)
        for fn in sorted(os.listdir(src_dir)):
            p = os.path.join(src_dir, fn)
            if os.path.isfile(p):
                shutil.copyfile(p, os.path.join(dst_dir, fn))
        if pkg["name"] == "mesa":
            abi_src = os.path.join(ROOT, "kernel", "gpu", "petragpu_abi.h")
            if os.path.isfile(abi_src):
                shutil.copyfile(abi_src, os.path.join(dst_dir, "petragpu_abi.h"))
    with open(os.path.join(inner, STAMP), "w", encoding="utf-8") as f:
        f.write(stamp(pkg))
    if os.path.isdir(dest):
        if pkg["name"] == "mesa":
            _warn_mesa_local_edits(dest)
        _rmtree(dest)
    shutil.move(inner, dest)
    shutil.rmtree(tmp, ignore_errors=True)
    print("unpacked %s %s" % (pkg["name"], pkg["version"]))


def fetch_all(renew_certificates=False):
    """Fetches what is missing or changed. Returns the messages of the packages that failed."""
    failed = []
    for pkg in packages():
        if is_current(pkg) and not (renew_certificates and pkg["name"] == "certs"):
            continue
        try:
            fetch(pkg)
        except (FetchError, OSError) as e:
            failed.append("%s: %s" % (pkg["name"], e))
    return failed
