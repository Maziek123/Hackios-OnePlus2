import re,glob,os,datetime
for f in sorted(glob.glob('logs/usb-202612*.log'))[-70:]:
    t=open(f,'rb').read().decode('latin1')
    m=re.search(r'OP2 RTC: PM8994 RTC type.*?raw (\d+) s = .*? at uptime (\d+) s',t)
    sets=[(int(a),int(b)) for a,b in re.findall(r'updated baseline epoch to (\d+) \(target (\d+)\)',t)]
    if not m: continue
    start=int(m[1])-int(m[2])
    n=os.path.basename(f)[4:19]
    wall=datetime.datetime.strptime(n,'%Y%m%d-%H%M%S').timestamp()
    print(n,'raw-up',start,'sets',len(sets),'offset(base-start)',[a-start for a,b in sets][-1:],'after s',[b-a for a,b in sets][:3],'mac-start',int(wall-start))
