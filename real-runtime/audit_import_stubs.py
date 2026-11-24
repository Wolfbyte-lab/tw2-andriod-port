"""Compare generated direct import calls with explicit SDK stub exports.

Static source audit only, not a call graph or evidence that an import executes.
Exports implemented by functions can still be partial. No generated source
content is copied into this report; only imported symbol names and counts.
"""
import argparse
import json
from pathlib import Path
import re


def audit(generated,sdk):
    calls={}
    for path in generated.glob('*_recomp.*.cpp'):
        for name in re.findall(r'\b(__imp__\w+)\(ctx, base\)',path.read_text()):
            calls[name]=calls.get(name,0)+1
    stubs={};implemented={}
    for path in (sdk/'src').rglob('*.cpp'):
        text=path.read_text(errors='replace')
        for name in re.findall(r'REX_EXPORT_STUB(?:_RETURN)?\((__imp__\w+)[,)]',text):
            stubs[name]=str(path.relative_to(sdk))
        for name in re.findall(r'(?:REX_EXPORT\((__imp__\w+),|REX_HOOK_RAW\((__imp__\w+)\))',text):
            name=name[0] or name[1]
            implemented[name]=str(path.relative_to(sdk))
    return {'distinct_generated_direct_imports':len(calls),
            'explicit_stub_exports':[{'name':name,'sdk_source':stubs[name],'generated_call_sites':calls[name]}
                                     for name in sorted(calls.keys()&stubs.keys())],
            'unclassified_imports':sorted(calls.keys()-stubs.keys()-implemented.keys()),
            'scope':'Static direct imports only. No proof paths execute. Function exports may also contain partial behavior.',
            'game_executed':False}

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--generated',type=Path,required=True);p.add_argument('--sdk',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True);a=p.parse_args()
    if a.output.exists():p.error('New report path required')
    result=audit(a.generated,a.sdk)
    a.output.write_text(json.dumps(result,indent=2)+'\n')
    print('Distinct direct imports:',result['distinct_generated_direct_imports'])
    print('Explicit stub exports:',len(result['explicit_stub_exports']))
    print('Unclassified:',len(result['unclassified_imports']))
    print(result['scope'])
