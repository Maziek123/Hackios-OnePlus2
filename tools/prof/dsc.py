# dsc.py: lazy symbol lookup in the iOS 15.6 split shared cache. python3 -I dsc.py <unslid addr>...
import struct,bisect,sys,array,mmap
import os
B=os.path.join(os.path.dirname(os.path.abspath(__file__)),'..','..','out','ios15-cache','dyld_shared_cache_arm64')
maps=[];H={}
for f in [B]+[B+'.%d'%i for i in range(1,6)]:
    h=open(f,'rb',buffering=0); H[f]=h; d=h.read(0x2000)
    mo,mc=struct.unpack_from('<II',d,16)
    for i in range(mc):
        a,s,o=struct.unpack_from('<QQQ',d,mo+32*i); maps.append((a,s,o,f))
def rd(a,n):
    for b,s,o,f in maps:
        if b<=a<b+s:
            H[f].seek(o+a-b); r=b''
            while len(r)<n:
                x=H[f].read(n-len(r))
                if not x: break
                r+=x
            return r
H[B].seek(0); D=H[B].read(0x60000)
tx,tc=struct.unpack_from('<QQ',D,0x88); imgs=[]
for i in range(tc):
    a,sz,po=struct.unpack_from('<QII',D,tx+32*i+16)
    if po<len(D): p=D[po:D.index(b'\0',po)].decode()
    else: H[B].seek(po); p=H[B].read(200).split(b'\0')[0].decode()
    imgs.append((a,sz,p))
imgs.sort(); ba=[x[0] for x in imgs]; C={}
def tab(i):
    if i in C: return C[i]
    a=ba[i]; h=rd(a,32); n,sc=struct.unpack_from('<II',h,16); c=rd(a+32,sc); q=0; le=st=fs=None
    for _ in range(n):
        cm,s=struct.unpack_from('<II',c,q)
        if cm==0x19 and c[q+8:q+24].rstrip(b'\0')==b'__LINKEDIT': le=struct.unpack_from('<QQQQ',c,q+24)
        if cm==2: st=struct.unpack_from('<IIII',c,q+8)
        if cm==0x26: fs=struct.unpack_from('<II',c,q+8)
        q+=s
    base=le[0]-le[2]; T=rd(base+st[0],16*st[1]); r=[]
    for k in range(len(T)//16):
        x,ty,_,_,v=struct.unpack_from('<IBBHQ',T,16*k)
        if v and not ty&0xe0 and ty&0xe==0xe: r.append((v,x))
    r.sort()
    F=[]; 
    if fs:
        L=rd(base+fs[0],fs[1]); p=0; u=a
        while p<len(L):
            v=sh=0
            while p<len(L):
                b=L[p]; p+=1; v|=(b&127)<<sh; sh+=7
                if not b&128: break
            if v==0: break
            u+=v; F.append(u)
    C[i]=(r,base+st[2],F); return C[i]
def look(u):
    i=bisect.bisect_right(ba,u)-1; im=imgs[i][2].split('/')[-1]
    if u>=ba[i]+imgs[i][1]: return im+'?','?',0,u
    r,S,F=tab(i); k=bisect.bisect_right(r,(u,1<<40))-1
    f=bisect.bisect_right(F,u)-1; fn=F[f] if f>=0 else 0
    nm='sub_%x'%fn; s=fn
    while k>=0 and r[k][0]>=fn:
        t=rd(S+r[k][1],400).split(b'\0')[0].decode('latin1')
        if t!='<redacted>': nm=t; s=r[k][0]; break
        k-=1
    return im,nm,u-s,u
if __name__=='__main__':
    for x in sys.argv[1:]: print(x,'%s %s+0x%x'%look(int(x,16))[:3], 'prev insn %08x this %08x'%struct.unpack('<II',rd(int(x,16)-4,8)))
