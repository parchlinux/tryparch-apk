#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build tryparch-rootfs-aarch64.tar.zst: the Parch GNU/Linux Mobile
# guest rootfs that tryparch.apk unpacks into app-private storage and
# boots unrooted under parch-shim (phoc nested on the APK Wayland host).
#
# Base is the plain Arch Linux ARM aarch64 tarball (the guest is
# aarch64 because that is what runs on Android). On top of it:
#   * the android-phosh package set (phosh/phoc/squeekboard, PipeWire,
#     Mesa + vulkan-virtio for Venus, terminal/files/editor/browser),
#   * the Parch packages from mirror.parchlinux.ir (branding, iOS
#     emoji config, Vazir fonts, Apple Color Emoji),
#   * tryparch's session-init / audio forwarder / PipeWire config and
#     a guest-glibc build of libparch_exec_preload.so,
#   * user `parch` (uid/gid 1000); root and parch passwords are both
#     $ROOTFS_PASSWORD (default: 1234).
#
# Emoji conflict, kept in mind on purpose: ttf-apple-emoji declares
#   conflicts=(noto-fonts-emoji ttf-symbola ttf-joypixels
#              ttf-twemoji-color ttf-whatsapp-emoji)
# and provides emoji-font. So this script never installs
# noto-fonts-emoji, removes it if the base tarball ever ships it, and
# pins the conflicting packages in pacman.conf IgnorePkg so a later
# `pacman -Syu` inside the guest cannot pull Noto emoji back in and
# break the Apple emoji setup. (parch-emoji-ios's install scriptlet
# also deletes NotoColorEmoji.ttf; we assert it is gone.)
#
# Usage: scripts/build-rootfs.sh [OUTPUT.tar.zst]
#   OUTPUT default: dist/tryparch-rootfs-aarch64.tar.zst
# Env: ROOTFS_PASSWORD (default 1234), WORK_DIR, BASE_TARBALL_URL,
#      QEMU_STATIC (only needed on non-aarch64 hosts).
# Requires: root (chroot + bind mounts), network, curl, tar, zstd and
# a C compiler for the preload (native on aarch64, aarch64-linux-gnu-*
# cross compiler elsewhere). The GitHub workflow runs this on a native
# ubuntu-24.04-arm runner, so no qemu is involved there.
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUTPUT="${1:-$REPO_DIR/dist/tryparch-rootfs-aarch64.tar.zst}"
case "$OUTPUT" in
    /*) ;;
    *) OUTPUT="$PWD/$OUTPUT" ;;
esac
ROOTFS_PASSWORD="${ROOTFS_PASSWORD:-1234}"
BASE_TARBALL_URL="${BASE_TARBALL_URL:-http://os.archlinuxarm.org/os/ArchLinuxARM-aarch64-latest.tar.gz}"
WORK_DIR="${WORK_DIR:-$(mktemp -d /tmp/tryparch-rootfs.XXXXXX)}"
ROOTFS="$WORK_DIR/rootfs"
DL_DIR="$WORK_DIR/dl"
mkdir -p "$ROOTFS" "$DL_DIR" "$(dirname "$OUTPUT")"

if [ "$(id -u)" -ne 0 ]; then
    if command -v sudo >/dev/null 2>&1; then
        exec sudo -E "$0" "$OUTPUT"
    fi
    echo "error: build-rootfs.sh needs root (chroot + mounts)" >&2
    exit 1
fi

# Parch packages (arch=any, so they install fine on aarch64). Pinned
# URLs: bump deliberately, together with the conflict note above.
PARCH_PACKAGES=(
    "https://mirror.parchlinux.ir/world/x86_64/parch-branding-2026.06.13-0-any.pkg.tar.zst"
    "https://mirror.parchlinux.ir/world/x86_64/parch-emoji-ios-6-0-any.pkg.tar.zst"
    "https://mirror.parchlinux.ir/world/x86_64/ttf-vazircode-1.1.2-4-any.pkg.tar.zst"
    "https://mirror.parchlinux.ir/world/x86_64/ttf-vazirmatn-33.003-3-any.pkg.tar.zst"
    "https://mirror.parchlinux.ir/world/x86_64/ttf-apple-emoji-18.4-1-any.pkg.tar.zst"
)

# Arch Linux ARM repo packages. Deliberately NOT noto-fonts-emoji
# (conflicts with ttf-apple-emoji, see header). parch-emoji-ios also
# depends on opendesktop-fonts + ttf-baekmuk and parch-branding on
# lsb-release, so those are installed from the repos first; the five
# Parch packages then go in as one `pacman -U` transaction so their
# interdependencies (parch-emoji-ios -> ttf-*) resolve together.
REPO_PACKAGES=(
    phosh phoc squeekboard gnome-session dbus
    pipewire pipewire-pulse wireplumber socat
    mesa vulkan-virtio
    gnome-console nautilus gnome-text-editor gnome-calculator gnome-control-center epiphany
    noto-fonts ttf-dejavu adwaita-fonts
    lsb-release opendesktop-fonts ttf-baekmuk
    sudo xdg-user-dirs gvfs glib-networking
    # Session services gnome-session would autostart: secret service
    # (Epiphany/passwords) + polkit authentication agent.
    gnome-keyring polkit-gnome
    # Compatibility + diagnostics (all verified in Arch ARM repos):
    # icon themes/mime/desktop caches Phosh expects, CA certs for
    # epiphany/pacman HTTPS, strace + mesa/vulkan info for on-device
    # "session won't start" reports.
    adwaita-icon-theme hicolor-icon-theme shared-mime-info
    desktop-file-utils ca-certificates
    strace mesa-utils vulkan-tools file less procps-ng
)

# Bare-metal leftovers from the base tarball: Android's kernel drives
# the hardware, there is no systemd PID 1 / logind / NetworkManager in
# the guest, and firmware alone is most of a gigabyte.
REMOVE_PATTERNS=(
    '^linux-aarch64$' '^linux-firmware' '^mkinitcpio'
    '^modemmanager$' '^networkmanager$'
    '^wpa_supplicant$'
)

MOUNTS=()
cleanup() {
    local i
    for ((i = ${#MOUNTS[@]} - 1; i >= 0; i--)); do
        umount "${MOUNTS[i]}" 2>/dev/null || umount -l "${MOUNTS[i]}" 2>/dev/null || true
    done
}
trap cleanup EXIT

chroot_run() {
    chroot "$ROOTFS" /usr/bin/env -i \
        HOME=/root TERM="${TERM:-xterm}" \
        PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/bin \
        "$@"
}
pacman_guest() {
    chroot_run /usr/bin/pacman --noconfirm "$@"
}

echo "==> Downloading Arch Linux ARM aarch64 tarball"
curl -fL --retry 3 -C - -o "$DL_DIR/ArchLinuxARM-aarch64-latest.tar.gz" \
    "$BASE_TARBALL_URL"
# Upstream publishes an .md5 next to the tarball; verify when present.
if curl -fsL --retry 3 -o "$DL_DIR/base.tar.gz.md5" "$BASE_TARBALL_URL.md5"; then
    (cd "$DL_DIR" && sed 's| .*|  ArchLinuxARM-aarch64-latest.tar.gz|' \
        base.tar.gz.md5 | md5sum -c -)
else
    echo "warning: no .md5 published for base tarball; sha256:" >&2
    sha256sum "$DL_DIR/ArchLinuxARM-aarch64-latest.tar.gz"
fi

echo "==> Extracting base rootfs"
# Device nodes are skipped: RootfsManager cannot create them
# unprivileged on Android anyway and parch-shim passes /dev through.
tar -xpf "$DL_DIR/ArchLinuxARM-aarch64-latest.tar.gz" \
    --numeric-owner --exclude='./dev/*' --exclude='dev/*' -C "$ROOTFS"

# Non-aarch64 host: run guest binaries through qemu-user + binfmt.
if [ "$(uname -m)" != "aarch64" ]; then
    QEMU_STATIC="${QEMU_STATIC:-$(command -v qemu-aarch64-static || true)}"
    if [ -z "$QEMU_STATIC" ]; then
        echo "error: non-aarch64 host needs qemu-aarch64-static (set QEMU_STATIC)" >&2
        exit 1
    fi
    cp "$QEMU_STATIC" "$ROOTFS/usr/bin/qemu-aarch64-static"
    chmod +x "$ROOTFS/usr/bin/qemu-aarch64-static"
    if [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ]; then
        mountpoint -q /proc/sys/fs/binfmt_misc ||
            mount -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc
        printf ':qemu-aarch64:M::\\x7fELF\\x02\\x01\\x01\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x02\\x00\\xb7\\x00:\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\x00\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfe\\xff\\xff\\xff:%s:F\n' \
            "$ROOTFS/usr/bin/qemu-aarch64-static" \
            > /proc/sys/fs/binfmt_misc/register
    fi
fi

echo "==> Configuring pacman (mirrors, sandbox off, emoji conflict guard)"
# Direct mirrors, no geo-IP redirector.
cat > "$ROOTFS/etc/pacman.d/mirrorlist" <<'MIRRORS'
Server = http://va.us.mirror.archlinuxarm.org/$arch/$repo
Server = http://ca.us.mirror.archlinuxarm.org/$arch/$repo
Server = http://mirror.archlinuxarm.org/$arch/$repo
MIRRORS
rm -f "$ROOTFS/etc/resolv.conf"
cp -L /etc/resolv.conf "$ROOTFS/etc/resolv.conf" 2>/dev/null ||
    printf 'nameserver 1.1.1.1\nnameserver 8.8.8.8\n' > "$ROOTFS/etc/resolv.conf"
# pacman sandbox / download user / CheckSpace do not work in a plain
# chroot, and the sandbox cannot work inside parch-shim on Android.
sed -i 's/^#DisableSandboxFilesystem/DisableSandboxFilesystem/' \
    "$ROOTFS/etc/pacman.conf"
sed -i 's/^#DisableSandboxSyscalls/DisableSandboxSyscalls/' \
    "$ROOTFS/etc/pacman.conf"
sed -i 's/^#DisableSandbox$/DisableSandbox/' "$ROOTFS/etc/pacman.conf"
grep -qE '^DisableSandbox(Filesystem)?$' "$ROOTFS/etc/pacman.conf" ||
    sed -i '/^\[options\]/a DisableSandbox' "$ROOTFS/etc/pacman.conf"
sed -i 's/^DownloadUser/#DownloadUser/' "$ROOTFS/etc/pacman.conf"
sed -i 's/^CheckSpace/#CheckSpace/' "$ROOTFS/etc/pacman.conf"
sed -i 's/^#ParallelDownloads.*/ParallelDownloads = 5/' "$ROOTFS/etc/pacman.conf"
# Emoji conflict guard (see header): ttf-apple-emoji replaces these.
if grep -q '^IgnorePkg' "$ROOTFS/etc/pacman.conf"; then
    sed -i '/^IgnorePkg/ s/$/ noto-fonts-emoji ttf-symbola ttf-joypixels ttf-twemoji-color ttf-whatsapp-emoji/' \
        "$ROOTFS/etc/pacman.conf"
