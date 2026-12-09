#!/bin/sh
# Sideload a decrypted .ipa onto Galaxy Note 10+ (d2s) iOS 16 over Wi-Fi SSH.
# Usage:
#   ./tools/d2s-install-ipa.sh App.ipa [phone-ip]
#   ./tools/d2s-install-ipa.sh -u App.app [phone-ip]
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
KEY="$ROOT/other_folders/d2s-ssh-work/out/id_ed25519"
UIC="$ROOT/other_folders/d2s-ssh-work/out/bergamotauicache"
PACSTRIP="$ROOT/other_folders/Bergamota/tools/renegade/pacstrip.py"

if [ "${1:-}" = "-u" ]; then
	app=$(basename "$2")
	IP="${3:-192.168.1.30}"
	ssh -i "$KEY" "root@$IP" "/usr/local/bin/bergamotauicache -u '/Applications/$app'; /usr/local/bin/rm -rf '/Applications/$app'"
	exit 0
fi

if [ $# -lt 1 ]; then
	echo "Usage: $0 App.ipa [phone-ip (default 192.168.1.30)]" >&2
	echo "       $0 -u App.app [phone-ip]" >&2
	exit 1
fi

IPA="$1"
IP="${2:-192.168.1.30}"
[ -f "$IPA" ] || { echo "IPA not found: $IPA" >&2; exit 1; }
[ -x "$UIC" ] || { echo "Missing $UIC" >&2; exit 1; }

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
unzip -q "$IPA" -d "$TMP"
APP=$(ls -d "$TMP"/Payload/*.app | head -1)
[ -d "$APP" ] || { echo "No Payload/*.app inside $IPA" >&2; exit 1; }
NAME=$(basename "$APP")

# Find all Mach-O binaries inside bundle
MACHOS="$TMP/machos.txt"
find "$APP" -type f | while read -r f; do
	case $(od -An -tx1 -N4 "$f" | tr -d ' \n') in
	cffaedfe|cafebabe|cafebabf) echo "$f" ;;
	esac
done > "$MACHOS"

# Check for FairPlay encryption
while read -r f; do
	if otool -l "$f" | grep -A4 LC_ENCRYPTION_INFO | grep -q 'cryptid 1'; then
		echo "$NAME: ${f#"$APP"/} is FairPlay-encrypted (App Store download) — needs a decrypted IPA" >&2
		exit 1
	fi
done < "$MACHOS"

# Strip arm64e PAC instructions if present
if [ -f "$PACSTRIP" ] && [ -s "$MACHOS" ]; then
	tr '\n' '\0' < "$MACHOS" | xargs -0 python3 -I "$PACSTRIP" | grep -v ': no PAC code$' || true
fi

# Re-sign inside-out ad-hoc preserving entitlements
rm -rf "$APP/_CodeSignature" "$APP/embedded.mobileprovision"
find "$APP" -depth \( -name '*.dylib' -o -name '*.framework' -o -name '*.appex' -o -name '*.app' \) | while read -r b; do
	ENTS="$TMP/ents.plist"
	if codesign -d --entitlements :- "$b" > "$ENTS" 2>/dev/null && [ -s "$ENTS" ]; then
		codesign -f -s - --entitlements "$ENTS" "$b" >/dev/null 2>&1 || codesign -f -s - "$b" >/dev/null
	else
		codesign -f -s - "$b" >/dev/null
	fi
done
echo "[+] Re-signed $NAME"

# Remove previous copy, upload via scp -O -r, fix ownership/perms, register with LaunchServices
ssh -i "$KEY" "root@$IP" "/usr/local/bin/rm -rf '/Applications/$NAME'"
scp -O -r -i "$KEY" "$APP" "root@$IP:/Applications/"
ssh -i "$KEY" "root@$IP" "/usr/local/bin/chown -R 0:80 '/Applications/$NAME' && /usr/local/bin/bergamotauicache '/Applications/$NAME'"
echo "[+] Installed and registered $NAME on $IP!"
