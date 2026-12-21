#!/bin/bash
#
# Build a mainline Linux kernel (out-of-tree via O=) for a Rockchip platform
# and stage the kernel image and built dtbs into the product output directory.
#
# Invoked by device/rockchip/common/firmware.mk:
#   build_kernel.sh --src DIR --out DIR --arch arm64 --dts-dir rockchip
#                   --image Image --defconfigs "defconfig [fragment.config ...]"
#                   --dts "board1 board2 ..." --toolchain auto|clang|gcc
#                   --clang-dir DIR --jobs N --install-dir DIR
#                   [--kernel-archive FILE] [--patch-dirs "DIR ..."]
#                   [--dts-src-dir DIR] [--modules "NAME ..."]
#
# When --kernel-archive is given, prepare_kernel.sh is run first: it extracts
# the source tree from the archive if needed, applies the patch directories and
# symlinks the board dts(es) from --dts-src-dir into the tree.
#
# When the merged config asks for loadable modules they are built as well, and
# those named with --modules are staged in <install-dir>/modules/.
#
# Toolchain selection (--toolchain auto): use the AOSP prebuilt clang when the
# given --clang-dir contains a clang-rN build, else fall back to the system
# aarch64 gcc.  clang builds with LLVM=1 (ias), gcc builds with CROSS_COMPILE.
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"

usage() {
    echo "Usage: $0 --src DIR --out DIR --arch ARCH --dts-dir DIR --image IMAGE \\"
    echo "               --defconfigs \"DEFCONFIG [FRAGMENT ...]\" --dts \"NAMES...\" \\"
    echo "               --toolchain auto|clang|gcc --clang-dir DIR --jobs N \\"
    echo "               --install-dir DIR [--kernel-archive FILE] \\"
    echo "               [--patch-dirs \"DIR ...\"] [--dts-src-dir DIR] [--modules \"NAME ...\"]"
    exit 1
}

SRC=; OUT=; ARCH=arm64; DTS_DIR=rockchip; IMAGE=Image; DEFCONFIGS="defconfig"
DTS=; TOOLCHAIN=auto; CLANG_DIR=; JOBS=; INSTALL_DIR=
KERNEL_ARCHIVE=; PATCH_DIRS=; DTS_SRC_DIR=; MODULES=

while [[ $# -gt 0 ]]; do
    case "$1" in
        --src) SRC="$2"; shift 2;;
        --out) OUT="$2"; shift 2;;
        --arch) ARCH="$2"; shift 2;;
        --dts-dir) DTS_DIR="$2"; shift 2;;
        --image) IMAGE="$2"; shift 2;;
        --defconfigs) DEFCONFIGS="$2"; shift 2;;
        --dts) DTS="$2"; shift 2;;
        --toolchain) TOOLCHAIN="$2"; shift 2;;
        --clang-dir) CLANG_DIR="$2"; shift 2;;
        --jobs) JOBS="$2"; shift 2;;
        --install-dir) INSTALL_DIR="$2"; shift 2;;
        --kernel-archive) KERNEL_ARCHIVE="$2"; shift 2;;
        --patch-dirs) PATCH_DIRS="$2"; shift 2;;
        --dts-src-dir) DTS_SRC_DIR="$2"; shift 2;;
        --modules) MODULES="$2"; shift 2;;
        *) echo "build_kernel.sh: unknown argument $1" >&2; usage;;
esac
done

