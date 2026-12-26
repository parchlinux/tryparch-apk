// SPDX-License-Identifier: GPL-3.0-or-later
#include "parch/wayland_host.h"

#include <wayland-server.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "linux-dmabuf-v1-server-protocol.h"
#include "xdg-shell-server-protocol.h"

namespace parch::host {
namespace {

uint32_t now_ms() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint32_t>(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

template <typename T>
void erase_resource(std::vector<T*>& v, T* r) {
    v.erase(std::remove(v.begin(), v.end(), r), v.end());
}

using Impl = WaylandHost::Impl;

struct ShmPool {
    void* data = MAP_FAILED;
    size_t size = 0;
    ~ShmPool() {
        if (data != MAP_FAILED) munmap(data, size);
    }
};

// Buffers keep the pool mapping alive after the client destroys the
// wl_shm_pool object, as the protocol allows.
using ShmPoolPtr = std::shared_ptr<ShmPool>;

// One wl_buffer, from wl_shm or zwp_linux_dmabuf_v1.  Both kinds are
// CPU-mappable in the current presenter path (dmabuf: linear modifier
// only, mmap'd read-only); `format` is always a wl_shm format value.
struct Buffer {
    enum class Kind { Shm, Dmabuf } kind = Kind::Shm;
    ShmPoolPtr pool;                 // Shm only
    std::shared_ptr<void> mapping;   // Dmabuf only (munmap deleter)
    size_t mapping_size = 0;
    int dmabuf_fd = -1;              // Dmabuf only, owned
    uint64_t modifier = 0;
    int offset = 0;
    int width = 0;
    int height = 0;
    int stride = 0;
    uint32_t format = 0;

    ~Buffer() {
        if (dmabuf_fd >= 0) close(dmabuf_fd);
    }
    const uint8_t* pixels() const {
        if (kind == Kind::Shm) {
            if (!pool || pool->data == MAP_FAILED) return nullptr;
            return static_cast<const uint8_t*>(pool->data) + offset;
        }
        if (!mapping) return nullptr;
        return static_cast<const uint8_t*>(mapping.get()) + offset;
    }
    bool valid() const {
        if (pixels() == nullptr) return false;
        const size_t need =
            static_cast<size_t>(offset) + static_cast<size_t>(stride) * height;
        return kind == Kind::Shm ? need <= pool->size : need <= mapping_size;
    }
};

struct Surface {
    Impl* impl = nullptr;
    wl_resource* resource = nullptr;
    wl_resource* xdg_surface = nullptr;
    wl_resource* toplevel = nullptr;
    bool is_toplevel = false;
    Buffer* pending = nullptr;
    wl_resource* pending_res = nullptr;
    bool has_pending = false;
    // Damage accumulated since the last commit, in buffer pixels.
    // Empty + has_damage=false means the client sent no damage and
    // the presenter must repaint the whole frame.
    Rect pending_damage;
    bool has_damage = false;
    int buffer_scale = 1;
    // Geometry/format of the last presented buffer; a change forces
    // full damage because the presenter's backbuffer is stale.
    int presented_width = 0;
    int presented_height = 0;
    uint32_t presented_format = 0;
    std::vector<wl_resource*> frame_callbacks;
    std::string title;
    std::string app_id;
};

}  // namespace

struct WaylandHost::Impl {
    Config cfg;
    wl_display* display = nullptr;
    wl_event_loop* loop = nullptr;
    int listen_fd = -1;
    int wake_fd = -1;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<uint64_t> frames{0};
    std::atomic<bool> client_connected{false};
    std::string socket_path;

    std::mutex task_mu;
    std::queue<std::function<void()>> tasks;

    std::mutex stats_mu;
    Stats stats;

    // Event-loop-thread-only state below.
    // Frame callbacks waiting for the next pacing tick.
    struct PendingCallback {
        Surface* surface;
        wl_resource* callback;
    };
    std::vector<PendingCallback> pending_callbacks;
    wl_event_source* callback_timer = nullptr;
    int64_t next_callback_deadline_ns = 0;
    std::vector<wl_resource*> outputs;
    std::vector<wl_resource*> pointers;
    std::vector<wl_resource*> keyboards;
    std::vector<wl_resource*> touches;
    std::vector<wl_resource*> wm_bases;
    std::vector<wl_resource*> data_devices;
    std::string clipboard_text;              // host-provided selection
    wl_resource* clipboard_source = nullptr; // guest-provided selection
    Surface* focus = nullptr;
    uint32_t mods_depressed = 0;
    int touch_serial = 0;

    double scale() const { return std::max(0.25, cfg.scale); }
    int logical_width() const {
        return std::max(1, static_cast<int>(std::lround(cfg.width / scale())));
    }
    int logical_height() const {
        return std::max(1, static_cast<int>(std::lround(cfg.height / scale())));
    }
    int64_t frame_interval_ns() const {
        return cfg.max_fps > 0 ? 1000000000LL / cfg.max_fps : 0;
    }
    uint32_t next_serial() { return wl_display_next_serial(display); }

