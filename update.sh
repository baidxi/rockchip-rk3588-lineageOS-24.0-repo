#!/bin/bash
#
# update.sh — one-click update of a LineageOS tree from this patch repository.
#
# Usage:
#   ./update.sh [TARGET_DIR] [--sync] [--build] [--lunch TARGET] [--jobs N]
#
# TARGET_DIR defaults to ../lineageOS (the tree must already be a LineageOS
# checkout).  The script copies this repository's contents into the tree,
# runs patch.sh (dependencies + patches), and optionally builds.
#
# It never commits or pushes anything.
#
set -euo pipefail

SRC="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"
TARGET=../lineageOS
SYNC=0
BUILD=0
LUNCH=lineage_rk3588s_fily_8pro-cp2a-userdebug
JOBS=8
PATCH_ARGS=()

usage() {
    cat <<'EOF'
Usage: update.sh [TARGET_DIR] [--sync] [--build] [--lunch TARGET] [--jobs N]

  TARGET_DIR  LineageOS tree (default: ../lineageOS)
  --sync      run `repo sync -j8` in the target before copying
  --build     after patching run source build/envsetup.sh, lunch and make
  --lunch       lunch target (default: lineage_rk3588s_fily_8pro-cp2a-userdebug)
  --jobs N      make -jN for --build (default: 8)
  --patch-args A pass A to patch.sh (repeatable)
EOF
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --sync) SYNC=1; shift;;
        --build) BUILD=1; shift;;
        --lunch) LUNCH="$2"; shift 2;;
        --jobs) JOBS="$2"; shift 2;;
        --patch-args) PATCH_ARGS+=("$2"); shift 2;;
        -h|--help) usage; exit 0;;
        -*) echo "update.sh: unknown option $1" >&2; usage;;
        *) TARGET="$1"; shift;;
    esac
done

TARGET=$(cd "$TARGET" 2>/dev/null && pwd) || {
    echo "update.sh: ERROR: target directory not found: $TARGET" >&2
    exit 1
}
[[ -f "$TARGET/build/envsetup.sh" ]] || {
    echo "update.sh: ERROR: $TARGET is not a LineageOS tree" >&2
    exit 1
}
[[ "$SRC" != "$TARGET" ]] || {
    echo "update.sh: ERROR: source and target are the same directory" >&2
    exit 1
}

if [[ $SYNC -eq 1 ]]; then
    echo "[update] repo sync in $TARGET"
    (cd "$TARGET" && repo sync -j8)
fi

echo "[update] copying $SRC/* to $TARGET/"
cp -a "$SRC"/* "$TARGET"/

# Remove patches that no longer exist in the repository.
if command -v rsync >/dev/null 2>&1; then
    rsync -a --delete "$SRC/patches/" "$TARGET/patches/" 2>/dev/null || true
fi

echo "[update] running patch.sh"
cd "$TARGET"
if [[ -x ./patch.sh ]]; then
    ./patch.sh ${PATCH_ARGS[@]+"${PATCH_ARGS[@]}"}
else
    bash ./patch.sh ${PATCH_ARGS[@]+"${PATCH_ARGS[@]}"}
fi

if [[ $BUILD -eq 1 ]]; then
    echo "[update] building $LUNCH"
    bash -c "source build/envsetup.sh && lunch '$LUNCH' && make -j$JOBS"
else
    cat <<EOF

[update] done. Next:
  cd $TARGET
  source build/envsetup.sh
  lunch    # choose $LUNCH
  make -j$JOBS
EOF
fi
