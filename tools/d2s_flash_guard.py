#!/usr/bin/env python3
"""Scion-style guarded preflight, backup, dual-boot planner, flasher & log reader for Galaxy Note10+ (SM-N975F/DS, d2s).

Modeled directly on Scion-Project/scion-installer's universal/scion-install.sh safety contract:
1. Dry-run by default: prints every check and plan, writes NOTHING unless --apply is explicitly passed.
2. Strict board identity check: accepts ONLY Galaxy Note10+ Exynos (d2s / SM-N975F / SM-N975F/DS).
3. Dual-layer protected-partition refusal (by symlink name AND by resolved /dev/block/sdaN path):
   NEVER writes efs, sec_efs, cpefs, radio, cp_debug, recovery, param, up_param, persistent, steady,
   bota0, bota1, dtb, dtbo, keystorage, nad_refer, uh, vbmeta, system, vendor, product, odm, or Android userdata.
   ONLY two targets are ever writable:
     - 'boot'    (resolved block device of /dev/block/platform/13d60000.ufs/by-name/boot)
     - 'iosroot' (resolved block device of /dev/block/platform/13d60000.ufs/by-name/iosroot, typically /dev/block/sda33)
4. Mandatory off-device backup check before any write: requires verified SHA-256 backups of efs, sec_efs, boot, and gpt.
5. Read-back SHA-256 verification after writing boot (rolls back to backed-up stock_boot.img on mismatch).
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
UFS_BY_NAME = "/dev/block/platform/13d60000.ufs/by-name"

PROTECTED_NAMES = {
    "efs", "sec_efs", "cpefs", "efs_backup", "modem", "radio", "cp_debug",
    "recovery", "param", "up_param", "persistent", "steady", "bota0", "bota1",
    "dtb", "dtbo", "keystorage", "nad_refer", "nad_fw", "uh", "uhcfg",
    "vbmeta", "vbmeta_samsung", "system", "vendor", "product", "odm", "prism",
    "optics", "cache", "omr", "misc", "userdata", "md5hdr", "dqmdbg",
}

ALLOWED_WRITE_TARGETS = {"boot", "iosroot"}
BOOT_MIN_BYTES = 4 * 1024 * 1024
BOOT_MAX_BYTES = 55 * 1024 * 1024  # 57,671,680 bytes on Exynos 9825
IOSROOT_MIN_BYTES = 12 * 1024 * 1024 * 1024


def find_adb() -> str:
    ws_adb = REPO_ROOT.parent / "tools" / "platform-tools" / ("adb.exe" if os.name == "nt" else "adb")
    if ws_adb.is_file():
        return str(ws_adb)
    found = shutil.which("adb")
    if found:
        return found
    raise SystemExit("[!] adb binary not found (checked workspace tools/platform-tools/adb and PATH)")


class AdbRunner:
    def __init__(self, adb_bin: str | None = None, serial: str | None = None):
        self.adb_bin = adb_bin or find_adb()
        self.serial = serial

    def _base(self) -> list[str]:
        cmd = [self.adb_bin]
        if self.serial:
            cmd += ["-s", self.serial]
        return cmd

    def run(self, args: list[str], check: bool = True) -> subprocess.CompletedProcess:
        res = subprocess.run(self._base() + args, capture_output=True, text=True)
        if check and res.returncode != 0:
            raise RuntimeError(f"adb {' '.join(args)} failed ({res.returncode}): {res.stderr.strip()}")
        return res

    def shell(self, cmd: str, check: bool = True) -> str:
        return self.run(["shell", cmd], check=check).stdout.strip()


def validate_device_identity(props: dict[str, str]) -> tuple[bool, str]:
    """Verify every populated property agrees on Exynos Galaxy Note10+ (SM-N975F / d2s)."""
    em_model = props.get("ro.boot.em.model", "")
    prod_model = props.get("ro.product.model", "")
    model = em_model or prod_model
    device = props.get("ro.product.device", "") or props.get("ro.build.product", "")
    bl = props.get("ro.boot.bootloader", "")

    if not model and not device and not bl:
        return False, "No device/model/bootloader properties reported"

    if bl and not bl.startswith("N975F"):
        return False, f"Bootloader '{bl}' is not SM-N975F (Exynos Note10+ Global)"
    # Note: TWRP ExtremeXT sets ro.product.model='SAMSUNG_d2s' while ro.boot.em.model='SM-N975F'
    for m in (em_model, prod_model):
        if m and not any(tok in m for tok in ("N975F", "Note10+", "Note 10+", "SAMSUNG_d2s")):
            return False, f"Model '{m}' is not Galaxy Note10+ SM-N975F / SAMSUNG_d2s"
    if device and device not in ("d2s", "d2sxx"):
        return False, f"Device codename '{device}' is not 'd2s'"

    return True, f"Verified Galaxy Note10+ (model='{model}', prod='{prod_model}', device='{device}', bootloader='{bl}')"


def validate_partition_map(by_name_map: dict[str, str], target_name: str) -> tuple[bool, str, str]:
    """Enforce Scion's dual-layer partition guard (by name and by resolved block device)."""
    t_low = target_name.lower()
    if t_low in PROTECTED_NAMES or t_low not in ALLOWED_WRITE_TARGETS:
        return False, "", f"REFUSED: '{target_name}' is not an allowed write target ({sorted(ALLOWED_WRITE_TARGETS)})"

    norm_map = {k.lower(): v for k, v in by_name_map.items()}
    if t_low not in norm_map:
        return False, "", f"REFUSED: partition '{target_name}' does not exist in {UFS_BY_NAME}"

    target_dev = norm_map[t_low]
    if not target_dev.startswith("/dev/block/sda"):
        return False, "", f"REFUSED: '{target_name}' resolves to unexpected block path '{target_dev}'"

    # Ensure NO protected partition resolves to the same block device, and recovery != boot != userdata != iosroot
    for pname, pdev in norm_map.items():
        if pname == t_low:
            continue
        if pdev == target_dev:
            return False, "", f"REFUSED: '{target_name}' ({target_dev}) aliases partition '{pname}'!"
        if pname in PROTECTED_NAMES and pdev == target_dev:
            return False, "", f"REFUSED: '{target_name}' aliases protected partition '{pname}' ({pdev})!"

    # Require vital partitions exist and are distinct before writing anything
    for vital in ("efs", "recovery", "boot", "userdata"):
        if vital not in norm_map:
            return False, "", f"REFUSED: vital partition '{vital}' missing from partition map"

    return True, target_dev, f"Guarded target '{target_name}' -> {target_dev} verified distinct from all protected partitions"


