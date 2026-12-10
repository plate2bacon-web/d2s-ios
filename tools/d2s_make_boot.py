#!/usr/bin/env python3
"""Cross-platform one-step builder for Galaxy Note10+ (SM-N975F/DS, d2s, Exynos 9825) iOS 16.5 XNU Boot Image.

Works natively on Windows, macOS, and Linux without WSL2 or bash:
1. Compiles the EL1 shim loader (shim/d2s/out/Image) via shim/d2s/build_shim.py
2. Generates the 8-core Apple Device Tree (d2s.adt -> d2s_smp.adt)
3. Packs XNU Mach-O + ADT + boot-args (+ optional D2SFiles userspace bundle) into SWEETXNU payload
4. Assembles loader (padded to 0x40000) + payload + Exynos 9825 DTB into kblob_d2s.bin
5. Wraps into a Samsung SEANDROIDENFORCE boot_d2s_xnu.img (using --stock stock_boot.img or --synthetic)
"""
import argparse
import hashlib
import os
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

DEFAULT_CMDLINE = (
    "debug=0xc serial=3 cpus=3 d2s_bt=0 keepsyms=1 -noprogress rd=ufsroot0 "
    "ufsroot=iosroot unentitled_ios_sim_launch=1 ignition_level=1 "
    "wdt_test=no_user_checkin ufsrw=1 rootrw=1 launchd_unsecure_cache=1 "
    "wdt=-1 a5fb_noconsole=1 sweetfb_hz=60 a5keys=1 s8touch=1 "
    "sweetbattery=1 cs_enforcement_disable=1 amfi_get_out_of_my_way=1 "
    "d2sfb_scale=1"
)


def default_kernel_path() -> Path:
    for name in (
        "kernel.development.a5xelte",
        "kernel.development.d2s_smp",
        "kernel.development.d2s_touch_v2",
        "kernel.development.d2s",
    ):
        cand = REPO_ROOT / "xnu_out" / name
        if cand.is_file():
            return cand
    return REPO_ROOT / "xnu_out" / "kernel.development.d2s_touch_v2"


