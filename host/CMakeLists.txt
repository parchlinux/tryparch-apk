# SPDX-License-Identifier: GPL-3.0-or-later
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_SERVER REQUIRED wayland-server)
pkg_check_modules(XKBCOMMON REQUIRED xkbcommon)

find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
set(XDG_SHELL_XML ${CMAKE_CURRENT_SOURCE_DIR}/protocols/xdg-shell.xml)
set(XDG_SHELL_HEADER ${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-server-protocol.h)
set(XDG_SHELL_CODE ${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-protocol.c)
add_custom_command(
  OUTPUT ${XDG_SHELL_HEADER}
  COMMAND ${WAYLAND_SCANNER} server-header ${XDG_SHELL_XML} ${XDG_SHELL_HEADER}
  DEPENDS ${XDG_SHELL_XML})
add_custom_command(
  OUTPUT ${XDG_SHELL_CODE}
  COMMAND ${WAYLAND_SCANNER} private-code ${XDG_SHELL_XML} ${XDG_SHELL_CODE}
  DEPENDS ${XDG_SHELL_XML})

set(DMABUF_XML ${CMAKE_CURRENT_SOURCE_DIR}/protocols/linux-dmabuf-v1.xml)
set(DMABUF_HEADER ${CMAKE_CURRENT_BINARY_DIR}/linux-dmabuf-v1-server-protocol.h)
set(DMABUF_CODE ${CMAKE_CURRENT_BINARY_DIR}/linux-dmabuf-v1-protocol.c)
add_custom_command(
  OUTPUT ${DMABUF_HEADER}
  COMMAND ${WAYLAND_SCANNER} server-header ${DMABUF_XML} ${DMABUF_HEADER}
  DEPENDS ${DMABUF_XML})
add_custom_command(
  OUTPUT ${DMABUF_CODE}
  COMMAND ${WAYLAND_SCANNER} private-code ${DMABUF_XML} ${DMABUF_CODE}
  DEPENDS ${DMABUF_XML})

add_library(parch_wayland_host STATIC
  src/wayland_host.cpp
  src/frame_convert.cpp
  ${XDG_SHELL_CODE}
  ${XDG_SHELL_HEADER}
  ${DMABUF_CODE}
  ${DMABUF_HEADER})
target_include_directories(parch_wayland_host
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${WAYLAND_SERVER_INCLUDE_DIRS} ${XKBCOMMON_INCLUDE_DIRS})
target_link_libraries(parch_wayland_host
  PUBLIC ${WAYLAND_SERVER_LIBRARIES} ${XKBCOMMON_LIBRARIES} Threads::Threads)
target_link_directories(parch_wayland_host
  PUBLIC ${WAYLAND_SERVER_LIBRARY_DIRS} ${XKBCOMMON_LIBRARY_DIRS})
target_compile_options(parch_wayland_host PRIVATE -Wall -Wextra)

# Plain-Linux test presenter: same host code as the Android JNI library,
# frames written as PPM so Arch/Phosh tests can verify real pixels.
add_executable(tryparch-wayland-host src/main_linux.cpp)
target_link_libraries(tryparch-wayland-host PRIVATE parch_wayland_host)
target_compile_options(tryparch-wayland-host PRIVATE -Wall -Wextra)

install(TARGETS tryparch-wayland-host RUNTIME DESTINATION bin)
install(DIRECTORY include/ DESTINATION include)

if(BUILD_TESTING)
  add_executable(test_frame_convert
    ${CMAKE_CURRENT_SOURCE_DIR}/../tests/test_frame_convert.cpp)
  target_link_libraries(test_frame_convert PRIVATE parch_wayland_host)
  target_compile_options(test_frame_convert PRIVATE -Wall -Wextra)
  add_test(NAME test_frame_convert COMMAND test_frame_convert)

  pkg_check_modules(WAYLAND_CLIENT wayland-client)
  if(WAYLAND_CLIENT_FOUND)
    set(XDG_SHELL_CLIENT_HEADER ${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-client-protocol.h)
    add_custom_command(
      OUTPUT ${XDG_SHELL_CLIENT_HEADER}
      COMMAND ${WAYLAND_SCANNER} client-header ${XDG_SHELL_XML} ${XDG_SHELL_CLIENT_HEADER}
      DEPENDS ${XDG_SHELL_XML})
    set(DMABUF_CLIENT_HEADER ${CMAKE_CURRENT_BINARY_DIR}/linux-dmabuf-v1-client-protocol.h)
    add_custom_command(
      OUTPUT ${DMABUF_CLIENT_HEADER}
      COMMAND ${WAYLAND_SCANNER} client-header ${DMABUF_XML} ${DMABUF_CLIENT_HEADER}
      DEPENDS ${DMABUF_XML})
    add_executable(wayland_smoke_client
      ${CMAKE_CURRENT_SOURCE_DIR}/../tests/wayland_smoke_client.c
      ${XDG_SHELL_CODE} ${XDG_SHELL_CLIENT_HEADER}
      ${DMABUF_CODE} ${DMABUF_CLIENT_HEADER})
    target_include_directories(wayland_smoke_client
      PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${WAYLAND_CLIENT_INCLUDE_DIRS})
    target_link_libraries(wayland_smoke_client PRIVATE ${WAYLAND_CLIENT_LIBRARIES})
    target_link_directories(wayland_smoke_client PRIVATE ${WAYLAND_CLIENT_LIBRARY_DIRS})
    add_test(NAME wayland_host_smoke
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/../tests/integration_wayland_host.sh
              $<TARGET_FILE:tryparch-wayland-host> $<TARGET_FILE:wayland_smoke_client>)
  endif()
endif()
