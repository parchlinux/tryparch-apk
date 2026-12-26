#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Host smoke test without phoc: gradient client -> tryparch host.
# Usage: integration_wayland_host.sh [HOST_BIN] [CLIENT_BIN]
set -eu
HOST_BIN=${1:-tryparch-wayland-host}
CLIENT_BIN=${2:-wayland_smoke_client}
# Cross-testing aarch64 binaries on an x86_64 host:
#   TRYPARCH_QEMU=qemu-aarch64-static TRYPARCH_SYSROOT=<arch rootfs>
run_bin() {
    if [ -n "${TRYPARCH_QEMU:-}" ]; then
        "$TRYPARCH_QEMU" -L "${TRYPARCH_SYSROOT:?set TRYPARCH_SYSROOT with TRYPARCH_QEMU}" "$@"
    else
        "$@"
    fi
}
RUNTIME_DIR=$(mktemp -d)
FRAMES_DIR=$(mktemp -d)
chmod 700 "$RUNTIME_DIR"
cleanup() { kill "$HOST_PID" 2>/dev/null || true; rm -rf "$RUNTIME_DIR" "$FRAMES_DIR"; }
trap cleanup EXIT INT TERM
run_bin "$HOST_BIN" --runtime-dir "$RUNTIME_DIR" --socket wayland-host \
    --width 720 --height 1440 --scale 2 --max-fps 60 --frames-dir "$FRAMES_DIR" \
    --exit-after-frames 30 --duration-ms 30000 &
HOST_PID=$!
i=0
while [ ! -S "$RUNTIME_DIR/wayland-host" ]; do
    i=$((i + 1)); [ "$i" -gt 100 ] && { echo "FAIL: no socket" >&2; exit 1; }
    sleep 0.1
done
XDG_RUNTIME_DIR="$RUNTIME_DIR" WAYLAND_DISPLAY=wayland-host run_bin "$CLIENT_BIN" 30
wait "$HOST_PID"
python3 - "$FRAMES_DIR/latest.ppm" "$FRAMES_DIR/stats.json" <<'PY'
import json, sys
stats = json.load(open(sys.argv[2]))
print("stats:", stats)
assert stats["frames"] >= 30, stats
# The client draws at the configured size with buffer scale 1, like
# wlroots' Wayland backend, so that must be the full render size.
assert (stats["last_width"], stats["last_height"]) == (720, 1440), stats
# Smoke client uses ABGR8888 and two partial damage rects whose
# union is 240x330; the host must report both.
assert stats["last_format"] == 0x34324241, stats
assert stats["last_damage_width"] == 240, stats
assert stats["last_damage_height"] == 330, stats
assert stats["damage_pixels"] > 0, stats
assert stats["clipboard_updates"] >= 1, stats
data = open(sys.argv[1], "rb").read()
pixels = data.partition(b"255\n")[2]
colors = {pixels[i:i+3] for i in range(0, min(len(pixels), 300000), 997)}
print(f"sampled_colors={len(colors)}")
assert len(colors) > 20, "gradient frame looks blank"
print("PASS: wayland host smoke")
PY
