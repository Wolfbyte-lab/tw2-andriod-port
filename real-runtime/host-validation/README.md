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
