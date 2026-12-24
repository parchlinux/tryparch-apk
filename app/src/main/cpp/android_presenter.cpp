// SPDX-License-Identifier: GPL-3.0-or-later
#include "android_presenter.h"

#include <android/log.h>
#include <android/native_window.h>

#include <algorithm>
#include <chrono>
#include <cstring>

#include "parch/frame_convert.h"

#define LOG_TAG "tryparch-presenter"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace parch::android {
namespace {

uint64_t now_ns() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

}  // namespace

AndroidPresenter::AndroidPresenter()
    : thread_(&AndroidPresenter::present_loop, this) {}

AndroidPresenter::~AndroidPresenter() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
  clear();
}

void AndroidPresenter::set_window(ANativeWindow* window) {
  ANativeWindow* old = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (window_ == window) return;
    if (window != nullptr) ANativeWindow_acquire(window);
    old = window_;
    window_ = window;
    geometry_width_ = 0;
    geometry_height_ = 0;
    geometry_format_ = 0;
    // Force a repaint of the newest frame onto the new surface.
    if (!backbuffer_.empty()) dirty_ = true;
  }
  cv_.notify_all();
  if (old != nullptr) ANativeWindow_release(old);
}

void AndroidPresenter::clear() { set_window(nullptr); }

void AndroidPresenter::on_frame(const host::Frame& frame) {
  if (frame.pixels == nullptr || frame.width <= 0 || frame.height <= 0) return;
  if (!host::is_supported_format(frame.format)) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!logged_unsupported_format_) {
      logged_unsupported_format_ = true;
      LOGW("unsupported wl_shm format %u", frame.format);
    }
    return;
  }

  const uint64_t started_ns = now_ns();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool geometry_changed = frame.width != width_ ||
                                  frame.height != height_ ||
                                  frame.format != format_;
    if (geometry_changed) {
      width_ = frame.width;
      height_ = frame.height;
      format_ = frame.format;
      backbuffer_.assign(static_cast<size_t>(width_) * height_ * 4, 0);
    }
    // Only the damaged region is converted; the backbuffer already
    // holds the rest of the previous frame.  Empty damage (first
    // frame / resize / no damage sent) repaints everything.
    host::convert_frame_region(
        frame.pixels, frame.stride, frame.format, backbuffer_.data(),
        width_ * 4, width_, height_,
        geometry_changed ? host::Rect{} : frame.damage);
    if (dirty_) frames_coalesced_++;
    dirty_ = true;
    sequence_ = frame.sequence;
    frames_received_++;
    damage_pixels_total_ += frame.damage.empty()
                                ? static_cast<uint64_t>(width_) * height_
                                : static_cast<uint64_t>(frame.damage.area());
    convert_ns_total_ += now_ns() - started_ns;
  }
  cv_.notify_one();
}

void AndroidPresenter::present_loop() {
  for (;;) {
    ANativeWindow* window = nullptr;
    int width = 0;
    int height = 0;
    int window_format = 0;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this] {
        return stopping_ || (dirty_ && window_ != nullptr);
      });
      if (stopping_) return;
      window = window_;
      ANativeWindow_acquire(window);
      width = width_;
      height = height_;
      window_format = host::format_has_no_alpha(format_)
                          ? WINDOW_FORMAT_RGBX_8888
                          : WINDOW_FORMAT_RGBA_8888;
      if (geometry_width_ != width || geometry_height_ != height ||
          geometry_format_ != window_format) {
        // Buffer size is the render size; SurfaceFlinger upscales to
        // the SurfaceView when performance mode renders below panel
        // resolution.
        ANativeWindow_setBuffersGeometry(window, width, height,
                                         window_format);
        geometry_width_ = width;
        geometry_height_ = height;
        geometry_format_ = window_format;
      }
    }

    const uint64_t post_started_ns = now_ns();
    ANativeWindow_Buffer buffer;
    if (ANativeWindow_lock(window, &buffer, nullptr) != 0) {
      ANativeWindow_release(window);
      // Surface is going away; wait briefly for set_window() to
      // detach/replace it instead of spinning on a dead window.
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait_for(lock, std::chrono::milliseconds(16),
                   [this] { return stopping_ || window_ == nullptr; });
      if (stopping_) return;
      continue;
    }

    {
      // Copy the newest backbuffer contents.  Frames that arrived
      // while ANativeWindow_lock waited are already in there, so
      // this posts the latest frame, never a stale queued one.
      std::lock_guard<std::mutex> lock(mutex_);
      const int copy_width = std::min(width_, buffer.width);
      const int copy_height = std::min(height_, buffer.height);
      const size_t row_bytes = static_cast<size_t>(copy_width) * 4;
      for (int y = 0; y < copy_height; ++y) {
        std::memcpy(static_cast<uint8_t*>(buffer.bits) +
                        static_cast<size_t>(y) * buffer.stride * 4,
                    backbuffer_.data() + static_cast<size_t>(y) * width_ * 4,
                    row_bytes);
      }
      dirty_ = false;
      frames_posted_++;
      frames_posted_atomic_.fetch_add(1);
      post_ns_total_ += now_ns() - post_started_ns;
      maybe_log_stats_locked();
    }
    ANativeWindow_unlockAndPost(window);
    ANativeWindow_release(window);
  }
}

void AndroidPresenter::maybe_log_stats_locked() {
  if (frames_posted_ - last_log_posted_ < 300 || frames_received_ == 0) {
    return;
  }
  last_log_posted_ = frames_posted_;
  const double convert_ms =
      static_cast<double>(convert_ns_total_) / frames_received_ / 1e6;
  const double post_ms =
      static_cast<double>(post_ns_total_) / frames_posted_ / 1e6;
  const double damage_pct =
      width_ > 0 && height_ > 0
          ? 100.0 * static_cast<double>(damage_pixels_total_) /
                frames_received_ / (static_cast<double>(width_) * height_)
          : 0.0;
  LOGI("frames received=%llu posted=%llu coalesced=%llu "
       "convert=%.2fms post=%.2fms avg_damage=%.1f%% size=%dx%d format=%u",
       static_cast<unsigned long long>(frames_received_),
       static_cast<unsigned long long>(frames_posted_),
       static_cast<unsigned long long>(frames_coalesced_), convert_ms,
       post_ms, damage_pct, width_, height_, format_);
}

}  // namespace parch::android
