import struct,sys
exec(open(sys.argv[0].replace('adrp.py','iv.py')).read().split("for s in secs")[0])
t=next(s for s in secs if s[1]=='__text'); code=struct.unpack_from('<%dI'%(t[3]//4),d,t[4]); lo,hi=[int(x,16) for x in sys.argv[1:3]]
for i,w in enumerate(code):
    if w&0x9f000000==0x90000000:
        im=((w>>5&0x7ffff)<<2)|(w>>29&3)
        if im&0x100000: im-=0x200000
        pg=((t[2]+4*i)&~0xfff)+(im<<12); r=w&31
        if pg!=(lo&~0xfff): continue
        for j in range(i+1,min(i+60,len(code))):
            x=code[j]
            if (x>>5)&31==r:
                off=None
                if x&0xffc00000==0x91000000: off=x>>10&0xfff
                elif x&0xffc00000==0xb9800000: off=(x>>10&0xfff)*4
                elif x&0xffc00000==0xf9400000: off=(x>>10&0xfff)*8
                if off is not None and lo<=pg+off<hi: print(hex(t[2]+4*j),hex(pg+off))
            if (x&0x9f00001f)==(0x90000000|r): break
