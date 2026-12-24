// SPDX-License-Identifier: GPL-3.0-or-later
// Plain-Linux presenter for the tryparch Wayland host.
//
// Used to test the exact host code that runs inside the Android APK
// against a real phoc + Phosh session on Arch Linux (aarch64 rootfs):
//
//   tryparch-wayland-host --runtime-dir "$XDG_RUNTIME_DIR"
//       --width 720 --height 1440 --scale 2
//       --frames-dir ./frames --exit-after-frames 60
//   WAYLAND_DISPLAY=wayland-host WLR_BACKENDS=wayland phoc -E phosh
//
// Every committed frame overwrites <frames-dir>/latest.ppm and a
// stats.json is written on exit, so tests can assert on real pixels
// instead of trusting exit codes.
#include "parch/frame_convert.h"
#include "parch/wayland_host.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {
std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

// Write the persistent RGBA backbuffer (bytes R,G,B,A) as PPM.  The
// backbuffer is updated through the same damage-region conversion
// the Android presenter uses, so a broken damage path shows up here
// as stale pixels.
bool write_ppm(const std::string& path, const std::vector<uint8_t>& rgba,
               int width, int height) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    fprintf(f, "P6\n%d %d\n255\n", width, height);
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = rgba.data() + static_cast<size_t>(y) * width * 4;
        for (int x = 0; x < width; ++x) fwrite(row + x * 4, 1, 3, f);
    }
    fclose(f);
    return true;
}

struct Args {
    std::string runtime_dir;
    std::string socket_name = "wayland-host";
    std::string frames_dir;
    int width = 720;
    int height = 1440;
    double scale = 2.0;
    int max_fps = 0;
    uint64_t exit_after_frames = 0;
    int duration_ms = 0;
    int tap_after_frames = 0;
    int ppm_every = 1;
};

