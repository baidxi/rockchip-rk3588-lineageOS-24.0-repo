#!/bin/bash
# Writes the two kernel patches the camera drivers live in from the
# extracted kernel tree:
#   device/rockchip/common/kernel/patches/0007-...-camera-raw-capture.patch
#       (rk_csi2.c, rk_vicap.c, rk_cam.h and their Kconfig/Makefile)
#   device/common/kernel/patches/0001-...-gc5035-sensor-driver.patch
# Edit the drivers in kernel/linux-6.18.67 (the build re-extracts the tree
# whenever a patch changes, which drops such edits), then run this: the
# next kernel build takes the patches from here.
#
# The patches' hunks for files other patches touch too (the rockchip
# media Kconfig/Makefile, which the rkvdec and rkvenc patches also change)
# are kept as they are; only the files that are wholly this port's are
# written again.
top=${top:-$(cd "$(dirname "$0")/../../../.." && pwd)}
kernel=$top/kernel/linux-6.18.67
cam=drivers/media/platform/rockchip/cam
vicap_patch=$top/device/rockchip/common/kernel/patches/0007-media-rockchip-rk3588-camera-raw-capture.patch
gc5035_patch=$top/device/common/kernel/patches/0001-media-i2c-add-gc5035-sensor-driver.patch

new_file() {  # new_file <path in the tree>
    # diff exits with 1 for files that differ, which is the point here.
    diff -u --label /dev/null --label "b/$1" /dev/null "$kernel/$1"
    test $? -le 1
}

# The patch up to its first new file: the description and the Kconfig and
# Makefile hunks that depend on the other patches.
head_part() {  # head_part <patch>
    awk '/^--- \/dev\/null/ { exit } { print }' "$1"
}
tail_part() {  # tail_part <patch> <first line of the kept tail>
    awk -v first="$2" '$0 == first { kept = 1 } kept { print }' "$1"
}

{
    head_part "$vicap_patch"
    for f in Kconfig Makefile rk_cam.h rk_csi2.c rk_vicap.c; do
        new_file "$cam/$f"
    done
} > "$vicap_patch.new" && mv "$vicap_patch.new" "$vicap_patch"

{
    head_part "$gc5035_patch"
    new_file drivers/media/i2c/gc5035.c
    tail_part "$gc5035_patch" "--- a/drivers/media/i2c/Kconfig"
} > "$gc5035_patch.new" && mv "$gc5035_patch.new" "$gc5035_patch"

wc -l "$vicap_patch" "$gc5035_patch"
