import re,glob,hashlib,sys
def bodies(d):
    out={}
    for f in glob.glob(d+'/tw2_probe_recomp.*.cpp'):
        t=open(f,errors='replace').read()
        parts=re.split(r'(?m)^(?=DEFINE_REX_FUNC\()',t)
        for p in parts:
            m=re.match(r'DEFINE_REX_FUNC\((\w+)\)',p)
            if m: out[m.group(1)]=hashlib.sha1(p.rstrip().encode()).hexdigest()
    return out
a,b=sys.argv[1:3]
x,y=bodies(a),bodies(b)
print(len(x),len(y),'added',sorted(set(y)-set(x)),'removed',sorted(set(x)-set(y)))
d=[k for k in x if k in y and x[k]!=y[k]];print('body diffs',len(d),d[:10])
