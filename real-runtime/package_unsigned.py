"""Package a PRIVATE unsigned experimental runtime APK, never a release claim.

Includes local generated native game library, so output must not be committed
or shared without separately checking distribution/source obligations.
No game assets or original executable are bundled.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import zipfile
import struct
import hashlib
import json

ROOT=Path(__file__).resolve().parent
LIBS=['libtw2_owner_main.so','librexruntime.so','librexgpu-xenos.so','libSDL3.so','libmspack.so','liblibavcodec.so','liblibavutil.so']

def run(*args): subprocess.run([str(x) for x in args],check=True)

def verify(path):
    with zipfile.ZipFile(path) as z:
        assert z.testzip() is None
        names=z.namelist();assert len(names)==len(set(names))
        assert {Path(n).name for n in names if n.startswith('lib/arm64-v8a/')}==set(LIBS)
        assert 'classes.dex' in names and 'AndroidManifest.xml' in names
        assert not any(n.lower().endswith(('.xex','.xexp','.dzip','.iso')) for n in names)
        assert len([n for n in names if n.startswith('assets/notices/')])>=18
        for name in LIBS:
            header=z.read('lib/arm64-v8a/'+name)[:20]
            assert header[:6]==b'\x7fELF\x02\x01'
            assert struct.unpack_from('<HH',header,16)==(3,183), 'Native library must be AArch64 ET_DYN'
        if 'resources.arsc' in names:
            info=z.getinfo('resources.arsc');assert info.compress_type==zipfile.ZIP_STORED
            with Path(path).open('rb') as f:
                f.seek(info.header_offset);header=f.read(30)
            a,b=struct.unpack_from('<HH',header,26)
            assert (info.header_offset+30+a+b)%4==0

def main():
    p=argparse.ArgumentParser(description=__doc__)
    for name in ['build-tools','android-jar','jdk','sdk-libs','app-lib','strip-tool','output']:
        p.add_argument('--'+name,type=Path,required=True)
    a=p.parse_args()
    if a.output.exists():p.error('New output directory required')
    libs=[a.app_lib]+[a.sdk_libs/n for n in LIBS[1:]]
    if a.app_lib.name!=LIBS[0]:p.error('Exact app library filename required')
    notices=ROOT.parent/'runtime-diagnostic/notices'
    for f in [*libs,a.android_jar,a.jdk/'bin/javac',a.build_tools/'aapt2',a.strip_tool]:
        if not f.is_file():p.error('Missing input '+str(f))
    if not notices.is_dir():p.error('Third-party notices missing')
    a.output=a.output.resolve()
    for d in ['classes','gen','dex','libs']:(a.output/d).mkdir(parents=True,exist_ok=False)
    run(a.build_tools/'aapt2','link','-I',a.android_jar,'--manifest',ROOT/'android/AndroidManifest.xml','--java',a.output/'gen','-o',a.output/'base.apk')
    java=sorted((ROOT/'android').rglob('*.java'))+sorted((ROOT.parent/'runtime-diagnostic/android/org/libsdl/app').glob('*.java'))
    run(a.jdk/'bin/javac','-encoding','UTF-8','-source','11','-target','11','-classpath',a.android_jar,'-d',a.output/'classes',*java)
    run(a.jdk/'bin/java','-cp',a.build_tools/'lib/d8.jar','com.android.tools.r8.D8','--min-api','31','--lib',a.android_jar,'--output',a.output/'dex',*sorted((a.output/'classes').rglob('*.class')))
    shutil.copyfile(a.output/'base.apk',a.output/'unsigned.apk')
    with zipfile.ZipFile(a.output/'unsigned.apk','a',compression=zipfile.ZIP_DEFLATED) as z:
        z.write(a.output/'dex/classes.dex','classes.dex')
        for f in libs:
            target=a.output/'libs'/f.name;shutil.copyfile(f,target);run(a.strip_tool,'--strip-debug',target)
            if target.read_bytes()[:5]!=b'\x7fELF\x02':raise RuntimeError('Not ELF64')
            z.write(target,'lib/arm64-v8a/'+f.name)
        notice_files={str(f.relative_to(notices)):f for f in notices.rglob('*') if f.is_file()}
        notice_files.update({str(f.relative_to(ROOT/'notices')):f for f in (ROOT/'notices').rglob('*') if f.is_file()})
        for name,f in sorted(notice_files.items()):z.write(f,'assets/notices/'+name)
    final=a.output/'TW2-experimental-private-unsigned.apk'
    run(a.build_tools/'zipalign','-f','-p','4',a.output/'unsigned.apk',final)
    verify(final)
    manifest={'unsigned_apk_sha256':hashlib.sha256(final.read_bytes()).hexdigest(),'bytes':final.stat().st_size,'native_inputs':{f.name:hashlib.sha256(f.read_bytes()).hexdigest() for f in libs},'game_assets_bundled':False,'signed':False,'device_tested':False,'game_executed':False}
    (a.output/'private-build-manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    print('PRIVATE UNSIGNED package verified:',final)
    print('Not signed, not installed, no phone or gameplay verification. Do not distribute without source/license review.')

if __name__=='__main__':main()
