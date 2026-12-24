<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# tryparch status

Honest state against the technical specification (v1.0, 2026-12-23)
and its phased roadmap. "Implemented" means code exists in this repo;
it does **not** mean verified on a real phone unless stated.

## Milestones

| Milestone | Scope | State |
| --- | --- | --- |
| v0.1 | Bootable PoC, software render: parch-shim seccomp path remapper, JNI Wayland host (wl_shm), MainActivity touch/keys, pootstrap android-phosh rootfs | **Implemented; APK builds.** Android app, JNI bridge, presenter, setup wizard, rootfs manager, session init and pootstrap profile are implemented. Host/shim components are tested on plain Arch Linux (aarch64 rootfs, Phosh/phoc nested). Debug APK `com.parchlinux.tryparch` 0.3.0 builds with JDK 17 / SDK 35 / NDK 27 and arm64 prebuilts from `scripts/build-prebuilts.sh`; it has not yet booted Phosh on real Android hardware. |
| v0.2 | Hardware GPU + audio: gpu-host (virglrenderer + Mesa Venus), dmabuf/AHardwareBuffer, PipeWire→AAudio, setup wizard polish | **Implemented in source, unverified on device.** Host advertises zwp_linux_dmabuf_v1 (linear, mmap presentation; AHardwareBuffer import still pending); JNI launches packaged `libvirgl_test_server.so --venus` when present (`scripts/build-virglrenderer-android.sh` builds it) and session-init selects Zink/Venus via vtest socket, else Pixman. PipeWire→AAudio bridge implemented (virtual sink + guest forwarder + native AAudio sink + audio focus). |
| v0.3 | Daily-driver polish: resumable in-app downloader, SAF shared folder, external USB/BT input, clipboard sync, automated CI releases | **Implemented in source.** Resumable download + SHA-256 + safe tar extraction in `RootfsManager`; SAF shared folder mirrored to guest `~/Shared` (shim `--shared-dir`, 1-minute sync, last-write-wins); text clipboard sync both ways (wl_data_device ↔ Android clipboard); external mouse/stylus pointer + scroll; release-triggered workflow (APK + rootfs + source + checksums). |

## Component state

| Component | State | Notes |
| --- | --- | --- |
| `app/` Kotlin (MainActivity, SetupWizardActivity, TryParchService, RootfsManager, DeviceProbe, AudioBridge, SharedFolderManager) | Implemented, APK builds | Gradle assembleDebug succeeds (AGP 8.5.2, Kotlin 2.0.20). Dependencies limited to androidx core-ktx + appcompat. |
| JNI bridge + ANativeWindow presenter (`app/src/main/cpp/`) | Implemented, APK builds | Compiled for arm64-v8a with NDK 27 and packaged as `libtryparch_host.so` alongside `libparch-shim.so` and `libparch_exec_preload.so`. wl_shm → RGBA/RGBX damage-region conversion into a persistent backbuffer (memcpy for ABGR/XBGR8888, NEON R/B swap for ARGB/XRGB8888), posted by a dedicated latest-frame presenter thread; perf counters logged every 300 posts. |
| Native Wayland host (`host/`) | Implemented, host-tested | wl_compositor/wl_shm (XBGR/ABGR/XRGB/ARGB8888, direct-copy formats advertised first)/linear zwp_linux_dmabuf_v1/xdg-shell/wl_output/wl_seat (touch/keyboard/pointer+axis) + text clipboard via wl_data_device; damage-union tracking, fractional output scale, vsync-paced frame callbacks (max_fps cap + Choreographer notify_vsync), perf stats. Smoke client test passes (ABGR gradient frames with partial damage, dmabuf frames, guest clipboard selection, non-blank PPM). Phosh/phoc nested test on Arch aarch64: see Testing. Android presentation path untested. |
| parch-shim (`shim/`) | Implemented, host-tested | Seccomp USER_NOTIF path remapping, ELF/shebang exec rewriting, LD_PRELOAD exec/posix_spawn/chdir interposers, runtime-dir mapping for `/run/user/1000`, shared-dir mapping for `/home/parch/Shared`. Integration test 29/29 on x86_64 host; aarch64 cross-builds and unit tests pass under qemu-user. Android SELinux/W^X behaviour untested on hardware. **The preload must be built against guest glibc and shipped in the rootfs** (`/usr/lib/parch/libparch_exec_preload.so`); a bionic/NDK-built copy cannot load into guest processes. |
| Rootfs download/extract | Implemented | HTTP Range resume, SHA-256, ustar/pax/GNU-longname tar reader with traversal + symlink-escape protection, staging-dir swap. `.tar.zst` requires libzstd linked at build time (`TRYPARCH_ZSTD_PREBUILT_DIR`); otherwise a clear runtime error. Device nodes/FIFOs are skipped (unprivileged); `/dev` is passed through by the shim. |
| Rootfs build + session init | Implemented, not yet run in CI | `scripts/build-rootfs.sh` builds `tryparch-rootfs-aarch64.tar.zst` from the Arch Linux ARM aarch64 tarball + android-phosh packages + pinned Parch packages (branding, parch-emoji-ios, ttf-vazircode, ttf-vazirmatn, ttf-apple-emoji) on a native ARM64 runner; root/parch password `1234`; `noto-fonts-emoji` excluded and IgnorePkg-pinned because it conflicts with `ttf-apple-emoji`. `parch-session-init --check` supports the Arch test harness. |
| CI (`.github/workflows/`) | Implemented | Host build + unit tests on x86_64 and native aarch64 runners, shellcheck. Publishing a GitHub Release builds APK + source (x86_64) and Parch aarch64 rootfs (ARM64, reusable `rootfs.yml`) in parallel and attaches all of them plus `SHA256SUMS` to the release. |
| GPU Venus / dmabuf | Implemented, unverified on device | dmabuf host protocol host-tested (smoke client presents dmabuf frames); Venus launcher + guest env + virglrenderer build script in tree; binaries not yet built/run on Android hardware. AHardwareBuffer zero-copy import still pending (linear dmabuf mmap today). |
| Audio (AAudio bridge) | Implemented, unverified on device | Virtual PipeWire sink + `parch-audio-forwarder` (pw-record → audio.sock) + native AAudio low-latency sink with audio-focus pause/resume, started by the foreground service. |
| Gradle wrapper | Committed | Gradle 8.7 wrapper (`gradlew` + `gradle/wrapper/gradle-wrapper.jar`) generated with the real Gradle distribution. |

