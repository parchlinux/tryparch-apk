/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Smoke client for the tryparch Wayland host: binds the globals phoc
 * needs, creates an xdg toplevel, and commits gradient wl_shm frames
 * until the host has presented enough of them. Exits 0 on success. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "linux-dmabuf-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

static struct wl_compositor* compositor;
static struct wl_shm* shm;
static struct xdg_wm_base* wm_base;
static struct wl_seat* seat;
static struct wl_output* output;
static struct zwp_linux_dmabuf_v1* dmabuf;
static struct wl_data_device_manager* data_device_manager;
static struct wl_data_device* data_device;
static struct wl_data_source* data_source;

static void data_source_target(void* data, struct wl_data_source* source,
                               const char* mime) {
    (void)data; (void)source; (void)mime;
}
static void data_source_send(void* data, struct wl_data_source* source,
                             const char* mime, int32_t fd) {
    (void)data; (void)source; (void)mime;
    const char* text = "tryparch-clipboard";
    ssize_t ignored = write(fd, text, strlen(text));
    (void)ignored;
    close(fd);
}
static void data_source_cancelled(void* data, struct wl_data_source* source) {
    (void)data; (void)source;
}
static void data_source_dnd_drop(void* data, struct wl_data_source* source) {
    (void)data; (void)source;
}
static void data_source_dnd_finished(void* data,
                                     struct wl_data_source* source) {
    (void)data; (void)source;
}
static void data_source_action(void* data, struct wl_data_source* source,
                               uint32_t action) {
    (void)data; (void)source; (void)action;
}
static const struct wl_data_source_listener data_source_listener = {
    data_source_target, data_source_send, data_source_cancelled,
    data_source_dnd_drop, data_source_dnd_finished, data_source_action,
};
static struct wl_surface* surface;
static struct xdg_surface* xdg_surface;
static struct xdg_toplevel* toplevel;
static int width = 360, height = 720;
static int frames_done = 0;
static int frames_committed = 0;
static int frames_wanted = 30;
static int configured = 0;
static int saw_xbgr = 0;
static int saw_abgr = 0;

static void shm_format(void* data, struct wl_shm* shm_, uint32_t format) {
    (void)data; (void)shm_;
    if (format == WL_SHM_FORMAT_XBGR8888) saw_xbgr = 1;
    if (format == WL_SHM_FORMAT_ABGR8888) saw_abgr = 1;
}
static const struct wl_shm_listener shm_listener = {shm_format};

static void registry_global(void* data, struct wl_registry* registry, uint32_t name,
                            const char* interface, uint32_t version) {
    (void)data;
    if (!strcmp(interface, wl_compositor_interface.name))
        compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
                                      version < 5 ? version : 5);
    else if (!strcmp(interface, wl_shm_interface.name))
        shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    else if (!strcmp(interface, xdg_wm_base_interface.name))
        wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface,
                                   version < 5 ? version : 5);
    else if (!strcmp(interface, wl_seat_interface.name))
        seat = wl_registry_bind(registry, name, &wl_seat_interface,
                                version < 7 ? version : 7);
    else if (!strcmp(interface, zwp_linux_dmabuf_v1_interface.name))
        dmabuf = wl_registry_bind(registry, name,
                                  &zwp_linux_dmabuf_v1_interface,
                                  version < 3 ? version : 3);
    else if (!strcmp(interface, wl_data_device_manager_interface.name))
        data_device_manager = wl_registry_bind(
            registry, name, &wl_data_device_manager_interface,
            version < 3 ? version : 3);
    else if (!strcmp(interface, wl_output_interface.name))
        output = wl_registry_bind(registry, name, &wl_output_interface,
                                  version < 4 ? version : 4);
}
static void registry_remove(void* data, struct wl_registry* registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}
static const struct wl_registry_listener registry_listener = {registry_global,
                                                              registry_remove};

