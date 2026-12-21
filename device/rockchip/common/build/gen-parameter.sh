#!/bin/bash
#
# gen-parameter.sh — generate a Rockchip parameter.txt (loader partition
# table for upgrade_tool / rkdeveloptool) aligned with the mainline boot
# chain layout.
#
# Layout contract with mainline U-Boot:
#   - sectors 64..     : idbloader (rkbin TPL + SPL), written by `upgrade_tool ul`
#   - sector 0x4000    : u-boot.itb (FIT = U-Boot + BL31 + TEE).  SPL reads the
#     FIT from CONFIG_SYS_MMCSD_RAW_MODE_U_BOOT_SECTOR=0x4000, so the first
#     partition is (uboot) starting at 0x4000.  BL31/TEE live inside the FIT
#     (no separate trust partition).
#
# Usage:
#   gen-parameter.sh --machine NAME --mtdparts "MTDPARTS" [--cmdline-extra S]
#                    --out FILE
#
set -euo pipefail

MACHINE=; MTDPARTS=; CMDLINE_EXTRA=; OUT=
while [[ $# -gt 0 ]]; do
    case "$1" in
        --machine) MACHINE="$2"; shift 2;;
        --mtdparts) MTDPARTS="$2"; shift 2;;
        --cmdline-extra) CMDLINE_EXTRA="$2"; shift 2;;
        --out) OUT="$2"; shift 2;;
        *) echo "gen-parameter.sh: unknown argument $1" >&2; exit 1;;
    esac
done
[[ -n "$MACHINE" && -n "$MTDPARTS" && -n "$OUT" ]] || { echo "gen-parameter.sh: --machine/--mtdparts/--out required" >&2; exit 1; }

CMDLINE="console=ttyS2,1500000n8"
[[ -n "$CMDLINE_EXTRA" ]] && CMDLINE="$CMDLINE $CMDLINE_EXTRA"

mkdir -p "$(dirname "$OUT")"
cat > "$OUT" <<EOF
FIRMWARE_VER: 1.0
MACHINE_MODEL: $MACHINE
MACHINE_ID: 007
MANUFACTURER: Rockchip
MAGIC: 0x5041524B
ATAG: 0x00200800
MACHINE: $MACHINE
CHECK_MASK: 0x80
TYPE: GPT
CMDLINE:$CMDLINE mtdparts=rk29xxnand:$MTDPARTS
EOF
echo "gen-parameter.sh: wrote $OUT"
