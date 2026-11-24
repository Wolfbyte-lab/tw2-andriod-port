"""Bounded incremental ARM64 compile of private generated game source.

Never uploads generated code or assets. Configure real-runtime CMake first to
obtain matching compiler flags, then run repeatedly until all objects complete.
"""
import argparse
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
        p.error('Budget must be1..300 seconds')
    a.output.mkdir(parents=True,exist_ok=True)
    compiler = a.ndk/'toolchains/llvm/prebuilt/linux-x86_64/bin/clang++'
    flags_text = a.flags_make.read_text()
    flags = []
    for key in ['CXX_DEFINES','CXX_INCLUDES']:
        flags += shlex.split(next(line.split(' = ',1)[1] for line in flags_text.splitlines() if line.startswith(key+' =')))
    base = [str(compiler),'--target=aarch64-none-linux-android31','-std=c++23','-O0','-g0','-fPIC','-DANDROID',*flags]
    source = [a.generated/'tw2_probe_init.cpp',*sorted(a.generated.glob('tw2_probe_recomp.*.cpp')),*sorted(a.chunks.glob('*.cpp'))]
    if len(source) != 331:
        p.error('Expected audited331-source set')
    pch = a.output/'tw2_probe.pch'
    newest_header = max(f.stat().st_mtime for f in a.generated.glob('*.h'))
    if not pch.exists() or pch.stat().st_mtime < newest_header or pch.stat().st_mtime < a.flags_make.stat().st_mtime:
        subprocess.run([*base,'-x','c++-header',str(a.generated/'tw2_probe_pch.h'),'-o',str(pch)],check=True,timeout=60)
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
    completed = sum((a.output/(src.name+'.o')).exists() for src in source)
    print('Completed',completed,'of',len(source), 'objects. Compile only, not gameplay.')


if __name__ == '__main__': main()
