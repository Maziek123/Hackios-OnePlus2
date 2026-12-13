# knm.py: symbols of a kernel Mach-O carved from xnu-boot*.img (its symtab sits 8 bytes after symoff)
import struct,bisect,sys
def load(f):
    d=open(f,'rb').read()+bytes(64); n,_=struct.unpack_from('<II',d,16);q=32
    for i in range(n):
        c,s=struct.unpack_from('<II',d,q)
        if c==2: so,ns,st,ss=struct.unpack_from('<IIII',d,q+8)
        q+=s
    for sh in (0,8,-8,16,4):
        g=0
        for i in range(0,ns,97):
            x,t,_,_,v=struct.unpack_from('<IBBHQ',d,so+sh+16*i); g+=(x<ss and t in(0xe,0xf,0x1e,0x1f,1,0x24,0x64,0x66) and (t==1 or v>>40==0xfffffff0>>8 or v>>32==0xfffffff0))
        if g>ns//97*0.8: break
    else: raise SystemExit('no symtab shift found')
    # string shift: names follow a NUL
    best=max((0,8,-8,16,4),key=lambda z:sum(d[st+z+struct.unpack_from('<I',d,so+sh+16*i)[0]-1]==0 for i in range(0,ns,97)))
    S=[]
    for i in range(ns):
        x,t,_,_,v=struct.unpack_from('<IBBHQ',d,so+sh+16*i)
        if t&0xe==0xe and not t&0xe0: S.append((v,d[st+best+x:d.index(b'\0',st+best+x)].decode('latin1')))
    S.sort(); S2=[s for s in S if not s[1].startswith(('ltmp','l_','lJT'))]
    sys.stderr.write('%s: symtab shift %d, string shift %d, %d symbols\n'%(f,sh,best,len(S2)))
    return S2,d
if __name__=='__main__':
    S,d=load(sys.argv[1])
    for a in sys.argv[2:]:
        a=int(a,16); i=bisect.bisect_right(S,(a,'￿'))-1; print(hex(a),S[i][1],'+0x%x'%(a-S[i][0]))
