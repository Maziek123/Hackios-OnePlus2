import re,sys,glob
for f in sys.argv[1:]:
    g=[0]*9;n=0;nz=0;s=0;pol=[0,0];busy=0;fb=0;same=0;young=0
    for l in open(f,'rb').read().decode('latin1').split('\n'):
        if 'REPLAY' in l: continue
        m=re.search(r'GPU TEARDIAG: 512 submissions: (\d+) name.*32\+: ([\d/]+)',l)
        if m:
            v=[int(x) for x in m[2].split('/') if x]
            if len(v)!=9: continue
            n+=1; s+=int(m[1]); nz+=any(v); g=[a+b for a,b in zip(g,v)]
        m=re.search(r'FB TEARDIAG: 256 scan-outs: (\d+) presented.*?\((\d+) within.*?<0: ([\d/]+), blocking ([\d/]+), (\d+) answered',l)
        if m:
            fb+=1; same+=int(m[1]);young+=int(m[2]); busy+=int(m[5]); p=m[3].split('/'); pol[0]+=int(p[0]);pol[1]+=int(p[1])
    if n: print(f[5:-4],'windows',n,'nonzero',nz,'hits/512*n %.1f%%'%(100*sum(g)/(512*n)),'buckets',g,'| presents',fb*256,'same',same,'young',young,'polls',pol,'busy',busy)
