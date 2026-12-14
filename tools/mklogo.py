#!/usr/bin/env python3
"""
mklogo.py: the boot logo, from an SVG, for both boot stages (2026-12-14).

  python3 tools/mklogo.py [SVG] [HEIGHT]      default tools/logo/hackios-logo-colour.svg, 250 px tall

The boot has two stages. With the progress bar: the kernel draws it (OP2Framebuffer.cpp, the RGB picture in
iokit/Kernel/arm/apple_logo.h, already blended over black, centred on the screen at y=960). Without the bar: iOS draws it
(backboardd's boot UI, ProgressUI.framework/apple-logo@3x~iphone.png, RGBA), centring the picture at y=905, so the
PNG gets 2 x 55 clear rows on top and the logo lands at y=960 too. Both come from one picture:
  xnu/xnu-8020.140.41/iokit/Kernel/arm/apple_logo.h   kernel stage (needs a kernel build)
  out/logo/apple-logo@3x~iphone.png                   iOS stage, for tools/op2hfsw.py (see below)
  out/logo/preview.png                                the kernel stage as the panel shows it, at half size
The SVG is drawn by Quick Look (qlmanage) twice, on black and on white: the difference gives each pixel's alpha, the
black one its colour as the black boot screen shows it. A grey-only logo is stretched so its brightest grey is white,
as Apple's logo is. Pixels that are black on black (the drop shadow, but also the eyes' dark centres) are made
transparent: the boot screen is black, so nothing changes, and the PNG is smaller. The original iOS file is 5337 bytes in 2 blocks: if the PNG fits in 8192 bytes, `op2hfsw.py rewrite`
puts it in place; otherwise the file has to be deleted and put again (`delete`, then `put ... --mode 644`).
Tool: tools/logo/hackios-logo.svg is the white original, hackios-logo-colour.svg the green and grey one.
"""
import os, re, struct, subprocess, sys, tempfile, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SVG = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'tools/logo/hackios-logo-colour.svg')
H = int(sys.argv[2]) if len(sys.argv) > 2 else 250
HDR = os.path.join(ROOT, 'xnu/xnu-8020.140.41/iokit/Kernel/arm/apple_logo.h')
OUT = os.path.join(ROOT, 'out/logo')
CENTRE_Y, BAR_Y, LIMIT = 960, 1145, 8192   # screen middle; bar 60 px below the logo
IOS_CENTRE_Y = 905                         # where iOS's boot UI centres its picture (measured 14 December)


def chunk(t, c):
    return struct.pack('>I', len(c)) + t + c + struct.pack('>I', zlib.crc32(t + c))


def png(w, h, ct, rows):
    """rows: list of bytes, one per line; the best of filters None/Sub/Up per image"""
    bpp = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ct]; best = None
    for filt in (0, 1, 2):
        raw = bytearray(); prev = bytes(len(rows[0]))
        for row in rows:
            if filt == 1: row_f = bytes((row[i] - (row[i - bpp] if i >= bpp else 0)) & 255 for i in range(len(row)))
            elif filt == 2: row_f = bytes((row[i] - prev[i]) & 255 for i in range(len(row)))
            else: row_f = row
            raw += bytes((filt,)) + row_f; prev = row
        d = zlib.compress(bytes(raw), 9); best = d if best is None or len(d) < len(best) else best
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, ct, 0, 0, 0)), best


