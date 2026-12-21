#!/bin/bash
#
# gen-updateimg.sh — pack Rockchip upgrade images from the images in
# $(PRODUCT_OUT), using the Rockchip pack tools from RKTools.
#
# This is the common, SoC-independent equivalent of the Rockchip SDK's
# RKTools/linux/Linux_Pack_Firmware/rockdev/mkupdate.sh flow.  The board
# selects the outputs with RK_UPGRADE_IMAGE, e.g.
#
#   RK_UPGRADE_IMAGE := update.img update_spi_nvme.img update_spi_sata.img
#
# The full package is always built because the SPI/NVMe/SATA variants are
# signed copies of it.  Only the files named in --images are copied to
# $(PRODUCT_OUT).
#
# The source tree is read-only inside the soong build, so the pack tools are
# copied into a writable stage directory and the images are linked into the
# conventional Image/ layout there:
#
#   loader.bin    -> Image/MiniLoaderAll.bin
#   u-boot.itb    -> Image/uboot.img
#   parameter.txt -> Image/parameter.txt
#   <partition>.img present in --out-dir -> Image/<partition>.img
#
# Usage:
#   gen-updateimg.sh --out-dir DIR --stage-dir DIR --tools DIR --platform NAME \
#                   --images "update.img [update_spi_nvme.img] [update_spi_sata.img]" \
#                   [--chip-id ID] [--loader FILE] [--uboot FILE] \
#                   [--parameter FILE] [--package-file FILE] \
#                   [--spinor-parameter FILE] [--spinor-package-file FILE]
#
set -euo pipefail

OUT_DIR=
STAGE_DIR=
TOOLS_DIR=
PLATFORM=
CHIP_ID=
IMAGES=
LOADER=
UBOOT=
PARAMETER=
PACKAGE_FILE=
SPINOR_PARAMETER=
SPINOR_PACKAGE_FILE=
LINK_DIR=

usage() {
    cat <<'EOF'
Usage: gen-updateimg.sh --out-dir DIR --stage-dir DIR --tools DIR --platform NAME
                        --images "update.img [update_spi_nvme.img] [update_spi_sata.img]"
                        [--chip-id ID] [--loader FILE] [--uboot FILE]
                        [--parameter FILE] [--package-file FILE]
                        [--spinor-parameter FILE] [--spinor-package-file FILE]

  --out-dir             directory holding parameter.txt and the partition images
  --stage-dir           writable work directory (default <out-dir>/obj/ROCKCHIP/updateimg)
  --tools               RKTools/linux/Linux_Pack_Firmware/rockdev
  --platform            TARGET_BOARD_PLATFORM (rk3588, rk356x, px30, ...)
  --images              space-separated output list; must contain update.img
  --chip-id             override the rkImageMaker chip id (e.g. -RK3588)
  --loader              MiniLoaderAll image (default <out-dir>/loader.bin)
  --uboot               uboot partition image (default <out-dir>/u-boot.itb)
  --parameter           partition table (default <out-dir>/parameter.txt)
  --package-file        optional custom full package-file
  --spinor-parameter    optional parameter-spinor.txt
  --spinor-package-file optional package-file-spinor
  --link-dir            optional directory to symlink the generated images into
EOF
    exit 1
}

die() {
    echo "gen-updateimg.sh: ERROR: $*" >&2
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --out-dir) OUT_DIR="$2"; shift 2;;
        --stage-dir) STAGE_DIR="$2"; shift 2;;
        --tools) TOOLS_DIR="$2"; shift 2;;
        --platform) PLATFORM="$2"; shift 2;;
        --chip-id) CHIP_ID="$2"; shift 2;;
        --images) IMAGES="$2"; shift 2;;
        --loader) LOADER="$2"; shift 2;;
        --uboot) UBOOT="$2"; shift 2;;
        --parameter) PARAMETER="$2"; shift 2;;
        --package-file) PACKAGE_FILE="$2"; shift 2;;
        --spinor-parameter) SPINOR_PARAMETER="$2"; shift 2;;
        --spinor-package-file) SPINOR_PACKAGE_FILE="$2"; shift 2;;
        --link-dir) LINK_DIR="$2"; shift 2;;
        -h|--help) usage; exit 0;;
        *) echo "gen-updateimg.sh: unknown argument $1" >&2; usage;;
    esac
done

