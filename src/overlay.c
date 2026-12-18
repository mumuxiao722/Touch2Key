/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "overlay.h"
#include "probe.h"
#include "render.h"
#include "util.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

#define OVL_MAX_BUFS 8

struct shm_buf {
    struct t2k_overlay *ov;
    struct wl_buffer *buffer;
    void *data;
    size_t size;
    int w, h;
    int slot;
};

static void free_buf(struct shm_buf *b)
{
    if (!b) return;
    if (b->buffer) wl_buffer_destroy(b->buffer);
    if (b->data) munmap(b->data, b->size);
    if (b->ov && b->slot >= 0 && b->slot < OVL_MAX_BUFS && b->ov->bufs[b->slot] == b)
        b->ov->bufs[b->slot] = NULL;
    free(b);
}

static void buf_release(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    struct shm_buf *b = data;
    free_buf(b);
}

static const struct wl_buffer_listener buf_listener = {
    .release = buf_release,
};

static void destroy_buffers(struct t2k_overlay *ov)
{
    for (int i = 0; i < OVL_MAX_BUFS; i++) {
        if (ov->bufs[i]) free_buf(ov->bufs[i]);
    }
}

/* A fresh wl_buffer is created for every rendered frame. gamescope's
 * layer-shell external overlay path can keep stale buffer content when a
 * recycled wl_shm buffer object is re-attached; creating a new buffer object
 * (and freeing it on wl_buffer.release) guarantees updated frames render. */
static struct shm_buf *create_buffer(struct t2k_overlay *ov, int w, int h)
{
    int stride = w * 4;
    size_t size = (size_t)stride * (size_t)h;
    int slot = -1;
    for (int i = 0; i < OVL_MAX_BUFS; i++) {
        if (!ov->bufs[i]) { slot = i; break; }
    }
    if (slot < 0) return NULL;
    int fd = memfd_create("touch2key-overlay", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return NULL; }
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    struct wl_shm_pool *pool = wl_shm_create_pool((struct wl_shm *)ov->shm, fd, (int32_t)size);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (!buffer) { munmap(data, size); return NULL; }
    struct shm_buf *b = calloc(1, sizeof(*b));
    if (!b) { wl_buffer_destroy(buffer); munmap(data, size); return NULL; }
    b->ov = ov;
    b->buffer = buffer;
    b->data = data;
    b->size = size;
    b->w = w;
    b->h = h;
    b->slot = slot;
    wl_buffer_add_listener(buffer, &buf_listener, b);
    ov->bufs[slot] = b;
    return b;
}

static double native_to_surface_x(const struct t2k_overlay *ov, double x)
{
    if (ov->width <= 0 || ov->surface_w <= 0) return x;
    return x * (double)ov->surface_w / (double)ov->width;
}

static double native_to_surface_y(const struct t2k_overlay *ov, double y)
{
    if (ov->height <= 0 || ov->surface_h <= 0) return y;
    return y * (double)ov->surface_h / (double)ov->height;
}

static double surface_to_native_x(const struct t2k_overlay *ov, double x)
{
    if (ov->width <= 0 || ov->surface_w <= 0) return x;
    return x * (double)ov->width / (double)ov->surface_w;
}

static double surface_to_native_y(const struct t2k_overlay *ov, double y)
{
    if (ov->height <= 0 || ov->surface_h <= 0) return y;
    return y * (double)ov->height / (double)ov->surface_h;
}

static void resolve_native_canvas(int surface_w, int surface_h,
                                  bool have_viewporter, int *native_w,
                                  int *native_h)
{
    int nw = surface_w, nh = surface_h;
    struct t2k_output_info oi;
    if (surface_w > 0 && surface_h > 0 &&
        t2k_query_output_info(NULL, &oi) == 0 &&
        oi.mode_w >= 320 && oi.mode_h >= 240) {
        double mode_aspect = (double)oi.mode_w / (double)oi.mode_h;
        double surf_aspect = (double)surface_w / (double)surface_h;
        if (fabs(mode_aspect - surf_aspect) < 0.03) {
            nw = oi.mode_w;
            nh = oi.mode_h;
        } else {
            T2K_WARN("overlay: output mode %dx%d aspect differs from layer surface %dx%d; using logical size",
                     oi.mode_w, oi.mode_h, surface_w, surface_h);
        }
    }
    if ((nw != surface_w || nh != surface_h) && !have_viewporter) {
        T2K_WARN("overlay: wp_viewporter unavailable; cannot map %dx%d native canvas onto %dx%d logical surface; using logical size",
                 nw, nh, surface_w, surface_h);
        nw = surface_w;
        nh = surface_h;
    }
    *native_w = nw;
    *native_h = nh;
}

static void apply_input_region(struct t2k_overlay *ov, const struct t2k_snap *snap)
{
    if (!ov->compositor || !ov->surface || ov->width <= 0 || ov->height <= 0 ||
        ov->surface_w <= 0 || ov->surface_h <= 0)
        return;
    struct wl_region *region = wl_compositor_create_region((struct wl_compositor *)ov->compositor);
    if (!region) return;
    bool full_region = (ov->cfg->touch_mode == T2K_TOUCHPAD) || ov->forward_touch;
    if (full_region) {
        wl_region_add(region, 0, 0, ov->surface_w, ov->surface_h);
    } else {
        for (int i = 0; i < snap->n_controls; i++) {
            const struct t2k_snap_ctl *sc = &snap->ctls[i];
            if (sc->layer_idx < 0 || sc->layer_idx >= snap->n_layers) continue;
            if (!snap->layer_visible[sc->layer_idx]) continue;
            double x0d = native_to_surface_x(ov, sc->rx);
            double y0d = native_to_surface_y(ov, sc->ry);
            double x1d = native_to_surface_x(ov, sc->rx + sc->rw);
            double y1d = native_to_surface_y(ov, sc->ry + sc->rh);
            int x0 = (int)floor(x0d), y0 = (int)floor(y0d);
            int x1 = (int)ceil(x1d), y1 = (int)ceil(y1d);
            if (x1 > x0 && y1 > y0) wl_region_add(region, x0, y0, x1 - x0, y1 - y0);
        }
    }
    if (ov->pointer_hole_active) {
        double lx = native_to_surface_x(ov, ov->pointer_hole_x);
        double ly = native_to_surface_y(ov, ov->pointer_hole_y);
        int hx = (int)floor(lx);
        int hy = (int)floor(ly);
        if (hx < 0) hx = 0;
        if (hy < 0) hy = 0;
        if (hx >= ov->surface_w) hx = ov->surface_w - 1;
        if (hy >= ov->surface_h) hy = ov->surface_h - 1;
        /* 3x3 logical-pixel hole tolerates fractional cursor coordinates
         * from normalized virtual-pointer absolute motion.  Keep this hole
         * even over a control so virtual-pointer clicks reach the game. */
        wl_region_subtract(region, hx - 1, hy - 1, 3, 3);
    }
    if (ov->forward_touch) {
        for (int i = 0; i < 16; i++) {
            if (!ov->passthrough_holes[i].active) continue;
            double lx = native_to_surface_x(ov, ov->passthrough_holes[i].x);
            double ly = native_to_surface_y(ov, ov->passthrough_holes[i].y);
            int hx = (int)floor(lx);
            int hy = (int)floor(ly);
            if (hx < 0) hx = 0;
            if (hy < 0) hy = 0;
            if (hx >= ov->surface_w) hx = ov->surface_w - 1;
            if (hy >= ov->surface_h) hy = ov->surface_h - 1;
            wl_region_subtract(region, hx - 2, hy - 2, 5, 5);
        }
    }
    wl_surface_set_input_region((struct wl_surface *)ov->surface, region);
    wl_region_destroy(region);
}

