#!/bin/bash
# Builds pmres.ko against the kernel the board runs, as a module outside the
# tree (see pmres.c).  Then:
#   adb shell "su 0 sh -c 'insmod /data/local/tmp/pmres.ko names=fdcb7f00.iommu,fdcb0000.isp; rmmod pmres; dmesg | tail -5'"
top=${top:-$(cd "$(dirname "$0")/../../../../.." && pwd)}
here=$(cd "$(dirname "$0")" && pwd)
export PATH=$(ls -d $top/prebuilts/clang/host/linux-x86/clang-r*/bin | sort -V | tail -1):$PATH
make -C $top/kernel/linux-6.18.67 \
     O=$top/out/target/product/rk3588s_fily_8pro/obj/ROCKCHIP/kernel/build \
     ARCH=arm64 LLVM=1 M=$here modules "$@"