[[ -n "$OUT_DIR" && -n "$TOOLS_DIR" && -n "$PLATFORM" && -n "$IMAGES" ]] || usage

abspath() {
    case "$1" in
        /*) printf '%s\n' "$1";;
        *) printf '%s\n' "$(pwd)/$1";;
    esac
}

OUT_DIR=$(abspath "$OUT_DIR")
TOOLS_DIR=$(abspath "$TOOLS_DIR")
[[ -n "$STAGE_DIR" ]] || STAGE_DIR="$OUT_DIR/obj/ROCKCHIP/updateimg"
STAGE_DIR=$(abspath "$STAGE_DIR")
[[ -n "$LOADER" ]] || LOADER="$OUT_DIR/loader.bin"
[[ -n "$UBOOT" ]] || UBOOT="$OUT_DIR/u-boot.itb"
[[ -n "$PARAMETER" ]] || PARAMETER="$OUT_DIR/parameter.txt"
LOADER=$(abspath "$LOADER")
UBOOT=$(abspath "$UBOOT")
PARAMETER=$(abspath "$PARAMETER")
if [[ -n "$PACKAGE_FILE" ]]; then
    PACKAGE_FILE=$(abspath "$PACKAGE_FILE")
fi
[[ -n "$SPINOR_PARAMETER" ]] || SPINOR_PARAMETER="$TOOLS_DIR/parameter-spinor.txt"
[[ -n "$SPINOR_PACKAGE_FILE" ]] || SPINOR_PACKAGE_FILE="$TOOLS_DIR/package-file-spinor"
SPINOR_PARAMETER=$(abspath "$SPINOR_PARAMETER")
SPINOR_PACKAGE_FILE=$(abspath "$SPINOR_PACKAGE_FILE")
if [[ -n "$LINK_DIR" ]]; then
    LINK_DIR=$(abspath "$LINK_DIR")
fi

[[ -d "$OUT_DIR" ]] || die "output directory not found: $OUT_DIR"
[[ -d "$TOOLS_DIR" ]] || die "pack tools not found: $TOOLS_DIR (set PRODUCT_UPDATEIMG_TOOLS or --tools)"
[[ -n "$STAGE_DIR" && "$STAGE_DIR" != "/" ]] || die "refusing to use stage directory '$STAGE_DIR'"

for tool in afptool rkImageMaker gen-package-file.sh; do
    [[ -f "$TOOLS_DIR/$tool" ]] || die "pack tool not found: $TOOLS_DIR/$tool"
done

# ---- output list ---------------------------------------------------------------
WANT_UPDATE=0
WANT_NVME=0
WANT_SATA=0
for image in $IMAGES; do
    case "$image" in
        update.img) WANT_UPDATE=1;;
        update_spi_nvme.img) WANT_NVME=1;;
        update_spi_sata.img) WANT_SATA=1;;
        *) die "unsupported image name '$image' in --images (expected update.img, update_spi_nvme.img or update_spi_sata.img)";;
    esac
done
[[ $WANT_UPDATE -eq 1 ]] || die "--images must include update.img"
NEED_SPINOR=0
if [[ $WANT_NVME -eq 1 || $WANT_SATA -eq 1 ]]; then
    NEED_SPINOR=1
fi

# ---- input checks --------------------------------------------------------------
for f in "$PARAMETER" "$LOADER" "$UBOOT"; do
    [[ -f "$f" ]] || die "required input not found: $f"
done
[[ -f "$OUT_DIR/boot.img" ]] || die "boot.img not found in $OUT_DIR (build bootimage first)"
if [[ $NEED_SPINOR -eq 1 ]]; then
    [[ -f "$SPINOR_PARAMETER" ]] || die "parameter-spinor.txt not found: $SPINOR_PARAMETER"
    [[ -f "$SPINOR_PACKAGE_FILE" ]] || die "package-file-spinor not found: $SPINOR_PACKAGE_FILE"
fi
if [[ -n "$PACKAGE_FILE" ]]; then
    [[ -f "$PACKAGE_FILE" ]] || die "custom package-file not found: $PACKAGE_FILE"
fi

# ---- stage ---------------------------------------------------------------------
echo "[rockchip] updateimg stage: $STAGE_DIR"
rm -rf "$STAGE_DIR"
mkdir -p "$STAGE_DIR/Image"

# The pack tools write logs/temp files next to themselves, so run copies from
# the writable stage directory instead of the read-only source tree.
for tool in afptool rkImageMaker gen-package-file.sh; do
    cp -f "$TOOLS_DIR/$tool" "$STAGE_DIR/$tool"
    chmod +x "$STAGE_DIR/$tool"
done
if [[ $NEED_SPINOR -eq 1 ]]; then
    cp -f "$SPINOR_PARAMETER" "$STAGE_DIR/parameter-spinor.txt"
    cp -f "$SPINOR_PACKAGE_FILE" "$STAGE_DIR/package-file-spinor"
fi

link() {
    ln -sfn "$1" "$2"
}

link "$PARAMETER" "$STAGE_DIR/Image/parameter.txt"
link "$LOADER" "$STAGE_DIR/Image/MiniLoaderAll.bin"
link "$UBOOT" "$STAGE_DIR/Image/uboot.img"

# Partition names from the CMDLINE mtdparts=... entry, userdata excluded like
# the Rockchip gen-package-file.sh does.  For each declared partition, link
# <partition>.img when it exists (or the name with a trailing _suffix removed).
partitions="$(awk '
    /^CMDLINE:/ {
        line = $0
        sub(/^.*mtdparts=[^:]*:/, "", line)
        n = split(line, a, ",")
        for (i = 1; i <= n; i++) {
            if (match(a[i], /\([^)]*\)/)) {
                name = substr(a[i], RSTART + 1, RLENGTH - 2)
                sub(/:.*/, "", name)
                if (name != "" && name != "userdata")
                    print name
            }
        }
    }' "$PARAMETER")"
