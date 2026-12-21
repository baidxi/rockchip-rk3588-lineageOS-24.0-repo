#!/bin/bash
#
# Build mainline ARM Trusted Firmware (out-of-tree via BUILD_BASE) and stage
# the resulting firmware images into the product output directory.
#
# Invoked by device/rockchip/common/firmware.mk:
#   build_atf.sh --src DIR --out DIR --plat NAME --build-type TYPE
#                --cross PREFIX --jobs N --install-dir DIR TARGETS...
#
set -euo pipefail

usage() {
    echo "Usage: $0 --src DIR --out DIR --plat NAME --build-type TYPE \\"
    echo "               --cross PREFIX --jobs N --install-dir DIR TARGETS..."
    exit 1
}

SRC=; OUT=; PLAT=; BUILD_TYPE=release; CROSS=aarch64-linux-gnu-; JOBS=; INSTALL_DIR=
TARGETS=()
while [[ $# -gt 0 ]]; do
    case "$1" in
        --src) SRC="$2"; shift 2;;
        --out) OUT="$2"; shift 2;;
        --plat) PLAT="$2"; shift 2;;
        --build-type) BUILD_TYPE="$2"; shift 2;;
        --cross) CROSS="$2"; shift 2;;
        --jobs) JOBS="$2"; shift 2;;
        --install-dir) INSTALL_DIR="$2"; shift 2;;
        -*) echo "build_atf.sh: unknown option $1" >&2; usage;;
        *) TARGETS+=("$1"); shift;;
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
[[ -n "$SRC" && -n "$OUT" && -n "$PLAT" && -n "$INSTALL_DIR" ]] || usage
[[ ${#TARGETS[@]} -gt 0 ]] || TARGETS=(bl31)

mkdir -p "$OUT" "$INSTALL_DIR"

${MAKE_BIN:-make} -C "$SRC" \
    BUILD_BASE="$(cd "$OUT" && pwd)" \
    PLAT="$PLAT" \
    BUILD_TYPE="$BUILD_TYPE" \
    CROSS_COMPILE="$CROSS" \
    -j"$JOBS" \
    "${TARGETS[@]}"

BUILD_PLAT="$OUT/$PLAT/$BUILD_TYPE"

# Stage each requested target: bl31/bl31.elf -> $(install-dir)/bl31.elf etc.
for t in "${TARGETS[@]}"; do
    staged=0
    for ext in elf bin; do
        f="$BUILD_PLAT/$t/$t.$ext"
        if [[ -f "$f" ]]; then
            cp -f "$f" "$INSTALL_DIR/"
            echo "build_atf.sh: staged $INSTALL_DIR/$t.$ext"
            staged=1
            break
        fi
    done
    if [[ $staged -eq 0 ]]; then
        echo "build_atf.sh: WARNING: no $t.elf/$t.bin under $BUILD_PLAT" >&2
    fi
done
