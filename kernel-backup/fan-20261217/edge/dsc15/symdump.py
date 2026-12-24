# dump local symbols (n_value, name) in [lo,hi) from dyld_shared_cache .symbols file
import struct,sys
f=open(sys.argv[1]+'.symbols','rb'); h=f.read(0x200)
lo,hi=int(sys.argv[2],16),int(sys.argv[3],16)
off,size=struct.unpack_from('<QQ',h,0x48)
f.seek(off); info=f.read(24)
nlo,nlc,so,ss,eo,ec=struct.unpack('<6I',info)
f.seek(off+so); strs=f.read(ss)
f.seek(off+nlo)
for i in range(nlc):
    nx,ty,se,de,val=struct.unpack('<IBBHQ',f.read(16))
    if lo<=val<hi and (ty&0xe)==0xe:
        e=strs.index(b'\0',nx); print('%x %s'%(val,strs[nx:e].decode('latin1')))
