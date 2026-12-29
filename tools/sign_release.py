#!/usr/bin/env python3
"""Release manifest signing and verification tool for PetraOS updates (ECDSA P-256).

Uses only the Python standard library (zero external dependencies) and produces
standard SEC1 EC PRIVATE KEY PEM files compatible with OpenSSL (`prime256v1`).

Usage:
  # 1. Maintainer generates their own offline signing key (keep outside git!):
  python tools/sign_release.py keygen --out C:\\path\\outside\\repo\\petraos-release.key

  # 2. Export the 65-byte uncompressed public key into apps/shared/update_pubkey.h:
  python tools/sign_release.py pubkey --key C:\\path\\outside\\repo\\petraos-release.key ^
      --header apps/shared/update_pubkey.h

  # 3. Sign a release system image (build/out/petraos-system.img) into a manifest:
  python tools/sign_release.py sign --key C:\\path\\outside\\repo\\petraos-release.key ^
      --image build/out/petraos-system.img --version 0.6.0 ^
      --notes "Fix AMD GPU crash" --notes "Add MediaTek Wi-Fi" ^
      --out petraos-update.manifest

  # 4. Verify a manifest (and optionally the system image):
  python tools/sign_release.py verify --pubkey apps/shared/update_pubkey.h ^
      --manifest petraos-update.manifest --image build/out/petraos-system.img
"""
import argparse
import base64
import datetime
import hashlib
import hmac
import os
import re
import secrets
import sys

# NIST P-256 (secp256r1 / prime256v1) parameters
P256_P  = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
P256_A  = P256_P - 3
P256_B  = 0x5AC635D8AA3A93E7B3EBBD55769886BC651D06B0CC53B0F63BCE3C3E27D2604B
P256_N  = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
P256_GX = 0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296
P256_GY = 0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5

OID_P256_DER = bytes([0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07])


def _point_add(p1, p2):
    if p1 is None:
        return p2
    if p2 is None:
        return p1
    x1, y1 = p1
    x2, y2 = p2
    if x1 == x2:
        if (y1 + y2) % P256_P == 0:
            return None
        lam = (3 * x1 * x1 + P256_A) * pow(2 * y1, -1, P256_P) % P256_P
    else:
        lam = (y2 - y1) * pow(x2 - x1, -1, P256_P) % P256_P
    x3 = (lam * lam - x1 - x2) % P256_P
    y3 = (lam * (x1 - x3) - y1) % P256_P
    return (x3, y3)


def _point_mul(k, pt):
    res = None
    addend = pt
    while k > 0:
        if k & 1:
            res = _point_add(res, addend)
        addend = _point_add(addend, addend)
        k >>= 1
    return res


def pubkey_from_priv(d):
    if not (1 <= d < P256_N):
        raise ValueError("private scalar out of P-256 range")
    x, y = _point_mul(d, (P256_GX, P256_GY))
    return b"\x04" + x.to_bytes(32, "big") + y.to_bytes(32, "big")


def pubkey_valid(pub65):
    if len(pub65) != 65 or pub65[0] != 0x04:
        return False
    x = int.from_bytes(pub65[1:33], "big")
    y = int.from_bytes(pub65[33:65], "big")
    if not (0 <= x < P256_P and 0 <= y < P256_P):
        return False
    return (y * y - (x * x * x + P256_A * x + P256_B)) % P256_P == 0


def _rfc6979_k(d, h1_bytes):
    """RFC 6979 deterministic ECDSA nonce for P-256 + SHA-256."""
    qlen = 256
    x_bytes = d.to_bytes(32, "big")
    h1_int = int.from_bytes(h1_bytes, "big") % P256_N
    h1_octets = h1_int.to_bytes(32, "big")
    v = b"\x01" * 32
    k = b"\x00" * 32
    k = hmac.new(k, v + b"\x00" + x_bytes + h1_octets, hashlib.sha256).digest()
    v = hmac.new(k, v, hashlib.sha256).digest()
    k = hmac.new(k, v + b"\x01" + x_bytes + h1_octets, hashlib.sha256).digest()
    v = hmac.new(k, v, hashlib.sha256).digest()
    while True:
        v = hmac.new(k, v, hashlib.sha256).digest()
        cand = int.from_bytes(v, "big")
        if 1 <= cand < P256_N:
            return cand
        k = hmac.new(k, v + b"\x00", hashlib.sha256).digest()
        v = hmac.new(k, v, hashlib.sha256).digest()


