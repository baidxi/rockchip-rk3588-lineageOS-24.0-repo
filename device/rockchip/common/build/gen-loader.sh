#!/bin/bash
#
# gen-loader.sh — pack the Rockchip MiniLoaderAll ("loader") taken by
# `upgrade_tool ul` (UpgradeLoader) and `upgrade_tool db` (DownloadBoot).
#
# Built with rkbin's boot_merger from a MINIALL.ini template:
#   471 entry : DDR-init blob (sent first, brings up DRAM)
#   472 entry : usbplug (USB download agent, runs from RAM)
#   loader    : FlashData + FlashBoot — what `ul` writes as the idbloader
#
# The DDR entries (471 and FlashData) are replaced with --tpl, i.e. the
# board's PRODUCT_UBOOT_TPL, so the loader and idbloader.img share one DDR
# blob whatever the template's default was.
#
# boot_merger >= 1.35 takes chip, version, output path, entries and flags on
# the command line and IGNORES the ini's [VERSION]/[SYSTEM]/[FLAG]/Sleep
# sections, so they are mapped explicitly (verified against the tool and the
# official loader shipped in rkbin/img):
#   [CHIP_NAME] NAME -> -c -<NAME>    [VERSION]       -> -v MAJOR.MINOR
#   NEWIDB=true      -> -n            Sleep           -> -d
#   RC4_OFF=true     -> -r bit 1      471_RC4_OFF=true -> -r bit 2
# boot_merger stops parsing options after -r, so -r must come last.
#
# boot_merger treats the directory holding its own executable as its "program
# data" dir and writes log/ plus a temporary UsbHead.bin there. The source
# tree is read-only inside the soong build, so a copy of the tool is run from
# a writable work dir (default: <out>/../obj/ROCKCHIP/loader).
#
# Usage:
#   gen-loader.sh --ini FILE --tpl DDR_BLOB --out FILE
#                 [--boot-merger BIN] [--work-dir DIR]
#
set -euo pipefail

INI=; TPL=; OUT=; BOOT_MERGER=; WORK=
while [[ $# -gt 0 ]]; do
    case "$1" in
        --work-dir) WORK="$2"; shift 2;;
        --ini) INI="$2"; shift 2;;
        --tpl) TPL="$2"; shift 2;;
        --out) OUT="$2"; shift 2;;
        --boot-merger) BOOT_MERGER="$2"; shift 2;;
        *) echo "gen-loader.sh: unknown argument $1" >&2; exit 1;;
    esac
done
[[ -n "$INI" && -n "$TPL" && -n "$OUT" ]] || { echo "gen-loader.sh: --ini/--tpl/--out required" >&2; exit 1; }

