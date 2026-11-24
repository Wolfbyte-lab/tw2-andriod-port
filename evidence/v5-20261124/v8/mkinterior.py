# Lowers 4 vtable methods whose code is split across registered entries (conditional tail calls).
import struct,re,sys
img=open('/tmp/e/phone-target-82472828/runtime-image.bin','rb').read();B=0x82000000
w=lambda a:struct.unpack('>I',img[a-B:a-B+4])[0]
gen=sys.argv[1]
S=set(int(a,16) for a in re.findall(r'SetFunction\((0x[0-9A-F]+),',open(gen+'/tw2_probe_register.cpp').read()))
M=((0x82956D20,0x82956D34),(0x829A6E90,0x829A6F04),(0x829C3F40,0x829C3FAC),(0x829C4058,0x829C40C4))
sx=lambda x:x-0x10000 if x&0x8000 else x
CR=['lt','gt','eq','so']
def cond(BO,BI):
    f=BI>>2;b=CR[BI&3]
    assert (BO&0x14)==4 or (BO&0x14)==0x0 or True
    if BO==12:return 'ctx.cr%d.%s'%(f,b)
    if BO==4:return '!ctx.cr%d.%s'%(f,b)
    raise Exception('BO %d'%BO)
out={}
for T,E in M:
    labels=set()
    for a in range(T,E,4):
        x=w(a)
        if x>>26==16:
            t=(a+sx(x&0xfffc))&0xffffffff
            if T<=t<E:labels.add(t)
    L=['DEFINE_REX_FUNC(sub_%08X) {'%T,'\tREX_FUNC_PROLOGUE();']
    for a in range(T,E,4):
        x=w(a);op=x>>26;rd=(x>>21)&31;ra=(x>>16)&31;rb=(x>>11)&31;imm=sx(x&0xffff)
        if a in labels:L.append('loc_%08X:'%a)
        if op==32:
            assert ra!=0;L.append('\tctx.r%d.u64 = REX_LOAD_U32(ctx.r%d.u32 + %d);'%(rd,ra,imm))
        elif op==36:
            assert ra!=0;L.append('\tREX_STORE_U32(ctx.r%d.u32 + %d, ctx.r%d.u32);'%(ra,imm,rd))
        elif op==14:
            L.append('\tctx.r%d.s64 = ctx.r%d.s64 + %d;'%(rd,ra,imm) if ra else '\tctx.r%d.s64 = %d;'%(rd,imm))
        elif op==13:
            assert imm<0
            L.append('\tctx.xer.ca = ctx.r%d.u32 > %d;'%(ra,-imm-1));L.append('\tctx.r%d.s64 = ctx.r%d.s64 + %d;'%(rd,ra,imm));L.append('\tctx.cr0.compare<int32_t>(ctx.r%d.s32, 0, ctx.xer);'%rd)
        elif op==10:
            assert (x>>21)&3==0;L.append('\tctx.cr%d.compare<uint32_t>(ctx.r%d.u32, %d, ctx.xer);'%((x>>23)&7,ra,x&0xffff))
        elif op==11:
            assert (x>>21)&3==0;L.append('\tctx.cr%d.compare<int32_t>(ctx.r%d.s32, %d, ctx.xer);'%((x>>23)&7,ra,imm))
        elif op==31 and (x>>1)&0x3ff==32:
            assert (x>>21)&3==0 and x&1==0;L.append('\tctx.cr%d.compare<uint32_t>(ctx.r%d.u32, ctx.r%d.u32, ctx.xer);'%((x>>23)&7,ra,rb))
        elif op==31 and (x>>1)&0x3ff==467:
            assert ((x>>11)&0x3ff)==288 and rd>=0;L.append('\tctx.ctr.u64 = ctx.r%d.u64;'%rd)
        elif op==21:
            sh=(x>>11)&31;mb=(x>>6)&31;me=(x>>1)&31;assert x&1==0 and mb<=me
            m=0
            for i in range(mb,me+1):m|=1<<(31-i)
            L.append('\tctx.r%d.u64 = __builtin_rotateleft64(ctx.r%d.u32 | (ctx.r%d.u64 << 32), %d) & 0x%X;'%(ra,rd,rd,sh,m))
        elif op==16:
            assert x&3==0;BO=rd;BI=ra;t=(a+sx(x&0xfffc))&0xffffffff
            if BO==16:
                assert T<=t<E;L.append('\t--ctx.ctr.u64;');c='ctx.ctr.u32 != 0'
            else:c=cond(BO,BI)
            if T<=t<E:L.append('\tif (%s) goto loc_%08X;'%(c,t))
            else:
                assert t in S,hex(t)
                L.append('\tif (%s) {\n\t\tsub_%08X(ctx, base);\n\t\treturn;\n\t}'%(c,t))
        else:raise Exception('unhandled %08x at %x'%(x,a))
    assert E in S
    L.append('\tsub_%08X(ctx, base);\n\treturn;\n}\n'%E)
    out[T]='\n'.join(L)
for T in out:print(out[T]) if len(sys.argv)>2 else None
open(sys.argv[2] if len(sys.argv)>2 else '/dev/null','w') if False else None
import json;json.dump({'%08X'%k:v for k,v in out.items()},open('/home/sandbox/rep7/interior.json','w'))
print('ok',len(out))