def ecdsa_sign_p256(d, digest32):
    """Sign a 32-byte SHA-256 digest with P-256 private scalar d; returns 64B (r || s)."""
    z = int.from_bytes(digest32, "big")
    k = _rfc6979_k(d, digest32)
    pt = _point_mul(k, (P256_GX, P256_GY))
    r = pt[0] % P256_N
    if r == 0:
        raise RuntimeError("zero r in ECDSA signature")
    s = (pow(k, -1, P256_N) * (z + r * d)) % P256_N
    if s == 0:
        raise RuntimeError("zero s in ECDSA signature")
    if s > P256_N // 2:
        s = P256_N - s
    return r.to_bytes(32, "big") + s.to_bytes(32, "big")


def ecdsa_verify_p256(pub65, digest32, sig64):
    if not pubkey_valid(pub65) or len(digest32) != 32 or len(sig64) != 64:
        return False
    r = int.from_bytes(sig64[:32], "big")
    s = int.from_bytes(sig64[32:], "big")
    if not (1 <= r < P256_N and 1 <= s < P256_N):
        return False
    qx = int.from_bytes(pub65[1:33], "big")
    qy = int.from_bytes(pub65[33:65], "big")
    z = int.from_bytes(digest32, "big")
    w = pow(s, -1, P256_N)
    u1 = (z * w) % P256_N
    u2 = (r * w) % P256_N
    pt = _point_add(_point_mul(u1, (P256_GX, P256_GY)), _point_mul(u2, (qx, qy)))
    if pt is None:
        return False
    return (pt[0] % P256_N) == r


# ------------------------------------------------------------------ DER / PEM

def _der_len(n):
    if n < 0x80:
        return bytes([n])
    b = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(b)]) + b


def _der_tlv(tag, val):
    return bytes([tag]) + _der_len(len(val)) + val


def _der_read(data, off):
    if off >= len(data):
        raise ValueError("truncated DER")
    tag = data[off]
    off += 1
    if off >= len(data):
        raise ValueError("truncated DER length")
    lb = data[off]
    off += 1
    if lb < 0x80:
        length = lb
    else:
        nbytes = lb & 0x7F
        if nbytes == 0 or off + nbytes > len(data):
            raise ValueError("invalid DER length")
        length = int.from_bytes(data[off:off + nbytes], "big")
        off += nbytes
    if off + length > len(data):
        raise ValueError("DER element out of bounds")
    return tag, data[off:off + length], off + length


def encode_sec1_pem(d):
    """Encode a P-256 private scalar as standard SEC1 EC PRIVATE KEY PEM."""
    pub65 = pubkey_from_priv(d)
    body = (
        _der_tlv(0x02, b"\x01")
        + _der_tlv(0x04, d.to_bytes(32, "big"))
        + _der_tlv(0xA0, OID_P256_DER)
        + _der_tlv(0xA1, _der_tlv(0x03, b"\x00" + pub65))
    )
    der = _der_tlv(0x30, body)
    b64 = base64.b64encode(der).decode("ascii")
    lines = [b64[i:i + 64] for i in range(0, len(b64), 64)]
    return "-----BEGIN EC PRIVATE KEY-----\n" + "\n".join(lines) + "\n-----END EC PRIVATE KEY-----\n"


def _parse_sec1_der(der):
    tag, seq, end = _der_read(der, 0)
    if tag != 0x30 or end != len(der):
        raise ValueError("expected SEQUENCE in EC private key")
    off = 0
    tag, ver, off = _der_read(seq, off)
    if tag != 0x02 or ver != b"\x01":
        raise ValueError("expected EC private key version 1")
    tag, priv_bytes, off = _der_read(seq, off)
    if tag != 0x04 or not (1 <= len(priv_bytes) <= 32):
        raise ValueError("invalid EC private key scalar")
    return int.from_bytes(priv_bytes, "big")


def load_private_key_pem(path):
    """Load a P-256 private key from SEC1 (EC PRIVATE KEY) or PKCS#8 (PRIVATE KEY) PEM."""
    with open(path, "r", encoding="ascii") as f:
        text = f.read()
    m = re.search(r"-----BEGIN (EC )?PRIVATE KEY-----(.*?)-----END (EC )?PRIVATE KEY-----", text, re.S)
    if not m:
        raise ValueError("no PEM private key block found")
    is_sec1 = m.group(1) == "EC "
    der = base64.b64decode("".join(m.group(2).split()))
    if is_sec1:
        d = _parse_sec1_der(der)
    else:
        # PKCS#8: SEQUENCE { version INTEGER(0), algId SEQUENCE, privateKey OCTET STRING (SEC1) }
        tag, seq, end = _der_read(der, 0)
        if tag != 0x30 or end != len(der):
            raise ValueError("invalid PKCS#8 DER")
        off = 0
        tag, _, off = _der_read(seq, off)  # version
        tag, _, off = _der_read(seq, off)  # algorithm
        tag, inner, off = _der_read(seq, off)
        if tag != 0x04:
            raise ValueError("invalid PKCS#8 privateKey octet string")
        d = _parse_sec1_der(inner)
    if not (1 <= d < P256_N):
        raise ValueError("private key scalar out of range")
    return d


