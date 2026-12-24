<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Rootfs profile: android-phosh

This directory holds the android-phosh package profile plus the
session supervisor scripts installed into the tryparch guest rootfs.
The image itself is built by `scripts/build-rootfs.sh` from the plain
Arch Linux ARM aarch64 tarball (no pootstrap merge needed anymore);
`android-phosh.toml` documents the package set that script installs.

| File | Purpose |
| --- | --- |
| `android-phosh.toml` | Package profile: aarch64, zstd, lean non-systemd Phosh package set |
| `parch-session-init` | Installed to `/usr/local/bin/parch-session-init`; sets up env/D-Bus/PipeWire and execs `phoc -E phosh` nested on the APK's Wayland host |
| `parch-audio-forwarder` | Installed to `/usr/local/bin/parch-audio-forwarder`; streams the virtual PipeWire sink monitor to the APK's AAudio bridge |
| `pipewire-tryparch.conf` | Installed to `/etc/pipewire/pipewire.conf.d/tryparch.conf`; defines the virtual `tryparch` PipeWire sink |

## Building the rootfs

Publishing a GitHub Release runs `.github/workflows/release.yml`,
which builds the APK and the rootfs in parallel and attaches both
(plus source tarball and `SHA256SUMS`) to the release. The rootfs job
(`.github/workflows/rootfs.yml`, native ARM64 runner) runs:

```sh
sudo scripts/build-rootfs.sh dist/tryparch-rootfs-aarch64.tar.zst
```

That script downloads the Arch Linux ARM aarch64 tarball, installs
the android-phosh package set with pacman in a chroot, then installs
the pinned Parch packages from `mirror.parchlinux.ir`
(`parch-branding`, `parch-emoji-ios`, `ttf-vazircode`,
`ttf-vazirmatn`, `ttf-apple-emoji`; all `arch=any`). It also:

1. Installs `parch-session-init` and `parch-audio-forwarder` to
   `/usr/local/bin/` (mode `0755`) and `pipewire-tryparch.conf` to
   `/etc/pipewire/pipewire.conf.d/tryparch.conf`.
2. Builds `libparch_exec_preload.so` against guest glibc (not the
   Android NDK/bionic) and installs it to
   `/usr/lib/parch/libparch_exec_preload.so`.
3. Renames the base tarball's `alarm` user to `parch` (uid/gid 1000,
   `/home/parch`, `/home/parch/Shared`, `/run/user/1000`) and sets
   the default password for both `root` and `parch` to **`1234`**.
4. Removes kernel/firmware/modem packages and enables
   `DisableSandbox` in `/etc/pacman.conf` (pacman 7+ sandbox cannot
   run inside parch-shim).

### Emoji conflict (important)

`ttf-apple-emoji` declares conflicts with `noto-fonts-emoji` (and
`ttf-symbola`, `ttf-joypixels`, `ttf-twemoji-color`,
`ttf-whatsapp-emoji`) and provides `emoji-font`. The build therefore
never installs `noto-fonts-emoji`, removes it if the base tarball
ever ships it, deletes any stray `NotoColorEmoji.ttf`, and pins the
conflicting packages in pacman `IgnorePkg` so a guest `pacman -Syu`
cannot pull Noto emoji back in. Do not add `noto-fonts-emoji` to the
package set.

## Testing without Android

On plain Arch Linux (aarch64 rootfs, e.g. under qemu-user or on ARM
hardware) with `phosh`/`phoc` installed:

```sh
./parch-session-init --check   # environment + tool availability
```

For a full nested session, run the tryparch Wayland host first so a
`wayland-host` socket exists in `$XDG_RUNTIME_DIR`, then run
`./parch-session-init`; phoc connects with `WLR_BACKENDS=wayland` and
Phosh renders into the host surface, exactly as inside the APK.
