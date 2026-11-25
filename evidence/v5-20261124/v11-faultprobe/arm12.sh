#!/bin/bash
Q=~/q/root/usr/bin/qemu-aarch64-static; L=$HOME/rel/apk/lib/arm64-v8a; K=$HOME/kit; G=$HOME/gen5/out_v8; cd ~/rep12
run(){ $Q -L ~/rootfs -E TMPDIR=$HOME/rep12 -E LD_LIBRARY_PATH=$L:/system/lib64:$HOME/rep12/stub "$@"; }
CF="-fintegrated-cc1 --target=aarch64-linux-android31 -std=c++23 -O0 -g0 -fPIC -DANDROID -DSPDLOG_FMT_EXTERNAL --sysroot=$K/sysroot -resource-dir=$K/clang/21 -isystem $K/sysroot/include/c++/v1 -isystem $K/sysroot/include/aarch64-linux-android -isystem $K/sdk/include -isystem $K/sdk/generated -isystem $K/sdk/fmt -isystem $K/sdk/spdlog -isystem $K/sdk/simde -I$G -I$HOME/rep12"
run $L/libtw2_clang_exec.so $CF -c arm_probe.cpp -o arm_probe.o > arm12.log 2>&1; echo "cc $?" >> arm12.log
run $L/libtw2_lld_exec.so -flavor gnu -shared -soname libharness12.so $K/sysroot/lib/crtbegin_so.o arm_probe.o -L$L -lrexruntime -lc++_shared $K/clang/21/lib/linux/libclang_rt.builtins-aarch64-android.a -L$K/sysroot/lib $K/sysroot/lib/libunwind.a -lc -lm -ldl $K/sysroot/lib/crtend_so.o -o libharness12.so >> arm12.log 2>&1; echo "ld $?" >> arm12.log
run -E LD_PRELOAD=$PWD/libharness12.so -E HARNESS_PROBE=1 $L/libtw2_codegen_exec.so > arm12.out 2>&1; echo "run $?" >> arm12.out
