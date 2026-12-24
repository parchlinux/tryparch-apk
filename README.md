# tryparch

Run Parch / Arch GNU/Linux Mobile with Phosh inside a normal Android app, at native ARM64 speed.

No root, no bootloader unlock, no proot or ptrace, no VNC or X11.

> [!WARNING]
> All planned milestones are implemented in source (0.3.0), but GPU, audio and on-device Android behaviour have not been verified on real hardware yet. See [docs/STATUS.md](docs/STATUS.md) for details.

## How it works

Android already runs an ARM64 Linux kernel, so tryparch doesn't need to emulate a CPU or translate every syscall.

### parch-shim

A seccomp-BPF supervisor (`SECCOMP_RET_USER_NOTIF`) that remaps guest paths such as `/usr` and `/etc` into a rootfs in app-private storage. Syscalls that don't touch paths (about 95% of them) go straight to the host kernel.

File descriptors are injected with `SECCOMP_IOCTL_NOTIF_ADDFD`, and ELF `PT_INTERP` and shebang interpreters are rewritten to use the rootfs loader. An `LD_PRELOAD` library wraps `execve` and `posix_spawn` so that apps launched by Phosh or GLib stay inside the rootfs.

### Wayland host

A minimal single-output Wayland server built into the APK. An unmodified `phoc` runs nested on it (`WLR_BACKENDS=wayland`), and its `wl_shm` or `zwp_linux_dmabuf_v1` buffers are presented to an Android `SurfaceView`.

It does damage-aware conversion, asynchronous latest-frame presentation and vsync-paced frame callbacks, with an optional 75% render mode for performance. Touch, keys, external pointer, scroll and text clipboard are forwarded to the guest.

The same code also builds on desktop Linux as `tryparch-wayland-host` for testing.

### Android app

The Kotlin side provides the display surface, a foreground service, the JNI bridge and a first-run wizard. The wizard probes the device, explains Android's phantom process limits, then downloads (resumable), verifies (SHA-256) and extracts the rootfs.

Other features include a shared folder at `~/Shared` through the Storage Access Framework, a PipeWire to AAudio bridge and a Venus GPU host launcher.

### Rootfs

A lean Parch image without systemd, built from the Arch Linux ARM aarch64 tarball with the `android-phosh` package set and Parch branding, emoji and Vazir font packages. `parch-session-init` supervises the session and starts D-Bus, PipeWire and `phoc -E phosh`.

## Installation

Download the APK from this repository's Releases page and sideload it. The setup wizard fetches the rootfs on first launch.

The default password for `root` and `parch` is `1234`.

The app targets SDK 28, which is required to `execve` binaries unpacked into app-private storage. For this reason it isn't distributed on Google Play.

## Building

### Host and tests

You need a C++20 compiler, CMake 3.22 or newer, and the development files for `libwayland-server`, `wayland-scanner` and `libxkbcommon`.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### APK

You need the Android SDK, NDK 27 and a prebuilt `libwayland-server` for `arm64-v8a`. Generate the Gradle wrapper once, then build:

```sh
gradle wrapper
./gradlew assembleDebug
```

See [docs/ANDROID.md](docs/ANDROID.md) for the full instructions.

### Rootfs

Requires root and network access, on native aarch64 or on x86_64 with qemu-user.

```sh
sudo scripts/build-rootfs.sh
```

## Testing with Phosh on Arch Linux

The guest is aarch64, matching what runs on Android. On x86_64 hosts it runs through qemu-user.

Set up an Arch Linux ARM rootfs with Phosh and phoc (only needed once):

```sh
sudo scripts/setup-arch-aarch64.sh
```

Build the native host and run Phosh nested inside it:

```sh
cmake -S . -B build
cmake --build build -j
scripts/run-arch-phosh-test.sh
```

The test goes through the real `parch-session-init` at 720x1440, injects taps and asserts that the rendered frame isn't blank.

To cross-build everything for aarch64 against that rootfs:

```sh
cmake -S . -B build-aarch64 \
  -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-archlinux.cmake \
  -DTRYPARCH_SYSROOT=$HOME/workspace/arch-aarch64/rootfs \
  -DTRYPARCH_QEMU=$HOME/workspace/arch-aarch64/qemu-aarch64-static
cmake --build build-aarch64 -j
```

## Releasing

Publishing a GitHub Release triggers `.github/workflows/release.yml`. It builds the APK and source tarball on x86_64 and the rootfs (`tryparch-rootfs-aarch64.tar.zst`) on a native ARM64 runner, then attaches them to the release along with `SHA256SUMS`.

The rootfs can also be built on its own with the **Rootfs (Parch aarch64)** workflow.

## Known quirks

`ttf-apple-emoji` conflicts with `noto-fonts-emoji`, so Noto emoji isn't installed and is listed in pacman's `IgnorePkg`.

## License

[GPL-3.0-or-later](LICENSE). The bundled `xdg-shell.xml` is MIT-licensed by its authors (see its copyright header).
