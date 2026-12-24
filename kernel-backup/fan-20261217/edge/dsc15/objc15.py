"""objc15.py CACHE methods IMGBASE...          list IMP +/-[Class sel]
   objc15.py CACHE dis IMGBASE PATTERN [MAX]   disassemble the methods whose name matches, with names filled in"""
import sys,re,struct,subprocess,bisect
sys.path[:0]=['tools/dsc15','tools']   # run from the repository root
import dsc15,disas_cache
c=dsc15.Cache(sys.argv[1])
def P(v):
    v&=0xffffffffff
    if v and v<0x180000000: v+=0x180000000
    return v
def q(a):
    b=c.rd(a,8); return struct.unpack('<Q',b)[0] if b and len(b)==8 else 0
def cs(a):
    b=c.rd(a,300)
    if not b: return '?'
    return b.split(b'\0')[0].decode('utf8','replace')
BASE=0x19a3f2281
def selbase():
    global BASE
    if BASE: return BASE
    for a,sz,fo,f in c.maps:            # the marker string at the start of the selector names
        f.seek(fo); d=f.read(sz); i=d.find('\U0001F92F'.encode()+b'\0')
        if i>=0: BASE=a+i; return BASE
    raise SystemExit('no selector base')
def mlist(ml,cls,sg,out):
    h=c.rd(ml,8)
    if not h: return
    fl,n=struct.unpack('<II',h); sz=fl&0xfffc
    if n>5000: return
    for i in range(n):
        e=ml+8+i*sz
        if fl&0x80000000:
            a,t,m=struct.unpack('<iii',c.rd(e,12))
            s=selbase()+a if fl&0x40000000 else P(q(e+a)); imp=e+8+m
        else: s,t,imp=[P(x) for x in struct.unpack('<QQQ',c.rd(e,24))]
        out.append((imp,'%s[%s %s]'%(sg,cls,cs(s))))
def ro(cl): return P(q(cl+32))&~7
def cname(cl):
    return cs(P(q(ro(cl)+24)))
def methods(base):
    out=[]; S=c.sections(base)
    for k,(a,n) in S.items():
        if k.endswith('__objc_classlist'):
            for i in range(0,n,8):
                cl=P(q(a+i)); nm=cname(cl); mlist(P(q(ro(cl)+32)),nm,'-',out) if q(ro(cl)+32) else 0
                me=P(q(cl))
                if me and q(ro(me)+32): mlist(P(q(ro(me)+32)),nm,'+',out)
        if k.endswith('__objc_catlist'):
            for i in range(0,n,8):
                ca=P(q(a+i)); nm=cs(P(q(ca)))
                for o,sg in((16,'-'),(24,'+')):
                    if q(ca+o): mlist(P(q(ca+o)),'('+nm+')',sg,out)
    return sorted(set(out))
if sys.argv[2]=='methods':
    for b in sys.argv[3:]:
        for a,n in methods(int(b,16)): print('%x %s'%(a,n))
    sys.exit()
base=int(sys.argv[3],16); pat=re.compile(sys.argv[4]); mx=int(sys.argv[5]) if len(sys.argv)>5 else 2400
M=methods(base); A=[m[0] for m in M]; D=dict(M)
def what(v):
    if v in D: return D[v]
    S=what.S
    for k,(a,n) in S.items():
        if a<=v<a+n:
            if 'selrefs' in k: return 'sel '+cs(P(q(v)))
            if 'cfstring' in k: return '@"%s"'%cs(P(q(v+16)))
            if 'classrefs' in k or 'superrefs' in k:
                try: return 'class '+cname(P(q(v)))
                except Exception: return k
            if 'cstring' in k or 'methname' in k: return '"%s"'%cs(v)
            if 'ivar' in k:
                return 'ivar +%d'%struct.unpack('<i',c.rd(v,4))[0]
            if 'const' in k and 'text' in k.lower(): return 'const f64 %g'%struct.unpack('<d',c.rd(v,8))
            return k
    b=c.rd(v,48)               # selectors the cache builder uniqued: their strings are in another image
    m=re.match(rb'[A-Za-z_.$][A-Za-z0-9_:.$]{2,47}',b or b'')
    if m and (b[m.end():m.end()+1] in (b'\0',b'')): return 'sel '+cs(v)
    return ''
what.S=c.sections(base)
def dis(a,b):
    import tempfile,os
    p=tempfile.mktemp('.o'); open(p,'wb').write(disas_cache.make_macho(c.rd(a,b-a),a))
    o=subprocess.run(['objdump','-d','--no-show-raw-insn',p],capture_output=True,text=True).stdout; os.unlink(p); pg={}
    for l in o.splitlines():
        m=re.match(r'\s*([0-9a-f]+):\s+(\S+)\s*(.*)',l)
        if not m: continue
        ad,op,ar=m.groups(); ar=ar.split(' <')[0]; n=''
        m=re.match(r'(x\d+), 0x([0-9a-f]+)',ar) or re.match(r'(x\d+), (?:\d+ ; )?0x([0-9a-f]+)',ar)
        if op=='adrp' and m: pg[m.group(1)]=int(m.group(2),16); continue
        if op=='add':
            m=re.match(r'(x\d+), (x\d+), #(\w+)$',ar)
            if m and m.group(2) in pg: n=what(pg[m.group(2)]+int(m.group(3),0))
        if op.startswith('ldr'):
            m=re.match(r'(\w+), \[(x\d+)(?:, #(\w+))?\]$',ar)
            if m and m.group(2) in pg: n=what(pg[m.group(2)]+int(m.group(3) or '0',0))
        if op in('b','bl'):
            m=re.search(r'0x([0-9a-f]+)',ar)
            if m: n=what(int(m.group(1),16))
        print('%s  %-6s %-34s %s'%(ad,op,ar,'; '+n if n else ''))
for i,(a,n) in enumerate(M):
    if pat.search(n):
        e=next((x for x in A[i+1:] if x>a),a+mx); print('\n==',n); dis(a,min(e,a+mx))
