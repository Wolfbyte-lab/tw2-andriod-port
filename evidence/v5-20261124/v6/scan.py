import struct,re,json
img=open('/tmp/e/phone-target-82472828/runtime-image.bin','rb').read();B=0x82000000
fn=set(int(a,16) for a in re.findall(r'SetFunction\((0x[0-9A-F]+),',open('/home/sandbox/gen5/out_v5b/tw2_probe_register.cpp').read()))
fns=sorted(fn)
lo,hi=0x82340000,0x833C4CEC
def w(a):return struct.unpack('>I',img[a-B:a-B+4])[0]
def s16(x):return x-0x10000 if x&0x8000 else x
c={}
for a in range(lo,hi,4):
    x=w(a)
    if x>>26==15 and ((x>>16)&31)==0 and 0x8234<=(x&0xffff)<=0x833C:
        rd=(x>>21)&31;h=(x&0xffff)<<16
        for k in range(1,9):
            y=w(a+4*k);o=y>>26
            if o in(14,24) and ((y>>16)&31)==rd:
                v=(h+s16(y&0xffff))&0xffffffff if o==14 else h|(y&0xffff)
                if lo<=v<hi and v%4==0:
                    dst=(y>>21)&31 if o==14 else (y>>16)&31
                    dst=(y>>21)&31 if o==14 else (y>>16)&31
                    rr=(y>>21)&31 if o==14 else (y>>16)&31
                    # for ori, dest is ra field ((y>>16)&31); for addi dest is rd ((y>>21)&31)
                    dreg=(y>>21)&31 if o==14 else (y>>16)&31
                    stored=False
                    for m in range(1,14):
                        z=w(a+4*(k+m))
                        if z>>26==36 and ((z>>21)&31)==dreg:stored=True;break
                        if (z>>26 in (14,15,32,24,25) and ((z>>21)&31 if z>>26 in(14,15,32) else (z>>16)&31)==dreg):break
                    c.setdefault(v,[]).append((a,stored))
                break
cand={v:[p for p,s in L if s] for v,L in c.items() if v not in fn and any(s for p,s in L)}
cand={v:l for v,l in cand.items() if l}
print('stored-ptr unregistered',len(cand), 0x82F68530 in cand)
json.dump({hex(k):[hex(x) for x in v[:2]] for k,v in sorted(cand.items())},open('/tmp/cand.json','w'))
print([hex(k) for k in sorted(cand)])
