#!/bin/bash
Q=~/q/root/usr/bin/qemu-aarch64-static; L=$HOME/rel/apk/lib/arm64-v8a; K=$HOME/kit; G=$HOME/gen5/out_v8; cd ~/rep11
run(){ $Q -L ~/rootfs -E TMPDIR=$HOME/rep11 -E LD_LIBRARY_PATH=$L:/system/lib64:$HOME/rep11/stub "$@"; }
run $L/libtw2_clang_exec.so -fintegrated-cc1 --target=aarch64-linux-android31 -std=c++23 -O0 -g0 -fPIC -DANDROID -DSPDLOG_FMT_EXTERNAL --sysroot=$K/sysroot -resource-dir=$K/clang/21 -isystem $K/sysroot/include/c++/v1 -isystem $K/sysroot/include/aarch64-linux-android -isystem $K/sdk/include -isystem $K/sdk/generated -isystem $K/sdk/fmt -isystem $K/sdk/spdlog -isystem $K/sdk/simde -I$G -I$HOME/rep11 -c repair10.cpp -o repair10.o > arm11.log 2>&1
echo "cc-repair $?" >> arm11.log
run $L/libtw2_lld_exec.so -flavor gnu -shared -soname libtw2_local_repair.so $K/sysroot/lib/crtbegin_so.o repair10.o -L$L -lrexruntime -lc++_shared $K/clang/21/lib/linux/libclang_rt.builtins-aarch64-android.a -L$K/sysroot/lib $K/sysroot/lib/libunwind.a -lc -lm -ldl $K/sysroot/lib/crtend_so.o -o libtw2_local_repair.so >> arm11.log 2>&1
echo "ld-repair $?" >> arm11.log
run $L/libtw2_clang_exec.so -fintegrated-cc1 --target=aarch64-linux-android31 -std=c++23 -O0 -g0 -fPIC -DANDROID -DSPDLOG_FMT_EXTERNAL --sysroot=$K/sysroot -resource-dir=$K/clang/21 -isystem $K/sysroot/include/c++/v1 -isystem $K/sysroot/include/aarch64-linux-android -isystem $K/sdk/include -isystem $K/sdk/generated -isystem $K/sdk/fmt -isystem $K/sdk/spdlog -isystem $K/sdk/simde -I$G -I$HOME/rep11 -c arm_interp.cpp -o arm_interp.o >> arm11.log 2>&1
echo "cc $?" >> arm11.log
run $L/libtw2_lld_exec.so -flavor gnu -shared -soname libharness11.so $K/sysroot/lib/crtbegin_so.o arm_interp.o -L$L -lrexruntime -lc++_shared $K/clang/21/lib/linux/libclang_rt.builtins-aarch64-android.a -L$K/sysroot/lib $K/sysroot/lib/libunwind.a -lc -lm -ldl $K/sysroot/lib/crtend_so.o -o libharness11.so >> arm11.log 2>&1
echo "ld $?" >> arm11.log
for n in liblog libandroid libOpenSLES; do [ -f stub/$n.so ] || echo missing $n >> arm11.log; done
TW2_N=${1:-64} TW2_IMAGE=/tmp/e/phone-target-82472828/runtime-image.bin HARNESS_SO=$PWD/libtw2_local_repair.so run -E TW2_N=${1:-64} -E TW2_IMAGE=/tmp/e/phone-target-82472828/runtime-image.bin -E LD_PRELOAD=$PWD/libharness11.so -E HARNESS_SO=$PWD/libtw2_local_repair.so $L/libtw2_codegen_exec.so > arm11.out 2>&1
echo "run $?" >> arm11.out
echo done > arm11.done
