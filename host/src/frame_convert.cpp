// SPDX-License-Identifier: GPL-3.0-or-later
#include "parch/frame_convert.h"

#include <algorithm>
#include <cstring>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define TRYPARCH_HAVE_NEON 1
#else
#define TRYPARCH_HAVE_NEON 0
#endif

namespace parch::host {

bool is_supported_format(uint32_t format) {
    return format == kFormatArgb8888 || format == kFormatXrgb8888 ||
           format == kFormatAbgr8888 || format == kFormatXbgr8888;
}

bool format_has_no_alpha(uint32_t format) {
    return format == kFormatXrgb8888 || format == kFormatXbgr8888;
}

Rect clip_rect(Rect rect, int width, int height) {
    if (rect.empty() || width <= 0 || height <= 0) return Rect{};
    const int x0 = std::clamp(rect.x, 0, width);
    const int y0 = std::clamp(rect.y, 0, height);
    const int x1 = std::clamp(rect.x + rect.width, 0, width);
    const int y1 = std::clamp(rect.y + rect.height, 0, height);
    if (x1 <= x0 || y1 <= y0) return Rect{};
    return Rect{x0, y0, x1 - x0, y1 - y0};
}

Rect union_rect(Rect a, Rect b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    const int x0 = std::min(a.x, b.x);
    const int y0 = std::min(a.y, b.y);
    const int x1 = std::max(a.x + a.width, b.x + b.width);
    const int y1 = std::max(a.y + a.height, b.y + b.height);
    return Rect{x0, y0, x1 - x0, y1 - y0};
}

namespace {

// ARGB/XRGB (bytes B,G,R,A/X) -> RGBA/RGBX (bytes R,G,B,A/X) for one
// row segment of `pixels` pixels.  Alpha/padding byte is copied as-is;
// X formats are presented through an RGBX window that ignores it.
void swap_rb_row(const uint8_t* __restrict src, uint8_t* __restrict dst,
                 int pixels) {
    int x = 0;
#if TRYPARCH_HAVE_NEON
    // Deinterleave 16 pixels into B/G/R/A planes, store back as
    // R/G/B/A.  This is the hot path for full-screen Phosh animation
    // when phoc picks ARGB/XRGB instead of ABGR/XBGR.
    for (; x + 16 <= pixels; x += 16) {
        const uint8x16x4_t bgra = vld4q_u8(src + x * 4);
        uint8x16x4_t rgba;
        rgba.val[0] = bgra.val[2];
        rgba.val[1] = bgra.val[1];
        rgba.val[2] = bgra.val[0];
        rgba.val[3] = bgra.val[3];
        vst4q_u8(dst + x * 4, rgba);
    }
#endif
    for (; x < pixels; ++x) {
        const uint8_t* s = src + x * 4;
        uint8_t* d = dst + x * 4;
        d[0] = s[2];
        d[1] = s[1];
        d[2] = s[0];
        d[3] = s[3];
    }
}

}  // namespace

bool convert_frame_region(const uint8_t* src, int src_stride, uint32_t format,
                          uint8_t* dst, int dst_stride, int width, int height,
                          Rect damage) {
    if (src == nullptr || dst == nullptr || width <= 0 || height <= 0 ||
        src_stride < width * 4 || dst_stride < width * 4 ||
        !is_supported_format(format)) {
        return false;
    }
    const Rect rect =
        damage.empty() ? Rect{0, 0, width, height} : clip_rect(damage, width, height);
    if (rect.empty()) return true;  // damage entirely off-screen: no-op

    const bool direct_copy =
        format == kFormatAbgr8888 || format == kFormatXbgr8888;
    const size_t row_bytes = static_cast<size_t>(rect.width) * 4;
    for (int y = rect.y; y < rect.y + rect.height; ++y) {
        const uint8_t* s =
            src + static_cast<size_t>(y) * src_stride + rect.x * 4;
        uint8_t* d =
            dst + static_cast<size_t>(y) * dst_stride + rect.x * 4;
        if (direct_copy) {
            std::memcpy(d, s, row_bytes);
        } else {
            swap_rb_row(s, d, rect.width);
        }
    }
    return true;
}

}  // namespace parch::host
