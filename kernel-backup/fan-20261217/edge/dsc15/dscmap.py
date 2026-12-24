import struct,sys
f=open(sys.argv[1],'rb'); h=f.read(0x200)
off,cnt=struct.unpack_from('<II',h,0x1c0)
if cnt==0: off,cnt=struct.unpack_from('<II',h,0x18)
f.seek(off); imgs=[]
for i in range(cnt):
    a,_,_,p,_=struct.unpack('<QQQII',f.read(32)); imgs.append((a,p))
for t in sys.argv[2:]:
    t=int(t,16); best=max((x for x in imgs if x[0]<=t),key=lambda x:x[0])
    f.seek(best[1]); name=f.read(200).split(b'\0')[0].decode()
    print(hex(t), name, '+0x%x'%(t-best[0]))
