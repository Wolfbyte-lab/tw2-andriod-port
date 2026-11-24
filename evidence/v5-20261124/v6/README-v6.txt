v5.1 (versionCode 6) evidence. Private. No game data or generated guest code here.
Run-2 on-device fatal: unregistered guest address 0x82F68530 (after graphics pipelines were created). Not gameplay.
Sweep (scan.py) finds unregistered constructed (lis+addi/ori) code addresses stored to memory, plus data-table pointers to unregistered code with registered neighbours. 14 hints added to v5b (56 total). Heuristic only: NOT complete; other missing entries may remain. Excluded interior labels stay excluded: 82956D20 829A6E90 829C3F40 829C4058.
Codegen comparison: 119,405 registered names vs 119,391 in my own rerun of v5b (14 added, 0 missing, 0 body differences). It is a rerun comparison, NOT against the originally shipped output.
Host differential: 132/132 repair functions clean at 400 random vectors, 0 mismatches. Scripted host model, not real execution; float edge cases only by random vectors.
ARM64 qemu harness: count=132, descriptor ok, tail-call cases pass (arm-run-output-v6.txt).
Java: LocalRepair set id tw2-repair-set-v6-132, count 132; launcher patch (repair button disables only when repair installed). Unit tests in java-tests-v6.txt; launcher not UI-tested on device.
APK: TW2-v5.1-signed.apk, package com.port.witcher2.owner5, versionCode 6, same signer cert SHA-256 BE:30:00:EB:...:1B:9A as v5. Only AndroidManifest, classes.dex and signature files differ from v5; native libs identical.
Phone repair duration is unknown; the 29.7 s seen in the earlier phone log was for the v5 set only and is not a promise for 132 functions.
