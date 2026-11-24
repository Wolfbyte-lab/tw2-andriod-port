# Host-only XEX load check

load_only.cpp links against an installed Linux host SDK and calls tool-mode
Runtime::Setup with kernel initialization, then LoadXexImage, then Shutdown.
No generated game functions are linked. It never calls PrepareModuleLaunch,
Resume, dispatcher Execute, GPU or input. Success means host-side loading only.
It does not validate the separately compiled Android runtime or phone behavior.

run_load_only.py checks exact owner XEX SHA256, copies it into a temporary private
game directory, runs this harness with a30s timeout and writes a hash-bound report.
Original input is untouched; temporary copy is removed. Pass --xex, --harness,
--runtime and a new --report path. Use the actual library resolved by ldd for
--runtime, since its path is evidence only and does not change loader resolution.

The local run with installed SDK0.10 returned setup=0 and load=0, followed by
shutdown. That installed host library is not rebuilt from the Android-patched
SDK. No guest thread or game code was executed. No game data is stored here.

registry_load_only.cpp additionally links all private host-compiled generated
objects and uses Setup(PPCImageConfig). The recorded run returned setup0,
entry_registered1 and load0. It still starts no guest thread.

guest_start_probe.cpp is a separate bounded Linux-only probe. It blocks socket
creation and connect using a process seccomp filter before setup, refuses to
start if that filter fails, observes the real xstart wrapper, calls the generated
body, and exits after8s if still alive. Run only under an outer15s timeout with
core dumps disabled and private disposable game/user directories. It does not
supply GPU/input or full assets. It is not a playable or Android test.

The recorded run observed real generated xstart entry after successful registry,
XEX load and suspended-thread creation/resume. Missing game data reads included
data/names.pool, config files and staticshader.cache. Guest null-like access
faults followed, then an unregistered indirect target0x82D7D668 caused abort134.
These are host failures, not an Android diagnosis. Do not hide them or label this
as successful game execution. The wrapper's marker alone would be insufficient,
but subsequent real game file requests show the generated body ran beyond entry.

The missing indirect target is absent from the current function map. Its bytes
were checked against the exact XEX mapped by the host runtime, not a guessed PE
raw offset. An isolated codegen manifest with this owner-observed target emits
a real function. All generated partitions reorder, so the new output requires a complete
separate rebuild, not a single-function object replacement. Original15 branch hints and this runtime-observed callback
must retain distinct evidence. No foreign version address map was imported.

Recovered-target run: isolated regeneration with0x82D7D668 adds one registry
entry (119,738 total). All331 host objects compile and link. The8s probe then
reaches its planned stop without the earlier unregistered-target abort. A second
observing wrapper confirms one real invocation of the emitted function. Missing
data and null-like guest faults remain. Exit0 means forced planned stop only.
recovered_target_probe.cpp and runtime-target-hints.json preserve this evidence.
No game instructions are copied into the source repository; generated outputs
stay private. The separate Android rebuild now compiles all331 generated objects and all
four launcher objects against the new headers, with strict no-undefined link.
No Android execution is established; the old APK is retained unchanged.

Audio-backed follow-up: a signal observer traced a repeatable host-only null
dereference to AudioSystem::RegisterClient because this tool-mode harness had
no audio backend. Android ReXApp already configures SDL audio. Injecting the real
SDL backend removes that null dereference and exposes indirect thunk0x82D7D648.
Its exact mapped bytes are verified. Regeneration adds one pair (119,739 total);
331 host objects rebuild and an observing wrapper confirms actual invocation.
The next stop is a debug trap after audio-device initialization fails on the
installed host SDL, which lacks the requested dummy driver. Missing game data
remains. This does not establish the cause of the trap, working audio, usable
launch, or Android behavior. The two callback hints remain separate from the
original15 direct-branch hints. All331 Android plus four launcher objects also
rebuild and strictly link with both observed targets, without device execution.
