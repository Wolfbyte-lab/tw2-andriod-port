"""Bounded incremental ARM64 compile of private generated game source.

Never uploads generated code or assets. Configure real-runtime CMake first to
obtain matching compiler flags, then run repeatedly until all objects complete.
"""
import argparse
import hashlib
import json
import re
from pathlib import Path
import shlex
import subprocess
import time


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--ndk',type=Path,required=True)
    p.add_argument('--generated',type=Path,required=True)
    p.add_argument('--chunks',type=Path,required=True)
    p.add_argument('--flags-make',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True)
    p.add_argument('--budget-seconds',type=int,default=50)
    a = p.parse_args()
    if a.budget_seconds < 1 or a.budget_seconds > 300:
        p.error('Budget must be 1..300 seconds')
    a.output.mkdir(parents=True,exist_ok=True)
    compiler = a.ndk/'toolchains/llvm/prebuilt/linux-x86_64/bin/clang++'
    flags_text = a.flags_make.read_text()
    flags = []
    for key in ['CXX_DEFINES','CXX_INCLUDES']:
        flags += shlex.split(next(line.split(' = ',1)[1] for line in flags_text.splitlines() if line.startswith(key+' =')))
    base = [str(compiler),'--target=aarch64-none-linux-android31','-std=c++23','-O0','-g0','-fPIC','-DANDROID',*flags]
    source = [a.generated/'tw2_probe_init.cpp',*sorted(a.generated.glob('tw2_probe_recomp.*.cpp')),*sorted(a.chunks.glob('*.cpp'))]
    expected_generated={'tw2_probe_init.cpp'}|{f'tw2_probe_recomp.{i}.cpp' for i in range(269)}
    generated_names={f.name for f in source if f.parent==a.generated}
    if len(source) != 331 or generated_names!=expected_generated:
        p.error('Expected audited 331-source set with 269 exact numbered partitions')
    numbered=[];dispatch=[]
    for path in a.chunks.glob('*.cpp'):
        match=re.fullmatch(r'tw2_(?:probe_register_chunk_|register_)([0-9]+)\.cpp',path.name)
        if match:numbered.append(int(match.group(1)))
        elif path.name in {'tw2_probe_register_dispatch.cpp','tw2_register_dispatch.cpp'}:dispatch.append(path)
    if sorted(numbered)!=list(range(60)) or len(dispatch)!=1:
        p.error('Expected exact 60 chunk indices and one dispatcher')
    pch = a.output/'tw2_probe.pch'
    newest_header = max(f.stat().st_mtime for f in a.generated.glob('*.h'))
    signature=hashlib.sha256((json.dumps(base)+str(compiler.stat().st_mtime_ns)+Path(__file__).read_text()).encode()).hexdigest()
    stamp=a.output/'compile-signature.txt'
    changed=not stamp.exists() or stamp.read_text()!=signature
    dependencies=a.output/'tw2_probe.pch.d'
    dependency_changed=False
    if pch.exists() and dependencies.exists():
        items=shlex.split(dependencies.read_text().replace('\\\n',' ').split(':',1)[1])
        dependency_changed=any(not Path(item).exists() or Path(item).stat().st_mtime>pch.stat().st_mtime for item in items)
    elif pch.exists(): dependency_changed=True
    if changed or dependency_changed or not pch.exists() or pch.stat().st_mtime < newest_header or pch.stat().st_mtime < a.flags_make.stat().st_mtime:
        pending=pch.with_suffix('.pending')
        try:
            subprocess.run([*base,'-MD','-MF',str(dependencies),'-x','c++-header',str(a.generated/'tw2_probe_pch.h'),'-o',str(pending)],check=True,timeout=60)
            pending.replace(pch)
            stamp.write_text(signature)
        finally:
            pending.unlink(missing_ok=True)
    started = time.monotonic()
    for src in source:
        obj = a.output/(src.name+'.o')
        if obj.exists() and obj.stat().st_size and obj.stat().st_mtime > max(src.stat().st_mtime,pch.stat().st_mtime):
            continue
        temporary = obj.with_suffix('.pending')
        print('Compile',src.name,flush=True)
        try:
            subprocess.run([*base,'-include-pch',str(pch),'-c',str(src),'-o',str(temporary)],check=True,timeout=60)
            temporary.replace(obj)
        finally:
            temporary.unlink(missing_ok=True)
        if time.monotonic()-started >= a.budget_seconds:
            break
    completed = sum((a.output/(src.name+'.o')).exists() and (a.output/(src.name+'.o')).stat().st_mtime>max(src.stat().st_mtime,pch.stat().st_mtime) for src in source)
    print('Completed',completed,'of',len(source), 'objects. Compile only, not gameplay.')


if __name__ == '__main__': main()
