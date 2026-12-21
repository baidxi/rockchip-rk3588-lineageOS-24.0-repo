#!/bin/bash
# Checks the ISP path of the running board (kernel rkisp3 with CAM_HW_ISP 1
# in the board dts): the drivers came up, the media graph is what it should
# be, ISP0 delivers frames from the back camera without any 3A, and the image
# parameters (the V4L2 controls of the ISP) change the pictures.  No 3A runs:
# what counts is that data flows and the parameters take effect.
#
#   tests/verify-isp.sh [TAG]
#
# Needs rkisp-probe on the host (built with the NDK into out/rkisp-probe-ndk/
# or m rkisp-probe; pushed here).  The frames go to out/isp-verify-<tag>/ on
# the host as PNG, the numbers into summary.txt.
top=${top:-$(cd "$(dirname "$0")/../../../.." && pwd)}
tag=${1:-$(date +%m%d-%H%M)}
out=${out:-$top/out/isp-verify-$tag}
probe=${probe:-$top/out/rkisp-probe-ndk/rkisp-probe}
[[ -x $probe ]] || probe=$top/out/target/product/rk3588s_fily_8pro/system/bin/rkisp-probe
mkdir -p "$out"
root() { adb shell "su 0 sh -c '$1'" | tr -d '\r'; }

# A page fault of the write interface is logged for every retried write; on
# the serial console that flood starves the board (adb included).  The kernel
# log keeps everything, the console does not need it while testing.
console_level=$(root "cat /proc/sys/kernel/printk" | cut -d' ' -f1)
root "dmesg -n 1"
trap 'root "dmesg -n $console_level"' EXIT

iommu_irqs() { root "grep fdcb7f00 /proc/interrupts" | awk '{s=0; for (i=2; i<=9; i++) s+=$i; print s}'; }

echo "== kernel log" | tee "$out/summary.txt"
adb shell 'su 0 logcat -b kernel -d' 2>/dev/null | tr -d '\r' | sed 's/.* 0 0 //' > "$out/kernel.txt"
grep -iE "rkisp|vicap|rk-csi2|ov8858|gc5035|iommu.*(fdcb|fdcc|fdce)" "$out/kernel.txt" | grep -viE "probe of .* returned 517|iommu group" |
    cut -c1-170 | uniq | tail -12 | tee -a "$out/summary.txt"

echo "== media topology" | tee -a "$out/summary.txt"
adb push "$probe" /data/local/tmp/ >/dev/null || exit 1
root "chmod 755 /data/local/tmp/rkisp-probe" >/dev/null
root "/data/local/tmp/rkisp-probe" > "$out/topology.txt" 2>&1
grep -iE "^== media|entity|-> |format:" "$out/topology.txt" | cut -c1-150 | head -40 | tee -a "$out/summary.txt"

# The write interface's page faults so far: every capture is judged by it.
faults=$(iommu_irqs)
echo "== ISP0 IOMMU interrupts (page faults) before: $faults" | tee -a "$out/summary.txt"

