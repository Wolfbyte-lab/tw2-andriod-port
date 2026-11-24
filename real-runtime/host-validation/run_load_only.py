"""Private host tool-mode load only, never starts a guest thread or GPU."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import shutil
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--xex',type=Path,required=True)
p.add_argument('--harness',type=Path,required=True)
p.add_argument('--runtime',type=Path,required=True)
p.add_argument('--report',type=Path,required=True)
a=p.parse_args()
expected='7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0'
if hashlib.sha256(a.xex.read_bytes()).hexdigest()!=expected:p.error('Exact owner input required')
if a.report.exists():p.error('New report required')
with tempfile.TemporaryDirectory(prefix='tw2-private-load-') as temp:
    root=Path(temp);game=root/'game';game.mkdir();user=root/'user';user.mkdir()
    shutil.copyfile(a.xex,game/'default.xex')
    result=subprocess.run([str(a.harness.resolve()),str(game),str(user)],capture_output=True,text=True,timeout=30)
    report={'input_sha256':expected,'host_runtime_sha256':hashlib.sha256(a.runtime.read_bytes()).hexdigest(),
            'harness_sha256':hashlib.sha256(a.harness.read_bytes()).hexdigest(),'returncode':result.returncode,
            'setup_success_marker':'setup=0' in result.stdout,'load_success_marker':'load=0;' in result.stdout,
            'module_prepared':False,'guest_thread_started':False,'android_or_phone_evidence':False,
            'scope':'Installed Linux host SDK tool-mode only, not Android runtime. No full game data or guest execution.'}
    a.report.write_text(json.dumps(report,indent=2)+'\n')
    print(result.stdout);print(result.stderr)
    if result.returncode:raise SystemExit(result.returncode)
