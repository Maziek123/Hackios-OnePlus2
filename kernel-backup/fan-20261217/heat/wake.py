import re,glob,os,subprocess
from collections import defaultdict
fs=sorted(glob.glob('/Users/admin/ios-xnu-combo/logs/usb-2026121[67]*.log'))
for f in fs:
    d=[l for l in open(f,'rb').read().decode('latin1').split('\n') if 'REPLAY' not in l]
    w=[int(m[1]) for l in d for m in [re.search(r'OP2 WAKE: in 30 s: timer due (\d+)',l)] if m]
    ns=sum('display sleep answered with a wake' in l for l in d)
    nm=[int(m[1]) for l in d for m in [re.search(r'Home press #(\d+)',l)] if m]
    rq=sum('userland display sleep requested' in l for l in d)
    gl=[(float(m[1]),int(m[2]),int(m[3])) for l in d for m in [re.search(r'OP2 GPU LOAD: ([\d.]+) s: busy (\d+)%.*?PWR0 \+(\d+)',l)] if m]
    mhz=sorted(p/s/1e6 for s,b,p in gl if s>0)
    idle=[p/s/1e6 for s,b,p in gl if b<=2 and s<7]
    print(os.path.basename(f)[6:17],'bytes %dk'%(os.path.getsize(f)//1024),'timers/s',[x//30 for x in w][:15],'sleepreq',rq,'press',max(nm or [0]),'idle GPU clk MHz', '%.0f'%(sorted(idle)[len(idle)//2]) if idle else '-')
