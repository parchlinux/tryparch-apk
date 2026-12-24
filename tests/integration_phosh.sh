#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Integration test: real phoc + Phosh, nested (WLR_BACKENDS=wayland)
# inside the tryparch Wayland host, on plain Arch Linux.
#
# Intended environment: Arch Linux aarch64 rootfs (native on Android /
# aarch64 hardware, qemu-user chroot on an x86_64 dev host), with
# phosh, phoc, dbus and mesa installed. The Wayland host binary may be
# a different architecture than phoc (on Android it is native code in
# the APK while the guest is aarch64) as long as both can reach the
# same $XDG_RUNTIME_DIR socket.
#
# Env overrides:
#   WAYLAND_HOST_BIN  path to tryparch-wayland-host (default: from PATH)
#   PHOC_BIN          path to phoc                 (default: phoc)
#   SESSION_CMD       command phoc execs           (default: phosh)
#   FRAMES_WANTED     frames before success        (default: 30)
#   TIMEOUT_S         overall timeout             (default: 180)
#   OUT_DIR           logs + frames output        (default: ./phosh-test-out)
set -eu

WAYLAND_HOST_BIN=${WAYLAND_HOST_BIN:-tryparch-wayland-host}
PHOC_BIN=${PHOC_BIN:-phoc}
SESSION_CMD=${SESSION_CMD:-$(command -v phosh 2>/dev/null || echo /usr/lib/phosh/phosh)}
FRAMES_WANTED=${FRAMES_WANTED:-30}
TIMEOUT_S=${TIMEOUT_S:-180}
OUT_DIR=${OUT_DIR:-./phosh-test-out}

mkdir -p "$OUT_DIR/frames"
OUT_DIR=$(cd "$OUT_DIR" && pwd)

RUNTIME_DIR=$(mktemp -d)
chmod 700 "$RUNTIME_DIR"
export XDG_RUNTIME_DIR="$RUNTIME_DIR"
export HOME="${HOME:-/root}"
export XDG_CURRENT_DESKTOP="Phosh:GNOME"
export XDG_SESSION_TYPE=wayland
export GDK_BACKEND=wayland
export QT_QPA_PLATFORM=wayland
export MOZ_ENABLE_WAYLAND=1
export WAYLAND_DISPLAY=wayland-host
export WLR_BACKENDS=wayland
export WLR_RENDERER=pixman
export WLR_NO_HARDWARE_CURSORS=1
export LIBGL_ALWAYS_SOFTWARE=1

cleanup() {
    kill "$PHOC_PID" 2>/dev/null || true
    kill "$HOST_PID" 2>/dev/null || true
    kill "$DBUS_PID" 2>/dev/null || true
    rm -rf "$RUNTIME_DIR"
}
trap cleanup EXIT INT TERM

# Private session bus (no systemd/logind in the test rootfs).
if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ]; then
    dbus-daemon --session --fork --print-address=1 --print-pid=1 \
        > "$OUT_DIR/dbus.txt"
    DBUS_SESSION_BUS_ADDRESS=$(sed -n 1p "$OUT_DIR/dbus.txt")
    DBUS_PID=$(sed -n 2p "$OUT_DIR/dbus.txt")
    export DBUS_SESSION_BUS_ADDRESS
else
    DBUS_PID=""
fi

"$WAYLAND_HOST_BIN" --runtime-dir "$RUNTIME_DIR" --socket wayland-host \
    --width 720 --height 1440 --scale 2 \
    --frames-dir "$OUT_DIR/frames" \
    --exit-after-frames "$FRAMES_WANTED" \
    --tap-after-frames 10 \
    --duration-ms $((TIMEOUT_S * 1000)) \
    > "$OUT_DIR/wayland-host.log" 2>&1 &
HOST_PID=$!

i=0
while [ ! -S "$RUNTIME_DIR/wayland-host" ]; do
    i=$((i + 1))
    if [ "$i" -gt 100 ]; then
        echo "FAIL: wayland-host socket never appeared" >&2
        cat "$OUT_DIR/wayland-host.log" >&2 || true
        exit 1
    fi
    sleep 0.1
done

echo "starting: $PHOC_BIN -E $SESSION_CMD (nested in tryparch host)"
"$PHOC_BIN" -E "$SESSION_CMD" > "$OUT_DIR/phoc.log" 2>&1 &
PHOC_PID=$!

set +e
wait "$HOST_PID"
HOST_STATUS=$?
set -e
cat "$OUT_DIR/wayland-host.log"

if [ "$HOST_STATUS" -ne 0 ]; then
    echo "FAIL: wayland host exited $HOST_STATUS (see $OUT_DIR/phoc.log)" >&2
    tail -50 "$OUT_DIR/phoc.log" >&2 || true
    exit 1
fi

# Assert on real pixels: latest frame must exist and not be blank.
python3 - "$OUT_DIR/frames/latest.ppm" "$OUT_DIR/frames/stats.json" <<'PY'
import json, sys
ppm, stats = sys.argv[1], sys.argv[2]
with open(stats) as f:
    s = json.load(f)
print("stats:", s)
assert s["frames"] >= 1, "no frames presented"
with open(ppm, "rb") as f:
    data = f.read()
header, _, pixels = data.partition(b"255\n")
assert pixels, "empty frame"
colors = {pixels[i:i+3] for i in range(0, len(pixels) - 2, 303)}
nonblack = sum(1 for i in range(0, len(pixels) - 2, 303)
               if pixels[i] > 16 or pixels[i+1] > 16 or pixels[i+2] > 16)
print(f"frame bytes={len(pixels)} sampled_colors={len(colors)} "
      f"nonblack_sampled={nonblack}")
assert len(colors) > 4 and nonblack > 20, "frame looks blank"
print("PASS: Phosh rendered non-blank frames through tryparch Wayland host")
PY
