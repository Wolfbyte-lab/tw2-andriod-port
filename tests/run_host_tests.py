"""Host-only bridge contract tests. No Android build or game execution is implied."""
from pathlib import Path
import os, re, subprocess, tempfile
root=Path(__file__).resolve().parents[1]
java=(root/'android/src/com/port/witcher2/MainActivity.java').read_text()
cpp=(root/'src/android_bridge.cpp').read_text()
# Check every implemented Java native method against JNI argument count/order.
# These are the current Java primitive types and Android Surface mapping.
types={'Surface':'jobject', 'int':'jint', 'float':'jfloat'}
for name, args in re.findall(r'public native \w+ (\w+)\(([^)]*)\)', java):
    match=re.search(r'Java_com_port_witcher2_MainActivity_'+name+r'\s*\((.*?)\)\s*\{',cpp,re.S)
    if not match:
        assert name=='verifyDisc1Assets', f'Missing JNI implementation: {name}'
        continue # Existing unused declaration, not changed by this patch.
    actual=[p.strip().split()[0] for p in match.group(1).split(',')][2:]
    expected=[types[p.strip().split()[0]] for p in args.split(',') if p.strip()]
    assert actual==expected,(name,actual,expected)
with tempfile.TemporaryDirectory() as tmp:
    binary=Path(tmp)/'bridge_test'
    subprocess.run([os.environ.get('CXX','g++'),'-std=c++20','-Wall','-Wextra','-Werror',
        '-I'+str(root/'tests/host-stubs'),'-I'+str(root/'src'),
        str(root/'src/android_bridge.cpp'),str(root/'tests/bridge_host_test.cpp'),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True)
print('PASS: implemented JNI signatures match Java; failed loads do not boot; LT/RT reach HLE.')

with tempfile.TemporaryDirectory() as tmp:
    binary=Path(tmp)/'loader_test'
    subprocess.run([os.environ.get('CXX','g++'),'-std=c++20','-Wall','-Wextra','-Werror',
        '-I'+str(root/'tests/host-stubs'),'-I'+str(root/'src'),
        str(root/'src/xex_loader.cpp'),str(root/'tests/loader_host_test.cpp'),'-o',str(binary)],check=True)
    subprocess.run([str(binary),str(Path(tmp)/'synthetic.xex')],check=True)
print('PASS: failed image unpacking stays retryable and cannot call HLE/boot hooks.')