abspath() {
    case "$1" in
        /*) printf '%s\n' "$1";;
        *) printf '%s\n' "$(pwd)/$1";;
    esac
}
INI=$(abspath "$INI")
TPL=$(abspath "$TPL")
OUT=$(abspath "$OUT")
[[ -n "$WORK" ]] || WORK="$(dirname "$OUT")/obj/ROCKCHIP/loader"
WORK=$(abspath "$WORK")
for f in "$INI" "$TPL"; do
    [[ -f "$f" ]] || { echo "gen-loader.sh: $f not found" >&2; exit 1; }
done

# ini lives at <rkbin>/RKBOOT/<chip>MINIALL.ini; blob paths are rkbin-relative
RKBIN_ROOT="$(cd "$(dirname "$INI")/.." && pwd)"
BOOT_MERGER=${BOOT_MERGER:-$RKBIN_ROOT/tools/boot_merger}
[[ -x "$BOOT_MERGER" ]] || { echo "gen-loader.sh: boot_merger not executable: $BOOT_MERGER" >&2; exit 1; }
mkdir -p "$WORK"
if [[ ! -f "$WORK/boot_merger" || "$BOOT_MERGER" -nt "$WORK/boot_merger" ]]; then
    cp -f "$BOOT_MERGER" "$WORK/boot_merger"
fi

# getval SECTION KEY: value of KEY= inside [SECTION] (CR-stripped)
getval() {
    tr -d '\r' < "$INI" | awk -v sec="[$1]" -v key="$2=" '
        /^\[/ { cur = $0; next }
        cur == sec && index($0, key) == 1 { print substr($0, length(key) + 1); exit }'
}
# rkbin-relative blob path -> absolute
res() { case "$1" in /*) printf '%s\n' "$1";; *) printf '%s\n' "$RKBIN_ROOT/$1";; esac; }

CHIP=$(getval CHIP_NAME NAME)
VER="$(getval VERSION MAJOR).$(getval VERSION MINOR)"
[[ -n "$CHIP" && "$(getval VERSION MAJOR)" && "$(getval VERSION MINOR)" ]] || {
    echo "gen-loader.sh: $INI lacks [CHIP_NAME] NAME or [VERSION] MAJOR/MINOR" >&2; exit 1; }

# entries, in ini order; the first 471 and FlashData are the board's DDR blob
E471=(); E472=(); ELOADER=()
for i in $(seq 1 "$(getval CODE471_OPTION NUM)"); do
    [[ $i -eq 1 ]] && E471+=("$TPL") || E471+=("$(res "$(getval CODE471_OPTION "Path$i")")")
done
for i in $(seq 1 "$(getval CODE472_OPTION NUM)"); do
    E472+=("$(res "$(getval CODE472_OPTION "Path$i")")")
done
i=1
while :; do
    name=$(getval LOADER_OPTION "LOADER$i")
    [[ -n "$name" ]] || break
    if [[ "$name" == FlashData ]]; then
        ELOADER+=("$TPL")
    else
        ELOADER+=("$(res "$(getval LOADER_OPTION "$name")")")
    fi
    i=$((i + 1))
done
[[ ${#E471[@]} -ge 1 && ${#E472[@]} -ge 1 && ${#ELOADER[@]} -ge 1 ]] || {
    echo "gen-loader.sh: $INI needs at least one 471, 472 and loader entry" >&2; exit 1; }
for f in "${E471[@]}" "${E472[@]}" "${ELOADER[@]}"; do
    [[ -f "$f" ]] || { echo "gen-loader.sh: entry blob $f not found" >&2; exit 1; }
done

# header options the new boot_merger no longer takes from the ini
OPTS=()
[[ "$(getval SYSTEM NEWIDB)" == "true" ]] && OPTS+=(-n)
sleep=$(getval CODE471_OPTION Sleep)
[[ -n "$sleep" ]] && { [[ "$sleep" =~ ^[0-9]+$ ]] || { echo "gen-loader.sh: bad Sleep='$sleep'" >&2; exit 1; }; OPTS+=(-d "$sleep"); }
RC4=0
[[ "$(getval FLAG RC4_OFF)" == "true" ]] && RC4=$((RC4 | 1))
[[ "$(getval FLAG 471_RC4_OFF)" == "true" ]] && RC4=$((RC4 | 2))

ARGS=()
for f in "${E471[@]}"; do ARGS+=(-1 "$f"); done
for f in "${E472[@]}"; do ARGS+=(-2 "$f"); done
for f in "${ELOADER[@]}"; do ARGS+=(-3 "$f"); done

mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"
MERGER_LOG=$("$WORK/boot_merger" pack -c "-$CHIP" -v "$VER" ${OPTS[@]+"${OPTS[@]}"} "${ARGS[@]}" -o "$OUT" "$INI" \
    $([[ $RC4 -ne 0 ]] && printf -- '-r %d' "$RC4") 2>&1) || { printf '%s\n' "$MERGER_LOG" >&2; exit 1; }

# boot_merger reports errors on stdout and still exits 0 — verify the result
MAGIC=$(head -c 4 "$OUT" 2>/dev/null || true)
if [[ ! -f "$OUT" || $(stat -c %s "$OUT") -le 1024 || ( "$MAGIC" != "BOOT" && "$MAGIC" != "LDR " ) ]]; then
    printf '%s\n' "$MERGER_LOG" >&2
    echo "gen-loader.sh: ERROR: boot_merger produced no valid loader at $OUT" >&2
    rm -f "$OUT"
    exit 1
fi
echo "gen-loader.sh: packed $OUT ($(stat -c %s "$OUT") bytes, format '$MAGIC', DDR=$(basename "$TPL"))"