# Parallel jobs: ROCKCHIP_JOBS env wins, else CPU count via bash builtins only
# (the build restricts PATH tools; nproc is rejected inside recipe execution).
detect_jobs() {
    if [[ -n "${ROCKCHIP_JOBS:-}" ]]; then
        printf '%s\n' "$ROCKCHIP_JOBS"
        return
    fi
    local pres last
    # NB: plain $(< file) only works without extra redirections inside $()
    read -r pres < /sys/devices/system/cpu/present 2>/dev/null || pres="0-7"
    last=${pres##*-}
    last=${last%%,*}
    echo $((last + 1))
}
[[ -n "$JOBS" ]] || JOBS=$(detect_jobs)

# Recipes run with cwd at the tree root but all build paths must be absolute:
# the sandbox mounts the source tree read-only and `make -C` would otherwise
# resolve relative O= paths inside it.
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1";;
        '') ;;
        *) printf '%s\n' "$(pwd)/$1";;
    esac
}
SRC=$(abspath "$SRC")
OUT=$(abspath "$OUT")
INSTALL_DIR=$(abspath "$INSTALL_DIR")

# The soong build runs recipes with a restricted $PATH that blocks the cross
# toolchain (gcc-ar etc.).  Restore the standard system dirs in front so the
# component builds resolve tools exactly like a standalone run does.
export PATH="/usr/bin:$PATH"
[[ -n "$SRC" && -n "$OUT" && -n "$INSTALL_DIR" ]] || usage
[[ -n "$DEFCONFIGS" ]] || { echo "build_kernel.sh: --defconfigs is required" >&2; exit 1; }

mkdir -p "$OUT" "$INSTALL_DIR"

# ---- source tree: extract + patch --------------------------------------------------
# The kernel source tree is reproduced from its tarball and patches on the
# first build (and whenever the patch set changes).  Doing it here, before
# kbuild, means `m bootimage` works from a clean tree that only has the
# tarball and the patch directories.
if [[ -n "$KERNEL_ARCHIVE" ]]; then
    PREPARE_ARGS=(--src "$SRC" --archive "$KERNEL_ARCHIVE" --arch "$ARCH" --dts-dir "$DTS_DIR")
    for pd in $PATCH_DIRS; do
        PREPARE_ARGS+=(--patch-dir "$pd")
    done
    [[ -n "$DTS" ]] && PREPARE_ARGS+=(--dts "$DTS")
    [[ -n "$DTS_SRC_DIR" ]] && PREPARE_ARGS+=(--dts-src-dir "$DTS_SRC_DIR")
    "$SCRIPT_DIR/prepare_kernel.sh" "${PREPARE_ARGS[@]}"
fi

# ---- toolchain --------------------------------------------------------------
# Resolve a prebuilt clang dir like prebuilts/clang/host/linux-x86/clang-rXXXXX
CLANG_BIN=""
if [[ "$TOOLCHAIN" != gcc && -n "$CLANG_DIR" ]]; then
    newest=$(ls -1d "$CLANG_DIR"/clang-r*/bin 2>/dev/null | sort -V | tail -1 || true)
    if [[ -n "$newest" && -x "$newest/clang" ]]; then
        CLANG_BIN="$newest"
    elif [[ "$TOOLCHAIN" == clang ]]; then
        echo "build_kernel.sh: --toolchain clang requested but no clang-r* under $CLANG_DIR" >&2
        exit 1
    fi
fi

if [[ -n "$CLANG_BIN" ]]; then
    export PATH="$CLANG_BIN:$PATH"
    TOOLCHAIN_ARGS="LLVM=1"
    echo "build_kernel.sh: toolchain clang ($(clang --version | head -1))"
else
    CROSS=${PRODUCT_KERNEL_CROSS_COMPILE:-aarch64-linux-gnu-}
    if ! command -v "${CROSS}gcc" >/dev/null 2>&1; then
        echo "build_kernel.sh: cross compiler ${CROSS}gcc not found and no AOSP prebuilt clang" >&2
        exit 1
    fi
    TOOLCHAIN_ARGS="CROSS_COMPILE=$CROSS"
    echo "build_kernel.sh: toolchain gcc ($(${CROSS}gcc --version | head -1))"
fi

