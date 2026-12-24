import re,sys,glob,os
from collections import defaultdict
fs=sorted(glob.glob('/Users/admin/ios-xnu-combo/logs/usb-2026121[5-7]*.log'))
tot=defaultdict(list)
for f in fs:
    d=open(f,'rb').read().decode('latin1')
    ls=[l for l in d.split('\n') if 'REPLAY' not in l]
    snaps=[];cur=None
    for l in ls:
        m=re.search(r'PSNAP begin at (\d+) s',l)
        if m: cur=dict(t=int(m[1]),p={}); snaps.append(cur)
        m=re.search(r'PSNAP P (-?\d+) (-?\d+) (.+?) thr (\d+) run (\d+) cpu (\d+) d (-?\d+)',l)
        if m and cur is not None: cur['p'][int(m[1])]=(m[3],int(m[6]),int(m[7]))
    if len(snaps)<2: 
        print(os.path.basename(f)[4:19],'snaps',len(snaps)); continue
    a,b=snaps[0],snaps[-1]; dt=b['t']-a['t']
    # log bytes between
    top=sorted(((v[2],v[0]) for k,v in b['p'].items() if v[2]>0 and k!=0),reverse=True)
    s=sum(x for x,_ in top)
    k=b['p'].get(0)
    print(os.path.basename(f)[4:19],a['t'],b['t'],'user procs %.0f%% of a core'%(s/dt/10),'kernel_task d',k and k[2],' '.join('%s %.1f'%(n,x/dt/10) for x,n in top[:9]))
    for x,n in top: tot[n].append(x/dt/10)
print()
for n,v in sorted(tot.items(),key=lambda kv:-sum(kv[1]))[:30]: print('%-24s boots %2d median %.1f%% max %.1f%%'%(n,len(v),sorted(v)[len(v)//2],max(v)))
