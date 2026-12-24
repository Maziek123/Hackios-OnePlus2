# per 30 s window: aggregated kernel samples as share of all samples, per boot
import re,glob,os
for f in sorted(glob.glob('/Users/admin/ios-xnu-combo/logs/usb-2026121[67]*.log')):
    d=[l for l in open(f,'rb').read().decode('latin1').split('\n') if 'REPLAY' not in l]
    out=[];tot=0;w=0
    for l in d:
        m=re.search(r'OP2 PROF: samples kernel (\d+) user (\d+)',l)
        if m: w+=1; tot=int(m[1])+int(m[2]); out.append('.')
        m=re.search(r'OP2 PROF: task aggregated (\d+)',l)
        if m and out: out[-1]=str(round(100*int(m[1])/tot))
    ps=[(int(m[1]),int(m[2])) for l in d for m in [re.search(r'PSNAP P (\d+) 1 aggregated .*cpu (\d+)',l)] if m]
    print(os.path.basename(f)[6:17],' '.join(out),'| pid,cpu ms',ps)