static void render_now(struct t2k_overlay *ov);

static void ls_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                         uint32_t serial, uint32_t width, uint32_t height)
{
    struct t2k_overlay *ov = data;
    if (width == 0 || height == 0) {
        if (ov->surface_w > 0 && ov->surface_h > 0) {
            width = (uint32_t)ov->surface_w;
            height = (uint32_t)ov->surface_h;
        } else {
            width = width ? width : 1280;
            height = height ? height : 720;
        }
    }
    int old_w = ov->width, old_h = ov->height;
    ov->surface_w = (int)width;
    ov->surface_h = (int)height;
    int nw = ov->surface_w, nh = ov->surface_h;
    resolve_native_canvas(ov->surface_w, ov->surface_h, ov->viewport != NULL, &nw, &nh);
    bool resized = (nw != old_w || nh != old_h);
    if (resized) {
        destroy_buffers(ov);
        ov->width = nw;
        ov->height = nh;
        t2k_state_set_screen(ov->state, ov->cfg, ov->width, ov->height);
    }
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    bool first = !ov->configured;
    ov->configured = true;
    render_now(ov);
    if (first) {
        T2K_INFO("overlay READY %dx%d native pixels (logical surface %dx%d, viewporter=%d)",
                 ov->width, ov->height, ov->surface_w, ov->surface_h,
                 ov->viewport ? 1 : 0);
        printf("OVERLAY_READY %dx%d\n", ov->width, ov->height);
        fflush(stdout);
    } else {
        T2K_INFO("overlay resized %dx%d native pixels (logical surface %dx%d)",
                 ov->width, ov->height, ov->surface_w, ov->surface_h);
    }
}

static void ls_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
    (void)ls;
    struct t2k_overlay *ov = data;
    T2K_WARN("overlay surface closed by compositor");
    ov->closed = true;
}

static const struct zwlr_layer_surface_v1_listener ls_listener = {
    .configure = ls_configure,
    .closed = ls_closed,
};

static const struct wl_seat_listener seat_listener;

struct ovl_seat_ctx {
    struct t2k_overlay *ov;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_touch *touch;
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version)
{
    struct t2k_overlay *ov = data;
    if (strcmp(iface, "wl_compositor") == 0 && !ov->compositor) {
        ov->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, "wl_subcompositor") == 0 && !ov->subcompositor) {
        ov->subcompositor = wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
    } else if (strcmp(iface, "wl_shm") == 0 && !ov->shm) {
        ov->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, "wp_viewporter") == 0 && !ov->viewporter) {
        ov->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    } else if (strcmp(iface, "zwlr_layer_shell_v1") == 0 && !ov->layer_shell) {
        ov->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, "wl_seat") == 0 &&
               ov->n_seat_ctx < (int)(sizeof(ov->seat_ctx) / sizeof(ov->seat_ctx[0]))) {
        struct wl_seat *seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                                version < 4 ? version : 4);
        if (seat) {
            struct ovl_seat_ctx *ctx = calloc(1, sizeof(*ctx));
            if (ctx) {
                ctx->ov = ov;
                ctx->seat = seat;
                ov->seat_ctx[ov->n_seat_ctx++] = ctx;
                wl_seat_add_listener(seat, &seat_listener, ctx);
            } else {
                wl_seat_destroy(seat);
            }
        }
    } else if (strcmp(iface, "zwlr_virtual_pointer_manager_v1") == 0 && !ov->vpointer_manager) {
        ov->vpointer_manager = wl_registry_bind(reg, name, &zwlr_virtual_pointer_manager_v1_interface,
                                                version < 2 ? version : 2);
    }
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

static bool touch_recent(const struct t2k_overlay *ov)
{
    if (!ov) return false;
    if (ov->active_touch_count > 0) return true;
    return ov->last_touch_ms != 0 &&
           t2k_mono_ms() < ov->last_touch_ms + 150;
}

static void touch_down(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time,
                       struct wl_surface *surface, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    (void)touch; (void)serial; (void)time; (void)surface;
    struct t2k_overlay *ov = data;
    ov->ext_pointer_active = false;
    ov->last_touch_ms = t2k_mono_ms();
    ov->active_touch_count++;
    if (ov->touch_cb.down)
        ov->touch_cb.down(ov->touch_cb.ud, id,
                          surface_to_native_x(ov, wl_fixed_to_double(x)),
                          surface_to_native_y(ov, wl_fixed_to_double(y)));
}

static void touch_up(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time, int32_t id)
{
    (void)touch; (void)serial; (void)time;
    struct t2k_overlay *ov = data;
    ov->ext_pointer_active = false;
    ov->last_touch_ms = t2k_mono_ms();
    if (ov->active_touch_count > 0) ov->active_touch_count--;
    if (ov->touch_cb.up) ov->touch_cb.up(ov->touch_cb.ud, id);
}

static void touch_motion(void *data, struct wl_touch *touch, uint32_t time, int32_t id,
                         wl_fixed_t x, wl_fixed_t y)
{
    (void)touch; (void)time;
    struct t2k_overlay *ov = data;
    ov->ext_pointer_active = false;
    ov->last_touch_ms = t2k_mono_ms();
    if (ov->touch_cb.move)
        ov->touch_cb.move(ov->touch_cb.ud, id,
                          surface_to_native_x(ov, wl_fixed_to_double(x)),
                          surface_to_native_y(ov, wl_fixed_to_double(y)));
}

static void touch_frame(void *data, struct wl_touch *touch)
{
    (void)touch;
    struct t2k_overlay *ov = data;
    if (ov->touch_cb.frame) ov->touch_cb.frame(ov->touch_cb.ud);
}

static void touch_cancel(void *data, struct wl_touch *touch)
{
    (void)touch;
    struct t2k_overlay *ov = data;
    ov->ext_pointer_active = false;
    ov->last_touch_ms = t2k_mono_ms();
    ov->active_touch_count = 0;
    if (ov->touch_cb.cancel) ov->touch_cb.cancel(ov->touch_cb.ud);
}

static const struct wl_touch_listener touch_listener = {
    .down = touch_down,
    .up = touch_up,
    .motion = touch_motion,
    .frame = touch_frame,
    .cancel = touch_cancel,
};

static void bridge_external_pointer(struct t2k_overlay *ov, double nx, double ny)
{
    if (!ov || !ov->configured || ov->width <= 0 || ov->height <= 0) return;
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    if (nx > ov->width - 1) nx = ov->width - 1;
    if (ny > ov->height - 1) ny = ov->height - 1;
    ov->last_ptr_x = nx;
    ov->last_ptr_y = ny;
    ov->have_ptr_pos = true;
    ov->ext_pointer_active = true;
    if (!ov->vpointer) return;
    /* Re-anchor the input-region hole to the real pointer and make the
     * compositor re-hit-test underneath it via the virtual pointer.  Both
     * requests go over this same wl_display connection, so the surface
     * commit (new hole) is processed before the synthetic motion. */
    t2k_overlay_set_pointer_hole(ov, true, nx, ny);
    t2k_overlay_vpointer_motion_absolute(ov, nx, ny);
}

