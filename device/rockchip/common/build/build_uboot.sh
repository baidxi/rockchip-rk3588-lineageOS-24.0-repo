#!/bin/bash
#
# Build mainline U-Boot (out-of-tree via O=) for a Rockchip platform and stage
# the binman-produced boot images into the product output directory.
#
# Invoked by device/rockchip/common/firmware.mk:
#   build_uboot.sh --src DIR --out DIR --defconfig NAME --cross PREFIX
#                  --jobs N --install-dir DIR [--bl31 FILE] [--tpl FILE]
#                  [--extra "MAKE ARGS"]
#
# BL31 (from ATF) is passed to binman as-is; --tpl is passed as ROCKCHIP_TPL
# (rkbin DDR init blob), both standard mainline U-Boot Rockchip knobs.
#
set -euo pipefail

usage() {
    echo "Usage: $0 --src DIR --out DIR --defconfig NAME --cross PREFIX \\"
    echo "               --jobs N --install-dir DIR [--bl31 FILE] [--tpl FILE] \\"
    echo "               [--extra \"MAKE ARGS\"]"
    exit 1
}

SRC=; OUT=; DEFCONFIG=; CROSS=aarch64-linux-gnu-; JOBS=; INSTALL_DIR=
BL31=; TPL=; TEE=; FRAGMENTS=""; EXTRA=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --src) SRC="$2"; shift 2;;
        --out) OUT="$2"; shift 2;;
        --defconfig) DEFCONFIG="$2"; shift 2;;
        --fragments) FRAGMENTS="$2"; shift 2;;
        --cross) CROSS="$2"; shift 2;;
        --jobs) JOBS="$2"; shift 2;;
        --install-dir) INSTALL_DIR="$2"; shift 2;;
        --bl31) BL31="$2"; shift 2;;
        --tpl) TPL="$2"; shift 2;;
        --tee) TEE="$2"; shift 2;;
        --extra) EXTRA="$2"; shift 2;;
        *) echo "build_uboot.sh: unknown argument $1" >&2; usage;;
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

# The soong build runs recipes with a restricted $PATH that blocks the cross
# toolchain (gcc-ar etc.).  Restore the standard system dirs in front so the
# component builds resolve tools exactly like a standalone run does.
export PATH="/usr/bin:$PATH"
[[ -n "$SRC" && -n "$OUT" && -n "$DEFCONFIG" && -n "$INSTALL_DIR" ]] || usage

# kbuild target needs the _defconfig suffix; accept the short RK-SDK style name
case "$DEFCONFIG" in
    *_defconfig) ;;
    *) DEFCONFIG="${DEFCONFIG}_defconfig";;
esac

# binman resolves external blob paths (BL31/ROCKCHIP_TPL/TEE) relative to the
# O= build dir, so everything passed through must be absolute.
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1";;
        '') ;;
        *) printf '%s\n' "$(pwd)/$1";;
    esac
}
BL31=$(abspath "$BL31")
TPL=$(abspath "$TPL")
TEE=$(abspath "$TEE")
SRC=$(abspath "$SRC")
OUT=$(abspath "$OUT")
INSTALL_DIR=$(abspath "$INSTALL_DIR")

if [[ -n "$BL31" && ! -f "$BL31" ]]; then
    echo "build_uboot.sh: ERROR: BL31 '$BL31' does not exist (build ATF first)" >&2
    exit 1
fi
if [[ -n "$TPL" && ! -f "$TPL" ]]; then
    echo "build_uboot.sh: ERROR: TPL blob '$TPL' does not exist" >&2
    exit 1
fi
if [[ -n "$TEE" && ! -f "$TEE" ]]; then
    echo "build_uboot.sh: ERROR: TEE '$TEE' does not exist (build optee_os first)" >&2
    exit 1
fi

mkdir -p "$OUT" "$INSTALL_DIR"

# U-Boot's binman runs via `#!/usr/bin/env python3`, but the build's restricted
# PATH has no python3 (it is on the forbidden tools list).  Provide a tiny
# wrapper pointing at the system python3 and put it in front of PATH.
PY3BINDIR="$OUT/py3bin"
mkdir -p "$PY3BINDIR"
printf '#!/bin/bash\nexec /usr/bin/python3 "$@"\n' > "$PY3BINDIR/python3"
chmod +x "$PY3BINDIR/python3"
export PATH="$PY3BINDIR:$PATH"

# defconfig step (out-of-tree)
${MAKE_BIN:-make} -C "$SRC" O="$OUT" CROSS_COMPILE="$CROSS" "$DEFCONFIG" </dev/null

# Optional Android-side config fragments merged on top of the board defconfig
if [[ -n "$FRAGMENTS" ]]; then
    for frag in $FRAGMENTS; do
        frag_abs=$(abspath "$frag")
        if [[ ! -f "$frag_abs" ]]; then
            echo "build_uboot.sh: ERROR: config fragment '$frag' not found" >&2
            exit 1
        fi
        cat "$frag_abs" >> "$OUT/.config"
    done
    ${MAKE_BIN:-make} -C "$SRC" O="$OUT" CROSS_COMPILE="$CROSS" olddefconfig </dev/null
fi

# build step: binman packs idbloader (TPL+SPL) and u-boot.itb (u-boot+BL31)
${MAKE_BIN:-make} -C "$SRC" O="$OUT" CROSS_COMPILE="$CROSS" -j"$JOBS" \
    ${BL31:+BL31="$BL31"} \
    ${TPL:+ROCKCHIP_TPL="$TPL"} \
    ${TEE:+TEE="$TEE"} \
    ${EXTRA:+$EXTRA} \
    all </dev/null

# Stage the boot images.  idbloader.img and u-boot.itb are mandatory; the
# combined images only exist for boards that declare them in binman.
required=("$OUT/idbloader.img" "$OUT/u-boot.itb")
optional=("$OUT/u-boot-rockchip.bin" "$OUT/u-boot-rockchip-spi.bin")

missing=0
for f in "${required[@]}"; do
    if [[ ! -f "$f" ]]; then
        echo "build_uboot.sh: ERROR: expected artifact $f is missing" >&2
        missing=1
    fi
done
if [[ $missing -ne 0 ]]; then
    echo "build_uboot.sh: binman output under $OUT:" >&2
    ls -1 "$OUT" >&2 || true
    exit 1
fi

for f in "${required[@]}" "${optional[@]}"; do
    [[ -f "$f" ]] || continue
    cp -f "$f" "$INSTALL_DIR/"
    echo "build_uboot.sh: staged $INSTALL_DIR/$(basename "$f")"
done
