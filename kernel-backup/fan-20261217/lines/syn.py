import subprocess,shlex,sys,os
W,R,O=sys.argv[1:4]
def toks(p):
    s=open(p).read().replace(chr(0),' ')
    import re; s=re.sub(r'\(\s*(\w+)\s*([*/])\s*(\w+)\s*\)',r'(\1\2\3)',s); s=s.replace("'",'').replace('\\"','"')
    return [t for t in s.split() if t not in('*','/','256)','MCLBYTES)')]
def run(comp,src,inc,cxx):
    d=O+'/'+comp+'/DEVELOPMENT'
    c=toks(d+'/.CFLAGS'); fl=(toks(d+'/.CXXFLAGS')+c[1:]) if cxx else c
    out=[]; i=0
    while i<len(fl):
        a=fl[i]
        if a in('-o','-MF','-MT'): i+=2; continue
        if a.startswith('-flto') or a in('-c','-MD','-MMD','-MP','-MG') or (cxx and a.startswith('-std=gnu1') and not a.startswith('-std=gnu++')): i+=1; continue
        out.append(a); i+=1
    cmd=out+['-I',inc,'-fsyntax-only','-ferror-limit=12',src]
    r=subprocess.run(cmd,cwd=d,capture_output=True,text=True)
    e=[l for l in r.stderr.split('\n') if 'error' in l or 'warning' in l]
    print(os.path.relpath(src,W),'exit',r.returncode,'| errors/warnings',len(e)); print('\n'.join(x.replace(R,'X')[:260] for x in e[:12]))
for t in sys.argv[4:]:
    for f in('OP2Framebuffer.cpp','OP2GPU.cpp'): run('iokit',f'{W}/{t}/iokit/Kernel/arm/{f}',R+'/iokit/Kernel/arm',True)
    run('bsd',f'{W}/{t}/bsd/dev/op2_usb.c',R+'/bsd/dev',False)
