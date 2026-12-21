#!/bin/bash
#
# patch.sh — prepare a clean LineageOS 24.0 tree for the Rockchip RK3588S
# Fily 8Pro board and apply this repository's patches.
#
# This file is copied to the top of the LineageOS tree by update.sh (or by
# `cp * ../lineageOS/ -rf`).  It:
#   1. clones/updates the non-AOSP build dependencies when missing
#      (ATF, U-Boot, OP-TEE, rkbin) and downloads the kernel tarball;
#   2. applies every patch under patches/<project-path>/*.patch with git apply;
#   3. leaves the tree ready for `source build/envsetup.sh && lunch && make`.
#
# It never commits or pushes anything: the only git operations are clone,
# checkout of a fixed dependency commit and `git apply` in the local projects.
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"
TOP=
DEPS=1
PATCHES=1
CHECK=0
REVERSE=0
FORCE=0

usage() {
    cat <<'EOF'
Usage: patch.sh [--top DIR] [--deps-only] [--patches-only] [--check] [--reverse] [--force]

  --top DIR       LineageOS tree (default: directory containing this script)
  --deps-only     only clone/download dependencies
  --patches-only  only apply patches
  --check         check whether patches apply, do not modify anything
  --reverse       reverse the patches instead of applying them
  --force         re-clone dependencies whose checked-out commit does not match

Dependency sources and commits can be overridden with environment variables:
  UBOOT_URL, UBOOT_COMMIT, ATF_URL, ATF_COMMIT, OPTEE_URL, OPTEE_COMMIT,
  RKBIN_URL, RKBIN_COMMIT, KERNEL_URL, KERNEL_SHA256
EOF
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --top) TOP="$2"; shift 2;;
        --deps-only) PATCHES=0; shift;;
        --patches-only) DEPS=0; shift;;
        --check) CHECK=1; DEPS=0; shift;;
        --reverse) REVERSE=1; shift;;
        --force) FORCE=1; shift;;
        -h|--help) usage; exit 0;;
        *) echo "patch.sh: unknown argument $1" >&2; usage;;
    esac
done

[[ -n "$TOP" ]] || TOP="$SCRIPT_DIR"
TOP=$(cd "$TOP" && pwd)
if [[ ! -f "$TOP/build/envsetup.sh" ]]; then
    echo "patch.sh: ERROR: $TOP is not a LineageOS tree (no build/envsetup.sh)." >&2
    echo "Run this from the tree after copying the patch repository, e.g.:" >&2
    echo "  cd rockchip-rk3588-lineageOS-24.0-repo && cp * ../lineageOS/ -rf" >&2
    exit 1
fi
if [[ ! -d "$TOP/device/rockchip" || ! -d "$TOP/hardware/rockchip" ]]; then
    echo "patch.sh: ERROR: device/rockchip and hardware/rockchip must be copied first." >&2
    exit 1
fi