    void post(std::function<void()> fn) {
        {
            std::lock_guard<std::mutex> lock(task_mu);
            tasks.push(std::move(fn));
        }
        if (wake_fd >= 0) {
            uint64_t one = 1;
            ssize_t ignored = ::write(wake_fd, &one, sizeof(one));
            (void)ignored;
        }
    }
    void drain_tasks() {
        for (;;) {
            std::function<void()> fn;
            {
                std::lock_guard<std::mutex> lock(task_mu);
                if (tasks.empty()) return;
                fn = std::move(tasks.front());
                tasks.pop();
            }
            fn();
        }
    }
};

namespace {
using Impl = WaylandHost::Impl;
void send_output_state(Impl* impl, wl_resource* output);
void send_toplevel_configure(Impl* impl, Surface* s);
void set_focus(Impl* impl, Surface* s);

// ------------------------------------------------------- frame pacing
// Release every queued frame callback now.  Event-loop thread only.
void flush_frame_callbacks(Impl* impl) {
    if (impl->pending_callbacks.empty()) return;
    auto pending = std::move(impl->pending_callbacks);
    impl->pending_callbacks.clear();
    const uint32_t t = now_ms();
    for (auto& entry : pending) {
        wl_callback_send_done(entry.callback, t);
        wl_resource_destroy(entry.callback);
    }
    wl_display_flush_clients(impl->display);
}

// Queue the surface's frame callbacks for release, paced to
// Config::max_fps.  Without pacing phoc renders as fast as it can,
// burning CPU on frames the display never shows; with it, callbacks
// (phoc's signal to draw the next frame) fire at most once per frame
// interval, phase-aligned by notify_vsync() when available.
void queue_frame_callbacks(Impl* impl, Surface* s) {
    if (s->frame_callbacks.empty()) return;
    for (wl_resource* cb : s->frame_callbacks)
        impl->pending_callbacks.push_back({s, cb});
    const size_t queued = s->frame_callbacks.size();
    s->frame_callbacks.clear();

    const int64_t interval = impl->frame_interval_ns();
    if (interval == 0) {
        flush_frame_callbacks(impl);
        return;
    }
    const int64_t now = now_ns();
    if (impl->next_callback_deadline_ns == 0 ||
        now >= impl->next_callback_deadline_ns) {
        flush_frame_callbacks(impl);
        impl->next_callback_deadline_ns = now + interval;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(impl->stats_mu);
        impl->stats.callbacks_delayed += queued;
    }
    if (impl->callback_timer != nullptr) {
        const int64_t remaining_ns = impl->next_callback_deadline_ns - now;
        const int remaining_ms =
            static_cast<int>((remaining_ns + 999999) / 1000000);
        wl_event_source_timer_update(impl->callback_timer,
                                     std::max(1, remaining_ms));
    }
}

int callback_timer_fired(void* data) {
    auto* impl = static_cast<Impl*>(data);
    const int64_t interval = impl->frame_interval_ns();
    flush_frame_callbacks(impl);
    if (interval > 0) {
        const int64_t now = now_ns();
        // Advance by whole intervals from the old deadline so a late
        // timer does not shift the phase or allow a catch-up burst.
        int64_t deadline = impl->next_callback_deadline_ns + interval;
        if (deadline <= now) deadline = now + interval;
        impl->next_callback_deadline_ns = deadline;
    }
    return 0;
}

// ---------------------------------------------------------------- wl_shm
void shm_pool_create_buffer(wl_client* client, wl_resource* pool_res, uint32_t id,
                            int32_t offset, int32_t width, int32_t height,
                            int32_t stride, uint32_t format) {
    auto pool = *static_cast<ShmPoolPtr*>(wl_resource_get_user_data(pool_res));
    if (!is_supported_format(format)) {
        wl_resource_post_error(pool_res, WL_SHM_ERROR_INVALID_FORMAT,
                               "unsupported wl_shm format");
        return;
    }
    if (offset < 0 || width <= 0 || height <= 0 || stride < width * 4 ||
        static_cast<size_t>(offset) + static_cast<size_t>(stride) * height > pool->size) {
        wl_resource_post_error(pool_res, WL_SHM_ERROR_INVALID_STRIDE,
                               "invalid buffer geometry");
        return;
    }
    auto* buffer = new Buffer();
    buffer->kind = Buffer::Kind::Shm;
    buffer->pool = pool;
    buffer->offset = offset;
    buffer->width = width;
    buffer->height = height;
    buffer->stride = stride;
    buffer->format = format;
    wl_resource* res = wl_resource_create(client, &wl_buffer_interface, 1, id);
    wl_resource_set_implementation(
        res,
        [] {
            static const struct wl_buffer_interface impl = {
                [](wl_client*, wl_resource* r) { wl_resource_destroy(r); }};
            return &impl;
        }(),
        buffer,
        [](wl_resource* r) { delete static_cast<Buffer*>(wl_resource_get_user_data(r)); });
}
void shm_pool_destroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void shm_pool_resize(wl_client*, wl_resource* pool_res, int32_t size) {
    auto pool = *static_cast<ShmPoolPtr*>(wl_resource_get_user_data(pool_res));
    if (size <= 0 || static_cast<size_t>(size) <= pool->size) return;
    void* data = mremap(pool->data, pool->size, static_cast<size_t>(size), MREMAP_MAYMOVE);
    if (data != MAP_FAILED) {
        pool->data = data;
        pool->size = static_cast<size_t>(size);
    }
}
const struct wl_shm_pool_interface kShmPoolImpl = {shm_pool_create_buffer, shm_pool_destroy,
                                            shm_pool_resize};

void shm_create_pool(wl_client* client, wl_resource* shm_res, uint32_t id, int fd,
                     int32_t size) {
    if (size <= 0) {
        wl_resource_post_error(shm_res, WL_SHM_ERROR_INVALID_FD, "invalid pool size");
        close(fd);
        return;
    }
    void* data = mmap(nullptr, static_cast<size_t>(size), PROT_READ | PROT_WRITE,
                      MAP_SHARED, fd, 0);
    close(fd);
    if (data == MAP_FAILED) {
        wl_resource_post_error(shm_res, WL_SHM_ERROR_INVALID_FD, "mmap pool failed");
        return;
    }
    auto pool = std::make_shared<ShmPool>();
    pool->data = data;
    pool->size = static_cast<size_t>(size);
    wl_resource* res = wl_resource_create(client, &wl_shm_pool_interface, 1, id);
    wl_resource_set_implementation(res, &kShmPoolImpl, new ShmPoolPtr(pool),
                                   [](wl_resource* r) {
                                       delete static_cast<ShmPoolPtr*>(
                                           wl_resource_get_user_data(r));
                                   });
}
const struct wl_shm_interface kShmImpl = {.create_pool = shm_create_pool};

void bind_shm(wl_client* client, void*, uint32_t version, uint32_t id) {
    wl_resource* res = wl_resource_create(client, &wl_shm_interface,
                                          static_cast<int>(std::min(version, 1u)), id);
    wl_resource_set_implementation(res, &kShmImpl, nullptr, nullptr);
    // Direct-copy formats first: ABGR/XBGR8888 already match the
    // Android RGBA/RGBX byte order, so the presenter memcpys instead
    // of swapping R/B per pixel.  ARGB/XRGB remain as fallbacks.
    wl_shm_send_format(res, WL_SHM_FORMAT_XBGR8888);
    wl_shm_send_format(res, WL_SHM_FORMAT_ABGR8888);
    wl_shm_send_format(res, WL_SHM_FORMAT_XRGB8888);
    wl_shm_send_format(res, WL_SHM_FORMAT_ARGB8888);
}

// -------------------------------------------------- zwp_linux_dmabuf_v1
// Linear dmabuf buffers (the form Venus/Zink exports for scanout-like
// presentation, and memfd-backed buffers in tests) are mmap'd and go
// through the same presenter path as wl_shm.  Tiled/compressed
// modifiers are not advertised; clients fall back to wl_shm.
constexpr uint64_t kDrmFormatModLinear = 0;
constexpr uint64_t kDrmFormatModInvalid = 0x00ffffffffffffffULL;
// DRM fourccs for the formats we present.
constexpr uint32_t kFourccArgb8888 = 0x34325241u;  // 'AR24'
constexpr uint32_t kFourccXrgb8888 = 0x34325258u;  // 'XR24'
constexpr uint32_t kFourccAbgr8888 = 0x34324241u;  // 'AB24'
constexpr uint32_t kFourccXbgr8888 = 0x34324258u;  // 'XB24'

uint32_t fourcc_to_wl_shm(uint32_t fourcc) {
    switch (fourcc) {
        case kFourccArgb8888: return kFormatArgb8888;
        case kFourccXrgb8888: return kFormatXrgb8888;
        case kFourccAbgr8888: return kFormatAbgr8888;
        case kFourccXbgr8888: return kFormatXbgr8888;
        default: return 0xffffffffu;
    }
}

struct DmabufParams {
    int fd = -1;
    uint32_t offset = 0;
    uint32_t stride = 0;
    uint64_t modifier = kDrmFormatModInvalid;
    bool has_plane = false;
    bool used = false;
    ~DmabufParams() {
        if (fd >= 0) close(fd);
    }
};

// Build a Buffer from params, or nullptr (params keeps the fd then).
Buffer* dmabuf_create_buffer(DmabufParams* params, int32_t width,
                             int32_t height, uint32_t fourcc) {
    const uint32_t format = fourcc_to_wl_shm(fourcc);
    if (!params->has_plane || format == 0xffffffffu || width <= 0 ||
        height <= 0 || params->stride < static_cast<uint32_t>(width) * 4 ||
        (params->modifier != kDrmFormatModLinear &&
         params->modifier != kDrmFormatModInvalid)) {
        return nullptr;
    }
    struct stat st {};
    if (fstat(params->fd, &st) != 0) return nullptr;
    const size_t need = static_cast<size_t>(params->offset) +
                        static_cast<size_t>(params->stride) * height;
    if (st.st_size < 0 || static_cast<size_t>(st.st_size) < need) {
        return nullptr;
    }
    const size_t map_size = static_cast<size_t>(st.st_size);
    void* data = mmap(nullptr, map_size, PROT_READ, MAP_SHARED, params->fd, 0);
    if (data == MAP_FAILED) return nullptr;
    auto* buffer = new Buffer();
    buffer->kind = Buffer::Kind::Dmabuf;
    buffer->mapping = std::shared_ptr<void>(
        data, [map_size](void* p) { munmap(p, map_size); });
    buffer->mapping_size = map_size;
    buffer->dmabuf_fd = params->fd;
    params->fd = -1;  // ownership moved to the buffer
    buffer->modifier = params->modifier;
    buffer->offset = static_cast<int>(params->offset);
    buffer->width = width;
    buffer->height = height;
    buffer->stride = static_cast<int>(params->stride);
    buffer->format = format;
    return buffer;
}

wl_resource* dmabuf_make_wl_buffer(wl_client* client, uint32_t id,
                                   Buffer* buffer) {
    wl_resource* res = wl_resource_create(client, &wl_buffer_interface, 1, id);
    wl_resource_set_implementation(
        res,
        [] {
            static const struct wl_buffer_interface impl = {
                [](wl_client*, wl_resource* r) { wl_resource_destroy(r); }};
            return &impl;
        }(),
        buffer,
        [](wl_resource* r) {
            delete static_cast<Buffer*>(wl_resource_get_user_data(r));
        });
    return res;
}

void dmabuf_params_destroy(wl_client*, wl_resource* r) {
    wl_resource_destroy(r);
}
void dmabuf_params_add(wl_client*, wl_resource* r, int32_t fd,
                       uint32_t plane_idx, uint32_t offset, uint32_t stride,
                       uint32_t modifier_hi, uint32_t modifier_lo) {
    auto* params = static_cast<DmabufParams*>(wl_resource_get_user_data(r));
    if (params->used) {
        close(fd);
        wl_resource_post_error(
            r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
            "params already used");
        return;
    }
    if (plane_idx != 0) {
        close(fd);
        wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                               "only single-plane buffers are supported");
        return;
    }
    if (params->has_plane) {
        close(fd);
        wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                               "plane 0 already set");
        return;
    }
    params->fd = fd;
    params->offset = offset;
    params->stride = stride;
    params->modifier =
        (static_cast<uint64_t>(modifier_hi) << 32) | modifier_lo;
    params->has_plane = true;
}
void dmabuf_params_create(wl_client* client, wl_resource* r, int32_t width,
                          int32_t height, uint32_t format, uint32_t) {
    auto* params = static_cast<DmabufParams*>(wl_resource_get_user_data(r));
    if (params->used) {
        wl_resource_post_error(
            r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
            "params already used");
        return;
    }
    params->used = true;
    Buffer* buffer = dmabuf_create_buffer(params, width, height, format);
    if (buffer == nullptr) {
        zwp_linux_buffer_params_v1_send_failed(r);
        return;
    }
    wl_resource* res = dmabuf_make_wl_buffer(client, 0, buffer);
    zwp_linux_buffer_params_v1_send_created(r, res);
}
void dmabuf_params_create_immed(wl_client* client, wl_resource* r, uint32_t id,
                                int32_t width, int32_t height, uint32_t format,
                                uint32_t) {
    auto* params = static_cast<DmabufParams*>(wl_resource_get_user_data(r));
    if (params->used) {
        wl_resource_post_error(
            r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
            "params already used");
        return;
    }
    params->used = true;
    Buffer* buffer = dmabuf_create_buffer(params, width, height, format);
    if (buffer == nullptr) {
        wl_resource_post_error(
            r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
            "dmabuf buffer creation failed");
        return;
    }
    dmabuf_make_wl_buffer(client, id, buffer);
}
const struct zwp_linux_buffer_params_v1_interface kDmabufParamsImpl = {
    .destroy = dmabuf_params_destroy,
    .add = dmabuf_params_add,
    .create = dmabuf_params_create,
    .create_immed = dmabuf_params_create_immed,
    .set_sampling_device = nullptr,
};

void dmabuf_destroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void dmabuf_create_params(wl_client* client, wl_resource* dmabuf_res,
                          uint32_t id) {
    wl_resource* res = wl_resource_create(
        client, &zwp_linux_buffer_params_v1_interface,
        wl_resource_get_version(dmabuf_res), id);
    wl_resource_set_implementation(
        res, &kDmabufParamsImpl, new DmabufParams(), [](wl_resource* r) {
            delete static_cast<DmabufParams*>(wl_resource_get_user_data(r));
        });
}
const struct zwp_linux_dmabuf_v1_interface kDmabufImpl = {
    .destroy = dmabuf_destroy,
    .create_params = dmabuf_create_params,
    .get_default_feedback = nullptr,
    .get_surface_feedback = nullptr,
};
void bind_dmabuf(wl_client* client, void*, uint32_t version, uint32_t id) {
    // v3: format + modifier events, no feedback objects.
    wl_resource* res = wl_resource_create(
        client, &zwp_linux_dmabuf_v1_interface,
        static_cast<int>(std::min(version, 3u)), id);
    wl_resource_set_implementation(res, &kDmabufImpl, nullptr, nullptr);
    for (uint32_t fourcc :
         {kFourccXbgr8888, kFourccAbgr8888, kFourccXrgb8888, kFourccArgb8888}) {
        zwp_linux_dmabuf_v1_send_format(res, fourcc);
        if (wl_resource_get_version(res) >= 3) {
            zwp_linux_dmabuf_v1_send_modifier(
                res, fourcc,
                static_cast<uint32_t>(kDrmFormatModLinear >> 32),
                static_cast<uint32_t>(kDrmFormatModLinear));
            zwp_linux_dmabuf_v1_send_modifier(
                res, fourcc,
                static_cast<uint32_t>(kDrmFormatModInvalid >> 32),
                static_cast<uint32_t>(kDrmFormatModInvalid));
        }
    }
}

// ------------------------------------------------------------- wl_surface
void surface_destroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void surface_attach(wl_client*, wl_resource* r, wl_resource* buffer, int32_t, int32_t) {
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(r));
    s->pending = buffer ? static_cast<Buffer*>(wl_resource_get_user_data(buffer))
                         : nullptr;
    s->pending_res = buffer;
    s->has_pending = true;
}
void add_damage(Surface* s, Rect rect) {
    if (rect.empty()) return;
    s->pending_damage = union_rect(s->pending_damage, rect);
    s->has_damage = true;
}
void surface_damage(wl_client*, wl_resource* r, int32_t x, int32_t y, int32_t w,
                    int32_t h) {
    // Surface coordinates -> buffer pixels via the buffer scale.
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(r));
    const int scale = std::max(1, s->buffer_scale);
    add_damage(s, Rect{x * scale, y * scale, w * scale, h * scale});
}
void surface_frame(wl_client* client, wl_resource* r, uint32_t callback_id) {
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(r));
    wl_resource* cb = wl_resource_create(client, &wl_callback_interface, 1, callback_id);
    s->frame_callbacks.push_back(cb);
}
void surface_set_region(wl_client*, wl_resource*, wl_resource*) {}
void surface_commit(wl_client*, wl_resource* r) {
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(r));
    Impl* impl = s->impl;
    if (s->has_pending && s->pending && s->is_toplevel) {
        Buffer* b = s->pending;
        if (b->valid()) {
            Frame frame;
            frame.pixels = b->pixels();
            frame.width = b->width;
            frame.height = b->height;
            frame.stride = b->stride;
            frame.format = b->format;
            frame.sequence = impl->frames.fetch_add(1) + 1;
            const bool geometry_changed =
                b->width != s->presented_width ||
                b->height != s->presented_height ||
                b->format != s->presented_format;
            if (!geometry_changed && s->has_damage) {
                frame.damage =
                    clip_rect(s->pending_damage, b->width, b->height);
            }
            // Empty damage = full repaint (see Frame::damage).
            {
                std::lock_guard<std::mutex> lock(impl->stats_mu);
                impl->stats.frames_committed++;
                impl->stats.last_damage = frame.damage;
                impl->stats.last_format = frame.format;
                if (frame.damage.empty()) {
                    impl->stats.full_frames++;
                    impl->stats.damage_pixels +=
                        static_cast<uint64_t>(b->width) * b->height;
                } else {
                    impl->stats.damage_pixels +=
                        static_cast<uint64_t>(frame.damage.area());
                }
            }
            s->presented_width = b->width;
            s->presented_height = b->height;
            s->presented_format = b->format;
            if (impl->cfg.on_frame) impl->cfg.on_frame(frame);
        }
    }
    if (s->has_pending && s->pending_res) wl_buffer_send_release(s->pending_res);
    if (s->has_pending) {
        s->has_pending = false;
        s->pending = nullptr;
        s->pending_res = nullptr;
    }
    s->pending_damage = Rect{};
    s->has_damage = false;
    queue_frame_callbacks(impl, s);
    if (s->is_toplevel && impl->focus != s) set_focus(impl, s);
}
void surface_set_transform(wl_client*, wl_resource*, int32_t) {}
void surface_set_scale(wl_client*, wl_resource* r, int32_t scale) {
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(r));
    if (scale > 0) s->buffer_scale = scale;
}
void surface_damage_buffer(wl_client*, wl_resource* r, int32_t x, int32_t y,
                           int32_t w, int32_t h) {
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(r));
    add_damage(s, Rect{x, y, w, h});
}
void surface_offset(wl_client*, wl_resource*, int32_t, int32_t) {}
const struct wl_surface_interface kSurfaceImpl = {
    .destroy = surface_destroy,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_set_region,
    .set_input_region = surface_set_region,
    .commit = surface_commit,
    .set_buffer_transform = surface_set_transform,
    .set_buffer_scale = surface_set_scale,
    .damage_buffer = surface_damage_buffer,
    .offset = surface_offset,
};

