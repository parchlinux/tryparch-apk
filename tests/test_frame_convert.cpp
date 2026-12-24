// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for parch::host frame conversion: format byte orders,
// damage-region clipping, stride handling and odd widths (the NEON
// tail path on ARM).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "parch/frame_convert.h"

namespace {
int failures = 0;
int checks = 0;

void check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

using parch::host::Rect;
using namespace parch::host;

// One pixel with distinct channel values, encoded per format.
// Logical color: R=0x11 G=0x22 B=0x33 A=0x44.
void encode_pixel(uint32_t format, uint8_t* p) {
    switch (format) {
        case kFormatArgb8888:
        case kFormatXrgb8888:  // bytes B,G,R,A/X
            p[0] = 0x33; p[1] = 0x22; p[2] = 0x11; p[3] = 0x44;
            break;
        default:  // ABGR/XBGR: bytes R,G,B,A/X
            p[0] = 0x11; p[1] = 0x22; p[2] = 0x33; p[3] = 0x44;
            break;
    }
}

bool is_rgba(const uint8_t* p) {
    return p[0] == 0x11 && p[1] == 0x22 && p[2] == 0x33 && p[3] == 0x44;
}

void test_full_frame(uint32_t format, const char* name) {
    const int w = 37, h = 5;  // odd width: NEON body + scalar tail
    const int src_stride = w * 4 + 16;
    const int dst_stride = w * 4 + 8;
    std::vector<uint8_t> src(src_stride * h, 0xee);
    std::vector<uint8_t> dst(dst_stride * h, 0xdd);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            encode_pixel(format, &src[y * src_stride + x * 4]);
    check(convert_frame_region(src.data(), src_stride, format, dst.data(),
                               dst_stride, w, h, Rect{}),
          name);
    bool ok = true;
    for (int y = 0; y < h && ok; ++y)
        for (int x = 0; x < w && ok; ++x)
            ok = is_rgba(&dst[y * dst_stride + x * 4]);
    check(ok, name);
    // Stride padding untouched.
    check(dst[w * 4] == 0xdd, "dst padding untouched");
}

void test_damage_region() {
    const int w = 64, h = 32;
    const int stride = w * 4;
    std::vector<uint8_t> src(stride * h, 0);
    std::vector<uint8_t> dst(stride * h, 0xaa);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            encode_pixel(kFormatArgb8888, &src[y * stride + x * 4]);

    // Only the damaged rect changes in the persistent backbuffer.
    check(convert_frame_region(src.data(), stride, kFormatArgb8888,
                               dst.data(), stride, w, h, Rect{10, 5, 20, 7}),
          "damage convert");
    check(is_rgba(&dst[5 * stride + 10 * 4]), "damage origin converted");
    check(is_rgba(&dst[11 * stride + 29 * 4]), "damage corner converted");
    check(dst[5 * stride + 9 * 4] == 0xaa, "left of damage untouched");
    check(dst[5 * stride + 30 * 4] == 0xaa, "right of damage untouched");
    check(dst[4 * stride + 10 * 4] == 0xaa, "above damage untouched");
    check(dst[12 * stride + 10 * 4] == 0xaa, "below damage untouched");

    // Damage extending past the edges is clipped, not fatal.
    check(convert_frame_region(src.data(), stride, kFormatAbgr8888,
                               dst.data(), stride, w, h,
                               Rect{-100, -100, 1000, 1000}),
          "oversized damage clipped");
    // Fully off-screen damage is a no-op success.
    check(convert_frame_region(src.data(), stride, kFormatAbgr8888,
                               dst.data(), stride, w, h, Rect{1000, 0, 10, 10}),
          "off-screen damage no-op");
}

void test_rect_helpers() {
    check(union_rect(Rect{}, Rect{1, 2, 3, 4}).width == 3, "union with empty");
    const Rect u = union_rect(Rect{10, 20, 5, 5}, Rect{0, 30, 4, 4});
    check(u.x == 0 && u.y == 20 && u.width == 15 && u.height == 14,
          "union bounding box");
    const Rect c = clip_rect(Rect{-5, -5, 20, 20}, 10, 10);
    check(c.x == 0 && c.y == 0 && c.width == 10 && c.height == 10,
          "clip to buffer");
    check(clip_rect(Rect{50, 50, 5, 5}, 10, 10).empty(), "clip off-screen");
}

void test_rejects() {
    uint8_t buf[64] = {};
    check(!convert_frame_region(buf, 16, 0xdeadbeef, buf, 16, 4, 4, Rect{}),
          "unsupported format rejected");
    check(!convert_frame_region(nullptr, 16, kFormatArgb8888, buf, 16, 4, 4,
                                Rect{}),
          "null src rejected");
    check(!convert_frame_region(buf, 8, kFormatArgb8888, buf, 16, 4, 4,
                                Rect{}),
          "short stride rejected");
    check(is_supported_format(kFormatXbgr8888) &&
              format_has_no_alpha(kFormatXbgr8888) &&
              !format_has_no_alpha(kFormatAbgr8888),
          "format predicates");
}

}  // namespace

int main() {
    test_full_frame(kFormatArgb8888, "ARGB8888 full frame");
    test_full_frame(kFormatXrgb8888, "XRGB8888 full frame");
    test_full_frame(kFormatAbgr8888, "ABGR8888 full frame");
    test_full_frame(kFormatXbgr8888, "XBGR8888 full frame");
    test_damage_region();
    test_rect_helpers();
    test_rejects();
    std::printf("test_frame_convert: %d checks, %d failures\n", checks,
                failures);
    return failures == 0 ? 0 : 1;
}
