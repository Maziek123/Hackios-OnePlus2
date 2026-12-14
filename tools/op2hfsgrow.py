#!/usr/bin/env python3
"""
op2hfsgrow.py: make the iOS 15 HFSX volume fill more of the phone's userdata partition (2026-12-13).

The volume was written as a 12 GB image into a 56 GB partition. This grows it in place, as xnu's hfs_extendfs() does
(bsd/op2_hfs/core/hfs_resize.c); no file is moved:
  1. the allocation bitmap gets more blocks, taken from the start of the new space
  2. a new alternate volume header goes to the new end (its block marked used)
  3. the volume header gets the new size, free count and bitmap extent   <- the switch, one 4 KiB write
  4. the old alternate header's block becomes free
Steps 1 and 2 only touch space outside the old volume, so until step 3 the old volume is complete and valid; if it
stops between 3 and 4, one block stays marked used, nothing else.

    python3 tools/op2hfsgrow.py (--image FILE | --adb SERIAL) [--size-mb N] [--dry-run]

Without --size-mb: the whole partition less 64 MB. The journal must be empty (op2hfsw.py replay). Every block written is
saved first; "op2hfsw.py undo DIR" puts them back, but ONLY before iOS has written to the grown volume.
"""
import argparse
import os
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import op2hfsw as h

BS = h.BS
RESERVE = 64 << 20


def device_size(a):
    if a.image:
        return os.path.getsize(a.image)
    r = subprocess.run(['adb', '-s', a.adb, 'shell', 'blockdev --getsize64 %s' % h.AdbDev.DEVPATH],
                       capture_output=True, text=True)
    return int(r.stdout.strip())


def used_bits(data):
    return bin(int.from_bytes(data, 'big')).count('1')


def check(dev, label):
    """the volume's own numbers agree: bitmap size, bits past the end, free count, both headers"""
    vol = h.Volume(dev)
    vh = vol.vh
    total, free = vh.total_blocks, vh.u32(0x30)
    ls, tb, ext = vh.fork(0x70)
    if ls * 8 < total or tb * BS < ls or sum(n for _, n in ext) != tb:
        h.die('%s: the bitmap file does not cover the volume (%d bytes, %d blocks, %r)' % (label, ls, tb, ext))
    bits = b''.join(dev.read(s * BS, n * BS) for s, n in ext)
    used = used_bits(bits[:total // 8])
    for b in range(total - total % 8, total):
        used += (bits[b // 8] >> (7 - b % 8)) & 1
    stray = used_bits(bits) - used
    if total - used != free:
        h.die('%s: header says %d blocks free, the bitmap %d' % (label, free, total - used))
    if not (bits[(total - 1) // 8] >> (7 - (total - 1) % 8)) & 1 or not bits[0] & 0x80:
        h.die('%s: a volume header block is not marked used' % label)
    alt = dev.read(vol.alt_off, 512)
    for off, n, what in ((0x28, 12, 'sizes'), (0x70, 80, 'bitmap fork')):
        if alt[off:off + n] != bytes(vh.raw[off:off + n]) and what != 'sizes':
            h.die('%s: the two volume headers differ (%s)' % (label, what))
    print('%s: %d blocks (%.1f GB), %d free (%.1f GB), bitmap %d blocks in %d extent(s), stray bits %d: consistent'
          % (label, total, total * BS / 1e9, free, free * BS / 1e9, tb, len(ext), stray))
    return vol, ext, stray


def grow(a):
    size = device_size(a)
    backup = a.backup or os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'logs', 'hfsw-backup',
                                      time.strftime('%Y%m%d-%H%M%S') + '-grow')
    dev = h.ImageDev(a.image, backup, a.dry_run) if a.image else h.AdbDev(a.adb, backup, a.dry_run)
    vol, ext, stray = check(dev, 'before')
    vol.require_clean_journal()
    vh = vol.vh
    old = vh.total_blocks
    new = (a.size_mb << 20) // BS if a.size_mb else (size - RESERVE) // BS
    if new * BS > size:
        h.die('%d MB do not fit: the partition has %d MB' % (new * BS >> 20, size >> 20))
    if new <= old + 1024:
        h.die('nothing to grow: %d blocks now, %d wanted' % (old, new))
    if stray:
        h.die('%d bitmap bits are set past the end of the volume: not expected, stopping' % stray)

    # 1. the bitmap: its new blocks are the first blocks after the old volume
    ls, tb, _ = vh.fork(0x70)
    need = ((new + 7) // 8 + BS - 1) // BS
    more = max(0, need - tb)
    if more:
        if ext[-1][0] + ext[-1][1] == old:
            ext[-1] = (ext[-1][0], ext[-1][1] + more)
        else:
            ext.append((old, more))
        if len(ext) > 8:
            h.die('the bitmap would need more than 8 extents')
    if old + more >= new - 1:
        h.die('too small a step')
    have = min(tb * BS * 8, new)          # bits the present bitmap can hold
    bits = bytearray(more * BS)

    def mark(b):                          # a block of the new space, in the new part of the bitmap
        if b < tb * BS * 8:
            h.die('block %d lies in the present bitmap: not supported' % b)
        bits[b // 8 - tb * BS] |= 0x80 >> (b % 8)
    if tb * BS * 8 != old or not more:
        h.die('the present bitmap does not end with the volume (%d bits, %d blocks, %d more): not supported'
              % (tb * BS * 8, old, more))
    for b in range(old, old + more):
        mark(b)
    mark(new - 1)                         # 2. the new alternate header's block
    dev.write(old * BS, bytes(bits), 0)

    # 3. the header
    vh.u32(0x2c, new)
    vh.u32(0x30, vh.u32(0x30) + (new - old) - more)     # + new space - bitmap blocks - new header + old header
    vh.u32(0x14, h.hfs_now())
    vh.u32(0x44, vh.u32(0x44) + 1)
    struct.pack_into('>Q', vh.raw, 0x70, (tb + more) * BS)
    vh.u32(0x70 + 12, tb + more)
    for i in range(8):
        struct.pack_into('>II', vh.raw, 0x70 + 16 + 8 * i, *(ext[i] if i < len(ext) else (0, 0)))
    dev.write(new * BS - BS, bytes(BS - 1024) + bytes(vh.raw) + bytes(512), 0)
    dev.write(1024, bytes(vh.raw), 1)

    # 4. the old alternate header's block
    h.Bitmap(dev, vh).free(old - 1, 1)
    for b, ph in list(dev.order.items()):
        if ph == 1 and b != 0:
            dev.order[b] = 2
    print('growing %d -> %d blocks (%.1f -> %.1f GB), %d bitmap blocks at %d, new end header at block %d'
          % (old, new, old * BS / 1e9, new * BS / 1e9, more, old, new - 1))
    check(dev, 'planned')                 # reads through the staged blocks
    dev.flush('grow')
    if not a.dry_run:
        dev.cache.clear()
        check(dev, 'after')
        print('undo (only before the next iOS boot): python3 tools/op2hfsw.py ... undo %s' % os.path.relpath(backup))


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument('--image')
    g.add_argument('--adb')
    ap.add_argument('--size-mb', type=int)
    ap.add_argument('--backup')
    ap.add_argument('--dry-run', action='store_true')
    grow(ap.parse_args())
