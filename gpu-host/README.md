<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# gpu-host (v0.2)

Host-side Vulkan proxy: virglrenderer with the Venus protocol,
linked against Android's `libvulkan.so`, listening on
`$XDG_RUNTIME_DIR/venus.sock`. Guest Mesa (Zink over Venus,
`vulkan-virtio`) serializes Vulkan commands to it; phoc renders
with GLES2/Zink instead of Pixman, and buffers reach the host
through `zwp_linux_dmabuf_v1` (linear modifier, mmap presentation
today; AHardwareBuffer import is the remaining zero-copy step).

## How it is wired

- `scripts/build-virglrenderer-android.sh` cross-builds
  virglrenderer with the NDK
  (`-Dvenus=true -Dvulkan-dload=true -Drender-server-worker=thread`)
  and installs `libvirgl_test_server.so` +
  `libvirgl_render_server.so` into
  `app/src/main/jniLibs/arm64-v8a/`, so they are extracted to
  `nativeLibraryDir` with the other native binaries.
- `jni_bridge.cpp` launches `libvirgl_test_server.so --venus
  --socket-path <files/run>/venus.sock` (with
  `RENDER_SERVER_EXEC_PATH` pointing at the render server) before
  spawning the guest session, waits for the socket, and stops it
  with the session. If the binary is not packaged, the session
  falls back to Pixman software rendering exactly as v0.1.
- `parch-session-init` detects `venus.sock` and selects
  Zink/GLES2 with `VN_DEBUG=vtest`,
  `VTEST_SOCKET_NAME=$XDG_RUNTIME_DIR/venus.sock`, the guest
  `virtio_icd` Vulkan driver, and a persistent Mesa shader cache.
- The Wayland host advertises `zwp_linux_dmabuf_v1` v3
  (XBGR/ABGR/XRGB/ARGB8888, linear + invalid modifiers) alongside
  `wl_shm`; dmabuf buffers go through the same damage-aware
  presenter path.

## Honest state

The host protocol, launcher, guest environment and build script
are implemented and the dmabuf path is host-tested (smoke client
presents memfd dmabuf frames). The virglrenderer Android binaries
have **not** been built or run on a device in this environment
yet, so Venus-on-Android remains unverified until the APK runs on
real hardware. See `docs/STATUS.md`.