static bool vptr_event_is_self(const struct t2k_overlay *ov, double nx, double ny)
{
    if (!ov || !ov->vptr_expected_valid) return false;
    uint64_t now = t2k_mono_ms();
    if (now > ov->last_vptr_ms + 150) return false;
    return fabs(nx - ov->vptr_expected_x) <= 4.0 &&
           fabs(ny - ov->vptr_expected_y) <= 4.0;
}

static void note_vptr_target(struct t2k_overlay *ov, double x, double y)
{
    if (!ov) return;
    ov->vptr_expected_x = x;
    ov->vptr_expected_y = y;
    ov->vptr_expected_valid = true;
    ov->last_vptr_ms = t2k_mono_ms();
}

static void ov_ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y)
{
    (void)p; (void)serial; (void)surface;
    struct t2k_overlay *ov = data;
    double nx = surface_to_native_x(ov, wl_fixed_to_double(x));
    double ny = surface_to_native_y(ov, wl_fixed_to_double(y));
    if (touch_recent(ov)) {
        if (ov->touch_probe_mode) {
            ov->touch_probe_x = nx;
            ov->touch_probe_y = ny;
            ov->touch_probe_pending = true;
            return;
        }
        if (vptr_event_is_self(ov, nx, ny)) return;
        /* External mouse entered/remained over overlay while a touch control
         * (e.g. joystick) is held: record it so subsequent motion/buttons are
         * bridged instead of being dropped for the whole touch duration. */
        ov->pointer_on_overlay = true;
        ov->last_ptr_x = nx;
        ov->last_ptr_y = ny;
        ov->have_ptr_pos = true;
        return;
    }
    ov->pointer_on_overlay = true;
    /* Record the host pointer position, but do not warp/hole-move yet: the
     * initial enter happens at session startup (often at the desktop corner)
     * and must not pull the initial cursor away from the screen center.
     * Actual external pointer motion/buttons will bridge it. */
    ov->last_ptr_x = nx;
    ov->last_ptr_y = ny;
    ov->have_ptr_pos = true;
}
static void ov_ptr_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *surface)
{
    (void)p; (void)serial; (void)surface;
    ((struct t2k_overlay *)data)->pointer_on_overlay = false;
}
static void ov_ptr_motion(void *data, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
    (void)p; (void)t;
    struct t2k_overlay *ov = data;
    double nx = surface_to_native_x(ov, wl_fixed_to_double(x));
    double ny = surface_to_native_y(ov, wl_fixed_to_double(y));
    if (touch_recent(ov)) {
        if (ov->touch_probe_mode) {
            ov->touch_probe_x = nx;
            ov->touch_probe_y = ny;
            ov->touch_probe_pending = true;
            return;
        }
        if (vptr_event_is_self(ov, nx, ny)) return;
    }
    bridge_external_pointer(ov, nx, ny);
}
static void ov_ptr_button(void *data, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t st)
{
    (void)p; (void)s; (void)t;
    struct t2k_overlay *ov = data;
    if (touch_recent(ov) && ov->touch_probe_mode) return;
    if (!ov->vpointer) return;
    if (ov->have_ptr_pos)
        bridge_external_pointer(ov, ov->last_ptr_x, ov->last_ptr_y);
    t2k_overlay_vpointer_button(ov, b, st == WL_POINTER_BUTTON_STATE_PRESSED);
}
static void ov_ptr_axis(void *data, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v)
{
    (void)p; (void)t;
    struct t2k_overlay *ov = data;
    if (touch_recent(ov) && ov->touch_probe_mode) return;
    if (!ov->vpointer) return;
    if (ov->have_ptr_pos)
        bridge_external_pointer(ov, ov->last_ptr_x, ov->last_ptr_y);
    t2k_overlay_vpointer_axis(ov, a, wl_fixed_to_double(v));
}
static void ov_ptr_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void ov_ptr_axis_source(void *data, struct wl_pointer *p, uint32_t a) { (void)data; (void)p; (void)a; }
static void ov_ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)data; (void)p; (void)t; (void)a; }
static void ov_ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t a, int32_t v) { (void)data; (void)p; (void)a; (void)v; }
static const struct wl_pointer_listener ov_ptr_listener = {
    .enter = ov_ptr_enter, .leave = ov_ptr_leave, .motion = ov_ptr_motion, .button = ov_ptr_button,
    .axis = ov_ptr_axis, .frame = ov_ptr_frame, .axis_source = ov_ptr_axis_source,
    .axis_stop = ov_ptr_axis_stop, .axis_discrete = ov_ptr_axis_discrete,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    struct ovl_seat_ctx *ctx = data;
    struct t2k_overlay *ov = ctx->ov;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !ctx->pointer) {
        ctx->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(ctx->pointer, &ov_ptr_listener, ov);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && ctx->pointer) {
        wl_pointer_destroy(ctx->pointer);
        ctx->pointer = NULL;
    }
    bool want_touch = (caps & WL_SEAT_CAPABILITY_TOUCH) != 0;
    if (want_touch && ov->forward_touch && (caps & WL_SEAT_CAPABILITY_POINTER))
        want_touch = false;
    if (want_touch && !ctx->touch) {
        ctx->touch = wl_seat_get_touch(seat);
        wl_touch_add_listener(ctx->touch, &touch_listener, ov);
        T2K_INFO("overlay: wl_touch input ready");
    } else if (!want_touch && ctx->touch) {
        wl_touch_destroy(ctx->touch);
        ctx->touch = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

static void destroy_soft_cursor(struct t2k_overlay *ov)
{
    if (ov->soft_sub) {
        wl_subsurface_destroy((struct wl_subsurface *)ov->soft_sub);
        ov->soft_sub = NULL;
    }
    if (ov->soft_surface) {
        wl_surface_destroy((struct wl_surface *)ov->soft_surface);
        ov->soft_surface = NULL;
    }
    if (ov->soft_buffer) {
        wl_buffer_destroy((struct wl_buffer *)ov->soft_buffer);
        ov->soft_buffer = NULL;
    }
    if (ov->soft_data && ov->soft_size) {
        munmap(ov->soft_data, ov->soft_size);
        ov->soft_data = NULL;
        ov->soft_size = 0;
    }
    ov->soft_cursor_mapped = false;
}

static uint32_t xcur_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void gsettings_get_line(const char *key, char *out, size_t outlen)
{
    out[0] = '\0';
    char cmd[256];
    snprintf(cmd, sizeof(cmd),
             "gsettings get org.gnome.desktop.interface %s 2>/dev/null", key);
    FILE *f = popen(cmd, "r");
    if (!f) return;
    if (fgets(out, (int)outlen, f)) {
        out[strcspn(out, "\r\n")] = '\0';
        size_t n = strlen(out);
        if (n >= 2 && out[0] == '\'' && out[n - 1] == '\'') {
            memmove(out, out + 1, n - 2);
            out[n - 2] = '\0';
        }
    }
    pclose(f);
}

static bool load_system_left_ptr(unsigned char **out, int *w, int *h,
                                 int *hx, int *hy, size_t *out_size)
{
    char theme[64] = "";
    const char *env_theme = getenv("XCURSOR_THEME");
    if (env_theme && *env_theme) snprintf(theme, sizeof(theme), "%s", env_theme);
    else gsettings_get_line("cursor-theme", theme, sizeof(theme));
    if (!theme[0]) snprintf(theme, sizeof(theme), "Adwaita");

    int want_size = 24;
    const char *env_size = getenv("XCURSOR_SIZE");
    if (env_size && atoi(env_size) > 0) want_size = atoi(env_size);
    else {
        char szbuf[32];
        gsettings_get_line("cursor-size", szbuf, sizeof(szbuf));
        if (atoi(szbuf) > 0) want_size = atoi(szbuf);
    }
    /* When the nested compositor runs at native physical pixel scale, its
     * logical cursor size must be multiplied by the host scale factor so the
     * cursor keeps the system's physical size. */
    const char *cscale_env = getenv("T2K_CURSOR_SCALE");
    if (cscale_env && *cscale_env) {
        double cs = atof(cscale_env);
        if (cs > 0.01 && cs < 16.0) {
            int scaled = (int)lround((double)want_size * cs);
            if (scaled > 0 && scaled <= 512) want_size = scaled;
        }
    }

    const char *home = getenv("HOME");
    if (!home) home = "";
    char paths[32][512];
    int np = 0;
    snprintf(paths[np++], sizeof(paths[0]), "%s/.local/share/icons/%s/cursors/left_ptr", home, theme);
    snprintf(paths[np++], sizeof(paths[0]), "%s/.icons/%s/cursors/left_ptr", home, theme);
    snprintf(paths[np++], sizeof(paths[0]), "/usr/share/icons/%s/cursors/left_ptr", theme);
    snprintf(paths[np++], sizeof(paths[0]), "%s/.local/share/icons/%s/cursors/default", home, theme);
    snprintf(paths[np++], sizeof(paths[0]), "%s/.icons/%s/cursors/default", home, theme);
    snprintf(paths[np++], sizeof(paths[0]), "/usr/share/icons/%s/cursors/default", theme);
    const char *xpath = getenv("XCURSOR_PATH");
    if (xpath && *xpath) {
        const char *p = xpath;
        while (*p && np < 28) {
            const char *colon = strchr(p, ':');
            size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
            if (dlen > 0 && dlen < 300) {
                char dir[320];
                memcpy(dir, p, dlen);
                dir[dlen] = '\0';
                snprintf(paths[np++], sizeof(paths[0]), "%s/%s/cursors/left_ptr", dir, theme);
                snprintf(paths[np++], sizeof(paths[0]), "%s/%s/cursors/default", dir, theme);
            }
            if (!colon) break;
            p = colon + 1;
        }
    }
    if (strcasecmp(theme, "Adwaita") != 0 && np < 31) {
        snprintf(paths[np++], sizeof(paths[0]), "/usr/share/icons/Adwaita/cursors/left_ptr");
    }

    unsigned char *data = NULL;
    size_t len = 0;
    const char *used_path = NULL;
    for (int k = 0; k < np && !data; k++) {
        int fd = open(paths[k], O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        struct stat st;
        if (fstat(fd, &st) < 0 || st.st_size < 16 || st.st_size > 4 * 1024 * 1024) {
            close(fd);
            continue;
        }
        len = (size_t)st.st_size;
        data = malloc(len);
        if (!data) { close(fd); continue; }
        size_t got = 0;
        while (got < len) {
            ssize_t n = read(fd, data + got, len - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        close(fd);
        if (got != len || memcmp(data, "Xcur", 4) != 0) {
            free(data);
            data = NULL;
        } else {
            used_path = paths[k];
        }
    }
    (void)used_path;
    if (!data) return false;
    uint32_t hlen = xcur_u32(data + 4);
    uint32_t ntoc = xcur_u32(data + 12);
    if (hlen < 16 || hlen + (uint64_t)ntoc * 12 > len) { free(data); return false; }
    uint32_t best_pos = 0, best_diff = 0xffffffffu;
    for (uint32_t i = 0; i < ntoc; i++) {
        const unsigned char *e = data + hlen + (size_t)i * 12;
        uint32_t type = xcur_u32(e);
        uint32_t subtype = xcur_u32(e + 4);
        uint32_t pos = xcur_u32(e + 8);
        if (type != 0xfffd0002u || (uint64_t)pos + 36 > len) continue;
        uint32_t iw = xcur_u32(data + pos + 16);
        uint32_t ih = xcur_u32(data + pos + 20);
        if (iw == 0 || ih == 0 || iw > 256 || ih > 256) continue;
        if ((uint64_t)pos + 36 + (uint64_t)iw * ih * 4 > len) continue;
        uint32_t diff = (subtype > (uint32_t)want_size)
            ? (subtype - (uint32_t)want_size) : ((uint32_t)want_size - subtype);
        if (diff < best_diff) { best_diff = diff; best_pos = pos; }
    }
    if (best_diff == 0xffffffffu) { free(data); return false; }
    uint32_t iw = xcur_u32(data + best_pos + 16);
    uint32_t ih = xcur_u32(data + best_pos + 20);
    uint32_t ixh = xcur_u32(data + best_pos + 24);
    uint32_t iyh = xcur_u32(data + best_pos + 28);
    size_t sz = (size_t)iw * (size_t)ih * 4;
    unsigned char *pixels = malloc(sz);
    if (!pixels) { free(data); return false; }
    memcpy(pixels, data + best_pos + 36, sz);
    free(data);

    /* Adwaita's stock cursor is dark; invert its premultiplied luminance into
     * the light variant (white arrow with dark outline) so it stays visible on
     * Steam's dark UI while preserving theme shape, hotspots and scaling. */
    bool invert = (strcasecmp(theme, "Adwaita") == 0 || env_theme == NULL);
    if (invert) {
        uint32_t *px = (uint32_t *)pixels;
        for (uint32_t i = 0; i < iw * ih; i++) {
            uint32_t v = px[i];
            uint32_t a = (v >> 24) & 255u;
            uint32_t r = (v >> 16) & 255u;
            uint32_t g = (v >> 8) & 255u;
            uint32_t b = v & 255u;
            uint32_t lum = (r * 299u + g * 587u + b * 114u) / 1000u;
            uint32_t nl = a > lum ? a - lum : 0;
            px[i] = (a << 24) | (nl << 16) | (nl << 8) | nl;
        }
    }
    *out = pixels;
    *w = (int)iw; *h = (int)ih; *hx = (int)ixh; *hy = (int)iyh;
    *out_size = sz;
    return true;
}

static bool ensure_soft_cursor_surface(struct t2k_overlay *ov)
{
    if (!ov || !ov->compositor || !ov->subcompositor || !ov->surface)
        return false;
    if (ov->soft_sub && ov->soft_surface)
        return true;
    struct wl_surface *surf = wl_compositor_create_surface((struct wl_compositor *)ov->compositor);
    if (!surf) return false;
    struct wl_region *empty = wl_compositor_create_region((struct wl_compositor *)ov->compositor);
    if (empty) {
        wl_surface_set_input_region(surf, empty);
        wl_region_destroy(empty);
    }
    struct wl_subsurface *sub = wl_subcompositor_get_subsurface(
        (struct wl_subcompositor *)ov->subcompositor, surf,
        (struct wl_surface *)ov->surface);
    if (!sub) {
        wl_surface_destroy(surf);
        return false;
    }
    wl_subsurface_set_desync(sub);
    ov->soft_sub = sub;
    ov->soft_surface = surf;
    return true;
}

static bool set_soft_cursor_image(struct t2k_overlay *ov, const uint32_t *pixels,
                                  int w, int h, int hx, int hy)
{
    if (!ov || !pixels || w <= 0 || h <= 0 || w > 512 || h > 512)
        return false;
    if (!ensure_soft_cursor_surface(ov)) return false;
    const int stride = w * 4;
    size_t sz = (size_t)stride * (size_t)h;
    int fd = memfd_create("touch2key-cursor", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, (off_t)sz) < 0) { close(fd); return false; }
    void *data = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return false; }
    memcpy(data, pixels, sz);
    struct wl_shm_pool *pool = wl_shm_create_pool((struct wl_shm *)ov->shm, fd, (int32_t)sz);
    close(fd);
    if (!pool) { munmap(data, sz); return false; }
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!buf) { munmap(data, sz); return false; }
    wl_surface_attach((struct wl_surface *)ov->soft_surface, buf, 0, 0);
    wl_surface_damage_buffer((struct wl_surface *)ov->soft_surface, 0, 0, w, h);
    wl_surface_commit((struct wl_surface *)ov->soft_surface);
    if (ov->soft_buffer)
        wl_buffer_destroy((struct wl_buffer *)ov->soft_buffer);
    if (ov->soft_data && ov->soft_size)
        munmap(ov->soft_data, ov->soft_size);
    ov->soft_buffer = buf;
    ov->soft_data = data;
    ov->soft_size = sz;
    ov->soft_w = w;
    ov->soft_h = h;
    ov->soft_hx = hx;
    ov->soft_hy = hy;
    ov->soft_px = -9999;
    ov->soft_py = -9999;
    ov->soft_cursor_mapped = true;
    return true;
}

static bool create_soft_cursor(struct t2k_overlay *ov)
{
    if (!ov || !ov->compositor || !ov->subcompositor || !ov->shm || !ov->surface)
        return false;
    unsigned char *pixels = NULL;
    int size_w, size_h, hx, hy;
    size_t sz;
    if (!load_system_left_ptr(&pixels, &size_w, &size_h, &hx, &hy, &sz) || !pixels)
        return false;
    bool ok = set_soft_cursor_image(ov, (const uint32_t *)pixels, size_w, size_h, hx, hy);
    free(pixels);
    return ok;
}

static void update_soft_cursor(struct t2k_overlay *ov, double x, double y)
{
    if (!ov || ov->compositor_cursor) return;
    if (!ov->configured || ov->closed || ov->failed) return;
    if (!ov->soft_sub || !ov->soft_buffer) {
        if (!create_soft_cursor(ov)) return;
    }
    ov->soft_x = x;
    ov->soft_y = y;
    ov->soft_pos_valid = true;
    int px = (int)lround(x) - ov->soft_hx;
    int py = (int)lround(y) - ov->soft_hy;
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (px > ov->width - ov->soft_w) px = ov->width - ov->soft_w;
    if (py > ov->height - ov->soft_h) py = ov->height - ov->soft_h;
    if (!ov->soft_cursor_mapped) {
        wl_surface_attach((struct wl_surface *)ov->soft_surface,
                          (struct wl_buffer *)ov->soft_buffer, 0, 0);
        wl_surface_damage_buffer((struct wl_surface *)ov->soft_surface, 0, 0,
                                 ov->soft_w, ov->soft_h);
        wl_surface_commit((struct wl_surface *)ov->soft_surface);
        ov->soft_cursor_mapped = true;
    } else if (px == ov->soft_px && py == ov->soft_py) {
        return;
    }
    ov->soft_px = px;
    ov->soft_py = py;
    wl_subsurface_set_position((struct wl_subsurface *)ov->soft_sub, px, py);
    wl_surface_commit((struct wl_surface *)ov->surface);
    wl_display_flush((struct wl_display *)ov->display);
}

struct t2k_xcursor_image {
    short x, y;
    unsigned short width, height;
    unsigned short xhot, yhot;
    unsigned long cursor_serial;
    unsigned long *pixels;
    char *atom;
    char *name;
};

static void *g_x11_lib;
static void *g_xfixes_lib;
static void *g_x11_display;
static void *(*g_x11_open_display)(const char *);
static int (*g_x11_close_display)(void *);
static void (*g_x11_free)(void *);
static struct t2k_xcursor_image *(*g_xfixes_get_image)(void *);
static bool g_xfixes_attempted;
static bool g_xfixes_ok;

static int soft_cursor_target_px(void)
{
    const char *tgt = getenv("T2K_CURSOR_TARGET_PX");
    if (tgt && atoi(tgt) > 0) {
        int v = atoi(tgt);
        return v > 512 ? 512 : v;
    }
    int want = 24;
    const char *env_size = getenv("XCURSOR_SIZE");
    if (env_size && atoi(env_size) > 0) want = atoi(env_size);
    else {
        char szbuf[32];
        gsettings_get_line("cursor-size", szbuf, sizeof(szbuf));
        if (atoi(szbuf) > 0) want = atoi(szbuf);
    }
    const char *cscale_env = getenv("T2K_CURSOR_SCALE");
    if (cscale_env && *cscale_env) {
        double cs = atof(cscale_env);
        if (cs > 0.01 && cs < 16.0)
            want = (int)lround((double)want * cs);
    }
    if (want < 8) want = 8;
    if (want > 512) want = 512;
    return want;
}

static uint32_t *scale_cursor_argb(const uint32_t *src, int sw, int sh, int dw, int dh)
{
    if (!src || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return NULL;
    uint32_t *dst = malloc((size_t)dw * (size_t)dh * sizeof(uint32_t));
    if (!dst) return NULL;
    for (int y = 0; y < dh; y++) {
        double fy = ((double)y + 0.5) * (double)sh / (double)dh - 0.5;
        int sy0 = (int)floor(fy);
        double wy = fy - (double)sy0;
        int sy1 = sy0 + 1;
        int cy0 = sy0 < 0 ? 0 : (sy0 >= sh ? sh - 1 : sy0);
        int cy1 = sy1 < 0 ? 0 : (sy1 >= sh ? sh - 1 : sy1);
        for (int x = 0; x < dw; x++) {
            double fx = ((double)x + 0.5) * (double)sw / (double)dw - 0.5;
            int sx0 = (int)floor(fx);
            double wx = fx - (double)sx0;
            int sx1 = sx0 + 1;
            int cx0 = sx0 < 0 ? 0 : (sx0 >= sw ? sw - 1 : sx0);
            int cx1 = sx1 < 0 ? 0 : (sx1 >= sw ? sw - 1 : sx1);
            uint32_t p00 = src[(size_t)cy0 * sw + cx0];
            uint32_t p10 = src[(size_t)cy0 * sw + cx1];
            uint32_t p01 = src[(size_t)cy1 * sw + cx0];
            uint32_t p11 = src[(size_t)cy1 * sw + cx1];
            double w00 = (1.0 - wx) * (1.0 - wy);
            double w10 = wx * (1.0 - wy);
            double w01 = (1.0 - wx) * wy;
            double w11 = wx * wy;
            uint32_t out_ch[4];
            for (int c = 0; c < 4; c++) {
                int shift = (c == 0) ? 24 : (c == 1) ? 16 : (c == 2) ? 8 : 0;
                double v = ((p00 >> shift) & 255u) * w00 +
                           ((p10 >> shift) & 255u) * w10 +
                           ((p01 >> shift) & 255u) * w01 +
                           ((p11 >> shift) & 255u) * w11;
                int iv = (int)lround(v);
                if (iv < 0) iv = 0;
                if (iv > 255) iv = 255;
                out_ch[c] = (uint32_t)iv;
            }
            /* Premultiplied RGB must never exceed alpha. */
            if (out_ch[1] > out_ch[0]) out_ch[1] = out_ch[0];
            if (out_ch[2] > out_ch[0]) out_ch[2] = out_ch[0];
            if (out_ch[3] > out_ch[0]) out_ch[3] = out_ch[0];
            dst[(size_t)y * dw + x] = (out_ch[0] << 24) | (out_ch[1] << 16) |
                                      (out_ch[2] << 8) | out_ch[3];
        }
    }
    return dst;
}

static void sync_xcursor_image(struct t2k_overlay *ov, int *out_x, int *out_y,
                               bool *out_pos)
{
    if (out_pos) *out_pos = false;
    if (!ov || ov->compositor_cursor) return;
    if (!g_xfixes_attempted) {
        g_xfixes_attempted = true;
        g_x11_lib = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
        g_xfixes_lib = dlopen("libXfixes.so.3", RTLD_LAZY | RTLD_LOCAL);
        if (g_x11_lib && g_xfixes_lib) {
            g_x11_open_display = (void *(*)(const char *))dlsym(g_x11_lib, "XOpenDisplay");
            g_x11_close_display = (int (*)(void *))dlsym(g_x11_lib, "XCloseDisplay");
            g_x11_free = (void (*)(void *))dlsym(g_x11_lib, "XFree");
            g_xfixes_get_image = (struct t2k_xcursor_image *(*)(void *))dlsym(g_xfixes_lib, "XFixesGetCursorImage");
            if (g_x11_open_display && g_x11_close_display && g_x11_free && g_xfixes_get_image) {
                g_x11_display = g_x11_open_display(NULL);
                if (g_x11_display) g_xfixes_ok = true;
            }
        }
        if (!g_xfixes_ok) return;
    }
    if (!g_xfixes_ok || !g_x11_display) return;
    struct t2k_xcursor_image *im = g_xfixes_get_image(g_x11_display);
    if (!im) return;
    if (out_pos) {
        *out_x = (int)im->x;
        *out_y = (int)im->y;
        *out_pos = true;
    }
    bool valid = im->width > 0 && im->height > 0 &&
                 im->width < 512 && im->height < 512 && im->pixels;
    if (valid && ov->soft_pos_valid &&
        (!ov->soft_serial_valid || ov->soft_serial != (unsigned long)im->cursor_serial)) {
        int sw = (int)im->width, sh = (int)im->height;
        size_t n = (size_t)sw * (size_t)sh;
        uint32_t *src = malloc(n * sizeof(*src));
        if (src) {
            for (size_t i = 0; i < n; i++)
                src[i] = (uint32_t)im->pixels[i];
            uint32_t *out = src;
            int ow = sw, oh = sh;
            int ohx = im->xhot, ohy = im->yhot;
            int target = soft_cursor_target_px();
            int maxdim = sw > sh ? sw : sh;
            if (target > 0 && maxdim > 0 && maxdim != target) {
                double f = (double)target / (double)maxdim;
                int dw = (int)lround((double)sw * f);
                int dh = (int)lround((double)sh * f);
                if (dw < 1) dw = 1;
                if (dh < 1) dh = 1;
                if (dw <= 512 && dh <= 512) {
                    uint32_t *scaled = scale_cursor_argb(src, sw, sh, dw, dh);
                    if (scaled) {
                        out = scaled;
                        ow = dw;
                        oh = dh;
                        ohx = (int)lround((double)im->xhot * (double)dw / (double)sw);
                        ohy = (int)lround((double)im->yhot * (double)dh / (double)sh);
                        if (ohx < 0) ohx = 0;
                        if (ohy < 0) ohy = 0;
                        if (ohx >= dw) ohx = dw - 1;
                        if (ohy >= dh) ohy = dh - 1;
                    }
                }
            }
            if (set_soft_cursor_image(ov, out, ow, oh, ohx, ohy)) {
                ov->soft_serial = (unsigned long)im->cursor_serial;
                ov->soft_serial_valid = true;
                if (ov->soft_pos_valid)
                    update_soft_cursor(ov, ov->soft_x, ov->soft_y);
            }
            if (out != src) free(out);
            free(src);
        }
    }
    g_x11_free(im);
}

void t2k_overlay_poll_soft_cursor(struct t2k_overlay *ov)
{
    if (!ov || ov->compositor_cursor) return;
    uint64_t now = t2k_mono_ms();
    if (ov->last_soft_poll_ms && now < ov->last_soft_poll_ms + 40) return;
    ov->last_soft_poll_ms = now;
    /* Mirror only the cursor image/shape from XWayland; never overwrite the
     * software cursor position from the X cursor: native Wayland apps do not
     * move XWayland's pointer, so that would pull the cursor back to center. */
    sync_xcursor_image(ov, NULL, NULL, NULL);
}

static void render_now(struct t2k_overlay *ov)
{
    if (!ov->configured || ov->closed || ov->failed || ov->width <= 0 || ov->height <= 0) return;
    struct shm_buf *b = create_buffer(ov, ov->width, ov->height);
    if (!b) {
        ov->pending_redraw = true;
        return;
    }
    struct t2k_snap snap;
    t2k_state_snapshot(ov->state, ov->cfg, &snap);
    if (snap.w != ov->width || snap.h != ov->height) {
        snap.w = ov->width;
        snap.h = ov->height;
    }
    t2k_render_frame(&snap, (uint32_t *)b->data, ov->width, ov->height);
    apply_input_region(ov, &snap);
    ov->pending_redraw = false;
    if (ov->viewport)
        wp_viewport_set_destination((struct wp_viewport *)ov->viewport,
                                    ov->surface_w, ov->surface_h);
    wl_surface_attach((struct wl_surface *)ov->surface, b->buffer, 0, 0);
    wl_surface_damage_buffer((struct wl_surface *)ov->surface, 0, 0, ov->width, ov->height);
    wl_surface_commit((struct wl_surface *)ov->surface);
    wl_display_flush((struct wl_display *)ov->display);
}

void t2k_overlay_set_touch_callbacks(struct t2k_overlay *ov, const struct t2k_overlay_touch_cb *cb)
{
    if (!ov) return;
    if (cb) ov->touch_cb = *cb;
    else memset(&ov->touch_cb, 0, sizeof(ov->touch_cb));
}

int t2k_overlay_start(struct t2k_overlay *ov, const struct t2k_config *cfg,
                      struct t2k_state *state)
{
    struct t2k_overlay_touch_cb saved_cb = ov->touch_cb;
    memset(ov, 0, sizeof(*ov));
    ov->cfg = cfg;
    ov->state = state;
    ov->touch_cb = saved_cb;
    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) {
        T2K_ERR("overlay: cannot connect to Wayland display");
        return 2;
    }
    ov->display = dpy;
    struct wl_registry *reg = wl_display_get_registry(dpy);
    ov->registry = reg;
    wl_registry_add_listener(reg, &reg_listener, ov);
    if (wl_display_roundtrip(dpy) < 0) {
        T2K_ERR("overlay: Wayland registry roundtrip failed");
        t2k_overlay_destroy(ov);
        return 2;
    }
    if (!ov->compositor || !ov->shm || !ov->layer_shell) {
        T2K_ERR("overlay: zwlr_layer_shell_v1 unavailable (compositor=%p shm=%p layer_shell=%p); refusing non-layer-shell fallback",
                ov->compositor, ov->shm, ov->layer_shell);
        t2k_overlay_destroy(ov);
        return 3;
    }
    if (ov->vpointer_manager) {
        ov->vpointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(
            (struct zwlr_virtual_pointer_manager_v1 *)ov->vpointer_manager,
            NULL);
        if (ov->vpointer) T2K_INFO("overlay: wlr virtual pointer ready");
        else T2K_WARN("overlay: failed to create virtual pointer; touchpad mouse injection disabled");
    } else {
        T2K_WARN("overlay: zwlr_virtual_pointer_manager_v1 unavailable; touchpad mouse injection disabled");
    }
    struct wl_surface *surface = wl_compositor_create_surface((struct wl_compositor *)ov->compositor);
    ov->surface = surface;
    if (ov->viewporter) {
        ov->viewport = wp_viewporter_get_viewport((struct wp_viewporter *)ov->viewporter, surface);
        if (ov->viewport) T2K_INFO("overlay: wp_viewporter ready for native-pixel canvas mapping");
        else T2K_WARN("overlay: failed to create viewport; using compositor logical pixels");
    }
    struct zwlr_layer_surface_v1 *ls = zwlr_layer_shell_v1_get_layer_surface(
        (struct zwlr_layer_shell_v1 *)ov->layer_shell, surface, NULL,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "touch2key-overlay");
    ov->layer_surface = ls;
    zwlr_layer_surface_v1_add_listener(ls, &ls_listener, ov);
    zwlr_layer_surface_v1_set_size(ls, 0, 0);
    zwlr_layer_surface_v1_set_anchor(ls,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(ls, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(ls,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    /* Input region is set per frame in render_now() according to touch_mode. */
    wl_surface_commit(surface);
    for (int i = 0; i < 100 && !ov->configured && !ov->closed && !ov->failed; i++) {
        if (wl_display_roundtrip(dpy) < 0) break;
        if (!ov->configured) usleep(10000);
    }
    if (!ov->configured || ov->failed || ov->closed) {
        T2K_ERR("overlay: layer surface was not configured");
        t2k_overlay_destroy(ov);
        return 2;
    }
    ov->started = true;
    return 0;
}

void t2k_overlay_destroy(struct t2k_overlay *ov)
{
    if (!ov) return;
    destroy_buffers(ov);
    destroy_soft_cursor(ov);
    if (ov->vpointer) {
        zwlr_virtual_pointer_v1_destroy((struct zwlr_virtual_pointer_v1 *)ov->vpointer);
        ov->vpointer = NULL;
    }
    if (ov->vpointer_manager) {
        zwlr_virtual_pointer_manager_v1_destroy((struct zwlr_virtual_pointer_manager_v1 *)ov->vpointer_manager);
        ov->vpointer_manager = NULL;
    }
    if (ov->viewport) {
        wp_viewport_destroy((struct wp_viewport *)ov->viewport);
        ov->viewport = NULL;
    }
    if (ov->viewporter) {
        wp_viewporter_destroy((struct wp_viewporter *)ov->viewporter);
        ov->viewporter = NULL;
    }
    for (int i = 0; i < ov->n_seat_ctx; i++) {
        struct ovl_seat_ctx *ctx = ov->seat_ctx[i];
        if (ctx) {
            if (ctx->pointer) wl_pointer_destroy(ctx->pointer);
            if (ctx->touch) wl_touch_destroy(ctx->touch);
            if (ctx->seat) wl_seat_destroy(ctx->seat);
            free(ctx);
        }
        ov->seat_ctx[i] = NULL;
    }
    ov->n_seat_ctx = 0;
    if (ov->layer_surface) {
        zwlr_layer_surface_v1_destroy((struct zwlr_layer_surface_v1 *)ov->layer_surface);
        ov->layer_surface = NULL;
    }
    if (ov->surface) {
        wl_surface_destroy((struct wl_surface *)ov->surface);
        ov->surface = NULL;
    }
    if (ov->layer_shell) {
        zwlr_layer_shell_v1_destroy((struct zwlr_layer_shell_v1 *)ov->layer_shell);
        ov->layer_shell = NULL;
    }
    if (ov->shm) {
        wl_shm_destroy((struct wl_shm *)ov->shm);
        ov->shm = NULL;
    }
    if (ov->subcompositor) {
        wl_subcompositor_destroy((struct wl_subcompositor *)ov->subcompositor);
        ov->subcompositor = NULL;
    }
    if (ov->compositor) {
        wl_compositor_destroy((struct wl_compositor *)ov->compositor);
        ov->compositor = NULL;
    }
    if (ov->registry) {
        wl_registry_destroy((struct wl_registry *)ov->registry);
        ov->registry = NULL;
    }
    if (ov->display) {
        wl_display_disconnect((struct wl_display *)ov->display);
        ov->display = NULL;
    }
    ov->started = false;
}

int t2k_overlay_prepare_poll(struct t2k_overlay *ov)
{
    struct wl_display *dpy = ov->display;
    if (!dpy || ov->failed || ov->closed) return -1;
    while (wl_display_prepare_read(dpy) != 0) {
        if (wl_display_dispatch_pending(dpy) < 0) {
            ov->failed = true;
            return -1;
        }
    }
    if (wl_display_flush(dpy) < 0 && errno != EAGAIN) {
        ov->failed = true;
        wl_display_cancel_read(dpy);
        return -1;
    }
    return wl_display_get_fd(dpy);
}

int t2k_overlay_poll_result(struct t2k_overlay *ov, bool readable)
{
    struct wl_display *dpy = ov->display;
    if (!dpy || ov->failed || ov->closed) return -1;
    if (readable) {
        if (wl_display_read_events(dpy) < 0) {
            ov->failed = true;
            return -1;
        }
    } else {
        wl_display_cancel_read(dpy);
    }
    if (wl_display_dispatch_pending(dpy) < 0) {
        ov->failed = true;
        return -1;
    }
    if (wl_display_get_error(dpy) != 0) {
        ov->failed = true;
        return -1;
    }
    return 0;
}

void t2k_overlay_redraw(struct t2k_overlay *ov)
{
    if (!ov || !ov->configured || ov->closed || ov->failed) return;
    render_now(ov);
}


bool t2k_overlay_has_virtual_pointer(const struct t2k_overlay *ov)
{
    return ov && ov->vpointer != NULL;
}

bool t2k_overlay_pointer_on_overlay(const struct t2k_overlay *ov)
{
    return ov && ov->pointer_on_overlay;
}

bool t2k_overlay_get_pointer_pos(const struct t2k_overlay *ov, double *x, double *y)
{
    if (!ov || !ov->pointer_hole_active) return false;
    if (x) *x = ov->pointer_hole_x;
    if (y) *y = ov->pointer_hole_y;
    return true;
}

bool t2k_overlay_touch_active(const struct t2k_overlay *ov)
{
    return ov && ov->active_touch_count > 0;
}

static void refresh_input_region(struct t2k_overlay *ov)
{
    if (!ov || !ov->configured || !ov->state || !ov->cfg || !ov->surface) return;
    struct t2k_snap snap;
    t2k_state_snapshot(ov->state, ov->cfg, &snap);
    if (snap.w != ov->width || snap.h != ov->height) { snap.w = ov->width; snap.h = ov->height; }
    apply_input_region(ov, &snap);
    wl_surface_commit((struct wl_surface *)ov->surface);
    wl_display_flush((struct wl_display *)ov->display);
}

void t2k_overlay_set_compositor_cursor(struct t2k_overlay *ov, bool use)
{
    if (!ov) return;
    ov->compositor_cursor = use;
    if (use) destroy_soft_cursor(ov);
}

void t2k_overlay_set_touch_probe_mode(struct t2k_overlay *ov, bool enable)
{
    if (!ov) return;
    ov->touch_probe_mode = enable;
    ov->touch_probe_pending = false;
}

bool t2k_overlay_take_touch_probe_pos(struct t2k_overlay *ov, double *x, double *y)
{
    if (!ov || !ov->touch_probe_pending) return false;
    ov->touch_probe_pending = false;
    if (x) *x = ov->touch_probe_x;
    if (y) *y = ov->touch_probe_y;
    return true;
}

void t2k_overlay_set_forward_touch(struct t2k_overlay *ov, bool enable)
{
    if (!ov || ov->forward_touch == enable) return;
    ov->forward_touch = enable;
    refresh_input_region(ov);
}

void t2k_overlay_set_passthrough_hole(struct t2k_overlay *ov, int slot, bool active, double x, double y)
{
    if (!ov || slot < 0 || slot >= 16) return;
    bool changed = (ov->passthrough_holes[slot].active != active) ||
                   (active && (floor(ov->passthrough_holes[slot].x) != floor(x) ||
                               floor(ov->passthrough_holes[slot].y) != floor(y)));
    ov->passthrough_holes[slot].active = active;
    ov->passthrough_holes[slot].x = x;
    ov->passthrough_holes[slot].y = y;
    if (changed) refresh_input_region(ov);
}

void t2k_overlay_sync(struct t2k_overlay *ov)
{
    if (!ov || !ov->display) return;
    wl_display_roundtrip((struct wl_display *)ov->display);
}

void t2k_overlay_set_pointer_hole(struct t2k_overlay *ov, bool active, double x, double y)
{
    if (!ov || !ov->configured || ov->closed || ov->failed) return;
    bool changed = (ov->pointer_hole_active != active) ||
                   (active && (floor(ov->pointer_hole_x) != floor(x) || floor(ov->pointer_hole_y) != floor(y)));
    ov->pointer_hole_active = active;
    ov->pointer_hole_x = x;
    ov->pointer_hole_y = y;
    if (!changed) return;
    struct t2k_snap snap;
    t2k_state_snapshot(ov->state, ov->cfg, &snap);
    if (snap.w != ov->width || snap.h != ov->height) { snap.w = ov->width; snap.h = ov->height; }
    apply_input_region(ov, &snap);
    wl_surface_commit((struct wl_surface *)ov->surface);
    wl_display_flush((struct wl_display *)ov->display);
}

void t2k_overlay_vpointer_motion_absolute(struct t2k_overlay *ov, double x, double y)
{
    if (!ov || !ov->vpointer) return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > ov->width) x = ov->width;
    if (y > ov->height) y = ov->height;
    /* Use sub-pixel precision in the normalized extent so surface-local
     * coordinates received from the compositor round-trip without a
     * spurious relative-motion delta on pointer-locked compositors. */
    const double q = 256.0;
    uint32_t t = (uint32_t)t2k_mono_ms();
    zwlr_virtual_pointer_v1_motion_absolute((struct zwlr_virtual_pointer_v1 *)ov->vpointer,
                                            t,
                                            (uint32_t)llround(x * q),
                                            (uint32_t)llround(y * q),
                                            (uint32_t)(ov->width * q),
                                            (uint32_t)(ov->height * q));
    zwlr_virtual_pointer_v1_frame((struct zwlr_virtual_pointer_v1 *)ov->vpointer);
    wl_display_flush((struct wl_display *)ov->display);
    note_vptr_target(ov, x, y);
    update_soft_cursor(ov, x, y);
}

/* Relative motion is required for games using relative-pointer / raw-motion
 * mouse look: compositors emit relative-pointer events from relative pointer
 * motion, while absolute warps only move the desktop cursor.  The caller
 * updates the input-region hole and software cursor after this request. */
void t2k_overlay_vpointer_motion_relative(struct t2k_overlay *ov, double dx, double dy)
{
    if (!ov || !ov->vpointer) return;
    if (dx == 0.0 && dy == 0.0) return;
    /* Callers pass native-canvas deltas; Wayland pointer motion is in
     * compositor logical/surface coordinates.  On native layer-shell with
     * output scale != 1 (e.g. Sway scale 2), convert native pixels to logical
     * units before injecting. */
    double sx = (ov->width > 0 && ov->surface_w > 0)
        ? (double)ov->surface_w / (double)ov->width : 1.0;
    double sy = (ov->height > 0 && ov->surface_h > 0)
        ? (double)ov->surface_h / (double)ov->height : 1.0;
    uint32_t t = (uint32_t)t2k_mono_ms();
    zwlr_virtual_pointer_v1_motion((struct zwlr_virtual_pointer_v1 *)ov->vpointer,
                                   t, wl_fixed_from_double(dx * sx),
                                   wl_fixed_from_double(dy * sy));
    zwlr_virtual_pointer_v1_frame((struct zwlr_virtual_pointer_v1 *)ov->vpointer);
    wl_display_flush((struct wl_display *)ov->display);
    if (ov->vptr_expected_valid) {
        double nx = ov->vptr_expected_x + dx;
        double ny = ov->vptr_expected_y + dy;
        if (nx < 0) nx = 0;
        if (ny < 0) ny = 0;
        if (ov->width > 0 && nx > ov->width - 1) nx = ov->width - 1;
        if (ov->height > 0 && ny > ov->height - 1) ny = ov->height - 1;
        note_vptr_target(ov, nx, ny);
    }
}

void t2k_overlay_vpointer_button(struct t2k_overlay *ov, uint32_t button, bool pressed)
{
    if (!ov || !ov->vpointer) return;
    uint32_t t = (uint32_t)t2k_mono_ms();
    zwlr_virtual_pointer_v1_button((struct zwlr_virtual_pointer_v1 *)ov->vpointer,
                                   t, button, pressed ? 1 : 0);
    zwlr_virtual_pointer_v1_frame((struct zwlr_virtual_pointer_v1 *)ov->vpointer);
    wl_display_flush((struct wl_display *)ov->display);
}

void t2k_overlay_vpointer_axis(struct t2k_overlay *ov, uint32_t axis, double value)
{
    if (!ov || !ov->vpointer) return;
    uint32_t t = (uint32_t)t2k_mono_ms();
    zwlr_virtual_pointer_v1_axis((struct zwlr_virtual_pointer_v1 *)ov->vpointer,
                                 t, axis, wl_fixed_from_double(value));
    zwlr_virtual_pointer_v1_frame((struct zwlr_virtual_pointer_v1 *)ov->vpointer);
    wl_display_flush((struct wl_display *)ov->display);
}

bool t2k_overlay_has_pending(const struct t2k_overlay *ov)
{
    return ov->pending_redraw && ov->configured && !ov->closed && !ov->failed;
}