else
    sed -i '/^\[options\]/a IgnorePkg = noto-fonts-emoji ttf-symbola ttf-joypixels ttf-twemoji-color ttf-whatsapp-emoji' \
        "$ROOTFS/etc/pacman.conf"
fi

echo "==> Mounting proc/sys/dev/run for the chroot"
mount -t proc proc "$ROOTFS/proc"; MOUNTS+=("$ROOTFS/proc")
mount --bind /sys "$ROOTFS/sys"; MOUNTS+=("$ROOTFS/sys")
mount -t tmpfs tmpfs "$ROOTFS/dev"; MOUNTS+=("$ROOTFS/dev")
for d in null zero full random urandom tty; do
    touch "$ROOTFS/dev/$d"
    mount --bind "/dev/$d" "$ROOTFS/dev/$d"; MOUNTS+=("$ROOTFS/dev/$d")
done
mkdir -p "$ROOTFS/dev/pts" "$ROOTFS/dev/shm"
mount -t devpts devpts "$ROOTFS/dev/pts"; MOUNTS+=("$ROOTFS/dev/pts")
mount -t tmpfs tmpfs "$ROOTFS/dev/shm"; MOUNTS+=("$ROOTFS/dev/shm")
ln -sf /proc/self/fd "$ROOTFS/dev/fd"
ln -sf /proc/self/fd/0 "$ROOTFS/dev/stdin"
ln -sf /proc/self/fd/1 "$ROOTFS/dev/stdout"
ln -sf /proc/self/fd/2 "$ROOTFS/dev/stderr"
mount -t tmpfs tmpfs "$ROOTFS/run"; MOUNTS+=("$ROOTFS/run")

