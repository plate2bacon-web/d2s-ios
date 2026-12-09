#!/bin/bash
# SPDX-License-Identifier: MIT-0
# Build the iOS 16.5 (20F66) Case-Sensitive Journaled HFS+ (HFSX) RootFS for
# Samsung Galaxy Note10+ (SM-N975F/DS, d2s, Exynos 9825) from your iPhone X IPSW.
#
# Supports BOTH Linux (apfs-fuse + mkfs.hfsplus) and macOS (hdiutil).
#
# Usage:
#   sudo bash tools/build_ios165_rootfs.sh --ipsw /path/to/iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw [--out ios16.5-d2s-root.img] [--size 16G] [--allow-any-16]
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)

IPSW=""
OUT="$REPO_ROOT/ios16.5-d2s-root.img"
SIZE="16G"
ALLOW_ANY=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --ipsw) IPSW="$2"; shift 2 ;;
        --out) OUT="$2"; shift 2 ;;
        --size) SIZE="$2"; shift 2 ;;
        --allow-any-16) ALLOW_ANY="--allow-any-16"; shift ;;
        *) echo "Unknown arg: $1" >&2; exit 2 ;;
    esac
done

[[ -n "$IPSW" ]] || { echo "Usage: sudo bash $0 --ipsw <iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw> [--out OUT.img]" >&2; exit 2; }
[[ ${EUID:-$(id -u)} -eq 0 ]] || { echo "[!] Must run as root (sudo) to preserve iOS root/mobile/_logd UID/GID permissions." >&2; exit 1; }

WORK_EXTRACT="$REPO_ROOT/work_ipsw_extract"
echo "=== [1/3] Inspecting & Extracting iOS 16.5 IPSW ==="
python3 "$SCRIPT_DIR/extract_ipsw_ios165.py" --ipsw "$IPSW" --out "$WORK_EXTRACT" $ALLOW_ANY

OS_DMG="$WORK_EXTRACT/OS.dmg"
SYSOS_DMG="$WORK_EXTRACT/SystemOS.dmg"
APPOS_DMG="$WORK_EXTRACT/AppOS.dmg"

