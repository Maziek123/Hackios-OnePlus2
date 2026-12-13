import sys,struct
d=open(sys.argv[1],'rb').read()
p=0
while True:
    p=d.find(b'\xcf\xfa\xed\xfe\x0c\x00\x00\x01',p)
    if p<0: break
    ft,n,sz=struct.unpack_from('<III',d,p+12)
    q=p+32;end=0;sym=None;ok=ft==2
    for i in range(min(n,200)):
        c,s=struct.unpack_from('<II',d,q)
        if c==0x19:
            fo,fs=struct.unpack_from('<QQ',d,q+40);end=max(end,fo+fs)
        if c==2: sym=struct.unpack_from('<IIII',d,q+8)
        if s==0: break
        q+=s
    print(hex(p),ft,n,end,sym)
    if ok and end>5000000:
        
        h=32+struct.unpack_from('<I',d,p+20)[0]
        # the kernel's contents sit 8 bytes after where its header says in these images: drop the 8 bytes after the load commands
        print('after cmds:',d[p+h:p+h+24].hex())
        open(sys.argv[2],'wb').write(d[p:p+h]+d[p+h+8:p+end+8]);break
    p+=4
