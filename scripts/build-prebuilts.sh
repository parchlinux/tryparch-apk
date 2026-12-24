#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the arm64-v8a native prebuilts tryparch needs, with the NDK:
#   libffi, libxkbcommon, libwayland-server, libzstd (all static, PIC)
#
# Output layout (pass the same dir for both Gradle properties):
#   $PREFIX/include/wayland-server.h, xkbcommon/xkbcommon.h, zstd.h...
#   $PREFIX/lib/libwayland-server.a libffi.a libxkbcommon.a libzstd.a
#
# Usage:
#   ANDROID_HOME=~/workspace/android-toolchain/android-sdk \
#     scripts/build-prebuilts.sh
# Env: NDK / ANDROID_NDK_HOME (else $ANDROID_HOME/ndk/27.0.12077973),
#      PREFIX, WORK, API (30), JOBS (2).
# Host tools: curl, tar, python3, make, pkg-config, wayland-scanner,
# bison, flex.  meson/ninja are bootstrapped via pip into $WORK if absent.
set -eu

API=${API:-30}
JOBS=${JOBS:-2}
TC=${ANDROID_TOOLCHAIN:-$HOME/workspace/android-toolchain}
PREFIX=${PREFIX:-$TC/prebuilts/arm64-v8a}
WORK=${WORK:-$TC/prebuilt-work}
NDK=${NDK:-${ANDROID_NDK_HOME:-${ANDROID_HOME:-$TC/android-sdk}/ndk/27.0.12077973}}
TOOLCHAIN=$NDK/toolchains/llvm/prebuilt/linux-x86_64
TRIPLE=aarch64-linux-android$API

[ -x "$TOOLCHAIN/bin/$TRIPLE-clang" ] || {
    echo "NDK clang not found: $TOOLCHAIN/bin/$TRIPLE-clang" >&2
    echo "Install NDK 27.0.12077973 or set NDK=/path/to/ndk" >&2
    exit 1
}
for tool in curl tar python3 make pkg-config wayland-scanner bison; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "missing host tool: $tool" >&2; exit 1; }
done

mkdir -p "$PREFIX/include" "$PREFIX/lib" "$WORK/downloads" "$WORK/src"
export CC=$TOOLCHAIN/bin/$TRIPLE-clang
export CXX=$TOOLCHAIN/bin/$TRIPLE-clang++
export AR=$TOOLCHAIN/bin/llvm-ar
export RANLIB=$TOOLCHAIN/bin/llvm-ranlib
export STRIP=$TOOLCHAIN/bin/llvm-strip
export CFLAGS="-O2 -fPIC"
export CXXFLAGS="-O2 -fPIC"
# Prefix first so cross libffi wins; host paths remain visible so
# wayland's build can find the host wayland-scanner pkg-config file.
export PKG_CONFIG_PATH=$PREFIX/lib/pkgconfig:/usr/lib/pkgconfig:/usr/share/pkgconfig:/usr/lib/x86_64-linux-gnu/pkgconfig
export PKG_CONFIG_SYSROOT_DIR=

# meson + ninja, bootstrapped locally if the host lacks them.
if ! command -v meson >/dev/null 2>&1 || ! command -v ninja >/dev/null 2>&1; then
    if [ ! -x "$WORK/python-tools/bin/meson" ]; then
        python3 -m pip install --quiet --target "$WORK/python-tools" meson ninja
    fi
    PATH=$WORK/python-tools/bin:$PATH
    PYTHONPATH=$WORK/python-tools${PYTHONPATH:+:$PYTHONPATH}
    export PATH PYTHONPATH
fi

fetch() { # fetch URL FILE
    if [ ! -f "$WORK/downloads/$2" ]; then
        echo "downloading $2"
        curl -fL --retry 3 -o "$WORK/downloads/$2.part" "$1"
        mv "$WORK/downloads/$2.part" "$WORK/downloads/$2"
    fi
}

LIBFFI_VERSION=3.4.6
WAYLAND_VERSION=1.23.1
XKBCOMMON_VERSION=1.7.0
ZSTD_VERSION=1.5.6

fetch "https://github.com/libffi/libffi/releases/download/v$LIBFFI_VERSION/libffi-$LIBFFI_VERSION.tar.gz" \
    "libffi-$LIBFFI_VERSION.tar.gz"
fetch "https://gitlab.freedesktop.org/wayland/wayland/-/releases/$WAYLAND_VERSION/downloads/wayland-$WAYLAND_VERSION.tar.xz" \
    "wayland-$WAYLAND_VERSION.tar.xz"
fetch "https://xkbcommon.org/download/libxkbcommon-$XKBCOMMON_VERSION.tar.xz" \
    "libxkbcommon-$XKBCOMMON_VERSION.tar.xz"
