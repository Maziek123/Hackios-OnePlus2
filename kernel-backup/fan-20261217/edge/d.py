import sys,re,struct,subprocess,os,tempfile
sys.path[:0]=['tools/dsc15','tools']
argv=sys.argv; sys.argv=['x','out/ios15-cache/dyld_shared_cache_arm64','methods']
import builtins
import dsc15,disas_cache
c=dsc15.Cache(sys.argv[1])
src=open('tools/dsc15/objc15.py').read().split("if sys.argv[2]=='methods'")[0]
exec(src)
IMG=int(os.environ.get('IMG','18269a000'),16)
S=c.sections(IMG)
def what(v):
    for k,(a,n) in S.items():
        if a<=v<a+n:
            if 'selrefs' in k: return 'sel '+cs(P(q(v)))
            if 'cfstring' in k: return '@"%s"'%cs(P(q(v+16)))
            if 'classrefs' in k or 'superrefs' in k:
                try: return 'class '+cname(P(q(v)))
                except Exception: return k
            if 'cstring' in k or 'methname' in k: return '"%s"'%cs(v)
            if 'ivar' in k: return 'ivar +%d'%struct.unpack('<i',c.rd(v,4))[0]
            if 'const' in k and 'TEXT,' in k: return 'f64 %g'%struct.unpack('<d',c.rd(v,8))
            return ''
    b=c.rd(v,48); m=re.match(rb'[A-Za-z_.$][A-Za-z0-9_:.$]{2,47}',b or b'')
    return 'sel '+cs(v) if m else ''
M=[l.split(' ',1) for l in open('out/re/uikit-methods.txt')] if IMG==0x18269a000 else []
MD={int(a,16):n.strip() for a,n in M}
def dis(a,b):
    p=tempfile.mktemp('.o'); open(p,'wb').write(disas_cache.make_macho(c.rd(a,b-a),a))
    o=subprocess.run(['objdump','-d','--no-show-raw-insn',p],capture_output=True,text=True).stdout; os.unlink(p); pg={}
    for l in o.splitlines():
        m=re.match(r'\s*([0-9a-f]+):\s+(\S+)\s*(.*)',l)
        if not m: continue
        ad,op,ar=m.groups(); ar=re.sub(r'\s*(<|;).*','',ar); n=''
        m=re.match(r'(x\d+), 0x([0-9a-f]+)',ar)
        if op=='adrp' and m: pg[m.group(1)]=int(m.group(2),16); continue
        if op=='add':
            m=re.match(r'(x\d+), (x\d+), #(\w+)$',ar)
            if m and m.group(2) in pg: n=what(pg[m.group(2)]+int(m.group(3),0))
        if op.startswith('ldr'):
            m=re.match(r'(\w+), \[(x\d+)(?:, #(\w+))?\]$',ar)
            if m and m.group(2) in pg: n=what(pg[m.group(2)]+int(m.group(3) or '0',0))
        if op in('stp','ldp') and re.search(r'\[(sp|x29)',ar) and not '-v' in argv: continue
        if op=='bl' and re.search('0x(1800c1510|1800c151c|1808f8d0c)',ar): continue
        if ar.replace(' ','')=='x29,x29': continue
        if op in('b','bl'):
            m=re.search(r'0x([0-9a-f]+)',ar); 
            if m: n=MD.get(int(m.group(1),16),'')
            if '1800c14ec' in ar: ar='MSGSEND'
        print(ad[-5:],op,ar,'; '+n if n else '')
for r in argv[1:]:
    if r=='-v': continue
    a,b=r.split(','); a=int(a,16); b=a+int(b,0); print('==%x %s'%(a,MD.get(a,''))); dis(a,b)
