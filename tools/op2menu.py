#!/usr/bin/env python3
"""
The boot menu's saved settings (shim/menu_save.h), read or changed from the Mac while the phone is in TWRP.

  op2menu.py SERIAL show                      what is saved (reads only)
  op2menu.py SERIAL set "wifi=0 gpu_wc=2"     replaces the saved words: boot-args put over the image's own at each start
  op2menu.py SERIAL clear                     forgets them (a sector of zeros, as it was before the menu)

One 512-byte sector, the last one of the 1 MB "misc" partition. set and clear WRITE TO THE PHONE: ask its owner first.
They refuse a sector that holds anything but zeros or a record of ours, and read back what they wrote. The shim leaves
out words about heat limits, the disk and the menu, and time limits other than 300 to 900 seconds.
"""
import struct, subprocess, sys, tempfile

DEV = '/dev/block/bootdevice/by-name/misc'
SECTORS = 2048
MAGIC = b'OP2SAVE1'


def fnv(b):
    h = 2166136261
    for c in b:
        h = ((h ^ c) * 16777619) & 0xffffffff
    return h


def make(words, tries=0):
    w = words.encode('ascii')
    if len(w) > 495 or any(c < 32 or c > 126 for c in w):
        sys.exit('at most 495 plain characters')
    body = struct.pack('<I', tries) + w.ljust(496, b'\0')
    return MAGIC + struct.pack('<I', fnv(body)) + body


def parse(s):
    """(tries, words), or None for anything that is not a good record"""
    if len(s) != 512 or s[:8] != MAGIC or struct.unpack('<I', s[8:12])[0] != fnv(s[12:]) or s[511] != 0:
        return None
    return struct.unpack('<I', s[12:16])[0], s[16:].split(b'\0')[0].decode('ascii', 'replace')


def adb(serial, *cmd, data=None):
    r = subprocess.run(['adb', '-s', serial, *cmd], input=data, capture_output=True)
    if r.returncode:
        sys.exit('adb failed: ' + r.stderr.decode(errors='replace').replace(serial, '<serial>').strip())
    return r.stdout


def read(serial):
    size = int(adb(serial, 'shell', f'blockdev --getsz {DEV}').strip() or 0)
    if size != SECTORS:
        sys.exit(f'misc has {size} sectors, not {SECTORS}: not the phone this is for')
    s = adb(serial, 'exec-out', f'dd if={DEV} bs=512 skip={SECTORS - 1} count=1 2>/dev/null')
    if len(s) != 512:
        sys.exit(f'read {len(s)} bytes instead of 512')
    return s


def write(serial, sector):
    now = read(serial)
    if any(now) and now[:8] != MAGIC:
        sys.exit('the sector holds something else: nothing written')
    with tempfile.NamedTemporaryFile() as f:    # not 'cat >' over adb shell: TWRP never sees the end of the input
        f.write(sector)
        f.flush()
        adb(serial, 'push', f.name, '/tmp/op2menu.bin')
    if adb(serial, 'exec-out', 'cat /tmp/op2menu.bin') != sector:
        sys.exit('the copy on the phone is not complete: nothing written')
    adb(serial, 'shell', f'dd if=/tmp/op2menu.bin of={DEV} bs=512 seek={SECTORS - 1} count=1 conv=notrunc,fsync 2>/dev/null; '
        'echo 3 > /proc/sys/vm/drop_caches; rm /tmp/op2menu.bin')
    if read(serial) != sector:
        sys.exit('READ BACK DIFFERENTLY')


def main():
    a = sys.argv[1:]
    if len(a) == 2 and a[1] == 'show':
        s = read(a[0])
        r = parse(s)
        print('nothing saved (zeros)' if not any(s) else 'not a good record' if r is None else
              f'saved: "{r[1]}", starts since iOS last came up: {r[0]}')
    elif len(a) == 3 and a[1] == 'set':
        write(a[0], make(a[2]))
        print(f'saved: "{a[2]}"')
    elif len(a) == 2 and a[1] == 'clear':
        write(a[0], bytes(512))
        print('cleared')
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main()
