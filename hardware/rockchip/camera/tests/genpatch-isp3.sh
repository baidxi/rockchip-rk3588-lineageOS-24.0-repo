#!/bin/bash
# Writes the kernel patch the ISP driver lives in from the extracted tree:
#   device/rockchip/common/kernel/patches/0010-media-rockchip-rk3588-isp3-driver.patch
# The driver is edited in kernel/linux-6.18.67 (the build re-extracts the
# tree whenever a patch changes, which drops such edits); this takes its
# files from there as new files.  The three files the driver changes that
# are not its own (the rockchip Kconfig and Makefile, the V4L2 control
# header) are diffed against the archive with the patches before this one
# played on it, as the build leaves them when this patch comes.
# The VICAP side of the ISP input (rk_cam.h, rk_vicap.c) belongs to the raw
# capture driver, so genpatch-kernel.sh runs first and rewrites patch 0007.
#
#   tests/genpatch-isp3.sh [--check]
#
#   --check   extract a reference tree with all the patches (out/isp-ref/linux,
#             on disk, not under /tmp) and compare it with the working tree,
#             instead of writing
top=${top:-$(cd "$(dirname "$0")/../../../.." && pwd)}
kernel=$top/kernel/linux-6.18.67
ref=$top/out/isp-ref/linux
patch=$top/device/rockchip/common/kernel/patches/0010-media-rockchip-rk3588-isp3-driver.patch
archive=$top/kernel/linux-6.18.67.tar.xz
existing="drivers/media/platform/rockchip/Kconfig drivers/media/platform/rockchip/Makefile include/uapi/linux/v4l2-controls.h"

new_file() {  # new_file <path in the tree>
    # diff exits with 1 for files that differ, which is the point here.
    diff -u --label /dev/null --label "b/$1" /dev/null "$kernel/$1"
    test $? -le 1
}

head_part() {  # the description, up to the first file
    awk '/^--- / { exit } { print }' "$patch"
}

files() {  # the driver's own files, in a fixed order
    cd "$kernel" || exit 1
    echo Documentation/devicetree/bindings/media/rockchip,rk3588-isp.yaml
    echo include/uapi/linux/rkisp3-config.h
    ls drivers/media/platform/rockchip/rkisp3/*
}

existing_hunks() {  # the files other patches change too
    local dir=$top/out/rkisp3-existing
    local patches=("$top"/device/common/kernel/patches/*.patch
                  "$top"/device/rockchip/common/kernel/patches/*.patch
                  "$top"/device/rockchip/rk3588/rk3588s_fily_8pro/kernel/patches/*.patch)
    local touched=() f p ret

    for f in $existing; do
        touched+=(-e "+++ b/$f")
    done

    # The archive's copies alone, in a directory of their own: the patches
    # that touch them are played on them (the hunks for the files that are
    # not there are skipped).
    rm -rf "$dir"
    for f in $existing; do
        mkdir -p "$dir/$(dirname "$f")" || return 1
        tar -xJOf "$archive" "linux-6.18.67/$f" > "$dir/$f" || return 1
    done
    for p in "${patches[@]}"; do
        [[ $p -ef $patch ]] && break
        grep -qxF "${touched[@]}" "$p" || continue
        patch -p1 -d "$dir" --forward --no-backup-if-mismatch -r /dev/null < "$p" > /dev/null 2>&1
    done

    for f in $existing; do
        diff -u --label "a/$f" --label "b/$f" "$dir/$f" "$kernel/$f"
        ret=$?
        [[ $ret -le 1 ]] || break
    done
    rm -rf "$dir"
    test $ret -le 1
}

if [[ $1 == --check ]]; then
    rm -rf "$top/out/isp-ref"
    mkdir -p "$top/out/isp-ref"
    "$top"/device/rockchip/common/build/prepare_kernel.sh --src "$ref" \
        --archive "$top/kernel/linux-6.18.67.tar.xz" --arch arm64 \
        --patch-dir "$top/device/common/kernel/patches" \
        --patch-dir "$top/device/rockchip/common/kernel/patches" \
        --patch-dir "$top/device/rockchip/rk3588/rk3588s_fily_8pro/kernel/patches" > /dev/null || exit 1
    for d in drivers/media/platform/rockchip/rkisp3 drivers/media/platform/rockchip/cam \
             Documentation/devicetree/bindings/media/rockchip,rk3588-isp.yaml \
             include/uapi/linux/rkisp3-config.h $existing; do
        diff -r -q "$ref/$d" "$kernel/$d" || exit 1
    done
    echo "the reference tree (all patches replayed) matches the working tree"
    exit 0
fi

"$top"/hardware/rockchip/camera/tests/genpatch-kernel.sh || exit 1

{
    head_part
    existing_hunks
    for f in $(files); do
        new_file "$f"
    done
} > "$patch.new" && mv "$patch.new" "$patch"

wc -l "$patch"