def readpng(p):
    d = open(p, 'rb').read(); assert d[:8] == b'\x89PNG\r\n\x1a\n'; o = 8; idat = b''
    while o < len(d):
        n, t = struct.unpack('>I4s', d[o:o + 8]); c = d[o + 8:o + 8 + n]; o += 12 + n
        if t == b'IHDR':
            w, h, bd, ct, _, _, il = struct.unpack('>IIBBBBB', c)
            assert bd == 8 and ct in (2, 6) and il == 0, (bd, ct, il)
        elif t == b'IDAT':
            idat += c
    bpp = 4 if ct == 6 else 3; raw = zlib.decompress(idat); st = w * bpp; out = bytearray(); prev = bytearray(st); i = 0
    for _ in range(h):
        f = raw[i]; line = bytearray(raw[i + 1:i + 1 + st]); i += 1 + st
        for x in range(st):
            a = line[x - bpp] if x >= bpp else 0; b = prev[x]; c = prev[x - bpp] if x >= bpp else 0
            if f == 1: line[x] = (line[x] + a) & 255
            elif f == 2: line[x] = (line[x] + b) & 255
            elif f == 3: line[x] = (line[x] + ((a + b) >> 1)) & 255
            elif f == 4:
                p_ = a + b - c; pa, pb, pc = abs(p_ - a), abs(p_ - b), abs(p_ - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out += line; prev = line
    rgb = bytearray(w * h * 3)
    for k in range(w * h):
        rgb[3 * k:3 * k + 3] = out[bpp * k:bpp * k + 3]
    return w, h, rgb


def render(svg, colour):
    s = open(svg).read(); i = s.index('>', s.index('<svg')) + 1
    vb = re.search(r'viewBox="([\d.\s-]+)"', s); x, y, w, h = (vb.group(1).split() if vb else ('0', '0', '1000', '1000'))
    tmp = tempfile.mkdtemp(); p = os.path.join(tmp, 'logo.svg')
    open(p, 'w').write(s[:i] + '<rect x="%s" y="%s" width="%s" height="%s" fill="%s"/>' % (x, y, w, h, colour) + s[i:])
    subprocess.run(['qlmanage', '-t', '-s', '1000', '-o', tmp, p], check=True, capture_output=True)
    return readpng(p + '.png')


w, h, B = render(SVG, 'black')     # colour as it shows on black (premultiplied)
w2, h2, Wt = render(SVG, 'white')
assert (w, h) == (w2, h2)
A = bytearray(w * h)               # alpha: on white minus on black = (1 - a) * 255
for k in range(w * h):
    A[k] = max(0, min(255, 255 - round(sum(Wt[3 * k + c] - B[3 * k + c] for c in range(3)) / 3)))
for k in range(w * h):             # the drop shadow is black: invisible on the black boot screen, so transparent
    if B[3 * k] + B[3 * k + 1] + B[3 * k + 2] <= 9:
        A[k] = 0
lit = [k for k in range(w * h) if A[k] > 8]
x0, x1 = min(k % w for k in lit), max(k % w for k in lit) + 1
y0, y1 = min(k // w for k in lit), max(k // w for k in lit) + 1
s = (y1 - y0) / H; W = round((x1 - x0) / s)
RGB = bytearray(W * H * 3); AL = bytearray(W * H)   # over black (premultiplied) and alpha, box-filtered
for oy in range(H):
    for ox in range(W):
        sx, sy = x0 + ox * s, y0 + oy * s; acc = [0, 0, 0, 0]; n = 0
        for yy in range(int(sy), int(sy + s + 0.999)):
            for xx in range(int(sx), int(sx + s + 0.999)):
                if 0 <= xx < w and 0 <= yy < h:
                    k = yy * w + xx; n += 1
                    acc[0] += B[3 * k]; acc[1] += B[3 * k + 1]; acc[2] += B[3 * k + 2]; acc[3] += A[k]
        o = oy * W + ox; n = max(n, 1)
        RGB[3 * o:3 * o + 3] = bytes(round(v / n) for v in acc[:3]); AL[o] = round(acc[3] / n)
grey = all(abs(RGB[3 * o] - RGB[3 * o + 1]) < 3 and abs(RGB[3 * o + 1] - RGB[3 * o + 2]) < 3 for o in range(W * H))
if grey:
    top = max(RGB) or 255
    RGB = bytearray(min(255, round(v * 255 / top)) for v in RGB)
print('logo %dx%d from %s (picture %d,%d..%d,%d of %dx%d)%s' % (W, H, os.path.relpath(SVG, ROOT), x0, y0, x1, y1, w, h,
      ', grey: stretched to white' if grey else ', colour'))

with open(HDR, 'w') as f:
    f.write('/* Boot logo (%dx%d, RGB already blended over black): made by tools/mklogo.py from %s */\n'
            % (W, H, os.path.relpath(SVG, ROOT)))
    f.write('#ifndef OP2_APPLE_LOGO_H\n#define OP2_APPLE_LOGO_H\n\n')
    f.write('#define APPLE_LOGO_WIDTH   %d\n#define APPLE_LOGO_HEIGHT  %d\n\n' % (W, H))
    f.write('static const uint8_t apple_logo_rgb[%d] = {\n' % (W * H * 3))
    for y in range(H):
        f.write('    ' + ', '.join(str(v) for v in RGB[y * W * 3:(y + 1) * W * 3]) + ',\n')
    f.write('};\n\n#endif\n')
print('wrote', os.path.relpath(HDR, ROOT))

# iOS stage: RGBA, colour un-premultiplied; fully transparent pixels white, which compresses best
os.makedirs(OUT, exist_ok=True)
PAD = 2 * (CENTRE_Y - IOS_CENTRE_Y)           # clear rows on top of the iOS picture
def rgba_rows(q):
    rows = [b'\xff\xff\xff\x00' * W] * PAD
    for y in range(H):
        r = bytearray()
        for x in range(W):
            o = y * W + x; a = AL[o]
            if a == 0:
                r += b'\xff\xff\xff\x00'; continue
            c = [min(255, round(RGB[3 * o + i] * 255 / a)) for i in range(3)]
            if q > 1:
                c = [min(255, round(v / q) * q) for v in c]; a = a if a == 255 else min(255, round(a / q) * q)
            r += bytes(c + [a])
        rows.append(bytes(r))
    return rows
def palette_png(rows):
    """up to 256 RGBA colours: the 255 most used after rounding to 5 bits (each the mean of its pixels), plus clear;
    every pixel takes the nearest. A logo has few hues, so this looks the same on black and is a quarter the size."""
    from collections import defaultdict
    P = [tuple(r[4 * x:4 * x + 4]) for r in rows for x in range(W)]
    groups = defaultdict(list)
    for p in P:
        if p[3]: groups[(p[0] >> 3, p[1] >> 3, p[2] >> 3, p[3] >> 3)].append(p)
    top = sorted(groups.values(), key=len, reverse=True)[:255]
    pal = [(255, 255, 255, 0)] + [tuple(round(sum(c[i] for c in v) / len(v)) for i in range(4)) for v in top]
    near = {}
    def index(p):
        if p[3] == 0: return 0
        if p not in near:
            near[p] = min(range(1, len(pal)), key=lambda j: sum((p[i] - pal[j][i]) ** 2 * (2 if i == 3 else 1) for i in range(4)))
        return near[p]
    idx = [bytes(index(P[y * W + x]) for x in range(W)) for y in range(len(rows))]
    head, idat = png(W, len(rows), 3, idx)
    return (head + chunk(b'PLTE', b''.join(bytes(p[:3]) for p in pal)) + chunk(b'tRNS', bytes(p[3] for p in pal)) +
            chunk(b'IDAT', idat) + chunk(b'IEND', b'')), len(pal)
head, idat = png(W, H + PAD, 6, rgba_rows(1)); data = head + chunk(b'IDAT', idat) + chunk(b'IEND', b''); kind = 'RGBA'
if len(data) > LIMIT:
    data, n = palette_png(rgba_rows(1)); kind = '%d-colour palette' % n
p = os.path.join(OUT, 'apple-logo@3x~iphone.png'); open(p, 'wb').write(data)
print('wrote %s: %d bytes, %s: %s' % (os.path.relpath(p, ROOT), len(data), kind,
      'fits the original 8 KB: op2hfsw.py rewrite' if len(data) <= LIMIT else 'too big for 8 KB: op2hfsw.py delete + put'))

SW, SH = 1080, 1920; S = bytearray(SW * SH * 3); lx0 = SW // 2 - W // 2; ly0 = CENTRE_Y - H // 2
for y in range(H):
    o = ((ly0 + y) * SW + lx0) * 3; S[o:o + W * 3] = RGB[y * W * 3:(y + 1) * W * 3]
for y in range(BAR_Y, BAR_Y + 12):
    o = (y * SW + 320) * 3; S[o:o + 440 * 3] = bytes([60]) * (440 * 3)
rows = []
for y in range(SH // 2):
    r = bytearray()
    for x in range(SW // 2):
        for c in range(3):
            r.append((S[(2 * y * SW + 2 * x) * 3 + c] + S[(2 * y * SW + 2 * x + 1) * 3 + c] +
                      S[((2 * y + 1) * SW + 2 * x) * 3 + c] + S[((2 * y + 1) * SW + 2 * x + 1) * 3 + c]) // 4)
    rows.append(bytes(r))
raw = b''.join(b'\0' + r for r in rows)
p = os.path.join(OUT, 'preview.png')
open(p, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', SW // 2, SH // 2, 8, 2, 0, 0, 0)) +
                    chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))
print('wrote', os.path.relpath(p, ROOT))
