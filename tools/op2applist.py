#!/usr/bin/env python3
"""
op2applist.py: make iOS rebuild its list of apps at the next boot, so that an app newly put into /Applications shows up
(2026-12-13; the same step was done by hand for System Check on 2026-12-08). The first 4 bytes of both LaunchServices
databases change ("bdsl" -> "OP2x"), iOS then refuses them and builds new ones. Full copies are saved first.

    python3 tools/op2applist.py --adb SERIAL       (phone in TWRP; the journal must be empty: op2hfsw.py replay)
"""
import argparse
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import op2hfsw as h

ap = argparse.ArgumentParser()
g = ap.add_mutually_exclusive_group(required=True)
g.add_argument('--adb')
g.add_argument('--image')
a = ap.parse_args()
bk = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'logs', 'hfsw-backup',
                  time.strftime('%Y%m%d-%H%M%S') + '-csstore-magic')
dev = h.AdbDev(a.adb, bk, False) if a.adb else h.ImageDev(a.image, bk, False)
vol = h.Volume(dev)
vol.require_clean_journal()
cat = h.Catalog(dev, vol.vh)
base = '/private/var/containers/Data/System'
found = []
for name, rec in cat.children(vol.resolve(base)[0]):
    d = '%s/%s/Library/Caches' % (base, name)
    r = vol.resolve(d)
    for n, rec in (cat.children(r[0]) if r else []):
        if n.startswith('com.apple.LaunchServices') and n.endswith('.csstore'):
            found.append((d + '/' + n, rec))
if not found:
    h.die('no LaunchServices database found')
os.makedirs(bk, exist_ok=True)
todo = {}
for p, rec in found:
    size, = struct.unpack_from('>Q', rec, 88)
    ext = [struct.unpack_from('>II', rec, 88 + 16 + 8 * i) for i in range(8)]
    data = b''.join(dev.read(s * h.BS, n * h.BS) for s, n in ext if n)[:size]
    if len(data) != size:
        h.die('%s: more than 8 extents' % p)
    open(os.path.join(bk, os.path.basename(p)), 'wb').write(data)
    print('%s: %d bytes, starts with %r' % (p, size, data[:4]))
    if data[:4] == b'bdsl':
        dev.write(ext[0][0] * h.BS, b'OP2x', 0)
        todo[p] = (ext, data)
    elif data[:4] != b'OP2x':
        h.die('unexpected start: nothing written')
dev.flush('app list: bdsl -> OP2x (iOS rebuilds it)')
dev.cache.clear()
for p, (ext, data) in todo.items():
    now = b''.join(dev.read(s * h.BS, n * h.BS) for s, n in ext if n)[:len(data)]
    if now != b'OP2x' + data[4:]:
        h.die('%s: more than the 4 bytes changed' % p)
    print('%s: only the first 4 bytes changed' % os.path.basename(p))
