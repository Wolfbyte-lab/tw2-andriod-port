# Android API33 simulation, not phone or gameplay proof

Requires JDK17 and Maven3.9. Run `python3 prepare.py`, then `mvn -B test` here.
The preparation copies only the launcher/import checks and stubs GameActivity.
Downloads pinned Robolectric4.14.1, Android13 framework and test dependencies.
The tests never load native code, XEX or assets and never launch the actual game.
Generated/copied inputs and dependencies are ignored, do not commit them.

Checks initial disabled Start/Cancel, wrong/missing-XEX preflight, cancellation,
known/unknown provider size, synthetic three-byte file copy into private
staging, refusing cleanup outside its boundary, preventing overlapping cleanup, and
Android MotionEvent button/stick/cancel behavior with a captured SDL stub. Simulated providers do not
prove compatibility with a phone's document picker or real storage provider.
The launcher pixel test writes /downloads/tw2-launcher-robolectric-api33.png;
create /downloads if your environment does not have it, or change that output.
Native graphics mode uses Robolectric's Android rendering implementation.
The screenshot has been inspected for readable Arabic/English at393dp width,
no action bar and correct initial disabled buttons. This is not a phone capture.

Real-device import, lifecycle/process-death behavior, native SDL input and game
execution remain separate gates. Provider read errors and cancellation do not
modify original files. Never test cleanup with actual game or unrelated data.

Eleven tests passed on API33 in the recorded checkpoint. Overlay pixels also render
to /downloads/tw2-overlay-robolectric-api33.png and have been inspected.
