#!/bin/bash
# Builds regpeek.ko against the kernel the board runs: with the build
# directory of the soong kernel step and the prebuilt clang, as a module
# outside the tree (the tree's own modules are the codec ones).
#   tests/regpeek/build.sh
# Then: adb push regpeek.ko /data/local/tmp/; adb shell "su 0 sh -c 'mount -t debugfs none /sys/kernel/debug; insmod /data/local/tmp/regpeek.ko'"
top=${top:-$(cd "$(dirname "$0")/../../../../.." && pwd)}
here=$(cd "$(dirname "$0")" && pwd)
export PATH=$top/prebuilts/clang/host/linux-x86/clang-r596125/bin:$PATH
make -C $top/kernel/linux-6.18.67 \
     O=$top/out/target/product/rk3588s_fily_8pro/obj/ROCKCHIP/kernel/build \
     ARCH=arm64 LLVM=1 M=$here modules "$@"