fetch "https://github.com/facebook/zstd/releases/download/v$ZSTD_VERSION/zstd-$ZSTD_VERSION.tar.gz" \
    "zstd-$ZSTD_VERSION.tar.gz"

cd "$WORK/src"
for tarball in "$WORK"/downloads/*.tar.*; do
    tar -xf "$tarball"
done

# Meson cross file for the NDK target.
cat > "$WORK/android-arm64.cross" <<EOF
[binaries]
c = '$CC'
cpp = '$CXX'
ar = '$AR'
ranlib = '$RANLIB'
strip = '$STRIP'
pkg-config = 'pkg-config'

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'

[properties]
needs_exe_wrapper = true
pkg_config_libdir = ['$PREFIX/lib/pkgconfig', '$WORK/host-tools/lib/pkgconfig', '/usr/lib/pkgconfig', '/usr/share/pkgconfig', '/usr/lib/x86_64-linux-gnu/pkgconfig']
EOF

echo "== libffi $LIBFFI_VERSION =="
cd "$WORK/src/libffi-$LIBFFI_VERSION"
./configure --host=aarch64-linux-android --prefix="$PREFIX" \
    --disable-shared --enable-static --disable-docs >/dev/null
make -j"$JOBS" >/dev/null
make install >/dev/null
# libffi installs headers under lib/libffi-*/include on some versions;
# flatten so -I$PREFIX/include finds ffi.h.
for header in "$PREFIX"/lib/libffi-*/include/*.h; do
    [ -f "$header" ] && cp "$header" "$PREFIX/include/"
done

echo "== libxkbcommon $XKBCOMMON_VERSION =="
cd "$WORK/src/libxkbcommon-$XKBCOMMON_VERSION"
rm -rf build-android
meson setup build-android --cross-file "$WORK/android-arm64.cross" \
    --prefix="$PREFIX" --libdir=lib --buildtype=release \
    -Ddefault_library=static -Db_staticpic=true \
    -Denable-x11=false -Denable-docs=false -Denable-tools=false \
    -Denable-wayland=false -Denable-xkbregistry=false \
    -Dxkb-config-root=/usr/share/X11/xkb
# Build only the library: the test suite uses ICU APIs newer than
# API 30 and has no disable option in 1.7.0.
ninja -C build-android -j"$JOBS" libxkbcommon.a
meson install -C build-android --no-rebuild >/dev/null

echo "== wayland $WAYLAND_VERSION =="
cd "$WORK/src/wayland-$WAYLAND_VERSION"
# The cross build needs a same-version host wayland-scanner; build it
# natively first (system scanner is often older than the library).
rm -rf build-host
CC=cc CXX=c++ CFLAGS= CXXFLAGS= meson setup build-host \
    --prefix="$WORK/host-tools" --libdir=lib --buildtype=release \
    -Dlibraries=false -Dscanner=true -Ddocumentation=false \
    -Dtests=false -Ddtd_validation=false
ninja -C build-host -j"$JOBS"
ninja -C build-host install >/dev/null
PKG_CONFIG_PATH=$WORK/host-tools/lib/pkgconfig:$PKG_CONFIG_PATH
export PKG_CONFIG_PATH
# Meson clears PKG_CONFIG_PATH for build-machine deps; a native file
# is how the same-version host scanner is found.
cat > "$WORK/host.native" <<EOF
[properties]
pkg_config_libdir = ['$WORK/host-tools/lib/pkgconfig', '/usr/lib/pkgconfig', '/usr/share/pkgconfig', '/usr/lib/x86_64-linux-gnu/pkgconfig']
EOF
rm -rf build-android
meson setup build-android --cross-file "$WORK/android-arm64.cross" \
    --native-file "$WORK/host.native" \
    --prefix="$PREFIX" --libdir=lib --buildtype=release \
    -Ddefault_library=static -Db_staticpic=true \
    -Dlibraries=true -Dscanner=false -Ddocumentation=false \
    -Dtests=false -Ddtd_validation=false
ninja -C build-android -j"$JOBS"
ninja -C build-android install >/dev/null

echo "== zstd $ZSTD_VERSION =="
cd "$WORK/src/zstd-$ZSTD_VERSION"
make -C lib -j"$JOBS" libzstd.a CC="$CC" AR="$AR" RANLIB="$RANLIB" \
    CFLAGS="$CFLAGS" >/dev/null
cp lib/libzstd.a "$PREFIX/lib/"
cp lib/zstd.h lib/zstd_errors.h "$PREFIX/include/"

echo "prebuilts installed in $PREFIX:"
ls -lh "$PREFIX/lib/"*.a
echo "Gradle: -Ptryparch.waylandPrebuiltDir=$PREFIX -Ptryparch.zstdPrebuiltDir=$PREFIX"
