#!/bin/bash
#
# gen-bootimg.sh — pack an Android boot.img (header v2) for Rockchip boards.
#
# Packs the mainline kernel Image + board DTB (+ optional ramdisk) with
# mkbootimg.py so it can be flashed directly to the `boot` partition via:
#   upgrade_tool di -b boot.img
# and booted by mainline U-Boot's Android bootmeth (CONFIG_BOOTMETH_ANDROID).
#
# Usage:
#   gen-bootimg.sh --kernel FILE --dtb FILE --out FILE
#                  [--ramdisk FILE] [--cmdline STR] [--mkbootimg FILE]
#
set -euo pipefail

usage() {
    echo "Usage: $0 --kernel FILE --dtb FILE --out FILE [--ramdisk FILE] [--cmdline STR] [--mkbootimg FILE]" >&2
    exit 1
}

KERNEL=; DTB=; RAMDISK=; OUT=; CMDLINE=; MKBOOTIMG=
while [[ $# -gt 0 ]]; do
    case "$1" in
        --kernel) KERNEL="$2"; shift 2;;
        --dtb) DTB="$2"; shift 2;;
        --ramdisk) RAMDISK="$2"; shift 2;;
        --cmdline) CMDLINE="$2"; shift 2;;
        --mkbootimg) MKBOOTIMG="$2"; shift 2;;
        --out) OUT="$2"; shift 2;;
        *) echo "gen-bootimg.sh: unknown argument $1" >&2; usage;;
    esac
done
[[ -n "$KERNEL" && -n "$DTB" && -n "$OUT" ]] || usage

if [[ -z "$MKBOOTIMG" ]]; then
    SCRIPT_DIR="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"
    MKBOOTIMG="$SCRIPT_DIR/../../../../system/tools/mkbootimg/mkbootimg.py"
fi

[[ -f "$KERNEL" ]] || { echo "gen-bootimg.sh: kernel '$KERNEL' not found" >&2; exit 1; }
[[ -f "$DTB" ]] || { echo "gen-bootimg.sh: dtb '$DTB' not found" >&2; exit 1; }
[[ -f "$MKBOOTIMG" ]] || { echo "gen-bootimg.sh: mkbootimg '$MKBOOTIMG' not found" >&2; exit 1; }

mkdir -p "$(dirname "$OUT")"

args=(
    --header_version 2
    --kernel "$KERNEL"
    --dtb "$DTB"
    --pagesize 2048
    --base 0x10000000
    --kernel_offset 0x00008000
    --ramdisk_offset 0x01000000
    --second_offset 0x00f00000
    --tags_offset 0x00000100
    --dtb_offset 0x01f00000
    --output "$OUT"
)
if [[ -n "$RAMDISK" && -f "$RAMDISK" ]]; then
    args+=(--ramdisk "$RAMDISK")
fi
if [[ -n "$CMDLINE" ]]; then
    args+=(--cmdline "$CMDLINE")
fi

/usr/bin/python3 "$MKBOOTIMG" "${args[@]}"
