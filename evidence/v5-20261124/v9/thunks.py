import struct,re,collections
img=open('/tmp/e/phone-target-82472828/runtime-image.bin','rb').read();B=0x82000000
reg=set(int(a,16) for a in re.findall(r'SetFunction\((0x[0-9A-F]+),',open('/home/sandbox/gen5/out_v8/tw2_probe_register.cpp').read()))|set(int(a,16) for a in re.findall(r'\{ (0x[0-9A-F]+), sub_',open('/tmp/e/helper-audited-codegen/generated/tw2_probe_init.cpp').read()))
n=len(img)//4;W=struct.unpack('>%dI'%n,img[:n*4]);CE=0x83400000
cand=[]
for i in range(n-3):
    a=B+4*i
    if a>=CE:break
    if W[i]==0x81630000 and (W[i+1]>>16)==0x816B and W[i+2]==0x7D6903A6 and W[i+3]==0x4E800420:cand.append(a)
    elif (W[i]>>16)==0x3863 and (W[i+1]>>26)==18 and not (W[i+1]&3):cand.append(a)
cs=set(a for a in cand if a not in reg)
refs=collections.defaultdict(lambda:[0,0,0]) # data ptr, b/bl from code, other
for i in range(n):
    a=B+4*i;x=W[i]
    if x in cs: refs[x][0]+=1 if a>=CE or True else 0
    if (x>>26)==18:
        t=(a+((x&0x3fffffc)-(0x4000000 if x&0x2000000 else 0)))&0xffffffff if not (x&2) else x&0x3fffffc
        if t in cs and a<CE: refs[t][1]+=1
# data word matches counted include code words equal to addr (rare). 
term=lambda x:x==0x4e800020 or x==0x4e800420 or (x>>26)==18 and not x&1
res=[]
for a in sorted(cs):
    prevw=W[(a-B)//4-1]
    res.append((a,refs[a][0],refs[a][1],term(prevw)))
ref=[r for r in res if (r[1] or r[2])]
print('unregistered thunk-shaped',len(res),'referenced',len(ref),'referenced & after terminator',sum(1 for r in ref if r[3]),'unreferenced',len(res)-len(ref))
print('data-ptr refs',sum(1 for r in res if r[1]),'direct-branch refs',sum(1 for r in res if r[2]))
print([(hex(a),d,b) for a,d,b,t in ref if t][:40])
open('/tmp/thunks_ref.txt','w').write('\n'.join('%08X %d %d %d'%r for r in res))
