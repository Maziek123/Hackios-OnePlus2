#!/usr/bin/env python3
"""
op2addapp.py: put an app folder from the Mac into the iOS volume's /Applications (2026-12-15; first used for TrollStore).

    python3 tools/op2addapp.py (--adb SERIAL | --image FILE) [--dry-run] PATH/Some.app

All files go in with one flush: data first, then the folder records, the volume header last. Owner root:wheel, folders and
programs 755, other files 644. The journal must be empty (op2hfsw.py replay) and the app must not be there yet. Afterwards
run op2applist.py, so iOS builds its app list again. Undo before the next iOS boot: op2hfsw.py undo DIR.
"""
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import op2hfsw as h

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
g = ap.add_mutually_exclusive_group(required=True)
g.add_argument('--adb')
g.add_argument('--image')
ap.add_argument('--backup')
ap.add_argument('--dry-run', action='store_true')
ap.add_argument('app')
a = ap.parse_args()
app = a.app.rstrip('/')
name = os.path.basename(app)
if not name.endswith('.app') or not os.path.isfile(app + '/Info.plist'):
    h.die('%s is not an app folder' % app)
bk = a.backup or os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'logs', 'hfsw-backup',
                              time.strftime('%Y%m%d-%H%M%S') + '-addapp')
dev = h.AdbDev(a.adb, bk, a.dry_run) if a.adb else h.ImageDev(a.image, bk, a.dry_run)
vol = h.Volume(dev)
vol.require_clean_journal()
want = {}
for d, subs, files in os.walk(app):
    subs.sort()
    to = '/Applications/' + os.path.relpath(d, os.path.dirname(app))
    vol.add(to, 0o755, 0, 0)
    for f in sorted(files):
        p = os.path.join(d, f)
        if os.path.islink(p):
            h.die('%s is a link: not supported' % p)
        data = open(p, 'rb').read()
        if not data:
            h.die('%s is empty: not tried' % p)
        macho = data[:4] in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe')
        vol.add(to + '/' + f, 0o755 if macho else 0o644, 0, 0, data)
        want[to + '/' + f] = data
dev.flush('add %s (%d files, %d KiB)' % (name, len(want), sum(map(len, want.values())) // 1024))
if not a.dry_run:
    dev.cache.clear()
    vol = h.Volume(dev)
    for p, data in want.items():
        if vol.read_file(p, 0, None) != data:
            h.die('%s reads back different' % p)
    print('op2addapp: all %d files read back the same' % len(want))
