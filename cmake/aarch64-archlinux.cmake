# SPDX-License-Identifier: GPL-3.0-or-later
# Cross-compile tryparch for the Arch Linux aarch64 rootfs from an
# x86_64 dev host (on Android / aarch64 hardware, build natively).
#
#   cmake -S . -B build-aarch64 \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-archlinux.cmake \
#     -DTRYPARCH_SYSROOT=$HOME/workspace/arch-aarch64/rootfs
#
# Requires clang + ld.lld on the host and wayland/libxkbcommon
# installed in the rootfs (scripts/setup-arch-aarch64.sh).
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

# Cache variables do not reach try_compile subprojects, so round-trip
# the sysroot through the environment.
if(DEFINED ENV{TRYPARCH_SYSROOT} AND NOT "$ENV{TRYPARCH_SYSROOT}" STREQUAL "")
  set(TRYPARCH_SYSROOT $ENV{TRYPARCH_SYSROOT})
elseif(DEFINED TRYPARCH_SYSROOT)
  set(ENV{TRYPARCH_SYSROOT} ${TRYPARCH_SYSROOT})
else()
  message(FATAL_ERROR
    "Set -DTRYPARCH_SYSROOT=<arch aarch64 rootfs> (see scripts/setup-arch-aarch64.sh)")
endif()

set(CMAKE_SYSROOT ${TRYPARCH_SYSROOT})
find_program(TRYPARCH_CLANG clang REQUIRED)
find_program(TRYPARCH_CLANGXX clang++)
set(CMAKE_C_COMPILER ${TRYPARCH_CLANG})
if(TRYPARCH_CLANGXX)
  set(CMAKE_CXX_COMPILER ${TRYPARCH_CLANGXX})
else()
  # clang driver alone still compiles C++ by extension; link libstdc++
  # from the sysroot explicitly.
  set(CMAKE_CXX_COMPILER ${TRYPARCH_CLANG})
  set(CMAKE_CXX_STANDARD_LIBRARIES "-lstdc++ -lm")
endif()
set(CMAKE_C_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_CXX_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld")

# pkg-config must describe the sysroot, not the host.
set(ENV{PKG_CONFIG_SYSROOT_DIR} ${TRYPARCH_SYSROOT})
set(ENV{PKG_CONFIG_LIBDIR}
    "${TRYPARCH_SYSROOT}/usr/lib/pkgconfig:${TRYPARCH_SYSROOT}/usr/share/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")

set(CMAKE_FIND_ROOT_PATH ${TRYPARCH_SYSROOT})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# Run aarch64 test binaries under qemu-user when available:
#   -DTRYPARCH_QEMU=$HOME/workspace/arch-aarch64/qemu-aarch64-static
if(DEFINED TRYPARCH_QEMU AND EXISTS ${TRYPARCH_QEMU})
  set(CMAKE_CROSSCOMPILING_EMULATOR ${TRYPARCH_QEMU} -L ${TRYPARCH_SYSROOT})
endif()
