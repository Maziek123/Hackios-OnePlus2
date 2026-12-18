# images.py CACHE NAME... : start, end and path of the images whose path contains one of NAME (run from the repository root)
import sys, struct
h = open(sys.argv[1], 'rb'); d = h.read(0x400)
io, ic = struct.unpack_from('<II', d, 0x1c0)
if not io:
    io, ic = struct.unpack_from('<II', d, 0x18)
h.seek(io); t = h.read(ic * 32); out = []
for i in range(ic):
    a, _, _, p, _ = struct.unpack_from('<QQQII', t, i * 32)
    h.seek(p); out.append((a, h.read(200).split(b'\0')[0].decode()))
out.sort()
for i, (a, n) in enumerate(out):
    if any(x in n for x in sys.argv[2:]):
        print(hex(a), hex(out[i + 1][0]) if i + 1 < len(out) else '-', n)
