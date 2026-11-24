import re,struct
img=open('/tmp/e/phone-target-82472828/runtime-image.bin','rb').read();B=0x82000000
def w(a):return struct.unpack('>I',img[a-B:a-B+4])[0]
fn=set(int(a,16) for a in re.findall(r'SetFunction\((0x[0-9A-F]+),',open('/home/sandbox/gen5/out_v6/tw2_probe_register.cpp').read()))
lo,hi=0x82340000,0x833C4CEC
# type descriptors: name string at td+8
tds=set()
for m in re.finditer(rb'\.\?A[UV]',img):
    tds.add(B+m.start()-8)
print('typedescs',len(tds))
# COLs: sig=0, then offset, cdOffset, pTD in tds
cols={}
for a in range(0x82000000,B+len(img)-20,4):
    if w(a)==0 and w(a+12) in tds:
        o=w(a+4);c=w(a+8)
        if o<0x10000 and c<0x10000: cols[a]=(o,c,w(a+12))
print('COLs',len(cols))
vt={}
for a in range(0x82000000,B+len(img)-4,4):
    v=w(a)
    if v in cols: vt[a+4]=v
print('vtables referencing COL',len(vt))
slots=0;unreg={};total_unreg=0
for va,col in vt.items():
    a=va
    while True:
        s=w(a)
        if not(lo<=s<hi and s%4==0):break
        slots+=1
        if s not in fn:
            unreg.setdefault(s,[]).append(va)
        a+=4
print('slots',slots,'unregistered slots',len(unreg))
for s in sorted(unreg)[:60]:print(hex(s),[hex(x) for x in unreg[s][:2]])
import json;json.dump({hex(k):[hex(x) for x in v] for k,v in unreg.items()},open('/tmp/rtti_unreg.json','w'))
print('--- non-RTTI pointer runs')
rt=set()
for va in vt:
    a=va
    while lo<=w(a)<hi: rt.add(a);a+=4
runs=[];a=0x82000000;end=B+len(img)-4
datastart=hi
while a<end:
    s=w(a)
    if a not in rt and lo<=s<hi and s%4==0 and (a<lo or a>=hi):
        b=a;m=[]
        while b<end and lo<=w(b)<hi and w(b)%4==0 and b not in rt: m.append(w(b));b+=4
        runs.append((a,m));a=b
    else:a+=4
print('runs',len(runs),'len>=2',sum(1 for _,m in runs if len(m)>=2))
bad=[(a,m) for a,m in runs if len(m)>=2 and any(x not in fn for x in m)]
print('runs>=2 with unregistered member',len(bad))
for a,m in bad[:30]:print(hex(a),len(m),[hex(x) for x in m if x not in fn])
