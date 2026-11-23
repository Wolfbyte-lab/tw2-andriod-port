"""Package an UNSIGNED, game-free runtime diagnostic APK from built libraries.

Signing and device verification are separate steps. This never touches the game
APK, credentials, XEX input, accounts, or Android security settings.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import zipfile
from verify_apk import verify

ROOT = Path(__file__).resolve().parent


def run(*args):
    subprocess.run([str(a) for a in args], check=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--build-tools', type=Path, required=True)
    p.add_argument('--android-jar', type=Path, required=True)
    p.add_argument('--jdk', type=Path, required=True)
    p.add_argument('--sdk', type=Path, required=True)
    p.add_argument('--diagnostic-lib', type=Path, required=True)
    p.add_argument('--strip-tool', type=Path, help='Optional llvm-strip; strips debug data before packaging')
    p.add_argument('--output', type=Path, required=True, help='New empty output directory')
    a = p.parse_args()
    a.output = a.output.resolve()
    if a.output.exists():
        p.error('Output directory must not exist; no stale build reuse')
    libs = [a.diagnostic_lib, a.sdk/'out/linux-arm64/librexruntime.so',
            a.sdk/'out/linux-arm64/libSDL3.so', a.sdk/'out/linux-arm64/libmspack.so',
            a.sdk/'out/linux-arm64/liblibavcodec.so', a.sdk/'out/linux-arm64/liblibavutil.so']
    for f in libs + [a.android_jar, a.jdk/'bin/javac', a.build_tools/'aapt2']:
        if not f.is_file(): p.error('Missing required input: '+str(f))
    a.output.mkdir(parents=True)
    for d in ['gen', 'classes', 'dex', 'stage/lib/arm64-v8a']:
        (a.output/d).mkdir(parents=True)
    run(a.build_tools/'aapt2', 'link', '-I', a.android_jar, '--manifest',
        ROOT/'android/AndroidManifest.xml', '--java', a.output/'gen', '-o', a.output/'base.apk')
    run(a.jdk/'bin/javac', '-source', '11', '-target', '11', '-classpath', a.android_jar,
        '-d', a.output/'classes', *sorted((ROOT/'android').rglob('*.java')))
    # Invoke D8 through java directly so no ambient JAVA_HOME is needed.
    run(a.jdk/'bin/java', '-cp', a.build_tools/'lib/d8.jar', 'com.android.tools.r8.D8',
        '--lib', a.android_jar, '--output', a.output/'dex',
        *sorted((a.output/'classes').rglob('*.class')))
    if not (ROOT/'notices').is_dir(): p.error('Missing third-party notices')
    unsigned = a.output/'unsigned.apk'
    shutil.copy2(a.output/'base.apk', unsigned)
    with zipfile.ZipFile(unsigned, 'a', compression=zipfile.ZIP_DEFLATED) as apk:
        apk.write(a.output/'dex/classes.dex', 'classes.dex')
        for lib in libs:
            packaged = lib
            if a.strip_tool:
                packaged = a.output/'stage/lib/arm64-v8a'/lib.name
                shutil.copy2(lib, packaged)
                run(a.strip_tool, '--strip-debug', packaged)
            apk.write(packaged, 'lib/arm64-v8a/'+lib.name)
        for notice in (ROOT/'notices').rglob('*'):
            if notice.is_file(): apk.write(notice, 'assets/notices/'+str(notice.relative_to(ROOT/'notices')))
    run(a.build_tools/'zipalign', '-f', '-p', '4', unsigned, a.output/'TW2-runtime-check-unsigned.apk')
    verify(a.output/'TW2-runtime-check-unsigned.apk')
    print('Unsigned package only. Add required third-party notices, sign securely, then inspect and device-test before delivery.')


if __name__ == '__main__':
    main()
