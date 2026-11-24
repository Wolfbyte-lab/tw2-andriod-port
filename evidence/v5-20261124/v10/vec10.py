import ctypes,struct,random,re,sys
lib=ctypes.CDLL(__import__('os').environ.get('LIBVEC','./libvec.so'))
lib.gmem_load.restype=ctypes.c_uint64;lib.gmem_load.argtypes=[ctypes.c_uint32,ctypes.c_int]
lib.gmem_store.argtypes=[ctypes.c_uint32,ctypes.c_int,ctypes.c_uint64]
lib.gmem_reset.argtypes=[ctypes.c_uint64];lib.glog.restype=ctypes.c_char_p;lib.glog_add.argtypes=[ctypes.c_char_p]
lib.gstub_mix.restype=ctypes.c_uint32;lib.gstub_mix.argtypes=[ctypes.c_uint32,ctypes.c_uint32]
lib.grun.argtypes=[ctypes.c_uint32,ctypes.POINTER(ctypes.c_uint64)]
img=open('/tmp/e/phone-target-82472828/runtime-image.bin','rb').read();B=0x82000000
def word(a): return struct.unpack('>I',img[a-B:a-B+4])[0]
rep=set(int(x,16) for x in re.findall(r'0x([0-9A-F]{8}),',re.search(r'a\[\]=\{([0-9A-Fx,]+)\}',open(sys.argv[1]).read()).group(1)))
allfn=sorted(int(a,16) for a,n in re.findall(r'SetFunction\((0x[0-9A-F]+), (sub_[0-9A-F]+)\)',open(sys.argv[2]).read()))
import bisect
def end_of(e):
    if e==0x82B58CE0:return 0x82B58D58
    i=bisect.bisect_right(allfn,e);return allfn[i] if i<len(allfn) else e+0x1000
M64=(1<<64)-1;M32=(1<<32)-1
def s32(x):x&=M32;return x-(1<<32) if x>>31 else x
def s64(x):x&=M64;return x-(1<<64) if x>>63 else x
def sx16(x):x&=0xffff;return x-0x10000 if x&0x8000 else x
class Unsup(Exception):pass
def mask(mb,me):
    mb+=32;me+=32;m=0
    if mb<=me:
        for i in range(mb,me+1):m|=1<<(63-i)
    else:
        for i in range(0,me+1):m|=1<<(63-i)
        for i in range(mb,64):m|=1<<(63-i)
    return m
