import sys,subprocess,re,os,struct
sys.path.insert(0,sys.argv[1]); sys.path.insert(0,'tools'); import dsc15,disas_cache
c=dsc15.Cache(sys.argv[2]); a=int(sys.argv[3],16); b=int(sys.argv[4],16)
code=c.rd(a,b-a); mach=disas_cache.make_macho(code,a)
p=sys.argv[1]+'/_d.o'; open(p,'wb').write(mach)
out=subprocess.run(['objdump','-d','--no-show-raw-insn',p],capture_output=True,text=True).stdout
page={}
for line in out.splitlines():
    m=re.match(r'\s*([0-9a-f]+):\s+(\w+)\s+(.*)',line)
    if not m: print(line); continue
    addr,op,args=m.groups(); note=''
    mm=re.match(r'(x\d+), 0x([0-9a-f]+)',args)
    if op=='adrp' and mm: page[mm.group(1)]=int(mm.group(2),16)
    mm=re.match(r'(x\d+), (x\d+), #(\d+)$',args.strip())
    if op=='add' and mm and mm.group(2) in page:
        va=page[mm.group(2)]+int(mm.group(3)); x=c.rd(va,120)
        if x:
            s=x.split(b'\0')[0]
            if len(s)>3 and all(32<=ch<127 for ch in s): note='  ; "%s"'%s.decode()
    print(addr+':',op,args,note)
