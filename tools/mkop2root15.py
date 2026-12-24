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

Runs as root (sudo) and keeps Apple's owners: both images are mounted with ownership on, rsync -aH as root copies
uid/gid, and the folders the tweaks add get their iOS owners (mobile = 501:501, everything else root). The iOS 15
kernel's HFS shows owners as stored. (main's tool ran without sudo, so every file was the Mac user's uid 501, and its
HFS mapped 501 to root; that made everything iOS's mobile user (also 501) creates root's, and iOS 15's _securityd and
mobile daemons could not write their own folders: logs/daily-20261203-024629.log.) The output image is handed back to
the user who ran sudo.

Usage:
  sudo python3 tools/mkop2root15.py [IPSW_OR_DMG] [OUT_IMG] [SIZE_GB]
  sudo python3 tools/mkop2root15.py --tweak-only [IMG]     # re-apply the tweaks to an existing image (no copy)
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
    cmd = ['hdiutil', 'attach', '-plist', '-nobrowse', '-noautoopen', '-owners', 'on'] + \
        (['-readonly'] if readonly else []) + [path]
    pl = plistlib.loads(subprocess.run(cmd, check=True, capture_output=True).stdout)
    for ent in pl.get('system-entities', []):
        if 'mount-point' in ent:
            return ent['mount-point']
    sys.exit(f"no mount point for {path}")


def safe_chown(path, uid, gid):
    os.chown(path, uid, gid)    # runs as root: a failure is an error, not something to skip


# (path, uid, gid) the image must have; Apple's owners, checked after every build/tweak run
OWNER_CHECKS = [
    ('sbin/launchd', 0, 0),
    ('usr/libexec/securityd', 0, 0),
    ('private/var/mobile', MOBILE_UID, MOBILE_GID),
    ('private/var/mobile/Library/Preferences', MOBILE_UID, MOBILE_GID),
]


def check_owners(root):
    bad = []
    for p, uid, gid in OWNER_CHECKS:
        st = os.lstat(os.path.join(root, p))
        ok = (st.st_uid, st.st_gid) == (uid, gid)
        print(f"  [OWNER] /{p}: {st.st_uid}:{st.st_gid} {'ok' if ok else f'WANT {uid}:{gid}'}")
        if not ok:
            bad.append(p)
    kc = os.path.join(root, 'private/var/Keychains')
    if os.path.isdir(kc):
        st = os.lstat(kc)
        print(f"  [OWNER] /private/var/Keychains: {st.st_uid}:{st.st_gid} mode {oct(st.st_mode & 0o7777)} (as in Apple's root)")
    if bad:
        sys.exit(f"wrong owners: {bad}")


def give_back(path):
    """hand the output image to the user who ran sudo, so the normal-user tools (flash_userdata.py) can use it"""
    uid, gid = os.environ.get('SUDO_UID'), os.environ.get('SUDO_GID')
    if uid and gid:
        os.chown(path, int(uid), int(gid))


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
    # Today's sound (SOUND-PLAN.md step 6): our shim bundle sits in HAL/VirtualAudio.plugin and loads Apple's
    # untouched binary from HAL.op2-off, patching model, policy and MGGetBoolAnswer/_os_feature_enabled_impl.
    vsrc = os.path.join(REPO_ROOT, 'out/op2audio-ios15/VirtualAudio.plugin')
    if not os.path.isdir(vsrc):
        sys.exit("out/op2audio-ios15/VirtualAudio.plugin missing: run userland/op2audio/build-ios15.sh")
    vdst = os.path.join(root, 'Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin')
    if os.path.isdir(vdst):
        shutil.rmtree(vdst)
    shutil.copytree(vsrc, vdst)
    print(f"  [AUDIO] VA shim installed at /Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin")


