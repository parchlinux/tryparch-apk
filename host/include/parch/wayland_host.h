// SPDX-License-Identifier: GPL-3.0-or-later
// tryparch native Wayland host.
//
// A minimal single-output Wayland server embedded in the Android host
// process (and, for testing, in a plain Linux binary). phoc runs
// unmodified as its client with WLR_BACKENDS=wayland and composites
// Phosh into one wl_shm buffer, which the presenter callback receives.
// No X11, no VNC, no framebuffer copies over sockets: buffers arrive
// as memfd-backed wl_shm pools over SCM_RIGHTS.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "parch/frame_convert.h"

namespace parch::host {

// One committed frame from the nested compositor (phoc).
// `pixels` points into the client's wl_shm pool and is only valid for
// the duration of the on_frame callback; copy what you need.
struct Frame {
    const uint8_t* pixels = nullptr;
    int width = 0;    // pixels
    int height = 0;   // pixels
    int stride = 0;   // bytes per row
    // enum wl_shm_format: ARGB8888, XRGB8888, ABGR8888 or XBGR8888.
    // ABGR/XBGR match the Android RGBA/RGBX byte order exactly.
    uint32_t format = 0;
    uint64_t sequence = 0;
    // Union of the client's wl_surface.damage/damage_buffer rects for
    // this commit, in buffer pixels.  Empty means the whole frame is
    // new (no damage was sent, or the buffer size/format changed), so
    // presenters must repaint everything.  A presenter with a
    // persistent backbuffer only needs to copy this region.
    Rect damage;
};

struct Config {
    int width = 1080;   // render pixels (may be below panel size in
                        // performance mode; the presenter upscales)
    int height = 2400;  // render pixels
    // Output scale.  Fractional values are allowed so performance
    // mode can render at 0.75x while keeping the same logical size
    // (e.g. panel scale 2 -> render scale 1.5).  wl_output only
    // carries an integer scale, so the nearest integer is advertised
    // there.  The toplevel configure size does not depend on it.
    double scale = 2.0;
    // Frame-callback pacing cap.  0 = fire callbacks immediately on
    // commit (tests).  Otherwise callbacks are released at most this
    // many times per second, so phoc cannot render faster than the
    // display can show.  notify_vsync() phase-aligns the pacing to
    // the real display refresh when the embedder provides it.
    int max_fps = 0;
    // Directory the socket is created in (XDG_RUNTIME_DIR equivalent).
    // Empty means: use $XDG_RUNTIME_DIR, else /tmp.
    std::string runtime_dir;
    std::string socket_name = "wayland-host";
    // Called on the host event-loop thread for every committed frame.
    std::function<void(const Frame&)> on_frame;
    // Called (event-loop thread) when a client binds / the toplevel
    // title changes; purely informational, may be empty.
    std::function<void(const std::string& title, const std::string& app_id)> on_toplevel;
    // Called (event-loop thread) when the guest sets a text
    // selection; embedder mirrors it to the host clipboard.
    std::function<void(const std::string& text)> on_clipboard_text;
};

// Counters for performance work: how much phoc commits, how much of
// each frame actually changed, and how often pacing held a callback.
struct Stats {
    uint64_t frames_committed = 0;
    uint64_t damage_pixels = 0;   // sum of presented damage areas
    uint64_t full_frames = 0;     // commits with empty/full damage
    uint64_t callbacks_delayed = 0;
    uint64_t clipboard_updates = 0;
    Rect last_damage;
    uint32_t last_format = 0;
};

class WaylandHost {
public:
    explicit WaylandHost(Config config);
    ~WaylandHost();

    WaylandHost(const WaylandHost&) = delete;
    WaylandHost& operator=(const WaylandHost&) = delete;

    // Create the listening socket and start the event-loop thread.
    // Returns false if the socket could not be created.
    bool start();
    void stop();
    bool running() const;

    // Full socket path clients should connect to (WAYLAND_DISPLAY may
    // be this absolute path, or socket_name with XDG_RUNTIME_DIR set).
    std::string socket_path() const;

    // Resize / rescale the single output. Sends wl_output mode+scale
    // and a fresh xdg_toplevel configure so Phosh reflows.
    // max_fps < 0 leaves the pacing cap unchanged.
    void set_surface_size(int width, int height, double scale, int max_fps = -1);

    // Display vsync notification (embedder's Choreographer).  Safe to
    // call from any thread.  frame_time_ns is a CLOCK_MONOTONIC
    // timestamp of the vsync that just happened.  Pending frame
    // callbacks are released and the pacing deadline realigns to the
    // display refresh phase.
    void notify_vsync(uint64_t frame_time_ns);

    // Host clipboard text -> guest selection.  Safe from any thread.
    void set_clipboard_text(const std::string& text);

    // Input injection. Safe to call from any thread; events are queued
    // onto the event loop. Coordinates are render pixels (the same
    // space as Config width/height; map panel pixels first when
    // performance mode renders below panel resolution).
    // action: 0=down, 1=motion, 2=up, 3=cancel
    void dispatch_touch(int action, int pointer_id, float x, float y, uint32_t time_ms);
    // linux_keycode is an evdev KEY_* code.
    void dispatch_key(int linux_keycode, bool pressed, uint32_t time_ms);
    // button is an evdev BTN_* code, or 0 for motion only.
    void dispatch_pointer(float x, float y, int button, bool pressed, uint32_t time_ms);
    // Scroll axis values in surface units (positive = down/right).
    void dispatch_pointer_axis(double horizontal, double vertical, uint32_t time_ms);

    uint64_t frames_presented() const;
    Stats stats() const;
    bool client_connected() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace parch::host
