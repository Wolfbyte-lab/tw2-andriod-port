import re,glob,sys
gen=sys.argv[1]; out=sys.argv[2]
bn=set(re.findall(r'\{ 0x[0-9A-F]+, (sub_[0-9A-F]+) \}',open('/tmp/e/helper-audited-codegen/generated/tw2_probe_init.cpp').read()))
reg=open(gen+'/tw2_probe_register.cpp').read()
added={}
for a,n in re.findall(r'SetFunction\((0x[0-9A-F]+), (sub_[0-9A-F]+)\)',reg):
    if n not in bn: added[n]=a
added=dict(sorted(added.items()))
bodies={}
pat=re.compile(r'^DEFINE_REX_FUNC\((sub_[0-9A-F]+)\) \{\n.*?^\}',re.S|re.M)
for f in glob.glob(gen+'/tw2_probe_recomp.*.cpp'):
    for m in pat.finditer(open(f,errors='replace').read()):
        if m.group(1) in added: bodies[m.group(1)]=m.group()
assert len(bodies)==len(added)==134,(len(bodies),len(added))
import json
R={'82956D20':'82956D34','829A6E90':'829A6F04','829C3F40':'829C3FAC','829C4058':'829C40C4','82B58CE0':'82B58D58'}
for k,e in R.items():
    n='sub_'+k;assert n not in added;added[n]='0x'+k;bodies[n]='DEFINE_REX_FUNC(%s) {\n\ttw2t_run(ctx, base, 0x%s, 0x%s);\n}'%(n,k,e)
added=dict(sorted(added.items(),key=lambda kv:kv[1]))
assert len(added)==139
calls=set()
TAILCALLS=set()
for b in bodies.values(): calls|=set(re.findall(r'\b(sub_[0-9A-F]+)\(ctx, base\);',b))
s='#include "tw2_probe_pch.h"\n'+open('/home/sandbox/rep10/tw2_tail.inc').read()
for n in sorted(set(bodies)|calls): s+='DECLARE_REX_FUNC(%s);\n'%n
for n in sorted(bodies): s+=bodies[n]+'\n'
for n in sorted(calls-set(bodies)):
    assert n in bn
    s+='extern "C" void %s(PPCContext& ctx,uint8_t* base){REX_CALL_INDIRECT_FUNC(0x%s);}\n'%(n,n[4:])
k=len(added)
s+='extern "C" unsigned tw2_repair_count(){return %d;}\n'%k
s+='extern "C" uint32_t tw2_repair_address(unsigned i){static const uint32_t a[]={'+''.join(a+',' for a in added.values())+'};return i<%d?a[i]:0;}\n'%k
s+='extern "C" PPCFunc* tw2_repair_function(unsigned i){static PPCFunc* a[]={'+''.join('&%s,'%n for n in added)+'};return i<%d?a[i]:nullptr;}\n'%k
open(out,'w').write(s); print(k,len(calls))