def rotl64(x,n):n&=63;return ((x<<n)|(x>>(64-n)))&M64 if n else x
def ld(a,n):return lib.gmem_load(a&M32,n)
def interp(entry,st,depth=0):
    # st: dict r[32],ctr,lr,cr[8][3]
    if depth>8:raise Unsup('depth')
    end=end_of(entry);pc=entry;r=st['r'];steps=0
    while True:
        steps+=1
        if steps>2000:raise Unsup('loop')
        if not(entry<=pc<end):  # fell/branched out: tail transfer
            call(pc,st,depth);return
        w=word(pc);op=w>>26;rd=(w>>21)&31;ra=(w>>16)&31;rb=(w>>11)&31;imm=w&0xffff
        nxt=pc+4
        def A0():return 0 if ra==0 else r[ra]
        def setcr(f,l,rr,unsigned,bits):
            if unsigned:
                a=l&((1<<bits)-1);b=rr&((1<<bits)-1)
            else:
                a=(s32(l) if bits==32 else s64(l));b=(s32(rr) if bits==32 else s64(rr))
            st['cr'][f]=[int(a<b),int(a>b),int(a==b)]
        if op==14:r[rd]=(A0()+sx16(imm))&M64
        elif op==15:r[rd]=(A0()+(sx16(imm)<<16))&M64
        elif op==12:
            t=r[ra]+(sx16(imm)&M64);r[rd]=t&M64;st['ca']=(t>>64)&1
        elif op==13:
            t=r[ra]+(sx16(imm)&M64);r[rd]=t&M64;st['ca']=(t>>64)&1;setcr(0,r[rd],0,False,32)
        elif op==48:
            bits=ld(A0()+sx16(imm),4);st['f'][rd]=struct.unpack('<Q',struct.pack('<d',struct.unpack('<f',struct.pack('<I',bits))[0]))[0]
        elif op==52:
            d=struct.unpack('<d',struct.pack('<Q',st['f'][rd]))[0]
            try:b=struct.unpack('<I',struct.pack('<f',d))[0]
            except OverflowError:b=0x7f800000 if d>0 else 0xff800000
            lib.gmem_store((A0()+sx16(imm))&M32,4,b)
        elif op==3:pass  # twi: trap stub is a no-op on both sides
        elif op==7:r[rd]=(s64(r[ra])*sx16(imm))&M64
        elif op==11:setcr((w>>23)&7,r[ra],sx16(imm)&M64 if (w>>21)&1 else sx16(imm)&M32,False,64 if (w>>21)&1 else 32)
        elif op==10:setcr((w>>23)&7,r[ra],imm,True,64 if (w>>21)&1 else 32)
        elif op==24:r[ra]=r[rd]|imm
        elif op==25:r[ra]=r[rd]|(imm<<16)
        elif op==26:r[ra]=r[rd]^imm
        elif op==28:r[ra]=r[rd]&imm;st['cr'][0]=[int(s32(r[ra])<0),int(s32(r[ra])>0),int(r[ra]&M32==0)]
        elif op==29:r[ra]=r[rd]&(imm<<16);st['cr'][0]=[int(s32(r[ra])<0),int(s32(r[ra])>0),int(r[ra]&M32==0)]
        elif op==32:r[rd]=ld(A0()+sx16(imm),4)
        elif op==33:ea=(r[ra]+sx16(imm))&M64;r[rd]=ld(ea,4);r[ra]=ea
        elif op==34:r[rd]=ld(A0()+sx16(imm),1)
        elif op==35:
            ea=(r[ra]+sx16(imm))&M32;r[rd]=ld(ea,1);r[ra]=ea
        elif op==40:r[rd]=ld(A0()+sx16(imm),2)
        elif op==42:r[rd]=sx16(ld(A0()+sx16(imm),2))&M64
        elif op==58 and (w&3)==0:r[rd]=ld(A0()+(sx16(imm&~3)),8)
        elif op in(36,38,44,62,37,39,45):
            n={36:4,38:1,44:2,62:8,37:4,39:1,45:2}[op];d=sx16(imm&~3) if op==62 else sx16(imm)
            ea=(A0()+d)&M64
            if op==62 and (w&3)!=0:raise Unsup('std')
            v=r[rd]&((1<<(8*n))-1);lib.gmem_store(ea&M32,n,v)
            if op in(37,39,45):r[ra]=ea
        elif op==21:
            sh=(w>>11)&31;mb=(w>>6)&31;me=(w>>1)&31;x=r[rd]&M32;x=x|(x<<32);v=rotl64(x,sh)&mask(mb,me);r[ra]=v
            if w&1:
                q=s32(v);st['cr'][0]=[int(q<0),int(q>0),int(q==0)]
            
        elif op==18:
            li=w&0x03fffffc
            if li&0x2000000:li-=0x4000000
            t=(li if w&2 else pc+li)&M32
            if w&1:st['lr']=pc+4
            if w&1 or not(entry<=t<end):
                call(t,st,depth)
                if w&1:pc=nxt;continue
                return
            pc=t;continue
        elif op==16:
            bo=rd;bi=ra;bd=w&0xfffc
            if bd&0x8000:bd-=0x10000
            t=(bd if w&2 else pc+bd)&M32
            if w&1:raise Unsup('bcl')
            ok=True
            if not(bo&4):st['ctr']=(st['ctr']-1)&M64;ok=ok and ((st['ctr']!=0)!=bool(bo&2))
            if not(bo&16):
                c=st['cr'][bi>>2][bi&3] if (bi&3)<3 else 0;ok=ok and (bool(c)==bool(bo&8))
            if ok:
                if not(entry<=t<end):call(t,st,depth);return
                pc=t;continue
        elif op==19:
            xo=(w>>1)&0x3ff
            if xo==16 and rd==20 and not w&1:return
            elif xo==16 and not w&1:
                bo=rd;bi=ra;ok=True
                if not(bo&4):st['ctr']=(st['ctr']-1)&M64;ok=ok and ((st['ctr']!=0)!=bool(bo&2))
                if not(bo&16):
                    c=st['cr'][bi>>2][bi&3] if (bi&3)<3 else 0;ok=ok and (bool(c)==bool(bo&8))
                if ok:return
            elif xo==528 and rd==20:
                if w&1:st['lr']=pc+4
                call(st['ctr']&M32,st,depth)
                if w&1:pc=nxt;continue
                return
            else:raise Unsup('op19 %x'%xo)
        elif op==31:
            xo=(w>>1)&0x3ff
            if xo==0:setcr((w>>23)&7,r[ra],r[rb],False,64 if (w>>21)&1 else 32)
            elif xo==32:setcr((w>>23)&7,r[ra],r[rb],True,64 if (w>>21)&1 else 32)
            elif xo==922:
                r[ra]=sx16(r[rd])&M64
                if w&1:setcr(0,r[ra],0,False,32)
            elif xo==235 and not w&1:r[rd]=(s32(r[ra])*s32(r[rb]))&M64
            elif xo==824:
                sh=rb;v=s32(r[rd]);r[ra]=(v>>sh)&M64;st['ca']=int(v<0 and (v&((1<<sh)-1))!=0)
                if w&1:setcr(0,r[ra],0,False,32)
            elif xo==266 and not w&1:r[rd]=(r[ra]+r[rb])&M64
            elif xo==40 and not w&1:r[rd]=(r[rb]-r[ra])&M64
            elif xo==444 and not w&1:r[ra]=r[rd]|r[rb]
            elif xo==954:
                b=r[rd]&0xff;r[ra]=(b-256 if b&0x80 else b)&M64
                if w&1:q=s32(r[ra]);st['cr'][0]=[int(q<0),int(q>0),int(q==0)]
            elif xo==26:
                x=r[rd]&M32;r[ra]=32-x.bit_length()
                if w&1:q=r[ra];st['cr'][0]=[0,int(q>0),int(q==0)]
            elif xo==136 and not w&1:
                t=((~r[ra])&M64)+r[rb]+st['ca'];r[rd]=t&M64;st['ca']=(t>>64)&1
            elif xo==459 and not w&1:r[rd]=((r[ra]&M32)//(r[rb]&M32) if r[rb]&M32 else 0)&M32
            elif xo==28 and not w&1:r[ra]=r[rd]&r[rb]
            elif xo==23:r[rd]=ld(A0()+r[rb],4)
            elif xo==339:
                spr=((w>>16)&31)|(((w>>11)&31)<<5)
                if spr==8:r[rd]=st['lr']
                elif spr==9:r[rd]=st['ctr']
                else:raise Unsup('mfspr')
            elif xo==467:
                spr=((w>>16)&31)|(((w>>11)&31)<<5)
                if spr==8:st['lr']=r[rd]
                elif spr==9:st['ctr']=r[rd]
                else:raise Unsup('mtspr')
            else:raise Unsup('op31 %d'%xo)
        else:raise Unsup('op%d'%op)
        pc=nxt
def call(t,st,depth):
    if t in rep:
        lib.glog_add(b'C%08x\n'%t);interp(t,st,depth+1)
    else:
        r=st['r']
        lib.glog_add(b'X%08x %08x %08x %08x %08x\n'%(t,r[3]&M32,r[4]&M32,r[5]&M32,r[6]&M32))
        r[3]=lib.gstub_mix(t,r[3]&M32)
def rnd_state(rng):
    r=[]
    for i in range(32):
        k=rng.random()
        if k<.3:v=rng.randint(0,40)
        elif k<.4:v=rng.choice([0,1,2,4,8,16,32,0xffffffff,0x7fffffff])
        elif k<.7:v=0x82000000+rng.randrange(0,0x1950000,4)
        else:v=rng.getrandbits(32)|(rng.getrandbits(32)<<32 if rng.random()<.2 else 0)
        r.append(v)
    return {'r':r,'ctr':rng.choice([0,1,rng.getrandbits(32)]) if rng.random()<.3 else 0x82000000+rng.randrange(0,0x1950000,4),'lr':rng.getrandbits(32),'cr':[[rng.randint(0,1) for _ in range(3)] for _ in range(8)]}
def tolist(s):
    a=list(s['r'])+[s['ctr'],s['lr']]
    for c in s['cr']:a+=c
    return a+list(s['f'])+[s['ca']]
import copy
tested={};bad={}
rng=random.Random(12345)
N=int(sys.argv[3])
for fn in sorted(rep):
    ok=0;fails=0;unsup=None
    for k in range(N):
        s=rnd_state(rng)
        if fn==0x82b58ce0:s['r'][4]=rng.choice([0xf,0x15,0x24,0x1c,0x1d,rng.getrandbits(8)])
        if fn==0x829a6e90:s['r'][4]=rng.randint(0,6);s['ctr']=rng.getrandbits(8)
        if fn in (0x829c3f40,0x829c4058):s['r'][4]=53+rng.randint(-3,6)
        s['ca']=rng.randint(0,1);s['f']=[rng.choice([0,0x3ff0000000000000,rng.getrandbits(64)&~(0x7ff<<52)|(0x3ff<<52),rng.getrandbits(64)]) for _ in range(14)];seed=rng.getrandbits(64)
        s1=copy.deepcopy(s)
        lib.gmem_reset(seed)
        try:
            lib.glog_add(b'C%08x\n'%fn);interp(fn,s1)
        except Unsup as e:
            unsup=str(e);break
        logp=lib.glog().decode()
        lib.gmem_reset(seed)
        arr=(ctypes.c_uint64*73)(*tolist(s));lib.grun(fn,arr)
        logc=lib.glog().decode()
        if list(arr)!=tolist(s1) or logp!=logc:
            fails+=1
            if fails==1:bad[fn]=(s,logp,logc,list(arr),tolist(s1))
        else:ok+=1
    if unsup:tested[fn]='UNSUP '+unsup
    else:tested[fn]=(ok,fails)
good=[f for f,v in tested.items() if isinstance(v,tuple) and v[1]==0]
print('tested clean',len(good),'mismatch',[hex(f) for f,v in tested.items() if isinstance(v,tuple) and v[1]],'unsup',sum(1 for v in tested.values() if isinstance(v,str)))
import collections
print(collections.Counter(v for v in tested.values() if isinstance(v,str)))
new=[0x82AEF198,0x82466160,0x826C3160,0x826C3188,0x826C31B0,0x82681140,0x8289AEF0,0x8299FCF0,0x82AE4FB8,0x82B56CE0,0x82D78B70,0x82D7EA00,0x82D7EA50,0x82D91730,0x823505A8,0x82EB6CD8,0x82874CB4,0x82C22534,0x82C228F4,0x82466180,0x8299FD0C,0x82AE4FCC,0x82B56D2C,0x82D9175C]
for f in new:print(hex(f),tested.get(f,'(not in added set)'))
f=0
if f in bad:
    s,lp,lc,a,b=bad[f];print(repr(lp),repr(lc));print([ (i,hex(x),hex(y)) for i,(x,y) in enumerate(zip(a,b)) if x!=y][:6])
print('UNSUP list',[(hex(f),v) for f,v in tested.items() if isinstance(v,str)])
for f in (0x82956d20,0x829a6e90,0x829c3f40,0x829c4058,0x828beef0,0x833c0d68):print(hex(f),tested.get(f))
print('b58ce0',tested.get(0x82b58ce0))
