<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# tryparch architecture notes

Implementation notes against the v1.0 technical specification, for
the parts where the code had to make a concrete decision.

## parch-shim: seccomp supervisor + exec preload

- The seccomp-BPF filter returns `SECCOMP_RET_ALLOW` for everything
  except path-bearing, exec, AF_UNIX socket, and identity syscalls,
  which return `SECCOMP_RET_USER_NOTIF` to a single-threaded
  supervisor. File opens are performed supervisor-side on the resolved
  host path and injected with `SECCOMP_IOCTL_NOTIF_ADDFD`; stat-family
  results are written back into guest memory. A path syscall is never
  continued with an untranslated guest path.
- The only trapped `ioctl` requests are `TCGETS2`/`TCSETS2`/`TCSETSW2`/
  `TCSETSF2`. glibc 2.42+ needs them for `isatty()` and
  `tcsetattr()`, but Android's SELinux policy denies them on
  `/dev/pts`, so the supervisor falls back to the older `TCGETS`
  family.
- Legacy non-`*at` syscalls (`open`, `readlink`, `mkdir`, …) are also
  trapped where the architecture has them (x86_64 host tests; aarch64
  does not define them). This was not theoretical: x86_64 glibc
  `readlink()` and coreutils `mkdir` bypassed the `*at` trap list.
- `execve` cannot be rewritten by the supervisor alone: seccomp
  notify cannot change syscall arguments, and the transformed
  loader argv is longer than the guest's. So an `LD_PRELOAD`
  interposer (`shim/preload/parch_exec_preload.c`, built against
  **guest glibc** and shipped in the rootfs at
  `/usr/lib/parch/libparch_exec_preload.so`) transforms
  `execve`/`execv*`/`execl*`/`posix_spawn*`/`chdir` in-process —
  ELF `PT_INTERP` becomes an explicit rootfs `ld-linux` invocation,
  shebangs are recursed — and marks the result with
  `PARCH_EXEC_BYPASS=1`, which is the only exec the supervisor
  continues. Direct-syscall exec and static binaries therefore fail
  with `EACCES` in v0.1; the marker is a routing hint, not a security
  boundary against the guest itself.
- Guest cwd is tracked per-tid by the supervisor (inherited across
  fork) so `chdir` to guest-only paths works; the preload also
  transforms `chdir` to the host path when it can.
- `/proc`, `/sys`, `/dev` pass through to the host (with
  `/proc/self` rewritten to the guest tid for supervisor-side
  operations); `/dev/shm` is rootfs-backed (`<rootfs>/run/shm`)
  because Android gives apps no writable `/dev/shm`.
- Guest `$XDG_RUNTIME_DIR` (default `/run/user/1000`) maps onto a
  host runtime directory (`--runtime-dir`, Android `files/run`) for
  **all** path syscalls, so the Wayland host socket, D-Bus and
  PipeWire sockets, and runtime files live in one coherent directory
  that both host and guest can see. Other `/run/...` paths stay in
  the rootfs. The same override mechanism maps guest
  `/home/parch/Shared` onto the host shared-folder mirror
  (`--shared-dir`, Android `files/shared`).
- `openat2` returns `ENOSYS` so glibc falls back to `openat`.
  `getsockname`/`getpeername` report host socket paths (not trapped).

## Wayland host

- Single-output, single-toplevel Wayland server: `wl_compositor`,
  `wl_subcompositor`, `wl_shm` (XBGR/ABGR/XRGB/ARGB8888, in that
  order: ABGR/XBGR already match the Android RGBA/RGBX byte order,
  so the presenter memcpys; ARGB/XRGB get a NEON R/B swap),
  `zwp_linux_dmabuf_v1` (linear modifiers, mmap presentation),
  `wl_output`, `wl_seat` (touch/keyboard/pointer+axis, xkb keymap,
  modifier tracking), `xdg_wm_base`, and text clipboard via
  `wl_data_device_manager` (drag-and-drop not implemented). Pool
  mappings are reference-counted because clients may destroy the
  pool object before committing buffers created from it.