[[ -n "$partitions" ]] || die "no partitions found in $PARAMETER"

while IFS= read -r partition; do
    [[ -n "$partition" ]] || continue
    if [[ -f "$OUT_DIR/$partition.img" ]]; then
        link "$OUT_DIR/$partition.img" "$STAGE_DIR/Image/$partition.img"
    else
        base="${partition%_*}"
        if [[ -n "$base" && "$base" != "$partition" && -f "$OUT_DIR/$base.img" ]]; then
            link "$OUT_DIR/$base.img" "$STAGE_DIR/Image/$partition.img"
        fi
    fi
done <<< "$partitions"

# A declared boot/super partition without an image would produce a broken
# upgrade package; fail early instead of letting afptool/rkImageMaker reject it.
if grep -qx 'boot' <<< "$partitions" && [[ ! -e "$STAGE_DIR/Image/boot.img" ]]; then
    die "parameter.txt declares a boot partition but boot.img is missing"
fi
if grep -qx 'super' <<< "$partitions" && [[ ! -e "$STAGE_DIR/Image/super.img" ]]; then
    die "parameter.txt declares a super partition but super.img is missing"
fi

# ---- package-file --------------------------------------------------------------
echo "[rockchip] generating package-file"
if [[ -n "$PACKAGE_FILE" ]]; then
    cp -f "$PACKAGE_FILE" "$STAGE_DIR/package-file-tmp"
else
    if ! (cd "$STAGE_DIR" && bash ./gen-package-file.sh Image > package-file-tmp); then
        die "gen-package-file.sh failed"
    fi
fi
[[ -s "$STAGE_DIR/package-file-tmp" ]] || die "package-file-tmp is empty"

# ---- chip id -------------------------------------------------------------------
if [[ -n "$CHIP_ID" ]]; then
    [[ "$CHIP_ID" == -* ]] || CHIP_ID="-$CHIP_ID"
else
    case "$PLATFORM" in
        rk3588|rk3588s) CHIP_ID="-RK3588";;
        rk356x|rk3568) CHIP_ID="-RK3568";;
        px30) CHIP_ID="-RKPX30";;
        rk3399|rk3399pro) CHIP_ID="-RK330C";;
        rk3326) CHIP_ID="-RK3326";;
        rk3368) CHIP_ID="-RK330A";;
        rk322x) CHIP_ID="-RK322A";;
        rk3328) CHIP_ID="-RK322H";;
        rk3288) CHIP_ID="-RK32";;
        rk3126c) CHIP_ID="-RK312A";;
        *) die "no chip id for platform '$PLATFORM'; set PRODUCT_UPDATEIMG_CHIP (e.g. -RK3588)";;
    esac
fi

# ---- pack ----------------------------------------------------------------------
run() {
    echo "[rockchip] + $*"
    "$@" || die "command failed: $*"
}

