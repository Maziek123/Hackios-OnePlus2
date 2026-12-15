# op2hfsread.py SERIAL PATH OUT : read a file from the iOS volume in TWRP, also when its extents overflow (never writes)
import sys,struct
import os; sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
import op2hfsw as h
dev=h.AdbDev(sys.argv[1],'/dev/null',True)
vol=h.Volume(dev); j=vol.journal()
if j is not None and not j.empty():
    w,_=j.plan()
    for off,d in w: dev.write(off,d,3)
    vol=h.Volume(dev)
def ovf(fid,have):
    # extents B-tree: volume header extentsFile fork at 0xC0
    _,_,ext=vol.vh.fork(0xC0)
    hdr=dev.read(h.fork_block(ext,0)*h.BS,512)
    root,=struct.unpack_from('>I',hdr,16); ns,=struct.unpack_from('>H',hdr,32)
    def node(n):
        off=n*ns; b=bytearray()
        for i in range(0,ns,h.BS): b+=dev.read(h.fork_block(ext,(off+i)//h.BS)*h.BS,h.BS) if ns>=h.BS else b''
        return h.Node(n,bytes(b),ns)
    def k(r):
        ft,_,f,s=struct.unpack_from('>BBII',r,2); return (f,ft,s)
    t=(fid,0,have); n=root
    while True:
        nd=node(n)
        if nd.kind==h.LEAF: break
        pick=0
        for i,r in enumerate(nd.recs):
            if k(r)<=t: pick=i
        r=nd.recs[pick]; kl,=struct.unpack_from('>H',r,0); n,=struct.unpack_from('>I',r,2+kl)
    out=[]
    while True:
        for r in nd.recs:
            kk=k(r)
            if kk[0]==fid and kk[1]==0 and kk[2]>=have:
                kl,=struct.unpack_from('>H',r,0)
                out+=[struct.unpack_from('>II',r,2+kl+8*i) for i in range(8)]
            elif kk>(fid,0,0xffffffff): return [e for e in out if e[1]]
        if nd.flink==0: return [e for e in out if e[1]]
        nd=node(nd.flink)
orig=h.Volume.file_data
cat=h.Catalog(dev,vol.vh); p=[x for x in sys.argv[2].split('/') if x]
par=vol.resolve('/'.join(p[:-1])); rec=cat.lookup(par[0],p[-1])
fid,=struct.unpack_from('>I',rec,8); size,_,tb=struct.unpack_from('>QII',rec,88)
ex=[struct.unpack_from('>II',rec,104+8*i) for i in range(8)]
have=sum(n for _,n in ex)
if have<tb: ex=[e for e in ex if e[1]]+ovf(fid,have)
print('file id',fid,'size',size,'blocks',tb,'extents',len([e for e in ex if e[1]]),'covered',sum(n for _,n in ex))
assert sum(n for _,n in ex)>=tb
dev.prefetch(b for s,n in ex for b in range(s,s+n))
data=b''.join(dev.read(s*h.BS,n*h.BS) for s,n in ex if n)[:size]
open(sys.argv[3],'wb').write(data); print('wrote',len(data))