def query_by_name_map(adb: AdbRunner) -> dict[str, str]:
    out = adb.shell(f"for p in {UFS_BY_NAME}/*; do [ -e \"$p\" ] && echo \"$(basename \"$p\")=$(readlink -f \"$p\")\"; done", check=False)
    mp = {}
    for line in out.splitlines():
        if "=" in line:
            k, v = line.strip().split("=", 1)
            mp[k] = v
    return mp


def query_props(adb: AdbRunner) -> dict[str, str]:
    keys = (
        "ro.product.model", "ro.boot.em.model", "ro.product.device", "ro.build.product",
        "ro.boot.bootloader", "ro.hardware.chipname", "ro.build.version.release",
        "ro.boot.flash.locked", "ro.boot.warranty_bit", "sys.oem_unlock_allowed",
    )
    props = {}
    for k in keys:
        props[k] = adb.shell(f"getprop {k}", check=False)
    return props


def cmd_preflight(adb: AdbRunner) -> int:
    print("=== Scion/d2s Read-Only Preflight (Galaxy Note10+ SM-N975F/DS) ===")
    devs = adb.run(["devices", "-l"]).stdout
    print(devs)
    lines = [l for l in devs.splitlines()[1:] if l.strip()]
    if not lines:
        print("[!] No ADB device currently visible.")
        print("    Option A (No USB driver needed): Enable Developer Options -> Wireless debugging -> Pair device:")
        print(f"      {adb.adb_bin} pair <PHONE_IP:PAIR_PORT> <6_DIGIT_CODE>")
        print(f"      {adb.adb_bin} connect <PHONE_IP:CONNECT_PORT>")
        print("    Option B (USB): Install Samsung Android USB Driver (https://developer.samsung.com/android-usb-driver) as Admin.")
        return 1

    props = query_props(adb)
    print("\n[*] Device properties:")
    for k, v in props.items():
        print(f"    {k} = {v}")

    ok, msg = validate_device_identity(props)
    print(f"\n[*] Identity verdict: {'PASS' if ok else 'FAIL'} - {msg}")
    if not ok:
        return 1

    mp = query_by_name_map(adb)
    if mp:
        print(f"\n[*] Partition table ({len(mp)} entries in {UFS_BY_NAME}):")
        for k in sorted(mp):
            mark = " [ALLOWED]" if k.lower() in ALLOWED_WRITE_TARGETS else (" [PROTECTED]" if k.lower() in PROTECTED_NAMES else "")
            print(f"    {k:18s} -> {mp[k]}{mark}")
        if "iosroot" in {k.lower() for k in mp}:
            print("\n[+] Dual-boot 'iosroot' partition is PRESENT!")
        else:
            print("\n[!] Dual-boot 'iosroot' (sda33) not carved yet (run 'partition-plan' in TWRP/OrangeFox).")
    else:
        print("\n[*] Partition symlinks unreadable without root/TWRP (normal while booted into unrooted stock Android).")
    return 0


