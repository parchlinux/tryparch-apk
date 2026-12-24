# SPDX-License-Identifier: GPL-3.0-or-later
# parch-shim: seccomp-BPF path-remapping supervisor + guest exec preload.
#
# Expected to be pulled in from the root CMakeLists via
# add_subdirectory(shim) after enable_testing().  Builds for x86_64
# (host tests, plain Arch Linux rootfs under qemu-user for aarch64
# binaries) and aarch64 (Android guest / native Arch aarch64 rootfs).

cmake_minimum_required(VERSION 3.22)

# Allow standalone shim builds/tests; in the full tree the root
# CMakeLists owns project() and enable_testing().
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(parch_shim C CXX)
  enable_testing()
endif()

add_library(parch_shim_core STATIC
  src/path_resolver.cpp
  src/elf_exec.cpp
  src/bpf_filter.cpp
  src/notif_loop.cpp
  src/sigsys_guard.cpp
)
target_include_directories(parch_shim_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(parch_shim_core PUBLIC cxx_std_20)
target_compile_options(parch_shim_core PRIVATE -Wall -Wextra)

add_executable(parch-shim src/main.cpp)
target_link_libraries(parch-shim PRIVATE parch_shim_core)
target_compile_features(parch-shim PRIVATE cxx_std_20)
target_compile_options(parch-shim PRIVATE -Wall -Wextra)
find_package(Threads REQUIRED)
target_link_libraries(parch-shim PRIVATE Threads::Threads)

# Guest-side LD_PRELOAD exec interposer.  Built against the libc of the
# target it will run in: guest glibc aarch64 for Android (shipped inside
# the rootfs at /usr/lib/parch/), host glibc for x86_64 tests.
add_library(parch_exec_preload SHARED preload/parch_exec_preload.c)
target_compile_options(parch_exec_preload PRIVATE -Wall -Wextra)
target_link_libraries(parch_exec_preload PRIVATE ${CMAKE_DL_LIBS})

install(TARGETS parch-shim RUNTIME DESTINATION bin)
install(TARGETS parch_exec_preload LIBRARY DESTINATION lib/parch)

if(BUILD_TESTING)
  foreach(test_name test_path_resolver test_elf_exec)
    set(test_source ${CMAKE_CURRENT_SOURCE_DIR}/../tests/${test_name}.cpp)
    if(EXISTS ${test_source})
      add_executable(${test_name} ${test_source})
      target_link_libraries(${test_name} PRIVATE parch_shim_core)
      target_compile_features(${test_name} PRIVATE cxx_std_20)
      target_compile_options(${test_name} PRIVATE -Wall -Wextra)
      add_test(NAME ${test_name} COMMAND ${test_name})
    endif()
  endforeach()

  set(integration_script
      ${CMAKE_CURRENT_SOURCE_DIR}/../tests/integration_shim.sh)
  if(EXISTS ${integration_script})
    # CMAKE_BINARY_DIR works for both layouts: the script looks for
    # shim/parch-shim (root build) and parch-shim (standalone shim
    # build) under the directory it is given.
    add_test(NAME integration_shim
             COMMAND sh ${integration_script} ${CMAKE_BINARY_DIR})
    set_tests_properties(integration_shim PROPERTIES TIMEOUT 180)
  endif()
endif()
