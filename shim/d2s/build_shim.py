#!/usr/bin/env python3
"""Cross-platform builder for Galaxy Note10+ (SM-N975F / d2s / Exynos 9825) EL1 S-Boot shim loader.

Works natively on Windows (Arm GNU Toolchain aarch64-none-elf-gcc), Linux (aarch64-linux-gnu-gcc),
and macOS (aarch64-elf-gcc) without requiring bash, awk, or GNU truncate.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

SHIM_DIR = Path(__file__).resolve().parent
REPO_ROOT = SHIM_DIR.parents[1]

SOURCES = [
    ("start.S", "start.o"),
    ("loader.c", "loader.o"),
    ("../fdt.c", "fdt.o"),
    ("ufs_probe.c", "ufs_probe.o"),
    ("smp_probe.c", "smp_probe.o"),
    ("touch_probe.c", "touch_probe.o"),
    ("pmic.c", "pmic.o"),
    ("s2mps19.c", "s2mps19.o"),
    ("gpu_probe.c", "gpu_probe.o"),
    ("display_probe.c", "display_probe.o"),
    ("sd_probe.c", "sd_probe.o"),
]

CFLAGS = [
    "-O2", "-ffreestanding", "-nostdlib", "-fno-pic",
    "-mgeneral-regs-only", "-mstrict-align", "-fno-stack-protector",
    "-fno-tree-loop-distribute-patterns", "-march=armv8-a",
    "-Wall", "-Wextra", "-Werror",
]


def find_toolchain_prefix(extra_dir: Path | None = None) -> tuple[str, Path | None]:
    prefixes = ("aarch64-none-elf-", "aarch64-elf-", "aarch64-linux-gnu-")
    search_dirs = []
    if extra_dir and extra_dir.exists():
        search_dirs.append(extra_dir)
    # Also auto-discover workspace tools/aarch64-gcc/**/bin
    ws_tools = REPO_ROOT.parent / "tools" / "aarch64-gcc"
    if ws_tools.exists():
        for p in ws_tools.rglob("aarch64-none-elf-gcc*"):
            search_dirs.append(p.parent)
            break

    exe_ext = ".exe" if os.name == "nt" else ""
    for d in search_dirs:
        for pref in prefixes:
            cand = d / f"{pref}gcc{exe_ext}"
            if cand.is_file():
                return pref, d

    for pref in prefixes:
        found = shutil.which(f"{pref}gcc")
        if found:
            return pref, Path(found).parent

    raise SystemExit(
        "[!] No AArch64 bare-metal GCC toolchain found (looked for aarch64-none-elf-gcc / aarch64-elf-gcc / aarch64-linux-gnu-gcc)."
    )


def run_tool(bin_dir: Path | None, name: str, args: list[str], capture: bool = False) -> str:
    exe_ext = ".exe" if os.name == "nt" else ""
    prog = str(bin_dir / f"{name}{exe_ext}") if bin_dir else name
    res = subprocess.run([prog] + args, cwd=SHIM_DIR, capture_output=capture, text=True)
    if res.returncode != 0:
        if capture:
            sys.stderr.write(res.stderr)
        raise SystemExit(f"[!] {name} failed with code {res.returncode}")
    return res.stdout if capture else ""


def build_shim(toolchain_dir: Path | None = None) -> Path:
    pref, bin_dir = find_toolchain_prefix(toolchain_dir)
    print(f"[*] Using AArch64 toolchain: {pref}gcc ({bin_dir})")

    out_dir = SHIM_DIR / "out"
    out_dir.mkdir(parents=True, exist_ok=True)

    obj_paths = []
    for src, obj_name in SOURCES:
        obj_rel = f"out/{obj_name}"
        run_tool(bin_dir, f"{pref}gcc", CFLAGS + ["-c", src, "-o", obj_rel])
        if obj_name != "start.o":
            obj_paths.append(obj_rel)

    # Check for forbidden ABS64 relocations in PIC-less EL1 loader objects
    relocs = run_tool(bin_dir, f"{pref}readelf", ["-r"] + obj_paths, capture=True)
    abs64_hits = len(re.findall(r"\bR_AARCH64_ABS64\b", relocs))
    if abs64_hits != 0:
        raise SystemExit(f"[!] Forbidden R_AARCH64_ABS64 relocations detected ({abs64_hits})")

    elf_rel = "out/loader.elf"
    img_rel = "out/Image"
    run_tool(
        bin_dir,
        f"{pref}gcc",
        CFLAGS + ["-static", "-T", "loader.ld", "-Wl,--build-id=none", "-Wl,-N", "out/start.o"]
        + obj_paths + ["-o", elf_rel],
    )
    run_tool(bin_dir, f"{pref}objcopy", ["-O", "binary", elf_rel, img_rel])

    # Pad/extend binary to _end BSS boundary just like truncate -s "$size" out/Image
    nm_out = run_tool(bin_dir, f"{pref}nm", [elf_rel], capture=True)
    end_addr = None
    head_addr = None
    for line in nm_out.splitlines():
        parts = line.strip().split()
        if len(parts) == 3:
            if parts[2] == "_end":
                end_addr = int(parts[0], 16)
            elif parts[2] == "_head":
                head_addr = int(parts[0], 16)
    if end_addr is None:
        raise SystemExit("[!] Symbol _end missing in loader.elf")
    base_addr = head_addr if head_addr is not None else 0x10008000
    target_size = end_addr if end_addr < base_addr else (end_addr - base_addr if head_addr is not None and end_addr > 0x10000000 else end_addr)
    # Note: in loader.ld, . = 0x0 relative virtual addresses are used (loader.ld starts at 0x0 or 0x10008000; check loader.ld!)
    ld_text = (SHIM_DIR / "loader.ld").read_text(encoding="utf-8")
    if "0x10008000" not in ld_text:
        target_size = end_addr

    img_path = SHIM_DIR / img_rel
    raw = img_path.read_bytes()
    if len(raw) < target_size:
        img_path.write_bytes(raw + b"\x00" * (target_size - len(raw)))
    elif len(raw) > target_size:
        img_path.write_bytes(raw[:target_size])

    final_sz = img_path.stat().st_size
    print(f"[+] Built shim/d2s/out/Image from source: {final_sz} bytes (_end={target_size:#x})")
    return img_path


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--toolchain-dir", type=Path, help="Directory containing aarch64-*-gcc")
    args = ap.parse_args()
    build_shim(args.toolchain_dir)


if __name__ == "__main__":
    main()
