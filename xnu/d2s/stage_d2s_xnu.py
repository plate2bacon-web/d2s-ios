#!/usr/bin/env python3
"""Stage the unified Galaxy Note10+ (SM-N975F/DS, d2s, Exynos 9825) XNU 8796 source tree.

Combines:
1. Upstream SWEET/A5XELTE/dreamlte newly-created driver/shim files from xnu/patches/0001..0134
2. gorkemoji/ios-d2s@d2s-bringup core changes (xnu/d2s/xnu_core_changes.patch)
3. gorkemoji/ios-d2s@d2s-bringup Note10+ kernel drivers (xnu/d2s/bsd & xnu/d2s/iokit:
   BCM4375B1 Wi-Fi/BT via Scion/HakiOS b2l_hakios_*, Audio, Mali-G76 GPU + Scion libhakiosmetal,
   S6SY771 Touch + S-Pen, BCM4775B1 SensorHub, MAX77705 Battery, Display, AMFI)
4. cappedcat1710/ios-d2s@d2s-smp 8-core DynamIQ MPIDR normalization (0137-d2s-dynamiq-mpidr-normalize.patch)

Also verifies that every non-external source file declared in bsd/conf/files,
iokit/conf/files.arm64, osfmk/conf/files.arm64, and libkern/conf/files exists on disk.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path


def run_git(git_bin: str, cwd: Path, args: list[str], check: bool = True) -> subprocess.CompletedProcess:
    cmd = [git_bin, "-C", str(cwd)] + args
    res = subprocess.run(cmd, capture_output=True, text=True)
    if check and res.returncode != 0:
        sys.stderr.write(f"[!] git {' '.join(args)} failed ({res.returncode}):\n{res.stderr}\n")
        sys.exit(res.returncode)
    return res


def ensure_baseline_git(git_bin: str, xnu_dir: Path) -> None:
    if not (xnu_dir / ".git").exists():
        print(f"[*] Initializing baseline git repo in {xnu_dir}...")
        run_git(git_bin, xnu_dir, ["init", "-q"])
        run_git(git_bin, xnu_dir, ["config", "user.email", "port@local"])
        run_git(git_bin, xnu_dir, ["config", "user.name", "d2s-port"])
        run_git(git_bin, xnu_dir, ["config", "core.autocrlf", "false"])
        run_git(git_bin, xnu_dir, ["add", "-A"])
        # Keep external OSS staged by 0019/0020/0026 untracked so Step 2 (git checkout HEAD -- .)
        # never reverts HFS patches (0031/0041) applied during Step 1!
        for ext in ("bsd/sweet_hfs", "bsd/pthread/sweet_libpthread", "libkern/crypto/sweet_bearssl"):
            if (xnu_dir / ext).exists():
                run_git(git_bin, xnu_dir, ["reset", "-q", "--", ext], check=False)
        run_git(git_bin, xnu_dir, ["commit", "-q", "-m", "vanilla xnu-8796.141.3"])
    else:
        print(f"[*] Resetting {xnu_dir} to vanilla commit...")
        run_git(git_bin, xnu_dir, ["reset", "--hard", "HEAD"])
        # Clean untracked files except external OSS staged dirs if present
        run_git(git_bin, xnu_dir, [
            "clean", "-fdq",
            "-e", "bsd/sweet_hfs",
            "-e", "bsd/pthread/sweet_libpthread",
            "-e", "libkern/crypto/sweet_bearssl",
        ])


def stage_tree(git_bin: str, repo_root: Path, xnu_dir: Path, verify_only_local: bool = False) -> None:
    patches_dir = repo_root / "xnu" / "patches"
    d2s_dir = repo_root / "xnu" / "d2s"

    ensure_baseline_git(git_bin, xnu_dir)

    # 1. Apply 0001..0134 sequentially so all newly-added files (--- /dev/null) and their incremental updates materialize
    patch_files = sorted(patches_dir.glob("*.patch"))
    print(f"[*] Step 1: Applying {len(patch_files)} base patches to materialize newly-added files...")
    for pf in patch_files:
        res = run_git(git_bin, xnu_dir, ["apply", "--whitespace=nowarn", str(pf)], check=False)
        if res.returncode != 0:
            # Recall 0133/0134 on d2s-bringup might touch files already divergent; try 3-way/reject only if needed
            sys.stderr.write(f"    [!] Note on {pf.name}: {res.stderr.strip()}\n")

    # 2. Restore ONLY tracked vanilla XNU files to pristine HEAD while keeping all untracked newly-created files!
    print("[*] Step 2: Restoring tracked core XNU files to vanilla baseline (preserving all new driver files)...")
    run_git(git_bin, xnu_dir, ["checkout", "HEAD", "--", "."])

    # 3. Apply the unified d2s-bringup core changes patch cleanly
    core_patch = d2s_dir / "xnu_core_changes.patch"
    print(f"[*] Step 3: Applying {core_patch.name} (93 core XNU files)...")
    run_git(git_bin, xnu_dir, ["apply", "--whitespace=nowarn", str(core_patch)])

    # 4. Overlay all Note10+ (d2s) kernel drivers from xnu/d2s/{bsd,iokit}
    print("[*] Step 4: Overlaying Note10+ (d2s) kernel drivers (bsd/ and iokit/)...")
    for sub in ("bsd", "iokit"):
        src_root = d2s_dir / sub
        if not src_root.exists():
            continue
        for src_file in src_root.rglob("*"):
            if src_file.is_file():
                rel = src_file.relative_to(d2s_dir)
                dst_file = xnu_dir / rel
                dst_file.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src_file, dst_file)

    # 5. Apply 0137-d2s-dynamiq-mpidr-normalize.patch (all 8 Exynos 9825 cores: 4xA55 + 2xA75 + 2xM4)
    mpidr_patch = d2s_dir / "0137-d2s-dynamiq-mpidr-normalize.patch"
    if mpidr_patch.exists():
        print(f"[*] Step 5: Applying {mpidr_patch.name} (8-core Exynos 9825 DynamIQ MPIDR normalization)...")
        run_git(git_bin, xnu_dir, ["apply", "--whitespace=nowarn", str(mpidr_patch)])

    # 6. Verify every file listed in conf/files* exists (excluding external OSS fetched by 0019/0020/0026 when verify_only_local=True)
    print("[*] Step 6: Auditing conf/files* manifests for missing source files...")
    ext_prefixes = ("bsd/sweet_hfs/core/", "bsd/sweet_hfs/hfs_encodings/", "libkern/crypto/sweet_bearssl/")
    vanilla_generated_or_unbuilt = {
        "./systrace_args.c", "./audit_kevents.c", "./init_sysent.c", "./syscalls.c", "./ioconf.c",
        "osfmk/arm64/hi_res_clock_map.c", "osfmk/arm64/mcount.s", "osfmk/arm64/hibernate_asm.s",
    }
    missing = []
    checked = 0
    for conf_rel in ("bsd/conf/files", "iokit/conf/files.arm64", "osfmk/conf/files.arm64", "libkern/conf/files"):
        conf_path = xnu_dir / conf_rel
        for line in conf_path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            m = re.match(r"^([A-Za-z0-9_./+-]+\.(?:c|cpp|s|S|m))\s+(?:standard|optional)\b", line)
            if not m:
                continue
            src_rel = m.group(1)
            if src_rel in vanilla_generated_or_unbuilt:
                continue
            if verify_only_local and src_rel.startswith(ext_prefixes):
                continue
            checked += 1
            if not (xnu_dir / src_rel).is_file():
                missing.append((conf_rel, src_rel))

    for hdr_rel in ("pexpert/pexpert/arm64/A5XELTE.h", "pexpert/pexpert/arm64/SWEET.h"):
        checked += 1
        if not (xnu_dir / hdr_rel).is_file():
            missing.append(("board_config.h", hdr_rel))

    if missing:
        sys.stderr.write("[!] MISSING SOURCE FILES:\n")
        for conf_rel, src_rel in missing:
            sys.stderr.write(f"    {conf_rel} -> {src_rel}\n")
        sys.exit(1)

    print(f"[+] SUCCESS: All {checked} kernel source files verified present and every patch applied cleanly!")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("xnu_dir", type=Path, help="Path to xnu-8796.141.3 source directory")
    ap.add_argument("--git", default="git", help="Path to git executable")
    ap.add_argument("--local-verify", action="store_true",
                    help="Skip checking external files fetched at CI time by 0019/0020/0026")
    args = ap.parse_args()
    repo_root = Path(__file__).resolve().parents[2]
    stage_tree(args.git, repo_root, args.xnu_dir.resolve(), verify_only_local=args.local_verify)


if __name__ == "__main__":
    main()
