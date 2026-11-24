import struct,re,json
exec(open('/tmp/scan.py').read().split("c={}")[0].replace('out_v5b','out_v6'))
# registered now includes v6 hints
def term(x):
    if x==0x4e800020 or x==0x4e800420: return True      # blr / bctr
    if x>>26==18 and (x&3)==0: return True               # b (no link)
    return False
# data words
dat={}
for a in range(0x82000000,0x82000000+len(img)-3,4):
    v=w(a)
    if lo<=v<hi and v%4==0 and v not in fn:
        if a<lo or a>=hi: dat.setdefault(v,[]).append(a)
# constructed
con={}
for a in range(lo,hi,4):
    x=w(a)
    if x>>26==15 and ((x>>16)&31)==0 and 0x8234<=(x&0xffff)<=0x833C:
        rd=(x>>21)&31;h=(x&0xffff)<<16
        for k in range(1,9):
            y=w(a+4*k);o=y>>26
            if o in(14,24) and ((y>>16)&31)==rd:
                v=(h+s16(y&0xffff))&0xffffffff if o==14 else h|(y&0xffff)
                if lo<=v<hi and v%4==0 and v not in fn: con.setdefault(v,[]).append(a)
                break
def pre(v):
    return term(w(v-4))
d={v:l for v,l in dat.items() if pre(v)}
c={v:l for v,l in con.items() if pre(v)}
print('data ptrs',len(dat),'after-terminator',len(d)); print('constructed',len(con),'after-terminator',len(c))
both=set(d)|set(c)
print(len(both)); 
for v in sorted(both): print(hex(v),'D' if v in d else '-','C' if v in c else '-',hex(w(v)))
