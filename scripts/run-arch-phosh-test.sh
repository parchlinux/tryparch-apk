#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run the Phosh integration test against the Arch Linux aarch64 rootfs.
#
# The Wayland host runs natively on this host (mirroring the Android
# APK, where host code is native and the guest is aarch64); phoc+Phosh
# run inside the aarch64 rootfs chroot (qemu-user + binfmt on x86_64,
# native on aarch64). Both share one runtime dir via bind mount.
#
# Prereqs: scripts/setup-arch-aarch64.sh has completed, and the host
# binary is built (cmake -S . -B build && cmake --build build).
#
# Usage: scripts/run-arch-phosh-test.sh [BASE_DIR]
# Env: HOST_BIN, FRAMES_WANTED (30), TIMEOUT_S (240), OUT_DIR,
#      WIDTH (720), HEIGHT (1440), SCALE (2), MAX_FPS (60).
#      WIDTH=540 HEIGHT=1080 SCALE=1.5 exercises performance mode.
set -eu
BASE="${1:-$HOME/workspace/arch-aarch64}"
ROOT="$BASE/rootfs"
REPO="$(cd "$(dirname "$0")/.." && pwd)"
HOST_BIN="${HOST_BIN:-$REPO/build/host/tryparch-wayland-host}"
FRAMES_WANTED="${FRAMES_WANTED:-30}"
TIMEOUT_S="${TIMEOUT_S:-240}"
OUT_DIR="${OUT_DIR:-$REPO/phosh-test-out}"
WIDTH="${WIDTH:-720}"
HEIGHT="${HEIGHT:-1440}"
SCALE="${SCALE:-2}"
MAX_FPS="${MAX_FPS:-60}"
RUNTIME_HOST="$BASE/runtime"

[ -x "$HOST_BIN" ] || { echo "host binary not found: $HOST_BIN" >&2; exit 1; }
[ -x "$ROOT/usr/bin/phoc" ] || { echo "phoc not in rootfs; run setup first" >&2; exit 1; }

mkdir -p "$OUT_DIR/frames" "$RUNTIME_HOST"
chmod 700 "$RUNTIME_HOST"
rm -f "$RUNTIME_HOST/wayland-host"

# --- mounts + binfmt (this invocation only) ---
if [ "$(uname -m)" != "aarch64" ] && [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ]; then
    mountpoint -q /proc/sys/fs/binfmt_misc ||
        mount -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc
    [ -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ] || printf ':qemu-aarch64:M::\\x7fELF\\x02\\x01\\x01\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x02\\x00\\xb7\\x00:\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\x00\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfe\\xff\\xff\\xff:%s:F\n' \
        "$BASE/qemu-aarch64-static" > /proc/sys/fs/binfmt_misc/register
fi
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
fi
mountpoint -q "$ROOT/run" || mount -t tmpfs tmpfs "$ROOT/run"
mkdir -p "$ROOT/run/user/0"
chmod 700 "$ROOT/run/user/0"
mount --bind "$RUNTIME_HOST" "$ROOT/run/user/0"

cleanup() {
    # The guest runs in its own session (below), so signal the whole
    # process group: killing only the chroot/session-init PID leaves
    # qemu-user phoc/Phosh children behind, still holding RAM.
    if [ -n "${PHOC_PID:-}" ]; then
        kill -TERM -- "-$PHOC_PID" 2>/dev/null || kill "$PHOC_PID" 2>/dev/null || true
        sleep 1
        kill -KILL -- "-$PHOC_PID" 2>/dev/null || true
    fi
    if [ -n "${HOST_PID:-}" ]; then
        kill "$HOST_PID" 2>/dev/null || true
    fi
    umount "$ROOT/run/user/0" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

"$HOST_BIN" --runtime-dir "$RUNTIME_HOST" --socket wayland-host \
    --width "$WIDTH" --height "$HEIGHT" --scale "$SCALE" \
    --max-fps "$MAX_FPS" \
    --frames-dir "$OUT_DIR/frames" --ppm-every 10 \
    --exit-after-frames "$FRAMES_WANTED" --tap-after-frames 10 \
    --duration-ms $((TIMEOUT_S * 1000)) \
    > "$OUT_DIR/wayland-host.log" 2>&1 &
HOST_PID=$!

i=0
while [ ! -S "$RUNTIME_HOST/wayland-host" ]; do
    i=$((i + 1))
    [ "$i" -gt 100 ] && { echo "FAIL: host socket never appeared" >&2; exit 1; }
    sleep 0.1
done

# Install the session init into the rootfs and run the real session
# path (env, phoc.ini geometry, dbus, pipewire, phoc -E phosh).
install -m 0755 "$REPO/pootstrap-profile/parch-session-init" \
    "$ROOT/usr/local/bin/parch-session-init"
echo "starting aarch64 phoc+Phosh via parch-session-init in $ROOT"
setsid chroot "$ROOT" /usr/bin/env HOME=/root XDG_RUNTIME_DIR=/run/user/0 \
    WAYLAND_DISPLAY=wayland-host \
    TRYPARCH_WIDTH="$WIDTH" TRYPARCH_HEIGHT="$HEIGHT" \
    TRYPARCH_SCALE="$SCALE" \
    /usr/local/bin/parch-session-init > "$OUT_DIR/phoc.log" 2>&1 &
PHOC_PID=$!

set +e
wait "$HOST_PID"
HOST_STATUS=$?
set -e
cat "$OUT_DIR/wayland-host.log"
if [ "$HOST_STATUS" -ne 0 ]; then
    echo "FAIL: wayland host exited $HOST_STATUS" >&2
    tail -60 "$OUT_DIR/phoc.log" >&2 || true
    exit 1
fi

python3 - "$OUT_DIR/frames/latest.ppm" "$OUT_DIR/frames/stats.json" <<'PY'
import json, sys
stats = json.load(open(sys.argv[2]))
print("stats:", stats)
assert stats["frames"] >= 1, "no frames presented"
pixels = open(sys.argv[1], "rb").read().partition(b"255\n")[2]
colors = {pixels[i:i+3] for i in range(0, len(pixels) - 2, 303)}
nonblack = sum(1 for i in range(0, len(pixels) - 2, 303)
               if pixels[i] > 16 or pixels[i+1] > 16 or pixels[i+2] > 16)
print(f"frame bytes={len(pixels)} sampled_colors={len(colors)} "
      f"nonblack_sampled={nonblack}")
# Phosh lockscreen is mostly black (clock/text on dark background,
# especially with no wallpaper installed), so assert on real UI
# pixels existing, not on a colorful frame.
assert len(colors) > 4 and nonblack > 20, "frame looks blank"
print("PASS: aarch64 Phosh rendered through tryparch Wayland host")
PY
