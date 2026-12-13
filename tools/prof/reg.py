# reg.py <usb log> <line of an 'OP2 PROF BB: backboardd samples' report>: that window's user samples by image
import os,re,sys
sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
import dsc
log,start=sys.argv[1],int(sys.argv[2])
L=open(log,'rb').read().decode('latin1').split('\n')
T='\n'.join(L)
m=re.search(r'backboardd: G images: op2mtl.dylib at 0x([0-9a-f]+), OP2Metal at 0x([0-9a-f]+)',T);MB,OB=int(m[1],16),int(m[2],16)
SL=int(re.search(r'cache slide 0x([0-9a-f]+)',T)[1],16)
hdr=L[start-1];u=int(re.search(r'user (\d+)',hdr)[1]);k=int(re.search(r'kernel (\d+)',hdr)[1])
acc={};tot=0
for l in L[start:start+400]:
    if 'PROF BB: backboardd samples' in l: break
    m=re.search(r'PROF BB: region +\d+\. 0x([0-9a-f]+) (\d+)',l)
    if not m: continue
    a,n=int(m[1],16),int(m[2]);tot+=n
    if MB-0x4000<=a<MB+0x788000: key='op2mtl'
    elif OB-0x4000<=a<OB+0x1c000: key='OP2Metal'
    else:
        try: r=dsc.look(a-SL+0x2000); key=(r if isinstance(r,str) else ' '.join(map(str,r))).split()[0]
        except Exception as e: key='?'+hex(a-SL)
    acc[key]=acc.get(key,0)+n
print(hdr[:110]);print('regions cover %d of %d user'%(tot,u))
for a,b in sorted(acc.items(),key=lambda x:-x[1]): print('%5d %4.1f%% %s'%(b,100*b/u,a))
