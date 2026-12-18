"""xref15.py CACHE IMGBASE METHODS sel NAME...    methods of an image that use a selector (direct adrp+add or through a selref)
   xref15.py CACHE IMGBASE METHODS f64 VALUE...   methods that load a double (mov #imm or an 8-byte literal)
   METHODS = the output of `objc15.py CACHE methods IMGBASE`. Run from the repository root."""
import sys, struct, bisect, array, collections
sys.path[:0] = ['tools/dsc15', 'tools']
import dsc15
c = dsc15.Cache(sys.argv[1]); base = int(sys.argv[2], 16)
M = [(int(l.split(' ', 1)[0], 16), l.split(' ', 1)[1].strip()) for l in open(sys.argv[3])]
A = [m[0] for m in M]
S = c.sections(base); ta, tn = next(v for k, v in S.items() if k.endswith('__TEXT,__text'))
code = array.array('I', c.rd(ta, tn)); adrp = collections.defaultdict(list)
for i, w in enumerate(code):
    if w & 0x9f000000 == 0x90000000:
        m = ((w >> 5 & 0x7ffff) << 2) | (w >> 29 & 3)
        if m & 0x100000: m -= 0x200000
        adrp[((ta + 4 * i) & ~0xfff) + (m << 12)].append(i)
def users(target, load):
    """addresses of add/ldr instructions (within 12 of their adrp) that form target"""
    out = []
    off = target & 0xfff
    for i in adrp.get(target & ~0xfff, ()):
        r = code[i] & 31
        for j in range(i + 1, min(i + 400, len(code))):
            w = int(code[j])
            if (w >> 5) & 31 == r:
                if (w & 0xffc00000) == 0x91000000 and (w >> 10) & 0xfff == off: out.append(ta + 4 * j)
                if load and (w & 0xffc00000) in (0xf9400000, 0xfd400000) and ((w >> 10) & 0xfff) * 8 == off: out.append(ta + 4 * j)
            if (w & 0x9f00001f) == (0x90000000 | r) or w == 0xd65f03c0: break
    return out
def name(a):
    i = bisect.bisect_right(A, a) - 1
    return '%x %s +0x%x' % (a, M[i][1], a - M[i][0]) if i >= 0 else hex(a)
kind = sys.argv[4]
for v in sys.argv[5:]:
    print('==', v); hits = set()
    if kind == 'sel':
        pat = b'\0' + v.encode() + b'\0'; t = []
        for a, sz, fo, f in c.maps:
            if not (a <= 0x19a3f2281 < a + sz): continue
            f.seek(fo); d = f.read(sz); i = d.find(pat)
            while i >= 0: t.append(a + i + 1); i = d.find(pat, i + 1)
        for x in t:
            hits |= set(users(x, False))
            for k, (a, n) in S.items():
                if 'selrefs' in k:
                    d = c.rd(a, n)
                    for o in range(0, n, 8):
                        p = struct.unpack_from('<Q', d, o)[0] & 0xffffffffff
                        if p and p < 0x180000000: p += 0x180000000
                        if p == x: hits |= set(users(a + o, True))
    else:
        q = struct.unpack('<Q', struct.pack('<d', float(v)))[0]
        if q & 0xffffffffffff == 0:
            hits |= {ta + 4 * i for i, w in enumerate(code) if w & ~0x1f == 0xd2e00000 | (q >> 48) << 5}
        for k, (a, n) in S.items():
            if '__TEXT' in k and ('const' in k or 'literal' in k):
                d = c.rd(a, n); i = d.find(struct.pack('<Q', q))
                while i >= 0:
                    if i % 8 == 0: hits |= set(users(a + i, True))
                    i = d.find(struct.pack('<Q', q), i + 1)
    for h in sorted(hits): print(name(h))
