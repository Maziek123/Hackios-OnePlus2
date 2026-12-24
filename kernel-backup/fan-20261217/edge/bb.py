import sys,re,struct
s=open('/private/tmp/claude-501/s/897412136173/scratchpad/fan-edge/iv.py').read().split("for s in secs")[0]
import os; os.chdir('/Users/admin/ios-xnu-combo'); exec(s)
L={}; order=[]
for l in open('out/re/bbd.s',errors='replace'):
    m=re.match(r'([0-9a-f]+):\s+(\S+)\s*(.*)',l)
    if m: L[int(m[1],16)]=(m[2],m[3].strip())
def cst(v):
    o=v2o(v); 
    return d[o:o+120].split(b'\0')[0].decode('latin1') if o else None
def note(v):
    for nm,sn,sa,sz,so in secs:
        if sa<=v<sa+sz:
            if sn=='__objc_selrefs': return 'sel '+str(cst((struct.unpack_from('<Q',d,so+v-sa)[0]&0xffffffff)|0x100000000))
            if sn=='__objc_ivar': return 'ivar +%d'%struct.unpack_from('<i',d,so+v-sa)[0]
            if sn=='__cfstring': return '@"%s"'%cst((struct.unpack_from('<Q',d,so+v-sa+16)[0]&0xffffffff)|0x100000000)
            if sn in('__cstring','__objc_methname','__oslogstring'): return '"%s"'%cst(v)
            if sn=='__objc_classrefs': return 'classref'
            return sn
    return ''
for r in sys.argv[1:]:
    a,n=r.split(','); a=int(a,16); n=int(n,0); print('== %x'%a); pg={}
    for p in range(a,a+n,4):
        if p not in L: continue
        op,ar=L[p]; ar=re.sub(r'\s*<.*','',ar); nt=''
        if op=='nop' or (op in('stp','ldp') and re.search(r'\[(sp|x29)',ar)): continue
        if op in('adrp',):
            m=re.match(r'(x\d+), 0x([0-9a-f]+)',ar); pg[m[1]]=int(m[2],16); continue
        m=re.match(r'\w+, 0x([0-9a-f]+)$',ar)
        if op.startswith('ldr') and m: nt=note(int(m[1],16))
        m=re.match(r'\w+, #(-?\d+)$',ar)
        if op=='adr' and m: nt=hex(p+int(m[1]))+' '+note(p+int(m[1]))
        m=re.match(r'\w+, \[(x\d+), #(\d+)\]',ar) or re.match(r'\w+, (x\d+), #(\d+)$',ar)
        if m and m[1] in pg: nt=note(pg[m[1]]+int(m[2]))
        if '100098da0' in ar: ar='MSGSEND'
        if '100098e24' in ar or '100098e00' in ar: continue
        print('%x %s %s%s'%(p,op,ar,'  ; '+nt if nt else ''))