# One capture: the sensor mode asked on the ISP's sink, the size asked on
# the mainpath (1632x1224 is the binned mode of the OV8858).  The file is
# the NV12 of exactly that size.
capture() {  # capture NAME SENSOR_MODE SIZE [PROBE OPTIONS]
    local name=$1 w h faults_now
    echo "== $1: sensor $2, mainpath $3 ${4:+($4)}" | tee -a "$out/summary.txt"
    timeout 90 adb shell "su 0 sh -c '/data/local/tmp/rkisp-probe --media rkisp0 --sensor $2 --stream $3 --frames 10 $4 \
          --write /data/local/tmp/isp.nv12'" 2>&1 | cut -c1-150 | tee "$out/$1.txt" |
        grep -E "^frame|frames a second|rkisp-probe:|written|mainpath" | tail -8 | tee -a "$out/summary.txt"
    faults_now=$(iommu_irqs)
    echo "  IOMMU interrupts: $faults_now" | tee -a "$out/summary.txt"
    if [[ "$faults_now" != "$faults" ]]; then
        echo "  RESULT: the write interface faulted: no further capture (a storm puts the board under)" | tee -a "$out/summary.txt"
        return 2
    fi
    w=${3%x*}
    h=${3#*x}
    adb exec-out "su 0 cat /data/local/tmp/isp.nv12" > "$out/$1.nv12" 2>/dev/null
    local bytes
    bytes=$(stat -c %s "$out/$1.nv12" 2>/dev/null)
    if [[ ${bytes:-0} -ne $((w * h * 3 / 2)) ]]; then
        echo "  no frame ($bytes bytes)" | tee -a "$out/summary.txt"
        return 1
    fi
    ffmpeg -v error -y -f rawvideo -pix_fmt nv12 -s "$3" -i "$out/$1.nv12" -frames:v 1 "$out/$1.png"
    python3 -I - "$out/$1.nv12" "$w" "$h" "$out/stats.txt" "$1" <<'EOF' | tee -a "$out/summary.txt"
import sys
path, w, h, stats, name = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4], sys.argv[5]
data = open(path, "rb").read()
y, uv = data[:w * h], data[w * h:w * h * 3 // 2]
ym, lo, hi = sum(y) / len(y), min(y), max(y)
um = sum(uv[0::2]) / (len(uv) // 2)
vm = sum(uv[1::2]) / (len(uv) // 2)
print("  luma: mean %.1f, min %d, max %d; chroma: Cb %.1f, Cr %.1f" % (ym, lo, hi, um, vm))
with open(stats, "a") as f:
    f.write("%s %.2f %.2f %.2f\n" % (name, ym, um, vm))
if hi == 0:
    print("  RESULT: the frames are empty")
elif hi - lo < 4:
    print("  RESULT: a flat picture, no image")
else:
    print("  RESULT: an image (look at the PNG)")
EOF
}

: > "$out/stats.txt"
capture binned 1632x1224 1280x960 || true
capture full 3264x2448 1920x1080 || true
capture odd 1632x1224 1280x952 || true

echo "== image parameters (switched inside one stream at frame 7: frames 2-6 against 11-15)" | tee -a "$out/summary.txt"
mkdir -p "$out/params"
reset='--set "Black Level=0" --set "White Balance Gains=256" --set "Color Correction Matrix=256,0,0,0,256,0,0,0,256" --set "Color Correction Luma Alpha=1024" --set "Gamma Out Enable=1"'
param() {  # param NAME 'CONTROL=VALUES'
    timeout 90 adb shell "su 0 sh -c '/data/local/tmp/rkisp-probe --media rkisp0 --sensor 1632x1224 --stream 1280x960 --frames 16 --stats $reset --set-live 7 \"$2\"'" > "$out/params/$1.txt" 2>&1
    faults_now=$(iommu_irqs)
    [[ "$faults_now" != "$faults" ]] && { echo "  $1: the write interface faulted" | tee -a "$out/summary.txt"; return 2; }
}
param ref 'Gamma Out Enable=1' || true
param bl64 'Black Level=64' || true
param wbred 'White Balance Gains=512,256,256,256' || true
param wbblue 'White Balance Gains=256,256,256,512' || true
param ccmred 'Color Correction Matrix=384,0,0,0,256,0,0,0,256' || true
param ccmblue 'Color Correction Matrix=256,0,0,0,256,0,0,0,384' || true
param gammaoff 'Gamma Out Enable=0' || true
param liveblue 'White Balance Gains=256,256,256,512' || true

python3 -I - "$out/params" <<'EOF' | tee -a "$out/summary.txt"
import re, sys, os
def means(name, lo, hi):
    p = "%s/%s.txt" % (sys.argv[1], name)
    if not os.path.exists(p):
        return None
    rows = []
    for line in open(p):
        m = re.match(r"stats (\d+): Y ([\d.]+) Cb ([\d.]+) Cr ([\d.]+)", line)
        if m and lo <= int(m.group(1)) <= hi:
            rows.append(tuple(float(m.group(i)) for i in (2, 3, 4)))
    if len(rows) < 4:
        return None
    return tuple(sum(r[i] for r in rows) / len(rows) for i in range(3))
# name, what moves, index (0 Y, 1 Cb, 2 Cr), the least it must move
checks = [("bl64", "luma", 0, 1.5), ("wbred", "Cr", 2, 1.0), ("wbblue", "Cb", 1, 1.0), ("ccmred", "Cr", 2, 1.0),
          ("ccmblue", "Cb", 1, 1.0), ("gammaoff", "luma", 0, 3.0), ("liveblue", "Cb", 1, 1.0)]
for name in ("ref",) + tuple(c[0] for c in checks):
    a, b = means(name, 2, 6), means(name, 11, 15)
    if not a or not b:
        print("  %-9s not enough frames" % name)
        continue
    verdict = ""
    for cname, what, idx, least in checks:
        if cname != name:
            continue
        d = b[idx] - a[idx]
        if name in ("bl64", "gammaoff"):
            d = a[idx] - b[idx]
        verdict = "%s %+.1f (at least %.1f) %s" % (what, d, least, "ok" if d >= least else "UNEXPECTED")
    print("  %-9s Y %5.1f Cb %6.1f Cr %6.1f -> Y %5.1f Cb %6.1f Cr %6.1f  %s" % ((name,) + a + b + (verdict,)))
EOF

echo "== kernel log while streaming" | tee -a "$out/summary.txt"
adb shell 'su 0 dmesg' | tr -d '\r' > "$out/dmesg-after.txt"
grep -iE "rkisp3|rk-vicap|rk-csi2|rk_iommu.*(fdcb|fdce)" "$out/dmesg-after.txt" | cut -c1-190 | tail -12 | tee -a "$out/summary.txt"
echo "  ISP0 IOMMU interrupts after: $(iommu_irqs) (before: $faults)" | tee -a "$out/summary.txt"

echo "== idle" | tee -a "$out/summary.txt"
sleep 4
root "cat /sys/devices/platform/fdcb0000.isp/power/runtime_status; \
      cat /sys/devices/platform/fdcb0000.isp/power/usage" 2>/dev/null | paste -sd' ' | sed 's/^/ISP0 power: /' | tee -a "$out/summary.txt"
root "cat /sys/devices/platform/fdce0000.video-capture/power/runtime_status" 2>/dev/null | sed 's/^/VICAP power: /' | tee -a "$out/summary.txt"
echo "files: $out" | tee -a "$out/summary.txt"
