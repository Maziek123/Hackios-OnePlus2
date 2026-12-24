import re,glob,os
from collections import defaultdict
fs=sorted(glob.glob('/Users/admin/ios-xnu-combo/logs/usb-2026121[67]*.log'))
T=defaultdict(dict);names=[]
for f in fs:
    n=os.path.basename(f)[6:17]
    ls=[l for l in open(f,'rb').read().decode('latin1').split('\n') if 'REPLAY' not in l]
    t=None
    for l in ls:
        m=re.search(r'PSNAP begin at (\d+) s',l)
        if m: t=int(m[1])
        m=re.search(r'PSNAP P (-?\d+) (-?\d+) (.+?) thr (\d+) run (\d+) cpu (\d+) d (-?\d+)',l)
        if m and t:
            T[(n,t)].setdefault(m[3],0); T[(n,t)][m[3]]+=int(m[6])/1000
for (n,t),p in T.items():
    top=sorted(((v,k) for k,v in p.items() if k!='kernel_task'),reverse=True)[:8]
    print(n,t,'all user %.0fs'%sum(v for k,v in p.items() if k!='kernel_task'),'| aggregated %.1f |'%p.get('aggregated',0),' '.join('%s %.0f'%(k,v) for v,k in top))