def load_pubkey_from_header(path):
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    m = re.search(r"g_petra_update_pubkey\s*\[\s*65\s*\]\s*=\s*\{([^}]+)\}", text, re.S)
    if not m:
        raise ValueError(f"could not find g_petra_update_pubkey[65] in {path}")
    vals = [int(tok, 0) for tok in re.findall(r"0x[0-9a-fA-F]+|\b\d+\b", m.group(1))]
    if len(vals) != 65:
        raise ValueError(f"expected 65 bytes in {path}, got {len(vals)}")
    return bytes(vals)


def format_pubkey_header(pub65, macro_guard=True):
    rows = []
    rows.append(f"    0x{pub65[0]:02X},")
    for base in range(1, 65, 8):
        chunk = ", ".join(f"0x{b:02X}" for b in pub65[base:base + 8])
        comma = "," if base + 8 < 65 else ""
        rows.append(f"    {chunk}{comma}")
    arr = "\n".join(rows)
    if not macro_guard:
        return (
            "#define PETRA_UPDATE_PUBKEY_CONFIGURED 1\n"
            "static const uint8_t g_petra_update_pubkey[65] = {\n"
            f"{arr}\n"
            "};\n"
        )
    return (
        "/* update_pubkey.h -- built-in ECDSA P-256 public key for PetraOS update manifests.\n"
        " *\n"
        " * Generated by tools/sign_release.py pubkey. The matching private key is kept\n"
        " * offline by the maintainer and must NEVER be committed.\n"
        " */\n"
        "#pragma once\n"
        "#include <stdint.h>\n\n"
        "#ifdef PETRA_UPDATE_TEST_PUBKEY_HEADER\n"
        "#include PETRA_UPDATE_TEST_PUBKEY_HEADER\n"
        "#else\n\n"
        "#define PETRA_UPDATE_PUBKEY_CONFIGURED 1\n\n"
        "static const uint8_t g_petra_update_pubkey[65] = {\n"
        f"{arr}\n"
        "};\n\n"
        "#endif\n"
    )


# ------------------------------------------------------------------ Manifest

def sha256_file(path):
    h = hashlib.sha256()
    size = 0
    with open(path, "rb") as f:
        while True:
            buf = f.read(1 << 20)
            if not buf:
                break
            h.update(buf)
            size += len(buf)
    return size, h.hexdigest()


def build_signed_manifest(d, version, size, sha256_hex, asset="petraos-system.img",
                          date_str=None, notes=()):
    if not version or any(ord(c) < 0x21 or ord(c) > 0x7E for c in version) or len(version) >= 32:
        raise ValueError(f"invalid version string: {version!r}")
    if len(sha256_hex) != 64 or not re.fullmatch(r"[0-9a-f]{64}", sha256_hex.lower()):
        raise ValueError("sha256 must be 64 hex characters")
    if not date_str:
        date_str = datetime.date.today().isoformat()

    lines = [
        "format=1",
        f"version={version}",
        f"date={date_str}",
        f"size={size}",
        f"sha256={sha256_hex.lower()}",
        f"asset={asset}",
    ]
    for n in notes:
        clean = " ".join(n.replace("\r", " ").replace("\n", " ").split())
        if clean:
            lines.append(f"notes={clean}")
    payload = ("\n".join(lines) + "\n").encode("utf-8")
    digest = hashlib.sha256(payload).digest()
    sig = ecdsa_sign_p256(d, digest)
    return payload + f"sig={sig.hex()}\n".encode("ascii")


def parse_and_verify_manifest(raw_bytes, pub65):
    text = raw_bytes.decode("utf-8").replace("\r\n", "\n")
    marker = "\nsig="
    idx = text.rfind(marker)
    if idx < 0:
        raise ValueError("manifest missing sig= line")
    payload = text[:idx + 1].encode("utf-8")
    sig_line = text[idx + len(marker):].strip()
    if len(sig_line) != 128 or not re.fullmatch(r"[0-9a-fA-F]{128}", sig_line):
        raise ValueError("invalid sig= hex length")
    sig64 = bytes.fromhex(sig_line)
    digest = hashlib.sha256(payload).digest()
    if not ecdsa_verify_p256(pub65, digest, sig64):
        raise ValueError("ECDSA P-256 signature verification FAILED")

    fields = {"notes": []}
    for line in text[:idx].split("\n"):
        if "=" not in line:
            continue
        k, v = line.split("=", 1)
        if k == "notes":
            fields["notes"].append(v)
        else:
            fields[k] = v
    return fields


# ------------------------------------------------------------------ CLI

