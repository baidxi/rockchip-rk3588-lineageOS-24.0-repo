#!/bin/bash
#
# flash-sd.sh — write the Rockchip boot firmware (idbloader + U-Boot) to an
# SD card / eMMC block device at the BootROM offsets, for boot verification.
#
# Layout (512-byte sectors, per the Rockchip BootROM):
#   sector 64    : idbloader.img (TPL DDR-init + SPL)
#   sector 16384 : u-boot.itb  (U-Boot proper + BL31 + OP-TEE)
# When u-boot-rockchip.bin is present (binman combined image) a single write
# of it at sector 64 covers both.
#
# Usage:
#   sudo device/rockchip/common/build/flash-sd.sh --device /dev/sdX \
#        --fw-dir out/target/product/rk3588
#
set -euo pipefail

DEVICE=; FW_DIR=out/target/product/rk3588
while [[ $# -gt 0 ]]; do
    case "$1" in
        --device) DEVICE="$2"; shift 2;;
        --fw-dir) FW_DIR="$2"; shift 2;;
        *) echo "flash-sd.sh: unknown argument $1" >&2; exit 1;;
    esac
done
[[ -n "$DEVICE" && -b "$DEVICE" ]] || { echo "flash-sd.sh: pass --device /dev/sdX (a block device)" >&2; exit 1; }
[[ $EUID -eq 0 ]] || { echo "flash-sd.sh: must run as root (sudo)" >&2; exit 1; }

if findmnt -rn -S "$DEVICE" >/dev/null 2>&1 || findmnt -rn -S "${DEVICE}p1" >/dev/null 2>&1 || findmnt -rn -S "${DEVICE}p2" >/dev/null 2>&1; then
    echo "flash-sd.sh: ERROR: $DEVICE (or its partitions) is mounted; unmount first" >&2
    exit 1
fi

echo "This will overwrite $DEVICE: $(blockdev --getsize64 "$DEVICE" 2>/dev/null) bytes"
read -r -p "Type the device name again to confirm: " CONFIRM
[[ "$CONFIRM" == "$(basename "$DEVICE")" ]] || { echo "aborted" >&2; exit 1; }

if [[ -f "$FW_DIR/u-boot-rockchip.bin" ]]; then
    dd if="$FW_DIR/u-boot-rockchip.bin" of="$DEVICE" seek=64 conv=notrunc bs=512 status=progress
    sync
    echo "flash-sd.sh: wrote u-boot-rockchip.bin (idbloader@64 + u-boot.itb) to $DEVICE"
else
    for f in idbloader.img u-boot.itb; do
        [[ -f "$FW_DIR/$f" ]] || { echo "flash-sd.sh: $FW_DIR/$f missing" >&2; exit 1; }
    done
    dd if="$FW_DIR/idbloader.img" of="$DEVICE" seek=64 conv=notrunc bs=512 status=progress
    dd if="$FW_DIR/u-boot.itb" of="$DEVICE" seek=16384 conv=notrunc bs=512 status=progress
    sync
    echo "flash-sd.sh: wrote idbloader.img@64 and u-boot.itb@16384 to $DEVICE"
fi

cat <<EOF

Next (boot verification, see device/rockchip/rk3588/BOOTING.md):
  1. Create a partition + FAT/ext4 filesystem on the remaining space, mount it
  2. Copy $FW_DIR/kernel -> /Image and $FW_DIR/dtbs/*.dtb -> /
  3. Copy device/rockchip/rk3588/boot/extlinux.conf -> /extlinux/extlinux.conf
  4. Serial console: 1500000 8N1, power on
EOF
