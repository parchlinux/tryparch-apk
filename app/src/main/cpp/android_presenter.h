// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "parch/wayland_host.h"

struct ANativeWindow;

namespace parch::android {

// Presents wl_shm frames from the nested phoc compositor onto the
// Android SurfaceView's ANativeWindow (spec section 5, step 3).
//
// Quick-win presentation path (pre-GPU):
//   * on_frame() runs on the Wayland event-loop thread and only
//     converts the damaged region into a persistent RGBA/RGBX
//     backbuffer (memcpy for ABGR/XBGR, NEON R/B swap for ARGB/XRGB).
//   * A dedicated presenter thread owns ANativeWindow_lock/post, so
//     BufferQueue waits never block Wayland input or commits.
//   * Frames that arrive while a post is in flight coalesce: the
//     backbuffer always holds the newest frame, and the presenter
//     posts that instead of queueing stale frames.
// v0.2 replaces this with AHardwareBuffer / zwp_linux_dmabuf_v1
// zero-copy presentation (spec section 6.2).
class AndroidPresenter {
 public:
  AndroidPresenter();
  ~AndroidPresenter();
  AndroidPresenter(const AndroidPresenter&) = delete;
  AndroidPresenter& operator=(const AndroidPresenter&) = delete;

  // Takes its own reference on `window` (may be nullptr to detach).
  void set_window(ANativeWindow* window);
  void clear();

  // WaylandHost frame callback. `frame.pixels` is only valid for the
  // duration of this call.
  void on_frame(const host::Frame& frame);

  // Frames actually posted to the ANativeWindow (cumulative). The
  // boot overlay uses this to detect the first presented frame.
  uint64_t frames_posted() const { return frames_posted_atomic_.load(); }

 private:
  void present_loop();
  void maybe_log_stats_locked();

  std::mutex mutex_;
  std::condition_variable cv_;
  ANativeWindow* window_ = nullptr;
  std::vector<uint8_t> backbuffer_;
  int width_ = 0;
  int height_ = 0;
  uint32_t format_ = 0;
  bool dirty_ = false;       // backbuffer newer than last post
  bool stopping_ = false;
  uint64_t sequence_ = 0;    // newest frame in the backbuffer
  int geometry_width_ = 0;   // last ANativeWindow_setBuffersGeometry
  int geometry_height_ = 0;
  int geometry_format_ = 0;
  bool logged_unsupported_format_ = false;

  // Perf counters, logged every 300 posts.
  uint64_t frames_received_ = 0;
  uint64_t frames_posted_ = 0;
  std::atomic<uint64_t> frames_posted_atomic_{0};
  uint64_t frames_coalesced_ = 0;
  uint64_t convert_ns_total_ = 0;
  uint64_t post_ns_total_ = 0;
  uint64_t damage_pixels_total_ = 0;
  uint64_t last_log_posted_ = 0;

  std::thread thread_;
};

}  // namespace parch::android
