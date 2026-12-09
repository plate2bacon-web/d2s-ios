#!/usr/bin/env python3
"""Inspect and extract OS, SystemOS, and AppOS DMGs from an iPhone X iOS 16.5 (20F66) IPSW.

Follows Scion-Project's sysimage/select-system.py verification rules:
- Expects iPhone10,3 / iPhone10,6 (D22AP / D221AP) iOS 16.5 (20F66) by default
  (iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw, 6,165,698,198 bytes),
  or any iPhone10,3 iOS 16.x IPSW (such as 16.7.16 20H392) when --allow-any-16 is given.
- Parses BuildManifest.plist inside the IPSW zip to locate the exact OS, SystemOS, and AppOS
  DMG filenames dynamically (never hardcodes 087-xxxxx-xxx.dmg names).
- Works on Windows, Linux, and macOS using Python's built-in zipfile + plistlib.
"""
import argparse
import json
import plistlib
import shutil
import sys
import zipfile
from pathlib import Path

SCION_IOS165_SIZE = 6165698198
SCION_IOS165_VER = "16.5"
SCION_IOS165_BUILD = "20F66"


def inspect_ipsw(ipsw_path: Path, allow_any_16: bool = False) -> dict:
    if not ipsw_path.is_file():
        raise SystemExit(f"[!] IPSW file not found: {ipsw_path}")

    size = ipsw_path.stat().st_size
    with zipfile.ZipFile(ipsw_path, "r") as zf:
        if "BuildManifest.plist" not in zf.namelist():
            raise SystemExit(f"[!] {ipsw_path} has no BuildManifest.plist (not a valid IPSW)")
        bm = plistlib.loads(zf.read("BuildManifest.plist"))

    ver = bm.get("ProductVersion", "")
    build = bm.get("ProductBuildVersion", "")
    types = bm.get("SupportedProductTypes", [])

    if "iPhone10,3" not in types and "iPhone10,6" not in types:
        raise SystemExit(f"[!] Wrong device IPSW: SupportedProductTypes={types} (need iPhone10,3 / iPhone X)")

    if not allow_any_16:
        if ver != SCION_IOS165_VER or build != SCION_IOS165_BUILD:
            raise SystemExit(
                f"[!] IPSW is iOS {ver} ({build}), expected Scion iOS {SCION_IOS165_VER} ({SCION_IOS165_BUILD}). "
                f"Pass --allow-any-16 to accept other iOS 16.x builds (e.g. 16.7.16 20H392)."
            )
    else:
        if not ver.startswith("16."):
            raise SystemExit(f"[!] IPSW is iOS {ver} ({build}); only iOS 16.x (xnu-8796) is supported.")

    # Locate the Customer Erase Install identity for D22AP (iPhone10,3)
    # Note: On iOS 16.5 (20F66) BuildManifest.plist names cryptex keys 'Cryptex1,SystemOS' and 'Cryptex1,AppOS';
    # later/custom manifests may also use 'SystemOS' and 'AppOS'. Support both cleanly.
    def pick_path(manifest: dict, *keys: str) -> str | None:
        for k in keys:
            p = manifest.get(k, {}).get("Info", {}).get("Path")
            if p:
                return p
        return None

    os_dmg = sysos_dmg = appos_dmg = dt_im4p = None
    for target_cls in ("d22ap", "d221ap"):
        for ident in bm.get("BuildIdentities", []):
            info = ident.get("Info", {})
            if info.get("DeviceClass") == target_cls and info.get("RestoreBehavior") == "Erase":
                manifest = ident.get("Manifest", {})
                os_dmg = pick_path(manifest, "OS")
                sysos_dmg = pick_path(manifest, "Cryptex1,SystemOS", "SystemOS")
                appos_dmg = pick_path(manifest, "Cryptex1,AppOS", "AppOS")
                dt_im4p = pick_path(manifest, "DeviceTree", "RestoreDeviceTree")
                if os_dmg and sysos_dmg and appos_dmg:
                    break
        if os_dmg and sysos_dmg and appos_dmg:
            break

    if not os_dmg or not sysos_dmg or not appos_dmg:
        raise SystemExit(
            f"[!] Could not find OS/SystemOS/AppOS DMGs in BuildManifest.plist "
            f"(OS={os_dmg}, SystemOS={sysos_dmg}, AppOS={appos_dmg})"
        )

    return {
        "ipsw": str(ipsw_path),
        "size": size,
        "exact_scion_165_size_match": (size == SCION_IOS165_SIZE),
        "product_version": ver,
        "product_build": build,
        "supported_devices": types,
        "os_dmg": os_dmg,
        "sysos_dmg": sysos_dmg,
        "appos_dmg": appos_dmg,
        "devicetree_im4p": dt_im4p,
    }


def extract_ipsw(ipsw_path: Path, out_dir: Path, meta: dict) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    targets = [
        ("OS.dmg", meta["os_dmg"]),
        ("SystemOS.dmg", meta["sysos_dmg"]),
        ("AppOS.dmg", meta["appos_dmg"]),
    ]
    if meta.get("devicetree_im4p"):
        targets.append(("DeviceTree.d22ap.im4p", meta["devicetree_im4p"]))

    with zipfile.ZipFile(ipsw_path, "r") as zf:
        for link_name, member in targets:
            dst = out_dir / Path(member).name
            alias = out_dir / link_name
            if not dst.exists():
                print(f"[*] Extracting {member} -> {dst} ...")
                with zf.open(member) as src, open(dst, "wb") as out_f:
                    shutil.copyfileobj(src, out_f, length=8 * 1024 * 1024)
            else:
                print(f"[+] Already extracted: {dst}")
            if alias != dst and not alias.exists():
                try:
                    alias.hardlink_to(dst)
                except Exception:
                    shutil.copy2(dst, alias)

    (out_dir / "ipsw_manifest.json").write_text(json.dumps(meta, indent=2), encoding="utf-8")
    print(f"[+] IPSW extraction complete -> {out_dir}")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--ipsw", type=Path, required=True,
                    help="Path to iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw")
    ap.add_argument("--out", type=Path,
                    help="Directory to extract OS.dmg, SystemOS.dmg, AppOS.dmg into (omit for inspect-only)")
    ap.add_argument("--allow-any-16", action="store_true",
                    help="Accept any iOS 16.x iPhone10,3 IPSW (e.g. 16.5 20F66 or 16.7.16 20H392)")
    args = ap.parse_args()

    meta = inspect_ipsw(args.ipsw, allow_any_16=args.allow_any_16)
    print(json.dumps(meta, indent=2))
    if args.out:
        extract_ipsw(args.ipsw, args.out, meta)


if __name__ == "__main__":
    main()
