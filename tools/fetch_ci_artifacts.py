#!/usr/bin/env python3
"""Download and unpack GitHub Actions artifacts (kernel, userspace bundle, and encrypted iOS 16.5 RootFS) on Windows.

Uses tools/gh/bin/gh.exe, OpenSSL / cryptography (AES-256-CBC PBKDF2-HMAC-SHA256, 200,000 iterations),
and Python zstandard streaming decompression so zero WSL2 or external Linux tools are needed.
"""
import argparse
import hashlib
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
WS_ROOT = REPO_ROOT.parent


def find_gh() -> str:
    cand = WS_ROOT / "tools" / "gh" / "bin" / "gh.exe"
    if cand.is_file():
        return str(cand)
    found = shutil.which("gh")
    if found:
        return found
    raise SystemExit("[!] gh CLI not found")


def find_openssl() -> str | None:
    for p in (
        WS_ROOT / "tools" / "mingit" / "mingw64" / "bin" / "openssl.exe",
        WS_ROOT / "tools" / "mingit" / "usr" / "bin" / "openssl.exe",
    ):
        if p.is_file():
            return str(p)
    return shutil.which("openssl")


def decrypt_and_decompress_rootfs(enc_dir: Path, pass_file: Path, out_img: Path) -> None:
    import zstandard as zstd
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    from cryptography.hazmat.primitives.kdf.pbkdf2 import PBKDF2HMAC

    parts = sorted(enc_dir.glob("ios16.5-d2s-root.img.zst.enc.part_*"))
    if not parts:
        raise SystemExit(f"[!] No encrypted parts found in {enc_dir}")
    passphrase = pass_file.read_text(encoding="utf-8").strip().encode("utf-8")

    # Read 16-byte OpenSSL header ("Salted__" + 8-byte salt) from first part
    first_f = open(parts[0], "rb")
    hdr = first_f.read(16)
    if len(hdr) != 16 or hdr[:8] != b"Salted__":
        first_f.close()
        raise SystemExit("[!] Invalid OpenSSL Salted__ header on encrypted RootFS stream")
    salt = hdr[8:16]
    first_f.close()

    kdf = PBKDF2HMAC(algorithm=hashes.SHA256(), length=48, salt=salt, iterations=200000)
    key_iv = kdf.derive(passphrase)
    key, iv = key_iv[:32], key_iv[32:48]
    decryptor = Cipher(algorithms.AES(key), modes.CBC(iv)).decryptor()
    dctx = zstd.ZstdDecompressor()

    print(f"[*] Decrypting (AES-256-CBC PBKDF2) & decompressing (Zstd) {len(parts)} part(s) -> {out_img} ...")
    sha = hashlib.sha256()
    with open(out_img, "wb") as out_f:
        with dctx.stream_writer(out_f, closefd=False) as zwriter:
            pending_blk = b""
            for idx, part in enumerate(parts):
                with open(part, "rb") as pf:
                    if idx == 0:
                        pf.seek(16)
                    while True:
                        chunk = pf.read(4 * 1024 * 1024)
                        if not chunk:
                            break
                        if pending_blk:
                            pt = decryptor.update(pending_blk)
                            if pt:
                                zwriter.write(pt)
                        pending_blk = chunk
            # Final chunk contains PKCS#7 padding at its tail
            if pending_blk:
                pt = decryptor.update(pending_blk) + decryptor.finalize()
                pad_len = pt[-1]
                if not (1 <= pad_len <= 16) or pt[-pad_len:] != bytes([pad_len]) * pad_len:
                    raise SystemExit("[!] AES-256-CBC PKCS#7 padding check failed (wrong ROOTFS_PASSPHRASE?)")
                zwriter.write(pt[:-pad_len])

    print("[*] Computing SHA-256 of unpacked ios16.5-d2s-root.img...")
    with open(out_img, "rb") as rf:
        while True:
            b = rf.read(8 * 1024 * 1024)
            if not b:
                break
            sha.update(b)
    got_sha = sha.hexdigest()
    sha_files = list(enc_dir.glob("*.sha256"))
    if sha_files:
        exp_sha = sha_files[0].read_text(encoding="utf-8").split()[0].strip()
        if got_sha != exp_sha:
            raise SystemExit(f"[!] SHA-256 mismatch: expected {exp_sha}, got {got_sha}")
        print(f"[+] Verified exact SHA-256 match: {got_sha}")
    else:
        print(f"[+] Unpacked SHA-256: {got_sha}")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", default="plate2bacon-web/d2s-ios")
    ap.add_argument("--pass-file", type=Path, default=WS_ROOT / ".rootfs_passphrase.txt")
    ap.add_argument("--what", choices=("all", "kernel", "userspace", "rootfs"), default="all")
    args = ap.parse_args()

    gh = find_gh()
    dl_dir = REPO_ROOT / "out" / "ci_artifacts"
    dl_dir.mkdir(parents=True, exist_ok=True)

    if args.what in ("all", "kernel"):
        kdir = dl_dir / "xnu-kernel-d2s"
        shutil.rmtree(kdir, ignore_errors=True)
        res = subprocess.run([gh, "run", "download", "-R", args.repo, "-n", "xnu-kernel-d2s", "-D", str(kdir)])
        if res.returncode == 0:
            for kf in kdir.glob("kernel.*"):
                if not kf.name.endswith((".dSYM", ".link", ".txt")):
                    dst = REPO_ROOT / "xnu_out" / kf.name
                    shutil.copy2(kf, dst)
                    print(f"[+] Installed CI kernel -> {dst}")

    if args.what in ("all", "userspace"):
        udir = dl_dir / "d2s-userspace-ios165"
        shutil.rmtree(udir, ignore_errors=True)
        res = subprocess.run([gh, "run", "download", "-R", args.repo, "-n", "d2s-userspace-ios165", "-D", str(udir)])
        if res.returncode == 0 and (udir / "d2s-userspace-files.bin").is_file():
            dst = REPO_ROOT / "d2s-userspace-files.bin"
            shutil.copy2(udir / "d2s-userspace-files.bin", dst)
            print(f"[+] Installed CI iOS 16.5 userspace bundle -> {dst}")

    if args.what in ("all", "rootfs"):
        rdir = dl_dir / "ios165-d2s-rootfs-encrypted"
        shutil.rmtree(rdir, ignore_errors=True)
        res = subprocess.run([gh, "run", "download", "-R", args.repo, "-n", "ios165-d2s-rootfs-encrypted", "-D", str(rdir)])
        if res.returncode == 0:
            decrypt_and_decompress_rootfs(rdir, args.pass_file, REPO_ROOT / "ios16.5-d2s-root.img")


if __name__ == "__main__":
    main()
