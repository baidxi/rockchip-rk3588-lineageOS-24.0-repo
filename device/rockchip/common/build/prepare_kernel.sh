#!/bin/bash
#
# prepare_kernel.sh — materialize the kernel source tree from its tarball and
# apply the common and board patches, before kbuild runs.
#
# Usage:
#   prepare_kernel.sh --src DIR --archive FILE
#                     [--patch-dir DIR ...] [--arch ARCH] [--dts-dir DIR]
#                     [--dts "NAMES"] [--dts-src-dir DIR] [--force]
#
# The kernel tree at --src is a build artifact, reproducible from the archive
# plus the patch directories:
#
#   * When --src does not exist it is extracted from --archive (the tarball's
#     top-level directory is renamed to --src).
#   * The patch directories are applied in the order given on the command line;
#     each directory's *.patch files are applied sorted by name with
#     `patch -p1`.  Common (device/rockchip/common/kernel/patches) patches are
#     expected to come first, board patches (device/rockchip/rk3588/<board>/
#     kernel/patches) last.
#   * A stamp file (--src/.rockchip-kernel.stamp) records the archive and the
#     contents of every applied patch.  When the patch set changes, the tree
#     is re-extracted from scratch and all patches are re-applied, so local
#     edits inside --src are NOT preserved (keep kernel changes in patches).
#   * For every name in --dts, the board's <dts-src-dir>/<name>.dts is
#     symlinked into arch/<arch>/boot/dts/<dts-dir>/<name>.dts, so the board
#     device tree lives in the device tree (device/rockchip/...) and not in the
#     extracted kernel source.
#
set -euo pipefail

usage() {
    echo "Usage: $0 --src DIR --archive FILE [--patch-dir DIR ...] [--arch ARCH]" >&2
    echo "          [--dts-dir DIR] [--dts \"NAMES\"] [--dts-src-dir DIR] [--force]" >&2
    exit 1
}

SRC=; ARCHIVE=; PATCH_DIRS=(); ARCH=arm64; DTS_DIR=rockchip; DTS=; DTS_SRC_DIR=; FORCE=

while [[ $# -gt 0 ]]; do
    case "$1" in
        --src) SRC="$2"; shift 2;;
        --archive) ARCHIVE="$2"; shift 2;;
        --patch-dir) PATCH_DIRS+=("$2"); shift 2;;
        --arch) ARCH="$2"; shift 2;;
        --dts-dir) DTS_DIR="$2"; shift 2;;
        --dts) DTS="$2"; shift 2;;
        --dts-src-dir) DTS_SRC_DIR="$2"; shift 2;;
        --force) FORCE=1; shift;;
        *) echo "prepare_kernel.sh: unknown argument $1" >&2; usage;;
    esac
done

[[ -n "$SRC" && -n "$ARCHIVE" ]] || usage

abspath() {
    case "$1" in
        /*) printf '%s\n' "$1";;
        '') ;;
        *) printf '%s\n' "$(pwd)/$1";;
    esac
}

SRC=$(abspath "$SRC")
ARCHIVE=$(abspath "$ARCHIVE")
[[ -n "$DTS_SRC_DIR" ]] && DTS_SRC_DIR=$(abspath "$DTS_SRC_DIR")
for i in "${!PATCH_DIRS[@]}"; do
    PATCH_DIRS[$i]=$(abspath "${PATCH_DIRS[$i]}")
done

[[ -f "$ARCHIVE" ]] || { echo "prepare_kernel.sh: archive $ARCHIVE not found" >&2; exit 1; }

STAMP="$SRC/.rockchip-kernel.stamp"

# ---- expected stamp: archive contents + every patch file ----------------------
expected_stamp() {
    sha256sum "$ARCHIVE"
    local d p
    for d in "${PATCH_DIRS[@]}"; do
        for p in "$d"/*.patch; do
            [[ -e "$p" ]] || continue
            sha256sum "$p"
        done
    done
}

need_extract=0
if [[ -n "$FORCE" || ! -f "$SRC/Makefile" || ! -f "$STAMP" ]]; then
    need_extract=1
elif ! expected_stamp | cmp -s - "$STAMP"; then
    need_extract=1
fi

if (( need_extract )); then
    parent=$(dirname "$SRC")
    tmp="$parent/.$(basename "$SRC").extract.$$"
    mkdir -p "$parent"
    rm -rf "$tmp"
    mkdir -p "$tmp"
    echo "[prepare_kernel] extracting $(basename "$ARCHIVE") -> $SRC"
    tar -xJf "$ARCHIVE" -C "$tmp"
    top=$(ls -1 "$tmp" | head -1)
    [[ -n "$top" && -d "$tmp/$top" ]] || {
        echo "prepare_kernel.sh: unexpected archive layout in $ARCHIVE" >&2
        rm -rf "$tmp"; exit 1
    }
    rm -rf "$SRC"
    mv "$tmp/$top" "$SRC"
    rm -rf "$tmp"

    for d in "${PATCH_DIRS[@]}"; do
        [[ -d "$d" ]] || { echo "prepare_kernel.sh: patch dir $d not found" >&2; exit 1; }
        for p in "$d"/*.patch; do
            [[ -e "$p" ]] || continue
            echo "[prepare_kernel] applying $(basename "$p")"
            if ! patch -d "$SRC" -p1 --forward --no-backup-if-mismatch < "$p" >/dev/null; then
                echo "prepare_kernel.sh: $(basename "$p") does not apply" >&2
                exit 1
            fi
        done
    done

    expected_stamp > "$STAMP"
fi

# ---- board dts symlinks -------------------------------------------------------
if [[ -n "$DTS" && -n "$DTS_SRC_DIR" ]]; then
    for d in $DTS; do
        target="$SRC/arch/$ARCH/boot/dts/$DTS_DIR/$d.dts"
        src="$DTS_SRC_DIR/$d.dts"
        if [[ ! -f "$src" ]]; then
            # in-tree board dts (present in the tarball or a patch)
            [[ -f "$target" ]] && continue
            echo "prepare_kernel.sh: board dts $src not found" >&2
            exit 1
        fi
        mkdir -p "$(dirname "$target")"
        # already the right symlink?
        if [[ -L "$target" && "$(readlink "$target")" == "$(realpath --relative-to="$(dirname "$target")" "$src")" ]]; then
            continue
        fi
        ln -sfn "$(realpath --relative-to="$(dirname "$target")" "$src")" "$target"
        echo "[prepare_kernel] linked $d.dts -> $src"
    done
fi

exit 0
