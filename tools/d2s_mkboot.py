#!/usr/bin/env python3
"""Build a Samsung Galaxy Note10+ (SM-N975F/DS, Exynos 9825, d2s) boot.img v1/v2.

Uses stock header parameters (kaddr 0x10008000, raddr 0x11000000, page 2048)
or synthesizes an SM-N975F header template when '--synthetic' is given.
Appends SEANDROIDENFORCE for S-Boot compatibility.

Usage:
  python d2s_mkboot.py <stock_boot.img | --synthetic> <kernel_blob> <ramdisk | - | NUL> <out.img>
"""
import hashlib
import os
import struct
import sys
from pathlib import Path


def make_synthetic_n975f_header(page: int = 2048) -> bytes:
    """Create a standard Samsung SM-N975F Android Boot Image v1 2048-byte header template."""
    hdr = bytearray(page)
    hdr[0:8] = b"ANDROID!"
    kaddr = 0x10008000
    raddr = 0x11000000
    saddr = 0x10F00000
    tags = 0x10000100
    header_version = 1
    # Android 12.0.0 (12<<25), patch 2023-08 (((2023-2000)<<4)|8) = (23<<4)|8 = 376
    osver = ((12 << 14 | 0 << 7 | 0) << 11) | (((2023 - 2000) << 4) | 8)
    struct.pack_into("<10I", hdr, 8, 0, kaddr, 0, raddr, 0, saddr, tags, page, header_version, osver)
    board = b"SRPSB14B011KU"  # SM-N975F S-Boot board tag template
    hdr[0x30:0x30 + len(board)] = board
    return bytes(hdr)


def main():
    if len(sys.argv) < 5:
        print("Usage: d2s_mkboot.py <stock_boot.img | --synthetic> <kernel/shim> <ramdisk | -> <out.img>")
        sys.exit(1)

    stock_arg, kernel_arg, ramdisk_arg, out_arg = sys.argv[1:5]
    if stock_arg == "--synthetic":
        stock = make_synthetic_n975f_header()
        print("[*] Using synthetic SM-N975F boot header template (re-pack with --stock stock_boot.img before hardware flash if S-Boot checks os_version)")
    else:
        stock = Path(stock_arg).read_bytes()

    kernel = Path(kernel_arg).read_bytes()
    if ramdisk_arg in ("-", "", "NUL", "/dev/null", os.devnull):
        ramdisk = b""
    else:
        ramdisk = Path(ramdisk_arg).read_bytes()

    assert stock[:8] == b"ANDROID!", "Not an Android boot image (missing ANDROID! magic)"
    (ksz, kaddr, rsz, raddr, ssz, saddr, tags, page, header_version, osver) = struct.unpack_from("<10I", stock, 8)
    print(f"[+] Header parameters: kaddr={kaddr:#x}, raddr={raddr:#x}, tags={tags:#x}, page={page}, header_version={header_version}, osver={osver:#x}")

    def pages(n: int) -> int:
        return (n + page - 1) // page * page

    # SHA1 digest (kernel, ramdisk, second)
    sha = hashlib.sha1()
    for blob in (kernel, ramdisk, b""):
        sha.update(blob)
        sha.update(struct.pack("<I", len(blob)))
    digest = sha.digest() + b"\0" * 12

    hdr = bytearray(stock[:page])
    struct.pack_into("<10I", hdr, 8, len(kernel), kaddr, len(ramdisk), raddr, 0, saddr, tags, page, header_version, osver)

    # Clear cmdline (S-Boot injects its own cmdline from DTB; XNU reads boot-args from SWEETXNU payload)
    hdr[0x40:0x240] = b"\0" * 0x200
    hdr[0x240:0x260] = digest

    # For Android boot image v1, update header_size field at offset 0x648 (1608) if present
    if header_version >= 1 and page >= 2048:
        struct.pack_into("<I", hdr, 0x648, 1648)

    out = bytearray(hdr)
    out.extend(kernel)
    out.extend(b"\0" * (pages(len(kernel)) - len(kernel)))

    out.extend(ramdisk)
    out.extend(b"\0" * (pages(len(ramdisk)) - len(ramdisk)))

    # Samsung SEANDROIDENFORCE footer
    out.extend(b"SEANDROIDENFORCE\0\0\0\0")

    Path(out_arg).write_bytes(out)
    sha256 = hashlib.sha256(out).hexdigest()
    print(f"[+] Wrote {out_arg} ({len(out)} bytes, sha256={sha256})")


if __name__ == "__main__":
    main()