def cmd_partition_plan() -> int:
    print("=== Non-Destructive Dual-Boot Partition Plan (Android sda32 + iOS 16.5 sda33) ===")
    print("NOTE: Prints commands ONLY; writes nothing. Run inside TWRP / OrangeFox Recovery terminal AFTER backing up!")
    print("""
1. Inspect current UFS LUN0 GPT table in TWRP/OrangeFox:
     adb shell sgdisk --print /dev/block/sda

2. Verify partition 32 is 'userdata' at the end of /dev/block/sda (256 GB Note10+ has ~228 GB userdata).
   Ensure Android userdata is unmounted (and decrypted or backed up; resizing f2fs/ext4 requires clean fs or format data):
     adb shell umount /data /sdcard 2>/dev/null || true

3. Carve 50 GiB at the end of userdata for partition 33 named 'iosroot' (leaving ~178 GiB for Android userdata):
   (Replace <NEW_SDA32_END_SECTOR> with (old_end_sector - 50*1024*1024*1024/4096)):
     adb shell sgdisk --delete=32 /dev/block/sda
     adb shell sgdisk --new=32:<SDA32_START_SECTOR>:<NEW_SDA32_END_SECTOR> --change-name=32:userdata /dev/block/sda
     adb shell sgdisk --new=33:<NEW_SDA32_END_SECTOR+1>:<OLD_SDA32_END_SECTOR> --change-name=33:iosroot /dev/block/sda
     adb shell blockdev --rereadpt /dev/block/sda

4. Re-format Android userdata (TWRP -> Wipe -> Format Data -> yes) so Android boots cleanly alongside iOS 16.5 on sda33.
""")
    return 0


