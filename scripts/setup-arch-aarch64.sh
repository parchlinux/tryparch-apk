#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Set up a plain Arch Linux aarch64 rootfs with Phosh for tryparch tests.
#
# The guest is aarch64 because that is what runs on Android. On an
# aarch64 host this is a plain chroot; on x86_64 it additionally uses
# qemu-user-static + binfmt so aarch64 binaries execute (the Wayland
# host itself can still run natively, mirroring the Android APK).
#
# Usage: scripts/setup-arch-aarch64.sh [BASE_DIR]
#   BASE_DIR default: ~/workspace/arch-aarch64 (rootfs in $BASE_DIR/rootfs)
# Requires root (chroot + mounts) and network.
set -eux
BASE="${1:-$HOME/workspace/arch-aarch64}"
ROOT="$BASE/rootfs"
mkdir -p "$BASE/dl"
cd "$BASE/dl"

HOST_ARCH="$(uname -m)"
if [ "$HOST_ARCH" != "aarch64" ] && [ ! -x "$BASE/qemu-aarch64-static" ]; then
    # Debian bookworm qemu-user-static is a true static binary.
    curl -L --retry 3 -o qemu-user-static.deb \
        https://deb.debian.org/debian/pool/main/q/qemu/qemu-user-static_7.2+dfsg-7+deb12u18+b3_amd64.deb
    mkdir -p qemu-extract
    dpkg-deb -x qemu-user-static.deb qemu-extract
    cp qemu-extract/usr/bin/qemu-aarch64-static "$BASE/qemu-aarch64-static"
    chmod +x "$BASE/qemu-aarch64-static"
fi

if [ ! -x "$ROOT/usr/bin/pacman" ]; then
    if [ ! -f ArchLinuxARM-aarch64-latest.tar.gz ]; then
        curl -L --retry 3 -C - -o ArchLinuxARM-aarch64-latest.tar.gz \
            http://os.archlinuxarm.org/os/ArchLinuxARM-aarch64-latest.tar.gz
    fi
    sha256sum ArchLinuxARM-aarch64-latest.tar.gz | tee "$BASE/rootfs-tarball.sha256"
    mkdir -p "$ROOT"
    tar -xpf ArchLinuxARM-aarch64-latest.tar.gz -C "$ROOT"
fi

if [ "$HOST_ARCH" != "aarch64" ]; then
    cp "$BASE/qemu-aarch64-static" "$ROOT/usr/bin/qemu-aarch64-static"
    if [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ]; then
        mountpoint -q /proc/sys/fs/binfmt_misc ||
            mount -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc
        [ -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ] || printf ':qemu-aarch64:M::\\x7fELF\\x02\\x01\\x01\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x02\\x00\\xb7\\x00:\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\x00\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfe\\xff\\xff\\xff:%s:F\n' \
            "$BASE/qemu-aarch64-static" > /proc/sys/fs/binfmt_misc/register
    fi
fi

# Direct mirror (no geo-IP redirect): the redirecting geo mirror
# breaks behind some proxies (pacman: "Received HTTP/0.9 when not
# allowed"). Any single Arch Linux ARM mirror works here.
cat > "$ROOT/etc/pacman.d/mirrorlist" <<'MIRRORS'
Server = http://va.us.mirror.archlinuxarm.org/$arch/$repo
Server = http://ca.us.mirror.archlinuxarm.org/$arch/$repo
Server = http://mirror.archlinuxarm.org/$arch/$repo
MIRRORS
rm -f "$ROOT/etc/resolv.conf"
cp -L /etc/resolv.conf "$ROOT/etc/resolv.conf" || true
# pacman sandbox / download-user do not work reliably in a plain chroot.
sed -i 's/^#DisableSandbox/DisableSandbox/' "$ROOT/etc/pacman.conf" || true
grep -q '^DisableSandbox' "$ROOT/etc/pacman.conf" ||
    sed -i '/^\[options\]/a DisableSandbox' "$ROOT/etc/pacman.conf"
sed -i 's/^DownloadUser/#DownloadUser/' "$ROOT/etc/pacman.conf" || true
# CheckSpace cannot determine the root mount point inside a plain chroot.
sed -i 's/^CheckSpace/#CheckSpace/' "$ROOT/etc/pacman.conf" || true
sed -i 's/^#ParallelDownloads.*/ParallelDownloads = 5/' "$ROOT/etc/pacman.conf" || true

# NOTE: mounts + binfmt registration live in this process's mount
# namespace, so setup and every chroot test run must do them in the
# same invocation. /dev is a fresh tmpfs with individual device binds
# (binding all of /dev and mknod are both denied in some containers).
mountpoint -q "$ROOT/proc" || mount -t proc proc "$ROOT/proc"
mountpoint -q "$ROOT/sys" || mount --bind /sys "$ROOT/sys" || true
if ! mountpoint -q "$ROOT/dev"; then
    mount -t tmpfs tmpfs "$ROOT/dev"
    for d in null zero full random urandom tty; do
        touch "$ROOT/dev/$d"
        mount --bind "/dev/$d" "$ROOT/dev/$d" || true
    done
    mkdir -p "$ROOT/dev/pts" "$ROOT/dev/shm"
    mount -t devpts devpts "$ROOT/dev/pts" || true
    mount -t tmpfs tmpfs "$ROOT/dev/shm" || true
    ln -sf /proc/self/fd "$ROOT/dev/fd"
    ln -sf /proc/self/fd/0 "$ROOT/dev/stdin"
    ln -sf /proc/self/fd/1 "$ROOT/dev/stdout"
    ln -sf /proc/self/fd/2 "$ROOT/dev/stderr"
fi
mountpoint -q "$ROOT/run" || mount -t tmpfs tmpfs "$ROOT/run"

chroot "$ROOT" /usr/bin/uname -a
chroot "$ROOT" /bin/bash -euxc '
    pacman-key --init
    pacman-key --populate archlinuxarm
    pacman -Syu --noconfirm --needed \
        cmake git gcc pkgconf python wayland wayland-protocols libxkbcommon \
        phosh phoc squeekboard dbus mesa pipewire pipewire-pulse foot
    pacman -Q phosh phoc wayland libxkbcommon
    uname -m
'
echo "ARCH_AARCH64_SETUP_OK rootfs=$ROOT"
