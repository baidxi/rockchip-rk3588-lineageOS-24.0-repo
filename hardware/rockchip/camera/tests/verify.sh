#!/bin/bash
# Checks the camera stack of the running board and collects what a change is
# judged by.  Needs the board's tools on it (rkcam-snap, rkcam-tune: push
# out/target/product/rk3588s_fily_8pro/system/bin/{rkcam-snap,rkcam-tune} to
# /data/local/tmp) and the camera app (org.lineageos.aperture).
#
#   tests/verify.sh [TAG]
#
#   kernel    the sensor controls on the capture nodes, cacheable mappings,
#             the sensors' frame intervals, the binned mode of the back camera
#   photo     both cameras in photo mode: screenshot, frame rate and CPU of the HAL,
#             the HAL's 3A state (rkcam-tune status), a JPEG each
#   video     video mode of the back camera: a screenshot, a short recording
# The files go to out/camera-verify-<tag>/ on the host.
top=${top:-$(cd "$(dirname "$0")/../../.." && pwd)}
tag=${1:-$(date +%m%d-%H%M)}
out=${out:-$top/out/camera-verify-$tag}
snap=/data/local/tmp/rkcam-snap
mkdir -p "$out"
root() { adb shell "su 0 sh -c '$1'"; }
hal_pid() { adb shell pidof android.hardware.camera.provider-service.rockchip | tr -d '\r'; }

hal_cpu() {  # total CPU of the HAL, three samples averaged
    local pid; pid=$(hal_pid)
    [[ -n $pid ]] || { echo "hal not running"; return; }
    adb shell "top -b -n 2 -d 3 -p $pid | grep -E '^ *$pid '" | tail -1 | awk '{print "hal cpu " $9 "%"}'
}
preview() {  # preview NAME: screenshot, HAL state and load
    sleep "$1"
    adb exec-out screencap -p > "$out/$2.png"
    root "rkcam-tune status --camera $3" | tr -d '\r' | paste -sd' ' | sed "s/^/$2: /"
    hal_cpu
}

echo "== kernel" | tee "$out/summary.txt"
for node in 0 1; do
    root "$snap -d /dev/video$node -Q -n 40 -T" > "$out/video$node.txt" 2>&1
    grep -E "^fmt|^ctrl" "$out/video$node.txt" | sed "s/^/video$node: /" | tee -a "$out/summary.txt"
    python3 -I - "$out/video$node.txt" <<'EOF' | tee -a "$out/summary.txt"
import sys
ts = [int(l.split("ts=")[1]) for l in open(sys.argv[1]) if "ts=" in l]
d = sorted((b - a) / 1000.0 for a, b in zip(ts[15:], ts[16:]))
print("  frame interval %.3f ms (%.2f fps)" % (d[len(d) // 2], 1000.0 / d[len(d) // 2]) if d else "  no frames")
EOF
    root "$snap -d /dev/video$node -n 6 -s 4 -t" | grep -E "timing" | sed "s/^/video$node: /" | tee -a "$out/summary.txt"
done
root "$snap -d /dev/video0 -w 1632x1224 -n 12 -T" 2>&1 | grep -E "^fmt|s_fmt" | sed 's/^/binned mode: /' | tee -a "$out/summary.txt"

echo "== photo (back)" | tee -a "$out/summary.txt"
adb shell 'am force-stop org.lineageos.aperture; am start -a android.media.action.STILL_IMAGE_CAMERA' >/dev/null 2>&1
preview 6 back 0
adb shell 'input tap 600 1790; sleep 3; ls -t /sdcard/DCIM/Camera/*.jpg | head -1' | tr -d '\r' | tee -a "$out/summary.txt"
f=$(adb shell 'ls -t /sdcard/DCIM/Camera/*.jpg | head -1' | tr -d '\r'); adb pull "$f" "$out/back.jpg" >/dev/null 2>&1

echo "== photo (front)" | tee -a "$out/summary.txt"
adb shell 'input tap 1120 1803'   # switch camera
preview 6 front 1
adb shell 'input tap 600 1790; sleep 3' 
f=$(adb shell 'ls -t /sdcard/DCIM/Camera/*.jpg | head -1' | tr -d '\r'); adb pull "$f" "$out/front.jpg" >/dev/null 2>&1

echo "== video (back)" | tee -a "$out/summary.txt"
adb shell 'input tap 1120 1803; sleep 2; am start -a android.media.action.VIDEO_CAMERA' >/dev/null 2>&1
preview 6 video 0
adb shell 'input tap 600 1790; sleep 6; input tap 600 1790; sleep 3'
f=$(adb shell 'ls -t /sdcard/DCIM/Camera/*.mp4 | head -1' | tr -d '\r')
adb pull "$f" "$out/video.mp4" >/dev/null 2>&1
ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,width,height,r_frame_rate,nb_frames,duration -of default=nw=1 "$out/video.mp4" 2>&1 | paste -sd' ' | tee -a "$out/summary.txt"
adb shell 'logcat -d -s camera-rockchip:* camera-rockchip-iq:*' | grep -E "opened|sensor controls|IQ file|live tuning|no sensor" | tail -6 | cut -c32-200 | tee -a "$out/summary.txt"
echo "files: $out" | tee -a "$out/summary.txt"
