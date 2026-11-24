"""Prepare isolated Android simulated UI tests, never the native game runtime."""
from pathlib import Path
import shutil
import subprocess
import zipfile
root=Path(__file__).resolve().parents[2]
here=Path(__file__).resolve().parent
source=here/'src/main/java/com/port/witcher2/owner'
source.mkdir(parents=True,exist_ok=True)
for name in ['LauncherActivity.java','ImportChecks.java','TouchOverlay.java','LocalBuildEngine.java','LocalKitInstaller.java']:
    shutil.copyfile(root/'real-runtime/android/com/port/witcher2/owner'/name,source/name)
(source/'GameActivity.java').write_text('package com.port.witcher2.owner; public class GameActivity extends android.app.Activity {}\n')
sdl=here/'src/main/java/org/libsdl/app';sdl.mkdir(parents=True,exist_ok=True)
shutil.copyfile(root/'real-runtime/android/org/libsdl/app/Tw2TouchPad.java',sdl/'Tw2TouchPad.java')
shutil.copyfile(root/'tests/touch-pad/org/libsdl/app/SDLControllerManager.java',sdl/'SDLControllerManager.java')
shutil.copyfile(here/'stubs/org/libsdl/app/PadCapture.java',sdl/'PadCapture.java')
subprocess.run(['mvn','-B','dependency:go-offline'],cwd=here,check=True)
libs=here/'aar-libs';libs.mkdir(exist_ok=True)
for artifact,group,version in [('monitor','androidx/test','1.7.2'),('espresso-idling-resource','androidx/test/espresso','3.6.1')]:
    archive=Path.home()/'.m2/repository'/group/artifact/version/(artifact+'-'+version+'.aar')
    with zipfile.ZipFile(archive) as z:
        (libs/(artifact+'-'+version+'.jar')).write_bytes(z.read('classes.jar'))
