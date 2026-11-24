"""Build private matching SDK/component source, excluding game-derived output.

The generated game library itself is not rebuildable from this bundle without
owner-supplied exact XEX and private codegen. This bundle is not a rights grant.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tarfile

ROOT=Path(__file__).resolve().parent.parent

def tracked_tree(root):
    raw=subprocess.check_output(['git','-C',str(root),'ls-files','-z'],text=True)
    result=[]
    for name in raw.split('\0'):
        if not name:continue
        path=root/name
        if path.is_dir() and (path/'.git').exists():
            result.extend(tracked_tree(path))
        elif path.is_file():result.append(path)
    return result

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--sdk',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True)
    a=p.parse_args()
    if a.output.exists():p.error('New output required')
    source=tracked_tree(a.sdk)
    # Include new source added by the audited codegen patches if not git-tracked.
    for directory in ['src/codegen','include/rex/codegen']:
        source.extend(f for f in (a.sdk/directory).rglob('*') if f.is_file())
    entries={str(f.relative_to(a.sdk)):f for f in source}
    omitted=[]
    for n,f in list(entries.items()):
        with f.open('rb') as stream:magic=stream.read(4)
        if n.startswith('thirdparty/vulkan-loader/tests/framework/data/binaries/') or magic[:2]==b'MZ' or magic==b'\x7fELF':
            omitted.append(n);del entries[n]
    bad=[n for n in entries if n.lower().endswith(('.xex','.xexp','.iso','.dzip','.so','.o','.pch')) or n.startswith(('out/','.git/'))]
    if bad:raise RuntimeError('Unsafe source selection, inspect exclusions: '+str(bad[:8]))
    project={}
    for name in ['real-runtime','runtime-diagnostic','tools/sdk-patches']:
        for f in (ROOT/name).rglob('*'):
            if not f.is_file():continue
            parts=f.relative_to(ROOT).parts
            if any(x in {'__pycache__','target','aar-libs','classes','src/main'} for x in parts):continue
            if f.suffix in {'.pyc','.o','.so','.apk','.zip','.xz','.gz'}:continue
            project[str(f.relative_to(ROOT))]=f
    for name in ['tools/chunk_registration.py','tools/owner_codegen_manifest.py','docs/android-runtime-build.md']:
        project[name]=ROOT/name
    manifest={'sdk_head':subprocess.check_output(['git','-C',str(a.sdk),'rev-parse','HEAD'],text=True).strip(),
              'omitted_upstream_prebuilt_tools_and_test_binaries':omitted,
              'sdk_files':{n:hashlib.sha256(f.read_bytes()).hexdigest() for n,f in sorted(entries.items())},
              'project_files':{n:hashlib.sha256(f.read_bytes()).hexdigest() for n,f in sorted(project.items())},
              'original_or_generated_game_code_included':False,'native_binary_included':False,
              'rebuild_game_library_requires_private_exact_input':True}
    import io
    with tarfile.open(a.output,'w:gz') as tar:
        for n,f in sorted(entries.items()):tar.add(f,arcname='rex-android-sdk/'+n,recursive=False)
        for n,f in sorted(project.items()):tar.add(f,arcname='port-source/'+n,recursive=False)
        body=(json.dumps(manifest,indent=2)+'\n').encode();info=tarfile.TarInfo('SOURCE-MANIFEST.json');info.size=len(body);tar.addfile(info,io.BytesIO(body))
    print('Private SDK/component source:',a.output,'files',len(entries)+len(project),'bytes',a.output.stat().st_size)
    print('Game code/assets omitted. Not a standalone game-library rebuild or distribution rights approval.')
if __name__=='__main__':main()
