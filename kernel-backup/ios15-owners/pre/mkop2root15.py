#!/usr/bin/env python3
"""
tools/mkop2root15.py - stage Apple's iOS 15.6 root filesystem for the OnePlus 2 (branch ios15, milestone I6/I7)

Same output format as tools/mkop2root.py (iOS 12.5.7, branch main): a raw, partition-less, case-sensitive HFS+ image
("iOSRoot") that the xnu-8020 kernel's built-in HFS mounts as root from the eMMC userdata partition
(rd=emmcroot0 emmcroot=userdata). Source: the iPhone 6s Plus (iPhone8,2) IPSW, iOS 15.6 build 19G71, whose kernel is
xnu-8020.140.41, the exact source this port builds.

Only the generic tweaks of the iOS 12 tool are applied (directories devfs and daemons expect, writable tmp, fstab rw,
time zone link). None of its iOS 12.5.7 binary patches or daemon workarounds (activation, SpringBoard, shared cache,
FrontBoard, audio, MediaLibrary): those are tied to build 16H81 and would corrupt iOS 15 files. Each tweak comes back
only when the phone's log shows iOS 15 needs it.

Runs as a normal user like the iOS 12 tool (no sudo): files end up owned by the user running it (uid 501 on this Mac),
which main's HFS maps to root on the phone (bsd/op2_hfs/core/hfs_catalog.c), exactly as for the iOS 12 image.

Usage:
  python3 tools/mkop2root15.py [IPSW_OR_DMG] [OUT_IMG] [SIZE_GB]
  python3 tools/mkop2root15.py --tweak-only [IMG]     # re-apply the tweaks to an existing image (no copy)
Defaults:
  IPSW_OR_DMG = ~/Downloads/iPhone_5.5_15.6_19G71_Restore.ipsw (the root DMG is taken from it: 078-33950-077.dmg)
  OUT_IMG     = out/ios15-userdata.dmg   (generated, gitignored)
  SIZE_GB     = 12   (the root is 9.25 GiB uncompressed; 8 GB ran full. Files are stored uncompressed: the kernel has no
                      decmpfs compressor kexts, so Apple's APFS-compressed files must not stay compressed)
"""

import os
import plistlib
import shutil
import subprocess
import sys
import tempfile
import zipfile

VERSION, BUILD = '15.6', '19G71'
ROOT_DMG = '078-33950-077.dmg'          # BuildManifest: n66ap/n66map "OS"
MOBILE_UID = MOBILE_GID = 501
REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..'))


def run(cmd, check=True):
    print(f"[RUN] {' '.join(cmd)}")
    return subprocess.run(cmd, check=check, capture_output=True, text=True)


def attach(path, readonly):
    cmd = ['hdiutil', 'attach', '-plist', '-nobrowse', '-noautoopen'] + (['-readonly'] if readonly else []) + [path]
    pl = plistlib.loads(subprocess.run(cmd, check=True, capture_output=True).stdout)
    for ent in pl.get('system-entities', []):
        if 'mount-point' in ent:
            return ent['mount-point']
    sys.exit(f"no mount point for {path}")


def safe_chown(path, uid, gid):
    try:
        os.chown(path, uid, gid)
    except PermissionError:
        pass


# --- generic tweaks (from tools/mkop2root.py, unchanged in substance) ---

def tweak_directories(root):
    os.makedirs(os.path.join(root, 'dev'), exist_ok=True)             # devfs mount point
    os.chmod(os.path.join(root, 'dev'), 0o755)
    for tmp in ['private/tmp', 'private/var/tmp']:                     # world-writable, sticky
        d = os.path.join(root, tmp)
        os.makedirs(d, exist_ok=True)
        os.chmod(d, 0o1777)
    containers = os.path.join(root, 'private/var/containers')
    for sub, uid in [('Bundle', 33), ('Data/System', 0), ('Shared/SystemGroup', 0), ('Temp', 0)]:
        d = os.path.join(containers, sub)
        os.makedirs(d, exist_ok=True)
        safe_chown(d, uid, uid)
        os.chmod(d, 0o755)
    for p in ['private/var/log', 'private/var/run', 'private/var/mobile', 'private/var/mobile/Library',
              'private/var/mobile/Library/Preferences', 'private/var/mobile/Library/Caches',
              'private/var/mobile/Containers/Data/Application', 'private/var/mobile/Containers/Shared/AppGroup',
              'private/var/mobile/Containers/Bundle/Application']:
        full = os.path.join(root, p)
        os.makedirs(full, exist_ok=True)
        if 'mobile' in p:
            safe_chown(full, MOBILE_UID, MOBILE_GID)
        os.chmod(full, 0o755)
    print("  [DIRS] /dev, tmp, containers and mobile folders")


