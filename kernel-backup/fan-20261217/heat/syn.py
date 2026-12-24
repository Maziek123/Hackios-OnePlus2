import sys,shlex,subprocess,os
B,comp,kind,src,orig=sys.argv[1:]
os.chdir(f'{B}/{comp}/DEVELOPMENT')
t=open('.'+kind).read().split(chr(0))[0].strip()
def split(t):
    import re
    t=re.sub(r'(-D\w+=)(\(\(?[^-]*?\)(?:\s*/\s*\w+\))?)(?= -)',lambda m:m[1]+m[2].replace(' ',''),t)
    return t.split()
a=[x for x in split(t) if x not in('-MD','-MP','-MMD') and not x.startswith('-flto')]
r=subprocess.run(a+['-fsyntax-only','-I'+orig,src],capture_output=True,text=True)
e=[l for l in r.stderr.split('\n') if 'error' in l]
print(os.path.basename(src),'exit',r.returncode,len(e),'errors'); print('\n'.join(x[:220] for x in e[:6]))