# ---- config -------------------------------------------------------------------
# First entry is the base defconfig, the rest are fragments applied on top
# (same scheme as the RK SDK's PRODUCT_KERNEL_CONFIG).  A fragment is either
# a kbuild config target (a name under arch/$ARCH/configs, e.g.
# "hardening.config") or the path of a config file kept outside the kernel
# tree; for a file the lines are appended to .config and resolved with
# olddefconfig, which is what scripts/kconfig/merge_config.sh does.
read -r -a CFGS <<< "$DEFCONFIGS"
${MAKE_BIN:-make} -C "$SRC" O="$OUT" ARCH="$ARCH" $TOOLCHAIN_ARGS "${CFGS[0]}" </dev/null
for ((i = 1; i < ${#CFGS[@]}; i++)); do
    frag="${CFGS[$i]}"
    if [[ -f "$frag" ]]; then
        echo "build_kernel.sh: merging config fragment $frag"
        cat "$frag" >> "$OUT/.config"
        ${MAKE_BIN:-make} -C "$SRC" O="$OUT" ARCH="$ARCH" $TOOLCHAIN_ARGS olddefconfig </dev/null
    else
        ${MAKE_BIN:-make} -C "$SRC" O="$OUT" ARCH="$ARCH" $TOOLCHAIN_ARGS "$frag" </dev/null
    fi
done

# ---- build ---------------------------------------------------------------------
${MAKE_BIN:-make} -C "$SRC" O="$OUT" ARCH="$ARCH" $TOOLCHAIN_ARGS -j"$JOBS" "$IMAGE" </dev/null

# Loadable modules, when the merged config asks for any (=m). They only load
# into the kernel built here (CONFIG_MODVERSIONS): adb push + insmod them, or
# install them on a partition. Those named with --modules are staged in
# modules/ (firmware.mk installs the staged ones in the vendor image under
# /vendor/lib/modules, where an init rc loads them); the rest (the arm64
# defconfig alone has more than a thousand) are only built.
if grep -q '=m$' "$OUT/.config"; then
    ${MAKE_BIN:-make} -C "$SRC" O="$OUT" ARCH="$ARCH" $TOOLCHAIN_ARGS -j"$JOBS" modules </dev/null
    shopt -s globstar
    for name in $MODULES; do
        for ko in "$OUT"/**/"$name.ko"; do
            [[ -e "$ko" ]] || continue
            mkdir -p "$INSTALL_DIR/modules"
            cp -f "$ko" "$INSTALL_DIR/modules/"
            echo "build_kernel.sh: staged module ${ko##*/}"
        done
    done
fi

# individual dtbs (avoid building every dts in the tree); kbuild's top-level
# %.dtb rule wants paths relative to arch/$(ARCH)/boot/dts
if [[ -n "$DTS" ]]; then
    for d in $DTS; do
        ${MAKE_BIN:-make} -C "$SRC" O="$OUT" ARCH="$ARCH" $TOOLCHAIN_ARGS -j"$JOBS" \
            "$DTS_DIR/$d.dtb" </dev/null
    done
fi

# ---- stage -----------------------------------------------------------------------
KERNEL_IMAGE="$OUT/arch/$ARCH/boot/$IMAGE"
if [[ ! -f "$KERNEL_IMAGE" ]]; then
    echo "build_kernel.sh: ERROR: kernel image $KERNEL_IMAGE missing" >&2
    exit 1
fi
cp -f "$KERNEL_IMAGE" "$INSTALL_DIR/kernel"
echo "build_kernel.sh: staged $INSTALL_DIR/kernel"

if [[ -n "$DTS" ]]; then
    mkdir -p "$INSTALL_DIR/dtbs"
    for d in $DTS; do
        f="$OUT/arch/$ARCH/boot/dts/$DTS_DIR/$d.dtb"
        if [[ ! -f "$f" ]]; then
            echo "build_kernel.sh: ERROR: dtb $f missing" >&2
            exit 1
        fi
        cp -f "$f" "$INSTALL_DIR/dtbs/"
        echo "build_kernel.sh: staged $INSTALL_DIR/dtbs/$d.dtb"
    done
fi