void region_destroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void region_add(wl_client*, wl_resource*, int32_t, int32_t, int32_t, int32_t) {}
const struct wl_region_interface kRegionImpl = {region_destroy, region_add, region_add};

void compositor_create_surface(wl_client* client, wl_resource* comp, uint32_t id) {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(comp));
    auto* s = new Surface();
    s->impl = impl;
    wl_resource* res = wl_resource_create(
        client, &wl_surface_interface, wl_resource_get_version(comp), id);
    s->resource = res;
    wl_resource_set_implementation(res, &kSurfaceImpl, s, [](wl_resource* r) {
        auto* surf = static_cast<Surface*>(wl_resource_get_user_data(r));
        if (surf->impl->focus == surf) surf->impl->focus = nullptr;
        for (wl_resource* cb : surf->frame_callbacks) wl_resource_destroy(cb);
        auto& pending = surf->impl->pending_callbacks;
        for (auto it = pending.begin(); it != pending.end();) {
            if (it->surface == surf) {
                wl_resource_destroy(it->callback);
                it = pending.erase(it);
            } else {
                ++it;
            }
        }
        delete surf;
    });
}
void compositor_create_region(wl_client* client, wl_resource*, uint32_t id) {
    wl_resource* res = wl_resource_create(client, &wl_region_interface, 1, id);
    wl_resource_set_implementation(res, &kRegionImpl, nullptr, nullptr);
}
const struct wl_compositor_interface kCompositorImpl = {
    .create_surface = compositor_create_surface,
    .create_region = compositor_create_region,
};
void bind_compositor(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* res = wl_resource_create(
        client, &wl_compositor_interface, static_cast<int>(std::min(version, 5u)), id);
    wl_resource_set_implementation(res, &kCompositorImpl, data, nullptr);
}

