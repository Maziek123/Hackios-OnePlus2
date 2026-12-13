#!/usr/bin/env python3
# prof.py <log> <unstripped op2mtl.dylib> <OP2Metal> <kernel macho>
import sys,re,subprocess,bisect,pickle,collections
import os; sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
from dsc import look
log,mtl,om,kern=sys.argv[1:5]
def nm(f):
    r=[]
    for l in subprocess.run(['llvm-nm-mp-15','-n','--defined-only',f],capture_output=True,text=True,errors='replace').stdout.splitlines():
        p=l.split(None,2)
        if len(p)==3 and p[1] in 'tT': r.append((int(p[0],16),p[2]))
    return sorted(r)
def find(t,a):
    i=bisect.bisect_right(t,(a,'￿'))-1
    return t[i] if i>=0 else (0,'?')
N={'m':nm(mtl),'o':nm(om),'k':__import__('knm').load(kern)[0]}
T=open(log,'rb').read().decode('latin1')
m=re.search(r'backboardd: G images: op2mtl.dylib at 0x([0-9a-f]+), OP2Metal at 0x([0-9a-f]+)',T); MB,OB=int(m[1],16),int(m[2],16)
SL=int(re.search(r'cache slide 0x([0-9a-f]+)',T)[1],16)
def res(a):
    if MB<=a<MB+0x788000: s,n=find(N['m'],a-MB); return 'op2mtl',n,a-MB-s,a-MB
    if OB<=a<OB+0x1c000:
        n=subprocess.run(['atos','-o',om,'-arch','arm64',hex(a-OB)],capture_output=True,text=True).stdout.strip(); return 'OP2Metal',n.split(' (in')[0],0,a-OB
    u=a-SL
    if 0x180000000<=u<0x200000000:
        return look(u)
    return 'other','?',0,a
def kres(a): s,n=find(N['k'],a); return 'kernel',n,a-s,a
if __name__=='__main__':
    for l in T.splitlines():
        m=re.search(r'OP2 PROF BB: (.*)',l)
        if not m: continue
        b=m[1]
        p=re.match(r'(user|kern) +\d+\. 0x([0-9a-f]+) (\d+)',b)
        q=re.match(r'pair +\d+\. pc 0x([0-9a-f]+) lr 0x([0-9a-f]+) (\d+)',b)
        f=lambda r:'%s %s+0x%x [%#x]'%r
        if p: print(p[1],p[3],f((res if p[1]=='user' else kres)(int(p[2],16))))
        elif q: print('pair',q[3],f(res(int(q[1],16))),' <-lr ',f(res(int(q[2],16))))
        else: print('##',b)
