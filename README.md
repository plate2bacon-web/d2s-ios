# iOS 16.5 (`20F66`) Port for Samsung Galaxy Note10+ (`SM-N975F/DS` / `d2s` / Exynos 9825)

Unified **iOS 16.5 (`20F66`)** hardware port for the **Samsung Galaxy Note10+ Global Dual-SIM (`SM-N975F/DS`, `d2s`, Exynos 9825)**, built natively from Windows without WSL2 by combining:

1. **[Scion-Project](https://github.com/Scion-Project)** (`scion-kernel`, `scion-installer`, HakiOS):
   - **iOS 16.5 (`20F66`)** donor profile (`iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw`, `iPhone10,3` / `D22AP` arm64 userland).
   - Scion/HakiOS kernel & graphics drivers adapted for Exynos 9825 (`b2l_hakios_net`, `b2l_hakios_sta`, `b2l_hakios_apple80211`, `d2s_mali_hakios`, `libhakiosmetal`, and `tools/d2s-metal/air` AIR-to-NIR shader compiler).
   - Scion's dual-layer protected-partition flash guard (`tools/d2s_flash_guard.py`) and encrypted cloud RootFS build architecture (`.github/workflows/ios165-rootfs.yml`).
2. **[gorkemoji/ios-d2s (`d2s-bringup`)](https://github.com/gorkemoji/ios-d2s/tree/d2s-bringup)**:
   - Direct Samsung **S-Boot -> EL1 bare-metal loader (`shim/d2s`) -> XNU 8796** boot chain (eliminates the missing Exynos 9825 Mu-Silicium UEFI blocker).
   - Complete Exynos 9825 / Note10+ hardware drivers: UFS 3.0 (`0x13D60000`) + Journaled HFS+ dual-boot (`sda33` / `iosroot`, keeping Android `userdata` `sda32` intact), Dynamic AMOLED `1440x3040` -> `1125x2436` @ 60 Hz scanout (`0xCA000000`), `S6SY771` touchscreen (`hsi2c_10` @ `0x104B0000`) + S-Pen, `MAX77705` battery fuel gauge, `BCM4375B1` Wi-Fi + Bluetooth, audio, `BCM4775B1` sensor hub (`USI16`/`SPI17` @ `0x10970000`), and iOS userspace shims (`userspace/`).
3. **[cappedcat1710/ios-d2s (`d2s-smp`)](https://github.com/cappedcat1710/ios-d2s/tree/d2s-smp)**:
   - Patch `0137-d2s-dynamiq-mpidr-normalize.patch`: normalizes Exynos 9825 DynamIQ `MT=1` MPIDR values (`0x81000x00` -> `0..5`) so all **8 CPU cores** (4x Cortex-A55 + 2x Cortex-A75 + 2x Mongoose M4) start under PSCI + GIC-400 (GICv2).
   - Mesa Panfrost + `d2sdrm` stand-in (`tools/d2s-gl`) and `D2SMetal.bundle` AIR-to-NIR pipeline (`tools/d2s-metal`).

> **Disclaimer:** Experimental research bring-up. Contains **zero** proprietary Apple or Samsung binaries. Unlocking the SM-N975F/DS bootloader wipes the device and permanently trips the Samsung Knox e-fuse (`0x1`). Back up `EFS`, `SEC_EFS`, `BOOT`, and `GPT` off-device before any flash.

---

## Quick Start on Windows (No WSL2 Required)

All host builds, verification checks, and guarded ADB operations run through [`d2s.ps1`](d2s.ps1) using the portable toolchain in `..\tools\` (Python 3.12.8, Arm GNU `aarch64-none-elf-gcc` 13.3, MinGit 2.47, Android `platform-tools`):

```powershell
# 1. Run Scion-style partition & identity safety guard unit tests
.\d2s.ps1 test

# 2. Verify all 715 XNU 8796 kernel source files + 93 core patches + 36 d2s drivers stage cleanly
.\d2s.ps1 verify-xnu

# 3. Compile shim/d2s/out/Image from source, generate 8-core d2s_smp.adt, and build boot_d2s_xnu.img
#    (Use --stock stock_boot.img once dumped from the phone, or --synthetic-header for local test builds)
.\d2s.ps1 build-boot --synthetic-header

# 4. Read-only preflight check of the connected Galaxy Note10+
.\d2s.ps1 preflight

# 5. Inspect & extract an iPhone X iOS 16.5 (20F66) IPSW
.\d2s.ps1 inspect-ipsw --ipsw C:\path\to\iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw

# 6. In TWRP / OrangeFox Recovery: back up EFS, SEC_EFS, BOOT, DTB/DTBO, UP_PARAM, and GPT
.\d2s.ps1 backup

# 7. Print non-destructive dual-boot GPT plan (carve 50 GiB sda33 'iosroot' after Android sda32)
.\d2s.ps1 partition-plan

# 8. Guarded dry-run (default), then --apply to flash iOS 16.5 RootFS (sda33) and BOOT
.\d2s.ps1 flash-iosroot --image .\ios16.5-d2s-root.img --backup-dir .\backups\<TIMESTAMP>
.\d2s.ps1 flash-iosroot --image .\ios16.5-d2s-root.img --backup-dir .\backups\<TIMESTAMP> --apply

.\d2s.ps1 build-boot --stock .\stock_boot.img
.\d2s.ps1 flash-boot --image .\boot_d2s_xnu.img --backup-dir .\backups\<TIMESTAMP>
.\d2s.ps1 flash-boot --image .\boot_d2s_xnu.img --backup-dir .\backups\<TIMESTAMP> --apply

# 9. Pull ramoops early loader + XNU boot logs in TWRP / OrangeFox
.\d2s.ps1 pull-logs
```

---

## Cloud Builds Without WSL2 (GitHub Actions)

Push this repository to a **private** GitHub repository under your account:

1. **`.github/workflows/xnu.yml` (`xnu-d2s`)**:
   - Runs `0019-stage-libpthread.sh`, `0020-stage-bearssl.sh`, `0026-stage-hfs.sh`, and `xnu/d2s/stage_d2s_xnu.py` on `macos-15`.
   - Builds the unified 8-core + full-driver `kernel.development.a5xelte` Mach-O (`xnu-kernel-d2s` artifact) AND compiles the iOS 16.5 `arm64` userspace helpers (`d2s-userspace-ios165` artifact -> `d2s-userspace-files.bin`).
2. **`.github/workflows/d2s-gl.yml` (`d2s-gl`)**:
   - Builds Mesa Panfrost for iOS (`d2s-gl`) and `D2SMetal.bundle` (`d2s-metal`).
3. **`.github/workflows/ios165-rootfs.yml` (`ios165-rootfs-private`)**:
   - Add a repository secret named `ROOTFS_PASSPHRASE`.
   - Trigger via **Actions -> ios165-rootfs-private -> Run workflow**: downloads `iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw` from Apple's CDN on `ubuntu-24.04`, builds the Case-Sensitive Journaled HFS+ (`HFSX`) `ios16.5-d2s-root.img` via `apfs-fuse` + `mkfs.hfsplus` + `sweet-root-tweaks.py`, and uploads AES-256 encrypted split chunks (`ios165-d2s-rootfs-encrypted`).
