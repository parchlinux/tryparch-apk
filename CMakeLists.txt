# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.22)
project(tryparch VERSION 0.3.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)

include(CTest)

# Native Wayland host: runs inside the Android APK (JNI) and as a
# plain-Linux test presenter against phoc/Phosh on Arch Linux.
add_subdirectory(host)

# parch-shim: seccomp-BPF path-remapping supervisor for the guest rootfs.
add_subdirectory(shim)

install(FILES README.md LICENSE DESTINATION share/doc/tryparch)
install(PROGRAMS pootstrap-profile/parch-session-init
        DESTINATION share/tryparch)
install(FILES pootstrap-profile/android-phosh.toml
        DESTINATION share/tryparch)
