#!/usr/bin/env python3
"""Apply iOS 16.5 (20F66) / iOS 16.x bring-up tweaks to an HFS+ root made by mkiosroot.sh / stage_d2s_iosroot.py.

  sudo python3 sweet-root-tweaks.py MOUNTED_ROOT [--keep-commcenter]

Auto-detects ProductBuildVersion (e.g. 20F66 for iOS 16.5) and ProductVersion (16.5)
directly from MOUNTED_ROOT/System/Library/CoreServices/SystemVersion.plist so both
iOS 16.5 (20F66, Scion baseline) and iOS 16.7.16 (20H392) work without hardcoded strings.
"""
import argparse
import glob
import os
import plistlib
import shutil
import sys

DEFAULT_BUILD, DEFAULT_VERSION = '20F66', '16.5'
MOBILE = 501


def load(path):
    with open(path, 'rb') as f:
        return plistlib.load(f)


def save(path, data, uid, gid, mode, fmt=plistlib.FMT_BINARY):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'wb') as f:
        plistlib.dump(data, f, fmt=fmt)
    if hasattr(os, 'chown'):
        os.chown(path, uid, gid)
    os.chmod(path, mode)


def detect_ios_version(root):
    sv_path = os.path.join(root, 'System/Library/CoreServices/SystemVersion.plist')
    if os.path.isfile(sv_path):
        sv = load(sv_path)
        build = sv.get('ProductBuildVersion', DEFAULT_BUILD)
        ver = sv.get('ProductVersion', DEFAULT_VERSION)
        print(f'[+] Detected iOS root version from SystemVersion.plist: iOS {ver} ({build})')
        return build, ver
    print(f'[!] SystemVersion.plist not found, defaulting to iOS {DEFAULT_VERSION} ({DEFAULT_BUILD})')
    return DEFAULT_BUILD, DEFAULT_VERSION


def merge_pref(root, name, values):
    """Merge keys into /var/mobile/Library/Preferences/NAME.plist (mobile, 0600)."""
    path = os.path.join(root, 'private/var/mobile/Library/Preferences', name + '.plist')
    data = load(path) if os.path.exists(path) else {}
    data.update(values)
    save(path, data, MOBILE, MOBILE, 0o600)
    print('pref', name, sorted(values))


def launchd(root, keep_commcenter=False):
    path = os.path.join(root, 'System/Library/xpc/launchd.plist')
    st = os.stat(path)
    plist = load(path)
    jobs = plist['LaunchDaemons']
    renamed = 0
    for job in jobs.values():
        if '_PanicOnCrash' in job:
            job['_PanicOnCrasX'] = job.pop('_PanicOnCrash')
            renamed += 1
    removed = []
    if not keep_commcenter:
        removed = [k for k, j in jobs.items() if j.get('Label') == 'com.apple.CommCenter']
        for k in removed:
            del jobs[k]
    save(path, plist, st.st_uid, st.st_gid, st.st_mode & 0o7777)
    print(f'launchd.plist: {renamed} _PanicOnCrash renamed, {len(removed)} CommCenter jobs removed')


def containers(root):
    base = os.path.join(root, 'private/var/containers')
    for sub, uid in (('Bundle', 33), ('Data/System', 0), ('Shared/SystemGroup', 0), ('Temp', 0)):
        d = os.path.join(base, sub)
        if not os.path.isdir(d):
            os.makedirs(d)
            if hasattr(os, 'chown'):
                os.chown(d, uid, uid)
            os.chmod(d, 0o755)
            print('mkdir', d)


def find_container(root, kind, identifier):
    for meta in glob.glob(os.path.join(root, 'private/var/containers', kind, '*',
                                       '.com.apple.mobile_container_manager.metadata.plist')):
        if load(meta).get('MCMMetadataIdentifier') == identifier:
            return os.path.dirname(meta)
    return None


def activation(root, build, version):
    c = find_container(root, 'Data/System', 'com.apple.mobileactivationd')
    if c is None:
        print('warning: no mobileactivationd system container in the image; skipped data ark')
        return
    d = os.path.join(c, 'Library/internal')
    os.makedirs(d, exist_ok=True)
    if hasattr(os, 'chown'):
        os.chown(d, MOBILE, MOBILE)
    os.chmod(d, 0o755)
    save(os.path.join(d, 'data_ark.plist'), {
        '-ActivationState': 'Activated', '-BrickState': False,
        '-BuildVersion': build, '-ProductVersion': version,
        '-DataMigrationCompleted': True, '-PreSydroDataMigrationCompleted': True,
    }, MOBILE, MOBILE, 0o600)
    print('data ark', d)


def audio(root):
    src = os.path.join(root, 'Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin')
    dst_dir = os.path.join(root, 'Library/Audio/Plug-Ins/HAL.disabled')
    if os.path.exists(src):
        os.makedirs(dst_dir, exist_ok=True)
        shutil.move(src, dst_dir)
        print('VirtualAudio.plugin disabled')
    for conf in glob.glob(os.path.join(root, 'System/Library/Frameworks/MediaToolbox.framework/*/SubServerConfiguration.plist')):
        st = os.stat(conf)
        data = load(conf)
        data['StartRecorderServer'] = False
        save(conf, data, st.st_uid, st.st_gid, st.st_mode & 0o7777, plistlib.FMT_XML)
        print('StartRecorderServer off', os.path.relpath(conf, root))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('root', help='Mounted HFS+ iOS root path')
    ap.add_argument('--keep-commcenter', action='store_true',
                    help='Keep com.apple.CommCenter job when using d2s_commcenter shim')
    args = ap.parse_args()

    root = args.root
    if not os.path.isdir(os.path.join(root, 'System/Library/xpc')):
        sys.exit(__doc__)

    build, version = detect_ios_version(root)
    launchd(root, keep_commcenter=args.keep_commcenter)
    containers(root)
    activation(root, build, version)
    audio(root)
    merge_pref(root, 'com.apple.migration', {
        'LastSystemVersion': build,
        'DMUserDataDisposition': {'SyntheticDidUpgrade': False, 'buildVersion': build}})
    merge_pref(root, 'com.apple.springboard', {
        'BKNoWatchdogs': True,
        'FBLaunchWatchdogExceptions': {'com.apple.purplebuddy': 100.0},
        'MCForceShowCloudConfigurationUI': False})
    merge_pref(root, 'com.apple.purplebuddy', {
        'SetupDone': True, 'SetupFinishedAllSteps': True, 'SetupVersion': 11,
        'daemonizeNeedsToRun': False})
    merge_pref(root, 'com.apple.purplebuddy.notbackedup', {
        k: False for k in ('ShouldRunDiagnosticsMiniBuddy', 'ShouldRunHSA2MiniBuddy',
                           'ShouldRunKeychainSyncMiniBuddy', 'ShouldRunMesaMiniBuddy',
                           'ShouldRunPaymentMiniBuddy', 'ShouldRunStandardMiniBuddy',
                           'SilentICDPUpgrade')})
    merge_pref(root, 'com.apple.managedconfiguration.notbackedup', {
        'LockdownActivationIndicatesCloudConfigurationAvailable': False})


if __name__ == '__main__':
    main()