// -------------------------------------------------------- wl_subcompositor
void subsurface_destroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void subsurface_set_position(wl_client*, wl_resource*, int32_t, int32_t) {}
void subsurface_place(wl_client*, wl_resource*, wl_resource*) {}
void subsurface_set_sync(wl_client*, wl_resource*) {}
const struct wl_subsurface_interface kSubsurfaceImpl = {
    subsurface_destroy, subsurface_set_position, subsurface_place,
    subsurface_place, subsurface_set_sync, subsurface_set_sync,
};
void subcompositor_destroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void subcompositor_get_subsurface(wl_client* client, wl_resource*, uint32_t id,
                                  wl_resource*, wl_resource*) {
    wl_resource* res = wl_resource_create(client, &wl_subsurface_interface, 1, id);
    wl_resource_set_implementation(res, &kSubsurfaceImpl, nullptr, nullptr);
}
const struct wl_subcompositor_interface kSubcompositorImpl = {subcompositor_destroy,
                                                       subcompositor_get_subsurface};
void bind_subcompositor(wl_client* client, void*, uint32_t version, uint32_t id) {
    wl_resource* res = wl_resource_create(
        client, &wl_subcompositor_interface, static_cast<int>(std::min(version, 1u)), id);
    wl_resource_set_implementation(res, &kSubcompositorImpl, nullptr, nullptr);
}

// --------------------------------------------------------------- wl_output
void send_output_state(Impl* impl, wl_resource* output) {
    Config& cfg = impl->cfg;
    int version = wl_resource_get_version(output);
    // Physical size guess: ~420dpi phone panel.
    int phys_w = cfg.width * 254 / 4200;
    int phys_h = cfg.height * 254 / 4200;
    wl_output_send_geometry(output, 0, 0, phys_w, phys_h,
                            WL_OUTPUT_SUBPIXEL_UNKNOWN, "tryparch", "Android panel",
                            WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(output, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        cfg.width, cfg.height,
                        cfg.max_fps > 0 ? cfg.max_fps * 1000 : 60000);
    if (version >= 2)
        wl_output_send_scale(
            output, std::max(1, static_cast<int>(std::lround(cfg.scale))));
    if (version >= 4) {
        wl_output_send_name(output, "tryparch-0");
        wl_output_send_description(output, "tryparch Android display");
    }
    if (version >= 2) wl_output_send_done(output);
}
void output_release(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
const struct wl_output_interface kOutputImpl = {output_release};
void bind_output(wl_client* client, void* data, uint32_t version, uint32_t id) {
    auto* impl = static_cast<Impl*>(data);
    wl_resource* res = wl_resource_create(
        client, &wl_output_interface, static_cast<int>(std::min(version, 4u)), id);
    wl_resource_set_implementation(res, &kOutputImpl, impl, [](wl_resource* r) {
        auto* im = static_cast<Impl*>(wl_resource_get_user_data(r));
        erase_resource(im->outputs, r);
    });
    impl->outputs.push_back(res);
    send_output_state(impl, res);
}

// ----------------------------------------------------------------- wl_seat
void pointer_set_cursor(wl_client*, wl_resource*, uint32_t, wl_resource*, int32_t, int32_t) {}
void resource_release(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
const struct wl_pointer_interface kPointerImpl = {pointer_set_cursor, resource_release};
const struct wl_keyboard_interface kKeyboardImpl = {resource_release};
const struct wl_touch_interface kTouchImpl = {resource_release};

void send_keymap(wl_resource* keyboard) {
    xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    xkb_keymap* keymap = nullptr;
    if (ctx) {
        xkb_rule_names names = {};
        names.rules = "evdev";
        names.model = "pc105";
        names.layout = "us";
        keymap = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    }
    char* str = keymap ? xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1)
                       : nullptr;
    if (str) {
        size_t size = std::strlen(str) + 1;
        int fd = memfd_create("tryparch-keymap", MFD_CLOEXEC);
        if (fd >= 0) {
            ssize_t written = ::write(fd, str, size);
            (void)written;
            wl_keyboard_send_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd,
                                    static_cast<uint32_t>(size));
            close(fd);
        }
        free(str);
    } else {
        int fd = memfd_create("tryparch-keymap-empty", MFD_CLOEXEC);
        if (fd >= 0) {
            wl_keyboard_send_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP, fd, 0);
            close(fd);
        }
    }
    if (keymap) xkb_keymap_unref(keymap);
    if (ctx) xkb_context_unref(ctx);
    if (wl_resource_get_version(keyboard) >= 4)
        wl_keyboard_send_repeat_info(keyboard, 25, 600);
}