cd "$STAGE_DIR"
echo "[rockchip] packing update.img with chip id $CHIP_ID"

# 1) The full package.  This is both the normal update.img and the input of
#    the PCIe/SATA variants below.
run ./afptool -pack ./ Image/update.img package-file-tmp
run ./rkImageMaker "$CHIP_ID" Image/MiniLoaderAll.bin Image/update.img \
    update.img -os_type:androidos

# 2) Storage-medium variants, signed from the full package.  They must be
#    made before Image/update.img is repacked with the SPINOR package-file.
if [[ $WANT_NVME -eq 1 ]]; then
    run ./rkImageMaker "$CHIP_ID" Image/MiniLoaderAll.bin Image/update.img \
        pcie_update.img -os_type:androidos -storage:PCIE
fi
if [[ $WANT_SATA -eq 1 ]]; then
    run ./rkImageMaker "$CHIP_ID" Image/MiniLoaderAll.bin Image/update.img \
        sata_update.img -os_type:androidos -storage:SATA
fi

# 3) SPINOR package and the merged SPI/NVMe or SPI/SATA images.
if [[ $NEED_SPINOR -eq 1 ]]; then
    run ./afptool -pack ./ Image/update.img package-file-spinor
    run ./rkImageMaker "$CHIP_ID" Image/MiniLoaderAll.bin Image/update.img \
        spinor_update.img -os_type:androidos -storage:SPINOR
    if [[ $WANT_NVME -eq 1 ]]; then
        run ./rkImageMaker -merge update_spi_nvme.img spinor_update.img pcie_update.img
    fi
    if [[ $WANT_SATA -eq 1 ]]; then
        run ./rkImageMaker -merge update_spi_sata.img spinor_update.img sata_update.img
    fi
fi

# ---- install -------------------------------------------------------------------
[[ -s "$STAGE_DIR/update.img" ]] || die "afptool/rkImageMaker produced no update.img"
mv -f "$STAGE_DIR/update.img" "$OUT_DIR/update.img"

if [[ $WANT_NVME -eq 1 ]]; then
    [[ -s "$STAGE_DIR/update_spi_nvme.img" ]] || die "update_spi_nvme.img was not produced"
    mv -f "$STAGE_DIR/update_spi_nvme.img" "$OUT_DIR/update_spi_nvme.img"
fi
if [[ $WANT_SATA -eq 1 ]]; then
    [[ -s "$STAGE_DIR/update_spi_sata.img" ]] || die "update_spi_sata.img was not produced"
    mv -f "$STAGE_DIR/update_spi_sata.img" "$OUT_DIR/update_spi_sata.img"
fi

# Keep the small package-file for inspection, drop the large intermediates.
rm -f "$STAGE_DIR/Image/update.img" \
      "$STAGE_DIR/pcie_update.img" \
      "$STAGE_DIR/sata_update.img" \
      "$STAGE_DIR/spinor_update.img"

echo "[rockchip] upgrade images in $OUT_DIR:"
for image in update.img update_spi_nvme.img update_spi_sata.img; do
    if [[ -f "$OUT_DIR/$image" ]]; then
        printf '  %s (%s bytes)\n' "$image" "$(stat -c %s "$OUT_DIR/$image")"
    fi
done

# Convenience links for the rkdev/ tree.  The source tree is read-only inside
# the soong sandbox, so this is best effort: mk-rkdev.sh creates the same links
# when it runs outside the build.
if [[ -n "$LINK_DIR" ]]; then
    if mkdir -p "$LINK_DIR" 2>/dev/null; then
        link_ok=1
        for image in update.img update_spi_nvme.img update_spi_sata.img; do
            [[ -f "$OUT_DIR/$image" ]] || continue
            ln -sfn "$OUT_DIR/$image" "$LINK_DIR/$image" 2>/dev/null || link_ok=0
        done
        if [[ $link_ok -eq 1 ]]; then
            echo "[rockchip] linked upgrade images into $LINK_DIR"
        else
            echo "[rockchip] note: could not link all images into $LINK_DIR; run mk-rkdev.sh after the build" >&2
        fi
    else
        echo "[rockchip] note: cannot write $LINK_DIR (read-only source tree); run mk-rkdev.sh after the build" >&2
    fi
fi
echo "[rockchip] package-file: $STAGE_DIR/package-file-tmp"
