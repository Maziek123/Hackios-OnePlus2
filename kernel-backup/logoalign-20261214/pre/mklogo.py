#!/usr/bin/env python3
"""
mklogo.py: the boot logo, from an SVG, for both boot stages (2026-12-14).

  python3 tools/mklogo.py [SVG] [HEIGHT]      default tools/logo/hackios-logo.svg, 250 px tall

The boot has two stages. With the progress bar: the kernel draws it (OP2Framebuffer.cpp, the 8-bit grey picture in
iokit/Kernel/arm/apple_logo.h, white on black, centred at y=850). Without the bar: iOS draws it (backboardd's boot UI,
ProgressUI.framework/apple-logo@3x~iphone.png, white with alpha). Both are made here from one picture, so they match:
  xnu/xnu-8020.140.41/iokit/Kernel/arm/apple_logo.h   kernel stage (needs a kernel build)
  out/logo/apple-logo@3x~iphone.png                   iOS stage: a palette PNG that fits the original's 8 KB, for
                                                      op2hfsw.py rewrite (the original is 5337 bytes in 2 blocks)
  out/logo/preview.png                                the kernel stage as the panel shows it, at half size
The SVG is drawn by Quick Look (qlmanage) on a black square, so shadows vanish as on the phone. Grey 229 (#E5E5E5,
the logo's face) is stretched to 255, as Apple's logo is white.
"""
import os, re, struct, subprocess, sys, tempfile, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SVG = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'tools/logo/hackios-logo.svg')
H = int(sys.argv[2]) if len(sys.argv) > 2 else 250
HDR = os.path.join(ROOT, 'xnu/xnu-8020.140.41/iokit/Kernel/arm/apple_logo.h')
OUT = os.path.join(ROOT, 'out/logo')
LIMIT = 8192

def chunk(t, c):
    return struct.pack('>I', len(c)) + t + c + struct.pack('>I', zlib.crc32(t + c))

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
    return w, h, bpp, out

def render(svg):
    s = open(svg).read(); i = s.index('>', s.index('<svg')) + 1
    vb = re.search(r'viewBox="([\d.\s-]+)"', s); x, y, w, h = (vb.group(1).split() if vb else ('0', '0', '1000', '1000'))
    tmp = tempfile.mkdtemp(); p = os.path.join(tmp, 'logo.svg')
    open(p, 'w').write(s[:i] + '<rect x="%s" y="%s" width="%s" height="%s" fill="black"/>' % (x, y, w, h) + s[i:])
    subprocess.run(['qlmanage', '-t', '-s', '1000', '-o', tmp, p], check=True, capture_output=True)
    return readpng(p + '.png')

w, h, bpp, px = render(SVG)
L = [round(0.299 * px[bpp * i] + 0.587 * px[bpp * i + 1] + 0.114 * px[bpp * i + 2]) for i in range(w * h)]
lit = [i for i in range(w * h) if L[i] > 6]
x0, x1 = min(i % w for i in lit), max(i % w for i in lit) + 1
y0, y1 = min(i // w for i in lit), max(i // w for i in lit) + 1
s = (y1 - y0) / H; W = round((x1 - x0) / s); M = [0] * (W * H)
for oy in range(H):
    for ox in range(W):
        sx, sy = x0 + ox * s, y0 + oy * s; acc = n = 0
        for yy in range(int(sy), int(sy + s + 0.999)):
            for xx in range(int(sx), int(sx + s + 0.999)):
                if 0 <= xx < w and 0 <= yy < h: acc += L[yy * w + xx]; n += 1
        M[oy * W + ox] = min(255, round(acc / max(n, 1) * 255 / 229))
print('logo %dx%d from %s (picture %d,%d..%d,%d of %dx%d)' % (W, H, os.path.relpath(SVG, ROOT), x0, y0, x1, y1, w, h))

with open(HDR, 'w') as f:
    f.write('/* Boot logo (%dx%d, 8-bit grey drawn white on black): made by tools/mklogo.py from %s */\n'
            % (W, H, os.path.relpath(SVG, ROOT)))
    f.write('#ifndef OP2_APPLE_LOGO_H\n#define OP2_APPLE_LOGO_H\n\n')
    f.write('#define APPLE_LOGO_WIDTH   %d\n#define APPLE_LOGO_HEIGHT  %d\n\n' % (W, H))
    f.write('static const uint8_t apple_logo_alpha[%d] = {\n' % (W * H))
    for y in range(H):
        f.write('    ' + ', '.join(str(v) for v in M[y * W:(y + 1) * W]) + ',\n')
    f.write('};\n\n#endif\n')
print('wrote', os.path.relpath(HDR, ROOT))

os.makedirs(OUT, exist_ok=True)
def palette_png(levels):
    q = 256 // levels; A = [v if v in (0, 255) else min(255, round(v / q) * q) for v in M]; best = None
    for filt in (0, 1, 2):
        raw = b''; prev = bytes(W)
        for y in range(H):
            row = bytes(A[y * W:(y + 1) * W])
            if filt == 1: row_f = bytes((row[i] - (row[i - 1] if i else 0)) & 255 for i in range(W))
            elif filt == 2: row_f = bytes((row[i] - prev[i]) & 255 for i in range(W))
            else: row_f = row
            raw += bytes((filt,)) + row_f; prev = row
        d = zlib.compress(raw, 9); best = d if best is None or len(d) < len(best) else best
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', W, H, 8, 3, 0, 0, 0)) +
            chunk(b'PLTE', bytes([255] * 768)) + chunk(b'tRNS', bytes(range(256))) + chunk(b'IDAT', best) + chunk(b'IEND', b''))
for levels in (256, 128, 64):
    png = palette_png(levels)
    if len(png) <= LIMIT: break
p = os.path.join(OUT, 'apple-logo@3x~iphone.png'); open(p, 'wb').write(png)
print('wrote %s: %d bytes, %d grey levels%s' % (os.path.relpath(p, ROOT), len(png), levels,
      '' if len(png) <= LIMIT else ' -- TOO BIG for the original file\'s 8 KB'))

SW, SH = 1080, 1920; S = bytearray(SW * SH); lx0 = SW // 2 - W // 2; ly0 = 850 - H // 2
for y in range(H):
    S[(ly0 + y) * SW + lx0:(ly0 + y) * SW + lx0 + W] = bytes(M[y * W:(y + 1) * W])
for y in range(1030, 1042):
    S[y * SW + 320:y * SW + 760] = bytes([60]) * 440
raw = b''.join(b'\0' + bytes((S[2 * y * SW + 2 * x] + S[2 * y * SW + 2 * x + 1] + S[(2 * y + 1) * SW + 2 * x] +
                              S[(2 * y + 1) * SW + 2 * x + 1]) // 4 for x in range(SW // 2)) for y in range(SH // 2))
p = os.path.join(OUT, 'preview.png')
open(p, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', SW // 2, SH // 2, 8, 0, 0, 0, 0)) +
                    chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))
print('wrote', os.path.relpath(p, ROOT))
