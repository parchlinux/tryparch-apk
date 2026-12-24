<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Building and running tryparch.apk

tryparch is an ordinary unprivileged Android app that boots Parch
GNU/Linux Mobile with Phosh on unrooted ARM64 phones (Android 11+).
phoc runs unmodified, nested as a Wayland client of a small native
Wayland host inside the APK (`WLR_BACKENDS=wayland`, wl_shm and
linear `zwp_linux_dmabuf_v1` buffers);
guest binaries run at native speed under the parch-shim seccomp
supervisor. No root, no bootloader unlock, no proot, no VNC/X11.

## Why targetSdk 28 (do not "fix" this)

Since Android 10, SELinux W^X blocks `execve()` of files in an app's
writable private storage for apps targeting API 29+. tryparch must exec
unpacked Parch binaries from `files/r`, so it **targets API 28 while
compiling against API 35**, exactly like other sideloaded Linux-runtime
apps. Consequence: distribution is via GitHub Releases / F-Droid /
parchlinux.com, **not Google Play**. `compileSdk = 35`, `minSdk = 30`,
`abiFilters = ["arm64-v8a"]`, NDK 27, CMake 3.22+.

## Prerequisites

- JDK 17
- Android SDK with platform 35, build-tools, CMake 3.22.1 and
  **NDK 27** (`sdkmanager "ndk;27.0.12077973" "cmake;3.22.1"`)
- Gradle 8.7+ (the wrapper properties are committed; generate the
  wrapper jar once with `gradle wrapper --gradle-version 8.7` — it is
  intentionally not faked in this repo)
- A prebuilt **libwayland-server** for arm64-v8a (below)
- Optionally a prebuilt **libzstd** for arm64-v8a (below); without it,
  `.tar.zst` rootfs extraction reports a clear error and only plain
  `.tar` rootfs archives install

## Prebuilding libwayland-server (and libzstd) for arm64-v8a

Android does not ship libwayland-server. The repository script builds
static PIC arm64-v8a copies of libffi, libxkbcommon,
libwayland-server and libzstd with the NDK:

```sh
export ANDROID_HOME=$HOME/Android/Sdk   # adjust to your SDK path
scripts/build-prebuilts.sh
```

By default it installs into
`~/workspace/android-toolchain/prebuilts/arm64-v8a` with this layout:

```text
include/wayland-server.h, xkbcommon/xkbcommon.h, zstd.h, ...
lib/libwayland-server.a libffi.a libxkbcommon.a libzstd.a
```

Set `PREFIX`, `WORK`, `NDK`/`ANDROID_NDK_HOME`, `API` or `JOBS` to
override the script defaults. Host tools needed are curl, tar,
python3, make, pkg-config and wayland-scanner; meson/ninja are
bootstrapped locally by the script when absent.

The app CMake build fails with an explanatory error if
`TRYPARCH_WAYLAND_PREBUILT_DIR` is unset; it never silently links a
host-architecture library into the APK.

## Building the APK

```sh
gradle wrapper --gradle-version 8.7   # once, if ./gradlew is missing
./gradlew :app:assembleDebug \
  -Ptryparch.waylandPrebuiltDir=$HOME/workspace/android-toolchain/prebuilts/arm64-v8a \
  -Ptryparch.zstdPrebuiltDir=$HOME/workspace/android-toolchain/prebuilts/arm64-v8a
adb install -r app/build/outputs/apk/debug/app-debug.apk
```

The native build produces three artifacts, all extracted to
`nativeLibraryDir` (`useLegacyPackaging = true`,
`android:extractNativeLibs="true"`):

| Artifact | What it is |
| --- | --- |
| `libtryparch_host.so` | JNI bridge + ANativeWindow presenter + shared Wayland host core (`host/src/wayland_host.cpp`) |
| `libparch-shim.so` | parch-shim seccomp supervisor, a PIE executable with a `.so` name so AGP packages/extracts it |
| `libparch_exec_preload.so` | LD_PRELOAD exec-rewriting library (also installed into the rootfs at `/usr/lib/parch/`) |

Verify after building that all three are present in the APK
(`unzip -l app-debug.apk | grep lib/arm64-v8a`); if AGP ever stops
packaging the executable target, that check catches it before a device
does.

## Session spawn model

Native code owns process spawning (not Kotlin `ProcessBuilder`), so the
shim runs in its own session/process group and shutdown is a clean
group SIGTERM with SIGKILL escalation:

```
libparch-shim.so --rootfs <files/r> --runtime-dir <files/run> \
    --shared-dir <files/shared> \
    --preload /usr/lib/parch/libparch_exec_preload.so \
    -- /usr/local/bin/parch-session-init
```

- `files/r` is the rootfs (short name on purpose: Unix socket paths
  must stay under the 108-byte `sun_path` limit).
- `files/run` holds host-side sockets (`wayland-host`, plus
  `venus.sock` when the optional GPU host is packaged and
  `audio.sock` for the AAudio bridge). The Wayland host binds
  `wayland-host` there before the shim starts; parch-shim maps guest
  `/run/user/1000/*` paths onto this directory.
- `files/shared` is the local mirror of the optional SAF shared
  folder and is mapped into the guest as `/home/parch/Shared`.
- Guest environment includes `XDG_RUNTIME_DIR=/run/user/1000`,
  `WAYLAND_DISPLAY=wayland-host`, `WLR_BACKENDS=wayland`,
  `TRYPARCH_RUNTIME_DIR`, `TRYPARCH_ROOTFS` and `PARCH_TOP_INSET_PX`
  (camera-cutout inset; applied at session start, not live).
- Session stdout/stderr append to `files/run/session.log`.

`TryParchService` (foreground service, notification with Restart /
Shut down) owns host + session lifetime; `MainActivity` only forwards
the surface, multi-touch and keys. Backgrounding detaches the surface
and pauses presentation while Phosh keeps running.

## First run

`SetupWizardActivity` walks five stages with persisted checkpoints:

1. **Device probe** — ARM64, Android 11+, kernel version (5.9+ enables
   the seccomp ADDFD fast path), RAM, free storage, Vulkan presence.
2. **Child-process limit** — Android 12+ kills apps with >32 child
   ("phantom") processes; a Phosh session exceeds that. Android 13+:
   enable *Disable child process restrictions* in Developer options
   (the wizard deep-links there). Android 12: run the copyable command
   `adb shell settings put global settings_enable_monitor_phantom_procs false`.
3. **Rootfs** — resumable download (HTTP Range) or pick a local file
   via the Storage Access Framework; SHA-256 verification; extraction
   to a staging directory with path-traversal/symlink-escape
   protection, swapped into `files/r` only on success.
4. **Host daemon binding** and 5. **session launch** — happen in
   `TryParchService` when `MainActivity` opens.

## Implemented, with verification limits

- **GPU acceleration:** the host advertises linear
  `zwp_linux_dmabuf_v1`; JNI launches packaged
  `libvirgl_test_server.so --venus` when present, and
  `parch-session-init` then selects guest Mesa Zink/Venus over the
  vtest socket. `scripts/build-virglrenderer-android.sh` builds the
  optional virglrenderer binaries. AHardwareBuffer zero-copy import
  is still pending, and Venus-on-Android is unverified on hardware.
  Without the GPU binaries, Pixman/software GL remains the fallback.
- **Presentation:** only the damaged region is converted into a
  persistent backbuffer (memcpy for ABGR/XBGR8888, NEON for
  ARGB/XRGB8888) and posted by a dedicated latest-frame thread, so
  BufferQueue waits never block the Wayland event loop. Frame
  callbacks are paced to the panel refresh (Choreographer vsync +
  a max-fps cap). Performance mode (default on, toggle in the setup
  wizard or the session notification) renders at 75% of panel
  resolution with a proportionally smaller fractional output scale
  and a 60 fps cap; SurfaceFlinger upscales.
- **Audio:** guest PipeWire virtual sink + `parch-audio-forwarder`
  streams 48 kHz stereo s16le PCM to `audio.sock`; native code feeds
  a low-latency AAudio stream with audio-focus pause/resume. This is
  implemented in source and still needs on-device verification.
- **Daily-driver features:** text clipboard sync both ways, SAF
  shared folder mirrored to guest `~/Shared`, and external
  mouse/stylus pointer + scroll forwarding are implemented.
  Drag-and-drop is not implemented.
- **Rootfs releases:** publishing a GitHub Release builds the APK and
  `tryparch-rootfs-aarch64.tar.zst` (Arch Linux ARM aarch64 tarball +
  android-phosh packages + Parch branding/emoji/Vazir packages, via
  `scripts/build-rootfs.sh`) and attaches both to the release.
  Default root/parch password is `1234`. `ttf-apple-emoji` conflicts
  with `noto-fonts-emoji`, so Noto emoji is intentionally absent and
  pinned in pacman `IgnorePkg`.

See `docs/STATUS.md` for the milestone-by-milestone state, including
what has and has not been tested on real Android hardware.
