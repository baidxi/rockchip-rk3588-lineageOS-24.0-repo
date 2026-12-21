#!/bin/bash
#
# list-devices.sh — list the lunch targets of every Rockchip product in the
# tree.  A substitute for the (broken) no-argument `lunch` menu: this tree's
# envsetup clears TARGET_PRODUCT/TARGET_RELEASE before dumping
# COMMON_LUNCH_CHOICES, and the empty-context product config fails, so bare
# `lunch` never prints a menu for any product.
#
# Usage: list-devices.sh [rockchip-family-filter]
#   list-devices.sh            # all families
#   list-devices.sh rk3588     # only paths under device/rockchip/rk3588/
#
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"
TOP="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
FILTER="${1:-}"

rc=1
for mk in "$TOP"/device/rockchip/*/AndroidProducts.mk; do
    [[ -e "$mk" ]] || continue
    family=$(basename "$(dirname "$mk")")
    if [[ -n "$FILTER" && "$family" != "$FILTER" ]]; then
        continue
    fi
    header="device/rockchip/$family:"
    echo "$header"
    # print each COMMON_LUNCH_CHOICES entry (backslash continuations joined)
    sed -n '/COMMON_LUNCH_CHOICES/,/^$/p' "$mk" | tr -d '\\' | tr '\n' ' ' \
        | tr -s ' ' '\n' | grep -E '^lineage_' | sed 's/^/  /'
    rc=0
done
exit $rc
