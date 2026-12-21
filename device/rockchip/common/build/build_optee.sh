#!/bin/bash
#
# Build mainline OP-TEE os (out-of-tree via O=) for a Rockchip platform and
# stage the tee.bin entry binary into the product output directory.
#
# Invoked by device/rockchip/common/firmware.mk:
#   build_optee.sh --src DIR --out DIR --platform NAME --flavor NAME
#                  --cross PREFIX --jobs N --install-dir DIR [--extra "MAKE ARGS"]
#
# The staged tee.bin is passed to the U-Boot build as TEE= so binman packs it
# into u-boot.itb (FIT "tee" image, loaded at SDRAM+0x8400000); ATF rk3588
# picks the BL32 entry point up from the bl31_params SPL provides.
#
set -euo pipefail

usage() {
    echo "Usage: $0 --src DIR --out DIR --platform NAME --flavor NAME \\"
    echo "               --cross PREFIX --jobs N --install-dir DIR [--extra \"MAKE ARGS\"]"
    exit 1
}

SRC=; OUT=; PLATFORM=; FLAVOR=; CROSS=aarch64-linux-gnu-; JOBS=; INSTALL_DIR=; EXTRA=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --src) SRC="$2"; shift 2;;
        --out) OUT="$2"; shift 2;;
        --platform) PLATFORM="$2"; shift 2;;
        --flavor) FLAVOR="$2"; shift 2;;
        --cross) CROSS="$2"; shift 2;;
        --jobs) JOBS="$2"; shift 2;;
        --install-dir) INSTALL_DIR="$2"; shift 2;;
        --extra) EXTRA="$2"; shift 2;;
        *) echo "build_optee.sh: unknown argument $1" >&2; usage;;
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
[[ -n "$SRC" && -n "$OUT" && -n "$PLATFORM" && -n "$FLAVOR" && -n "$INSTALL_DIR" ]] || usage

mkdir -p "$OUT" "$INSTALL_DIR"

# Default to 64-bit TAs only: the 32-bit TA dev kit needs an arm-linux-gnueabihf
# toolchain that is not part of this tree.  An --extra override wins.
if [[ "$EXTRA" != *CFG_USER_TA_TARGETS* ]]; then
    EXTRA="CFG_USER_TA_TARGETS=ta_arm64 ${EXTRA}"
fi

${MAKE_BIN:-make} -C "$SRC" O="$OUT" \
    PLATFORM="$PLATFORM" \
    PLATFORM_FLAVOR="$FLAVOR" \
    CROSS_COMPILE64="$CROSS" \
    -j"$JOBS" \
    ${EXTRA:+$EXTRA}

TEE_BIN="$OUT/core/tee.bin"
if [[ ! -f "$TEE_BIN" ]]; then
    echo "build_optee.sh: ERROR: $TEE_BIN missing" >&2
    exit 1
fi
cp -f "$TEE_BIN" "$INSTALL_DIR/"
echo "build_optee.sh: staged $INSTALL_DIR/tee.bin"