def tweak_fstab(root):
    fstab = os.path.join(root, 'private/etc/fstab')
    old = open(fstab).read() if os.path.exists(fstab) else '(none)'
    with open(fstab, 'w') as f:
        f.write('/dev/disk0s1 / hfs rw,noatime 0 1\n')
    print(f"  [FSTAB] was: {old.strip()!r}; now / is hfs rw,noatime")


def tweak_timezone(root):
    tz_dir = os.path.join(root, 'private/var/db/timezone')
    os.makedirs(tz_dir, exist_ok=True)
    zi = os.path.join(tz_dir, 'zoneinfo')
    if not os.path.lexists(zi):
        os.symlink('/usr/share/zoneinfo.default', zi)
    print("  [TIMEZONE] /var/db/timezone/zoneinfo -> /usr/share/zoneinfo.default")


def tweak_preboot(root):
    """
    iOS 15's mount-phase-1 bind-mounts /private/preboot/<boot-manifest-hash>/usr/standalone/firmware over
    /usr/standalone/firmware. On an iPhone that is the Preboot APFS volume; our single HFS root has an empty
    /private/preboot, so the mount failed ("Operation not permitted") and launchd panicked (exit 77). Recreate the path
    with a copy of the root's own firmware folder. The hash is the device tree's /chosen boot-manifest-hash
    (tools/mkadt.py), which is what mount uses.
    """
    sys.path.insert(0, os.path.join(REPO_ROOT, 'tools'))
    from mkadt import BOOT_MANIFEST_HASH
    h = BOOT_MANIFEST_HASH.hex().upper()
    dst = os.path.join(root, 'private/preboot', h, 'usr/standalone/firmware')
    if not os.path.isdir(dst):
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        subprocess.run(['cp', '-Rp', os.path.join(root, 'usr/standalone/firmware'), dst], check=True)
    print(f"  [PREBOOT] /private/preboot/{h[:12]}.../usr/standalone/firmware ({len(os.listdir(dst))} entries)")


def tweak_keybag(root):
    """
    iOS 15's keybagd (MKB_INIT, the launchd boot task "keybag") reads /private/var/keybags/systembag.kb after
    AppleKeyStore reports the system bag as loaded, and reboots ("FATAL KEYBAG ERROR: kb_load") if the file is missing.
    iOS 12's keybagd never read it. On an iPhone the restore writes this file. Our device tree has no effaceable storage,
    so keybagd takes its "No Crypto" path: the file is a property list holding a dictionary with a CFData "KeyBagKeys".
    In that path the data is not passed to AppleKeyStore, and our stand-in (OP2KeyStore.cpp) would accept any bag anyway.
    """
    d = os.path.join(root, 'private/var/keybags')
    os.makedirs(d, exist_ok=True)
    os.chmod(d, 0o700)
    kb = os.path.join(d, 'systembag.kb')
    if not os.path.exists(kb):
        with open(kb, 'wb') as f:
            plistlib.dump({'KeyBagKeys': b'OP2 no-effaceable stand-in system keybag'}, f, fmt=plistlib.FMT_BINARY)
        os.chmod(kb, 0o600)
    print(f"  [KEYBAG] /private/var/keybags/systembag.kb ({os.path.getsize(kb)} bytes, KeyBagKeys stand-in)")