def tweak_op2_userland(root):
    """
    Userland binaries installed on the phone today (2026-12-24), in preallocated zero-padded slots so later builds
    update them in place from TWRP with tools/op2hfsw.py write (no delete/put, no reflash). Rebuild from source with:
      bash userland/op2video/build.sh     -> out/op2video/libop2video.dylib (kernel DYLD inserts it into SpringBoard)
      bash userland/op2slider/build.sh    -> out/op2slider/op2sliderd (supervised by /usr/local/bin/op2ssh)
      bash tools/build-op2ssh.sh         -> out/op2ssh/op2ssh (embeds dash/dropbear; forks the op2sliderd supervisor)
    The LaunchDaemon plist userland/op2slider/com.op2.sliderd.plist is deliberately NOT installed: op2ssh already
    supervises op2sliderd and running both would start two daemons. Built before this root-only script runs (setup.sh
    builds them as the normal user, or run the three build scripts above yourself) so out/ never becomes root-owned.
    """
    MiB = 1 << 20
    for rel, size, src, script in (
        ('usr/local/lib/libop2video.dylib', 4 * MiB, 'out/op2video/libop2video.dylib', 'bash userland/op2video/build.sh'),
        ('usr/local/bin/op2sliderd', 1 * MiB, 'out/op2slider/op2sliderd', 'bash userland/op2slider/build.sh'),
        ('usr/local/bin/op2ssh', 4 * MiB, 'out/op2ssh/op2ssh', 'bash tools/build-op2ssh.sh'),
    ):
        full_src = os.path.join(REPO_ROOT, src)
        if not os.path.isfile(full_src):
            sys.exit(f"{src} missing: run {script} (as your normal user, before sudo mkop2root15.py)")
        data = open(full_src, 'rb').read()
        if len(data) > size:
            sys.exit(f"{src} is {len(data)} bytes; its slot is {size}")
        path = os.path.join(root, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            f.write(data)
            f.write(b'\0' * (size - len(data)))
        safe_chown(path, 0, 0)
        os.chmod(path, 0o755)
        print(f"  [USERLAND] /{rel}: {size}-byte slot ({len(data)} bytes of {src})")


def tweak_prefs(root):
    """
    Accessibility preferences (2026-12-05), as main's tools/rootfs_prefs.py does for iOS 12:
    AssistiveTouch off (on iOS 15 its button and menu drew as grey/white blocks, the UI dropped to a third of its
    frame rate and SpringBoard crashed once: logs/daily-20261205-102711.log), Reduce Transparency off
    (EnhancedBackgroundContrastEnabled; it was on until 2026-12-14 for the CPU-drawn UI, whose software renderer cannot
    blur. The GPU can, and with it on the App Library is black). For a metal=0 install set it to True. Owner mobile, 0600, binary plist, as cfprefsd writes it.
    """
    pref = os.path.join(root, 'private/var/mobile/Library/Preferences/com.apple.Accessibility.plist')
    data = {}
    if os.path.exists(pref):
        try:
            data = plistlib.load(open(pref, 'rb'))
        except Exception:
            data = {}
    data.update({'AssistiveTouchEnabled': False, 'EnhancedBackgroundContrastEnabled': False})
    os.makedirs(os.path.dirname(pref), exist_ok=True)
    with open(pref, 'wb') as f:
        plistlib.dump(data, f, fmt=plistlib.FMT_BINARY)
    safe_chown(pref, MOBILE_UID, MOBILE_GID)
    os.chmod(pref, 0o600)
    print(f"  [PREFS] com.apple.Accessibility: {data}")


def tweak_gpu_slots(root):
    """
    GPU userland slots (2026-12-05), as main's tools/rootfs_g5.py: every file the GPU work iterates on gets a generous
    zero-padded slot once, here, and later builds are copied over it in place on the phone (tools/op2hfsw.py write), with no
    new files and no reflash. Zero padding after a Mach-O is harmless to dyld; an all-zero slot = not installed.
      /System/Library/Extensions/OP2Metal.bundle   Info.plist, OP2Metal.clients, OP2Metal: the iOS 15 build
                                                   (userland/OP2Metal/build-ios15.sh) in a 2 MiB slot
      /usr/local/lib/op2mtl.dylib                  24 MiB: Mesa fd4 + AIR front end (main's tools/mesa-ios.sh, not
                                                   built for iOS 15 yet: zeros until then; main's was 8.4 MB)
    Nothing loads them until the kernel publishes the GPU service (OP2GPU, not ported to xnu-8020 yet).
    """
    MiB = 1 << 20

    def slot(rel, size, src=None):
        data = open(src, 'rb').read() if src and os.path.exists(src) else b''
        if len(data) > size:
            sys.exit(f"{src} is {len(data)} bytes; its slot is {size}")
        path = os.path.join(root, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            f.write(data)
            f.write(b'\0' * (size - len(data)))
        safe_chown(path, 0, 0)
        os.chmod(path, 0o755)
        print(f"  [GPU] /{rel}: {size}-byte slot" + (f" ({len(data)} bytes of {os.path.basename(src)})" if data else " (empty)"))

    build = os.path.join(REPO_ROOT, 'out/op2metal-ios15/OP2Metal.bundle')
    bundle = 'System/Library/Extensions/OP2Metal.bundle'
    os.makedirs(os.path.join(root, bundle), exist_ok=True)
    for f in ('Info.plist', 'OP2Metal.clients'):
        src = os.path.join(build, f) if os.path.exists(os.path.join(build, f)) else os.path.join(REPO_ROOT, 'userland/OP2Metal', f)
        shutil.copy(src, os.path.join(root, bundle, f))
        safe_chown(os.path.join(root, bundle, f), 0, 0)
        os.chmod(os.path.join(root, bundle, f), 0o644)
    safe_chown(os.path.join(root, bundle), 0, 0)
    os.chmod(os.path.join(root, bundle), 0o755)
    slot(bundle + '/OP2Metal', 2 * MiB, os.path.join(build, 'OP2Metal'))
    slot('usr/local/lib/op2mtl.dylib', 24 * MiB, os.path.join(REPO_ROOT, 'out/mesa-ios15/out/op2mtl.dylib'))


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
        tweak_prefs(mnt)
        tweak_gpu_slots(mnt)
        tweak_op2_userland(mnt)
        tweak_journal(mnt)
        check_root(mnt)
        check_owners(mnt)
        run(['sync'])
    finally:
        run(['hdiutil', 'detach', mnt, '-force'], check=False)
    give_back(img)
    print(f"[SUCCESS] tweaks applied to {img}")


def main():
    if os.geteuid() != 0:
        sys.exit("run with sudo: the image must keep Apple's file owners (see the header)")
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
            tweak_prefs(dst_mnt)
            tweak_gpu_slots(dst_mnt)
            tweak_op2_userland(dst_mnt)
            tweak_journal(dst_mnt)
            check_root(dst_mnt)
            check_owners(dst_mnt)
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
    give_back(out_img)
    # plain hdiutil create gives UDRW = a raw volume (CRawDiskImage), like ios12-userdata.dmg; the kernel needs that
    info = run(['hdiutil', 'imageinfo', out_img]).stdout
    fmt = [l.strip() for l in info.splitlines() if l.strip().startswith(('Format:', 'Partitioned:'))]
    print(f"\n[SUCCESS] {out_img}: {os.path.getsize(out_img)} bytes, {', '.join(fmt)}")


if __name__ == '__main__':
    main()
