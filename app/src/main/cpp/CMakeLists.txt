# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.22)
project(tryparch_android C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# app/src/main/cpp -> repo root
get_filename_component(TRYPARCH_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../.." ABSOLUTE)
set(HOST_DIR "${TRYPARCH_ROOT}/host")
set(SHIM_DIR "${TRYPARCH_ROOT}/shim")

if(NOT EXISTS "${HOST_DIR}/src/wayland_host.cpp")
  message(FATAL_ERROR
    "host/src/wayland_host.cpp not found under ${TRYPARCH_ROOT}. "
    "The Android build needs the full tryparch repo, not just app/.")
endif()

# ---------------------------------------------------------------------------
# Prebuilt libwayland-server for arm64-v8a.
#
# Android does not ship libwayland-server, and building Wayland itself
# (meson + wayland-scanner codegen) inside the Gradle/CMake build is out
# of scope for v0.1. Build wayland 1.23+ once for arm64-v8a with the NDK
# (see docs/ANDROID.md) and point TRYPARCH_WAYLAND_PREBUILT_DIR at a
# directory laid out as:
#   <dir>/include/wayland-server.h (and friends)
#   <dir>/lib/libwayland-server.a
#   <dir>/lib/libffi.a             (optional, linked if present)
#   <dir>/lib/libxkbcommon.a       (optional, linked if present)
# Pass it via -Ptryparch.waylandPrebuiltDir=... or the
# TRYPARCH_WAYLAND_PREBUILT_DIR environment variable.
# ---------------------------------------------------------------------------
set(TRYPARCH_WAYLAND_PREBUILT_DIR "" CACHE PATH
    "Directory with prebuilt libwayland-server for arm64-v8a")
set(TRYPARCH_ZSTD_PREBUILT_DIR "" CACHE PATH
    "Optional directory with prebuilt libzstd for arm64-v8a")

if(ANDROID AND NOT TRYPARCH_WAYLAND_PREBUILT_DIR)
  message(FATAL_ERROR
    "TRYPARCH_WAYLAND_PREBUILT_DIR is not set. tryparch needs a prebuilt "
    "libwayland-server (wayland 1.23+, arm64-v8a, NDK 27) to link the "
    "native Wayland host. Build it once and re-run Gradle with "
    "-Ptryparch.waylandPrebuiltDir=/path/to/wayland-prebuilt. "
    "Step-by-step instructions: docs/ANDROID.md")
endif()

set(WAYLAND_LINK_LIBS "")
if(TRYPARCH_WAYLAND_PREBUILT_DIR)
  if(NOT EXISTS "${TRYPARCH_WAYLAND_PREBUILT_DIR}/lib/libwayland-server.a")
    message(FATAL_ERROR
      "${TRYPARCH_WAYLAND_PREBUILT_DIR}/lib/libwayland-server.a not found. "
      "Expected layout: include/wayland-server.h + lib/libwayland-server.a "
      "(see docs/ANDROID.md).")
  endif()
  add_library(wayland-server STATIC IMPORTED)
  set_target_properties(wayland-server PROPERTIES
    IMPORTED_LOCATION "${TRYPARCH_WAYLAND_PREBUILT_DIR}/lib/libwayland-server.a"
    INTERFACE_INCLUDE_DIRECTORIES "${TRYPARCH_WAYLAND_PREBUILT_DIR}/include")
  list(APPEND WAYLAND_LINK_LIBS wayland-server)
  foreach(optional ffi xkbcommon)
    if(EXISTS "${TRYPARCH_WAYLAND_PREBUILT_DIR}/lib/lib${optional}.a")
      add_library(${optional} STATIC IMPORTED)
      set_target_properties(${optional} PROPERTIES
        IMPORTED_LOCATION "${TRYPARCH_WAYLAND_PREBUILT_DIR}/lib/lib${optional}.a"
        INTERFACE_INCLUDE_DIRECTORIES "${TRYPARCH_WAYLAND_PREBUILT_DIR}/include")
      list(APPEND WAYLAND_LINK_LIBS ${optional})
    endif()
  endforeach()
else()
  # Non-Android configure (e.g. IDE indexing / host syntax checks):
  # use the system libwayland-server if pkg-config finds it.
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(WAYLAND_SERVER QUIET wayland-server)
  endif()
endif()

# Optional xdg-shell protocol codegen. If the host component vendors the
# XML and does not already ship generated sources, generate them here
# with the build machine's wayland-scanner.
set(GENERATED_SOURCES "")
if(EXISTS "${HOST_DIR}/protocols/xdg-shell.xml"
   AND NOT EXISTS "${HOST_DIR}/src/xdg-shell-protocol.c")
  find_program(WAYLAND_SCANNER wayland-scanner)
  if(WAYLAND_SCANNER)
    set(GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
    file(MAKE_DIRECTORY "${GEN_DIR}")
    foreach(protocol xdg-shell linux-dmabuf-v1)
      add_custom_command(
        OUTPUT "${GEN_DIR}/${protocol}-server-protocol.h"
        COMMAND "${WAYLAND_SCANNER}" server-header
                "${HOST_DIR}/protocols/${protocol}.xml"
                "${GEN_DIR}/${protocol}-server-protocol.h"
        DEPENDS "${HOST_DIR}/protocols/${protocol}.xml")
      add_custom_command(
        OUTPUT "${GEN_DIR}/${protocol}-protocol.c"
        COMMAND "${WAYLAND_SCANNER}" private-code
                "${HOST_DIR}/protocols/${protocol}.xml"
                "${GEN_DIR}/${protocol}-protocol.c"
        DEPENDS "${HOST_DIR}/protocols/${protocol}.xml")
      list(APPEND GENERATED_SOURCES
        "${GEN_DIR}/${protocol}-server-protocol.h"
        "${GEN_DIR}/${protocol}-protocol.c")
    endforeach()
  else()
    message(WARNING
      "wayland-scanner not found on the build machine; xdg-shell protocol "
      "code will not be generated. Install wayland-scanner or vendor the "
      "generated sources under host/src/.")
  endif()
endif()

# ---------------------------------------------------------------------------
# libtryparch_host.so: JNI bridge + presenter + shared Wayland host core.
# ---------------------------------------------------------------------------
add_library(tryparch_host SHARED
  jni_bridge.cpp
  android_presenter.cpp
  audio_link.cpp
  "${HOST_DIR}/src/wayland_host.cpp"
  "${HOST_DIR}/src/frame_convert.cpp"
  ${GENERATED_SOURCES}
)
target_include_directories(tryparch_host PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${HOST_DIR}/include"
  "${CMAKE_CURRENT_BINARY_DIR}/generated"
)
target_compile_options(tryparch_host PRIVATE -Wall -Wextra)
if(TRYPARCH_WAYLAND_PREBUILT_DIR)
  target_link_libraries(tryparch_host PRIVATE ${WAYLAND_LINK_LIBS})
elseif(WAYLAND_SERVER_FOUND)
  target_include_directories(tryparch_host PRIVATE ${WAYLAND_SERVER_INCLUDE_DIRS})
  target_link_libraries(tryparch_host PRIVATE ${WAYLAND_SERVER_LIBRARIES})
endif()

# Optional libzstd for .tar.zst rootfs extraction (NativeZstd JNI).
if(TRYPARCH_ZSTD_PREBUILT_DIR)
  if(NOT EXISTS "${TRYPARCH_ZSTD_PREBUILT_DIR}/lib/libzstd.a")
    message(FATAL_ERROR
      "${TRYPARCH_ZSTD_PREBUILT_DIR}/lib/libzstd.a not found. Expected "
      "layout: include/zstd.h + lib/libzstd.a (see docs/ANDROID.md).")
  endif()
  add_library(zstd STATIC IMPORTED)
  set_target_properties(zstd PROPERTIES
    IMPORTED_LOCATION "${TRYPARCH_ZSTD_PREBUILT_DIR}/lib/libzstd.a"
    INTERFACE_INCLUDE_DIRECTORIES "${TRYPARCH_ZSTD_PREBUILT_DIR}/include")
  target_compile_definitions(tryparch_host PRIVATE TRYPARCH_HAVE_ZSTD=1)
  target_link_libraries(tryparch_host PRIVATE zstd)
else()
  message(STATUS
    "TRYPARCH_ZSTD_PREBUILT_DIR not set: .tar.zst rootfs extraction will "
    "report a clear error at runtime; plain .tar still works.")
endif()

if(ANDROID)
  target_link_libraries(tryparch_host PRIVATE log android aaudio dl m)
endif()

# ---------------------------------------------------------------------------
# parch-shim executable + exec preload library.
#
# Both are packaged into nativeLibraryDir. The shim is a PIE executable
# named libparch-shim.so so AGP extracts it alongside the shared libs
# (with useLegacyPackaging=true); Kotlin execs it by that path.
# The preload library is also copied into the guest rootfs at
# /usr/lib/parch/libparch_exec_preload.so by the rootfs image build.
# ---------------------------------------------------------------------------
file(GLOB SHIM_ALL_SOURCES CONFIGURE_DEPENDS
  "${SHIM_DIR}/src/*.cpp" "${SHIM_DIR}/src/*.c"
  "${SHIM_DIR}/preload/*.cpp" "${SHIM_DIR}/preload/*.c")
set(SHIM_SOURCES "")
set(PRELOAD_SOURCES "")
foreach(source IN LISTS SHIM_ALL_SOURCES)
  if(source MATCHES "preload")
    list(APPEND PRELOAD_SOURCES "${source}")
  else()
    list(APPEND SHIM_SOURCES "${source}")
  endif()
endforeach()

if(NOT SHIM_SOURCES)
  message(FATAL_ERROR
    "No parch-shim sources found under ${SHIM_DIR}/src/. The Android build "
    "needs the full tryparch repo (shim/ component).")
endif()
if(NOT PRELOAD_SOURCES)
  message(FATAL_ERROR
    "No *preload* source found under ${SHIM_DIR}/preload/. Expected the "
    "LD_PRELOAD exec-rewriting library (libparch_exec_preload.so).")
endif()

add_executable(parch-shim ${SHIM_SOURCES})
target_include_directories(parch-shim PRIVATE
  "${SHIM_DIR}/include" "${HOST_DIR}/include")
target_compile_options(parch-shim PRIVATE -Wall -Wextra)
set_target_properties(parch-shim PROPERTIES
  OUTPUT_NAME "parch-shim"
  PREFIX "lib"
  SUFFIX ".so")

add_library(parch_exec_preload SHARED ${PRELOAD_SOURCES})
target_include_directories(parch_exec_preload PRIVATE
  "${SHIM_DIR}/include" "${HOST_DIR}/include")
target_compile_options(parch_exec_preload PRIVATE -Wall -Wextra)
set_target_properties(parch_exec_preload PROPERTIES
  OUTPUT_NAME "parch_exec_preload"
  PREFIX "lib")

if(ANDROID)
  target_link_libraries(parch-shim PRIVATE log dl m)
  target_link_libraries(parch_exec_preload PRIVATE log dl m)
endif()
