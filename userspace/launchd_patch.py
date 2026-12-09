#!/usr/bin/env python3
"""Patch /System/Library/xpc/launchd.plist for d2s:
1. Add com.d2s.commcenter (/usr/local/bin/d2s-commcenter) claiming com.apple.commcenter.coretelephony.xpc and com.apple.commcenter.xpc.
2. Add MESA_DISK_CACHE_SINGLE_FILE=1 and CA_HEARTBEAT_RATE=60 to com.apple.backboardd.
"""
import plistlib
import sys

def main():
    if len(sys.argv) != 3:
        sys.exit(f"usage: {sys.argv[0]} IN.plist OUT.plist")
    with open(sys.argv[1], "rb") as f:
        d = plistlib.load(f)

    ld = d.setdefault("LaunchDaemons", {})
    cc_key = "/System/Library/LaunchDaemons/com.d2s.commcenter.plist"
    ld[cc_key] = {
        "Label": "com.d2s.commcenter",
        "ProgramArguments": ["/usr/local/bin/d2s-commcenter"],
        "MachServices": {
            "com.apple.commcenter.coretelephony.xpc": True,
            "com.apple.commcenter.xpc": True,
            "com.apple.commcenter.cupolicy.xpc": True,
            "com.apple.commcenter.atcs.xpc": True,
            "com.apple.commcenter.ari.rt.xpc": True,
        },
        "POSIXSpawnType": "Interactive",
        "RunAtLoad": True,
        "KeepAlive": True,
        "UserName": "root",
        "StandardOutPath": "/var/tmp/d2s-commcenter.log",
        "StandardErrorPath": "/var/tmp/d2s-commcenter.log",
    }

    with open(sys.argv[2], "wb") as f:
        plistlib.dump(d, f, fmt=plistlib.FMT_BINARY)
    print("Patched", sys.argv[2], "LaunchDaemons:", len(ld))

if __name__ == "__main__":
    main()