void seat_get_pointer(wl_client* client, wl_resource* seat, uint32_t id) {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(seat));
    wl_resource* res = wl_resource_create(client, &wl_pointer_interface,
                                          wl_resource_get_version(seat), id);
    wl_resource_set_implementation(res, &kPointerImpl, impl, [](wl_resource* r) {
        erase_resource(static_cast<Impl*>(wl_resource_get_user_data(r))->pointers, r);
    });
    impl->pointers.push_back(res);
}
void seat_get_keyboard(wl_client* client, wl_resource* seat, uint32_t id) {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(seat));
    wl_resource* res = wl_resource_create(client, &wl_keyboard_interface,
                                          wl_resource_get_version(seat), id);
    wl_resource_set_implementation(res, &kKeyboardImpl, impl, [](wl_resource* r) {
        erase_resource(static_cast<Impl*>(wl_resource_get_user_data(r))->keyboards, r);
    });
    impl->keyboards.push_back(res);
    send_keymap(res);
    if (impl->focus) {
        wl_array keys;
        wl_array_init(&keys);
        wl_keyboard_send_enter(res, impl->next_serial(), impl->focus->resource, &keys);
        wl_array_release(&keys);
        wl_keyboard_send_modifiers(res, impl->next_serial(), impl->mods_depressed, 0, 0, 0);
    }
}
void seat_get_touch(wl_client* client, wl_resource* seat, uint32_t id) {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(seat));
    wl_resource* res = wl_resource_create(client, &wl_touch_interface,
                                          wl_resource_get_version(seat), id);
    wl_resource_set_implementation(res, &kTouchImpl, impl, [](wl_resource* r) {
        erase_resource(static_cast<Impl*>(wl_resource_get_user_data(r))->touches, r);
    });
    impl->touches.push_back(res);
}
const struct wl_seat_interface kSeatImpl = {seat_get_pointer, seat_get_keyboard, seat_get_touch,
                                     resource_release};
void bind_seat(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* res = wl_resource_create(client, &wl_seat_interface,
                                          static_cast<int>(std::min(version, 7u)), id);
    wl_resource_set_implementation(res, &kSeatImpl, data, nullptr);
    wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_POINTER |
                                       WL_SEAT_CAPABILITY_KEYBOARD |
                                       WL_SEAT_CAPABILITY_TOUCH);
    if (wl_resource_get_version(res) >= 2) wl_seat_send_name(res, "tryparch-seat");
}

void set_focus(Impl* impl, Surface* s) {
    impl->focus = s;
    if (!s) return;
    for (wl_resource* kb : impl->keyboards) {
        wl_array keys;
        wl_array_init(&keys);
        wl_keyboard_send_enter(kb, impl->next_serial(), s->resource, &keys);
        wl_array_release(&keys);
        wl_keyboard_send_modifiers(kb, impl->next_serial(), impl->mods_depressed, 0, 0, 0);
    }
}

// ------------------------------------------------------ wl_data_device_mgr
// Text clipboard sync both ways: guest selection -> on_clipboard_text
// callback (Android clipboard), set_clipboard_text() -> guest
// selection offer.  Drag-and-drop is not implemented.
struct DataSource {
    Impl* impl = nullptr;
    wl_resource* resource = nullptr;
    std::vector<std::string> mime_types;
};
struct DataOffer {
    Impl* impl = nullptr;
    wl_resource* resource = nullptr;
    DataSource* source = nullptr;  // guest selection, or nullptr
    bool host_text = false;        // serve Impl::clipboard_text
};

void send_selection_offer(Impl* impl, wl_resource* device) {
    wl_client* client = wl_resource_get_client(device);
    if (impl->clipboard_source != nullptr) {
        auto* source =
            static_cast<DataSource*>(wl_resource_get_user_data(
                impl->clipboard_source));
        wl_resource* offer_res = wl_resource_create(
            client, &wl_data_offer_interface,
            wl_resource_get_version(device), 0);
        auto* offer = new DataOffer{impl, offer_res, source, false};
        extern const struct wl_data_offer_interface kDataOfferImpl;
        wl_resource_set_implementation(
            offer_res, &kDataOfferImpl, offer, [](wl_resource* r) {
                delete static_cast<DataOffer*>(wl_resource_get_user_data(r));
            });
        wl_data_device_send_data_offer(device, offer_res);
        for (const std::string& mime : source->mime_types)
            wl_data_offer_send_offer(offer_res, mime.c_str());
        wl_data_device_send_selection(device, offer_res);
    } else if (!impl->clipboard_text.empty()) {
        wl_resource* offer_res = wl_resource_create(
            client, &wl_data_offer_interface,
            wl_resource_get_version(device), 0);
        auto* offer = new DataOffer{impl, offer_res, nullptr, true};
        extern const struct wl_data_offer_interface kDataOfferImpl;
        wl_resource_set_implementation(
            offer_res, &kDataOfferImpl, offer, [](wl_resource* r) {
                delete static_cast<DataOffer*>(wl_resource_get_user_data(r));
            });
        wl_data_device_send_data_offer(device, offer_res);
        wl_data_offer_send_offer(offer_res, "text/plain;charset=utf-8");
        wl_data_offer_send_offer(offer_res, "text/plain");
        wl_data_device_send_selection(device, offer_res);
    } else {
        wl_data_device_send_selection(device, nullptr);
    }
}

void data_offer_accept(wl_client*, wl_resource*, uint32_t, const char*) {}
void data_offer_receive(wl_client*, wl_resource* r, const char* mime_type,
                        int32_t fd) {
    auto* offer = static_cast<DataOffer*>(wl_resource_get_user_data(r));
    const std::string mime = mime_type ? mime_type : "";
    if (offer->host_text && mime.rfind("text/plain", 0) == 0) {
        const std::string& text = offer->impl->clipboard_text;
        size_t written = 0;
        while (written < text.size()) {
            const ssize_t n =
                ::write(fd, text.data() + written, text.size() - written);
            if (n <= 0) break;
            written += static_cast<size_t>(n);
        }
        close(fd);
    } else if (offer->source != nullptr) {
        wl_data_source_send_send(offer->source->resource, mime.c_str(), fd);
        close(fd);
    } else {
        close(fd);
    }
}
void data_offer_finish(wl_client*, wl_resource*) {}
void data_offer_set_actions(wl_client*, wl_resource*, uint32_t, uint32_t) {}
const struct wl_data_offer_interface kDataOfferImpl = {
    data_offer_accept, data_offer_receive, resource_release,
    data_offer_finish, data_offer_set_actions,
};

void data_source_offer(wl_client*, wl_resource* r, const char* mime_type) {
    auto* source = static_cast<DataSource*>(wl_resource_get_user_data(r));
    if (mime_type) source->mime_types.emplace_back(mime_type);
}
void data_source_set_actions(wl_client*, wl_resource*, uint32_t) {}
const struct wl_data_source_interface kDataSourceImpl = {
    data_source_offer, resource_release, data_source_set_actions};

