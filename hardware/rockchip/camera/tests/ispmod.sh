#!/bin/bash
# The ISP driver as a module for a running board, to test a driver change
# without a boot image.  The module's platform driver carries another name
# than the built-in one (rkisp3-m; the name is an #ifndef macro for this), so
# it binds the built-in driver's devices once those are unbound; the nodes
# and the media devices are the same.  The module has to be built against
# the kernel the board runs (CONFIG_MODVERSIONS): build again after a new
# boot image was flashed.  The sources are linked from the extracted tree,
# so edit them there.
#
# It needs a kernel whose capture driver exports what the ISP driver uses
# (rk_vicap_get and the others: every image after boot-1844).  The capture
# driver itself cannot be replaced by a module on such a kernel (it would
# export the same symbols as vmlinux), so it stays.
#
#   tests/ispmod.sh            build, push, replace the built-in ISP driver
#   tests/ispmod.sh isp        build, push, and swap the module for the one
#                              that is loaded (the capture driver stays)
#   tests/ispmod.sh build      build and push, change nothing
#   tests/ispmod.sh load       replace the built-in driver by the module
#                              pushed last
#   tests/ispmod.sh unload     rmmod the module and bind the built-in driver
#                              again
#
# Nothing may hold a camera node while the driver changes (stop the camera
# HAL first).  The module lives on until a reboot.
# MODPARAMS="trace=0 slack_mb=4" goes to the module's insmod.
top=${top:-$(cd "$(dirname "$0")/../../../.." && pwd)}
mode=${1:-all}
src=$top/kernel/linux-6.18.67/drivers/media/platform/rockchip
build=$top/out/target/product/rk3588s_fily_8pro/obj/ROCKCHIP/kernel/build
work=$top/out/isp-mod
clang=$(ls -d $top/prebuilts/clang/host/linux-x86/clang-r*/bin | sort -V | tail -1)
board=/data/local/tmp

# A module directory of links to the sources and a Makefile.
link() {  # link DIR FILE...
    local dir=$work/$1
    rm -rf $dir
    mkdir -p $dir
    shift
    ln -sf "$@" $dir/
}
mkmk() {  # the module's make; a failed one is an error (nothing stale is pushed)
    local log=$work/$1.build.log
    local extra=

    # The ISP module uses what the capture driver exports.  On a kernel
    # without that in its symbol versions (boot-1844 and earlier) a capture
    # module built for that kernel supplies them from out/isp-mod/cam/.
    [[ -f $work/cam/Module.symvers ]] && extra="KBUILD_EXTRA_SYMBOLS=$work/cam/Module.symvers"
    if ! PATH=$clang:$PATH make -C $top/kernel/linux-6.18.67 O=$build ARCH=arm64 LLVM=1 \
            $extra M=$work/$1 modules > $log 2>&1; then
        grep -E "ERROR|error:|warning:" $log | head -30
        return 1
    fi
}

if [[ $mode == build || $mode == all || $mode == isp ]]; then
    [[ -f $src/cam/rk_vicap.c && -d $src/rkisp3 ]] || { echo "no extracted kernel tree at $src" >&2; exit 1; }
    mkdir -p $work
    # The ISP includes the capture header as ../cam/rk_cam.h.
    link isp/cam $src/cam/rk_cam.h
    link isp/rkisp3 $src/rkisp3/*.h $src/rkisp3/*.c
    cat > $work/isp/Makefile <<'EOF'
obj-m := rkisp3m.o
rkisp3m-y := rkisp3/rkisp3-dev.o rkisp3/rkisp3-isp.o rkisp3/rkisp3-params.o \
	rkisp3/rkisp3-capture.o
ccflags-y += -DRKISP3_DRIVER_NAME='"rkisp3-m"'
EOF
    mkmk isp || exit 1
    [[ -f $work/isp/rkisp3m.ko ]] || { echo "no ISP module" >&2; exit 1; }
    adb push $work/isp/rkisp3m.ko $board/ >/dev/null || exit 1
    echo "pushed $(ls --time-style=+%H:%M:%S -l $work/isp/rkisp3m.ko | awk '{print $6, $7}')"
fi

root() { adb shell "su 0 sh -c '$1'" 2>&1 | tr -d '\r' | sed '/^$/d'; return "${PIPESTATUS[0]}"; }
bind_builtin() {
    root "echo fdcb0000.isp > /sys/bus/platform/drivers/rkisp3/bind; \
          echo fdcc0000.isp > /sys/bus/platform/drivers/rkisp3/bind" >/dev/null
}
report() {
    root "ls /sys/bus/platform/drivers/rkisp3-m/ 2>&1 | tr '\n' ' '"
    echo
    adb shell 'su 0 dmesg' | tr -d '\r' | grep -iE "rkisp3|ov8858|gc5035" | tail -8 | cut -c1-170
}

case $mode in
build) exit 0 ;;
isp)
    if ! root "lsmod | grep -q '^rkisp3m '"; then
        echo "the ISP module is not loaded: '$0' first" >&2
        exit 1
    fi
    root "rmmod rkisp3m && insmod $board/rkisp3m.ko ${MODPARAMS:-}" || exit 1
    sleep 1
    report
    ;;
load|all)
    if root "lsmod | grep -q '^rkisp3m '"; then
        root "rmmod rkisp3m" || exit 1
    fi
    # The users of a provider go first.
    for d in fdcb0000.isp fdcc0000.isp; do
        root "if [ -e /sys/bus/platform/drivers/rkisp3/$d ]; then echo $d > /sys/bus/platform/drivers/rkisp3/unbind; fi" || exit 1
    done
    sleep 1
    if ! root "insmod $board/rkisp3m.ko ${MODPARAMS:-}"; then
        echo "insmod failed: binding the built-in driver again" >&2
        bind_builtin
        exit 1
    fi
    sleep 1
    report
    ;;
unload)
    root "rmmod rkisp3m" || exit 1
    bind_builtin
    echo "the built-in driver is bound again"
    ;;
*) echo "usage: $0 [build|isp|load|unload]" >&2; exit 1 ;;
esac
