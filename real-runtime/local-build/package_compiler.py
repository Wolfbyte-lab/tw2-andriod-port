"""Internal prototype packer. No APK publication and no game-derived input.
Prepare from hash-verified official Termux packages and a matching patched SDK.
"""
import argparse,json,shutil,subprocess,hashlib,zipfile
from pathlib import Path


def copytree(source,dest):
    shutil.copytree(source,dest,dirs_exist_ok=True)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    for name in ['termux-prefix','ndk-platform-libs','sdk','sdk-generated','frontend','generic-launcher','patchelf','output','record']:
        p.add_argument('--'+name,type=Path,required=True)
    a=p.parse_args();out=a.output;native=out/'native';kit=out/'kit';native.mkdir(parents=True,exist_ok=True);kit.mkdir(exist_ok=True)
    source=Path(__file__).resolve().parent;termux=a.termux_prefix
    libs=['libLLVM.so','libclang-cpp.so','libc++_shared.so','libffi.so','libz.so.1','libzstd.so.1','libxml2.so.16','libiconv.so','liblzma.so.5','libandroid-glob.so']
    rename={x:x.split('.so')[0]+'.so' for x in libs};rename['libclang-cpp.so']='libtw2_clang_cpp.so'
    for name in libs:shutil.copyfile(termux/'lib'/name,native/rename[name])
    for old,new in [('clang-21','libtw2_clang_exec.so'),('lld','libtw2_lld_exec.so')]:shutil.copyfile(termux/'bin'/old,native/new)
    for old,new in [(a.frontend,'libtw2_codegen_exec.so'),(a.generic_launcher,'libtw2_owner_main.so')]:shutil.copyfile(old,native/new)
    for file in native.iterdir():
        file.chmod(0o755);subprocess.run([str(a.patchelf),'--set-rpath','$ORIGIN',str(file)],check=True)
        deps=subprocess.check_output([str(a.patchelf),'--print-needed',str(file)],text=True).splitlines()
        for name in deps:
            if name in rename and name!=rename[name]:subprocess.run([str(a.patchelf),'--replace-needed',name,rename[name],str(file)],check=True)
        # Bionic verifies version-needed entries against the actual SONAME too.
        if not file.name.endswith('_exec.so'):subprocess.run([str(a.patchelf),'--set-soname',file.name,str(file)],check=True)
    include=kit/'sysroot/include';copytree(termux/'include',include)
    for arch in ['x86_64-linux-android','i686-linux-android','arm-linux-androideabi','riscv64-linux-android']:
        shutil.rmtree(include/arch,ignore_errors=True)
    lib=kit/'sysroot/lib';lib.mkdir(exist_ok=True)
    for name in ['crtbegin_so.o','crtend_so.o','libunwind.a','libc.so','libm.so','libdl.so','liblog.so']:
        shutil.copyfile((termux/'lib'/name) if name.startswith('crt') or name=='libunwind.a' else (a.ndk_platform_libs/name),lib/name)
    clang=kit/'clang/21';copytree(termux/'lib/clang/21/include',clang/'include');builtins=clang/'lib/linux';builtins.mkdir(parents=True,exist_ok=True)
    shutil.copyfile(termux/'lib/clang/21/lib/linux/libclang_rt.builtins-aarch64-android.a',builtins/'libclang_rt.builtins-aarch64-android.a')
    for old,new in [('include','include'),('thirdparty/fmt/include','fmt'),('thirdparty/spdlog/include','spdlog'),('thirdparty/simde','simde')]:copytree(a.sdk/old,kit/'sdk'/new)
    copytree(a.sdk_generated,kit/'sdk/generated')
    plugin=kit/'plugin';plugin.mkdir(exist_ok=True)
    for name in ['plugin_api.h','plugin_shim.cpp']:shutil.copyfile(source/name,plugin/name)
    notices=out/'notices'
    for f in (termux/'share/doc').rglob('*'):
        if f.is_dir():continue
        original=f
        if f.is_symlink():
            link=f.readlink()
            original=termux/str(link).removeprefix('/data/data/com.termux/files/usr/') if link.is_absolute() else f.parent/link
        if not original.is_file():raise RuntimeError('Missing required notice source: '+str(f))
        dest=notices/'termux-doc'/f.relative_to(termux/'share/doc');dest.parent.mkdir(parents=True,exist_ok=True);shutil.copyfile(original,dest)
    shutil.copyfile(a.record,notices/'official-package-records.json')
    ledger={}
    for f in sorted(kit.rglob('*')):
        if f.is_file():ledger[str(f.relative_to(kit))]=hashlib.sha256(f.read_bytes()).hexdigest()
    ledger.pop('kit-files.json',None)
    (kit/'kit-files.json').write_text(json.dumps(ledger,indent=2)+'\n')
    archive=out/'local-build-kit.zip'
    with zipfile.ZipFile(archive,'w',zipfile.ZIP_DEFLATED,compresslevel=6) as z:
        for f in sorted(kit.rglob('*')):
            if f.is_file():z.write(f,str(f.relative_to(kit)))
    report={'kit_bytes':sum(f.stat().st_size for f in kit.rglob('*') if f.is_file()),'kit_zip_bytes':archive.stat().st_size,'native_bytes':sum(f.stat().st_size for f in native.iterdir()),'native_files':{f.name:hashlib.sha256(f.read_bytes()).hexdigest() for f in native.iterdir()},'source_review_complete':False,'phone_tested':False,'delivery_ready':False}
    (out/'packaging-checkpoint.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2))

if __name__=='__main__':main()
