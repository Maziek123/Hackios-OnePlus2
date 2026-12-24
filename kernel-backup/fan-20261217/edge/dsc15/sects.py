import sys; sys.path.insert(0,sys.argv[1]); import dsc15
c=dsc15.Cache(sys.argv[2])
for k,v in c.sections(int(sys.argv[3],16)).items(): print(k,hex(v[0]),hex(v[1]))
