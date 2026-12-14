#!/usr/bin/env python3
"""Make SpringBoard's wallpaper colour file (WallpaperColorBoxesCache/*.colorboxes) on the Mac.

On this phone iOS computes these values as magenta (cause open, docs/ARCTURUS-PORT.md), which colours the dock and the
text. The sums are those of +[SBFColorBoxes colorBoxesForImage:] (iOS 15.6, SpringBoardFoundation 0x1a3696880): the
picture at 1/12 of its pixels, boxes of 4x4: mean red, green, blue and the luminance of their standard deviations.

  sips -s format bmp WALLPAPER.heic --out pic.bmp
  colorboxes.py pic.bmp OLD.colorboxes NEW.colorboxes      (OLD: the phone's file, for its layout)
"""
import plistlib
import struct
import sys

SIDE, SHRINK, BOX = 2304, 12, 4
LUMA = (0.2126, 0.7152, 0.0722)


def picture(path):
    """the middle SIDE x SIDE of a BMP at 1/SHRINK, rows of (r, g, b)"""
    d = open(path, 'rb').read()
    off, = struct.unpack_from('<I', d, 10)
    w, h, _, bits = struct.unpack_from('<iiHH', d, 18)
    bpp, stride = bits // 8, (w * bits // 8 + 3) & ~3
    x0, y0, n, area = (w - SIDE) // 2, (abs(h) - SIDE) // 2, SIDE // SHRINK, SHRINK * SHRINK
    rows = []
    for y in range(n):
        acc = [[0] * n for _ in range(3)]
        for yy in range(y0 + y * SHRINK, y0 + (y + 1) * SHRINK):
            o = off + (yy if h < 0 else abs(h) - 1 - yy) * stride + x0 * bpp
            line = d[o:o + SIDE * bpp]
            for c in range(3):
                plane = line[2 - c::bpp]
                for x in range(n):
                    acc[c][x] += sum(plane[x * SHRINK:(x + 1) * SHRINK])
        rows.append([tuple((acc[c][x] + area // 2) // area for c in range(3)) for x in range(n)])
    return rows


def contrast(px):
    out = 0.0
    for c in range(3):
        m = sum(p[c] for p in px) / len(px)
        out += LUMA[c] * max(0.0, sum(p[c] ** 2 for p in px) / len(px) - m * m) ** 0.5
    return min(255, int(out + 0.5))


def main():
    rows = picture(sys.argv[1])
    plist = plistlib.loads(open(sys.argv[2], 'rb').read())
    n = len(rows) // BOX
    boxes = bytearray()
    for r in range(n):
        for c in range(n):
            px = [rows[r * BOX + j][c * BOX + i] for j in range(BOX) for i in range(BOX)]
            boxes += bytes(min(255, int(sum(p[k] for p in px) / len(px) + 0.5)) for k in range(3)) + bytes([contrast(px)])
    obj = next(o for o in plist['$objects'] if isinstance(o, dict) and 'colorBoxesRowMajor' in o)
    if (obj['rowCount'], obj['columnCount'], len(obj['colorBoxesRowMajor'])) != (n, n, len(boxes)):
        sys.exit('layout differs')
    whole = [p for row in rows for p in row]
    obj['colorBoxesRowMajor'], obj['totalContrast8'] = bytes(boxes), contrast(whole)
    with open(sys.argv[3], 'wb') as f:
        f.write(plistlib.dumps(plist, fmt=plistlib.FMT_BINARY, sort_keys=False))
    print(sys.argv[3], 'mean', [round(sum(p[k] for p in whole) / len(whole)) for k in range(3)], 'contrast', obj['totalContrast8'])


main()
