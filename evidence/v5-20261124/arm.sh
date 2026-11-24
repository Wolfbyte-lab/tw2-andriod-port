#!/bin/bash
Q=~/q/root/usr/bin/qemu-aarch64-static; L=$HOME/rel/apk/lib/arm64-v8a; K=$HOME/kit; G=$HOME/gen5/out_v5b; cd ~/rep
run(){ $Q -L ~/rootfs -E TMPDIR=$HOME/rep -E LD_LIBRARY_PATH=$L:/system/lib64:$HOME/rep/stub "$@"; }
run $L/libtw2_clang_exec.so -fintegrated-cc1 --target=aarch64-linux-android31 -std=c++23 -O0 -g0 -fPIC -DANDROID -DSPDLOG_FMT_EXTERNAL --sysroot=$K/sysroot -resource-dir=$K/clang/21 -isystem $K/sysroot/include/c++/v1 -isystem $K/sysroot/include/aarch64-linux-android -isystem $K/sdk/include -isystem $K/sdk/generated -isystem $K/sdk/fmt -isystem $K/sdk/spdlog -isystem $K/sdk/simde -I$G -c arm_harness.cpp -o arm_harness.o > arm.log 2>&1
echo "cc $?" >> arm.log
run $L/libtw2_lld_exec.so -flavor gnu -shared -soname libharness.so $K/sysroot/lib/crtbegin_so.o arm_harness.o -L$L -lrexruntime -lc++_shared $K/clang/21/lib/linux/libclang_rt.builtins-aarch64-android.a -L$K/sysroot/lib $K/sysroot/lib/libunwind.a -lc -lm -ldl $K/sysroot/lib/crtend_so.o -o libharness.so >> arm.log 2>&1
echo "ld $?" >> arm.log
for n in liblog libandroid libOpenSLES; do run $L/libtw2_clang_exec.so -fintegrated-cc1 --target=aarch64-linux-android31 -x c -O0 -fPIC --sysroot=$K/sysroot -resource-dir=$K/clang/21 -isystem $K/sysroot/include -isystem $K/sysroot/include/aarch64-linux-android -c stub/$n.c -o stub/$n.o >> arm.log 2>&1; run $L/libtw2_lld_exec.so -flavor gnu -shared -soname $n.so $K/sysroot/lib/crtbegin_so.o stub/$n.o $K/sysroot/lib/crtend_so.o -o stub/$n.so >> arm.log 2>&1; done
HARNESS_SO=$PWD/libtw2_local_repair.so run -E LD_PRELOAD=$PWD/libharness.so -E HARNESS_SO=$PWD/libtw2_local_repair.so $L/libtw2_codegen_exec.so > arm.out 2>&1
echo "run $?" >> arm.out
echo done > arm.done
