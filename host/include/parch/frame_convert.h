// SPDX-License-Identifier: GPL-3.0-or-later
// Fast wl_shm -> RGBA/RGBX frame conversion for the tryparch presenter.
//
// The Android ANativeWindow formats WINDOW_FORMAT_RGBA_8888 and
// WINDOW_FORMAT_RGBX_8888 store bytes R,G,B,A/X in memory.  Of the
// wl_shm formats the host advertises, ABGR8888/XBGR8888 already have
// exactly that byte order, so they are a plain memcpy.  ARGB8888 and
// XRGB8888 store B,G,R,A/X and need an R/B swap, done with NEON
// deinterleave/interleave on ARM and a vectorizer-friendly scalar loop
// elsewhere.  Only the damaged rectangle is touched; the destination is
// a persistent backbuffer that already holds the previous frame.
#pragma once

#include <cstdint>

namespace parch::host {

// Axis-aligned rectangle in buffer pixels.  width/height <= 0 = empty.
struct Rect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    bool empty() const { return width <= 0 || height <= 0; }
    int64_t area() const {
        return empty() ? 0 : static_cast<int64_t>(width) * height;
    }
};

// wl_shm format values (enum wl_shm_format).  Duplicated here so the
// presenter/conversion code does not need wayland-server headers.
inline constexpr uint32_t kFormatArgb8888 = 0;
inline constexpr uint32_t kFormatXrgb8888 = 1;
inline constexpr uint32_t kFormatXbgr8888 = 0x34324258u;  // 'XB24'
inline constexpr uint32_t kFormatAbgr8888 = 0x34324241u;  // 'AB24'

bool is_supported_format(uint32_t format);
// True for XRGB/XBGR: the fourth byte is padding, so the presenter can
// use an RGBX window format and never has to force alpha to 0xff.
bool format_has_no_alpha(uint32_t format);

// Clip `rect` to a width x height buffer.  Returns an empty rect when
// there is no overlap.
Rect clip_rect(Rect rect, int width, int height);
// Smallest rect containing both inputs; empty inputs are ignored.
Rect union_rect(Rect a, Rect b);

// Convert the damaged region of a wl_shm frame into a persistent
// RGBA/RGBX backbuffer.  `src_stride`/`dst_stride` are bytes per row.
// The damage rect is clipped to the frame; an empty damage rect means
// "everything changed" (first frame, resize, format change, or a
// client that sent no damage).  Returns false for unsupported formats
// or invalid geometry, leaving the destination untouched.
bool convert_frame_region(const uint8_t* src, int src_stride, uint32_t format,
                          uint8_t* dst, int dst_stride, int width, int height,
                          Rect damage);

}  // namespace parch::host
