# idle boots only (no app >5 % of a core): sleep requests in the 240-360 s window against CPU and GPU use
import re,glob,os
for f in sorted(glob.glob('/Users/admin/ios-xnu-combo/logs/usb-2026121[5-7]*.log')):
    d=[l for l in open(f,'rb').read().decode('latin1').split('\n') if 'REPLAY' not in l]
    i=[k for k,l in enumerate(d) if 'PSNAP begin at' in l]
    if len(i)<2: continue
    win=d[i[0]:i[-1]]
    rq=sum('userland display sleep requested' in l for l in win)
    p={}
    for l in d[i[-1]:]:
        m=re.search(r'PSNAP P (-?\d+) (-?\d+) (.+?) thr \d+ run \d+ cpu (\d+) d (-?\d+)',l)
        if m and int(m[5])>0 and m[1]!='0': p[m[3]]=p.get(m[3],0)+int(m[5])/1200
    g=[(float(m[1]),int(m[2]),int(m[3])) for l in win for m in [re.search(r'GPU LOAD: ([\d.]+) s: busy (\d+)% \((\d+) ms\); backboardd',l)] if m]
    jobs=sum(int(m[1]) for l in win for m in [re.search(r'backboardd (\d+) jobs',l)] if m)
    big=[k for k in p if p[k]>5 and k not in('backboardd','SpringBoard','launchd')]
    t=sum('Digitizer' in l for l in win)
    print(os.path.basename(f)[6:17],'sleep requests',rq,'| user CPU %.0f%% bb %.1f SB %.1f ctx %.1f'%(sum(p.values()),p.get('backboardd',0),p.get('SpringBoard',0),p.get('contextstored',0)),'| GPU busy %.1f%%'%(sum(x[2] for x in g)/1200),'bb jobs',jobs,'| touch lines',t,'| other apps',big)
