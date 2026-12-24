#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the Venus GPU host (virglrenderer vtest + render server) for
# arm64-v8a Android and install the binaries where the APK packaging
# picks them up as native libraries:
#   app/src/main/jniLibs/arm64-v8a/libvirgl_test_server.so
#   app/src/main/jniLibs/arm64-v8a/libvirgl_render_server.so
# (named lib*.so so AGP extracts them into nativeLibraryDir, where
# jni_bridge.cpp launches libvirgl_test_server.so --venus).
#
# Usage: ANDROID_NDK=/path/to/ndk/27.0.12077973 \
#          scripts/build-virglrenderer-android.sh [WORK_DIR]
# Requires: meson, ninja, python3, git, network access.
set -eu
NDK=${ANDROID_NDK:?set ANDROID_NDK to the NDK 27 directory}
WORK=${1:-"$HOME/workspace/virglrenderer-android"}
REPO=$(cd "$(dirname "$0")/.." && pwd)
API=30
TRIPLE=aarch64-linux-android
TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
[ -x "$TOOLCHAIN/$TRIPLE$API-clang" ] || {
    echo "NDK clang not found: $TOOLCHAIN/$TRIPLE$API-clang" >&2; exit 1; }

mkdir -p "$WORK"
cd "$WORK"
if [ ! -d virglrenderer/.git ]; then
    git clone --depth 1 https://gitlab.freedesktop.org/virgl/virglrenderer.git
fi
cd virglrenderer

cat > "$WORK/android-cross.ini" <<EOF
[binaries]
c = '$TOOLCHAIN/$TRIPLE$API-clang'
cpp = '$TOOLCHAIN/$TRIPLE$API-clang++'
ar = '$TOOLCHAIN/llvm-ar'
strip = '$TOOLCHAIN/llvm-strip'
pkg-config = 'false'

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'

[built-in options]
c_args = ['-DANDROID']
cpp_args = ['-DANDROID']
EOF

# venus: Vulkan command serialization to Android's libvulkan.
# vulkan-dload: dlopen libvulkan.so at runtime (no link-time dep).
# render-server-worker=thread: venus requires the render server;
# thread worker avoids a separate sandbox process on Android.
meson setup build-android \
    --cross-file "$WORK/android-cross.ini" \
    --buildtype=release \
    -Dvenus=true \
    -Dvulkan-dload=true \
    -Drender-server-worker=thread \
    -Dplatforms= \
    -Dtests=false \
    -Dfuzzer=false \
    || meson setup --reconfigure build-android
meson compile -C build-android

OUT="$REPO/app/src/main/jniLibs/arm64-v8a"
mkdir -p "$OUT"
install -m 0755 build-android/vtest/virgl_test_server \
    "$OUT/libvirgl_test_server.so"
install -m 0755 build-android/server/virgl_render_server \
    "$OUT/libvirgl_render_server.so"
echo "installed:"
ls -lh "$OUT/libvirgl_test_server.so" "$OUT/libvirgl_render_server.so"
