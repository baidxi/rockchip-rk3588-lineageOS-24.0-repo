#!/bin/bash
#
# build-fw.sh — build ONLY the Rockchip firmware chain (ATF -> OP-TEE ->
# U-Boot -> kernel -> parameter.txt) WITHOUT running the soong build at all.
#
# No AOSP compilation, no soong/kati config phase: this sources the resolved
# knob file (rockchip-env.sh) that `m rockchip-firmware` emitted into the
# product out dir, then runs the same component scripts with the same
# arguments the in-build glue would use.
#
# Usage:
#   build-fw.sh [--env FILE] [--top DIR] [--jobs N]
#     --env FILE  rockchip-env.sh to use (default: newest under out/target/product)
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"

ENV_FILE=; TOP=; JOBS=
while [[ $# -gt 0 ]]; do
    case "$1" in
        --env) ENV_FILE="$2"; shift 2;;
        --top) TOP="$2"; shift 2;;
        --jobs) JOBS="$2"; shift 2;;
        *) echo "build-fw.sh: unknown argument $1" >&2; exit 1;;
    esac
done

# locate the tree root from our own location (device/rockchip/common/build)
if [[ -z "$TOP" ]]; then
    TOP=$(cd "$SCRIPT_DIR/../../../.." && pwd)
fi

# rockchip-env.sh holds tree-relative paths: resolve them from the tree root
cd "$TOP"

