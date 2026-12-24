# iOS 15 split shared cache reader: VA -> bytes across dyld_shared_cache_arm64 + .1..N
import struct,glob,os
class Cache:
    def __init__(s,C):
        s.maps=[]
        for fn in [C]+sorted(glob.glob(C+'.[0-9]*')):
            if fn.endswith('.symbols'): continue
            f=open(fn,'rb'); h=f.read(0x200)
            mo,mc=struct.unpack('<II',h[16:24]); f.seek(mo)
            for _ in range(mc):
                a,sz,fo,_,_=struct.unpack('<QQQII',f.read(32)); s.maps.append((a,sz,fo,f))
    def rd(s,va,n):
        for a,sz,fo,f in s.maps:
            if a<=va<a+sz: f.seek(fo+va-a); return f.read(n)
        return None
    def sections(s,base):
        h=s.rd(base,32); ncmds,szc=struct.unpack('<II',h[16:24]); lc=s.rd(base+32,szc); p=0; out={}
        for _ in range(ncmds):
            cmd,cs=struct.unpack('<II',lc[p:p+8])
            if cmd==0x19:
                nsect=struct.unpack('<I',lc[p+64:p+68])[0]
                for i in range(nsect):
                    q=p+72+80*i; sn=lc[q:q+16].split(b'\0')[0].decode(); sg=lc[q+16:q+32].split(b'\0')[0].decode()
                    addr,size=struct.unpack('<QQ',lc[q+32:q+48]); out[sg+','+sn]=(addr,size)
            p+=cs
        return out
