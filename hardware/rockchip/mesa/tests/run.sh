#!/bin/bash
#
# Copyright (C) 2026 The LineageOS Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

# Checks of the display path on the board over adb: that Mesa can import the
# buffers SurfaceFlinger hands it, video buffers (YUV) included, and that
# SurfaceFlinger survives a video layer.  Needs the NDK, javac, ffmpeg and a
# built tree (d8 and the framework classes).
#
#   run.sh import       import a gralloc buffer as a GL texture (all formats)
#   run.sh render       sample known YUV colors through the GPU
#   run.sh video        put a video layer on the display for a few seconds
#   run.sh thin         video layer with a two pixel high layer above it
#   run.sh <cmd> --overlay
#                       run <cmd> against the Mesa libraries staged in
#                       ../lib64 (build_mesa.sh's output) instead of the
#                       installed ones: they are overlaid on /vendor/lib64 in
#                       a mount namespace that lasts for the command only.
#                       librockchip_grallocinfo has to be installed already.
#
# "video" and "thin" report SurfaceFlinger's process id before and after; with
# the Mesa that cannot import video buffers, SurfaceFlinger aborts as soon as
# the video layer shows up ("Failed to create a valid texture ... format:35")
# and the framework restarts.

set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
top=${TOP:-$(cd "$here/../../../.." && pwd)}
ndk=${NDK:-$HOME/Android/Sdk/ndk/27.2.12479018}
device=/data/local/tmp/mesa-tests

cmd=${1:-import}
shift || true
overlay=false
[[ "${1:-}" == "--overlay" ]] && overlay=true

clang=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang
[[ -x $clang ]] || { echo "run.sh: no NDK compiler $clang (set NDK)" >&2; exit 1; }

out=$(mktemp -d)
for src in yuvimport_test yuvrender_test nsrun; do
    $clang -O2 -Wall -o "$out/$src" "$here/$src.c" -landroid -lEGL -lGLESv2 -llog
done
classes=$out/classes
mkdir -p "$classes"
framework=$top/out/soong/.intermediates/frameworks/base/framework-minus-apex/android_common/combined/framework.jar
# The tools use classes outside the NDK's android.jar (SurfaceControl), so they
# are compiled against the framework itself.
javac --release 17 -classpath "$framework" -d "$classes" "$here"/java/*.java
"$top/out/host/linux-x86/bin/d8" --min-api 34 --output "$out/tests.jar" \
    $(find "$classes" -name '*.class')

ffmpeg -hide_banner -loglevel error -y -f lavfi -i "smptebars=size=640x480:rate=30" \
    -t 30 -c:v libx264 -pix_fmt yuv420p -g 60 -preset ultrafast -crf 28 -an "$out/video.mp4"

adb shell "mkdir -p $device/ovl/upper/egl $device/ovl/work"
adb push "$out/yuvimport_test" "$out/yuvrender_test" "$out/nsrun" "$out/tests.jar" \
    "$out/video.mp4" "$device/" > /dev/null
adb shell "chmod 755 $device/yuvimport_test $device/yuvrender_test $device/nsrun; \
           chmod 644 $device/tests.jar $device/video.mp4"

# The mount namespace trick of nsrun.c: the overlay is visible to the command
# only and leaves nothing behind on the device.
run() {
    if $overlay; then
        for lib in lib64/egl/libEGL_mesa.so lib64/egl/libGLESv1_CM_mesa.so \
                   lib64/egl/libGLESv2_mesa.so lib64/libgallium_dri.so; do
            adb push "$here/../$lib" "$device/ovl/upper/${lib#lib64/}" 2>&1 | grep -v "1 file pushed" > /dev/null || true
        done
        adb shell "chmod 644 $device/ovl/upper/egl/*.so $device/ovl/upper/*.so"
        adb shell "su 0 $device/nsrun $*"
    else
        adb shell "$@"
    fi
}

java() {
    adb shell "CLASSPATH=$device/tests.jar app_process /system/bin $*"
}

sf_pid() { adb shell pidof surfaceflinger | tr -d '\r'; }

case "$cmd" in
    import)
        for args in "35 1080 1920 0" "35 640 480 0" "43 1080 1920 0" "1 1080 1920 0"; do
            echo "== AHardwareBuffer $args"
            run "$device/yuvimport_test $args" | grep -v "bad /etc/fstab"
        done
        ;;
    render)
        echo "== known YUV colors sampled through the GPU (black, white, red, gray)"
        run "$device/yuvrender_test 1080 1920" | grep -v "bad /etc/fstab"
        ;;
    video|thin)
        before=$(sf_pid)
        java VideoLayer "$device/video.mp4" 100 300 8 > /dev/null &
        video=$!
        if [[ $cmd == thin ]]; then
            sleep 2
            java ThinLayer 200 350 133 2 4 > /dev/null &
        fi
        sleep 4
        echo "SurfaceFlinger pid $before during the video: $(sf_pid)"
        wait
        after=$(sf_pid)
        echo "SurfaceFlinger pid after: $after"
        [[ $before == "$after" ]] || { echo "SurfaceFlinger restarted: see 'logcat -b crash'"; exit 1; }
        ;;
    *)
        echo "run.sh: unknown command $cmd" >&2
        exit 1
        ;;
esac