if [[ "$(uname -s)" == "Darwin" ]]; then
    echo "=== [2/3] Building HFSX RootFS on macOS via hdiutil ==="
    rm -f "$OUT" "${OUT}.sparseimage"
    MOUNTED=()
    cleanup_mac() {
        for dev in "${MOUNTED[@]:-}"; do
            [[ -n "$dev" ]] && hdiutil detach "$dev" -force >/dev/null 2>&1 || true
        done
    }
    trap cleanup_mac EXIT

    MNT_OS=$(hdiutil attach -readonly -nobrowse -noverify "$OS_DMG" | awk '/Apple_APFS/{print $NF; exit}')
    MOUNTED+=("$MNT_OS")
    MNT_SYS=$(hdiutil attach -readonly -nobrowse -noverify "$SYSOS_DMG" | awk '/Apple_APFS/{print $NF; exit}')
    MOUNTED+=("$MNT_SYS")
    MNT_APP=$(hdiutil attach -readonly -nobrowse -noverify "$APPOS_DMG" | awk '/Apple_APFS/{print $NF; exit}')
    MOUNTED+=("$MNT_APP")

    hdiutil create -size "${SIZE,,}" -type UDIF -fs "Case-sensitive Journaled HFS+" -volname iOSRoot "$OUT"
    [[ -f "${OUT}.dmg" ]] && mv "${OUT}.dmg" "$OUT"
    MNT_ROOT=$(hdiutil attach "$OUT" -mountpoint /Volumes/iOSRoot -owners on | awk '/Apple_HFS/{print $NF; exit}')
    MOUNTED+=("$MNT_ROOT")

    rsync -aH --numeric-ids "$MNT_OS/" "/Volumes/iOSRoot/" || true
    mkdir -p "/Volumes/iOSRoot/private/preboot/Cryptexes/OS" "/Volumes/iOSRoot/private/preboot/Cryptexes/App"
    rsync -aH --numeric-ids "$MNT_SYS/" "/Volumes/iOSRoot/private/preboot/Cryptexes/OS/" || true
    rsync -aH --numeric-ids "$MNT_APP/" "/Volumes/iOSRoot/private/preboot/Cryptexes/App/" || true

    mkdir -p "/Volumes/iOSRoot/System/Library/Caches/com.apple.dyld"
    for f in /Volumes/iOSRoot/private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld/*; do
        [[ -f "$f" ]] && ln -f "$f" "/Volumes/iOSRoot/System/Library/Caches/com.apple.dyld/$(basename "$f")"
    done
    for c in OS App; do
        src="/Volumes/iOSRoot/private/preboot/Cryptexes/$c"
        (cd "$src" && find . ! -type d ! -path './System/Library/Caches/com.apple.dyld/*') | while IFS= read -r rel; do
            rel="${rel#./}"
            dst="/Volumes/iOSRoot/$rel"
            [[ -e "$dst" || -L "$dst" ]] && continue
            mkdir -p "$(dirname "$dst")"
            if [[ -L "$src/$rel" ]]; then ln -s "$(readlink "$src/$rel")" "$dst"; else ln "$src/$rel" "$dst"; fi
        done
    done

    DB="/Volumes/iOSRoot/private/var/db"
    install -d -o 272 -g 272 -m 0751 "$DB/diagnostics"
    install -d -o 272 -g 272 -m 0755 "$DB/uuidtext" "$DB/diagnostics/timesync"
    for d in diagnostics uuidtext diagnostics/timesync; do
        install -o 272 -g 272 -m 0644 /dev/null "$DB/$d/.migrated"
    done
    install -d -o 0 -g 0 -m 0700 "/Volumes/iOSRoot/private/var/keybags"
    cat << 'EOF' > "/Volumes/iOSRoot/private/var/keybags/systembag.kb"
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>KeyBagKeys</key><data>U1dFRVQ=</data></dict></plist>
EOF
    chown 0:0 "/Volumes/iOSRoot/private/var/keybags/systembag.kb"
    chmod 0600 "/Volumes/iOSRoot/private/var/keybags/systembag.kb"

    echo "=== [3/3] Applying iOS 16.5 Bring-Up Tweaks ==="
    python3 "$SCRIPT_DIR/sweet-root-tweaks.py" "/Volumes/iOSRoot"
    test -f "/Volumes/iOSRoot/sbin/launchd"
    test -f "/Volumes/iOSRoot/System/Library/CoreServices/SpringBoard.app/SpringBoard"
    test -f "/Volumes/iOSRoot/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64"
    sync
    hdiutil detach "/Volumes/iOSRoot" -force
    MOUNTED=()
else
    echo "=== [2/3] Building HFSX RootFS on Linux via apfs-fuse + mkfs.hfsplus ==="
    rm -f "$OUT"
    bash "$SCRIPT_DIR/mkiosroot.sh" "$OS_DMG" "$SYSOS_DMG" "$APPOS_DMG" "$OUT" "$SIZE"

    echo "=== [3/3] Applying iOS 16.5 Bring-Up Tweaks ==="
    MNT_TMP=$(mktemp -d)
    trap 'umount "$MNT_TMP" 2>/dev/null || true; rmdir "$MNT_TMP" 2>/dev/null || true' EXIT
    fsck.hfsplus -f -y "$OUT" >/dev/null || true
    mount -t hfsplus -o loop,force,rw "$OUT" "$MNT_TMP"
    python3 "$SCRIPT_DIR/sweet-root-tweaks.py" "$MNT_TMP"
    test -f "$MNT_TMP/sbin/launchd"
    test -f "$MNT_TMP/System/Library/CoreServices/SpringBoard.app/SpringBoard"
    test -f "$MNT_TMP/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64"
    sync
    umount "$MNT_TMP"
    fsck.hfsplus -f -y "$OUT" >/dev/null || true
fi

sha256sum "$OUT" > "${OUT}.sha256" 2>/dev/null || shasum -a 256 "$OUT" > "${OUT}.sha256"
echo "[+] SUCCESS: iOS 16.5 RootFS built -> $OUT"
cat "${OUT}.sha256"
