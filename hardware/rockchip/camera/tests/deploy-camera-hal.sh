#!/bin/bash
# Builds the camera provider HAL and puts it on the board without flashing:
# the new binary is pushed to /data/local/tmp and bind-mounted over the
# vendor copy in init's mount namespace, then the service is restarted.
# The mount lasts until reboot; the camera app is stopped before, so that
# its next start goes through the new HAL.
#
#   tests/deploy-camera-hal.sh [TAG]      TAG names the pushed directory
#   build=0                               skip the build
#   jobs=8                                build parallelism (the host has no swap)
top=${top:-$(cd "$(dirname "$0")/../../../.." && pwd)}
work=${work:-/tmp/rockchip-camera-deploy}
board=/data/local/tmp/rockchip-camera-hal
tag=${1:-$(date +%H%M%S)}
jobs=${jobs:-8}
binary=android.hardware.camera.provider-service.rockchip
service=vendor.camera-provider-rockchip
mkdir -p "$work"
if [[ ${build:-1} == 1 ]]; then
    # The build runs in the foreground: start a long one through
    # systemd-run --user, it does not survive a restart of the terminal.
    if ! (cd "$top" && bash -c "source build/envsetup.sh &&
            lunch lineage_rk3588s_fily_8pro-cp2a-userdebug >/dev/null &&
            m -j$jobs $binary") > "$work/build.log" 2>&1; then
        grep -E 'error:|warning:' "$work/build.log" | head -8
        tail -1 "$work/build.log"
        exit 1
    fi
    tail -1 "$work/build.log"
fi
adb shell "su 0 sh -c 'mkdir -p $board/$tag'"
adb push "$top/out/target/product/rk3588s_fily_8pro/vendor/bin/hw/$binary" "$board/$tag/" > /dev/null || exit 1
# An earlier deploy's bind mount goes first: stacked ones on the same file
# kept the HAL from loading the gralloc mapper (2026-12-20).
adb shell "su 0 sh -c 'stop $service; n=0; while grep -q \" /vendor/bin/hw/$binary \" /proc/mounts && [ \$n -lt 40 ]; do umount /vendor/bin/hw/$binary; n=\$((n+1)); done'"
adb shell "su 0 sh -c 'am force-stop org.lineageos.aperture; cd $board/$tag; chmod 755 $binary; \
    chcon u:object_r:hal_camera_default_exec:s0 $binary; \
    nsenter -t 1 -m -- sh -c \"mount --bind \$PWD/$binary /vendor/bin/hw/$binary\"; \
    stop $service; sleep 1; start $service; sleep 3; \
    echo \"hal: \$(getprop init.svc.$service)\"'"