// Async read of a guest selection pipe -> on_clipboard_text.
struct ClipboardRead {
    Impl* impl = nullptr;
    int fd = -1;
    std::string data;
    wl_event_source* source = nullptr;
};
int clipboard_read_callback(int fd, uint32_t, void* data) {
    auto* read_state = static_cast<ClipboardRead*>(data);
    char buf[8192];
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
        read_state->data.append(buf, static_cast<size_t>(n));
        if (read_state->data.size() > 1024 * 1024) {
            // Cap clipboard sync at 1 MiB of text.
            read_state->data.resize(1024 * 1024);
        } else {
            return 0;
        }
    }
    Impl* impl = read_state->impl;
    wl_event_source_remove(read_state->source);
    close(read_state->fd);
    std::string text = std::move(read_state->data);
    delete read_state;
    if (!text.empty()) {
        {
            std::lock_guard<std::mutex> lock(impl->stats_mu);
            impl->stats.clipboard_updates++;
        }
        if (impl->cfg.on_clipboard_text) impl->cfg.on_clipboard_text(text);
    }
    return 0;
}

void request_guest_clipboard(Impl* impl, DataSource* source) {
    std::string mime;
    for (const std::string& candidate : source->mime_types) {
        if (candidate == "text/plain;charset=utf-8") { mime = candidate; break; }
        if (candidate == "text/plain" && mime.empty()) mime = candidate;
    }
    if (mime.empty()) return;
    int fds[2];
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) return;
    wl_data_source_send_send(source->resource, mime.c_str(), fds[1]);
    close(fds[1]);
    wl_display_flush_clients(impl->display);
    auto* read_state = new ClipboardRead{impl, fds[0], "", nullptr};
    read_state->source = wl_event_loop_add_fd(
        impl->loop, fds[0], WL_EVENT_READABLE, clipboard_read_callback,
        read_state);
    if (read_state->source == nullptr) {
        close(fds[0]);
        delete read_state;
    }
}

void data_device_start_drag(wl_client*, wl_resource*, wl_resource*,
                            wl_resource*, wl_resource*, uint32_t) {}
void data_device_set_selection(wl_client*, wl_resource* device,
                               wl_resource* source_res, uint32_t) {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(device));
    impl->clipboard_source = source_res;
    if (source_res != nullptr) {
        auto* source =
            static_cast<DataSource*>(wl_resource_get_user_data(source_res));
        request_guest_clipboard(impl, source);
    }
    for (wl_resource* other : impl->data_devices) {
        if (other != device) send_selection_offer(impl, other);
    }
}
const struct wl_data_device_interface kDataDeviceImpl = {
    data_device_start_drag, data_device_set_selection, resource_release};

void ddm_create_source(wl_client* client, wl_resource* manager, uint32_t id) {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(manager));
    wl_resource* res = wl_resource_create(client, &wl_data_source_interface,
                                          wl_resource_get_version(manager), id);
    auto* source = new DataSource{impl, res, {}};
    wl_resource_set_implementation(
        res, &kDataSourceImpl, source, [](wl_resource* r) {
            auto* src = static_cast<DataSource*>(wl_resource_get_user_data(r));
            if (src->impl->clipboard_source == r)
                src->impl->clipboard_source = nullptr;
            delete src;
        });
}
void ddm_get_device(wl_client* client, wl_resource* manager, uint32_t id,
                    wl_resource*) {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(manager));
    wl_resource* res = wl_resource_create(client, &wl_data_device_interface,
                                          wl_resource_get_version(manager), id);
    wl_resource_set_implementation(
        res, &kDataDeviceImpl, impl, [](wl_resource* r) {
            auto* im = static_cast<Impl*>(wl_resource_get_user_data(r));
            erase_resource(im->data_devices, r);
        });
    impl->data_devices.push_back(res);
    send_selection_offer(impl, res);
}
const struct wl_data_device_manager_interface kDdmImpl = {
    .create_data_source = ddm_create_source,
    .get_data_device = ddm_get_device,
};
void bind_ddm(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* res = wl_resource_create(
        client, &wl_data_device_manager_interface,
        static_cast<int>(std::min(version, 3u)), id);
    wl_resource_set_implementation(res, &kDdmImpl, data, nullptr);
}

// --------------------------------------------------------------- xdg-shell
void send_toplevel_configure(Impl* impl, Surface* s) {
    if (!s->toplevel || !s->xdg_surface) return;
    wl_array states;
    wl_array_init(&states);
    auto* p = static_cast<uint32_t*>(wl_array_add(&states, sizeof(uint32_t) * 3));
    p[0] = XDG_TOPLEVEL_STATE_MAXIMIZED;
    p[1] = XDG_TOPLEVEL_STATE_FULLSCREEN;
    p[2] = XDG_TOPLEVEL_STATE_ACTIVATED;
    // Surface-local size: render pixels over the client's buffer scale.
    // wlroots (phoc) leaves that at 1 and uses this size as its pixel
    // mode, so the output scale must not be applied here.
    const int scale = std::max(1, s->buffer_scale);
    xdg_toplevel_send_configure(s->toplevel, impl->cfg.width / scale,
                                impl->cfg.height / scale, &states);
    wl_array_release(&states);
    xdg_surface_send_configure(s->xdg_surface, impl->next_serial());
}

void toplevel_destroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void toplevel_set_parent(wl_client*, wl_resource*, wl_resource*) {}
void toplevel_set_title(wl_client*, wl_resource* r, const char* title) {
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(r));
    s->title = title ? title : "";
    if (s->impl->cfg.on_toplevel) s->impl->cfg.on_toplevel(s->title, s->app_id);
}
void toplevel_set_app_id(wl_client*, wl_resource* r, const char* app_id) {
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(r));
    s->app_id = app_id ? app_id : "";
    if (s->impl->cfg.on_toplevel) s->impl->cfg.on_toplevel(s->title, s->app_id);
}
void toplevel_show_menu(wl_client*, wl_resource*, wl_resource*, uint32_t, int32_t, int32_t) {}
void toplevel_move(wl_client*, wl_resource*, wl_resource*, uint32_t) {}
void toplevel_resize(wl_client*, wl_resource*, wl_resource*, uint32_t, uint32_t) {}
void toplevel_set_size(wl_client*, wl_resource*, int32_t, int32_t) {}
void toplevel_set_state(wl_client*, wl_resource* r) {
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(r));
    send_toplevel_configure(s->impl, s);
}
void toplevel_set_fullscreen(wl_client*, wl_resource* r, wl_resource*) {
    toplevel_set_state(nullptr, r);
}
const struct xdg_toplevel_interface kToplevelImpl = {
    toplevel_destroy, toplevel_set_parent, toplevel_set_title, toplevel_set_app_id,
    toplevel_show_menu, toplevel_move, toplevel_resize, toplevel_set_size,
    toplevel_set_size, toplevel_set_state, toplevel_set_state,
    toplevel_set_fullscreen, toplevel_set_state, toplevel_set_state,
};

void popup_destroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void popup_grab(wl_client*, wl_resource*, wl_resource*, uint32_t) {}
void popup_reposition(wl_client*, wl_resource*, wl_resource*, uint32_t) {}
const struct xdg_popup_interface kPopupImpl = {popup_destroy, popup_grab, popup_reposition};