def cmd_keygen(args):
    out = os.path.abspath(args.out)
    if os.path.exists(out) and not args.force:
        sys.exit(f"sign_release: refusing to overwrite existing key {out} (pass --force to replace)")
    d = secrets.randbelow(P256_N - 1) + 1
    pem = encode_sec1_pem(d)
    flags = os.O_WRONLY | os.O_CREAT | (os.O_TRUNC if args.force else os.O_EXCL)
    fd = os.open(out, flags, 0o600)
    try:
        os.write(fd, pem.encode("ascii"))
    finally:
        os.close(fd)
    pub65 = pubkey_from_priv(d)
    print(f"Created ECDSA P-256 private key: {out}")
    print(f"Public key fingerprint (SHA-256): {hashlib.sha256(pub65).hexdigest()[:16]}")
    print("Keep the private key outside the repository and never commit or share it.")
    if os.name == "nt":
        print("Note: on Windows, store this key in a private folder or encrypted offline media (POSIX 0600 does not restrict Windows ACLs).")


def cmd_pubkey(args):
    d = load_private_key_pem(args.key)
    pub65 = pubkey_from_priv(d)
    hdr = format_pubkey_header(pub65)
    if args.header:
        with open(args.header, "w", encoding="utf-8", newline="\n") as f:
            f.write(hdr)
        print(f"Wrote public key header: {args.header}")
    else:
        print(hdr)


def cmd_sign(args):
    d = load_private_key_pem(args.key)
    size, digest_hex = sha256_file(args.image)
    asset = args.asset or os.path.basename(args.image)
    notes = list(args.notes or [])
    if args.notes_file:
        with open(args.notes_file, "r", encoding="utf-8") as f:
            for ln in f:
                s = ln.strip()
                if s.startswith("- "):
                    s = s[2:].strip()
                if s:
                    notes.append(s)
    manifest = build_signed_manifest(
        d, args.version, size, digest_hex,
        asset=asset, date_str=args.date, notes=notes,
    )
    with open(args.out, "wb") as f:
        f.write(manifest)
    print(f"Signed {args.out}: version={args.version}, size={size}, sha256={digest_hex[:16]}...")


def cmd_verify(args):
    pub65 = load_pubkey_from_header(args.pubkey)
    if not pubkey_valid(pub65):
        sys.exit("sign_release: public key is unconfigured or invalid on P-256")
    with open(args.manifest, "rb") as f:
        raw = f.read()
    fields = parse_and_verify_manifest(raw, pub65)
    if args.image:
        sz, h = sha256_file(args.image)
        if str(sz) != fields.get("size"):
            sys.exit(f"sign_release: image size mismatch ({sz} vs manifest {fields.get('size')})")
        if h.lower() != fields.get("sha256", "").lower():
            sys.exit(f"sign_release: image SHA-256 mismatch")
    print(f"Manifest OK: version={fields.get('version')}, size={fields.get('size')}, "
          f"date={fields.get('date')}, sha256={fields.get('sha256', '')[:16]}...")


def main():
    ap = argparse.ArgumentParser(description="PetraOS release signing tool (ECDSA P-256)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_kg = sub.add_parser("keygen", help="Generate a new P-256 private signing key (keep offline)")
    p_kg.add_argument("--out", required=True, help="Output PEM file path (outside repo)")
    p_kg.add_argument("--force", action="store_true")
    p_kg.set_defaults(func=cmd_keygen)

    p_pk = sub.add_parser("pubkey", help="Export public key from private PEM")
    p_pk.add_argument("--key", required=True, help="Private key PEM path")
    p_pk.add_argument("--header", help="Write C header (e.g. apps/shared/update_pubkey.h)")
    p_pk.set_defaults(func=cmd_pubkey)

    p_sg = sub.add_parser("sign", help="Sign a system image into petraos-update.manifest")
    p_sg.add_argument("--key", required=True, help="Private key PEM path")
    p_sg.add_argument("--image", required=True, help="Path to petraos-system.img")
    p_sg.add_argument("--version", required=True, help="Release version (e.g. 0.6.0)")
    p_sg.add_argument("--out", required=True, help="Output manifest file path")
    p_sg.add_argument("--asset", help="Release asset filename (default: basename of --image)")
    p_sg.add_argument("--date", help="Release date YYYY-MM-DD (default: today)")
    p_sg.add_argument("--notes", action="append", help="Release note bullet (repeatable)")
    p_sg.add_argument("--notes-file", help="Text file with one release note per line")
    p_sg.set_defaults(func=cmd_sign)

    p_vf = sub.add_parser("verify", help="Verify a signed manifest (and optional image)")
    p_vf.add_argument("--pubkey", required=True, help="Path to update_pubkey.h")
    p_vf.add_argument("--manifest", required=True, help="Path to petraos-update.manifest")
    p_vf.add_argument("--image", help="Optional path to petraos-system.img to hash-check")
    p_vf.set_defaults(func=cmd_verify)

    args = ap.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