# newest rockchip-env.sh wins
if [[ -z "$ENV_FILE" ]]; then
    ENV_FILE=$(ls -t "$TOP"/out/target/product/*/rockchip-env.sh 2>/dev/null | head -1 || true)
fi
[[ -n "$ENV_FILE" && -f "$ENV_FILE" ]] || {
    echo "build-fw.sh: no rockchip-env.sh found. Build once with 'm rockchip-firmware' first." >&2
    exit 1
}
# shellcheck disable=SC1090
source "$ENV_FILE"
echo "[build-fw] device: $RKFWS_DEVICE  env: $ENV_FILE"

JOBS=${JOBS:-${ROCKCHIP_JOBS:-}}
if [[ -z "$JOBS" ]]; then
    read -r pres < /sys/devices/system/cpu/present 2>/dev/null || pres="0-7"
    last=${pres##*-}; last=${last%%,*}
    JOBS=$((last + 1))
fi

ATF_OUT="$RKFWS_PRODUCT_OUT/obj/ROCKCHIP/atf"
UBOOT_OUT="$RKFWS_PRODUCT_OUT/obj/ROCKCHIP/uboot"
KERNEL_OUT="$RKFWS_PRODUCT_OUT/obj/ROCKCHIP/kernel"

echo "[build-fw] 1/6 ATF PLAT=$RKFWS_ATF_PLAT"
"$SCRIPT_DIR/build_atf.sh" \
    --src "$RKFWS_ATF_SRC" --out "$ATF_OUT" \
    --plat "$RKFWS_ATF_PLAT" --build-type "$RKFWS_ATF_TYPE" \
    --cross "$RKFWS_ATF_CROSS" --jobs "$JOBS" \
    --install-dir "$RKFWS_PRODUCT_OUT" \
    $RKFWS_ATF_TARGETS

if [[ -n "${RKFWS_OPTEE_FLAVOR:-}" ]]; then
    echo "[build-fw] 2/6 OP-TEE $RKFWS_OPTEE_PLATFORM/$RKFWS_OPTEE_FLAVOR"
    "$SCRIPT_DIR/build_optee.sh" \
        --src "$RKFWS_OPTEE_SRC" --out "$RKFWS_PRODUCT_OUT/obj/ROCKCHIP/optee" \
        --platform "$RKFWS_OPTEE_PLATFORM" --flavor "$RKFWS_OPTEE_FLAVOR" \
        --cross "$RKFWS_OPTEE_CROSS" --jobs "$JOBS" \
        --install-dir "$RKFWS_PRODUCT_OUT" \
        ${RKFWS_OPTEE_EXTRA:+--extra "$RKFWS_OPTEE_EXTRA"}
else
    echo "[build-fw] 2/6 OP-TEE disabled"
fi

echo "[build-fw] 3/7 U-Boot $RKFWS_UBOOT_CONFIG"
"$SCRIPT_DIR/build_uboot.sh" \
    --src "$RKFWS_UBOOT_SRC" --out "$RKFWS_PRODUCT_OUT/obj/ROCKCHIP/uboot" \
    --defconfig "$RKFWS_UBOOT_CONFIG" \
    ${RKFWS_UBOOT_FRAGMENTS:+--fragments "$RKFWS_UBOOT_FRAGMENTS"} \
    --cross "$RKFWS_ATF_CROSS" --jobs "$JOBS" \
    --install-dir "$RKFWS_PRODUCT_OUT" \
    ${RKFWS_UBOOT_TPL:+--tpl "$RKFWS_UBOOT_TPL"} \
    --bl31 "$RKFWS_PRODUCT_OUT/bl31.elf" \
    ${RKFWS_OPTEE_FLAVOR:+--tee "$RKFWS_PRODUCT_OUT/tee.bin"} \
    ${RKFWS_UBOOT_EXTRA:+--extra "$RKFWS_UBOOT_EXTRA"}

echo "[build-fw] 4/7 kernel $RKFWS_KERNEL_CONFIG"
# O= dir gets a /build suffix (kbuild creates kernel/ etc. inside O; the
# staging file must not collide, mirrors the firmware.mk layout)
"$SCRIPT_DIR/build_kernel.sh" \
    --src "$RKFWS_KERNEL_SRC" --out "$RKFWS_PRODUCT_OUT/obj/ROCKCHIP/kernel/build" \
    --arch "$RKFWS_KERNEL_ARCH" --dts-dir "$RKFWS_KERNEL_DTS_DIR" \
    --image "$RKFWS_KERNEL_IMAGE" \
    --defconfigs "$RKFWS_KERNEL_CONFIG" --dts "$RKFWS_KERNEL_DTS" \
    --toolchain "$RKFWS_KERNEL_TOOLCHAIN" --clang-dir "$RKFWS_CLANG_DIR" \
    --jobs "$JOBS" --install-dir "$RKFWS_PRODUCT_OUT" \
    ${RKFWS_KERNEL_ARCHIVE:+--kernel-archive "$RKFWS_KERNEL_ARCHIVE"} \
    ${RKFWS_KERNEL_PATCH_DIRS:+--patch-dirs "$RKFWS_KERNEL_PATCH_DIRS"} \
    ${RKFWS_KERNEL_DTS_SRC_DIR:+--dts-src-dir "$RKFWS_KERNEL_DTS_SRC_DIR"}

echo "[build-fw] 5/7 boot.img (header v2)"
PRIMARY_DTB="${RKFWS_KERNEL_DTS%% *}"
"$SCRIPT_DIR/gen-bootimg.sh" \
    --kernel "$RKFWS_PRODUCT_OUT/kernel" \
    --dtb "$RKFWS_PRODUCT_OUT/dtbs/${PRIMARY_DTB}.dtb" \
    ${RKFWS_BOOT_CMDLINE:+--cmdline "$RKFWS_BOOT_CMDLINE"} \
    ${RKFWS_MKBOOTIMG:+--mkbootimg "$RKFWS_MKBOOTIMG"} \
    --out "$RKFWS_PRODUCT_OUT/boot.img"

echo "[build-fw] 6/7 parameter.txt"
"$SCRIPT_DIR/gen-parameter.sh" \
    --machine "$RKFWS_MACHINE" --mtdparts "$RKFWS_MTDPARTS" \
    --out "$RKFWS_PRODUCT_OUT/parameter.txt"

if [[ -n "${RKFWS_LOADER_INI:-}" && -n "${RKFWS_UBOOT_TPL:-}" ]]; then
    echo "[build-fw] 7/7 loader.bin (MiniLoaderAll for upgrade_tool ul / db)"
    "$SCRIPT_DIR/gen-loader.sh" \
        --ini "$RKFWS_LOADER_INI" --tpl "$RKFWS_UBOOT_TPL" \
        --boot-merger "$RKFWS_BOOT_MERGER" \
        --out "$RKFWS_PRODUCT_OUT/loader.bin"
else
    echo "[build-fw] 6/6 loader.bin disabled (no PRODUCT_LOADER_INI or PRODUCT_UBOOT_TPL)"
fi

# refresh the rkdev/ link farm if this tree has it
if [[ -d "$TOP/rkdev" ]]; then
    "$SCRIPT_DIR/mk-rkdev.sh" --top "$TOP" --device "$RKFWS_DEVICE" \
        --product-out "$RKFWS_PRODUCT_OUT" \
        ${RKFWS_BOOT_CONF:+--boot-conf "$RKFWS_BOOT_CONF"} || true
fi

echo "[build-fw] done. artifacts: $RKFWS_PRODUCT_OUT"