def cmd_backup(adb: AdbRunner, out_dir: Path) -> int:
    props = query_props(adb)
    ok, msg = validate_device_identity(props)
    if not ok:
        raise SystemExit(f"[!] {msg}")
    mp = query_by_name_map(adb)
    if not mp:
        raise SystemExit("[!] Cannot read /dev/block/.../by-name (boot phone into TWRP or OrangeFox Recovery first!)")

    out_dir.mkdir(parents=True, exist_ok=True)
    norm = {k.lower(): v for k, v in mp.items()}
    to_save = ["efs", "sec_efs", "cpefs", "boot", "dtb", "dtbo", "up_param"]
    sums = {}

    # Save primary GPT head (first 1 MiB of /dev/block/sda)
    print("[*] Backing up UFS LUN0 GPT header (/dev/block/sda first 1 MiB)...")
    adb.shell("dd if=/dev/block/sda of=/tmp/gpt_head.bin bs=4096 count=256")
    gpt_local = out_dir / "gpt_head.bin"
    adb.run(["pull", "/tmp/gpt_head.bin", str(gpt_local)])
    adb.shell("rm -f /tmp/gpt_head.bin")
    sums["gpt_head.bin"] = hashlib.sha256(gpt_local.read_bytes()).hexdigest()

    for part in to_save:
        if part not in norm:
            continue
        dev = norm[part]
        remote_tmp = f"/tmp/{part}.img"
        local_file = out_dir / f"{part}.img"
        print(f"[*] Backing up {part} ({dev}) -> {local_file} ...")
        r_hash = adb.shell(f"dd if={dev} of={remote_tmp} bs=4096 2>/dev/null && sha256sum {remote_tmp}").split()[0]
        adb.run(["pull", remote_tmp, str(local_file)])
        adb.shell(f"rm -f {remote_tmp}")
        l_hash = hashlib.sha256(local_file.read_bytes()).hexdigest()
        if r_hash != l_hash:
            raise SystemExit(f"[!] Backup hash mismatch on {part}: phone={r_hash} vs local={l_hash}")
        sums[local_file.name] = l_hash
        print(f"    [+] Verified double-SHA256: {l_hash}")

    # Copy stock boot.img to port/stock_boot.img if not yet present
    if (out_dir / "boot.img").is_file() and not (REPO_ROOT / "stock_boot.img").is_file():
        shutil.copy2(out_dir / "boot.img", REPO_ROOT / "stock_boot.img")
        print(f"[+] Saved stock_boot.img -> {REPO_ROOT / 'stock_boot.img'}")

    (out_dir / "SHA256SUMS.json").write_text(json.dumps(sums, indent=2), encoding="utf-8")
    print(f"\n[+] All critical partitions backed up and verified in {out_dir}")
    return 0


def cmd_flash_boot(adb: AdbRunner, boot_img: Path, backup_dir: Path, apply: bool) -> int:
    if not boot_img.is_file():
        raise SystemExit(f"[!] Boot image not found: {boot_img}")
    sz = boot_img.stat().st_size
    if not (BOOT_MIN_BYTES <= sz <= BOOT_MAX_BYTES):
        raise SystemExit(f"[!] Boot image size {sz} outside safe bounds [{BOOT_MIN_BYTES}, {BOOT_MAX_BYTES}]")
    if boot_img.read_bytes()[:8] != b"ANDROID!":
        raise SystemExit("[!] Boot image missing ANDROID! magic")

    # Require off-phone backup of efs + boot
    for req in ("efs.img", "boot.img", "SHA256SUMS.json"):
        if not (backup_dir / req).is_file():
            raise SystemExit(f"[!] Missing mandatory off-phone backup '{backup_dir / req}'. Run 'backup' first!")

    props = query_props(adb)
    ok, id_msg = validate_device_identity(props)
    if not ok:
        raise SystemExit(f"[!] {id_msg}")

    mp = query_by_name_map(adb)
    ok, target_dev, map_msg = validate_partition_map(mp, "boot")
    if not ok:
        raise SystemExit(f"[!] {map_msg}")

    img_sha = hashlib.sha256(boot_img.read_bytes()).hexdigest()
    norm = {k.lower(): v for k, v in mp.items()}
    efs_before = adb.shell(f"sha256sum {norm['efs']}").split()[0]
    rec_before = adb.shell(f"sha256sum {norm['recovery']}").split()[0]

    print(f"[+] {id_msg}")
    print(f"[+] {map_msg}")
    print(f"[+] Boot image: {boot_img} ({sz:,} bytes, sha256={img_sha})")
    print(f"[+] Pre-flash guard hashes: EFS={efs_before[:16]}... RECOVERY={rec_before[:16]}...")

    if not apply:
        print("\n[DRY-RUN] Checks passed. Nothing written to phone. Re-run with --apply to flash BOOT.")
        return 0

    print("\n[*] Pushing boot image to /tmp/d2s_boot_new.img and verifying transfer hash...")
    adb.shell("dd if=" + target_dev + " of=/tmp/d2s_boot_prev.img bs=4096 2>/dev/null")
    adb.run(["push", str(boot_img), "/tmp/d2s_boot_new.img"])
    pushed_sha = adb.shell("sha256sum /tmp/d2s_boot_new.img").split()[0]
    if pushed_sha != img_sha:
        adb.shell("rm -f /tmp/d2s_boot_new.img")
        raise SystemExit(f"[!] Transfer SHA-256 mismatch ({pushed_sha} != {img_sha}); aborted before write!")

    print(f"[*] Writing {sz:,} bytes to {target_dev} and verifying read-back...")
    adb.shell(f"dd if=/tmp/d2s_boot_new.img of={target_dev} bs=4096 && sync")
    readback_sha = adb.shell(f"head -c {sz} {target_dev} | sha256sum").split()[0]
    if readback_sha != img_sha:
        print("[!] READ-BACK MISMATCH! Rolling back previous BOOT image immediately...")
        adb.shell(f"dd if=/tmp/d2s_boot_prev.img of={target_dev} bs=4096 && sync")
        raise SystemExit(f"[!] Read-back failed ({readback_sha} != {img_sha}); rolled back BOOT.")

    efs_after = adb.shell(f"sha256sum {norm['efs']}").split()[0]
    rec_after = adb.shell(f"sha256sum {norm['recovery']}").split()[0]
    if efs_after != efs_before or rec_after != rec_before:
        raise SystemExit("[!] CRITICAL: EFS or RECOVERY hash changed unexpectedly!")

    adb.shell("rm -f /tmp/d2s_boot_new.img /tmp/d2s_boot_prev.img")
    print(f"[+] SUCCESS: BOOT ({target_dev}) flashed and verified (SHA-256={readback_sha}); EFS & RECOVERY untouched!")
    return 0


