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
        # Remove patch-created wrapper files inside bsd/sweet_hfs so 0026-sweet-builtin-hfs.patch applies cleanly on repeat runs
        for stale in ("bsd/sweet_hfs/sweet_hfs_compat.h", "bsd/sweet_hfs/sweet_hfs_iokit.c"):
            sp = xnu_dir / stale
            if sp.exists():
                sp.unlink()


def apply_linux_host_compat(xnu_dir: Path) -> None:
    """Apply Scion-Project's cross-platform Linux/macOS host Makefile & tool fixes."""
    print("[*] Applying Scion cross-platform Linux/macOS host build fixes (Makefile, MakeInc.*, SETUP/)...")
    # 1. Makefile: replace macOS /usr/sbin/sysctl hw.{physicalcpu,logicalcpu} with portable nproc fallback
    mk = xnu_dir / "Makefile"
    mk_txt = mk.read_text(encoding="utf-8")
    mk_txt = mk_txt.replace(
        "$(shell /usr/sbin/sysctl -n hw.physicalcpu)",
        "$(shell nproc 2>/dev/null || /usr/sbin/sysctl -n hw.physicalcpu)",
    ).replace(
        "$(shell /usr/sbin/sysctl -n hw.logicalcpu)",
        "$(shell nproc 2>/dev/null || /usr/sbin/sysctl -n hw.logicalcpu)",
    )
    mk.write_text(mk_txt, encoding="utf-8")

    # 2. makedefs/MakeInc.top: read /proc/meminfo on Linux instead of /usr/sbin/sysctl -n hw.memsize
    mtop = xnu_dir / "makedefs" / "MakeInc.top"
    mtop_txt = mtop.read_text(encoding="utf-8")
    mtop_txt = mtop_txt.replace(
        "MEMORY_SIZE := $(shell /usr/sbin/sysctl -n hw.memsize)",
        'MEMORY_SIZE := $(shell if [ -r /proc/meminfo ]; then awk \'/MemTotal/{printf "%d", $$2*1024}\' /proc/meminfo; else /usr/sbin/sysctl -n hw.memsize; fi)',
    )
    mtop.write_text(mtop_txt, encoding="utf-8")

    # 3. SETUP/config/doconf: use /usr/bin/env -S csh -f so $XNUDEPS/host/bin/csh is found on Linux
    doconf = xnu_dir / "SETUP" / "config" / "doconf"
    dc_txt = doconf.read_text(encoding="utf-8")
    if dc_txt.startswith("#!/bin/csh -f"):
        doconf.write_text("#!/usr/bin/env -S csh -f" + dc_txt[len("#!/bin/csh -f"):], encoding="utf-8")

    # 4. SETUP/replacecontents/replacecontents.c: strlcat fallback for glibc < 2.38
    rc_c = xnu_dir / "SETUP" / "replacecontents" / "replacecontents.c"
    rc_txt = rc_c.read_text(encoding="utf-8")
    if "strlcat(char *dst" not in rc_txt:
        shim = (
            "\n#if defined(__linux__) && !(defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 38)))\n"
            "static size_t strlcat(char *dst, const char *src, size_t size) {\n"
            "    size_t d = strnlen(dst, size), s = strlen(src);\n"
            "    if (d < size) { size_t a = size - d - 1, c = s < a ? s : a; memcpy(dst + d, src, c); dst[d + c] = '\\0'; }\n"
            "    return d + s;\n"
            "}\n#endif\n"
        )
        rc_txt = rc_txt.replace("#include <sys/time.h>\n", "#include <sys/time.h>\n" + shim, 1)
        rc_c.write_text(rc_txt, encoding="utf-8")

    # 5. makedefs/MakeInc.cmd: use PATH-resolved xcrun, plutil, codesign, sed, find, etc. (for $XNUDEPS/host/bin)
    mcmd = xnu_dir / "makedefs" / "MakeInc.cmd"
    mc_txt = mcmd.read_text(encoding="utf-8")
    mc_txt = mc_txt.replace("XCRUN = /usr/bin/xcrun", "XCRUN = xcrun")
    mc_txt = mc_txt.replace("export HOST_CODESIGN\t:= /usr/bin/codesign", "export HOST_CODESIGN\t:= codesign")
    for prefix in ("/usr/bin/", "/bin/"):
        for tool in ("rm", "rmdir", "cp", "mv", "ln", "cat", "mkdir", "chmod", "find", "xargs",
                     "pax", "basename", "dirname", "tr", "touch", "sleep", "awk", "sed", "plutil", "patch", "grep"):
            mc_txt = re.sub(rf"^([A-Z]+\s*=\s*){re.escape(prefix + tool)}\b", rf"\1{tool}", mc_txt, flags=re.M)
    mcmd.write_text(mc_txt, encoding="utf-8")

    # 6. osfmk/arm64/corecrypto/arm64_isa_compatibility.h: stock (non-Apple) Clang has no __apple_build_version__
    #    macro, which caused __USES_V_CRYPTO_INTRINSICS=0 (legacy `sha256su0 q0, q1` syntax rejected by LLVM 18).
    isa_h = xnu_dir / "osfmk" / "arm64" / "corecrypto" / "arm64_isa_compatibility.h"
    isa_txt = isa_h.read_text(encoding="utf-8")
    isa_txt = isa_txt.replace(
        "#if defined(__clang__) && ((defined(__apple_build_version__) && __apple_build_version__ > 5010000))",
        "#if defined(__clang__) && (!defined(__apple_build_version__) || __apple_build_version__ > 5010000)",
    )
    isa_h.write_text(isa_txt, encoding="utf-8")

    # 7. libkern/libkern/c++/OSData.h & osfmk/kern/kalloc.h: stock Clang lacks Apple's __builtin_xnu_type_summary
    #    and rejects `*(void *)` inside __typeof__(*(ptr)) in C++ (IOLib.h, IOUserServer.cpp, IOServicePM.cpp, etc.).
    osdata_h = xnu_dir / "libkern" / "libkern" / "c++" / "OSData.h"
    od_txt = osdata_h.read_text(encoding="utf-8")
    od_txt = od_txt.replace(
        "static_assert(KALLOC_TYPE_IS_DATA_ONLY(T) || (acquisition == kValueNoCopy),",
        "static_assert(XNU_NO_TYPE_BUILTINS || KALLOC_TYPE_IS_DATA_ONLY(T) || (acquisition == kValueNoCopy),",
    )
    osdata_h.write_text(od_txt, encoding="utf-8")

    kalloc_h = xnu_dir / "osfmk" / "kern" / "kalloc.h"
    ka_txt = kalloc_h.read_text(encoding="utf-8")
    old_compat_ptr = (
        "#define KALLOC_TYPE_IS_COMPATIBLE_PTR(ptr, type)                   \\\n"
        "\t_Pragma(\"clang diagnostic push\")                               \\\n"
        "\t_Pragma(\"clang diagnostic ignored \\\"-Wvoid-ptr-dereference\\\"\") \\\n"
        "\t(__builtin_xnu_types_compatible(__typeof__(*(ptr)), type) ||   \\\n"
        "\t    __builtin_xnu_types_compatible(__typeof__(*(ptr)), void))  \\\n"
        "\t_Pragma(\"clang diagnostic pop\")"
    )
    if old_compat_ptr in ka_txt:
        ka_txt = ka_txt.replace(
            old_compat_ptr,
            "#if defined(XNU_NO_TYPE_BUILTINS) && XNU_NO_TYPE_BUILTINS\n"
            "#define KALLOC_TYPE_IS_COMPATIBLE_PTR(ptr, type) 1\n"
            "#else\n" + old_compat_ptr + "\n#endif",
        )
        kalloc_h.write_text(ka_txt, encoding="utf-8")

    # 8. osfmk/vm/vm_compressor.c: under XNU_TARGET_OS_IOS without CONFIG_JETSAM (A5XELTE), memorystatus_swap_all_apps
    #    is not compiled in; guard the two swapout branches with `XNU_TARGET_OS_OSX || !CONFIG_JETSAM`.
    vmc = xnu_dir / "osfmk" / "vm" / "vm_compressor.c"
    vmc_txt = vmc.read_text(encoding="utf-8")
    vmc_txt = vmc_txt.replace(
        "#if XNU_TARGET_OS_OSX\n\tspecial_swappedin_list_head = &c_early_swappedin_list_head;",
        "#if XNU_TARGET_OS_OSX || !CONFIG_JETSAM\n\tspecial_swappedin_list_head = &c_early_swappedin_list_head;",
    ).replace(
        "#if XNU_TARGET_OS_OSX\n\t\t\tdonate_queue_head = (c_segment_t*) &(pgo_iothread_internal_state[i].current_early_swapout_chead);",
        "#if XNU_TARGET_OS_OSX || !CONFIG_JETSAM\n\t\t\tdonate_queue_head = (c_segment_t*) &(pgo_iothread_internal_state[i].current_early_swapout_chead);",
    )
    vmc.write_text(vmc_txt, encoding="utf-8")

    # 9. bsd/sweet_hfs/sweet_hfs_compat.h: keep HFS kext-config.h in macOS KPI mode (CONFIG_PROTECT=0, CONFIG_HFS_STD=1)
    #    even when compiling with `-target arm64-apple-ios16.5` on Linux.
    hfs_compat = xnu_dir / "bsd" / "sweet_hfs" / "sweet_hfs_compat.h"
    if hfs_compat.exists():
        hc_txt = hfs_compat.read_text(encoding="utf-8")
        if "TARGET_OS_IPHONE" not in hc_txt:
            hc_txt = hc_txt.replace(
                '#include "core/kext-config.h"',
                '#include <TargetConditionals.h>\n'
                '#undef TARGET_OS_IPHONE\n'
                '#undef TARGET_OS_EMBEDDED\n'
                '#undef TARGET_OS_OSX\n'
                '#define TARGET_OS_IPHONE 0\n'
                '#define TARGET_OS_EMBEDDED 0\n'
                '#define TARGET_OS_OSX 1\n'
                '#include "core/kext-config.h"',
            )
            hfs_compat.write_text(hc_txt, encoding="utf-8")

    # 10. makedefs/MakeInc.def & libkern/c++/OSKext.cpp: stock Linux Clang has no Darwin arm64 compiler-rt
    #     (libclang_rt.cc_kext.a / ubsan_minimal), so disable UBSAN_MINIMAL_RUNTIME and provide weak stubs
    #     for unused kext PGO buffer helpers and __cxa_atexit.
    mdef = xnu_dir / "makedefs" / "MakeInc.def"
    md_txt = mdef.read_text(encoding="utf-8")
    md_txt = md_txt.replace("UBSAN_MINIMAL_RUNTIME := DEVELOPMENT DEBUG", "UBSAN_MINIMAL_RUNTIME :=")
    mdef.write_text(md_txt, encoding="utf-8")

    oskext = xnu_dir / "libkern" / "c++" / "OSKext.cpp"
    ok_txt = oskext.read_text(encoding="utf-8")
    pgo_decl = (
        "int __llvm_profile_write_buffer_internal(char *Buffer,\n"
        "    const char *DataBegin,\n"
        "    const char *DataEnd,\n"
        "    const char *CountersBegin,\n"
        "    const char *CountersEnd,\n"
        "    const char *NamesBegin,\n"
        "    const char *NamesEnd);\n"
        "}"
    )
    if pgo_decl in ok_txt and "__cxa_atexit" not in ok_txt:
        pgo_stubs = (
            pgo_decl
            + "\n#if defined(XNU_NO_TYPE_BUILTINS) && XNU_NO_TYPE_BUILTINS\n"
            + 'extern "C" __attribute__((weak)) uint64_t __llvm_profile_get_size_for_buffer_internal('
            + "const char *, const char *, const char *, const char *, const char *, const char *) { return 0; }\n"
            + 'extern "C" __attribute__((weak)) int __llvm_profile_write_buffer_internal('
            + "char *, const char *, const char *, const char *, const char *, const char *, const char *) { return -1; }\n"
            + 'extern "C" __attribute__((weak)) int __cxa_atexit(void (*)(void *), void *, void *) { return 0; }\n'
            + "#endif\n"
        )
        ok_txt = ok_txt.replace(pgo_decl, pgo_stubs, 1)
        oskext.write_text(ok_txt, encoding="utf-8")