void xdg_surface_destroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void xdg_surface_get_toplevel(wl_client* client, wl_resource* xdg_res, uint32_t id) {
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(xdg_res));
    wl_resource* res = wl_resource_create(client, &xdg_toplevel_interface,
                                          wl_resource_get_version(xdg_res), id);
    s->toplevel = res;
    s->is_toplevel = true;
    wl_resource_set_implementation(res, &kToplevelImpl, s, [](wl_resource* r) {
        auto* surf = static_cast<Surface*>(wl_resource_get_user_data(r));
        if (surf->toplevel == r) surf->toplevel = nullptr;
    });
    send_toplevel_configure(s->impl, s);
    set_focus(s->impl, s);
}
void xdg_surface_get_popup(wl_client* client, wl_resource* xdg_res, uint32_t id,
                           wl_resource*, wl_resource*) {
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(xdg_res));
    wl_resource* res = wl_resource_create(client, &xdg_popup_interface,
                                          wl_resource_get_version(xdg_res), id);
    wl_resource_set_implementation(res, &kPopupImpl, s, nullptr);
    xdg_popup_send_configure(res, 0, 0, s->impl->logical_width(),
                             s->impl->logical_height());
    xdg_surface_send_configure(xdg_res, s->impl->next_serial());
}
void xdg_surface_set_geometry(wl_client*, wl_resource*, int32_t, int32_t, int32_t, int32_t) {}
void xdg_surface_ack(wl_client*, wl_resource*, uint32_t) {}
const struct xdg_surface_interface kXdgSurfaceImpl = {xdg_surface_destroy,
                                               xdg_surface_get_toplevel,
                                               xdg_surface_get_popup,
                                               xdg_surface_set_geometry, xdg_surface_ack};

void positioner_destroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void positioner_set_size(wl_client*, wl_resource*, int32_t, int32_t) {}
void positioner_set_rect(wl_client*, wl_resource*, int32_t, int32_t, int32_t, int32_t) {}
void positioner_set_enum(wl_client*, wl_resource*, uint32_t) {}
void positioner_set_offset(wl_client*, wl_resource*, int32_t, int32_t) {}
void positioner_set_reactive(wl_client*, wl_resource*) {}
void positioner_set_parent_size(wl_client*, wl_resource*, int32_t, int32_t) {}
void positioner_set_parent_configure(wl_client*, wl_resource*, uint32_t) {}
const struct xdg_positioner_interface kPositionerImpl = {
    positioner_destroy, positioner_set_size, positioner_set_rect, positioner_set_enum,
    positioner_set_enum, positioner_set_enum, positioner_set_offset,
    positioner_set_reactive, positioner_set_parent_size, positioner_set_parent_configure,
};

void wm_base_destroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void wm_base_create_positioner(wl_client* client, wl_resource* wm, uint32_t id) {
    wl_resource* res = wl_resource_create(client, &xdg_positioner_interface,
                                          wl_resource_get_version(wm), id);
    wl_resource_set_implementation(res, &kPositionerImpl, nullptr, nullptr);
}
void wm_base_get_xdg_surface(wl_client* client, wl_resource* wm, uint32_t id,
                             wl_resource* surface_res) {
    auto* s = static_cast<Surface*>(wl_resource_get_user_data(surface_res));
    wl_resource* res = wl_resource_create(client, &xdg_surface_interface,
                                          wl_resource_get_version(wm), id);
    s->xdg_surface = res;
    wl_resource_set_implementation(res, &kXdgSurfaceImpl, s, [](wl_resource* r) {
        auto* surf = static_cast<Surface*>(wl_resource_get_user_data(r));
        if (surf->xdg_surface == r) surf->xdg_surface = nullptr;
    });
}
void wm_base_pong(wl_client*, wl_resource*, uint32_t) {}
const struct xdg_wm_base_interface kWmBaseImpl = {wm_base_destroy, wm_base_create_positioner,
                                           wm_base_get_xdg_surface, wm_base_pong};
void bind_wm_base(wl_client* client, void* data, uint32_t version, uint32_t id) {
    auto* impl = static_cast<Impl*>(data);
    wl_resource* res = wl_resource_create(
        client, &xdg_wm_base_interface, static_cast<int>(std::min(version, 5u)), id);
    wl_resource_set_implementation(res, &kWmBaseImpl, impl, [](wl_resource* r) {
        erase_resource(static_cast<Impl*>(wl_resource_get_user_data(r))->wm_bases, r);
    });
    impl->wm_bases.push_back(res);
    xdg_wm_base_send_ping(res, impl->next_serial());
}

int wake_callback(int fd, uint32_t, void* data) {
    auto* impl = static_cast<Impl*>(data);
    uint64_t value = 0;
    ssize_t ignored = ::read(fd, &value, sizeof(value));
    (void)ignored;
    impl->drain_tasks();
    return 0;
}

}  // namespace

// ------------------------------------------------------------ WaylandHost
WaylandHost::WaylandHost(Config config) : impl_(new Impl()) {
    impl_->cfg = std::move(config);
}
WaylandHost::~WaylandHost() { stop(); }

bool WaylandHost::start() {
    Impl* impl = impl_.get();
    if (impl->running) return true;
    std::string runtime = impl->cfg.runtime_dir;
    if (runtime.empty()) {
        const char* env = getenv("XDG_RUNTIME_DIR");
        runtime = env && *env ? env : "/tmp";
    }
    mkdir(runtime.c_str(), 0700);
    impl->socket_path = runtime + "/" + impl->cfg.socket_name;
    unlink(impl->socket_path.c_str());

    impl->display = wl_display_create();
    if (!impl->display) return false;
    impl->loop = wl_display_get_event_loop(impl->display);

    wl_global_create(impl->display, &wl_compositor_interface, 5, impl, bind_compositor);
    wl_global_create(impl->display, &wl_subcompositor_interface, 1, impl,
                     bind_subcompositor);
    wl_global_create(impl->display, &wl_shm_interface, 1, impl, bind_shm);
    wl_global_create(impl->display, &zwp_linux_dmabuf_v1_interface, 3, impl,
                     bind_dmabuf);
    wl_global_create(impl->display, &wl_output_interface, 4, impl, bind_output);
    wl_global_create(impl->display, &wl_seat_interface, 7, impl, bind_seat);
    wl_global_create(impl->display, &wl_data_device_manager_interface, 3, impl, bind_ddm);
    wl_global_create(impl->display, &xdg_wm_base_interface, 5, impl, bind_wm_base);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (impl->socket_path.size() >= sizeof(addr.sun_path)) {
        close(fd);
        return false;
    }
    std::strncpy(addr.sun_path, impl->socket_path.c_str(), sizeof(addr.sun_path) - 1);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(fd, 16) != 0) {
        close(fd);
        return false;
    }
    chmod(impl->socket_path.c_str(), 0700);
    impl->listen_fd = fd;
    if (wl_display_add_socket_fd(impl->display, fd) != 0) {
        close(fd);
        impl->listen_fd = -1;
        return false;
    }

    impl->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (impl->wake_fd >= 0)
        wl_event_loop_add_fd(impl->loop, impl->wake_fd, WL_EVENT_READABLE,
                             wake_callback, impl);
    impl->callback_timer =
        wl_event_loop_add_timer(impl->loop, callback_timer_fired, impl);

    impl->running = true;
    impl->thread = std::thread([impl] {
        while (impl->running) {
            wl_event_loop_dispatch(impl->loop, 200);
            impl->drain_tasks();
            impl->client_connected = !wl_list_empty(wl_display_get_client_list(impl->display));
            wl_display_flush_clients(impl->display);
        }
    });
    return true;
}

void WaylandHost::stop() {
    Impl* impl = impl_.get();
    if (!impl->running.exchange(false)) return;
    impl->post([] {});
    if (impl->thread.joinable()) impl->thread.join();
    if (impl->callback_timer != nullptr) {
        wl_event_source_remove(impl->callback_timer);
        impl->callback_timer = nullptr;
    }
    impl->pending_callbacks.clear();
    if (impl->display) {
        wl_display_destroy_clients(impl->display);
        wl_display_destroy(impl->display);
        impl->display = nullptr;
    }
    if (impl->wake_fd >= 0) close(impl->wake_fd);
    impl->wake_fd = -1;
    if (!impl->socket_path.empty()) unlink(impl->socket_path.c_str());
}