echo "==> pacman-key + full upgrade"
chroot_run /usr/bin/pacman-key --init
chroot_run /usr/bin/pacman-key --populate archlinuxarm
pacman_guest -Syu --needed

echo "==> Installing android-phosh package set (no noto-fonts-emoji)"
pacman_guest -S --needed "${REPO_PACKAGES[@]}"

echo "==> Removing kernel/firmware/modem leftovers"
remove_list=()
while IFS= read -r pkg; do
    for pat in "${REMOVE_PATTERNS[@]}"; do
        if [[ "$pkg" =~ $pat ]]; then
            remove_list+=("$pkg")
            break
        fi
    done
done < <(pacman_guest -Qq)
if [ "${#remove_list[@]}" -gt 0 ]; then
    if ! pacman_guest -Rns "${remove_list[@]}"; then
        for pkg in "${remove_list[@]}"; do
            pacman_guest -Rns "$pkg" || true
        done
    fi
fi
rm -rf "${ROOTFS:?}"/boot/* "${ROOTFS:?}"/usr/lib/modules

echo "==> Installing Parch packages"
# If the base ever ships Noto emoji, it must go before ttf-apple-emoji
# (declared conflict) can install.
if pacman_guest -Q noto-fonts-emoji >/dev/null 2>&1; then
    pacman_guest -Rdd noto-fonts-emoji
fi
mkdir -p "$DL_DIR/parch-pkgs" "$ROOTFS/root/parch-pkgs"
for url in "${PARCH_PACKAGES[@]}"; do
    curl -fL --retry 3 -o "$DL_DIR/parch-pkgs/$(basename "$url")" "$url"
done
cp "$DL_DIR"/parch-pkgs/*.pkg.tar.zst "$ROOTFS/root/parch-pkgs/"
# One transaction: parch-emoji-ios depends on the ttf-* packages in
# the same set, and its repo deps were installed above. Build guest
# paths explicitly: a bare glob would expand on the host, not in the
# chroot.
guest_pkgs=()
for pkg_file in "$DL_DIR"/parch-pkgs/*.pkg.tar.zst; do
    guest_pkgs+=("/root/parch-pkgs/$(basename "$pkg_file")")
done
# LocalFileSigLevel=Optional in the base pacman.conf, so these
# unsigned local packages install without weakening repo SigLevel.
pacman_guest -U "${guest_pkgs[@]}"
rm -rf "${ROOTFS:?}/root/parch-pkgs"
rm -f "$ROOTFS/usr/share/fonts/noto/NotoColorEmoji.ttf"

echo "==> Users, passwords, hostname, locale"
# Base tarball ships user `alarm` (uid 1000, password alarm) and
# root/root. Rename alarm -> parch and set the default password.
if chroot_run /usr/bin/id alarm >/dev/null 2>&1; then
    chroot_run /usr/bin/usermod -l parch -d /home/parch -m alarm
    chroot_run /usr/bin/groupmod -n parch alarm || true
elif ! chroot_run /usr/bin/id parch >/dev/null 2>&1; then
    chroot_run /usr/bin/useradd -m -u 1000 -s /bin/bash parch
fi
for grp in wheel video audio input storage; do
    chroot_run /usr/bin/usermod -aG "$grp" parch 2>/dev/null || true
done
printf 'root:%s\nparch:%s\n' "$ROOTFS_PASSWORD" "$ROOTFS_PASSWORD" |
    chroot_run /usr/bin/chpasswd
mkdir -p "$ROOTFS/etc/sudoers.d"
printf '%%wheel ALL=(ALL:ALL) ALL\n' > "$ROOTFS/etc/sudoers.d/wheel"
chmod 0440 "$ROOTFS/etc/sudoers.d/wheel"
echo parch > "$ROOTFS/etc/hostname"
sed -i 's/^#en_US.UTF-8 UTF-8/en_US.UTF-8 UTF-8/' "$ROOTFS/etc/locale.gen" || true
# C.UTF-8 is built into glibc; generate en_US.UTF-8 explicitly too.
chroot_run /usr/bin/locale-gen en_US.UTF-8 || chroot_run /usr/bin/locale-gen || true
echo 'LANG=en_US.UTF-8' > "$ROOTFS/etc/locale.conf"
ln -sf /usr/share/zoneinfo/UTC "$ROOTFS/etc/localtime"

echo "==> Installing tryparch guest files"
install -Dm755 "$REPO_DIR/pootstrap-profile/parch-session-init" \
    "$ROOTFS/usr/local/bin/parch-session-init"
install -Dm755 "$REPO_DIR/pootstrap-profile/parch-audio-forwarder" \
    "$ROOTFS/usr/local/bin/parch-audio-forwarder"
install -Dm644 "$REPO_DIR/pootstrap-profile/pipewire-tryparch.conf" \
    "$ROOTFS/etc/pipewire/pipewire.conf.d/tryparch.conf"
# Exec preload must be built against guest glibc, not Android bionic.
# On the native aarch64 runner plain gcc does that (Ubuntu glibc is
# older than Arch's, so the result loads fine in the guest).
if [ "$(uname -m)" = "aarch64" ]; then
    PRELOAD_CC="${CC:-cc}"
else
    PRELOAD_CC="${CC:-aarch64-linux-gnu-gcc}"
fi
mkdir -p "$ROOTFS/usr/lib/parch"
"$PRELOAD_CC" -O2 -fPIC -shared -Wall -Wextra \
    -o "$ROOTFS/usr/lib/parch/libparch_exec_preload.so" \
    "$REPO_DIR/shim/preload/parch_exec_preload.c" -ldl
chmod 0755 "$ROOTFS/usr/lib/parch/libparch_exec_preload.so"
if command -v file >/dev/null 2>&1; then
    file "$ROOTFS/usr/lib/parch/libparch_exec_preload.so" | grep -q aarch64
fi
mkdir -p "$ROOTFS/home/parch/Shared" \
    "$ROOTFS/home/parch/.cache" "$ROOTFS/home/parch/.config" \
    "$ROOTFS/home/parch/.local/share" "$ROOTFS/home/parch/.local/state"
chown -R 1000:1000 "$ROOTFS/home/parch"

echo "==> Baking first-boot caches (schemas/icons/mime/fonts/ldconfig)"
# Without these, first Phosh start pays cache generation inside the
# shim (slow, and failures look like a hung black screen). All
# best-effort: a missing tool must not fail the image build.
chroot_run /usr/bin/glib-compile-schemas /usr/share/glib-2.0/schemas || true
for theme in hicolor Adwaita; do
    if [ -d "$ROOTFS/usr/share/icons/$theme" ]; then
        chroot_run /usr/bin/gtk-update-icon-cache -q -t -f \
            "/usr/share/icons/$theme" || true
    fi
done
chroot_run /usr/bin/update-mime-database /usr/share/mime || true
chroot_run /usr/bin/update-desktop-database /usr/share/applications || true
chroot_run /usr/bin/fc-cache -f >/dev/null 2>&1 || true
chroot_run /usr/bin/ldconfig || true
# CA trust store for epiphany / HTTPS pacman mirrors.
chroot_run /usr/bin/update-ca-trust || true

echo "==> Verifying image contents"
pacman_guest -Q phosh phoc squeekboard \
    parch-branding parch-emoji-ios \
    ttf-vazircode ttf-vazirmatn ttf-apple-emoji
if pacman_guest -Q noto-fonts-emoji >/dev/null 2>&1; then
    echo "error: noto-fonts-emoji installed; conflicts with ttf-apple-emoji" >&2
    exit 1
fi
test ! -e "$ROOTFS/usr/share/fonts/noto/NotoColorEmoji.ttf"
test -e "$ROOTFS/usr/share/fonts/apple-color-emoji/apple-color-emoji.ttf"
test -x "$ROOTFS/usr/local/bin/parch-session-init"
test -x "$ROOTFS/usr/bin/phoc"
test -e "$ROOTFS/usr/lib/parch/libparch_exec_preload.so"
grep -q '^NAME="Parch Linux"' "$ROOTFS/etc/os-release"
grep -q '^root:\$' "$ROOTFS/etc/shadow"
grep -q '^parch:\$' "$ROOTFS/etc/shadow"
test -f "$ROOTFS/usr/share/glib-2.0/schemas/gschemas.compiled"
pacman_guest -Q strace mesa-utils vulkan-tools shared-mime-info \
    desktop-file-utils adwaita-icon-theme hicolor-icon-theme \
    ca-certificates >/dev/null
pacman_guest -Q > "$OUTPUT.packages.txt"

echo "==> Cleaning caches/logs and unmounting"
pacman_guest -Scc >/dev/null 2>&1 || true
rm -rf "${ROOTFS:?}"/var/cache/pacman/pkg/* \
    "$ROOTFS"/var/log/* "$ROOTFS"/tmp/* \
    "$ROOTFS/root/.cache" "$ROOTFS"/home/parch/.cache/* \
    "$ROOTFS/usr/bin/qemu-aarch64-static"
# Machine-id: no systemd PID 1 in the guest to generate one, and
# dbus/GNOME misbehave without it. Bake a uuid into both locations
# (session-init regenerates if ever empty); per-device uniqueness is
# not required for a single-user sandbox rootfs. Guest shares
# Android's network namespace but not its resolver, so ship public
# DNS instead of a systemd-resolved stub symlink.
mkdir -p "$ROOTFS/var/lib/dbus"
if command -v dbus-uuidgen >/dev/null 2>&1; then
    dbus-uuidgen > "$ROOTFS/etc/machine-id" || true
fi
if [ ! -s "$ROOTFS/etc/machine-id" ]; then
    # Fallback: 32 hex chars from the kernel RNG.
    head -c 16 /dev/urandom | od -An -tx1 | tr -d ' \n' \
        > "$ROOTFS/etc/machine-id" || true
    echo >> "$ROOTFS/etc/machine-id"
fi
cp "$ROOTFS/etc/machine-id" "$ROOTFS/var/lib/dbus/machine-id"
test -s "$ROOTFS/etc/machine-id"
test -s "$ROOTFS/var/lib/dbus/machine-id"
printf 'nameserver 1.1.1.1\nnameserver 8.8.8.8\n' > "$ROOTFS/etc/resolv.conf"
cleanup
MOUNTS=()
trap - EXIT
rm -rf "${ROOTFS:?}"/proc/* "${ROOTFS:?}"/sys/* "${ROOTFS:?}"/dev/* "${ROOTFS:?}"/run/*
mkdir -p "$ROOTFS/run/user/1000" "$ROOTFS/run/shm" "$ROOTFS/tmp"
chown 1000:1000 "$ROOTFS/run/user/1000"
chmod 0700 "$ROOTFS/run/user/1000"
chmod 1777 "$ROOTFS/tmp" "$ROOTFS/run/shm"

echo "==> Packing $OUTPUT"
tar --numeric-owner --sort=name \
    --exclude='./proc/*' --exclude='./sys/*' \
    --exclude='./dev/*' \
    -C "$ROOTFS" -cf - . | zstd -T0 -15 -q -f -o "$OUTPUT.tmp"
mv "$OUTPUT.tmp" "$OUTPUT"
ls -lh "$OUTPUT" "$OUTPUT.packages.txt"
sha256sum "$OUTPUT"
echo "ROOTFS_BUILD_OK output=$OUTPUT"