UBOOT_URL=${UBOOT_URL:-https://github.com/baidxi/u-boot.git}
UBOOT_COMMIT=${UBOOT_COMMIT:-10fa803f541bf709f3085caa61ea76eb1c1e5df2}
ATF_URL=${ATF_URL:-https://github.com/baidxi/arm-trusted-firmware.git}
ATF_COMMIT=${ATF_COMMIT:-a69dfdc7067a77f65fe66a4911355dcec12185f3}
OPTEE_URL=${OPTEE_URL:-https://github.com/baidxi/optee_os.git}
OPTEE_COMMIT=${OPTEE_COMMIT:-a1d9beb179bdb329e4109010a2454ba72bce5590}
RKBIN_URL=${RKBIN_URL:-https://github.com/rockchip-linux/rkbin.git}
RKBIN_COMMIT=${RKBIN_COMMIT:-}
KERNEL_URL=${KERNEL_URL:-https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.18.67.tar.xz}
KERNEL_SHA256=${KERNEL_SHA256:-5101aecb9198c8153f6915b5f5186333b8e5f01b7f19ae465f39c14dc3a0a54c}

clone_dep() {
    local name=$1 url=$2 commit=$3 dir=$4
    local head
    if [[ -d "$TOP/$dir/.git" ]]; then
        head=$(git -C "$TOP/$dir" rev-parse HEAD 2>/dev/null || true)
        if [[ "$head" == "$commit" ]]; then
            echo "[patch] $name already at $commit"
            return 0
        fi
        if [[ $FORCE -eq 1 ]]; then
            echo "[patch] removing $dir (HEAD $head != $commit)"
            rm -rf "$TOP/$dir"
        else
            echo "[patch] ERROR: $dir is at $head, expected $commit." >&2
            echo "         Remove it manually or pass --force." >&2
            return 1
        fi
    elif [[ -e "$TOP/$dir" ]]; then
        if [[ $FORCE -eq 1 ]]; then
            echo "[patch] removing $dir"
            rm -rf "$TOP/$dir"
        else
            echo "[patch] ERROR: $dir exists but is not a git checkout." >&2
            echo "         Remove it manually or pass --force." >&2
            return 1
        fi
    fi

    echo "[patch] cloning $name"
    git clone "$url" "$TOP/$dir"
    if ! git -C "$TOP/$dir" checkout --detach "$commit" >/dev/null 2>&1; then
        git -C "$TOP/$dir" fetch origin "$commit" || true
        git -C "$TOP/$dir" checkout --detach "$commit"
    fi
}

if [[ $DEPS -eq 1 ]]; then
    echo "[patch] checking build dependencies"

    clone_dep "U-Boot" "$UBOOT_URL" "$UBOOT_COMMIT" "u-boot"
    clone_dep "ATF" "$ATF_URL" "$ATF_COMMIT" "ATF"
    clone_dep "OP-TEE" "$OPTEE_URL" "$OPTEE_COMMIT" "optee_os"

    # ATF has many optional submodules; only dtc is needed for the build.
    if [[ -f "$TOP/ATF/.gitmodules" ]]; then
        git -C "$TOP/ATF" submodule update --init --depth 1 -- contrib/dtc
    fi

    if [[ -n "$RKBIN_COMMIT" ]]; then
        clone_dep "rkbin" "$RKBIN_URL" "$RKBIN_COMMIT" "rkbin"
    elif [[ -d "$TOP/rkbin/.git" ]]; then
        echo "[patch] rkbin already present"
    elif [[ -e "$TOP/rkbin" ]]; then
        if [[ $FORCE -eq 1 ]]; then
            echo "[patch] removing non-git rkbin"
            rm -rf "$TOP/rkbin"
            echo "[patch] cloning rkbin"
            git clone --depth 1 "$RKBIN_URL" "$TOP/rkbin"
        else
            echo "[patch] rkbin already present (not a git checkout)"
        fi
    else
        echo "[patch] cloning rkbin"
        git clone --depth 1 "$RKBIN_URL" "$TOP/rkbin"
    fi

    mkdir -p "$TOP/kernel"
    KERNEL_TAR="$TOP/kernel/linux-6.18.67.tar.xz"
    if [[ -f "$KERNEL_TAR" ]]; then
        if echo "$KERNEL_SHA256  $KERNEL_TAR" | sha256sum -c - >/dev/null 2>&1; then
            echo "[patch] kernel tarball already present"
        elif [[ $FORCE -eq 1 ]]; then
            echo "[patch] removing mismatching kernel tarball"
            rm -f "$KERNEL_TAR"
        else
            echo "[patch] ERROR: $KERNEL_TAR has the wrong sha256." >&2
            exit 1
        fi
    fi
    if [[ ! -f "$KERNEL_TAR" ]]; then
        echo "[patch] downloading $KERNEL_URL"
        wget -c -O "$KERNEL_TAR.part" "$KERNEL_URL"
        echo "$KERNEL_SHA256  $KERNEL_TAR.part" | sha256sum -c -
        mv -f "$KERNEL_TAR.part" "$KERNEL_TAR"
    fi
fi

apply_patches() {
    local patch_dir="$TOP/patches"
    if [[ ! -d "$patch_dir" ]]; then
        echo "[patch] ERROR: patches directory not found: $patch_dir" >&2
        return 1
    fi

    local applied=0 skipped=0 failed=0
    local patch rel project proj
    while IFS= read -r patch; do
        [[ -f "$patch" ]] || continue
        rel=${patch#"$patch_dir"/}
        [[ "$rel" == *.patch ]] || continue
        base=${rel%.patch}
        project_part=${base#*-}
        [[ -n "$project_part" && "$project_part" != "$base" ]] || continue
        project=${project_part//__//}
        proj="$TOP/$project"

        if [[ ! -d "$proj/.git" ]]; then
            echo "[patch] ERROR: $project is not a git project" >&2
            failed=$((failed + 1))
            continue
        fi

        if [[ $REVERSE -eq 1 ]]; then
            if git -C "$proj" apply --reverse --check "$patch" >/dev/null 2>&1; then
                if [[ $CHECK -eq 0 ]]; then
                    git -C "$proj" apply --reverse "$patch"
                fi
                echo "[patch] reverse $project/$rel"
                applied=$((applied + 1))
            elif git -C "$proj" apply --check "$patch" >/dev/null 2>&1; then
                echo "[patch] not applied, nothing to reverse: $project/$rel"
                skipped=$((skipped + 1))
            else
                echo "[patch] ERROR: cannot reverse $project/$rel" >&2
                failed=$((failed + 1))
            fi
        else
            if git -C "$proj" apply --check "$patch" >/dev/null 2>&1; then
                if [[ $CHECK -eq 0 ]]; then
                    git -C "$proj" apply "$patch"
                fi
                echo "[patch] applied $project/$rel"
                applied=$((applied + 1))
            elif git -C "$proj" apply --reverse --check "$patch" >/dev/null 2>&1; then
                echo "[patch] already applied: $project/$rel"
                skipped=$((skipped + 1))
            else
                echo "[patch] ERROR: cannot apply $project/$rel" >&2
                failed=$((failed + 1))
            fi
        fi
    done < <(find "$patch_dir" -type f -name '*.patch' | LC_ALL=C sort)

    echo "[patch] patches: applied=$applied skipped=$skipped failed=$failed"
    [[ $failed -eq 0 ]]
}

if [[ $PATCHES -eq 1 ]]; then
    apply_patches
fi

if [[ $CHECK -eq 1 ]]; then
    echo "[patch] check complete"
    exit 0
fi

cat <<EOF

[patch] tree prepared. Next:
  cd $TOP
  source build/envsetup.sh
  lunch    # choose lineage_rk3588s_fily_8pro-cp2a-userdebug
  make     # or: m updateimg / make updateimg
EOF
