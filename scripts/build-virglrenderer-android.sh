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
# Venus-only build: -Dvrend=false drops the OpenGL renderer (and its
# libepoxy dependency, which does not exist for Android), and
# -Ddefault_library=static links libvirglrenderer into both binaries
# so they are self-contained apart from bionic system libraries
# (libc/libdl/liblog/libnativewindow; libvulkan is dlopen'd thanks to
# -Dvulkan-dload=true). Without the static link, virgl_test_server
# would need a separate libvirglrenderer.so in nativeLibraryDir and
# an LD_LIBRARY_PATH pointing at it, which the launcher does not set.
#
# Usage: ANDROID_NDK=/path/to/ndk/27.0.12077973 \
#          scripts/build-virglrenderer-android.sh [WORK_DIR]
# Requires: meson, ninja, python3 with mako, git, network access.
# VIRGLRENDERER_REF overrides the pinned upstream commit. The pin
# is a main commit, not the 1.3.0 tag: -Dvrend=false (Venus-only,
# no libepoxy) only exists after 1.3.0.
set -eu
NDK=${ANDROID_NDK:?set ANDROID_NDK to the NDK 27 directory}
WORK=${1:-"$HOME/workspace/virglrenderer-android"}
REF=${VIRGLRENDERER_REF:-0ac77b273e0ae134a215a870962a7685865c49c3}
REPO=$(cd "$(dirname "$0")/.." && pwd)
API=30
TRIPLE=aarch64-linux-android
TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
[ -x "$TOOLCHAIN/$TRIPLE$API-clang" ] || {
    echo "NDK clang not found: $TOOLCHAIN/$TRIPLE$API-clang" >&2; exit 1; }
for tool in meson ninja git python3; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "required tool not found: $tool" >&2; exit 1; }
done
python3 -c 'import mako' 2>/dev/null || {
    echo "python3 mako module required (venus-protocol codegen);" \
        "install python3-mako or pip install mako" >&2; exit 1; }

mkdir -p "$WORK"
cd "$WORK"
if [ ! -d virglrenderer/.git ]; then
    git clone --depth 1 \
        https://gitlab.freedesktop.org/virgl/virglrenderer.git
fi
cd virglrenderer
# Make sure an existing checkout matches the pinned ref (a commit
# SHA by default; a tag/branch name also works).
if [ "$(git rev-parse HEAD)" != "$REF" ] && \
   [ "$(git describe --tags --exact-match 2>/dev/null || true)" != "$REF" ]; then
    git fetch --depth 1 origin "$REF" || \
        git fetch --depth 1 origin "refs/tags/$REF:refs/tags/$REF"
    git checkout -f "$REF"
fi
echo "virglrenderer ref: $REF ($(git rev-parse --short HEAD))"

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
# vrend=false: no OpenGL renderer, hence no libepoxy requirement.
# vulkan-dload: dlopen libvulkan.so at runtime (no link-time dep).
# render-server-worker=thread: venus requires the render server;
# thread worker avoids a separate sandbox process on Android.
# default_library=static: self-contained binaries (see header).
rm -rf build-android
meson setup build-android \
    --cross-file "$WORK/android-cross.ini" \
    --buildtype=release \
    -Ddefault_library=static \
    -Dvenus=true \
    -Dvrend=false \
    -Dvulkan-dload=true \
    -Drender-server-worker=thread \
    -Dplatforms= \
    -Dtests=false \
    -Dfuzzer=false
meson compile -C build-android

OUT="$REPO/app/src/main/jniLibs/arm64-v8a"
mkdir -p "$OUT"
install -m 0755 build-android/vtest/virgl_test_server \
    "$OUT/libvirgl_test_server.so"
install -m 0755 build-android/server/virgl_render_server \
    "$OUT/libvirgl_render_server.so"
"$TOOLCHAIN/llvm-strip" \
    "$OUT/libvirgl_test_server.so" "$OUT/libvirgl_render_server.so"

# Fail loudly rather than shipping a GPU host that cannot start:
# both binaries must exist and depend only on Android system
# libraries (no libvirglrenderer.so, no libepoxy).
for bin in "$OUT/libvirgl_test_server.so" "$OUT/libvirgl_render_server.so"; do
    [ -x "$bin" ] || { echo "missing GPU host binary: $bin" >&2; exit 1; }
    needed=$("$TOOLCHAIN/llvm-readelf" -d "$bin" | \
        sed -n 's/.*Shared library: \[\(.*\)\].*/\1/p')
    echo "$bin needs: $(echo "$needed" | tr '\n' ' ')"
    for lib in $needed; do
        case "$lib" in
            libc.so|libm.so|libdl.so|liblog.so|libnativewindow.so|\
            libandroid.so|libvulkan.so) ;;
            *) echo "unexpected dependency $lib in $bin" >&2; exit 1 ;;
        esac
    done
done
echo "installed:"
ls -lh "$OUT/libvirgl_test_server.so" "$OUT/libvirgl_render_server.so"