static void wm_base_ping(void* data, struct xdg_wm_base* base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener wm_base_listener = {wm_base_ping};

static void draw_frame(void);

static void frame_done(void* data, struct wl_callback* cb, uint32_t time) {
    (void)data; (void)time;
    wl_callback_destroy(cb);
    frames_done++;
    if (frames_done < frames_wanted) draw_frame();
}
static const struct wl_callback_listener frame_listener = {frame_done};

static void draw_frame(void) {
    int stride = width * 4;
    int size = stride * height;
    int fd = memfd_create("smoke-frame", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) != 0) { perror("memfd"); exit(1); }
    uint32_t* pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) { perror("mmap"); exit(1); }
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++) {
            uint8_t r = (uint8_t)(x * 255 / width);
            uint8_t g = (uint8_t)(y * 255 / height);
            uint8_t b = (uint8_t)((frames_done * 8) & 0xff);
            // ABGR8888 word: A<<24 | B<<16 | G<<8 | R (bytes R,G,B,A).
            pixels[y * width + x] = 0xff000000u | (b << 16) | (g << 8) | r;
        }
    struct wl_buffer* buffer;
    if (dmabuf && frames_done >= frames_wanted - 5) {
        // Last frames go through zwp_linux_dmabuf_v1 (memfd-backed,
        // linear modifier, ABGR fourcc) like a Venus/Zink export.
        struct zwp_linux_buffer_params_v1* params =
            zwp_linux_dmabuf_v1_create_params(dmabuf);
        zwp_linux_buffer_params_v1_add(params, fd, 0, 0, stride, 0, 0);
        buffer = zwp_linux_buffer_params_v1_create_immed(
            params, width, height, 0x34324241u /* AB24 */, 0);
        zwp_linux_buffer_params_v1_destroy(params);
    } else {
        struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, size);
        buffer = wl_shm_pool_create_buffer(
            pool, 0, width, height, stride, WL_SHM_FORMAT_ABGR8888);
        wl_shm_pool_destroy(pool);
    }
    close(fd);
    munmap(pixels, size);

    struct wl_callback* cb = wl_surface_frame(surface);
    wl_callback_add_listener(cb, &frame_listener, NULL);
    wl_surface_attach(surface, buffer, 0, 0);
    // Two partial damage rects; the host must union them to
    // (10,20,240,330) and the presenter backbuffer keeps the rest.
    wl_surface_damage_buffer(surface, 10, 20, 100, 50);
    wl_surface_damage_buffer(surface, 200, 300, 50, 50);
    wl_surface_commit(surface);
    frames_committed++;
    wl_buffer_destroy(buffer);
}

static void xdg_surface_configure(void* data, struct xdg_surface* xs, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(xs, serial);
    if (!configured) {
        configured = 1;
        draw_frame();
    }
}
static const struct xdg_surface_listener xdg_surface_listener = {xdg_surface_configure};

static void toplevel_configure(void* data, struct xdg_toplevel* tl, int32_t w, int32_t h,
                               struct wl_array* states) {
    (void)data; (void)tl; (void)states;
    if (w > 0) width = w;
    if (h > 0) height = h;
    printf("toplevel configure %dx%d\n", width, height);
}
static void toplevel_close(void* data, struct xdg_toplevel* tl) {
    (void)data; (void)tl;
    frames_done = frames_wanted;
}
static void toplevel_configure_bounds(void* data, struct xdg_toplevel* tl, int32_t w,
                                      int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void toplevel_wm_capabilities(void* data, struct xdg_toplevel* tl,
                                     struct wl_array* caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener toplevel_listener = {
    toplevel_configure, toplevel_close, toplevel_configure_bounds,
    toplevel_wm_capabilities,
};

int main(int argc, char** argv) {
    if (argc > 1) frames_wanted = atoi(argv[1]);
    struct wl_display* display = wl_display_connect(NULL);
    if (!display) {
        fprintf(stderr, "cannot connect to Wayland display %s\n",
                getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "(default)");
        return 1;
    }
    struct wl_registry* registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    if (shm) wl_shm_add_listener(shm, &shm_listener, NULL);
    wl_display_roundtrip(display);
    if (!saw_xbgr || !saw_abgr) {
        fprintf(stderr, "host did not advertise XBGR/ABGR8888 (xbgr=%d abgr=%d)\n",
                saw_xbgr, saw_abgr);
        return 1;
    }
    if (!compositor || !shm || !wm_base || !seat || !output || !dmabuf) {
        fprintf(stderr, "missing globals compositor=%p shm=%p xdg=%p seat=%p output=%p dmabuf=%p\n",
                (void*)compositor, (void*)shm, (void*)wm_base, (void*)seat,
                (void*)output, (void*)dmabuf);
        return 1;
    }
    xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
    surface = wl_compositor_create_surface(compositor);
    xdg_surface = xdg_wm_base_get_xdg_surface(wm_base, surface);
    xdg_surface_add_listener(xdg_surface, &xdg_surface_listener, NULL);
    toplevel = xdg_surface_get_toplevel(xdg_surface);
    xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
    xdg_toplevel_set_title(toplevel, "tryparch smoke client");
    xdg_toplevel_set_app_id(toplevel, "com.parchlinux.tryparch.smoke");
    xdg_toplevel_set_maximized(toplevel);
    wl_surface_commit(surface);
    if (data_device_manager && seat) {
        data_device =
            wl_data_device_manager_get_data_device(data_device_manager, seat);
        data_source =
            wl_data_device_manager_create_data_source(data_device_manager);
        wl_data_source_add_listener(data_source, &data_source_listener, NULL);
        wl_data_source_offer(data_source, "text/plain;charset=utf-8");
        wl_data_device_set_selection(data_device, data_source, 1);
    }

    while (frames_done < frames_wanted) {
        if (wl_display_dispatch(display) < 0) {
            // The host exits after the final committed frame, which
            // can close the display before that frame's callback is
            // delivered.  That is success, not a dispatch failure.
            if (frames_committed >= frames_wanted) break;
            fprintf(stderr, "display dispatch failed\n");
            return 1;
        }
    }
    printf("SMOKE_CLIENT_OK frames=%d\n", frames_done);
    wl_display_disconnect(display);
    return 0;
}