def tweak_audio(root):
    """
    mediaserverd crashed every ~15 s (SIGSEGV, NULL + 0x388 in /Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin): with no
    audio hardware device, VirtualAudio finds no 'vdef' (default virtual) device and uses the NULL result. As on main
    (tools/rootfs_audio.py), install OP2NullAudio.driver, a silent 48 kHz stereo output (userland/op2audio, built for
    iOS 15 by build-ios15.sh into out/op2audio-ios15). Only the driver: main's other audio changes (moving AirPlay,
    CarPlay, Bluetooth... plug-ins aside) come back only if iOS 15's log shows them blocking.
    """
    src = os.path.join(REPO_ROOT, 'out/op2audio-ios15/OP2NullAudio.driver')
    if not os.path.isdir(src):
        sys.exit("out/op2audio-ios15/OP2NullAudio.driver missing: run userland/op2audio/build-ios15.sh")
    dst = os.path.join(root, 'Library/Audio/Plug-Ins/HAL/OP2NullAudio.driver')
    if os.path.isdir(dst):
        shutil.rmtree(dst)
    shutil.copytree(src, dst)
    print(f"  [AUDIO] /Library/Audio/Plug-Ins/HAL/OP2NullAudio.driver ({os.path.getsize(os.path.join(dst, 'OP2NullAudio'))} bytes)")
    # With OP2NullAudio installed mediaserverd still crashed at the same place (logs/daily-20261202-211530.log):
    # iOS 15's VirtualAudio builds its devices ("VADs") from audio ports (speaker, mic, Bluetooth, ...), which a plain
    # silent device does not provide. Moved aside (not deleted), as main's HAL.op2-off: mediaserverd runs with the
    # silent device only.
    va = os.path.join(root, 'Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin')
    off = os.path.join(root, 'Library/Audio/Plug-Ins/HAL.op2-off')
    if os.path.isdir(va):
        os.makedirs(off, exist_ok=True)
        shutil.move(va, os.path.join(off, 'VirtualAudio.plugin'))
    print(f"  [AUDIO] VirtualAudio.plugin in /Library/Audio/Plug-Ins/HAL.op2-off: "
          f"{os.path.isdir(os.path.join(off, 'VirtualAudio.plugin'))}")


def tweak_journal(root):
    """
    HFS+ journaling, as main's tools/rootfs-journal.sh does for the iOS 12 image. Every test boot ends with a reset
    while / is mounted read-write; without a journal that left the volume damaged ("hfs: BlockMarkFreeInternal()
    trying to free unallocated blocks", then containermanagerd's database unopenable, logs/daily-20261202-230840.log).
    With it, the kernel's HFS replays the journal at the next mount.
    """
    run(['diskutil', 'enableJournal', root], check=False)
    info = run(['diskutil', 'info', root], check=False).stdout
    pers = [l.strip() for l in info.splitlines() if 'Personality' in l or 'Journal' in l]
    print(f"  [JOURNAL] {'; '.join(pers) if pers else 'diskutil info gave nothing'}")
    if not any('Journaled' in l for l in pers):
        sys.exit("journaling did not turn on")


def check_root(root):
    v = plistlib.load(open(os.path.join(root, 'System/Library/CoreServices/SystemVersion.plist'), 'rb'))
    print(f"  [CHECK] {v.get('ProductName')} {v.get('ProductVersion')} ({v.get('ProductBuildVersion')})")
    if (v.get('ProductVersion'), v.get('ProductBuildVersion')) != (VERSION, BUILD):
        sys.exit(f"expected iOS {VERSION} ({BUILD})")
    for p in ['sbin/launchd', 'usr/lib/dyld']:
        if not os.path.exists(os.path.join(root, p)):
            sys.exit(f"missing /{p}")
    caches = os.path.join(root, 'System/Library/Caches/com.apple.dyld')
    print(f"  [CHECK] /sbin/launchd, /usr/lib/dyld present; shared caches: {sorted(os.listdir(caches)) if os.path.isdir(caches) else 'none'}")


def tweak_only(img):
    """Apply the tweaks to an existing image (no copy), as tools/mkop2root.py can for the iOS 12 image."""
    mnt = attach(img, readonly=False)
    try:
        tweak_directories(mnt)
        tweak_fstab(mnt)
        tweak_timezone(mnt)
        tweak_preboot(mnt)
        tweak_keybag(mnt)
        tweak_audio(mnt)
        tweak_journal(mnt)
        check_root(mnt)
        run(['sync'])
    finally:
        run(['hdiutil', 'detach', mnt, '-force'], check=False)
    print(f"[SUCCESS] tweaks applied to {img}")


