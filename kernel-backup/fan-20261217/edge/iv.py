import struct,sys
# ivar offset variables by name in backboardd (arm64 main binary)
d=open('out/re/backboardd','rb').read()
if d[:4]==b'\xca\xfe\xba\xbe':
    n=struct.unpack('>I',d[4:8])[0]
    off=struct.unpack('>IIIII',d[8:28])[2]; d=d[off:]
nc=struct.unpack_from('<I',d,16)[0]; o=32; segs=[]; secs=[]
for i in range(nc):
    c,s=struct.unpack_from('<II',d,o)
    if c==0x19:
        nm=d[o+8:o+24].split(b'\0')[0].decode(); va,vs,fo,fs=struct.unpack_from('<QQQQ',d,o+24); ns=struct.unpack_from('<I',d,o+64)[0]
        segs.append((nm,va,vs,fo,fs)); p=o+72
        for j in range(ns):
            sn=d[p:p+16].split(b'\0')[0].decode(); sa,sz,so=struct.unpack_from('<QQI',d,p+32); secs.append((nm,sn,sa,sz,so)); p+=80
    o+=s
def v2o(v):
    for nm,va,vs,fo,fs in segs:
        if va<=v<va+fs: return v-va+fo
def o2v(x):
    for nm,va,vs,fo,fs in segs:
        if fo<=x<fo+fs: return x-fo+va
for s in secs: print(s[0],s[1],hex(s[2]),hex(s[3]))
for name in sys.argv[1:]:
    i=-1
    while 1:
        i=d.find(b'\0'+name.encode()+b'\0',i+1)
        if i<0: break
        v=o2v(i+1); print(name,hex(v))
        # find pointers
        for nm,sn,sa,sz,so in secs:
            if 'DATA' in nm:
                for k in range(0,sz-7,8):
                    q=struct.unpack_from('<Q',d,so+k)[0]
                    if (q&0xffffffff)==(v&0xffffffff) or (q&0xffffffff)==(v-0x100000000): 
                        po=so+k; off=struct.unpack_from('<Q',d,po-8)[0]
                        t=(off&0xffffffff)
                        ov=t if t>=0x100000000 else t+0x100000000
                        oo=v2o(ov); print('  ptr in',sn,hex(sa+k),'offvar',hex(ov),'=',struct.unpack_from('<i',d,oo)[0] if oo else None)