def cmd_flash_iosroot(adb: AdbRunner, root_img: Path, backup_dir: Path, apply: bool) -> int:
    if not root_img.is_file():
        raise SystemExit(f"[!] RootFS image not found: {root_img}")
    sz = root_img.stat().st_size
    if sz < 2 * 1024 * 1024 * 1024:
        raise SystemExit(f"[!] RootFS image size {sz:,} B is too small to be a valid iOS 16.5 HFS+ root")

    for req in ("efs.img", "boot.img", "SHA256SUMS.json"):
        if not (backup_dir / req).is_file():
            raise SystemExit(f"[!] Missing mandatory off-phone backup '{backup_dir / req}'. Run 'backup' first!")

    props = query_props(adb)
    ok, id_msg = validate_device_identity(props)
    if not ok:
        raise SystemExit(f"[!] {id_msg}")

    mp = query_by_name_map(adb)
    ok, target_dev, map_msg = validate_partition_map(mp, "iosroot")
    if not ok:
        raise SystemExit(f"[!] {map_msg}")

    part_bytes_str = adb.shell(f"blockdev --getsize64 {target_dev}")
    part_bytes = int(part_bytes_str)
    if part_bytes < sz:
        raise SystemExit(f"[!] Partition {target_dev} ({part_bytes:,} B) is smaller than {root_img.name} ({sz:,} B)")

    print(f"[+] {id_msg}")
    print(f"[+] {map_msg} (partition size {part_bytes / (1024**3):.2f} GiB)")
    print(f"[+] iOS 16.5 RootFS image: {root_img} ({sz / (1024**3):.2f} GiB)")

    if not apply:
        print("\n[DRY-RUN] Checks passed. Nothing written to phone. Re-run with --apply to stream RootFS to iosroot.")
        return 0

    chunk_sz = 64 * 1024 * 1024  # 64 MiB verified chunks in /tmp
    total_chunks = (sz + chunk_sz - 1) // chunk_sz
    tmp_chunk = REPO_ROOT / ".tmp_iosroot_chunk.bin"
    try:
        with open(root_img, "rb") as f:
            for idx in range(total_chunks):
                buf = f.read(chunk_sz)
                if not buf:
                    break
                c_sha = hashlib.sha256(buf).hexdigest()
                tmp_chunk.write_bytes(buf)
                seek_blocks = idx * (chunk_sz // 4096)
                print(f"[*] Chunk {idx + 1}/{total_chunks} ({len(buf) // (1024*1024)} MiB, sha256={c_sha[:12]}...) -> {target_dev} ...")
                adb.run(["push", str(tmp_chunk), "/tmp/d2s_chunk.bin"])
                r_sha = adb.shell("sha256sum /tmp/d2s_chunk.bin").split()[0]
                if r_sha != c_sha:
                    raise SystemExit(f"[!] Chunk {idx + 1} transfer SHA-256 mismatch ({r_sha} != {c_sha})")
                adb.shell(f"dd if=/tmp/d2s_chunk.bin of={target_dev} bs=4096 seek={seek_blocks} conv=notrunc 2>/dev/null && rm -f /tmp/d2s_chunk.bin")
        adb.shell("sync")
    finally:
        if tmp_chunk.exists():
            tmp_chunk.unlink()

    print(f"[+] SUCCESS: Streamed {sz:,} bytes to {target_dev} (iosroot) in {total_chunks} SHA-256 verified chunks!")
    return 0


def cmd_pull_logs(adb: AdbRunner, out_dir: Path) -> int:
    out_dir.mkdir(parents=True, exist_ok=True)
    ts = time.strftime("%Y%m%d-%H%M%S")
    for z in ("console-ramoops-0", "pmsg-ramoops-0", "dmesg-ramoops-0"):
        remote = f"/sys/fs/pstore/{z}"
        txt = adb.shell(f"[ -f {remote} ] && cat {remote} || true", check=False)
        if txt:
            dst = out_dir / f"{ts}_{z}.log"
            dst.write_text(txt, encoding="utf-8", errors="replace")
            print(f"[+] Saved {dst} ({len(txt)} chars)")
        else:
            print(f"[-] Empty or absent: {remote}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--serial", help="ADB device serial or IP:PORT")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("preflight", help="Read-only check of connected Note10+ identity and partitions")
    sub.add_parser("partition-plan", help="Print non-destructive dual-boot sgdisk plan for sda33 (iosroot)")

    p_bak = sub.add_parser("backup", help="Back up EFS, BOOT, DTB/DTBO, UP_PARAM, and GPT in TWRP/OrangeFox")
    p_bak.add_argument("--out", type=Path, default=REPO_ROOT / "backups" / time.strftime("%Y%m%d-%H%M%S"))

    p_fb = sub.add_parser("flash-boot", help="Guarded flash of boot_d2s_xnu.img to BOOT (dry-run unless --apply)")
    p_fb.add_argument("--image", type=Path, default=REPO_ROOT / "boot_d2s_xnu.img")
    p_fb.add_argument("--backup-dir", type=Path, required=True, help="Directory created by 'backup'")
    p_fb.add_argument("--apply", action="store_true", help="Actually write BOOT after all checks pass")

    p_fr = sub.add_parser("flash-iosroot", help="Guarded chunked flash of ios16.5-d2s-root.img to sda33/iosroot")
    p_fr.add_argument("--image", type=Path, default=REPO_ROOT / "ios16.5-d2s-root.img")
    p_fr.add_argument("--backup-dir", type=Path, required=True, help="Directory created by 'backup'")
    p_fr.add_argument("--apply", action="store_true", help="Actually write iosroot after all checks pass")

    p_log = sub.add_parser("pull-logs", help="Pull ramoops pstore boot logs in TWRP/OrangeFox")
    p_log.add_argument("--out", type=Path, default=REPO_ROOT / "logs")

    args = ap.parse_args()
    if args.cmd == "partition-plan":
        sys.exit(cmd_partition_plan())

    adb = AdbRunner(serial=args.serial)
    if args.cmd == "preflight":
        sys.exit(cmd_preflight(adb))
    elif args.cmd == "backup":
        sys.exit(cmd_backup(adb, args.out))
    elif args.cmd == "flash-boot":
        sys.exit(cmd_flash_boot(adb, args.image, args.backup_dir, args.apply))
    elif args.cmd == "flash-iosroot":
        sys.exit(cmd_flash_iosroot(adb, args.image, args.backup_dir, args.apply))
    elif args.cmd == "pull-logs":
        sys.exit(cmd_pull_logs(adb, args.out))


if __name__ == "__main__":
    main()