def run(cmd: list[str], cwd: Path | None = None) -> None:
    print(f"[>] {' '.join(cmd)}")
    env = dict(os.environ)
    tools_dir = str(REPO_ROOT / "tools")
    env["PYTHONPATH"] = tools_dir + (os.pathsep + env["PYTHONPATH"] if env.get("PYTHONPATH") else "")
    res = subprocess.run(cmd, cwd=cwd or (REPO_ROOT / "tools"), env=env)
    if res.returncode != 0:
        print(f"[!] Command failed with return code {res.returncode}", file=sys.stderr)
        sys.exit(res.returncode)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stock", type=Path, default=REPO_ROOT / "stock_boot.img",
                        help="Path to stock Samsung SM-N975F boot.img (supplies 2KB header)")
    parser.add_argument("--synthetic-header", action="store_true",
                        help="Synthesize SM-N975F boot header if stock_boot.img has not been dumped yet")
    parser.add_argument("--kernel", type=Path, default=default_kernel_path(),
                        help="Path to XNU Mach-O kernel")
    parser.add_argument("--dtb", type=Path, default=REPO_ROOT / "tools" / "d2s_merged.dtb",
                        help="Path to Exynos 9825 d2s_merged.dtb")
    parser.add_argument("--canvas", default="1125x2436",
                        help="Display canvas presented to iOS (default: 1125x2436 for iPhone X 3x layout)")
    parser.add_argument("--cmdline", default=DEFAULT_CMDLINE,
                        help="Kernel command-line arguments")
    parser.add_argument("--single-core-safe", action="store_true",
                        help="Force cpus=3 d2s_bt=0 safe first-boot command line (required if booting pre-0137 fallback kernel)")
    parser.add_argument("--out", type=Path, default=REPO_ROOT / "boot_d2s_xnu.img",
                        help="Output boot image path")
    parser.add_argument("--adt", type=Path,
                        help="Use prebuilt ADT instead of regenerating d2s_smp.adt")
    parser.add_argument("--no-build-shim", action="store_true",
                        help="Skip recompiling shim/d2s/out/Image")
    parser.add_argument("--files", type=Path,
                        help="tools/mkfiles.py blob the kernel installs into the iOS root at boot")
    args = parser.parse_args()

    cmdline = args.cmdline
    # Note: prebuilt kernel.development.d2s_touch_v2 predates patch 0126/0137 8-core MPIDR normalization;
    # automatically switch to cpus=3 d2s_bt=0 if building with kernel.development.d2s_touch_v2 unless overridden.
    if args.single_core_safe or args.kernel.name in ("kernel.development.d2s_touch_v2", "kernel.development.d2s"):
        if "cpus=3 d2s_bt=0" in cmdline:
            print(f"[*] Kernel '{args.kernel.name}' is pre-0137; selecting safe cpus=3 d2s_bt=0 for first boot (rebuilt CI kernel enables cpus=3 d2s_bt=0)")
            cmdline = cmdline.replace("cpus=3 d2s_bt=0", "cpus=3 d2s_bt=0")

    # 1. Compile shim using cross-platform Python builder
    shim_dir = REPO_ROOT / "shim" / "d2s"
    shim_img = shim_dir / "out" / "Image"
    if not args.no_build_shim:
        print("[*] Step 1: Compiling d2s EL1 shim loader...")
        run([sys.executable, str(shim_dir / "build_shim.py")])
    if not shim_img.is_file():
        sys.exit(f"[!] Error: {shim_img} does not exist.")

    # 2. Build ADT
    if args.adt:
        adt_path = args.adt
        print(f"[*] Step 2: Using Apple Device Tree {adt_path}")
    else:
        raw_adt = REPO_ROOT / "d2s.adt"
        adt_path = REPO_ROOT / "d2s_smp.adt"
        print(f"[*] Step 2: Generating Apple Device Tree ({args.canvas}) + 8-core Exynos 9825 CPU topology...")
        run([sys.executable, str(REPO_ROOT / "tools" / "mkadt_d2s.py"), str(raw_adt), "--canvas", args.canvas])
        run([sys.executable, str(REPO_ROOT / "tools" / "d2s_adt_add_cpus.py"), str(raw_adt), str(adt_path)])

    # 3. Pack Payload
    if not args.kernel.is_file():
        sys.exit(f"[!] Kernel Mach-O not found: {args.kernel}")
    payload_path = REPO_ROOT / "payload_d2s.bin"
    print(f"[*] Step 3: Packing SWEETXNU payload from {args.kernel.name}...")
    mkpayload_cmd = [
        sys.executable,
        str(REPO_ROOT / "tools" / "mkpayload.py"),
        str(args.kernel),
        str(adt_path),
        str(payload_path),
        "--cmdline",
        cmdline,
    ]
    if args.files:
        mkpayload_cmd += ["--files", str(args.files)]
    run(mkpayload_cmd)

    # 4. Merge Loader + Payload + DTB
    print("[*] Step 4: Assembling kernel blob (loader @ 0x0, payload @ 0x40000, Exynos 9825 DTB appended)...")
    loader_bytes = shim_img.read_bytes()
    if len(loader_bytes) > 0x40000:
        sys.exit(f"[!] Loader Image ({len(loader_bytes)} B) exceeds 0x40000 (256 KiB) slot!")
    loader_padded = loader_bytes.ljust(0x40000, b"\x00")
    payload_bytes = payload_path.read_bytes()
    dtb_bytes = args.dtb.read_bytes()
    kblob = loader_padded + payload_bytes + dtb_bytes
    kblob_path = REPO_ROOT / "kblob_d2s.bin"
    kblob_path.write_bytes(kblob)
    print(f"    Kernel blob size: {len(kblob):,} bytes ({len(kblob) / (1024 * 1024):.2f} MiB)")

    # 5. Pack Samsung Boot Image
    stock_arg = None
    if args.stock.is_file():
        stock_arg = str(args.stock)
    elif args.synthetic_header:
        stock_arg = "--synthetic"
    else:
        print(f"[!] Stock boot image '{args.stock}' not yet dumped from phone.")
        print("    Pass --stock <stock_boot.img> (dumped from /dev/block/by-name/boot) or --synthetic-header.")
        print(f"    Ready-to-wrap kernel blob saved to: {kblob_path}")
        return

    print("[*] Step 5: Packaging Samsung SEANDROIDENFORCE Android boot image...")
    run([
        sys.executable,
        str(REPO_ROOT / "tools" / "d2s_mkboot.py"),
        stock_arg,
        str(kblob_path),
        "-",
        str(args.out),
    ])

    # Samsung SM-N975F BOOT partition limit sanity check (55 MiB = 57,671,680 bytes on Exynos 9820/9825)
    out_sz = args.out.stat().st_size
    max_boot_sz = 55 * 1024 * 1024
    if out_sz > max_boot_sz:
        sys.exit(f"[!] ERROR: {args.out} ({out_sz} B) exceeds 55 MiB Samsung BOOT partition bound!")
    sha256 = hashlib.sha256(args.out.read_bytes()).hexdigest()
    (args.out.parent / f"{args.out.name}.sha256").write_text(f"{sha256}  {args.out.name}\n", encoding="utf-8")
    print(f"\n[+] SUCCESS: Built {args.out} ({out_sz:,} bytes / {out_sz / (1024 * 1024):.2f} MiB)")
    print(f"    SHA-256: {sha256}")


if __name__ == "__main__":
    main()