## Known limitations (by design, from the spec)

- No systemd PID 1 / cgroups: Docker, Flatpak and logind-dependent
  services will not run; ordinary pacman packages do.
- No modem/camera passthrough: Android keeps telephony and camera.
- Android 12+ phantom-process toggle is a one-time manual step.
- Sideload distribution only (targetSdk 28): GitHub Releases, F-Droid,
  parchlinux.com — not Google Play.
- Camera-cutout inset is applied at session start, not live on rotation.

## Testing so far

- Host build (x86_64, Ubuntu 24.04): full CMake build clean;
  `ctest` 5/5 — frame conversion (29 checks: all four wl_shm
  formats, damage clipping, odd widths), Wayland host smoke
  (ABGR8888 + partial-damage union asserted), path resolver (38 checks),
  ELF exec planner (36 checks), parch-shim integration (29 checks:
  rootfs marker/symlink/cd/exec/pipeline/stat/readlink/mkdir/fake-root/
  `/dev` passthrough/`/dev/shm`/runtime-dir/AF_UNIX socket in runtime
  dir/shared-dir read/write/pwd).
- aarch64 cross-build (clang + `cmake/aarch64-archlinux.cmake`,
  sysroot = Arch Linux ARM rootfs): full build clean, including
  `parch-shim`, preload, Wayland host and tests. Unit tests pass
  under qemu-user; aarch64 Wayland host + smoke client pass under
  qemu-user (30 frames). `parch-shim` itself cannot run under
  qemu-user — qemu returns `ENOSYS` for seccomp user notification —
  so shim runtime verification is x86_64-native plus aarch64
  build/syntax; native aarch64/Android runtime remains to be tested.
- **Arch Linux aarch64 + Phosh integration** (`scripts/run-arch-phosh-test.sh`):
  plain Arch Linux ARM rootfs (phosh/phoc 0.59.0) in a chroot under
  qemu-user on an x86_64 host, native Wayland host outside (mirroring
  the APK split), session started through the real
  `parch-session-init`. Result: Phosh ready, 15 frames presented at
  **720x1440** (geometry via generated `phoc.ini` from
  `TRYPARCH_WIDTH/HEIGHT/SCALE`; without it wlroots defaults to
  1280x720), non-blank lockscreen UI pixels, injected tap delivered.
  Warnings are the expected no-system-bus ones (NM/UPower/BlueZ/
  logind absent in the test rootfs).
- **Performance quick wins (0.1.1):** damage-aware conversion into a
  persistent backbuffer (memcpy ABGR/XBGR, NEON ARGB/XRGB — ld4/st4
  verified in the aarch64 binary, conversion test passes under
  qemu-user), async latest-frame Android presenter, vsync-paced
  frame callbacks, and performance mode (75% render resolution,
  fractional scale, 60 fps cap, default on).  Verified against real
  phoc/Phosh on Arch aarch64 at both 720x1440 scale 2 and
  performance geometry 540x1080 scale 1.5 (15 frames each, tap
  delivered, non-blank UI).  Honest note: current phoc/wlroots
  still picks XRGB8888 and sends full-frame damage, so today the
  effective wins are NEON conversion, pacing, async posting and
  the lower render resolution; the memcpy/damage paths engage if
  phoc starts choosing ABGR/XBGR or partial damage.
- Static checks on the Android side: shellcheck/`sh -n` on
  `parch-session-init`, TOML/YAML parsing, Kotlin↔JNI signature
  cross-check.
- **Android APK build:** `assembleDebug` succeeds for
  `com.parchlinux.tryparch` 0.3.0 (versionCode 3, minSdk 30,
  targetSdk 28, arm64-v8a only) with JDK 17, SDK platform/build-tools
  35, NDK 27.0.12077973 and static arm64 prebuilts (libffi,
  libxkbcommon, libwayland-server, libzstd) built by
  `scripts/build-prebuilts.sh`. The APK contains
  `libtryparch_host.so`, `libparch-shim.so` and
  `libparch_exec_preload.so` under `lib/arm64-v8a/`.
- **Emulator attempt:** no KVM on the build host. API 35 x86_64 TCG
  stayed adb-offline after ~14 minutes. API 30 x86_64 TCG booted
  (`sys.boot_completed=1`) and the APK pushed to the device, but
  `system_server` repeatedly crashed during install
  (DeviceStorageMonitorService/StorageManager NPE, package service
  broken pipe), so the app could not be installed/launched and no
  screenshot was captured.
- **Not yet:** Phosh boot, performance (FPS), touch latency, battery,
  GPU Venus, audio, or SELinux behaviour on real Android hardware.
  Those remain the on-device exit criteria.