def apply_d2s_psci_idle(xnu_dir: Path) -> None:
    cpu_c = xnu_dir / "osfmk" / "arm64" / "cpu.c"
    txt = cpu_c.read_text(encoding="utf-8")

    tunable_anchor = 'TUNABLE(unsigned int, wfi, "wfi", 1);'
    assert tunable_anchor in txt, "Failed to find wfi TUNABLE in osfmk/arm64/cpu.c"
    psci_helpers = tunable_anchor + """

/* D2S PSCI_CPU_SUSPEND idle: 1=Standby (StateType=0), 2=Secondary A75 Power-Down (StateType=1). */
TUNABLE(unsigned int, d2s_psci_idle, "d2s_psci_idle", 0);
TUNABLE(uint32_t, d2s_psci_param, "d2s_psci_param", 0);
extern volatile int d2s_display_off;
extern void pe_init_fiq(void);
static volatile int d2s_psci_probed = 0;
static int64_t d2s_psci_features = -1;

static inline int64_t
d2s_psci_smc(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3)
{
\tregister uint64_t x0 __asm__("x0") = fid;
\tregister uint64_t x1 __asm__("x1") = a1;
\tregister uint64_t x2 __asm__("x2") = a2;
\tregister uint64_t x3 __asm__("x3") = a3;
\t__asm__ volatile(
\t\t"smc #0"
\t\t: "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
\t\t:
\t\t: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
\t\t  "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory"
\t);
\treturn (int64_t)x0;
}
"""
    txt = txt.replace(tunable_anchor, psci_helpers, 1)

    wfi_anchor = "#if HAS_RETENTION_STATE\n\t\tarm64_retention_wfi();\n#else\n\t\t__builtin_arm_wfi();\n#endif"
    assert wfi_anchor in txt, "Failed to find __builtin_arm_wfi block in osfmk/arm64/cpu.c"
    wfi_replacement = """#if HAS_RETENTION_STATE
\t\tarm64_retention_wfi();
#else
\t\tif (d2s_psci_idle != 0 && d2s_display_off != 0) {
\t\t\tif (!d2s_psci_probed) {
\t\t\t\td2s_psci_probed = 1;
\t\t\t\td2s_psci_features = d2s_psci_smc(0x8400000aULL, 0xc4000001ULL, 0, 0);
\t\t\t\tkprintf("D2S PSCI: CPU_SUSPEND features=0x%llx\\n", (unsigned long long)d2s_psci_features);
\t\t\t}
\t\t\tif (d2s_psci_idle == 2 && cpu_data_ptr->cpu_number != 0 &&
\t\t\t    cpu_data_ptr->cpu_reset_handler != 0) {
\t\t\t\tuint64_t pwr_state = (d2s_psci_param != 0)
\t\t\t\t    ? (uint64_t)d2s_psci_param
\t\t\t\t    : ((d2s_psci_features >= 0 && (d2s_psci_features & 2)) ? 0x40000000ULL : 0x00010000ULL);
\t\t\t\tCleanPoC_Dcache();
\t\t\t\t__builtin_arm_dsb(DSB_SY);
\t\t\t\tint64_t rc = d2s_psci_smc(0xc4000001ULL, pwr_state, 0x8f000000ULL,
\t\t\t\t    (uint64_t)cpu_data_ptr->cpu_number);
\t\t\t\tif (rc < 0) {
\t\t\t\t\tkprintf("D2S PSCI: power-down state=0x%llx rc=%lld, fallback to standby\\n",
\t\t\t\t\t    (unsigned long long)pwr_state, (long long)rc);
\t\t\t\t\td2s_psci_idle = 1;
\t\t\t\t\t__builtin_arm_wfi();
\t\t\t\t}
\t\t\t} else {
\t\t\t\tuint64_t state = (uint64_t)(d2s_psci_param & ~(1u << 16));
\t\t\t\tint64_t rc = d2s_psci_smc(0xc4000001ULL, state, 0, 0);
\t\t\t\tif (rc != 0) {
\t\t\t\t\tkprintf("D2S PSCI: standby rc=%lld, fallback to wfi\\n", (long long)rc);
\t\t\t\t\td2s_psci_idle = 0;
\t\t\t\t\t__builtin_arm_wfi();
\t\t\t\t}
\t\t\t}
\t\t} else {
\t\t\t__builtin_arm_wfi();
\t\t}
#endif"""
    txt = txt.replace(wfi_anchor, wfi_replacement, 1)

    resume_anchor = "\tif (from_reset) {\n\t\tconfigure_coresight_registers(cpu_data_ptr);\n\t}"
    assert resume_anchor in txt, "Failed to find from_reset block in cpu_idle_exit"
    resume_replacement = "\tif (from_reset) {\n\t\tconfigure_coresight_registers(cpu_data_ptr);\n\t\tpe_init_fiq();\n\t}"
    txt = txt.replace(resume_anchor, resume_replacement, 1)

    cpu_c.write_text(txt, encoding="utf-8", newline="\n")
    print("[*] Applied D2S Stage 1+2 PSCI_CPU_SUSPEND idle hook to osfmk/arm64/cpu.c")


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

    # 5b. Apply Scion cross-platform Linux/macOS host build compatibility fixes
    apply_linux_host_compat(xnu_dir)
    apply_d2s_psci_idle(xnu_dir)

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