bool WaylandHost::running() const { return impl_->running; }
std::string WaylandHost::socket_path() const { return impl_->socket_path; }
uint64_t WaylandHost::frames_presented() const { return impl_->frames; }
Stats WaylandHost::stats() const {
    std::lock_guard<std::mutex> lock(impl_->stats_mu);
    return impl_->stats;
}
bool WaylandHost::client_connected() const { return impl_->client_connected; }

void WaylandHost::set_surface_size(int width, int height, double scale,
                                   int max_fps) {
    Impl* impl = impl_.get();
    impl->post([impl, width, height, scale, max_fps] {
        impl->cfg.width = width;
        impl->cfg.height = height;
        impl->cfg.scale = std::max(0.25, scale);
        if (max_fps >= 0) impl->cfg.max_fps = max_fps;
        if (impl->cfg.max_fps == 0) flush_frame_callbacks(impl);
        for (wl_resource* output : impl->outputs) send_output_state(impl, output);
        if (impl->focus) send_toplevel_configure(impl, impl->focus);
    });
}

void WaylandHost::notify_vsync(uint64_t frame_time_ns) {
    Impl* impl = impl_.get();
    if (!impl->running) return;
    impl->post([impl, frame_time_ns] {
        const int64_t interval = impl->frame_interval_ns();
        if (interval == 0) return;
        // The frame committed before this vsync is being shown now;
        // release its callbacks and pace the next ones from here.
        flush_frame_callbacks(impl);
        int64_t deadline = static_cast<int64_t>(frame_time_ns) + interval;
        const int64_t now = now_ns();
        if (deadline <= now) deadline = now + interval;
        impl->next_callback_deadline_ns = deadline;
    });
}

void WaylandHost::set_clipboard_text(const std::string& text) {
    Impl* impl = impl_.get();
    if (!impl->running) return;
    impl->post([impl, text] {
        impl->clipboard_text = text;
        impl->clipboard_source = nullptr;
        for (wl_resource* device : impl->data_devices)
            send_selection_offer(impl, device);
        wl_display_flush_clients(impl->display);
    });
}

void WaylandHost::dispatch_touch(int action, int pointer_id, float x, float y,
                                 uint32_t time_ms) {
    Impl* impl = impl_.get();
    impl->post([impl, action, pointer_id, x, y, time_ms] {
        if (!impl->focus) return;
        // Wayland input coordinates are in surface-local units
        // (buffer pixels / wl_surface.buffer_scale), not output scale.
        const double surf_scale =
            static_cast<double>(std::max(1, impl->focus->buffer_scale));
        wl_fixed_t fx = wl_fixed_from_double(x / surf_scale);
        wl_fixed_t fy = wl_fixed_from_double(y / surf_scale);
        // Phosh (GTK3) launches apps on touch-up, when GTK3 has already
        // forgotten the touch serial, and falls back to the serial of
        // the last key press for its xdg-activation token.  With touch
        // input only that serial is 0, wlroots rejects the token, and
        // every app sits behind its splash until Phosh's ~30 s startup
        // timeout.  A key without a keysym gives it a valid serial.
        if (action == 0 && pointer_id == 0) {
            constexpr uint32_t kKeyUnknown = 240;  // evdev KEY_UNKNOWN
            for (wl_resource* kb : impl->keyboards) {
                wl_keyboard_send_key(kb, impl->next_serial(), time_ms, kKeyUnknown,
                                     WL_KEYBOARD_KEY_STATE_PRESSED);
                wl_keyboard_send_key(kb, impl->next_serial(), time_ms, kKeyUnknown,
                                     WL_KEYBOARD_KEY_STATE_RELEASED);
            }
        }
        for (wl_resource* touch : impl->touches) {
            switch (action) {
                case 0:
                    wl_touch_send_down(touch, impl->next_serial(), time_ms,
                                       impl->focus->resource, pointer_id, fx, fy);
                    break;
                case 1:
                    wl_touch_send_motion(touch, time_ms, pointer_id, fx, fy);
                    break;
                case 2:
                    wl_touch_send_up(touch, impl->next_serial(), time_ms, pointer_id);
                    break;
                default:
                    wl_touch_send_cancel(touch);
                    break;
            }
            wl_touch_send_frame(touch);
        }
    });
}

void WaylandHost::dispatch_key(int linux_keycode, bool pressed, uint32_t time_ms) {
    Impl* impl = impl_.get();
    impl->post([impl, linux_keycode, pressed, time_ms] {
        // evdev KEY_* -> xkb modifier mask (default evdev keymap order).
        uint32_t mod = 0;
        switch (linux_keycode) {
            case 42: case 54: mod = 1u << 0; break;    // Shift
            case 29: case 97: mod = 1u << 2; break;    // Control
            case 56: case 100: mod = 1u << 3; break;   // Alt
            case 125: case 126: mod = 1u << 6; break;  // Super
            default: break;
        }
        if (mod) {
            if (pressed) impl->mods_depressed |= mod;
            else impl->mods_depressed &= ~mod;
        }
        // wl_keyboard.key carries the evdev code unchanged; clients add
        // the offset of 8 themselves to get the xkb keycode.
        const uint32_t wayland_key = static_cast<uint32_t>(linux_keycode);
        for (wl_resource* kb : impl->keyboards) {
            wl_keyboard_send_key(kb, impl->next_serial(), time_ms, wayland_key,
                                 pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
                                         : WL_KEYBOARD_KEY_STATE_RELEASED);
            if (mod)
                wl_keyboard_send_modifiers(kb, impl->next_serial(),
                                           impl->mods_depressed, 0, 0, 0);
        }
    });
}

void WaylandHost::dispatch_pointer(float x, float y, int button, bool pressed,
                                   uint32_t time_ms) {
    Impl* impl = impl_.get();
    impl->post([impl, x, y, button, pressed, time_ms] {
        if (!impl->focus) return;
        // Wayland input coordinates are in surface-local units
        // (buffer pixels / wl_surface.buffer_scale), not output scale.
        const double surf_scale =
            static_cast<double>(std::max(1, impl->focus->buffer_scale));
        wl_fixed_t fx = wl_fixed_from_double(x / surf_scale);
        wl_fixed_t fy = wl_fixed_from_double(y / surf_scale);
        for (wl_resource* pointer : impl->pointers) {
            wl_pointer_send_enter(pointer, impl->next_serial(), impl->focus->resource,
                                  fx, fy);
            wl_pointer_send_motion(pointer, time_ms, fx, fy);
            if (button != 0)
                wl_pointer_send_button(pointer, impl->next_serial(), time_ms,
                                       static_cast<uint32_t>(button),
                                       pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                               : WL_POINTER_BUTTON_STATE_RELEASED);
            if (wl_resource_get_version(pointer) >= 5) wl_pointer_send_frame(pointer);
        }
    });
}

void WaylandHost::dispatch_pointer_axis(double horizontal, double vertical,
                                        uint32_t time_ms) {
    Impl* impl = impl_.get();
    impl->post([impl, horizontal, vertical, time_ms] {
        for (wl_resource* pointer : impl->pointers) {
            if (vertical != 0) {
                wl_pointer_send_axis(pointer, time_ms,
                                     WL_POINTER_AXIS_VERTICAL_SCROLL,
                                     wl_fixed_from_double(vertical));
            }
            if (horizontal != 0) {
                wl_pointer_send_axis(pointer, time_ms,
                                     WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                     wl_fixed_from_double(horizontal));
            }
            if (wl_resource_get_version(pointer) >= 5)
                wl_pointer_send_frame(pointer);
        }
    });
}

}  // namespace parch::host
