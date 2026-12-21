#!/bin/bash
#
# Cross-build Mesa for the Android vendor partition with the Android NDK and
# stage the EGL/GLES driver as prebuilts (hardware/rockchip/mesa).
#
# AOSP's soong build of external/mesa3d only covers what Cuttlefish needs and
# builds no hardware DRI driver, so the Panfrost driver for the Mali-G610 on
# the panthor kernel driver is built here from the same sources with Meson.
#
# Panfrost compiles its OpenCL C kernels at build time with host tools (Mesa's
# mesa_clc, panfrost_compile and vtn_bindgen2), so those are built natively
# from the same sources first. The host needs LLVM, SPIRV-Tools, libclc with
# the spirv-mesa3d module and LLVMSPIRVLib development packages; PKG_CONFIG_PATH,
# LLVM_CONFIG and LD_LIBRARY_PATH are passed through to the native build.
#
# usage:
#   build_mesa.sh --ndk DIR --mesa DIR --libdrm DIR --out DIR --install-dir DIR
#                 [--arch aarch64|arm] [--api 34] [--gallium-drivers panfrost]
#                 [--host-tools DIR] [--jobs N]
#   (the build host also needs patchelf)
#
# libdrm is built first from the AOSP source and is only linked against; at
# runtime the driver binds to the vendor libdrm.so of the platform, which is
# built from the same source.  Unstripped libraries are kept in --out for
# symbolization.
#
# The Mesa sources carry one local change, kept as a patch next to this script
# (mesa/0001-u_gralloc-rockchip.patch): a gralloc backend that asks
# librockchip_grallocinfo (hardware/rockchip/grallocinfo, built by the
# platform) for the DRM format and plane layout of a buffer.  Without it Mesa
# falls back to a gralloc0 path that cannot describe the video buffers of
# minigbm, and SurfaceFlinger aborts whenever it has to compose one with the
# GPU (for example during a rotation with a video on screen).
#
set -euo pipefail

usage() {
    echo "Usage: $0 --ndk DIR --mesa DIR --libdrm DIR --out DIR --install-dir DIR \\"
    echo "               [--arch aarch64|arm] [--api 34] [--gallium-drivers panfrost] \\"
    echo "               [--host-tools DIR] [--jobs N]"
    exit 1
}

NDK=; MESA=; LIBDRM=; OUT=; INSTALL_DIR=; HOST_TOOLS=; ARCH=aarch64; API=34
GALLIUM_DRIVERS=panfrost; JOBS=

while [[ $# -gt 0 ]]; do
    case "$1" in
        --ndk) NDK="$2"; shift 2;;
        --mesa) MESA="$2"; shift 2;;
        --libdrm) LIBDRM="$2"; shift 2;;
        --out) OUT="$2"; shift 2;;
        --install-dir) INSTALL_DIR="$2"; shift 2;;
        --host-tools) HOST_TOOLS="$2"; shift 2;;
        --arch) ARCH="$2"; shift 2;;
        --api) API="$2"; shift 2;;
        --gallium-drivers) GALLIUM_DRIVERS="$2"; shift 2;;
        --jobs) JOBS="$2"; shift 2;;
        *) echo "build_mesa.sh: unknown argument $1" >&2; usage;;
    esac
done
[[ -n "$NDK" && -n "$MESA" && -n "$LIBDRM" && -n "$OUT" && -n "$INSTALL_DIR" ]] || usage