- The same `host/src/wayland_host.cpp` runs in the APK (JNI +
  `ANativeWindow` presenter) and as `tryparch-wayland-host` on plain
  Linux (PPM presenter), which is how it is tested against real
  phoc/Phosh on Arch Linux aarch64.
- Input coordinates are render pixels at the API boundary and are
  converted to logical (divided by output scale) for `wl_touch` /
  `wl_pointer`; keys are evdev codes, sent as `evdev - 8` per the
  `wl_keyboard` convention.  The JNI layer maps panel-pixel touch
  into render pixels when performance mode renders below panel size.
- Damage: `wl_surface.damage`/`damage_buffer` rects are unioned per
  commit and passed to the presenter in `Frame::damage` (empty =
  full repaint: first frame, resize/format change, or no damage
  sent).  Presenters keep a persistent RGBA/RGBX backbuffer and
  convert only the damaged region (`host/src/frame_convert.cpp`).
- Frame pacing: with `Config::max_fps > 0`, frame callbacks are
  released at most once per frame interval instead of immediately
  on commit, so phoc cannot render faster than the display shows.
  `notify_vsync()` (Android Choreographer) phase-aligns the pacing;
  a timer covers embedders without vsync.  The Android presenter
  posts from a dedicated thread and coalesces frames that arrive
  while a post is in flight (latest frame wins).
- Performance mode (Android, default on): render at 75% of panel
  resolution with scale reduced by the same factor (fractional
  scale, e.g. 2 -> 1.5, so logical size is unchanged), cap pacing
  at 60 fps, and let SurfaceFlinger upscale.  `TRYPARCH_SCALE` in
  the guest environment carries the fractional value into phoc.ini.

## Android host

- `targetSdk 28`, sideloaded: the only way to keep `execve` of
  unpacked rootfs binaries in app-private storage on modern Android
  without a userspace ELF loader for every binary.
- Rootfs at `files/r` (short path: AF_UNIX `sun_path` is 108 bytes),
  runtime sockets at `files/run`, shim + preload names in
  `nativeLibraryDir` via legacy packaging. The preload that matters
  is the guest-glibc copy inside the rootfs, not the NDK-built one.
- First run: device probe → phantom-process guidance → resumable
  rootfs download + SHA-256 + traversal-safe tar extraction →
  foreground service → `parch-shim -- /usr/local/bin/parch-session-init`.

## Session

- No systemd: `parch-session-init` sets the environment, starts a
  private D-Bus session and PipeWire (when present), and execs
  `phoc -E phosh` with `WLR_BACKENDS=wayland`. Venus/Zink is selected
  iff `venus.sock` exists; otherwise Pixman software rendering.

## GPU, audio, shared folder, clipboard (v0.2/v0.3)

- GPU: the APK optionally packages `libvirgl_test_server.so` +
  `libvirgl_render_server.so` (virglrenderer built with
  `-Dvenus=true -Dvulkan-dload=true`, see
  `scripts/build-virglrenderer-android.sh`).  JNI launches it with
  `--venus --socket-path files/run/venus.sock` before the session;
  guest Mesa Zink/Venus connects over the vtest socket
  (`VN_DEBUG=vtest`).  The host advertises `zwp_linux_dmabuf_v1`
  (linear modifiers, mmap presentation); AHardwareBuffer import is
  the remaining zero-copy step.  Without the binaries the session
  falls back to Pixman.
- Audio: a virtual PipeWire sink `tryparch` in the guest;
  `parch-audio-forwarder` captures its monitor as 48 kHz stereo
  s16le PCM to `audio.sock`; native `audio_link.cpp` feeds a
  low-latency AAudio stream, with Android audio-focus pause/resume.
- Shared folder: the user picks a folder via SAF; the service
  mirrors it into `files/shared` every minute (last-write-wins),
  and parch-shim maps that directory to `/home/parch/Shared` with
  the same override mechanism as the runtime dir
  (`--shared-dir`).
- Clipboard: text selections sync both ways between
  `wl_data_device` and the Android clipboard (1 MiB cap).
  Drag-and-drop is not implemented.
- External input: USB/Bluetooth mouse and stylus hover arrive as
  Android generic-motion events and are forwarded as `wl_pointer`
  motion/buttons/axis; keyboards use the existing evdev mapping.