def main():
    if len(sys.argv) > 1 and sys.argv[1] == '--tweak-only':
        return tweak_only(sys.argv[2] if len(sys.argv) > 2 else os.path.join(REPO_ROOT, 'out/ios15-userdata.dmg'))
    src = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else '~/Downloads/iPhone_5.5_15.6_19G71_Restore.ipsw')
    out_img = sys.argv[2] if len(sys.argv) > 2 else os.path.join(REPO_ROOT, 'out/ios15-userdata.dmg')
    size_gb = int(sys.argv[3]) if len(sys.argv) > 3 else 12
    print(f"=== OnePlus 2 iOS {VERSION} ({BUILD}) root stager ===\n  source {src}\n  output {out_img} ({size_gb} GB)")

    tmpdir = None
    if src.endswith('.ipsw'):
        tmpdir = tempfile.mkdtemp(prefix='op2root15-', dir=os.path.dirname(out_img))
        print(f"[STEP 0] Extracting {ROOT_DMG} from the IPSW...")
        with zipfile.ZipFile(src) as z:
            z.extract(ROOT_DMG, tmpdir)
        src = os.path.join(tmpdir, ROOT_DMG)
    src_mnt = None
    try:
        print("[STEP 1] Mounting the root DMG read-only...")
        src_mnt = attach(src, readonly=True)
        check_root(src_mnt)
        print(f"[STEP 2] Creating a blank {size_gb} GB case-sensitive HFS+ image (raw, no partition map)...")
        if os.path.exists(out_img):
            os.remove(out_img)
        run(['hdiutil', 'create', '-size', f'{size_gb}g', '-layout', 'NONE', '-fs', 'Case-sensitive HFS+',
             '-volname', 'iOSRoot', out_img])
        dst_mnt = attach(out_img, readonly=False)
        try:
            print("[STEP 3] Copying the root filesystem (several minutes)...")
            r = run(['rsync', '-aH', '--exclude=.HFS+*', '--exclude=.Trashes', '--exclude=.fseventsd',
                     '--exclude=.file', '--exclude=.ba', '--exclude=.mb', f"{src_mnt}/", f"{dst_mnt}/"], check=False)
            if r.returncode not in (0, 23):   # 23: some files not transferred (reported below)
                sys.exit(f"rsync failed ({r.returncode}):\n{r.stderr[-2000:]}")
            if r.returncode == 23:
                print(f"  [RSYNC] partial transfer, last messages:\n{r.stderr[-1500:]}")
            print("[STEP 4] Generic tweaks...")
            tweak_directories(dst_mnt)
            tweak_fstab(dst_mnt)
            tweak_timezone(dst_mnt)
            tweak_preboot(dst_mnt)
            tweak_keybag(dst_mnt)
            tweak_audio(dst_mnt)
            tweak_journal(dst_mnt)
            check_root(dst_mnt)
            run(['sync'])
            print("  " + run(['df', '-h', dst_mnt]).stdout.strip().splitlines()[-1])
        finally:
            run(['hdiutil', 'detach', dst_mnt, '-force'], check=False)
    finally:
        if src_mnt:
            run(['hdiutil', 'detach', src_mnt, '-force'], check=False)
        if tmpdir:
            for f in os.listdir(tmpdir):
                os.remove(os.path.join(tmpdir, f))
            os.rmdir(tmpdir)
    # plain hdiutil create gives UDRW = a raw volume (CRawDiskImage), like ios12-userdata.dmg; the kernel needs that
    info = run(['hdiutil', 'imageinfo', out_img]).stdout
    fmt = [l.strip() for l in info.splitlines() if l.strip().startswith(('Format:', 'Partitioned:'))]
    print(f"\n[SUCCESS] {out_img}: {os.path.getsize(out_img)} bytes, {', '.join(fmt)}")


if __name__ == '__main__':
    main()