abspath() {
    case "$1" in
        /*) printf '%s\n' "$1";;
        *) printf '%s\n' "$(pwd)/$1";;
    esac
}
NDK=$(abspath "$NDK"); MESA=$(abspath "$MESA"); LIBDRM=$(abspath "$LIBDRM")
OUT=$(abspath "$OUT"); INSTALL_DIR=$(abspath "$INSTALL_DIR")
[[ -n "$HOST_TOOLS" ]] && HOST_TOOLS=$(abspath "$HOST_TOOLS")

# The C header of librockchip_grallocinfo for the Mesa backend of the patch
# mentioned above.
GRALLOCINFO_INC=${GRALLOCINFO_INC:-$(abspath "$INSTALL_DIR/../grallocinfo/include")}
[[ -f "$MESA/src/util/u_gralloc/u_gralloc_rockchip.c" ]] || {
    echo "build_mesa.sh: $MESA has no src/util/u_gralloc/u_gralloc_rockchip.c; apply the" >&2
    echo "              patch(es) next to this script to the Mesa sources first" >&2
    exit 1
}

case "$ARCH" in
    aarch64) TRIPLE=aarch64-linux-android; CPU_FAMILY=aarch64; LIBARCH=lib64;;
    arm)     TRIPLE=arm-linux-androideabi; CPU_FAMILY=arm;     LIBARCH=lib;;
    *) echo "build_mesa.sh: unsupported arch $ARCH" >&2; exit 1;;
esac

TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
CC="$TOOLCHAIN/bin/$TRIPLE$API-clang"
[[ -x "$CC" ]] || { echo "build_mesa.sh: no NDK compiler $CC" >&2; exit 1; }
SYSROOT="$TOOLCHAIN/sysroot"
STRIP="$TOOLCHAIN/bin/llvm-strip"

[[ -n "$JOBS" ]] || JOBS=${ROCKCHIP_JOBS:-$(nproc)}

mkdir -p "$OUT" "$OUT/pkgconfig"

# ---- host tools --------------------------------------------------------------
# mesa_clc, panfrost_compile and vtn_bindgen2, from a native build of the same
# sources. Only needed for the build; never installed.
HOST_TOOLS=${HOST_TOOLS:-$OUT/native}
if [[ ! -x "$HOST_TOOLS/src/compiler/clc/mesa_clc" ||
      ! -x "$HOST_TOOLS/src/panfrost/clc/panfrost_compile" ||
      ! -x "$HOST_TOOLS/src/compiler/spirv/vtn_bindgen2" ]]; then
    echo "[rockchip] building Mesa host tools in $HOST_TOOLS"
    rm -rf "$HOST_TOOLS"
    meson setup "$HOST_TOOLS" "$MESA" --buildtype release \
        -Dllvm=enabled -Dgallium-drivers="$GALLIUM_DRIVERS" -Dvulkan-drivers= \
        -Dplatforms= -Degl=disabled -Dgbm=disabled \
        -Dgles1=disabled -Dgles2=disabled -Dglx=disabled -Dglvnd=disabled \
        -Dmesa-clc=enabled -Dprecomp-compiler=enabled \
        -Dtools= -Dvideo-codecs= \
        -Dxmlconfig=disabled -Dexpat=disabled -Dzstd=disabled -Dlibunwind=disabled \
        > "$OUT/log-host-setup.txt" 2>&1 || { tail -20 "$OUT/log-host-setup.txt"; exit 1; }
    ninja -C "$HOST_TOOLS" -j "$JOBS" \
        src/compiler/clc/mesa_clc src/panfrost/clc/panfrost_compile \
        src/compiler/spirv/vtn_bindgen2 > "$OUT/log-host-build.txt" 2>&1 \
        || { grep -v '^\[' "$OUT/log-host-build.txt" | tail -20; exit 1; }
fi
HOST_BIN="$HOST_TOOLS/src/compiler/clc:$HOST_TOOLS/src/panfrost/clc:$HOST_TOOLS/src/compiler/spirv"

# ---- cross file --------------------------------------------------------------
# The NDK ships zlib without a pkg-config file.
cat > "$OUT/pkgconfig/zlib.pc" <<EOF
prefix=$SYSROOT
libdir=$SYSROOT/usr/lib/$TRIPLE/$API
includedir=$SYSROOT/usr/include

Name: zlib
Description: zlib compression library
Version: 1.3
Libs: -L\${libdir} -lz
Cflags: -I\${includedir}
EOF

cat > "$OUT/cross.ini" <<EOF
[binaries]
c = '$CC'
cpp = '${CC}++'
ar = '$TOOLCHAIN/bin/llvm-ar'
strip = '$STRIP'
pkg-config = 'pkg-config'

[built-in options]
pkg_config_path = ['$OUT/pkgconfig', '$OUT/sysroot/lib/pkgconfig']
# The platform has no libc++_shared: link the static C++ runtime in.
c_link_args = ['-static-libstdc++']
cpp_link_args = ['-static-libstdc++']

[host_machine]
system = 'android'
cpu_family = '$CPU_FAMILY'
cpu = 'armv8'
endian = 'little'
EOF

echo "[rockchip] building libdrm ($(basename "$LIBDRM"))"
rm -rf "$OUT/libdrm"
meson setup "$OUT/libdrm" "$LIBDRM" --cross-file "$OUT/cross.ini" \
    --prefix "$OUT/sysroot" --buildtype release --strip \
    -Dlibkms=false \
    -Dintel=disabled -Dradeon=disabled -Damdgpu=disabled -Dnouveau=disabled \
    -Dvmwgfx=disabled -Domap=disabled -Dexynos=disabled -Dfreedreno=disabled \
    -Dtegra=disabled -Dvc4=disabled -Detnaviv=disabled \
    -Dcairo-tests=disabled -Dman-pages=disabled -Dvalgrind=disabled \
    -Dinstall-test-programs=false -Dudev=false -Dtests=false \
    > "$OUT/log-libdrm-setup.txt" 2>&1 || { tail -20 "$OUT/log-libdrm-setup.txt"; exit 1; }
ninja -C "$OUT/libdrm" -j "$JOBS" install

echo "[rockchip] building Mesa ($(basename "$MESA")), gallium: $GALLIUM_DRIVERS"
rm -rf "$OUT/mesa" "$OUT/stage"
PATH="$HOST_BIN:$PATH" meson setup "$OUT/mesa" "$MESA" --cross-file "$OUT/cross.ini" \
    --prefix "$OUT/stage" --buildtype release \
    -Dplatforms=android -Dplatform-sdk-version="$API" \
    -Dandroid-stub=true -Dandroid-libbacktrace=disabled -Dlibunwind=disabled \
    -Degl=enabled -Dgbm=disabled -Dgles1=enabled -Dgles2=enabled \
    -Dglx=disabled -Dglvnd=disabled -Dshared-glapi=enabled \
    -Dllvm=disabled -Dgallium-drivers="$GALLIUM_DRIVERS" -Dvulkan-drivers= \
    -Dspirv-tools=disabled \
    -Dxmlconfig=disabled -Dexpat=disabled -Dzstd=disabled \
    -Ddri-drivers-path="/vendor/$LIBARCH/dri" \
    -Dvideo-codecs= -Dtools= -Dperfetto=false \
    -Dmesa-clc=system -Dprecomp-compiler=system \
    -Dc_args="-I$GRALLOCINFO_INC" \
    > "$OUT/log-mesa-setup.txt" 2>&1 || { tail -20 "$OUT/log-mesa-setup.txt"; exit 1; }
PATH="$HOST_BIN:$PATH" ninja -C "$OUT/mesa" -j "$JOBS" install

# Stage as docs/android.rst in Mesa describes: the Android EGL loader opens
# libEGL_<ro.hardware.egl>.so and the libGLESv1_CM/libGLESv2 variants of the
# same name from /vendor/<lib>/egl, and all three are linked against the
# megadriver. That one goes next to the other vendor libraries, as nothing
# carries a runpath pointing into egl/.
# The soname has to follow the file name: the linker treats a library whose
# soname matches an already loaded one (the EGL loader's own libEGL.so) as
# loaded. Strip before patchelf, stripping afterwards breaks the string table
# it moved.
command -v patchelf > /dev/null || { echo "build_mesa.sh: patchelf is needed to stage" >&2; exit 1; }
SUFFIX=mesa
rm -rf "$INSTALL_DIR/$LIBARCH"
mkdir -p "$INSTALL_DIR/$LIBARCH/egl"
install -m 0644 "$OUT/stage/lib/libgallium_dri.so" "$INSTALL_DIR/$LIBARCH/libgallium_dri.so"
"$STRIP" --strip-unneeded "$INSTALL_DIR/$LIBARCH/libgallium_dri.so"
for lib in libEGL libGLESv1_CM libGLESv2; do
    dest="$INSTALL_DIR/$LIBARCH/egl/${lib}_$SUFFIX.so"
    install -m 0644 "$OUT/stage/lib/$lib.so" "$dest"
    "$STRIP" --strip-unneeded "$dest"
    patchelf --set-soname "${lib}_$SUFFIX.so" "$dest"
done

echo "[rockchip] Mesa staged in $INSTALL_DIR/$LIBARCH"