bool parse_args(int argc, char** argv, Args& a) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (arg == "--runtime-dir") { const char* v = next(); if (!v) return false; a.runtime_dir = v; }
        else if (arg == "--socket") { const char* v = next(); if (!v) return false; a.socket_name = v; }
        else if (arg == "--frames-dir") { const char* v = next(); if (!v) return false; a.frames_dir = v; }
        else if (arg == "--width") { const char* v = next(); if (!v) return false; a.width = atoi(v); }
        else if (arg == "--height") { const char* v = next(); if (!v) return false; a.height = atoi(v); }
        else if (arg == "--scale") { const char* v = next(); if (!v) return false; a.scale = strtod(v, nullptr); }
        else if (arg == "--max-fps") { const char* v = next(); if (!v) return false; a.max_fps = atoi(v); }
        else if (arg == "--exit-after-frames") { const char* v = next(); if (!v) return false; a.exit_after_frames = strtoull(v, nullptr, 10); }
        else if (arg == "--duration-ms") { const char* v = next(); if (!v) return false; a.duration_ms = atoi(v); }
        else if (arg == "--tap-after-frames") { const char* v = next(); if (!v) return false; a.tap_after_frames = atoi(v); }
        else if (arg == "--ppm-every") { const char* v = next(); if (!v) return false; a.ppm_every = atoi(v); }
        else if (arg == "--help" || arg == "-h") {
            printf("usage: tryparch-wayland-host [--runtime-dir DIR] [--socket NAME]\n"
                   "  [--width PX] [--height PX] [--scale N] [--max-fps N]\n"
                   "  [--frames-dir DIR]\n"
                   "  [--exit-after-frames N] [--duration-ms MS] [--tap-after-frames N]\n");
            exit(0);
        } else {
            fprintf(stderr, "unknown argument: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}
}  // namespace

int main(int argc, char** argv) {
    Args args;
    if (!parse_args(argc, argv, args)) return 2;

    std::atomic<uint64_t> frames{0};
    std::atomic<int> last_w{0}, last_h{0};
    std::vector<uint8_t> backbuffer;
    int backbuffer_w = 0, backbuffer_h = 0;
    uint32_t backbuffer_format = 0;
    std::string title, app_id;

    parch::host::Config config;
    config.width = args.width;
    config.height = args.height;
    config.scale = args.scale;
    config.max_fps = args.max_fps;
    config.runtime_dir = args.runtime_dir;
    config.socket_name = args.socket_name;
    config.on_frame = [&](const parch::host::Frame& frame) {
        frames = frame.sequence;
        last_w = frame.width;
        last_h = frame.height;
        const bool geometry_changed = frame.width != backbuffer_w ||
                                      frame.height != backbuffer_h ||
                                      frame.format != backbuffer_format;
        if (geometry_changed) {
            backbuffer_w = frame.width;
            backbuffer_h = frame.height;
            backbuffer_format = frame.format;
            backbuffer.assign(
                static_cast<size_t>(backbuffer_w) * backbuffer_h * 4, 0);
        }
        parch::host::convert_frame_region(
            frame.pixels, frame.stride, frame.format, backbuffer.data(),
            backbuffer_w * 4, backbuffer_w, backbuffer_h,
            geometry_changed ? parch::host::Rect{} : frame.damage);
        if (!args.frames_dir.empty() &&
            (args.ppm_every <= 1 || frame.sequence % args.ppm_every == 0 ||
             (args.exit_after_frames && frame.sequence >= args.exit_after_frames)))
            write_ppm(args.frames_dir + "/latest.ppm", backbuffer,
                      backbuffer_w, backbuffer_h);
    };
    config.on_clipboard_text = [](const std::string& text) {
        fprintf(stderr, "clipboard from guest: %s\n", text.c_str());
    };
    config.on_toplevel = [&](const std::string& t, const std::string& a) {
        title = t;
        app_id = a;
        fprintf(stderr, "toplevel title=%s app_id=%s\n", t.c_str(), a.c_str());
    };

    parch::host::WaylandHost host(config);
    if (!host.start()) {
        fprintf(stderr, "failed to create Wayland socket in %s\n",
                args.runtime_dir.c_str());
        return 1;
    }
    printf("WAYLAND_HOST_READY socket=%s\n", host.socket_path().c_str());
    fflush(stdout);

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    auto started = std::chrono::steady_clock::now();
    bool tapped = false;
    while (!g_stop) {
        if (args.exit_after_frames && frames >= args.exit_after_frames) break;
        if (args.duration_ms) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - started)
                               .count();
            if (elapsed >= args.duration_ms) break;
        }
        if (args.tap_after_frames && !tapped &&
            frames >= static_cast<uint64_t>(args.tap_after_frames)) {
            tapped = true;
            uint32_t t = static_cast<uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count());
            float cx = args.width / 2.0f, cy = args.height / 2.0f;
            host.dispatch_touch(0, 0, cx, cy, t);
            host.dispatch_touch(2, 0, cx, cy, t + 80);
            fprintf(stderr, "injected tap at %.0f,%.0f\n", cx, cy);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    uint64_t total = host.frames_presented();
    const parch::host::Stats stats = host.stats();
    host.stop();
    printf("WAYLAND_HOST_DONE frames=%llu last=%dx%d title=%s app_id=%s\n",
           static_cast<unsigned long long>(total), last_w.load(), last_h.load(),
           title.c_str(), app_id.c_str());
    if (!args.frames_dir.empty()) {
        FILE* f = fopen((args.frames_dir + "/stats.json").c_str(), "w");
        if (f) {
            fprintf(f,
                    "{\"frames\": %llu, \"last_width\": %d, \"last_height\": %d, "
                    "\"last_format\": %u, \"last_damage_width\": %d, "
                    "\"last_damage_height\": %d, \"damage_pixels\": %llu, "
                    "\"full_frames\": %llu, \"callbacks_delayed\": %llu, "
                    "\"clipboard_updates\": %llu, "
                    "\"title\": \"%s\", \"app_id\": \"%s\"}\n",
                    static_cast<unsigned long long>(total), last_w.load(),
                    last_h.load(), stats.last_format, stats.last_damage.width,
                    stats.last_damage.height,
                    static_cast<unsigned long long>(stats.damage_pixels),
                    static_cast<unsigned long long>(stats.full_frames),
                    static_cast<unsigned long long>(stats.callbacks_delayed),
                    static_cast<unsigned long long>(stats.clipboard_updates),
                    title.c_str(), app_id.c_str());
            fclose(f);
        }
    }
    return total > 0 ? 0 : 3;
}
