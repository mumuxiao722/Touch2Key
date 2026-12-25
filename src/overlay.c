/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "overlay.h"
#include "nested_input.h"
#include "sway.h"
#include "t2k-config.h"
#include "probe.h"
#include "render.h"
#include "util.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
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
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"

#define OVL_MAX_BUFS 8
/* The overlay input region leaves only a small aperture around the virtual
 * cursor. A large aperture lets the independent raw host pointer land inside
 * it and steal pointer focus away from the overlay, freezing the visible cursor. */
#define POINTER_HOLE_HALF 3
#define POINTER_REGION_STEP 1.0
#define TOUCH_GATE_TIMEOUT_MS 100

static bool anchored_pointer_mode(const struct t2k_overlay *ov)
{
    if (!ov || !ov->cfg) return false;
    /* Native Sway uses the compositor cursor and feeds the isolated external
     * mouse seat through the relative virtual-pointer handoff path, just like
     * touchpad mode.  Absolute anchoring is only for nested labwc's software
     * cursor.  Treating native mode 2 as anchored makes an external mouse jump
     * the pointer/hole absolutely and spins XWayland pointer-locked cameras. */
    if (ov->compositor_cursor) return false;
    if (ov->direct_touch) return true;
    return ov->cfg->touch_mode == T2K_TOUCHSCREEN_BLOCKED;
}

static bool input_region_is_full(const struct t2k_overlay *ov)
{
    if (!ov || !ov->cfg) return false;
    /* Native compositor-cursor mode 2 keeps the full surface with only the
     * pointer aperture removed during a direct-touch gesture.  Shrinking the
     * surface to controls-only would hand background pointer focus to the
     * game for every seat, so the isolated physical-mouse seat would inject
     * raw absolute motion into a pointer-locked camera while touch is held.
     * Nested labwc keeps its existing controls-only region (the overlay input
     * region is empty there anyway). */
    if (ov->direct_touch_active && !ov->compositor_cursor) return false;
    return ov->cfg->touch_mode == T2K_TOUCHPAD ||
           ov->cfg->touch_mode == T2K_TOUCHSCREEN_BLOCKED ||
           ov->forward_touch || ov->direct_touch;
}

struct ovl_rect {
    int x0, y0, x1, y1;
    bool valid;
};

struct shm_buf {
    struct t2k_overlay *ov;
    struct wl_buffer *buffer;
    void *data;
    size_t size;
    int w, h;
    int slot;
    bool persistent;
    bool in_flight;
    bool synced;
    struct ovl_rect stale;
};

static void ovl_rect_union(struct ovl_rect *dst, const struct ovl_rect *src)
{
    if (!src->valid) return;
    if (!dst->valid) {
        *dst = *src;
        return;
    }
    if (src->x0 < dst->x0) dst->x0 = src->x0;
    if (src->y0 < dst->y0) dst->y0 = src->y0;
    if (src->x1 > dst->x1) dst->x1 = src->x1;
    if (src->y1 > dst->y1) dst->y1 = src->y1;
}

static void ovl_copy_rect(uint32_t *dst, int dst_w,
                          const uint32_t *src, int src_w,
                          const struct ovl_rect *r, int max_w, int max_h)
{
    if (!r->valid) return;
    int x0 = r->x0 < 0 ? 0 : r->x0;
    int y0 = r->y0 < 0 ? 0 : r->y0;
    int x1 = r->x1 > max_w ? max_w : r->x1;
    int y1 = r->y1 > max_h ? max_h : r->y1;
    if (x1 <= x0 || y1 <= y0) return;
    size_t bytes = (size_t)(x1 - x0) * sizeof(uint32_t);
    for (int y = y0; y < y1; y++) {
        memcpy(dst + (size_t)y * (size_t)dst_w + (size_t)x0,
               src + (size_t)y * (size_t)src_w + (size_t)x0, bytes);
    }
}

struct ovl_wl_output {
    struct t2k_overlay *ov;
    struct wl_output *output;
    uint32_t global_name;
    uint32_t version;
    char name[64];
    bool has_name;
    int scale_x, scale_y;
    int transform;
    int mode_w, mode_h;
    struct ovl_wl_output *next;
};

static void free_buf(struct shm_buf *b)
{
    if (!b) return;
    if (b->buffer) wl_buffer_destroy(b->buffer);
    if (b->data) munmap(b->data, b->size);
    if (b->ov && b->slot >= 0 && b->slot < OVL_MAX_BUFS && b->ov->bufs[b->slot] == b)
        b->ov->bufs[b->slot] = NULL;
    if (b->ov) {
        for (int i = 0; i < 2; i++)
            if (b->ov->main_bufs[i] == b) b->ov->main_bufs[i] = NULL;
    }
    free(b);
}

static void buf_release(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    struct shm_buf *b = data;
    if (b && b->persistent) {
        b->in_flight = false;
        return;
    }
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
    ov->main_bufs[0] = NULL;
    ov->main_bufs[1] = NULL;
    free(ov->master_px);
    ov->master_px = NULL;
    ov->master_size = 0;
    ov->master_w = ov->master_h = 0;
    ov->master_have_snap = false;
    ov->master_editing_clean = false;
    ov->force_full_redraw = true;
}

/* A fresh wl_buffer is created for every rendered frame because some
 * compositors can keep stale buffer content when a recycled wl_shm buffer
 * object is re-attached; creating a new buffer object (and freeing it on
 * wl_buffer.release) guarantees updated frames render. */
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
    if (ov->editing || ov->nested_input) {
        /* The nested-labwc shim forwards host pointer/touch directly to
         * touch2key; the overlay must not steal pointer focus from the
         * application, otherwise moving the mouse produces leave/enter
         * flicker on game buttons. */
        wl_surface_set_input_region((struct wl_surface *)ov->surface, region);
        wl_region_destroy(region);
        return;
    }
    /* During a direct-touch gesture the input region keeps only the visible
     * control hit areas instead of becoming empty. The touch that started on
     * the background already has focus on this surface, so pointer events
     * still pass through the aperture to the app/game, while a second finger
     * can keep operating on-screen controls (for example the joystick). */
    bool full_region = input_region_is_full(ov);
    if (full_region) {
        wl_region_add(region, 0, 0, ov->surface_w, ov->surface_h);
    } else if (snap) {
        const struct t2k_snap_ctl *icons[] = { &snap->menu };
        for (int i = 0; i < snap->n_controls + 1; i++) {
            bool icon = i >= snap->n_controls;
            const struct t2k_snap_ctl *sc = icon ? icons[i - snap->n_controls] : &snap->ctls[i];
            if (!sc->cfg) continue;
            bool fixed_gui = !strcmp(sc->cfg->action_name, "toggle_gui");
            if (!icon && (sc->layer_idx < 0 || sc->layer_idx >= snap->n_layers ||
                          (!snap->layer_visible[sc->layer_idx] &&
                           !(snap->controls_hidden && fixed_gui)))) continue;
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
        double lx = native_to_surface_x(ov, ov->pointer_region_x);
        double ly = native_to_surface_y(ov, ov->pointer_region_y);
        int hx = (int)floor(lx);
        int hy = (int)floor(ly);
        if (hx < 0) hx = 0;
        if (hy < 0) hy = 0;
        if (hx >= ov->surface_w) hx = ov->surface_w - 1;
        if (hy >= ov->surface_h) hy = ov->surface_h - 1;
        wl_region_subtract(region,
                           hx - POINTER_HOLE_HALF, hy - POINTER_HOLE_HALF,
                           POINTER_HOLE_HALF * 2 + 1, POINTER_HOLE_HALF * 2 + 1);
    }
    if (ov->pointer_extra_active) {
        double lx = native_to_surface_x(ov, ov->pointer_region_extra_x);
        double ly = native_to_surface_y(ov, ov->pointer_region_extra_y);
        int hx = (int)floor(lx);
        int hy = (int)floor(ly);
        if (hx < 0) hx = 0;
        if (hy < 0) hy = 0;
        if (hx >= ov->surface_w) hx = ov->surface_w - 1;
        if (hy >= ov->surface_h) hy = ov->surface_h - 1;
        wl_region_subtract(region,
                           hx - POINTER_HOLE_HALF, hy - POINTER_HOLE_HALF,
                           POINTER_HOLE_HALF * 2 + 1, POINTER_HOLE_HALF * 2 + 1);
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

static void commit_pointer_region(struct t2k_overlay *ov)
{
    if (!ov || !ov->pointer_region_pending || !ov->configured ||
        ov->closed || ov->failed || !ov->state || !ov->cfg || !ov->surface)
        return;
    if (ov->nested_input || ov->editing) {
        /* The input region is permanently empty in these modes; recomitting
         * it for every pointer-hole move stalls the input loop for nothing. */
        ov->pointer_region_pending = false;
        return;
    }
    struct t2k_snap snap;
    struct t2k_snap *sp = NULL;
    if (!input_region_is_full(ov)) {
        t2k_state_snapshot(ov->state, ov->cfg, &snap);
        if (snap.w != ov->width || snap.h != ov->height) {
            snap.w = ov->width;
            snap.h = ov->height;
        }
        sp = &snap;
    }
    apply_input_region(ov, sp);
    wl_surface_commit((struct wl_surface *)ov->surface);
    wl_display_flush((struct wl_display *)ov->display);
    ov->pointer_region_pending = false;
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

static void overlay_mark_output_lost(struct t2k_overlay *ov, const char *why)
{
    if (!ov) return;
    if (!ov->output_lost) {
        ov->output_lost = true;
        T2K_WARN("overlay: layer lost for output '%s' (%s); pausing and waiting for same output",
                 ov->target_output_name[0] ? ov->target_output_name : "(unknown)",
                 why ? why : "closed");
    }
    ov->output_cleanup_pending = true;
}

static void ls_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
    struct t2k_overlay *ov = data;
    if (!ov || ov->layer_surface != ls) return;
    overlay_mark_output_lost(ov, "overlay surface closed by compositor");
}

static const struct zwlr_layer_surface_v1_listener ls_listener = {
    .configure = ls_configure,
    .closed = ls_closed,
};

static const struct wl_seat_listener seat_listener;

static void set_theme_pointer_cursor(struct t2k_overlay *ov,
                                     struct wl_pointer *pointer,
                                     uint32_t serial);
static void hide_xwayland_cursor(void);
static void show_xwayland_cursor(void);
static void hide_pointer_cursor(struct t2k_overlay *ov,
                                struct wl_pointer *pointer,
                                uint32_t serial);
static void detach_theme_pointer_cursor(struct t2k_overlay *ov);

struct ovl_seat_ctx {
    struct t2k_overlay *ov;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct zwp_relative_pointer_v1 *relative_pointer;
    struct wl_touch *touch;
    uint32_t enter_serial;
    bool using_theme;
    char name[64];
};

static bool is_isolated_handoff_seat(const struct t2k_overlay *ov,
                                     const struct ovl_seat_ctx *sc)
{
    if (!ov || !sc) return false;
    return sc->name[0] && strcmp(sc->name, "touch2key-mouse") == 0;
}

static bool handoff_pointer_seat(const struct t2k_overlay *ov,
                                 const struct ovl_seat_ctx *sc)
{
    if (!ov || !sc) return false;
    bool has_isolated = false;
    for (int i = 0; i < ov->n_seat_ctx; i++) {
        struct ovl_seat_ctx *c = ov->seat_ctx[i];
        if (c && strcmp(c->name, "touch2key-mouse") == 0) {
            has_isolated = true;
            break;
        }
    }
    if (has_isolated)
        return sc->name[0] && strcmp(sc->name, "touch2key-mouse") == 0;
    return true;
}

struct t2k_ft_toplevel {
    struct t2k_overlay *ov;
    struct zwlr_foreign_toplevel_handle_v1 *handle;
    uint64_t id;
    bool activated;
    bool minimized;
    bool on_target;
    char title[128];
    char app_id[128];
    struct t2k_ft_toplevel *next;
};

/* A compositor round trip alone says nothing about lock state. Sway
 * deactivates views and removes them from the scene outputs on lock.
 * Only use the faster ordered callback while BOTH properties hold. */
static bool gate_visible_view(const struct t2k_overlay *ov)
{
    const struct t2k_ft_toplevel *t = ov->ft_active_toplevel;
    return ov->ft_manager && ov->target_output && t && t->on_target &&
           t->activated && !t->minimized && ov->hb_have_cb &&
           !ov->hb_stalled && !ov->hb_require_fresh;
}

static void gate_boundary(struct t2k_overlay *ov)
{
    if (!ov->heartbeat_enabled || ov->input_suppressed) return;
    ov->gate_discard_before_us = t2k_mono_us();
    if (ov->gate_count || (ov->gate_raw_seen && ov->active_touch_count))
        ov->gate_invalidated = true;
}

static void ft_recompute_active(struct t2k_overlay *ov)
{
    struct t2k_ft_toplevel *active = NULL;
    for (struct t2k_ft_toplevel *t = ov->ft_toplevels; t; t = t->next) {
        if (t->activated) { active = t; break; }
    }
    if ((void *)active != ov->ft_active_toplevel) {
        ov->ft_active_toplevel = active;
        ov->focus_seq++;
        T2K_INFO("active toplevel: %s [%s]",
                 active ? (active->title[0] ? active->title : "(untitled)") : "(none)",
                 active ? (active->app_id[0] ? active->app_id : "") : "");
    }
}

static void ft_handle_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                            const char *title)
{
    (void)h;
    struct t2k_ft_toplevel *t = data;
    if (title) snprintf(t->title, sizeof(t->title), "%s", title);
}

static void ft_handle_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                             const char *app_id)
{
    (void)h;
    struct t2k_ft_toplevel *t = data;
    if (app_id) snprintf(t->app_id, sizeof(t->app_id), "%s", app_id);
}

static void ft_handle_output_enter(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                                   struct wl_output *output)
{
    (void)h;
    struct t2k_ft_toplevel *t = data;
    if (output && output == t->ov->target_output) t->on_target = true;
}

static void ft_handle_output_leave(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                                   struct wl_output *output)
{
    (void)h;
    struct t2k_ft_toplevel *t = data;
    if (output && output == t->ov->target_output) {
        if (t == t->ov->ft_active_toplevel && t->on_target)
            gate_boundary(t->ov);
        t->on_target = false;
    }
}

static void ft_handle_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                            struct wl_array *state)
{
    (void)h;
    struct t2k_ft_toplevel *t = data;
    bool old_act = t->activated, old_min = t->minimized;
    t->activated = false;
    t->minimized = false;
    if (state && state->data) {
        const uint32_t *vals = (const uint32_t *)state->data;
        size_t n = state->size / sizeof(uint32_t);
        for (size_t i = 0; i < n; i++) {
            if (vals[i] == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED)
                t->activated = true;
            else if (vals[i] == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED)
                t->minimized = true;
        }
    }
    if (old_act && !t->activated && t->on_target)
        gate_boundary(t->ov);
    if (t->activated != old_act || t->minimized != old_min) {
        T2K_INFO("toplevel state: %s [%s] activated=%d minimized=%d",
                 t->title[0] ? t->title : "(untitled)",
                 t->app_id[0] ? t->app_id : "",
                 t->activated ? 1 : 0, t->minimized ? 1 : 0);
    }
}

static void ft_handle_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
    (void)h;
    struct t2k_ft_toplevel *t = data;
    ft_recompute_active(t->ov);
}

static void ft_handle_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
    (void)h;
    struct t2k_ft_toplevel *t = data;
    struct t2k_overlay *ov = t->ov;
    struct t2k_ft_toplevel **pp = &ov->ft_toplevels;
    if (ov->menu_target == t) ov->menu_target = NULL;
    while (*pp && *pp != t) pp = &(*pp)->next;
    if (*pp == t) *pp = t->next;
    zwlr_foreign_toplevel_handle_v1_destroy(t->handle);
    free(t);
    ft_recompute_active(ov);
}

static void ft_handle_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                             struct zwlr_foreign_toplevel_handle_v1 *parent)
{
    (void)data; (void)h; (void)parent;
}

static const struct zwlr_foreign_toplevel_handle_v1_listener ft_handle_listener = {
    .title = ft_handle_title,
    .app_id = ft_handle_app_id,
    .output_enter = ft_handle_output_enter,
    .output_leave = ft_handle_output_leave,
    .state = ft_handle_state,
    .done = ft_handle_done,
    .closed = ft_handle_closed,
    .parent = ft_handle_parent,
};

static void ft_manager_toplevel(void *data,
                                struct zwlr_foreign_toplevel_manager_v1 *m,
                                struct zwlr_foreign_toplevel_handle_v1 *handle)
{
    (void)m;
    struct t2k_overlay *ov = data;
    struct t2k_ft_toplevel *t = calloc(1, sizeof(*t));
    if (!t) {
        zwlr_foreign_toplevel_handle_v1_destroy(handle);
        return;
    }
    t->ov = ov;
    t->handle = handle;
    t->id = ++ov->next_ft_id;
    t->next = ov->ft_toplevels;
    ov->ft_toplevels = t;
    zwlr_foreign_toplevel_handle_v1_add_listener(handle, &ft_handle_listener, t);
}

static void ft_manager_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *m)
{
    (void)m;
    struct t2k_overlay *ov = data;
    if (ov) ov->ft_manager = NULL;
}

static const struct zwlr_foreign_toplevel_manager_v1_listener ft_manager_listener = {
    .toplevel = ft_manager_toplevel,
    .finished = ft_manager_finished,
};

static void ovl_output_geometry(void *data, struct wl_output *output,
                                int32_t x, int32_t y, int32_t pw, int32_t ph,
                                int32_t subpixel, const char *make,
                                const char *model, int32_t transform)
{
    (void)output; (void)x; (void)y; (void)pw; (void)ph; (void)subpixel;
    (void)make; (void)model;
    struct ovl_wl_output *o = data;
    if (o) o->transform = transform;
}

static void ovl_output_mode(void *data, struct wl_output *output,
                            uint32_t flags, int32_t width, int32_t height,
                            int32_t refresh)
{
    (void)output; (void)refresh;
    struct ovl_wl_output *o = data;
    if (o && (flags & WL_OUTPUT_MODE_CURRENT)) {
        o->mode_w = width;
        o->mode_h = height;
    }
}

static void ovl_output_done(void *data, struct wl_output *output)
{
    (void)data; (void)output;
}

static void ovl_output_scale(void *data, struct wl_output *output, int32_t factor)
{
    (void)output;
    struct ovl_wl_output *o = data;
    if (o) o->scale_x = o->scale_y = factor > 0 ? factor : 1;
}

static void ovl_output_name(void *data, struct wl_output *output, const char *name)
{
    struct ovl_wl_output *o = data;
    if (!o || !name) return;
    snprintf(o->name, sizeof(o->name), "%s", name);
    o->has_name = true;
    if (o->ov && o->ov->target_output_name[0] &&
        strcmp(o->name, o->ov->target_output_name) == 0) {
        o->ov->target_output = output;
        T2K_INFO("overlay: bound target wl_output '%s' scale=%d transform=%d mode=%dx%d",
                 o->name, o->scale_x, o->transform, o->mode_w, o->mode_h);
    }
}

static void ovl_output_description(void *data, struct wl_output *output,
                                   const char *description)
{
    (void)data; (void)output; (void)description;
}

static const struct wl_output_listener ovl_output_listener = {
    .geometry = ovl_output_geometry,
    .mode = ovl_output_mode,
    .done = ovl_output_done,
    .scale = ovl_output_scale,
    .name = ovl_output_name,
    .description = ovl_output_description,
};

static void overlay_destroy_outputs(struct t2k_overlay *ov)
{
    if (!ov) return;
    struct ovl_wl_output *o = ov->outputs;
    while (o) {
        struct ovl_wl_output *next = o->next;
        if (o->output) {
            if (o->version >= 3)
                wl_output_release(o->output);
            else
                wl_output_destroy(o->output);
        }
        free(o);
        o = next;
    }
    ov->outputs = NULL;
    ov->target_output = NULL;
}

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
    } else if (strcmp(iface, "zwlr_foreign_toplevel_manager_v1") == 0 &&
               !ov->ft_manager) {
        uint32_t v = version < 3 ? version : 3;
        struct zwlr_foreign_toplevel_manager_v1 *m =
            wl_registry_bind(reg, name, &zwlr_foreign_toplevel_manager_v1_interface, v);
        if (m) {
            ov->ft_manager = m;
            zwlr_foreign_toplevel_manager_v1_add_listener(m, &ft_manager_listener, ov);
        }
    } else if (strcmp(iface, "wl_output") == 0) {
        uint32_t v = version < 4 ? version : 4;
        struct wl_output *out =
            wl_registry_bind(reg, name, &wl_output_interface, v);
        if (out) {
            struct ovl_wl_output *o = calloc(1, sizeof(*o));
            if (o) {
                o->ov = ov;
                o->output = out;
                o->global_name = name;
                o->version = v;
                o->scale_x = o->scale_y = 1;
                wl_output_add_listener(out, &ovl_output_listener, o);
                o->next = ov->outputs;
                ov->outputs = o;
            } else {
                if (v >= 3) wl_output_release(out);
                else wl_output_destroy(out);
            }
        }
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
    } else if (strcmp(iface, "zwp_relative_pointer_manager_v1") == 0 &&
               !ov->relative_pointer_manager) {
        ov->relative_pointer_manager =
            wl_registry_bind(reg, name, &zwp_relative_pointer_manager_v1_interface, 1);
    }
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)reg;
    struct t2k_overlay *ov = data;
    if (!ov) return;
    struct ovl_wl_output **pp = (struct ovl_wl_output **)&ov->outputs;
    while (*pp) {
        struct ovl_wl_output *o = *pp;
        if (o->global_name == name) {
            *pp = o->next;
            if (ov->target_output == o->output) {
                for (struct t2k_ft_toplevel *t = ov->ft_toplevels; t; t = t->next)
                    t->on_target = false;
                ov->target_output = NULL;
            }
            if (o->has_name && ov->target_output_name[0] &&
                strcmp(o->name, ov->target_output_name) == 0)
                T2K_INFO("overlay: target wl_output '%s' removed", o->name);
            if (o->output) {
                if (o->version >= 3)
                    wl_output_release(o->output);
                else
                    wl_output_destroy(o->output);
            }
            free(o);
            return;
        }
        pp = &o->next;
    }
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

/* Touchpad and mode-2 direct touch hand off from the virtual touch pointer to
 * the external mouse using a relative offset anchored at the last touch point.
 * Blocked mode leaves the external mouse at its own position. */
static bool cursor_handoff_mode(const struct t2k_overlay *ov)
{
    return ov && ov->cfg &&
           (ov->cfg->touch_mode == T2K_TOUCHPAD || ov->direct_touch);
}

/* Whether external-mouse motion currently uses the relative handoff path.
 * Mode 2 arms it on touch; pure-Wayland touchpad mode keeps it armed from the
 * start so external mouse motion always advances the virtual cursor from its
 * current position instead of parking the input hole under the physical
 * pointer. */
static bool cursor_handoff_active(const struct t2k_overlay *ov)
{
    if (!cursor_handoff_mode(ov)) return false;
    if (ov->cfg->touch_mode == T2K_TOUCHPAD) return true;
    if (ov->direct_touch) return true;
    return ov->touch_handoff_pending || ov->wayland_pointer_offset_active;
}

static void hide_soft_cursor(struct t2k_overlay *ov);
static bool query_xwayland_cursor_hidden(int *x, int *y);
static bool xwayland_cursor_hidden_by_app(const struct t2k_overlay *ov);
static bool xwayland_app_camera_cached(const struct t2k_overlay *ov);

static void handle_touch_down(struct t2k_overlay *ov, int32_t id,
                              double x, double y)
{
    if (ov->input_suppressed) return;
    ov->ext_pointer_active = false;
    if (cursor_handoff_mode(ov))
        ov->touch_handoff_pending = true;
    ov->last_touch_ms = t2k_mono_ms();
    if (ov->active_touch_count == 0) {
        if (!ov->editing && ov->direct_touch)
            ov->touch_camera = xwayland_cursor_hidden_by_app(ov);
        else
            ov->touch_camera = false;
    }
    ov->active_touch_count++;
    /* Mode 2 touchscreen/direct-touch hides the cursor during the gesture.
     * Mode 3 touchscreen_blocked is deliberately fully inert: screen touches
     * must not move, click, or hide the physical-mouse cursor.  While the
     * Touch2Key UI is open the pointer belongs to the GTK client and must
     * stay visible. */
    if (ov->cfg && ov->cfg->pointer.hide_on_touch &&
        (ov->cfg->touch_mode == T2K_TOUCHSCREEN || ov->direct_touch)) {
        ov->soft_cursor_touch_hidden = true;
        hide_soft_cursor(ov);
    }
    if (ov->touch_cb.down)
        ov->touch_cb.down(ov->touch_cb.ud, id, x, y);
}

static void handle_touch_move(struct t2k_overlay *ov, int32_t id,
                              double x, double y)
{
    if (ov->input_suppressed) return;
    ov->ext_pointer_active = false;
    if (cursor_handoff_mode(ov))
        ov->touch_handoff_pending = true;
    ov->last_touch_ms = t2k_mono_ms();
    /* Mode 3 touchscreen_blocked keeps the physical-mouse cursor visible. */
    if (ov->cfg &&
        (ov->cfg->touch_mode == T2K_TOUCHSCREEN || ov->direct_touch)) {
        if (ov->cfg->pointer.hide_on_touch) {
            ov->soft_cursor_touch_hidden = true;
            hide_soft_cursor(ov);
        } else if (!ov->touch_camera) {
            t2k_overlay_note_cursor_motion(ov);
        }
    }
    if (ov->touch_cb.move)
        ov->touch_cb.move(ov->touch_cb.ud, id, x, y);
}

static void handle_touch_up(struct t2k_overlay *ov, int32_t id)
{
    if (ov->input_suppressed) return;
    ov->ext_pointer_active = false;
    if (cursor_handoff_mode(ov))
        ov->touch_handoff_pending = true;
    ov->last_touch_ms = t2k_mono_ms();
    if (ov->active_touch_count > 0) ov->active_touch_count--;
    if (ov->active_touch_count == 0) ov->touch_camera = false;
    if (ov->touch_cb.up) ov->touch_cb.up(ov->touch_cb.ud, id);
}

static void handle_touch_cancel(struct t2k_overlay *ov)
{
    if (ov->input_suppressed) return;
    ov->ext_pointer_active = false;
    if (cursor_handoff_mode(ov))
        ov->touch_handoff_pending = true;
    ov->last_touch_ms = t2k_mono_ms();
    ov->active_touch_count = 0;
    ov->touch_camera = false;
    if (ov->touch_cb.cancel) ov->touch_cb.cancel(ov->touch_cb.ud);
}

static void handle_touch_frame(struct t2k_overlay *ov)
{
    if (ov->input_suppressed) return;
    if (ov->touch_cb.frame) ov->touch_cb.frame(ov->touch_cb.ud);
}

static void touch_down(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time,
                       struct wl_surface *surface, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    (void)touch; (void)serial; (void)time; (void)surface;
    struct t2k_overlay *ov = data;
    handle_touch_down(ov, id,
                      surface_to_native_x(ov, wl_fixed_to_double(x)),
                      surface_to_native_y(ov, wl_fixed_to_double(y)));
}

static void touch_up(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time, int32_t id)
{
    (void)touch; (void)serial; (void)time;
    struct t2k_overlay *ov = data;
    handle_touch_up(ov, id);
}

static void touch_motion(void *data, struct wl_touch *touch, uint32_t time, int32_t id,
                         wl_fixed_t x, wl_fixed_t y)
{
    (void)touch; (void)time;
    struct t2k_overlay *ov = data;
    handle_touch_move(ov, id,
                      surface_to_native_x(ov, wl_fixed_to_double(x)),
                      surface_to_native_y(ov, wl_fixed_to_double(y)));
}

static void touch_frame(void *data, struct wl_touch *touch)
{
    (void)touch;
    struct t2k_overlay *ov = data;
    handle_touch_frame(ov);
}

static void touch_cancel(void *data, struct wl_touch *touch)
{
    (void)touch;
    struct t2k_overlay *ov = data;
    handle_touch_cancel(ov);
}

static const struct wl_touch_listener touch_listener = {
    .down = touch_down,
    .up = touch_up,
    .motion = touch_motion,
    .frame = touch_frame,
    .cancel = touch_cancel,
};

static bool touch_gate_active(const struct t2k_overlay *ov)
{
    return ov && ov->heartbeat_enabled;
}

static void overlay_gate_clear_queue(struct t2k_overlay *ov)
{
    if (!ov) return;
    ov->gate_head = 0;
    ov->gate_count = 0;
    ov->gate_open_token = 0;
    ov->gate_open_requested = false;
}

static void overlay_gate_destroy_callbacks(struct t2k_overlay *ov)
{
    if (!ov) return;
    for (int i = 0; i < T2K_OVERLAY_GATE_FRAMES; i++) {
        struct t2k_overlay_gate_cb *g = &ov->gate_cbs[i];
        if (g->cb) {
            wl_callback_destroy((struct wl_callback *)g->cb);
            g->cb = NULL;
        }
        g->ov = NULL;
        g->token = 0;
        g->request_ms = 0;
    }
}

static void gate_frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)time;
    struct t2k_overlay_gate_cb *g = data;
    if (!g) {
        if (cb) wl_callback_destroy(cb);
        return;
    }
    struct t2k_overlay *ov = g->ov;
    uint32_t token = g->token;
    if (cb) wl_callback_destroy(cb);
    g->cb = NULL;
    g->ov = NULL;
    g->token = 0;
    g->request_ms = 0;
    if (ov && g->sync && (ov->focus_seq != g->focus_seq || !gate_visible_view(ov))) {
        ov->gate_invalidated = true;
        return;
    }
    if (ov && token > ov->gate_validated_token) {
        ov->gate_validated_token = token;
        ov->gate_last_ok_ms = t2k_mono_ms();
    }
}

static const struct wl_callback_listener gate_callback_listener = {
    .done = gate_frame_done,
};

static void gate_enqueue(struct t2k_overlay *ov, int kind, int id,
                         double x, double y)
{
    if (!ov) return;
    if (ov->input_suppressed || ov->output_lost || ov->failed)
        return;
    ov->gate_raw_seen = true;
    if (kind == T2K_GATE_TOUCH_FRAME && ov->gate_count == 0)
        return;
    if (ov->gate_overflow) return;
    if (ov->gate_count >= T2K_OVERLAY_GATE_EVENTS) {
        ov->gate_overflow = true;
        overlay_gate_clear_queue(ov);
        T2K_WARN("overlay: raw-touch validation queue overflow; pausing");
        return;
    }
    if (!ov->gate_open_token || ov->gate_open_requested) {
        uint32_t t = ++ov->gate_token_counter;
        if (t == 0) t = ++ov->gate_token_counter;
        ov->gate_open_token = t;
        ov->gate_open_requested = false;
    }
    int idx = (ov->gate_head + ov->gate_count) % T2K_OVERLAY_GATE_EVENTS;
    struct t2k_overlay_gate_event *ev = &ov->gate_q[idx];
    ev->kind = kind;
    ev->id = id;
    ev->x = x;
    ev->y = y;
    ev->token = ov->gate_open_token;
    ev->enqueue_ms = t2k_mono_ms();
    ov->gate_count++;
}

void t2k_overlay_gate_touch_down(struct t2k_overlay *ov, int id,
                                 double x, double y)
{
    if (!ov) return;
    if (!touch_gate_active(ov)) {
        handle_touch_down(ov, id, x, y);
        return;
    }
    gate_enqueue(ov, T2K_GATE_TOUCH_DOWN, id, x, y);
}

void t2k_overlay_gate_touch_move(struct t2k_overlay *ov, int id,
                                 double x, double y)
{
    if (!ov) return;
    if (!touch_gate_active(ov)) {
        handle_touch_move(ov, id, x, y);
        return;
    }
    gate_enqueue(ov, T2K_GATE_TOUCH_MOVE, id, x, y);
}

void t2k_overlay_gate_touch_up(struct t2k_overlay *ov, int id)
{
    if (!ov) return;
    if (!touch_gate_active(ov)) {
        handle_touch_up(ov, id);
        return;
    }
    gate_enqueue(ov, T2K_GATE_TOUCH_UP, id, 0.0, 0.0);
}

void t2k_overlay_gate_touch_cancel(struct t2k_overlay *ov)
{
    if (!ov) return;
    if (!touch_gate_active(ov)) {
        handle_touch_cancel(ov);
        return;
    }
    gate_enqueue(ov, T2K_GATE_TOUCH_CANCEL, 0, 0.0, 0.0);
}

void t2k_overlay_gate_touch_frame(struct t2k_overlay *ov)
{
    if (!ov) return;
    if (!touch_gate_active(ov)) {
        handle_touch_frame(ov);
        return;
    }
    gate_enqueue(ov, T2K_GATE_TOUCH_FRAME, 0, 0.0, 0.0);
}

void t2k_overlay_touch_gate_kick(struct t2k_overlay *ov)
{
    if (!ov || !touch_gate_active(ov) || !ov->hb_configured ||
        !ov->hb_surface || !ov->display)
        return;
    if (ov->gate_overflow || ov->gate_count == 0 ||
        !ov->gate_open_token || ov->gate_open_requested)
        return;
    int slot = -1;
    for (int i = 0; i < T2K_OVERLAY_GATE_FRAMES; i++) {
        if (!ov->gate_cbs[i].cb) { slot = i; break; }
    }
    if (slot < 0) {
        ov->gate_overflow = true;
        overlay_gate_clear_queue(ov);
        T2K_WARN("overlay: too many pending touch validation frames; pausing");
        return;
    }
    /* Never let a sync overtake an outstanding frame batch. */
    bool sync = gate_visible_view(ov);
    for (int i = 0; sync && i < T2K_OVERLAY_GATE_FRAMES; i++)
        if (ov->gate_cbs[i].cb && !ov->gate_cbs[i].sync) sync = false;
    struct wl_callback *cb = sync ? wl_display_sync(ov->display)
        : wl_surface_frame((struct wl_surface *)ov->hb_surface);
    if (!cb) {
        ov->gate_overflow = true;
        overlay_gate_clear_queue(ov);
        T2K_WARN("overlay: cannot request touch validation frame; pausing");
        return;
    }
    struct t2k_overlay_gate_cb *g = &ov->gate_cbs[slot];
    g->ov = ov;
    g->cb = cb;
    g->token = ov->gate_open_token;
    g->sync = sync;
    g->focus_seq = ov->focus_seq;
    g->request_ms = t2k_mono_ms();
    wl_callback_add_listener(cb, &gate_callback_listener, g);
    ov->gate_open_requested = true;
    if (sync) {
        wl_display_flush(ov->display);
        return;
    }
    wl_surface_damage((struct wl_surface *)ov->hb_surface, 0, 0, 1, 1);
    wl_surface_commit((struct wl_surface *)ov->hb_surface);
    wl_display_flush((struct wl_display *)ov->display);
    ov->hb_last_commit_ms = t2k_mono_ms();
}

bool t2k_overlay_touch_gate_pump(struct t2k_overlay *ov)
{
    if (!ov) return false;
    if (ov->input_suppressed || ov->output_lost || ov->failed) {
        overlay_gate_clear_queue(ov);
        return false;
    }
    if (!ov->configured) return false;
    bool released = false;
    while (ov->gate_count > 0) {
        struct t2k_overlay_gate_event *ev = &ov->gate_q[ov->gate_head];
        if (ev->token > ov->gate_validated_token) break;
        struct t2k_overlay_gate_event copy = *ev;
        ov->gate_head = (ov->gate_head + 1) % T2K_OVERLAY_GATE_EVENTS;
        ov->gate_count--;
        released = true;
        switch (copy.kind) {
        case T2K_GATE_TOUCH_DOWN:
            handle_touch_down(ov, copy.id, copy.x, copy.y);
            break;
        case T2K_GATE_TOUCH_MOVE:
            handle_touch_move(ov, copy.id, copy.x, copy.y);
            break;
        case T2K_GATE_TOUCH_UP:
            handle_touch_up(ov, copy.id);
            break;
        case T2K_GATE_TOUCH_CANCEL:
            handle_touch_cancel(ov);
            break;
        case T2K_GATE_TOUCH_FRAME:
            handle_touch_frame(ov);
            break;
        default:
            break;
        }
    }
    if (ov->gate_count == 0) {
        ov->gate_open_token = 0;
        ov->gate_open_requested = false;
    } else if (released) {
        t2k_overlay_touch_gate_kick(ov);
    }
    return released;
}

void t2k_overlay_touch_gate_clear(struct t2k_overlay *ov)
{
    if (!ov) return;
    overlay_gate_destroy_callbacks(ov);
    overlay_gate_clear_queue(ov);
    ov->gate_overflow = false;
    ov->gate_invalidated = false;
}

bool t2k_overlay_touch_gate_needs_pause(struct t2k_overlay *ov, uint64_t now_ms)
{
    if (!ov || !touch_gate_active(ov)) return false;
    if (ov->gate_invalidated) {
        t2k_overlay_touch_gate_clear(ov);
        return true;
    }
    if (ov->gate_overflow) {
        ov->gate_overflow = false;
        overlay_gate_clear_queue(ov);
        return true;
    }
    if (ov->gate_count <= 0) return false;
    uint64_t oldest = ov->gate_q[ov->gate_head].enqueue_ms;
    if (now_ms >= oldest + TOUCH_GATE_TIMEOUT_MS) {
        unsigned pending = (unsigned)ov->gate_count;
        overlay_gate_clear_queue(ov);
        T2K_WARN("overlay: touch validation frame timed out (%u pending event(s)); treating compositor as locked/stalled",
                 pending);
        return true;
    }
    return false;
}

uint64_t t2k_overlay_touch_gate_remaining_ms(const struct t2k_overlay *ov,
                                             uint64_t now_ms)
{
    if (!ov || !touch_gate_active(ov) || ov->gate_overflow)
        return 0;
    if (ov->gate_count <= 0) return UINT64_MAX;
    uint64_t oldest = ov->gate_q[ov->gate_head].enqueue_ms;
    uint64_t deadline = oldest + TOUCH_GATE_TIMEOUT_MS;
    return deadline > now_ms ? deadline - now_ms : 0;
}

static void update_soft_cursor_ex(struct t2k_overlay *ov, double x, double y,
                                  bool publish);
static void update_soft_cursor(struct t2k_overlay *ov, double x, double y);
static void note_cursor_motion(struct t2k_overlay *ov);

/* Remap a bounded host-pointer coordinate h in [0,max] to the logical cursor
 * position after a touch anchor (h0 -> t). On a side where the host pointer
 * has enough room, keep 1:1 relative motion and clamp at the natural logical
 * edge. On a side where the host has less room than the cursor needs to reach
 * the logical edge, scale that side smoothly so the host edge maps exactly to
 * the logical edge, avoiding an invisible early wall. */
static double remap_anchored_axis(double h, double h0, double t, double max)
{
    if (max <= 0.0) return 0.0;
    if (h < 0.0) h = 0.0;
    if (h > max) h = max;
    if (h0 < 0.0) h0 = 0.0;
    if (h0 > max) h0 = max;
    if (t < 0.0) t = 0.0;
    if (t > max) t = max;
    if (h <= h0) {
        if (t <= h0) {
            double v = t - (h0 - h);
            return v < 0.0 ? 0.0 : v;
        }
        if (h0 <= 0.0) return t;
        double v = t * (h / h0);
        return v > max ? max : v;
    }
    double host_room = max - h0;
    double logic_room = max - t;
    if (logic_room <= host_room) {
        double v = t + (h - h0);
        return v > max ? max : v;
    }
    if (host_room <= 0.0) return t;
    double v = t + logic_room * ((h - h0) / host_room);
    return v > max ? max : v;
}

/* Recent virtual-pointer warps can be echoed back to the overlay as pointer
 * events near the target coordinate (a few pixels off due to compositor
 * normalization). Filter only such recent self events; never use a long
 * target history, which could swallow real mouse motion. */
static bool vptr_recent_echo(const struct t2k_overlay *ov, double nx, double ny)
{
    if (!ov || !ov->vptr_expected_valid || !ov->last_vptr_ms) return false;
    uint64_t now = t2k_mono_ms();
    if (now > ov->last_vptr_ms + 40) return false;
    if (fabs(nx - ov->vptr_expected_x) > 5.0 ||
        fabs(ny - ov->vptr_expected_y) > 5.0)
        return false;
    if (ov->have_ptr_pos &&
        fabs(ov->vptr_expected_x - ov->last_ptr_x) <= 8.0 &&
        fabs(ov->vptr_expected_y - ov->last_ptr_y) <= 8.0)
        return false;
    return true;
}

static void bridge_external_pointer(struct t2k_overlay *ov, double nx, double ny)
{
    if (!ov || !ov->configured || ov->width <= 0 || ov->height <= 0) return;
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    if (nx > ov->width - 1) nx = ov->width - 1;
    if (ny > ov->height - 1) ny = ov->height - 1;
    double dx = ov->have_ptr_pos ? nx - ov->last_ptr_x : 0.0;
    double dy = ov->have_ptr_pos ? ny - ov->last_ptr_y : 0.0;
    ov->last_ptr_x = nx;
    ov->last_ptr_y = ny;
    ov->have_ptr_pos = true;
    ov->ext_pointer_active = true;
    if (fabs(dx) > 0.01 || fabs(dy) > 0.01) {
        if (ov->compositor_cursor)
            T2K_INFO("overlay: bridge compositor external nx=%.1f ny=%.1f dx=%.1f dy=%.1f anchored=%d",
                     nx, ny, dx, dy, anchored_pointer_mode(ov) ? 1 : 0);
        t2k_overlay_note_cursor_motion(ov);
    }
    if (anchored_pointer_mode(ov)) {
        /* Anchored direct-touch/blocked software-cursor mode runs in a
         * single-seat nested labwc. Absolute host-pointer events are
         * translated through an anchor so the first mouse movement continues
         * from the touch/center point, while the full host range still maps
         * onto the full logical screen without early walls. */
        double target_x = nx;
        double target_y = ny;
        if (ov->touch_anchor_valid) {
            if (!ov->touch_anchor_have_host) {
                ov->touch_anchor_host_x = nx;
                ov->touch_anchor_host_y = ny;
                ov->touch_anchor_have_host = true;
            }
            double max_x = ov->width > 0 ? ov->width - 1 : 0;
            double max_y = ov->height > 0 ? ov->height - 1 : 0;
            double in_hx = ov->touch_anchor_host_x;
            double in_hy = ov->touch_anchor_host_y;
            target_x = remap_anchored_axis(nx, ov->touch_anchor_host_x,
                                           ov->touch_anchor_x, max_x);
            target_y = remap_anchored_axis(ny, ov->touch_anchor_host_y,
                                           ov->touch_anchor_y, max_y);
            /* When the logical cursor is clamped at an edge while the host
             * pointer keeps moving, slide the host anchor with it. Reversing
             * direction then leaves the edge immediately instead of crossing
             * a dead zone first, while the full host range still maps onto
             * the full logical axis. */
            bool rebased = false;
            if (target_x <= 0.0) {
                ov->touch_anchor_host_x = nx + ov->touch_anchor_x;
                if (ov->touch_anchor_host_x < 0.0) ov->touch_anchor_host_x = 0.0;
                if (ov->touch_anchor_host_x > max_x) ov->touch_anchor_host_x = max_x;
                rebased = true;
            } else if (target_x >= max_x) {
                ov->touch_anchor_host_x = nx - (max_x - ov->touch_anchor_x);
                if (ov->touch_anchor_host_x < 0.0) ov->touch_anchor_host_x = 0.0;
                if (ov->touch_anchor_host_x > max_x) ov->touch_anchor_host_x = max_x;
                rebased = true;
            }
            if (target_y <= 0.0) {
                ov->touch_anchor_host_y = ny + ov->touch_anchor_y;
                if (ov->touch_anchor_host_y < 0.0) ov->touch_anchor_host_y = 0.0;
                if (ov->touch_anchor_host_y > max_y) ov->touch_anchor_host_y = max_y;
                rebased = true;
            } else if (target_y >= max_y) {
                ov->touch_anchor_host_y = ny - (max_y - ov->touch_anchor_y);
                if (ov->touch_anchor_host_y < 0.0) ov->touch_anchor_host_y = 0.0;
                if (ov->touch_anchor_host_y > max_y) ov->touch_anchor_host_y = max_y;
                rebased = true;
            }
        }
        if (!ov->x_cursor_hidden) {
            ov->soft_cursor_hidden = false;
            ov->soft_cursor_touch_hidden = false;
        }
        t2k_overlay_set_pointer_hole(ov, true, target_x, target_y);
        t2k_overlay_vpointer_motion_absolute(ov, target_x, target_y);
        return;
    }
    if (ov->soft_cursor_hidden) {
        ov->soft_cursor_hidden = false;
        ov->soft_cursor_touch_hidden = false;
    }
    if (cursor_handoff_active(ov)) {
        double logical_x = ov->pointer_hole_active
            ? ov->pointer_hole_x : ov->soft_x;
        double logical_y = ov->pointer_hole_active
            ? ov->pointer_hole_y : ov->soft_y;
        if (fabs(dx) > 256.0 || fabs(dy) > 256.0) {
            /* A delayed virtual-pointer/focus event can arrive with an
             * absolute coordinate from the other pointer position. It is
             * not a plausible single physical mouse delta; consume it as a
             * new raw baseline but keep the visible cursor anchored. */
            ov->wayland_pointer_offset_active = true;
            ov->touch_handoff_pending = false;
            t2k_overlay_set_pointer_hole(ov, true, logical_x, logical_y);
            if (!ov->compositor_cursor)
                update_soft_cursor(ov, logical_x, logical_y);
            t2k_overlay_vpointer_motion_absolute(ov, logical_x, logical_y);
            return;
        }
        /* A physical mouse keeps its pre-touch absolute position while the
         * virtual touch cursor has moved elsewhere. Keep applying relative
         * deltas until this session ends: a single event near the logical
         * cursor may be a virtual-pointer echo, not proof the physical device
         * has caught up. */
        double target_x = logical_x + dx;
        double target_y = logical_y + dy;
        if (target_x < 0) target_x = 0;
        if (target_y < 0) target_y = 0;
        if (target_x > ov->width - 1) target_x = ov->width - 1;
        if (target_y > ov->height - 1) target_y = ov->height - 1;
        ov->wayland_pointer_offset_active = true;
        ov->touch_handoff_pending = false;
        t2k_overlay_set_pointer_hole(ov, true, target_x, target_y);
        if (!ov->compositor_cursor)
            update_soft_cursor(ov, target_x, target_y);
        t2k_overlay_vpointer_motion_absolute(ov, target_x, target_y);
        return;
    }
    /* The compositor has already moved the real Wayland pointer to nx,ny.
     * Replaying that event through the virtual pointer races the physical
     * pointer, repeatedly changes focus, and can trap it at the input-region
     * aperture. Move only the aperture; the next physical events then pass
     * through to the application naturally. */
    t2k_overlay_set_pointer_hole(ov, true, nx, ny);
    if (!ov->compositor_cursor)
        update_soft_cursor(ov, nx, ny);
}

/* Move the Wayland-handoff software cursor by a relative pointer delta. */
static void wayland_handoff_move(struct t2k_overlay *ov, double dx, double dy)
{
    if (!ov || (dx == 0.0 && dy == 0.0)) return;
    /* Pointer-locked camera mode consumes relative motion directly.  Do not
     * re-anchor the pass-through hole or touch cursor here: while locked the
     * compositor cursor stays fixed, and warping/hole churn is seen by the
     * game as a large camera jump. */
    if (ov->compositor_cursor && !ov->nested_input &&
        ((ov->active_touch_count > 0 && ov->touch_camera) ||
         xwayland_app_camera_cached(ov))) {
        ov->touch_handoff_pending = false;
        ov->wayland_pointer_offset_active = true;
        t2k_overlay_vpointer_motion_relative(ov, dx, dy);
        return;
    }
    if (ov->x_cursor_hidden && !ov->pointer_on_overlay) {
        ov->touch_handoff_pending = false;
        ov->wayland_pointer_offset_active = true;
        ov->soft_cursor_hidden = true;
        t2k_overlay_vpointer_motion_relative(ov, dx, dy);
        t2k_overlay_note_cursor_motion(ov);
        return;
    }
    if (ov->compositor_cursor &&
        (ov->compositor_capture_hidden || ov->compositor_cursor_auto_hidden ||
         ov->soft_cursor_hidden || ov->soft_cursor_touch_hidden))
        note_cursor_motion(ov);
    double logical_x, logical_y;
    if (ov->compositor_cursor && ov->pointer_hole_pos_valid) {
        logical_x = ov->pointer_hole_x;
        logical_y = ov->pointer_hole_y;
    } else {
        logical_x = ov->pointer_hole_active
            ? ov->pointer_hole_x : ov->soft_x;
        logical_y = ov->pointer_hole_active
            ? ov->pointer_hole_y : ov->soft_y;
    }
    if (ov->compositor_cursor) {
        double bx = logical_x, by = logical_y;
        if (t2k_overlay_prepare_xwayland_relative_motion(ov, &bx, &by)) {
            logical_x = bx;
            logical_y = by;
        }
    }
    double target_x = logical_x + dx;
    double target_y = logical_y + dy;
    if (target_x < 0) target_x = 0;
    if (target_y < 0) target_y = 0;
    if (target_x > ov->width - 1) target_x = ov->width - 1;
    if (target_y > ov->height - 1) target_y = ov->height - 1;
    if (ov->compositor_cursor)
        T2K_INFO("overlay: handoff dx=%.1f dy=%.1f base=%.1f,%.1f target=%.1f,%.1f active=%d",
                 dx, dy, logical_x, logical_y, target_x, target_y,
                 ov->pointer_hole_active ? 1 : 0);
    ov->touch_handoff_pending = false;
    ov->wayland_pointer_offset_active = true;
    ov->soft_cursor_hidden = false;
    ov->soft_cursor_touch_hidden = false;
    if (ov->compositor_cursor)
        t2k_overlay_set_pointer_hole_pair(ov, true, target_x, target_y,
                                          logical_x, logical_y);
    else
        t2k_overlay_set_pointer_hole(ov, true, target_x, target_y);
    if (ov->cfg && ov->cfg->touch_mode == T2K_TOUCHPAD &&
        !ov->compositor_cursor) {
        /* In nested labwc the physical host pointer and virtual pointer share
         * one seat cursor. Move the virtual pointer to the software cursor's
         * logical position so hover/click target matches what is displayed. */
        t2k_overlay_vpointer_motion_absolute(ov, target_x, target_y);
    } else {
        t2k_overlay_vpointer_motion_relative(ov, dx, dy);
    }
    if (!ov->compositor_cursor)
        update_soft_cursor(ov, target_x, target_y);
    t2k_overlay_note_cursor_motion(ov);
}

static bool vptr_event_is_self(const struct t2k_overlay *ov, double nx, double ny)
{
    if (!ov || !ov->vptr_expected_valid) return false;
    uint64_t now = t2k_mono_ms();
    for (size_t i = 0; i < sizeof(ov->vptr_hist_ms) / sizeof(ov->vptr_hist_ms[0]); i++) {
        uint64_t t = ov->vptr_hist_ms[i];
        if (t == 0) continue;
        if (now > t + 150) continue;
        if (fabs(nx - ov->vptr_hist_x[i]) <= 4.0 &&
            fabs(ny - ov->vptr_hist_y[i]) <= 4.0)
            return true;
    }
    return false;
}

static void note_vptr_target(struct t2k_overlay *ov, double x, double y)
{
    if (!ov) return;
    ov->vptr_expected_x = x;
    ov->vptr_expected_y = y;
    ov->vptr_expected_valid = true;
    uint64_t now = t2k_mono_ms();
    ov->last_vptr_ms = now;
    int n = (int)(sizeof(ov->vptr_hist_ms) / sizeof(ov->vptr_hist_ms[0]));
    if (ov->vptr_hist_head < 0 || ov->vptr_hist_head >= n)
        ov->vptr_hist_head = 0;
    int idx = ov->vptr_hist_head;
    ov->vptr_hist_x[idx] = x;
    ov->vptr_hist_y[idx] = y;
    ov->vptr_hist_ms[idx] = now;
    ov->vptr_hist_head = (idx + 1) % n;
}

static void note_vptr_sent_delta(struct t2k_overlay *ov, double dx, double dy,
                                 double sx, double sy)
{
    if (!ov) return;
    double ldx = dx * sx, ldy = dy * sy;
    if (fabs(ldx) < 0.001 && fabs(ldy) < 0.001) return;
    int n = (int)(sizeof(ov->vptr_sent_ms) / sizeof(ov->vptr_sent_ms[0]));
    int idx = ov->vptr_sent_head;
    if (idx < 0 || idx >= n) idx = 0;
    ov->vptr_sent_dx[idx] = ldx;
    ov->vptr_sent_dy[idx] = ldy;
    ov->vptr_sent_ms[idx] = t2k_mono_ms();
    ov->vptr_sent_head = (idx + 1) % n;
}

static bool vptr_delta_is_echo(const struct t2k_overlay *ov, double ldx, double ldy)
{
    if (!ov) return false;
    uint64_t now = t2k_mono_ms();
    size_t n = sizeof(ov->vptr_sent_ms) / sizeof(ov->vptr_sent_ms[0]);
    for (size_t i = 0; i < n; i++) {
        uint64_t t = ov->vptr_sent_ms[i];
        if (t == 0 || now > t + 60) continue;
        if (fabs(ldx - ov->vptr_sent_dx[i]) <= 0.75 &&
            fabs(ldy - ov->vptr_sent_dy[i]) <= 0.75) {
            ((struct t2k_overlay *)ov)->vptr_sent_ms[i] = 0;
            return true;
        }
    }
    return false;
}

static void ov_ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                         struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y)
{
    (void)p; (void)serial; (void)surface;
    struct ovl_seat_ctx *sc = data;
    struct t2k_overlay *ov = sc ? sc->ov : NULL;
    if (!ov) return;
    if (ov->nested_input || ov->input_suppressed) return;
    bool host_pointer = is_isolated_handoff_seat(ov, sc);
    if (host_pointer) {
        sc->enter_serial = serial;
        sc->using_theme = false;
        if (ov->cfg && ov->compositor_cursor) {
            T2K_INFO("overlay: hide host pointer cursor enter serial=%u", serial);
            /* The physical mouse has its own isolated Sway seat solely to
             * feed relative motion into the seat0 virtual pointer.  Its real
             * seat cursor is a redundant ghost that does not drive clicks;
             * keep it hidden so only the effective cursor is visible. */
            hide_pointer_cursor(ov, p, serial);
        }
        /* This seat's absolute pointer position is unrelated to the logical
         * cursor: relative motion is consumed by the handoff path.  Never let
         * its enter reposition the logical hole or feed the touch probe. */
        return;
    }
    double nx = surface_to_native_x(ov, wl_fixed_to_double(x));
    double ny = surface_to_native_y(ov, wl_fixed_to_double(y));
    if (touch_recent(ov) && ov->touch_probe_mode &&
        !ov->compositor_capture_hidden) {
        /* Native Sway touchpad: pointer focus may cross onto the overlay
         * while a touch gesture moves the virtual pointer. Track the real
         * cursor position even for our own virtual-pointer event so the
         * pass-through hole follows it and game focus is restored. */
        ov->touch_probe_x = nx;
        ov->touch_probe_y = ny;
        ov->touch_probe_pending = true;
        ov->pointer_on_overlay = true;
        ov->last_overlay_ptr_ms = t2k_mono_ms();
        return;
    }
    ov->pointer_on_overlay = true;
    ov->last_overlay_ptr_ms = t2k_mono_ms();
    bool compositor_hidden = ov->compositor_cursor &&
        (ov->compositor_capture_hidden || ov->compositor_cursor_auto_hidden ||
         ov->soft_cursor_hidden || ov->soft_cursor_touch_hidden);
    if (ov->cfg && ov->cfg->touch_mode == T2K_TOUCHPAD &&
        ov->compositor_cursor && !host_pointer) {
        sc->enter_serial = serial;
        if (compositor_hidden) {
            sc->using_theme = false;
            hide_pointer_cursor(ov, p, serial);
        } else {
            sc->using_theme = true;
            set_theme_pointer_cursor(ov, p, serial);
        }
    } else if (compositor_hidden && !host_pointer) {
        sc->enter_serial = serial;
        sc->using_theme = false;
        hide_pointer_cursor(ov, p, serial);
    }
    /* A moving input-region aperture repeatedly transfers pointer focus
     * between this overlay and the app underneath it. On re-entry, Wayland
     * provides the current position even if no motion event follows; sync the
     * software cursor now instead of leaving it at the last pre-leave point. */
    if (ov->cfg && !ov->compositor_cursor && ov->ext_pointer_active &&
        !cursor_handoff_active(ov) &&
        !touch_recent(ov)) {
        update_soft_cursor(ov, nx, ny);
    }
    if (vptr_event_is_self(ov, nx, ny) && !anchored_pointer_mode(ov)) return;
    if (anchored_pointer_mode(ov)) {
        /* Ignore the initial synthetic enter from layer-surface mapping. */
        if (!ov->direct_touch_initial_enter_skipped) {
            ov->direct_touch_initial_enter_skipped = true;
            return;
        }
        if (vptr_recent_echo(ov, nx, ny)) return;
        ov->direct_touch_pointer_seen = true;
        /* Physical pointer events in anchored mode are absolute host
         * coordinates; bridge applies only the displacement from the last
         * host baseline and keeps the logical cursor anchored. Process enter
         * as well so no host motion is lost when focus switches between the
         * overlay and the game. */
        bridge_external_pointer(ov, nx, ny);
        return;
    }
    if (touch_recent(ov)) {
        if (ov->touch_probe_mode) {
            ov->touch_probe_x = nx;
            ov->touch_probe_y = ny;
            ov->touch_probe_pending = true;
            return;
        }
        /* In non-anchored touchpad mode the host compositor may synthesize
         * wl_pointer motion from the touchscreen gesture. Anchored touchpad
         * mode handles absolute host-pointer events directly. */
        if (ov->cfg && ov->cfg->touch_mode == T2K_TOUCHPAD &&
            !anchored_pointer_mode(ov))
            return;
        if (vptr_event_is_self(ov, nx, ny)) return;
        /* External mouse entered/remained over overlay while a touch control
         * (e.g. joystick) is held: record it so subsequent motion/buttons are
         * bridged instead of being dropped for the whole touch duration. */
        ov->last_ptr_x = nx;
        ov->last_ptr_y = ny;
        ov->have_ptr_pos = true;
        return;
    }
    if (!cursor_handoff_active(ov)) {
        ov->last_ptr_x = nx;
        ov->last_ptr_y = ny;
        ov->have_ptr_pos = true;
    }
}
static void ov_ptr_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *surface)
{
    (void)p; (void)serial; (void)surface;
    struct ovl_seat_ctx *sc = data;
    struct t2k_overlay *ov = sc ? sc->ov : NULL;
    if (!ov) return;
    if (ov->nested_input) return;
    if (is_isolated_handoff_seat(ov, sc)) return;
    ov->pointer_on_overlay = false;
    if (sc) sc->using_theme = false;
    if (ov->cfg && ov->cfg->touch_mode == T2K_TOUCHPAD &&
        ov->compositor_cursor && !is_isolated_handoff_seat(ov, sc)) {
        detach_theme_pointer_cursor(ov);
    }
}
static void ov_ptr_motion(void *data, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
    (void)p; (void)t;
    struct ovl_seat_ctx *sc = data;
    struct t2k_overlay *ov = sc ? sc->ov : NULL;
    if (!ov) return;
    if (ov->nested_input || ov->input_suppressed) return;
    if (is_isolated_handoff_seat(ov, sc)) return;
    double nx = surface_to_native_x(ov, wl_fixed_to_double(x));
    double ny = surface_to_native_y(ov, wl_fixed_to_double(y));
    bool recent_touch = touch_recent(ov);
    bool handoff = cursor_handoff_active(ov);
    bool self = vptr_event_is_self(ov, nx, ny);
    ov->last_overlay_ptr_ms = t2k_mono_ms();
    if (anchored_pointer_mode(ov)) {
        if (vptr_recent_echo(ov, nx, ny)) return;
        ov->direct_touch_initial_enter_skipped = true;
        ov->direct_touch_pointer_seen = true;
    }
    if (recent_touch && ov->touch_probe_mode &&
        !ov->compositor_capture_hidden) {
        ov->touch_probe_x = nx;
        ov->touch_probe_y = ny;
        ov->touch_probe_pending = true;
        return;
    }
    /* In anchored mode the moving aperture already keeps virtual-pointer
     * echoes away from the overlay. Do not drop absolute physical events just
     * because they happen to pass near a recent virtual-pointer target; that
     * used to create an invisible wall where real mouse motion was swallowed
     * and then jumped across. */
    if (self && !anchored_pointer_mode(ov)) return;
    if (recent_touch) {
        if (ov->cfg && ov->cfg->touch_mode == T2K_TOUCHPAD &&
            !anchored_pointer_mode(ov))
            return;
    }
    /* Once touch handoff uses a virtual cursor, absolute coordinates can
     * stop changing at an output edge even while the physical mouse keeps
     * moving. In that case the relative-pointer callback is the authoritative
     * source; avoid applying the clamped absolute event as well. The same
     * applies to a host pointer isolated on its own Sway seat. */
    if ((handoff || is_isolated_handoff_seat(ov, sc)) &&
        ov->relative_pointer_manager && !anchored_pointer_mode(ov))
        return;
    bridge_external_pointer(ov, nx, ny);
}
static bool vptr_echo_consume(struct t2k_overlay *ov, uint32_t button, bool pressed)
{
    if (!ov) return false;
    uint64_t now = t2k_mono_ms();
    for (int i = 0; i < ov->n_vptr_echo; ) {
        if (now > ov->vptr_echo[i].ms + 25) {
            ov->vptr_echo[i] = ov->vptr_echo[--ov->n_vptr_echo];
            continue;
        }
        if (ov->vptr_echo[i].button == button &&
            ov->vptr_echo[i].pressed == pressed) {
            ov->vptr_echo[i] = ov->vptr_echo[--ov->n_vptr_echo];
            return true;
        }
        i++;
    }
    return false;
}

static void vptr_echo_record(struct t2k_overlay *ov, uint32_t button, bool pressed)
{
    if (!ov) return;
    uint64_t now = t2k_mono_ms();
    for (int i = 0; i < ov->n_vptr_echo; ) {
        if (now > ov->vptr_echo[i].ms + 25)
            ov->vptr_echo[i] = ov->vptr_echo[--ov->n_vptr_echo];
        else
            i++;
    }
    if (ov->n_vptr_echo >= (int)(sizeof(ov->vptr_echo) / sizeof(ov->vptr_echo[0])))
        ov->n_vptr_echo = (int)(sizeof(ov->vptr_echo) / sizeof(ov->vptr_echo[0])) - 1;
    int i = ov->n_vptr_echo++;
    ov->vptr_echo[i].button = button;
    ov->vptr_echo[i].pressed = pressed;
    ov->vptr_echo[i].ms = now;
}

static void ov_ptr_button(void *data, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t st)
{
    (void)p; (void)s; (void)t;
    struct ovl_seat_ctx *sc = data;
    struct t2k_overlay *ov = sc ? sc->ov : NULL;
    if (!ov) return;
    if (ov->nested_input || ov->input_suppressed) return;
    bool host_pointer = sc && strcmp(sc->name, "touch2key-mouse") == 0;
    bool pressed = st == WL_POINTER_BUTTON_STATE_PRESSED;
    if (host_pointer) {
        /* Physical mouse on its own seat: never suppress quick releases as
         * if they were echoes, and click at the current virtual cursor. */
        if (!ov->vpointer) return;
        if (ov->soft_pos_valid)
            t2k_overlay_set_pointer_hole(ov, true, ov->soft_x, ov->soft_y);
        t2k_overlay_vpointer_button(ov, b, pressed);
        return;
    }
    /* Our own virtual-pointer button can be echoed back to this client when
     * the overlay has pointer focus. Consume only a matching state echo; a
     * physical release is never dropped just because it arrives quickly. */
    if (vptr_echo_consume(ov, b, pressed)) return;
    T2K_INFO("overlay pointer button code=0x%x state=%s", b,
             pressed ? "down" : "up");
    if (touch_recent(ov) && ov->cfg &&
        ov->cfg->touch_mode == T2K_TOUCHPAD && !anchored_pointer_mode(ov))
        return;
    if (touch_recent(ov) && ov->touch_probe_mode) return;
    if (!ov->vpointer) return;
    if (anchored_pointer_mode(ov)) {
        double x = ov->have_ptr_pos ? ov->last_ptr_x : ov->soft_x;
        double y = ov->have_ptr_pos ? ov->last_ptr_y : ov->soft_y;
        bridge_external_pointer(ov, x, y);
    } else if (ov->cfg && ov->cfg->touch_mode == T2K_TOUCHPAD &&
               !ov->compositor_cursor && ov->soft_pos_valid) {
        /* Click at the displayed software cursor position. */
        t2k_overlay_set_pointer_hole(ov, true, ov->soft_x, ov->soft_y);
        t2k_overlay_vpointer_motion_absolute(ov, ov->soft_x, ov->soft_y);
    } else if (ov->have_ptr_pos) {
        bridge_external_pointer(ov, ov->last_ptr_x, ov->last_ptr_y);
    }
    t2k_overlay_vpointer_button(ov, b, pressed);
}
static void ov_ptr_axis(void *data, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v)
{
    (void)p; (void)t;
    struct ovl_seat_ctx *sc = data;
    struct t2k_overlay *ov = sc ? sc->ov : NULL;
    if (!ov) return;
    if (ov->nested_input || ov->input_suppressed) return;
    if (sc && strcmp(sc->name, "touch2key-mouse") == 0) {
        if (!ov->vpointer) return;
        t2k_overlay_vpointer_axis(ov, a, wl_fixed_to_double(v));
        return;
    }
    if (touch_recent(ov) && ov->cfg &&
        ov->cfg->touch_mode == T2K_TOUCHPAD && !anchored_pointer_mode(ov))
        return;
    if (touch_recent(ov) && ov->touch_probe_mode) return;
    if (!ov->vpointer) return;
    if (anchored_pointer_mode(ov)) {
        double x = ov->have_ptr_pos ? ov->last_ptr_x : ov->soft_x;
        double y = ov->have_ptr_pos ? ov->last_ptr_y : ov->soft_y;
        bridge_external_pointer(ov, x, y);
    } else if (ov->cfg && ov->cfg->touch_mode == T2K_TOUCHPAD &&
               !ov->compositor_cursor && ov->soft_pos_valid) {
        t2k_overlay_set_pointer_hole(ov, true, ov->soft_x, ov->soft_y);
        t2k_overlay_vpointer_motion_absolute(ov, ov->soft_x, ov->soft_y);
    } else if (ov->have_ptr_pos) {
        bridge_external_pointer(ov, ov->last_ptr_x, ov->last_ptr_y);
    }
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

static void relative_pointer_motion(void *data,
                                    struct zwp_relative_pointer_v1 *pointer,
                                    uint32_t utime_hi, uint32_t utime_lo,
                                    wl_fixed_t dx, wl_fixed_t dy,
                                    wl_fixed_t dx_unaccel, wl_fixed_t dy_unaccel)
{
    (void)pointer;
    (void)utime_hi;
    (void)utime_lo;
    (void)dx_unaccel;
    (void)dy_unaccel;
    struct ovl_seat_ctx *sc = data;
    struct t2k_overlay *ov = sc ? sc->ov : NULL;
    if (!ov) return;
    if (ov->nested_input || ov->input_suppressed) return;
    if (!handoff_pointer_seat(ov, sc)) return;
    /* Anchored modes handle physical pointer motion through absolute overlay
     * events; ignore relative events/echoes so the seat cursor is not moved
     * twice. */
    if (anchored_pointer_mode(ov)) return;
    double ldx = wl_fixed_to_double(dx);
    double ldy = wl_fixed_to_double(dy);
    bool isolated = is_isolated_handoff_seat(ov, sc);
    if (isolated) {
        /* Native Sway moves host pointer devices to a dedicated seat. Their
         * relative motion must drive the seat0 virtual pointer and return
         * hole in every touch mode, not only the touchpad handoff modes. */
        if (!ov->soft_pos_valid && !ov->pointer_hole_active &&
            !(ov->compositor_cursor && ov->pointer_hole_pos_valid))
            return;
        double sx = ov->surface_w > 0
            ? (double)ov->width / (double)ov->surface_w : 1.0;
        double sy = ov->surface_h > 0
            ? (double)ov->height / (double)ov->surface_h : 1.0;
        double dx_native = ldx * sx;
        double dy_native = ldy * sy;
        wayland_handoff_move(ov, dx_native, dy_native);
        return;
    }
    bool echo = vptr_delta_is_echo(ov, ldx, ldy);
    if (echo) return;
    if (cursor_handoff_active(ov) && ov->active_touch_count == 0) {
        if (!ov->soft_pos_valid && !ov->pointer_hole_active)
            return;
        double sx = ov->surface_w > 0
            ? (double)ov->width / (double)ov->surface_w : 1.0;
        double sy = ov->surface_h > 0
            ? (double)ov->height / (double)ov->surface_h : 1.0;
        double dx_native = ldx * sx;
        double dy_native = ldy * sy;
        if (fabs(dx_native) > 256.0 || fabs(dy_native) > 256.0) {
            /* A newly attached/teleported seat cursor can report one huge
             * synthetic relative delta; consuming it would fling the anchored
             * handoff cursor to an output edge. Wait for real deltas. */
            return;
        }
        wayland_handoff_move(ov, dx_native, dy_native);
        return;
    }
}

static const struct zwp_relative_pointer_v1_listener relative_pointer_listener = {
    .relative_motion = relative_pointer_motion,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    struct ovl_seat_ctx *ctx = data;
    struct t2k_overlay *ov = ctx->ov;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !ctx->pointer) {
        ctx->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(ctx->pointer, &ov_ptr_listener, ctx);
        if (ov->relative_pointer_manager) {
            ctx->relative_pointer =
                zwp_relative_pointer_manager_v1_get_relative_pointer(
                    (struct zwp_relative_pointer_manager_v1 *)ov->relative_pointer_manager,
                    ctx->pointer);
            if (ctx->relative_pointer)
                zwp_relative_pointer_v1_add_listener(ctx->relative_pointer,
                                                     &relative_pointer_listener, ctx);
            if (ctx->relative_pointer)
                T2K_INFO("overlay: relative pointer listener ready");
            else if (ov->relative_pointer_manager)
                T2K_WARN("overlay: failed to create relative pointer listener");
        }
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && ctx->pointer) {
        if (ctx->relative_pointer) {
            zwp_relative_pointer_v1_destroy(ctx->relative_pointer);
            ctx->relative_pointer = NULL;
        }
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
    (void)seat;
    struct ovl_seat_ctx *ctx = data;
    if (ctx && name)
        snprintf(ctx->name, sizeof(ctx->name), "%s", name);
    T2K_INFO("overlay: wl_seat name=%s", name ? name : "(unnamed)");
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
    ov->soft_cursor_hidden = false;
    ov->soft_cursor_touch_hidden = false;
}

static void hide_soft_cursor(struct t2k_overlay *ov)
{
    if (!ov) return;
    if (ov->soft_cursor_touch_hidden && ov->nested_input && ov->cursor_shm) {
        struct t2k_nested_cursor_shm *shm =
            (struct t2k_nested_cursor_shm *)ov->cursor_shm;
        ov->touch_hide_cursor_shm_seq =
            __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
        ov->touch_hide_cursor_shm_valid = true;
    }
    ov->soft_cursor_hidden = true;
    if (ov->compositor_cursor) {
        /* Native Sway draws the application/XWayland cursor through the
         * compositor.  Hide it (and any overlay-theme cursor still assigned
         * to a seat) so touchscreen taps hide the effective cursor until the
         * next real pointer motion restores it.  In camera/pointer-lock mode
         * the app already hides its cursor; do not record an XFixes hide of
         * our own that would mask later camera detection. */
        if (!ov->touch_camera)
            hide_xwayland_cursor();
        for (int i = 0; i < ov->n_seat_ctx; i++) {
            struct ovl_seat_ctx *sc = ov->seat_ctx[i];
            if (sc && sc->pointer && sc->using_theme)
                hide_pointer_cursor(ov, sc->pointer, sc->enter_serial);
        }
        return;
    }
    if (ov->soft_surface && ov->soft_cursor_mapped) {
        wl_surface_attach((struct wl_surface *)ov->soft_surface, NULL, 0, 0);
        wl_surface_commit((struct wl_surface *)ov->soft_surface);
        ov->soft_cursor_mapped = false;
        ov->soft_px = ov->soft_py = -9999;
        wl_display_flush((struct wl_display *)ov->display);
    }
    /* Re-open the overlay to pointer input while the cursor is hidden, so the
     * next external-mouse motion is seen here and can show the cursor again
     * (and re-establish the pass-through hole at its new position). */
    if (ov->cfg && ov->cfg->touch_mode == T2K_TOUCHSCREEN_BLOCKED &&
        !ov->compositor_cursor)
        t2k_overlay_set_pointer_hole(ov, false, 0, 0);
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
                                 int *hx, int *hy, size_t *out_size,
                                 bool host_scale)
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
    if (host_scale && cscale_env && *cscale_env) {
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

static bool ensure_theme_cursor(struct t2k_overlay *ov)
{
    if (!ov || !ov->compositor || !ov->shm) return false;
    if (ov->theme_cursor_ready) return true;

    unsigned char *pixels = NULL;
    int w = 0, h = 0, hx = 0, hy = 0;
    size_t size = 0;
    if (!load_system_left_ptr(&pixels, &w, &h, &hx, &hy, &size, true) ||
        !pixels)
        return false;

    int fd = memfd_create("touch2key-wayland-cursor", MFD_CLOEXEC);
    if (fd < 0) {
        free(pixels);
        return false;
    }
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        free(pixels);
        return false;
    }
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        free(pixels);
        return false;
    }
    memcpy(data, pixels, size);
    free(pixels);

    struct wl_shm_pool *pool =
        wl_shm_create_pool((struct wl_shm *)ov->shm, fd, (int32_t)size);
    close(fd);
    if (!pool) {
        munmap(data, size);
        return false;
    }
    struct wl_buffer *buffer =
        wl_shm_pool_create_buffer(pool, 0, w, h, w * 4,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!buffer) {
        munmap(data, size);
        return false;
    }
    struct wl_surface *surface =
        wl_compositor_create_surface((struct wl_compositor *)ov->compositor);
    if (!surface) {
        wl_buffer_destroy(buffer);
        munmap(data, size);
        return false;
    }
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, w, h);
    wl_surface_commit(surface);

    ov->theme_cursor_surface = surface;
    ov->theme_cursor_buffer = buffer;
    ov->theme_cursor_data = data;
    ov->theme_cursor_size = size;
    ov->theme_cursor_w = w;
    ov->theme_cursor_h = h;
    ov->theme_cursor_hx = hx;
    ov->theme_cursor_hy = hy;
    ov->theme_cursor_ready = true;
    return true;
}

static void set_theme_pointer_cursor(struct t2k_overlay *ov,
                                     struct wl_pointer *pointer,
                                     uint32_t serial)
{
    if (!ov || !pointer || !ensure_theme_cursor(ov)) return;
    wl_surface_attach((struct wl_surface *)ov->theme_cursor_surface,
                      (struct wl_buffer *)ov->theme_cursor_buffer, 0, 0);
    wl_surface_damage_buffer((struct wl_surface *)ov->theme_cursor_surface,
                             0, 0, ov->theme_cursor_w, ov->theme_cursor_h);
    wl_surface_commit((struct wl_surface *)ov->theme_cursor_surface);
    wl_pointer_set_cursor(pointer, serial,
                          (struct wl_surface *)ov->theme_cursor_surface,
                          ov->theme_cursor_hx, ov->theme_cursor_hy);
    wl_display_flush((struct wl_display *)ov->display);
}

static bool ensure_blank_cursor(struct t2k_overlay *ov)
{
    if (!ov || !ov->compositor || !ov->shm) return false;
    if (ov->blank_cursor_ready) return true;
    int fd = memfd_create("touch2key-blank-cursor", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, 4) < 0) { close(fd); return false; }
    void *data = mmap(NULL, 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return false; }
    memcpy(data, "\0\0\0\0", 4);
    struct wl_shm_pool *pool =
        wl_shm_create_pool((struct wl_shm *)ov->shm, fd, 4);
    close(fd);
    if (!pool) { munmap(data, 4); return false; }
    struct wl_buffer *buffer =
        wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!buffer) { munmap(data, 4); return false; }
    struct wl_surface *surface =
        wl_compositor_create_surface((struct wl_compositor *)ov->compositor);
    if (!surface) {
        wl_buffer_destroy(buffer);
        munmap(data, 4);
        return false;
    }
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, 1, 1);
    wl_surface_commit(surface);
    ov->blank_cursor_surface = surface;
    ov->blank_cursor_buffer = buffer;
    ov->blank_cursor_data = data;
    ov->blank_cursor_size = 4;
    ov->blank_cursor_ready = true;
    return true;
}

static void hide_pointer_cursor(struct t2k_overlay *ov,
                                struct wl_pointer *pointer,
                                uint32_t serial)
{
    if (!ov || !pointer) return;
    struct wl_surface *blank = NULL;
    if (ensure_blank_cursor(ov))
        blank = (struct wl_surface *)ov->blank_cursor_surface;
    wl_pointer_set_cursor(pointer, serial, blank, 0, 0);
    if (ov->display)
        wl_display_flush((struct wl_display *)ov->display);
}

static void detach_theme_pointer_cursor(struct t2k_overlay *ov)
{
    if (!ov || !ov->theme_cursor_surface) return;
    wl_surface_attach((struct wl_surface *)ov->theme_cursor_surface, NULL, 0, 0);
    wl_surface_commit((struct wl_surface *)ov->theme_cursor_surface);
    wl_display_flush((struct wl_display *)ov->display);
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
    /* Never re-attach the buffer while the cursor is hidden. Cursor-image
     * refreshes can happen at any time (focus changes, game theme changes);
     * attaching here used to make the cursor reappear even though the touch
     * gesture had hidden it. */
    if (ov->soft_cursor_hidden || ov->soft_cursor_auto_hidden) {
        if (ov->soft_cursor_mapped) {
            wl_surface_attach((struct wl_surface *)ov->soft_surface, NULL, 0, 0);
            wl_surface_commit((struct wl_surface *)ov->soft_surface);
        }
        ov->soft_cursor_mapped = false;
    } else if (ov->soft_cursor_mapped) {
        wl_surface_attach((struct wl_surface *)ov->soft_surface, buf, 0, 0);
        wl_surface_damage_buffer((struct wl_surface *)ov->soft_surface, 0, 0, w, h);
        wl_surface_commit((struct wl_surface *)ov->soft_surface);
    }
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
    return true;
}

static bool create_soft_cursor(struct t2k_overlay *ov)
{
    if (!ov || !ov->compositor || !ov->subcompositor || !ov->shm || !ov->surface)
        return false;
    unsigned char *pixels = NULL;
    int size_w, size_h, hx, hy;
    size_t sz;
    if (!load_system_left_ptr(&pixels, &size_w, &size_h, &hx, &hy, &sz, true) || !pixels)
        return false;
    bool ok = set_soft_cursor_image(ov, (const uint32_t *)pixels, size_w, size_h, hx, hy);
    free(pixels);
    return ok;
}

static void nested_cursor_publish(struct t2k_overlay *ov, double x, double y)
{
    if (!ov || !ov->nested_input || !ov->cursor_shm) return;
    if (ov->width > 0 && x > ov->width - 1) x = ov->width - 1;
    if (ov->height > 0 && y > ov->height - 1) y = ov->height - 1;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    t2k_cursor_shm_write((struct t2k_nested_cursor_shm *)ov->cursor_shm, x, y);
}

static void update_soft_cursor_ex(struct t2k_overlay *ov, double x, double y,
                                  bool publish)
{
    if (!ov || ov->compositor_cursor) return;
    if (!ov->configured || ov->closed || ov->failed) return;
    /* Track the logical pointer position even while the software cursor is
     * hidden during a touch; external-mouse handoff must resume from this
     * anchored position when motion re-shows the cursor. */
    ov->soft_x = x;
    ov->soft_y = y;
    ov->soft_pos_valid = true;
    ov->last_cursor_update_ms = t2k_mono_ms();
    /* Only touch2key-initiated cursor moves write the shared cursor. When
     * mirroring a shim update, publishing here would race with rapid physical
     * mouse events and can overwrite a newer shim delta with the value just
     * read, making the overlay cursor drift from the real seat pointer. */
    if (publish)
        nested_cursor_publish(ov, x, y);
    if (ov->soft_cursor_hidden || ov->soft_cursor_auto_hidden) return;
    if (!ov->soft_sub || !ov->soft_buffer) {
        if (!create_soft_cursor(ov)) return;
    }
    /* The cursor image may extend past the output edge: the hotspot (not the
     * image bounds) is what must reach every screen pixel. Clamping the whole
     * sprite inside the output left an unreachable strip on the right/bottom
     * edge, e.g. game window close buttons. */
    int px = (int)lround(x) - ov->soft_hx;
    int py = (int)lround(y) - ov->soft_hy;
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
    /* Subsurface position is compositor state applied on the parent surface's
     * next commit.  Without this commit the software cursor would only move
     * when some other overlay update happened to commit the parent (e.g.
     * touchpad pointer-hole updates), leaving external mouse motion stuck. */
    wl_surface_commit((struct wl_surface *)ov->surface);
    /* The cursor subsurface is desynchronized; commit it independently so a
     * pointer move does not recommit the full-screen overlay buffer. */
    wl_surface_commit((struct wl_surface *)ov->soft_surface);
    wl_display_flush((struct wl_display *)ov->display);
}

static void update_soft_cursor(struct t2k_overlay *ov, double x, double y)
{
    update_soft_cursor_ex(ov, x, y, true);
}

/* Called only for real pointer movement (external mouse relative motion or
 * touchpad background movement), never for startup seed / X pointer resync. */
static void note_cursor_motion(struct t2k_overlay *ov)
{
    if (!ov) return;
    uint64_t now = t2k_mono_ms();
    ov->cursor_last_motion_ms = now;
    ov->soft_cursor_auto_hidden = false;
    if (ov->compositor_cursor) {
        /* A touchscreen gesture intentionally hides the effective cursor.
         * Ignore synthetic pointer/echo motion while that finger is still
         * down; only real motion after the gesture (or a mouse move in
         * touchpad mode) may restore it. */
        if (ov->soft_cursor_touch_hidden && ov->active_touch_count > 0)
            return;
        if (ov->compositor_cursor_auto_hidden ||
            ov->soft_cursor_hidden || ov->soft_cursor_touch_hidden ||
            ov->compositor_capture_hidden) {
            ov->compositor_cursor_auto_hidden = false;
            ov->compositor_capture_hidden = false;
            ov->soft_cursor_hidden = false;
            ov->soft_cursor_touch_hidden = false;
            show_xwayland_cursor();
            for (int i = 0; i < ov->n_seat_ctx; i++) {
                struct ovl_seat_ctx *sc = ov->seat_ctx[i];
                if (sc && sc->using_theme && sc->pointer) {
                    set_theme_pointer_cursor(ov, sc->pointer,
                                             sc->enter_serial);
                }
            }
        }
        return;
    }
    if (ov->x_cursor_hidden || ov->soft_cursor_touch_hidden) return;
    if (ov->soft_cursor_hidden) {
        ov->soft_cursor_hidden = false;
        if (ov->soft_pos_valid)
            update_soft_cursor_ex(ov, ov->soft_x, ov->soft_y, false);
    }
}

void t2k_overlay_note_cursor_motion(struct t2k_overlay *ov)
{
    note_cursor_motion(ov);
}

bool t2k_overlay_touch_in_camera(const struct t2k_overlay *ov)
{
    return ov && ov->touch_camera;
}

bool t2k_overlay_camera_locked(const struct t2k_overlay *ov)
{
    if (!ov) return false;
    if (ov->active_touch_count > 0 && ov->touch_camera) return true;
    if (ov->compositor_cursor) return xwayland_app_camera_cached(ov);
    if (ov->nested_input)
        return ov->x_cursor_hidden && ov->xwayland_input_focus;
    return false;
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
static unsigned long (*g_x11_default_root_window)(void *);
static int (*g_x11_query_pointer)(void *, unsigned long, unsigned long *,
                                  unsigned long *, int *, int *, int *, int *,
                                  unsigned int *);
static int (*g_x11_get_input_focus)(void *, unsigned long *, int *);
static int (*g_x11_flush)(void *);
static int (*g_x11_sync)(void *, int);
static int (*g_x11_set_error_handler)(int (*)(void *, void *));
static unsigned long (*g_x11_intern_atom)(void *, const char *, int);
static int (*g_x11_get_window_property)(void *, unsigned long, unsigned long,
                                        long, long, int, unsigned long,
                                        unsigned long *, int *, unsigned long *,
                                        unsigned long *, unsigned char **);
static int (*g_x11_change_property)(void *, unsigned long, unsigned long,
                                    unsigned long, int, int,
                                    const unsigned char *, int);
static struct t2k_xcursor_image *(*g_xfixes_get_image)(void *);
static void (*g_xfixes_hide_cursor)(void *, unsigned long);
static void (*g_xfixes_show_cursor)(void *, unsigned long);
static bool g_xfixes_attempted;
static bool g_xfixes_ok;
static bool g_xptr_valid;
static int g_xptr_x, g_xptr_y;
static unsigned long g_xwayland_hidden_root;

static int x11_ignore_error(void *display, void *event)
{
    (void)display;
    (void)event;
    return 0;
}

static bool init_xfixes(void)
{
    if (g_xfixes_attempted) return g_xfixes_ok;
    g_xfixes_attempted = true;
    g_x11_lib = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    g_xfixes_lib = dlopen("libXfixes.so.3", RTLD_LAZY | RTLD_LOCAL);
    if (!g_x11_lib || !g_xfixes_lib) return false;
    g_x11_open_display = (void *(*)(const char *))dlsym(g_x11_lib, "XOpenDisplay");
    g_x11_close_display = (int (*)(void *))dlsym(g_x11_lib, "XCloseDisplay");
    g_x11_free = (void (*)(void *))dlsym(g_x11_lib, "XFree");
    g_x11_default_root_window =
        (unsigned long (*)(void *))dlsym(g_x11_lib, "XDefaultRootWindow");
    g_x11_query_pointer =
        (int (*)(void *, unsigned long, unsigned long *, unsigned long *,
                 int *, int *, int *, int *, unsigned int *))
            dlsym(g_x11_lib, "XQueryPointer");
    g_x11_get_input_focus =
        (int (*)(void *, unsigned long *, int *))dlsym(g_x11_lib, "XGetInputFocus");
    g_x11_flush = (int (*)(void *))dlsym(g_x11_lib, "XFlush");
    g_x11_sync = (int (*)(void *, int))dlsym(g_x11_lib, "XSync");
    g_x11_set_error_handler =
        (int (*)(int (*)(void *, void *)))dlsym(g_x11_lib,
                                                 "XSetErrorHandler");
    g_x11_intern_atom =
        (unsigned long (*)(void *, const char *, int))dlsym(g_x11_lib,
                                                             "XInternAtom");
    g_x11_get_window_property =
        (int (*)(void *, unsigned long, unsigned long, long, long, int,
                 unsigned long, unsigned long *, int *, unsigned long *,
                 unsigned long *, unsigned char **))
            dlsym(g_x11_lib, "XGetWindowProperty");
    g_x11_change_property =
        (int (*)(void *, unsigned long, unsigned long, unsigned long, int,
                 int, const unsigned char *, int))
            dlsym(g_x11_lib, "XChangeProperty");
    g_xfixes_get_image =
        (struct t2k_xcursor_image *(*)(void *))dlsym(g_xfixes_lib, "XFixesGetCursorImage");
    g_xfixes_hide_cursor =
        (void (*)(void *, unsigned long))dlsym(g_xfixes_lib, "XFixesHideCursor");
    g_xfixes_show_cursor =
        (void (*)(void *, unsigned long))dlsym(g_xfixes_lib, "XFixesShowCursor");
    if (!g_x11_open_display || !g_x11_close_display || !g_x11_free ||
        !g_x11_default_root_window || !g_x11_query_pointer || !g_x11_flush ||
        !g_x11_get_input_focus ||
        !g_xfixes_get_image ||
        !g_xfixes_hide_cursor || !g_xfixes_show_cursor)
        return false;
    g_x11_display = g_x11_open_display(NULL);
    if (g_x11_display && g_x11_set_error_handler)
        g_x11_set_error_handler(x11_ignore_error);
    g_xfixes_ok = g_x11_display != NULL;
    return g_xfixes_ok;
}

/* Whether an XWayland client currently owns the input focus. Native Wayland
 * surfaces leave the X focus at None/PointerRoot (0/1). */
static bool xwayland_has_input_focus(void)
{
    if (!init_xfixes() || !g_x11_display || !g_x11_get_input_focus)
        return false;
    unsigned long focus = 0;
    int revert = 0;
    g_x11_get_input_focus(g_x11_display, &focus, &revert);
    return focus > 1;
}

static bool xcursor_image_is_hidden(const struct t2k_xcursor_image *im)
{
    if (!im) return false;
    if (im->width <= 1 || im->height <= 1) return true;
    if (!im->pixels) return false;
    size_t n = (size_t)im->width * (size_t)im->height;
    for (size_t i = 0; i < n; i++) {
        uint32_t p = (uint32_t)im->pixels[i];
        if (((p >> 24) & 0xffu) != 0)
            return false;
    }
    return true;
}

static bool query_xwayland_cursor_hidden(int *x, int *y)
{
    if (!init_xfixes() || !g_x11_display || !g_xfixes_get_image)
        return false;
    struct t2k_xcursor_image *im = g_xfixes_get_image(g_x11_display);
    if (!im) return false;
    if (x) *x = im->x;
    if (y) *y = im->y;
    bool hidden = xcursor_image_is_hidden(im);
    g_x11_free(im);
    return hidden;
}

static bool xwayland_cursor_hidden_by_app(const struct t2k_overlay *ov)
{
    (void)ov;
    if (g_xwayland_hidden_root == 0)
        return query_xwayland_cursor_hidden(NULL, NULL);
    /* Software-cursor sessions continuously hide the XWayland cursor via
     * XFixes, masking the application's own cursor definition.  Briefly show
     * XFixes (no pointer/focus events are generated), sample the effective
     * cursor image, then restore our hide. */
    show_xwayland_cursor();
    bool hidden = query_xwayland_cursor_hidden(NULL, NULL);
    hide_xwayland_cursor();
    return hidden;
}

static bool xwayland_app_camera_cached(const struct t2k_overlay *ov)
{
    /* XFixesGetCursorImage describes the application cursor even while our
     * own idle/touch XFixesHideCursor is active, so app_camera is driven only
     * by the sampled blank cursor; requiring g_xwayland_hidden_root == 0
     * broke camera motion after entering camera while the cursor was still
     * idle-hidden. */
    return ov && ov->xwayland_cursor_hidden;
}

static void track_xwayland_visibility(struct t2k_overlay *ov, bool hidden)
{
    if (hidden == ov->xwayland_cursor_hidden) return;
    ov->xwayland_cursor_hidden = hidden;
    ov->xwayland_reanchor_pending = !hidden;
    /* The game may have spent longer than the idle timeout in camera mode. */
    if (!hidden && !ov->soft_cursor_touch_hidden)
        note_cursor_motion(ov);
}

static bool reanchor_xwayland_pointer(struct t2k_overlay *ov,
                                       double *x, double *y)
{
    if (!t2k_overlay_query_xwayland_pointer_native(ov, x, y))
        return false;
    ov->vptr_expected_x = *x;
    ov->vptr_expected_y = *y;
    ov->vptr_expected_valid = true;
    memset(ov->vptr_hist_ms, 0, sizeof(ov->vptr_hist_ms));
    return true;
}

static void poll_xwayland_cursor_visibility(struct t2k_overlay *ov)
{
    int x = -1, y = -1;
    bool hidden = query_xwayland_cursor_hidden(&x, &y);
    bool focus = xwayland_has_input_focus();
    bool prev_hidden = ov->xwayland_cursor_hidden;
    bool prev_camera = ov->app_camera;
    ov->app_camera = hidden && focus;
    track_xwayland_visibility(ov, hidden);
    if (hidden != prev_hidden || ov->app_camera != prev_camera)
        T2K_INFO("overlay: xwayland hidden=%d focus=%d camera=%d own_hide=%d",
                 hidden ? 1 : 0, focus ? 1 : 0, ov->app_camera ? 1 : 0,
                 g_xwayland_hidden_root ? 1 : 0);
    if (hidden || x < 0 || y < 0 || !ov->pointer_hole_active ||
        ov->direct_touch_active || ov->compositor_capture_hidden ||
        (fabs(native_to_surface_x(ov, ov->pointer_hole_x) - x) < 2.0 &&
         fabs(native_to_surface_y(ov, ov->pointer_hole_y) - y) < 2.0)) {
        ov->xptr_seen_valid = false;
        return;
    }

    /* A game can warp again after showing its menu, or confine a move.
     * Sway then rejects subsequent moves if the old pointer position is
     * covered by our overlay. Repair the aperture without warping the seat.
     * During motion XWayland may trail pending Wayland requests, so only
     * trust a settled position or the same mismatch across two polls. */
    bool stationary = ov->xptr_seen_valid &&
                      x == ov->xptr_seen_x && y == ov->xptr_seen_y;
    ov->xptr_seen_x = x;
    ov->xptr_seen_y = y;
    ov->xptr_seen_valid = true;
    if (!stationary && t2k_mono_ms() < ov->last_vptr_ms + 50) return;
    double nx, ny;
    if (reanchor_xwayland_pointer(ov, &nx, &ny))
        t2k_overlay_set_pointer_hole(ov, true, nx, ny);
}

bool t2k_overlay_prepare_xwayland_relative_motion(struct t2k_overlay *ov,
                                                  double *base_x,
                                                  double *base_y)
{
    if (!ov || !ov->compositor_cursor || !base_x || !base_y)
        return false;
    bool hidden = query_xwayland_cursor_hidden(NULL, NULL);
    bool focus = xwayland_has_input_focus();
    bool prev_hidden = ov->xwayland_cursor_hidden;
    bool prev_camera = ov->app_camera;
    ov->app_camera = hidden && focus;
    track_xwayland_visibility(ov, hidden);
    if (hidden != prev_hidden || ov->app_camera != prev_camera)
        T2K_INFO("overlay: xwayland hidden=%d focus=%d camera=%d own_hide=%d",
                 hidden ? 1 : 0, focus ? 1 : 0, ov->app_camera ? 1 : 0,
                 g_xwayland_hidden_root ? 1 : 0);
    if (!ov->xwayland_reanchor_pending) return false;
    ov->xwayland_reanchor_pending = false;
    return reanchor_xwayland_pointer(ov, base_x, base_y);
}

static bool xwayland_query_pointer_pos(double *px, double *py)
{
    if (!init_xfixes() || !g_x11_display) return false;
    unsigned long root = g_x11_default_root_window(g_x11_display);
    if (!root) return false;
    unsigned long rr = 0, cr = 0;
    int rx = 0, ry = 0, wx = 0, wy = 0;
    unsigned int mask = 0;
    g_x11_query_pointer(g_x11_display, root, &rr, &cr, &rx, &ry,
                        &wx, &wy, &mask);
    g_xptr_x = rx;
    g_xptr_y = ry;
    g_xptr_valid = true;
    if (px) *px = rx;
    if (py) *py = ry;
    return true;
}

static void hide_xwayland_cursor(void)
{
    if (g_xwayland_hidden_root || !init_xfixes()) return;
    unsigned long root = g_x11_default_root_window(g_x11_display);
    if (!root) return;
    /* XFixes counts hides per client and screen. A second hide on the
     * window under the pointer would outlive that window: showing it on
     * a destroyed Steam popup fails with BadWindow and leaves the entire
     * XWayland screen hidden. Pair one hide/show on the stable root. */
    g_xfixes_hide_cursor(g_x11_display, root);
    g_xwayland_hidden_root = root;
    g_x11_flush(g_x11_display);
    T2K_INFO("overlay: hid XWayland cursor");
}

static void show_xwayland_cursor(void)
{
    if (!g_xwayland_hidden_root) return;
    g_xfixes_show_cursor(g_x11_display, g_xwayland_hidden_root);
    g_xwayland_hidden_root = 0;
    g_x11_flush(g_x11_display);
    if (g_x11_sync) g_x11_sync(g_x11_display, 0);
}

static int soft_cursor_target_px(const struct t2k_overlay *ov)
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
    /* All overlay-drawn cursor modes (including touchscreen_blocked) use the
     * system cursor theme/size multiplied by the host scale factor so the
     * cursor keeps the same physical size as outside the nested window. */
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

static void apply_xcursor_image(struct t2k_overlay *ov,
                                const struct t2k_xcursor_image *im)
{
    bool valid = im && im->width > 0 && im->height > 0 &&
                 im->width < 512 && im->height < 512 && im->pixels;
    if (!valid || !ov->soft_pos_valid) return;
    if (ov->soft_serial_valid && ov->soft_serial == (unsigned long)im->cursor_serial)
        return;
    int sw = (int)im->width, sh = (int)im->height;
    size_t n = (size_t)sw * (size_t)sh;
    uint32_t *src = malloc(n * sizeof(*src));
    if (!src) return;
    for (size_t i = 0; i < n; i++) src[i] = (uint32_t)im->pixels[i];
    uint32_t *out = src;
    int ow = sw, oh = sh;
    int ohx = im->xhot, ohy = im->yhot;
    int target = soft_cursor_target_px(ov);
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
            update_soft_cursor_ex(ov, ov->soft_x, ov->soft_y, false);
    }
    if (out != src) free(out);
    free(src);
}

static void sync_xcursor_image(struct t2k_overlay *ov)
{
    if (!ov || ov->compositor_cursor) return;
    if (!init_xfixes()) return;
    /* The overlay mirrors the X cursor into its software cursor surface.
     * Leave the original XWayland cursor hidden in every software-cursor mode,
     * otherwise both cursors are visible at the same location. */
    hide_xwayland_cursor();
    uint64_t now = t2k_mono_ms();
    if (ov->editing) {
        /* The in-game GTK UI owns input now.  The XWayland game may still
         * have a blank pointer-lock cursor (Minecraft uses a 16x16 transparent
         * cursor), but that must not hide the pointer from the editor.  Use a
         * visible X cursor image for a consistent skin, while touch/idle
         * cursor hiding still follows the layout settings. */
        ov->xwayland_input_focus = xwayland_has_input_focus();
        xwayland_query_pointer_pos(NULL, NULL);
        if (g_xptr_valid) {
            ov->xptr_seen_x = g_xptr_x;
            ov->xptr_seen_y = g_xptr_y;
            ov->xptr_seen_valid = true;
        }
        ov->xptr_sync_pending = false;
        ov->x_cursor_hidden = false;
        if (ov->cursor_last_motion_ms == 0)
            ov->cursor_last_motion_ms = now;
        if (!ov->soft_pos_valid) {
            ov->soft_x = ov->width > 0 ? ov->width / 2.0 : 0.0;
            ov->soft_y = ov->height > 0 ? ov->height / 2.0 : 0.0;
            ov->soft_pos_valid = true;
        }
        struct t2k_xcursor_image *eim = g_xfixes_get_image(g_x11_display);
        if (eim) {
            if (!xcursor_image_is_hidden(eim))
                apply_xcursor_image(ov, eim);
            g_x11_free(eim);
        }
        if (!ov->editing_cursor_synced && ov->nested_input && ov->vpointer)
            t2k_overlay_vpointer_motion_absolute(ov, ov->soft_x, ov->soft_y);
        ov->editing_cursor_synced = true;
        if (ov->cfg && ov->cfg->touch_mode == T2K_TOUCHSCREEN_BLOCKED) {
            ov->soft_cursor_touch_hidden = true;
            hide_soft_cursor(ov);
        }
        update_soft_cursor_ex(ov, ov->soft_x, ov->soft_y, false);
        return;
    }
    ov->editing_cursor_synced = false;
    xwayland_query_pointer_pos(NULL, NULL);
    struct t2k_xcursor_image *im = g_xfixes_get_image(g_x11_display);
    if (!im) return;
    bool hidden_cursor = xcursor_image_is_hidden(im);
    ov->xwayland_input_focus = xwayland_has_input_focus();
    /* XFixes describes the XWayland root cursor even while a native Wayland
     * window (PrismLauncher, the launcher, etc.) owns focus.  A hidden or
     * stale X cursor must not hide the overlay pointer in that case; only a
     * focused XWayland game in pointer-lock mode hides the cursor. */
    if (!ov->xwayland_input_focus)
        hidden_cursor = false;
    bool was_hidden = ov->x_cursor_hidden;
    bool xptr_changed = false;
    if (g_xptr_valid) {
        if (ov->xptr_seen_valid &&
            (g_xptr_x != ov->xptr_seen_x || g_xptr_y != ov->xptr_seen_y))
            xptr_changed = true;
        ov->xptr_seen_x = g_xptr_x;
        ov->xptr_seen_y = g_xptr_y;
        ov->xptr_seen_valid = true;
        if (xptr_changed && !hidden_cursor && !was_hidden && ov->nested_input)
            ov->xptr_sync_pending = true;
    }
    if (hidden_cursor) {
        /* Trust a hidden X cursor only while XWayland has pointer focus.
         * While our overlay surface has focus, XFixes can report a hidden or
         * stale cursor even though the game GUI should show the normal cursor;
         * keep the last game cursor image and let mouse handoff show it. */
        ov->xptr_sync_pending = false;
        if (!ov->pointer_on_overlay && !ov->x_cursor_hidden) {
            ov->x_cursor_hidden = true;
            hide_soft_cursor(ov);
            T2K_INFO("overlay: X cursor hidden (camera lock)");
        }
        g_x11_free(im);
        return;
    } else if (ov->x_cursor_hidden) {
        ov->x_cursor_hidden = false;
        T2K_INFO("overlay: X cursor visible (camera unlock)");
        /* Leaving camera / pointer-lock mode restores the X cursor. Make the
         * overlay software cursor visible immediately at the synchronized
         * pointer position; do not wait for another pointer movement. */
        ov->soft_cursor_auto_hidden = false;
        ov->soft_cursor_touch_hidden = false;
        ov->soft_cursor_hidden = false;
        /* Restart the idle-hide countdown from the camera return; otherwise a
         * camera session longer than the idle timeout would hide the cursor
         * again on the very next poll. */
        ov->cursor_last_motion_ms = t2k_mono_ms();
        if (ov->soft_pos_valid) {
            /* The focused game may have warped its X cursor to the window
             * centre during pointer lock.  Return the real compositor pointer
             * to the preserved logical cursor position instead of showing the
             * software cursor at one place and hit-testing at another. */
            if (ov->nested_input && ov->vpointer)
                t2k_overlay_vpointer_motion_absolute(ov, ov->soft_x, ov->soft_y);
            update_soft_cursor_ex(ov, ov->soft_x, ov->soft_y, false);
        }
    }
    /* While pointer focus is on the overlay, XWayland can report the root
     * default cursor instead of the game's themed cursor. Keep the last game
     * cursor image during that interval so focus handoff does not flicker
     * between Adwaita and the game's own cursor. */
    if (ov->pointer_on_overlay && ov->soft_serial_valid) {
        g_x11_free(im);
        return;
    }
    /* When XWayland owns pointer focus (including when a game grabs or
     * confines the pointer), follow the X pointer if it actually changed.
     * A first sample is only a baseline: a stale X pointer must never pull
     * the logical cursor back when overlay events are active. */
    bool idle_from_overlay = ov->last_overlay_ptr_ms == 0 ||
        now > ov->last_overlay_ptr_ms + 50;
    if (ov->nested_input && g_xptr_valid &&
        ov->xptr_sync_pending &&
        !ov->pointer_on_overlay && !ov->direct_touch_active &&
        !ov->compositor_cursor && !ov->x_cursor_hidden &&
        !touch_recent(ov) &&
        (ov->last_cursor_update_ms == 0 ||
         now > ov->last_cursor_update_ms + 40)) {
        /* A client-side XWarpPointer (games recentering a locked mouse while
         * capturing the camera) can move XWayland's pointer without producing
         * an outer Wayland pointer event.  Keep the pending X change across
         * busy/touch intervals and, once input is quiet, re-anchor the shared
         * cursor to the actual XWayland pointer.  This is what makes the next
         * touchpad / physical-mouse move start from the pointer position the
         * application really uses. */
        ov->xptr_sync_pending = false;
        double x = g_xptr_x;
        double y = g_xptr_y;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (ov->width > 0 && x > ov->width - 1) x = ov->width - 1;
        if (ov->height > 0 && y > ov->height - 1) y = ov->height - 1;
        if (!ov->soft_pos_valid ||
            fabs(x - ov->soft_x) > 0.5 || fabs(y - ov->soft_y) > 0.5) {
            ov->vptr_expected_x = x;
            ov->vptr_expected_y = y;
            ov->vptr_expected_valid = true;
            t2k_overlay_set_pointer_hole(ov, true, x, y);
            /* Keep auto-hidden cursor hidden until real motion arrives. */
            update_soft_cursor_ex(ov, x, y, true);
        }
    }
    if (!ov->nested_input && g_xptr_valid && xptr_changed &&
        !ov->pointer_on_overlay && !ov->direct_touch_active &&
        !ov->compositor_cursor && idle_from_overlay) {
        double x = g_xptr_x;
        double y = g_xptr_y;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (ov->width > 0 && x > ov->width - 1) x = ov->width - 1;
        if (ov->height > 0 && y > ov->height - 1) y = ov->height - 1;
        ov->soft_x = x;
        ov->soft_y = y;
        ov->soft_pos_valid = true;
        ov->vptr_expected_x = x;
        ov->vptr_expected_y = y;
        ov->vptr_expected_valid = true;
        t2k_overlay_set_pointer_hole(ov, true, x, y);
        if (!ov->x_cursor_hidden && !touch_recent(ov)) {
            ov->soft_cursor_hidden = false;
            ov->soft_cursor_touch_hidden = false;
            update_soft_cursor(ov, x, y);
        }
    }
    if (!ov->xwayland_input_focus) {
        /* A native Wayland window owns focus.  XFixes still reports the
         * XWayland root cursor here (often blank or stale from the locked
         * game); copying it would make the overlay pointer invisible.  Keep
         * the last visible software-cursor image instead. */
        g_x11_free(im);
        return;
    }
    apply_xcursor_image(ov, im);
    g_x11_free(im);
}

static bool sync_soft_cursor_from_shared(struct t2k_overlay *ov)
{
    if (!ov || !ov->nested_input || !ov->cursor_shm) return false;
    double x = 0.0, y = 0.0;
    if (!t2k_cursor_shm_read((const struct t2k_nested_cursor_shm *)ov->cursor_shm,
                             &x, &y))
        return false;
    if (!ov->soft_pos_valid || fabs(x - ov->soft_x) > 0.01 ||
        fabs(y - ov->soft_y) > 0.01) {
        struct t2k_nested_cursor_shm *shm =
            (struct t2k_nested_cursor_shm *)ov->cursor_shm;
        uint32_t seq = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
        /* Physical mouse motion through the shim moves the real inner cursor;
         * bring the displayed software cursor along and re-show it after a
         * touch hid it. Do not write the shared cursor back here.  Ignore
         * cursor updates that were already queued before the touch: only a
         * new shared-cursor sequence (new host mouse motion) may wake it. */
        update_soft_cursor_ex(ov, x, y, false);
        bool new_mouse_motion =
            !ov->soft_cursor_touch_hidden ||
            !ov->touch_hide_cursor_shm_valid ||
            seq != ov->touch_hide_cursor_shm_seq;
        if (!ov->x_cursor_hidden && new_mouse_motion) {
            ov->soft_cursor_touch_hidden = false;
            ov->touch_hide_cursor_shm_valid = false;
            note_cursor_motion(ov);
        }
        return true;
    }
    return false;
}

void t2k_overlay_poll_soft_cursor_now(struct t2k_overlay *ov)
{
    if (!ov || ov->compositor_cursor) return;
    sync_soft_cursor_from_shared(ov);
}

void t2k_overlay_poll_soft_cursor(struct t2k_overlay *ov)
{
    if (!ov) return;
    uint64_t now = t2k_mono_ms();
    if (ov->compositor_cursor) {
        /* Watch for camera transitions and late XWayland cursor warps. */
        if (!ov->configured || ov->closed || ov->failed) return;
        if (ov->last_soft_poll_ms && now < ov->last_soft_poll_ms + 50) return;
        ov->last_soft_poll_ms = now;
        if (ov->editing) {
            /* Native Sway in-game UI runs as an unmanaged XWayland window.
             * Ignore the locked game's hidden cursor while the UI is mapped,
             * but still honour touch/idle cursor hiding for the editor. */
            ov->app_camera = false;
            ov->xwayland_cursor_hidden = false;
            ov->compositor_capture_hidden = false;
            if (ov->cfg && ov->cfg->touch_mode == T2K_TOUCHSCREEN_BLOCKED) {
                ov->soft_cursor_hidden = true;
                ov->soft_cursor_touch_hidden = true;
            }
            if (ov->compositor_cursor_auto_hidden ||
                ov->soft_cursor_hidden || ov->soft_cursor_touch_hidden)
                hide_xwayland_cursor();
            else
                show_xwayland_cursor();
        } else {
            poll_xwayland_cursor_visibility(ov);
        }
        if (!ov->compositor_cursor_auto_hidden &&
            !ov->xwayland_cursor_hidden &&
            ov->cursor_idle_hide_ms > 0 &&
            ov->cursor_last_motion_ms != 0 &&
            now > ov->cursor_last_motion_ms + ov->cursor_idle_hide_ms &&
            !touch_recent(ov)) {
            ov->compositor_cursor_auto_hidden = true;
            hide_xwayland_cursor();
            detach_theme_pointer_cursor(ov);
            if (!ov->editing)
                t2k_overlay_hide_compositor_cursor(
                    ov, ov->pointer_hole_x, ov->pointer_hole_y);
        }
        return;
    }
    if (ov->last_soft_poll_ms && now < ov->last_soft_poll_ms + 8) return;
    ov->last_soft_poll_ms = now;
    sync_soft_cursor_from_shared(ov);
    if (!ov->compositor_cursor && !ov->soft_cursor_hidden &&
        !ov->soft_cursor_touch_hidden && !ov->x_cursor_hidden &&
        ov->cursor_idle_hide_ms > 0 && ov->cursor_last_motion_ms != 0 &&
        now > ov->cursor_last_motion_ms + ov->cursor_idle_hide_ms) {
        ov->soft_cursor_auto_hidden = true;
        hide_soft_cursor(ov);
    }
    /* Mirror the XWayland cursor image; wl_pointer remains the external
     * pointer coordinate source. */
    sync_xcursor_image(ov);
}

static void render_now(struct t2k_overlay *ov)
{
    if (!ov->configured || ov->closed || ov->failed || ov->width <= 0 || ov->height <= 0) return;
    size_t need = (size_t)ov->width * (size_t)ov->height * sizeof(uint32_t);
    if (!ov->master_px || ov->master_size != need ||
        ov->master_w != ov->width || ov->master_h != ov->height) {
        free(ov->master_px);
        ov->master_px = malloc(need);
        if (!ov->master_px) {
            ov->master_size = 0;
            ov->pending_redraw = true;
            return;
        }
        ov->master_size = need;
        ov->master_w = ov->width;
        ov->master_h = ov->height;
        ov->master_have_snap = false;
        ov->master_editing_clean = false;
    }
    struct shm_buf *b0 = (struct shm_buf *)ov->main_bufs[0];
    struct shm_buf *b1 = (struct shm_buf *)ov->main_bufs[1];
    if ((b0 && (b0->w != ov->width || b0->h != ov->height)) ||
        (b1 && (b1->w != ov->width || b1->h != ov->height))) {
        struct shm_buf *bs[2] = { b0, b1 };
        for (int i = 0; i < 2; i++) {
            if (bs[i] && bs[i]->in_flight) {
                ov->pending_redraw = true;
                return;
            }
        }
        for (int i = 0; i < 2; i++) {
            if (bs[i]) free_buf(bs[i]);
        }
        b0 = b1 = NULL;
    }
    if (!b0) {
        for (int i = 0; i < 2; i++) {
            struct shm_buf *nb = create_buffer(ov, ov->width, ov->height);
            if (!nb) break;
            nb->persistent = true;
            ov->main_bufs[i] = nb;
        }
        b0 = (struct shm_buf *)ov->main_bufs[0];
        b1 = (struct shm_buf *)ov->main_bufs[1];
        if (!b0) {
            ov->pending_redraw = true;
            return;
        }
    }
    for (int i = 0; i < 2; i++) {
        if (ov->main_bufs[i]) continue;
        struct shm_buf *nb = create_buffer(ov, ov->width, ov->height);
        if (!nb) break;
        nb->persistent = true;
        ov->main_bufs[i] = nb;
    }
    struct shm_buf *b = NULL;
    int slot = -1;
    int first = ov->cur_buf & 1;
    for (int k = 0; k < 2; k++) {
        int idx = (first + k) & 1;
        struct shm_buf *cand = (struct shm_buf *)ov->main_bufs[idx];
        if (cand && !cand->in_flight) {
            b = cand;
            slot = idx;
            break;
        }
    }
    if (!b) {
        ov->pending_redraw = true;
        return;
    }
    if (ov->force_full_redraw) {
        ov->master_have_snap = false;
        ov->master_editing_clean = false;
        for (int i = 0; i < 2; i++) {
            struct shm_buf *cand = (struct shm_buf *)ov->main_bufs[i];
            if (!cand) continue;
            cand->synced = false;
            cand->stale.valid = false;
        }
        ov->force_full_redraw = false;
    }
    struct t2k_snap snap;
    t2k_state_snapshot(ov->state, ov->cfg, &snap);
    if (snap.w != ov->width || snap.h != ov->height) {
        snap.w = ov->width;
        snap.h = ov->height;
    }
    int dx = 0, dy = 0, dw = 0, dh = 0;
    bool changed = false;
    uint32_t *master = ov->master_px;
    if (ov->editing) {
        if (!ov->master_editing_clean) {
            memset(master, 0, need);
            dx = 0; dy = 0; dw = ov->width; dh = ov->height;
            ov->master_have_snap = false;
            ov->master_editing_clean = true;
            changed = true;
        }
    } else if (!ov->master_have_snap || ov->master_editing_clean) {
        ov->master_editing_clean = false;
        changed = t2k_render_frame_delta(NULL, &snap, master,
                                         ov->width, ov->height,
                                         &dx, &dy, &dw, &dh);
        ov->master_snap = snap;
        ov->master_have_snap = true;
    } else {
        changed = t2k_render_frame_delta(&ov->master_snap, &snap, master,
                                         ov->width, ov->height,
                                         &dx, &dy, &dw, &dh);
        ov->master_snap = snap;
    }
    ov->pending_redraw = false;
    if (!changed) {
        if (ov->pointer_region_pending)
            commit_pointer_region(ov);
        return;
    }
    struct ovl_rect dirty = { dx, dy, dx + dw, dy + dh, dw > 0 && dh > 0 };
    struct ovl_rect full = { 0, 0, ov->width, ov->height, true };
    for (int i = 0; i < 2; i++) {
        struct shm_buf *cand = (struct shm_buf *)ov->main_bufs[i];
        if (!cand) continue;
        if (cand->in_flight) {
            ovl_rect_union(&cand->stale, &dirty);
            continue;
        }
        struct ovl_rect upd = cand->stale;
        ovl_rect_union(&upd, &dirty);
        if (!cand->synced)
            ovl_copy_rect(cand->data, ov->width, master, ov->width,
                          &full, ov->width, ov->height);
        else
            ovl_copy_rect(cand->data, ov->width, master, ov->width,
                          &upd, ov->width, ov->height);
        cand->synced = true;
        cand->stale.valid = false;
    }
    ov->cur_buf = slot ^ 1;
    apply_input_region(ov, &snap);
    if (ov->viewport)
        wp_viewport_set_destination((struct wp_viewport *)ov->viewport,
                                    ov->surface_w, ov->surface_h);
    wl_surface_attach((struct wl_surface *)ov->surface, b->buffer, 0, 0);
    wl_surface_damage_buffer((struct wl_surface *)ov->surface, dx, dy, dw, dh);
    b->in_flight = true;
    wl_surface_commit((struct wl_surface *)ov->surface);
    wl_display_flush((struct wl_display *)ov->display);
    ov->pointer_region_pending = false;
}

void t2k_overlay_set_touch_callbacks(struct t2k_overlay *ov, const struct t2k_overlay_touch_cb *cb)
{
    if (!ov) return;
    if (cb) ov->touch_cb = *cb;
    else memset(&ov->touch_cb, 0, sizeof(ov->touch_cb));
}


static void hb_buffer_release(void *data, struct wl_buffer *buffer)
{
    (void)data;
    (void)buffer;
}

static const struct wl_buffer_listener hb_buffer_listener = {
    .release = hb_buffer_release,
};

static void hb_ls_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                            uint32_t serial, uint32_t width, uint32_t height)
{
    (void)width;
    (void)height;
    struct t2k_overlay *ov = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    /* Sway 1.12 re-arranges all layers on unlock, even on a workspace
     * without views. Never authorize a pre-configure contact with the
     * first frame after that boundary, even for a sub-100ms lock. */
    if (ov->hb_configured) gate_boundary(ov);
    if (!ov->hb_configured) {
        ov->hb_configured = true;
        if (ov->hb_surface && ov->hb_buffer) {
            wl_surface_attach((struct wl_surface *)ov->hb_surface,
                              (struct wl_buffer *)ov->hb_buffer, 0, 0);
            wl_surface_damage((struct wl_surface *)ov->hb_surface,
                              0, 0, 1, 1);
            wl_surface_commit((struct wl_surface *)ov->hb_surface);
            if (ov->display)
                wl_display_flush((struct wl_display *)ov->display);
        }
    }
}

static void hb_ls_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
    struct t2k_overlay *ov = data;
    if (!ov || ov->hb_layer_surface != ls) return;
    ov->hb_configured = false;
    overlay_mark_output_lost(ov, "heartbeat layer closed by compositor");
}

static const struct zwlr_layer_surface_v1_listener hb_ls_listener = {
    .configure = hb_ls_configure,
    .closed = hb_ls_closed,
};

static void hb_frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)time;
    struct t2k_overlay *ov = data;
    wl_callback_destroy(cb);
    if (!ov) return;
    ov->hb_callback = NULL;
    ov->hb_cb_pending = false;
    ov->hb_have_cb = true;
    ov->hb_require_fresh = false;
    ov->hb_last_cb_ms = t2k_mono_ms();
}

static const struct wl_callback_listener hb_callback_listener = {
    .done = hb_frame_done,
};

int t2k_overlay_enable_session_heartbeat(struct t2k_overlay *ov)
{
    if (!ov || ov->failed ||
        !ov->display || !ov->compositor || !ov->shm || !ov->layer_shell)
        return -1;
    if (ov->heartbeat_enabled) return 0;

    int fd = memfd_create("touch2key-lock-heartbeat", MFD_CLOEXEC);
    if (fd < 0) return -1;
    size_t size = 4096;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return -1;
    }
    memset(data, 0, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(
        (struct wl_shm *)ov->shm, fd, (int)size);
    close(fd);
    if (!pool) {
        munmap(data, size);
        return -1;
    }
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(
        pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!buffer) {
        munmap(data, size);
        return -1;
    }
    wl_buffer_add_listener(buffer, &hb_buffer_listener, ov);
    ov->hb_data = data;
    ov->hb_size = size;
    ov->hb_buffer = buffer;

    struct wl_surface *surface =
        wl_compositor_create_surface((struct wl_compositor *)ov->compositor);
    if (!surface) {
        wl_buffer_destroy(buffer);
        munmap(data, size);
        ov->hb_data = NULL;
        ov->hb_size = 0;
        ov->hb_buffer = NULL;
        return -1;
    }
    struct wl_region *empty =
        wl_compositor_create_region((struct wl_compositor *)ov->compositor);
    if (empty) {
        wl_surface_set_input_region(surface, empty);
        wl_region_destroy(empty);
    }
    struct zwlr_layer_surface_v1 *ls = zwlr_layer_shell_v1_get_layer_surface(
        (struct zwlr_layer_shell_v1 *)ov->layer_shell, surface,
        (struct wl_output *)ov->target_output,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "touch2key-lock-heartbeat");
    if (!ls) {
        wl_surface_destroy(surface);
        wl_buffer_destroy(buffer);
        munmap(data, size);
        ov->hb_data = NULL;
        ov->hb_size = 0;
        ov->hb_buffer = NULL;
        return -1;
    }
    ov->hb_surface = surface;
    ov->hb_layer_surface = ls;
    zwlr_layer_surface_v1_add_listener(ls, &hb_ls_listener, ov);
    zwlr_layer_surface_v1_set_size(ls, 1, 1);
    zwlr_layer_surface_v1_set_anchor(
        ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
    zwlr_layer_surface_v1_set_exclusive_zone(ls, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        ls, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(surface);
    wl_display_flush((struct wl_display *)ov->display);
    ov->heartbeat_enabled = true;
    ov->hb_configured = false;
    ov->hb_started = false;
    ov->hb_cb_pending = false;
    ov->hb_have_cb = false;
    ov->hb_stalled = false;
    ov->hb_require_fresh = false;
    ov->hb_started_ms = 0;
    ov->hb_last_cb_ms = 0;
    ov->hb_last_commit_ms = 0;
    T2K_INFO("overlay: session-lock render heartbeat surface requested");
    return 0;
}

bool t2k_overlay_poll_session_heartbeat(struct t2k_overlay *ov, uint64_t now_ms)
{
    if (!ov || !ov->heartbeat_enabled || !ov->hb_configured ||
        ov->failed || !ov->hb_surface || !ov->hb_buffer)
        return ov ? ov->hb_stalled : false;
    if (ov->hb_require_fresh) {
        if (!ov->hb_started) {
            ov->hb_started = true;
            ov->hb_started_ms = now_ms;
            ov->hb_last_commit_ms = 0;
        }
        if (!ov->hb_cb_pending) {
            struct wl_callback *cb =
                wl_surface_frame((struct wl_surface *)ov->hb_surface);
            if (cb) {
                wl_callback_add_listener(cb, &hb_callback_listener, ov);
                ov->hb_callback = cb;
                ov->hb_cb_pending = true;
            }
        }
        if (!ov->hb_last_commit_ms || now_ms >= ov->hb_last_commit_ms + 50) {
            wl_surface_damage((struct wl_surface *)ov->hb_surface, 0, 0, 1, 1);
            wl_surface_commit((struct wl_surface *)ov->hb_surface);
            wl_display_flush((struct wl_display *)ov->display);
            ov->hb_last_commit_ms = now_ms;
        }
        ov->hb_stalled = true;
        return true;
    }
    if (!ov->hb_started) {
        ov->hb_started = true;
        ov->hb_started_ms = now_ms;
        ov->hb_last_commit_ms = 0;
    }
    if (!ov->hb_cb_pending) {
        struct wl_callback *cb =
            wl_surface_frame((struct wl_surface *)ov->hb_surface);
        if (cb) {
            wl_callback_add_listener(cb, &hb_callback_listener, ov);
            ov->hb_callback = cb;
            ov->hb_cb_pending = true;
        }
    }
    /* A stationary held control generates no new libinput events. Check
     * rendering more often only for the duration of that contact. */
    bool held = ov->gate_raw_seen && ov->active_touch_count > 0;
    if (!ov->hb_last_commit_ms || now_ms >= ov->hb_last_commit_ms + (held ? 25 : 150)) {
        wl_surface_damage((struct wl_surface *)ov->hb_surface, 0, 0, 1, 1);
        wl_surface_commit((struct wl_surface *)ov->hb_surface);
        wl_display_flush((struct wl_display *)ov->display);
        ov->hb_last_commit_ms = now_ms;
    }
    uint64_t ref = ov->hb_have_cb ? ov->hb_last_cb_ms : ov->hb_started_ms;
    if (held && ov->gate_last_ok_ms > ref) ref = ov->gate_last_ok_ms;
    bool stalled = now_ms > ref + (held ? TOUCH_GATE_TIMEOUT_MS : 500);
    if (stalled != ov->hb_stalled) {
        ov->hb_stalled = stalled;
        if (stalled) {
            /* Cancelling a held control lengthens the idle timeout. Do not
             * let that timeout change alone count as a resumed frame. */
            t2k_overlay_require_fresh_frame_probe(ov, now_ms);
            T2K_WARN("overlay: compositor render heartbeat stalled; session appears locked/inactive");
        } else {
            T2K_INFO("overlay: compositor render heartbeat resumed");
        }
    }
    return stalled;
}

void t2k_overlay_require_fresh_frame_probe(struct t2k_overlay *ov,
                                           uint64_t now_ms)
{
    if (!ov || !ov->heartbeat_enabled) return;
    if (ov->hb_callback) {
        wl_callback_destroy((struct wl_callback *)ov->hb_callback);
        ov->hb_callback = NULL;
    }
    ov->hb_cb_pending = false;
    ov->hb_have_cb = false;
    ov->hb_require_fresh = true;
    ov->hb_stalled = true;
    ov->hb_started = true;
    ov->hb_started_ms = now_ms;
    ov->hb_last_commit_ms = 0;
    T2K_WARN("overlay: requiring fresh compositor frame before resume");
}

bool t2k_overlay_session_heartbeat_prime(struct t2k_overlay *ov, int timeout_ms)
{
    if (!ov || !ov->heartbeat_enabled || !ov->configured || ov->failed)
        return false;
    uint64_t deadline = t2k_mono_ms() +
        (timeout_ms > 0 ? (uint64_t)timeout_ms : 0);
    struct wl_display *dpy = ov->display;
    int wlfd = wl_display_get_fd(dpy);
    while (t2k_mono_ms() <= deadline) {
        uint64_t now = t2k_mono_ms();
        t2k_overlay_poll_session_heartbeat(ov, now);
        if (ov->hb_have_cb) return true;
        int remain = (int)(deadline - now);
        int wait_ms = remain > 20 ? 20 : (remain > 0 ? remain : 1);
        while (wl_display_prepare_read(dpy) != 0) {
            if (wl_display_dispatch_pending(dpy) < 0) {
                ov->failed = true;
                return false;
            }
        }
        if (wl_display_flush(dpy) < 0 && errno != EAGAIN) {
            ov->failed = true;
            wl_display_cancel_read(dpy);
            return false;
        }
        struct pollfd pfd = { .fd = wlfd, .events = POLLIN };
        int pr = poll(&pfd, 1, wait_ms);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            if (wl_display_read_events(dpy) < 0) {
                ov->failed = true;
                return false;
            }
        } else {
            wl_display_cancel_read(dpy);
        }
        if (wl_display_dispatch_pending(dpy) < 0) {
            ov->failed = true;
            return false;
        }
        if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            ov->failed = true;
            return false;
        }
        if (ov->hb_have_cb) return true;
    }
    t2k_overlay_poll_session_heartbeat(ov, t2k_mono_ms());
    return ov->hb_have_cb;
}

bool t2k_overlay_session_stalled(const struct t2k_overlay *ov)
{
    return ov && ov->heartbeat_enabled && ov->hb_stalled;
}

static void overlay_destroy_heartbeat(struct t2k_overlay *ov)
{
    if (!ov) return;
    t2k_overlay_touch_gate_clear(ov);
    if (ov->hb_callback) {
        wl_callback_destroy((struct wl_callback *)ov->hb_callback);
        ov->hb_callback = NULL;
    }
    ov->hb_cb_pending = false;
    if (ov->hb_layer_surface) {
        zwlr_layer_surface_v1_destroy(
            (struct zwlr_layer_surface_v1 *)ov->hb_layer_surface);
        ov->hb_layer_surface = NULL;
    }
    if (ov->hb_surface) {
        wl_surface_destroy((struct wl_surface *)ov->hb_surface);
        ov->hb_surface = NULL;
    }
    if (ov->hb_buffer) {
        wl_buffer_destroy((struct wl_buffer *)ov->hb_buffer);
        ov->hb_buffer = NULL;
    }
    if (ov->hb_data && ov->hb_size) {
        munmap(ov->hb_data, ov->hb_size);
        ov->hb_data = NULL;
        ov->hb_size = 0;
    }
    ov->heartbeat_enabled = false;
    ov->hb_configured = false;
    ov->hb_started = false;
    ov->hb_cb_pending = false;
    ov->hb_have_cb = false;
    ov->hb_stalled = false;
    ov->hb_require_fresh = false;
    ov->hb_started_ms = 0;
    ov->hb_last_cb_ms = 0;
    ov->hb_last_commit_ms = 0;
}

static void overlay_destroy_main_surface(struct t2k_overlay *ov)
{
    if (!ov) return;
    if (ov->viewport) {
        wp_viewport_destroy((struct wp_viewport *)ov->viewport);
        ov->viewport = NULL;
    }
    destroy_soft_cursor(ov);
    destroy_buffers(ov);
    if (ov->layer_surface) {
        zwlr_layer_surface_v1_destroy(
            (struct zwlr_layer_surface_v1 *)ov->layer_surface);
        ov->layer_surface = NULL;
    }
    if (ov->surface) {
        wl_surface_destroy((struct wl_surface *)ov->surface);
        ov->surface = NULL;
    }
    ov->configured = false;
    ov->pending_redraw = false;
    ov->pointer_region_pending = false;
    ov->width = 0;
    ov->height = 0;
    ov->surface_w = 0;
    ov->surface_h = 0;
}

static void overlay_cleanup_lost_surfaces(struct t2k_overlay *ov)
{
    if (!ov) return;
    ov->output_cleanup_pending = false;
    overlay_destroy_main_surface(ov);
    overlay_destroy_heartbeat(ov);
    ov->active_touch_count = 0;
    ov->ext_pointer_active = false;
    ov->touch_handoff_pending = false;
    ov->output_layout_valid = false;
    if (ov->display)
        wl_display_flush((struct wl_display *)ov->display);
}

static int overlay_create_main_surface(struct t2k_overlay *ov,
                                       struct wl_output *layer_output)
{
    if (!ov || !ov->compositor || !ov->layer_shell) return -1;
    if (ov->surface || ov->layer_surface) return 0;
    struct wl_surface *surface =
        wl_compositor_create_surface((struct wl_compositor *)ov->compositor);
    if (!surface) return -1;
    ov->surface = surface;
    if (ov->viewporter) {
        ov->viewport = wp_viewporter_get_viewport(
            (struct wp_viewporter *)ov->viewporter, surface);
        if (ov->viewport)
            T2K_INFO("overlay: wp_viewporter ready for native-pixel canvas mapping");
        else
            T2K_WARN("overlay: failed to create viewport; using compositor logical pixels");
    }
    struct zwlr_layer_surface_v1 *ls = zwlr_layer_shell_v1_get_layer_surface(
        (struct zwlr_layer_shell_v1 *)ov->layer_shell, surface, layer_output,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "touch2key-overlay");
    if (!ls) {
        if (ov->viewport) {
            wp_viewport_destroy((struct wp_viewport *)ov->viewport);
            ov->viewport = NULL;
        }
        wl_surface_destroy(surface);
        ov->surface = NULL;
        return -1;
    }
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
    return 0;
}

void t2k_overlay_set_target_output(struct t2k_overlay *ov, const char *name)
{
    if (!ov) return;
    if (!name || !*name) {
        ov->target_output_name[0] = '\0';
        ov->target_output = NULL;
        return;
    }
    snprintf(ov->target_output_name, sizeof(ov->target_output_name), "%s", name);
    struct ovl_wl_output *o = ov->outputs;
    while (o) {
        if (o->has_name && strcmp(o->name, ov->target_output_name) == 0) {
            ov->target_output = o->output;
            break;
        }
        o = o->next;
    }
}

int t2k_overlay_recover_output(struct t2k_overlay *ov)
{
    if (!ov || ov->failed) return -1;
    if (!ov->output_lost) return 0;
    if (ov->output_recovery_pending) return 0;
    if (!ov->target_output_name[0]) return -1;
    if (!ov->target_output) {
        struct ovl_wl_output *o = ov->outputs;
        while (o) {
            if (o->has_name && strcmp(o->name, ov->target_output_name) == 0) {
                ov->target_output = o->output;
                break;
            }
            o = o->next;
        }
    }
    if (!ov->target_output) return -1;
    if (ov->output_cleanup_pending)
        overlay_cleanup_lost_surfaces(ov);
    if (ov->surface || ov->layer_surface || ov->heartbeat_enabled)
        overlay_cleanup_lost_surfaces(ov);
    if (ov->want_session_heartbeat) {
        if (t2k_overlay_enable_session_heartbeat(ov) < 0)
            return -1;
    }
    if (overlay_create_main_surface(ov,
            (struct wl_output *)ov->target_output) < 0) {
        overlay_destroy_heartbeat(ov);
        return -1;
    }
    ov->output_recovery_pending = true;
    ov->configured = false;
    ov->pending_redraw = false;
    if (ov->display)
        wl_display_flush((struct wl_display *)ov->display);
    T2K_INFO("overlay: rebuilding layer surfaces on output '%s'",
             ov->target_output_name);
    return 1;
}

bool t2k_overlay_output_lost(struct t2k_overlay *ov)
{
    if (!ov) return false;
    if (ov->output_cleanup_pending)
        overlay_cleanup_lost_surfaces(ov);
    if (ov->output_lost && ov->output_recovery_pending) {
        bool main_ok = ov->configured && ov->surface && ov->layer_surface;
        bool hb_ok = !ov->want_session_heartbeat ||
            (ov->heartbeat_enabled && ov->hb_configured && ov->hb_have_cb);
        if (main_ok && hb_ok) {
            int scale = 1, transform = 0, mw = 0, mh = 0;
            struct ovl_wl_output *o = ov->outputs;
            while (o) {
                if (o->output == (struct wl_output *)ov->target_output) {
                    scale = o->scale_x > 0 ? o->scale_x : 1;
                    transform = o->transform;
                    mw = o->mode_w;
                    mh = o->mode_h;
                    break;
                }
                o = o->next;
            }
            ov->output_lost = false;
            ov->output_recovery_pending = false;
            T2K_INFO("overlay: layer surfaces restored on output '%s' scale=%d transform=%d mode=%dx%d",
                     ov->target_output_name, scale, transform, mw, mh);
        }
    }
    return ov->output_lost;
}

int t2k_overlay_start(struct t2k_overlay *ov, const struct t2k_config *cfg,
                      struct t2k_state *state)
{
    struct t2k_overlay_touch_cb saved_cb = ov->touch_cb;
    bool want_heartbeat = ov->want_session_heartbeat;
    char target_output_name[64];
    snprintf(target_output_name, sizeof(target_output_name), "%s",
             ov->target_output_name);
    memset(ov, 0, sizeof(*ov));
    ov->cfg = cfg;
    ov->state = state;
    ov->touch_cb = saved_cb;
    ov->want_session_heartbeat = want_heartbeat;
    snprintf(ov->target_output_name, sizeof(ov->target_output_name), "%s",
             target_output_name);
    ov->cursor_idle_hide_ms = cfg->pointer.cursor_idle_hide_ms;
    const char *idle_env = getenv("T2K_CURSOR_IDLE_HIDE_MS");
    if (idle_env && *idle_env) {
        char *end = NULL;
        long v = strtol(idle_env, &end, 10);
        if (!*end && v >= 0 && v <= 3600000L) ov->cursor_idle_hide_ms = (uint64_t)v;
    }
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
    /* Registry globals are bound during the first dispatch above, after the
     * roundtrip sync was queued. A second roundtrip receives wl_seat names and
     * capabilities so the virtual pointer can be created on seat0. */
    if (wl_display_roundtrip(dpy) < 0) {
        T2K_ERR("overlay: Wayland seat roundtrip failed");
        t2k_overlay_destroy(ov);
        return 2;
    }
    if (ov->relative_pointer_manager)
        T2K_INFO("overlay: zwp_relative_pointer_manager_v1 available");
    else
        T2K_WARN("overlay: relative-pointer protocol unavailable; edge-clamped fallback will be used");
    if (!ov->compositor || !ov->shm || !ov->layer_shell) {
        T2K_ERR("overlay: zwlr_layer_shell_v1 unavailable (compositor=%p shm=%p layer_shell=%p); refusing non-layer-shell fallback",
                ov->compositor, ov->shm, ov->layer_shell);
        t2k_overlay_destroy(ov);
        return 3;
    }
    if (ov->target_output_name[0]) {
        struct ovl_wl_output *o = ov->outputs;
        while (o) {
            if (o->has_name && strcmp(o->name, ov->target_output_name) == 0) {
                ov->target_output = o->output;
                break;
            }
            o = o->next;
        }
        if (!ov->target_output)
            T2K_WARN("overlay: target output '%s' not bound at startup; using compositor placement",
                     ov->target_output_name);
    }
    if (ov->vpointer_manager) {
        /* Keep the injected virtual pointer on the default seat (seat0) that
         * owns keyboard focus, the host pointer and XWayland.  Sway moves the
         * touch device to a separate seat so touch input cannot cancel the
         * virtual pointer, but putting the virtual pointer on that touch-only
         * seat means XWayland/Proton games never receive its pointer events. */
        struct wl_seat *pointer_seat = NULL;
        for (int i = 0; i < ov->n_seat_ctx; i++) {
            struct ovl_seat_ctx *ctx = ov->seat_ctx[i];
            if (ctx && ctx->seat && strcmp(ctx->name, "seat0") == 0) {
                pointer_seat = ctx->seat;
                break;
            }
        }
        if (!pointer_seat) {
            for (int i = 0; i < ov->n_seat_ctx; i++) {
                struct ovl_seat_ctx *ctx = ov->seat_ctx[i];
                if (ctx && ctx->seat && ctx->pointer) {
                    pointer_seat = ctx->seat;
                    break;
                }
            }
        }
        if (!pointer_seat && ov->n_seat_ctx > 0 && ov->seat_ctx[0])
            pointer_seat = ((struct ovl_seat_ctx *)ov->seat_ctx[0])->seat;
        ov->vpointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(
            (struct zwlr_virtual_pointer_manager_v1 *)ov->vpointer_manager,
            pointer_seat);
        if (ov->vpointer)
            T2K_INFO("overlay: wlr virtual pointer ready (seat=%p)", (void *)pointer_seat);
        else T2K_WARN("overlay: failed to create virtual pointer; touchpad mouse injection disabled");
    } else {
        T2K_WARN("overlay: zwlr_virtual_pointer_manager_v1 unavailable; touchpad mouse injection disabled");
    }
    /* Create the tiny render-heartbeat layer surface before the main overlay
     * so its initial map/commit does not reconfigure the primary surface. */
    if (ov->want_session_heartbeat) {
        if (t2k_overlay_enable_session_heartbeat(ov) < 0)
            T2K_WARN("overlay: failed to create session-lock render heartbeat surface");
    }
    if (overlay_create_main_surface(ov,
            (struct wl_output *)ov->target_output) < 0) {
        T2K_ERR("overlay: failed to create main layer surface");
        t2k_overlay_destroy(ov);
        return 2;
    }
    for (int i = 0; i < 100 && !ov->configured && !ov->output_lost &&
                    !ov->failed; i++) {
        if (wl_display_roundtrip(dpy) < 0) break;
        if (!ov->configured) usleep(10000);
    }
    if (!ov->configured || ov->failed || ov->output_lost) {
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
    if (ov->cursor_shm && ov->cursor_shm_size) {
        munmap(ov->cursor_shm, ov->cursor_shm_size);
        ov->cursor_shm = NULL;
        ov->cursor_shm_size = 0;
    }
    destroy_buffers(ov);
    destroy_soft_cursor(ov);
    while (ov->ft_toplevels) {
        struct t2k_ft_toplevel *t = ov->ft_toplevels;
        ov->ft_toplevels = t->next;
        if (t->handle) zwlr_foreign_toplevel_handle_v1_destroy(t->handle);
        free(t);
    }
    if (ov->ft_manager) {
        zwlr_foreign_toplevel_manager_v1_stop(
            (struct zwlr_foreign_toplevel_manager_v1 *)ov->ft_manager);
        ov->ft_manager = NULL;
    }
    ov->ft_active_toplevel = NULL;
    ov->menu_target = NULL;
    if (ov->theme_cursor_surface) {
        wl_surface_destroy((struct wl_surface *)ov->theme_cursor_surface);
        ov->theme_cursor_surface = NULL;
    }
    if (ov->theme_cursor_buffer) {
        wl_buffer_destroy((struct wl_buffer *)ov->theme_cursor_buffer);
        ov->theme_cursor_buffer = NULL;
    }
    if (ov->theme_cursor_data && ov->theme_cursor_size) {
        munmap(ov->theme_cursor_data, ov->theme_cursor_size);
        ov->theme_cursor_data = NULL;
        ov->theme_cursor_size = 0;
    }
    ov->theme_cursor_ready = false;
    if (ov->blank_cursor_surface) {
        wl_surface_destroy((struct wl_surface *)ov->blank_cursor_surface);
        ov->blank_cursor_surface = NULL;
    }
    if (ov->blank_cursor_buffer) {
        wl_buffer_destroy((struct wl_buffer *)ov->blank_cursor_buffer);
        ov->blank_cursor_buffer = NULL;
    }
    if (ov->blank_cursor_data && ov->blank_cursor_size) {
        munmap(ov->blank_cursor_data, ov->blank_cursor_size);
        ov->blank_cursor_data = NULL;
        ov->blank_cursor_size = 0;
    }
    ov->blank_cursor_ready = false;
    overlay_destroy_heartbeat(ov);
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
            if (ctx->relative_pointer)
                zwp_relative_pointer_v1_destroy(ctx->relative_pointer);
            if (ctx->pointer) wl_pointer_destroy(ctx->pointer);
            if (ctx->touch) wl_touch_destroy(ctx->touch);
            if (ctx->seat) wl_seat_destroy(ctx->seat);
            free(ctx);
        }
        ov->seat_ctx[i] = NULL;
    }
    ov->n_seat_ctx = 0;
    if (ov->relative_pointer_manager) {
        zwp_relative_pointer_manager_v1_destroy(
            (struct zwp_relative_pointer_manager_v1 *)ov->relative_pointer_manager);
        ov->relative_pointer_manager = NULL;
    }
    if (ov->layer_surface) {
        zwlr_layer_surface_v1_destroy((struct zwlr_layer_surface_v1 *)ov->layer_surface);
        ov->layer_surface = NULL;
    }
    if (ov->surface) {
        wl_surface_destroy((struct wl_surface *)ov->surface);
        ov->surface = NULL;
    }
    overlay_destroy_outputs(ov);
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
    show_xwayland_cursor();
    if (ov->display) {
        wl_display_disconnect((struct wl_display *)ov->display);
        ov->display = NULL;
    }
    ov->started = false;
}

int t2k_overlay_prepare_poll(struct t2k_overlay *ov)
{
    struct wl_display *dpy = ov->display;
    if (!dpy || ov->failed) return -1;
    if (ov->output_cleanup_pending)
        overlay_cleanup_lost_surfaces(ov);
    commit_pointer_region(ov);
    while (wl_display_prepare_read(dpy) != 0) {
        if (wl_display_dispatch_pending(dpy) < 0) {
            ov->failed = true;
            return -1;
        }
        if (ov->output_cleanup_pending)
            overlay_cleanup_lost_surfaces(ov);
        commit_pointer_region(ov);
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
    if (!dpy || ov->failed) return -1;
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
    if (ov->output_cleanup_pending)
        overlay_cleanup_lost_surfaces(ov);
    commit_pointer_region(ov);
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
    if (!ov) return false;
    if (ov->nested_input && ov->soft_pos_valid) {
        if (x) *x = ov->soft_x;
        if (y) *y = ov->soft_y;
        return true;
    }
    if (ov->compositor_cursor && ov->pointer_hole_pos_valid) {
        if (x) *x = ov->pointer_hole_x;
        if (y) *y = ov->pointer_hole_y;
        return true;
    }
    if (!ov->pointer_hole_active) return false;
    if (x) *x = ov->pointer_hole_x;
    if (y) *y = ov->pointer_hole_y;
    return true;
}

bool t2k_overlay_touch_active(const struct t2k_overlay *ov)
{
    return ov && ov->active_touch_count > 0;
}

bool t2k_overlay_app_camera(const struct t2k_overlay *ov)
{
    /* XFixes cursor images still describe the app when we hide the pointer
     * for idle/touch. Never use our own hide flags as a camera signal. */
    if (!ov) return false;
    if (ov->compositor_cursor) return ov->app_camera;
    return ov->x_cursor_hidden && ov->xwayland_input_focus;
}

const struct t2k_gesture *t2k_overlay_gesture(const struct t2k_overlay *ov, bool camera)
{
    const struct t2k_ft_toplevel *t = ov->ft_active_toplevel;
    if (!t || !t->activated || t->minimized) return NULL;
    return t2k_gesture_for(&ov->cfg->pointer, t->app_id, t->title, camera);
}

static bool ft_is_touch2key_ui(const struct t2k_ft_toplevel *t)
{
    return t && (!strcmp(t->app_id, "io.touch2key.Editor") ||
                 !strcmp(t->title, "Touch2Key Editor") ||
                 !strcmp(t->title, "Touch2Key Menu"));
}

bool t2k_overlay_editor_focused(const struct t2k_overlay *ov)
{
    const struct t2k_ft_toplevel *t = ov->ft_active_toplevel;
    return t && t->activated && !t->minimized && !ov->input_suppressed &&
           (!ov->target_output || t->on_target) && ft_is_touch2key_ui(t);
}

/* A newly mapped game or dialog can cover the fullscreen editor. Reclaim
 * the nested seat whenever focus is stolen while our editor process is
 * alive (the caller decides when that is appropriate). */
bool t2k_overlay_reactivate_editor(struct t2k_overlay *ov)
{
    if (ov->input_suppressed || !ov->n_seat_ctx) return false;
    const struct ovl_seat_ctx *ctx = ov->seat_ctx[0];
    if (!ctx || !ctx->seat) return false;
    for (struct t2k_ft_toplevel *t = ov->ft_toplevels; t; t = t->next) {
        if (t->activated || (ov->target_output && !t->on_target) ||
            !ft_is_touch2key_ui(t))
            continue;
        zwlr_foreign_toplevel_handle_v1_activate(t->handle, ctx->seat);
        wl_display_flush(ov->display);
        return true;
    }
    return false;
}

/* Some XWayland games advertise WM_HINTS input=False (ICCCM Globally Active).
 * labwc then offers focus via WM_TAKE_FOCUS instead of focusing the view
 * directly.  While the in-game UI has the compositor focus we suppress the
 * XWayland deactivation, so such a game still believes it owns X11 focus and
 * never answers a later focus offer; closing the UI would leave the seat with
 * no keyboard focus (touch buttons/WASD output go nowhere).  Temporarily set
 * InputHint for the captured X11 window while the UI is open so labwc can
 * restore focus directly, then put the original hints back once it is active. */
static unsigned long g_x11_restore_focus_win;
static unsigned long g_x11_restore_focus_flags;
static unsigned long g_x11_restore_focus_input;
static bool g_x11_restore_focus_changed;
static uint64_t g_x11_restore_focus_deadline_ms;

static unsigned char *x11_get_prop(void *dpy, unsigned long win,
                                   unsigned long prop, unsigned long *nitems,
                                   int *format)
{
    if (!g_x11_get_window_property) return NULL;
    unsigned long type = 0, after = 0;
    unsigned char *data = NULL;
    int fmt = 0;
    unsigned long n = 0;
    if (g_x11_get_window_property(dpy, win, prop, 0, 64, 0, 0, &type, &fmt,
                                  &n, &after, &data) != 0 || !data)
        return NULL;
    if (nitems) *nitems = n;
    if (format) *format = fmt;
    return data;
}

static bool x11_str_eq_trimmed(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a == ' ' || *a == '\t' || *a == '\r' || *a == '\n') a++;
    while (*b == ' ' || *b == '\t' || *b == '\r' || *b == '\n') b++;
    size_t la = strlen(a), lb = strlen(b);
    while (la > 0 && (a[la - 1] == ' ' || a[la - 1] == '\t' ||
                      a[la - 1] == '\r' || a[la - 1] == '\n')) la--;
    while (lb > 0 && (b[lb - 1] == ' ' || b[lb - 1] == '\t' ||
                      b[lb - 1] == '\r' || b[lb - 1] == '\n')) lb--;
    return la == lb && memcmp(a, b, la) == 0;
}

static bool x11_window_matches_target(void *dpy, unsigned long win,
                                      const char *title, const char *app)
{
    if (!g_x11_intern_atom) return false;
    if (app && *app) {
        unsigned long prop = g_x11_intern_atom(dpy, "WM_CLASS", 0);
        unsigned long n = 0;
        int fmt = 0;
        unsigned char *data = x11_get_prop(dpy, win, prop, &n, &fmt);
        if (data && fmt == 8 && n > 0) {
            const char *inst = (const char *)data;
            size_t l1 = strlen(inst);
            const char *cls = l1 + 1 < n ? inst + l1 + 1 : NULL;
            bool match = !strcmp(inst, app) || (cls && !strcmp(cls, app));
            g_x11_free(data);
            if (match) return true;
        } else if (data) {
            g_x11_free(data);
        }
    }
    if (title && *title) {
        unsigned long prop = g_x11_intern_atom(dpy, "_NET_WM_NAME", 0);
        unsigned long n = 0;
        int fmt = 0;
        unsigned char *data = x11_get_prop(dpy, win, prop, &n, &fmt);
        if (data && fmt == 8 && n > 0) {
            char buf[256];
            size_t len = n < sizeof(buf) - 1 ? n : sizeof(buf) - 1;
            memcpy(buf, data, len);
            buf[len] = 0;
            bool match = x11_str_eq_trimmed(buf, title);
            g_x11_free(data);
            if (match) return true;
        } else if (data) {
            g_x11_free(data);
        }
        prop = g_x11_intern_atom(dpy, "WM_NAME", 0);
        data = x11_get_prop(dpy, win, prop, &n, &fmt);
        if (data && fmt == 8 && n > 0) {
            char buf[256];
            size_t len = n < sizeof(buf) - 1 ? n : sizeof(buf) - 1;
            memcpy(buf, data, len);
            buf[len] = 0;
            bool match = x11_str_eq_trimmed(buf, title);
            g_x11_free(data);
            if (match) return true;
        } else if (data) {
            g_x11_free(data);
        }
    }
    return false;
}

static void x11_restore_focus_hints(void)
{
    if (!g_x11_restore_focus_changed) return;
    g_x11_restore_focus_changed = false;
    if (!g_x11_display || !g_x11_intern_atom || !g_x11_change_property ||
        !g_x11_restore_focus_win)
        return;
    unsigned long prop = g_x11_intern_atom(g_x11_display, "WM_HINTS", 0);
    unsigned long n = 0;
    int fmt = 0;
    unsigned char *data = x11_get_prop(g_x11_display, g_x11_restore_focus_win,
                                       prop, &n, &fmt);
    if (!data) return;
    if (fmt == 32 && n >= 2) {
        unsigned long *h = (unsigned long *)data;
        h[0] = g_x11_restore_focus_flags;
        h[1] = g_x11_restore_focus_input;
        g_x11_change_property(g_x11_display, g_x11_restore_focus_win, prop,
                              prop, 32, 0, (const unsigned char *)h, (int)n);
        if (g_x11_flush) g_x11_flush(g_x11_display);
    }
    g_x11_free(data);
}

static void x11_prepare_focus_restore(const char *title, const char *app)
{
    x11_restore_focus_hints();
    if (!init_xfixes() || !g_x11_display || !g_x11_intern_atom ||
        !g_x11_get_window_property || !g_x11_change_property)
        return;
    void *dpy = g_x11_display;
    unsigned long root = g_x11_default_root_window(dpy);
    unsigned long win = 0;
    unsigned long prop_active = g_x11_intern_atom(dpy, "_NET_ACTIVE_WINDOW", 0);
    unsigned long n = 0;
    int fmt = 0;
    unsigned char *data = x11_get_prop(dpy, root, prop_active, &n, &fmt);
    if (data) {
        if (fmt == 32 && n >= 1) win = ((unsigned long *)data)[0];
        g_x11_free(data);
    }
    if (!win && g_x11_get_input_focus) {
        int revert = 0;
        g_x11_get_input_focus(dpy, &win, &revert);
    }
    if (win <= 1) return;
    if (!x11_window_matches_target(dpy, win, title, app)) return;
    unsigned long prop_hints = g_x11_intern_atom(dpy, "WM_HINTS", 0);
    data = x11_get_prop(dpy, win, prop_hints, &n, &fmt);
    if (!data) return;
    if (fmt == 32 && n >= 2) {
        unsigned long *h = (unsigned long *)data;
        if ((h[0] & 1ul) && h[1] == 0) {
            g_x11_restore_focus_win = win;
            g_x11_restore_focus_flags = h[0];
            g_x11_restore_focus_input = h[1];
            h[0] |= 1ul;
            h[1] = 1;
            if (g_x11_change_property(dpy, win, prop_hints, prop_hints, 32, 0,
                                      (const unsigned char *)h, (int)n) != 0) {
                g_x11_restore_focus_changed = true;
                g_x11_restore_focus_deadline_ms = t2k_mono_ms() + 1000;
                if (g_x11_sync) g_x11_sync(dpy, 0);
                else if (g_x11_flush) g_x11_flush(dpy);
                T2K_INFO("overlay: enabled WM_HINTS input for focused XWayland window");
            }
        }
    }
    g_x11_free(data);
}

void t2k_overlay_poll_focus_restore(struct t2k_overlay *ov, uint64_t now)
{
    if (!g_x11_restore_focus_changed) return;
    if (ov && ov->editing) {
        g_x11_restore_focus_deadline_ms = now + 1000;
        return;
    }
    if (ov && ov->menu_target && t2k_overlay_menu_target_focused(ov)) {
        x11_restore_focus_hints();
        return;
    }
    if (g_x11_restore_focus_deadline_ms &&
        now >= g_x11_restore_focus_deadline_ms)
        x11_restore_focus_hints();
}

bool t2k_overlay_restore_menu_target(struct t2k_overlay *ov)
{
    if (!ov || !ov->menu_target || !ov->n_seat_ctx) return false;
    const struct ovl_seat_ctx *ctx = ov->seat_ctx[0];
    if (!ctx || !ctx->seat || !ov->menu_target->handle) return false;
    struct t2k_ft_toplevel *t = ov->menu_target;
    if (t->activated && !t->minimized) return false;
    zwlr_foreign_toplevel_handle_v1_activate(t->handle, ctx->seat);
    wl_display_flush(ov->display);
    return true;
}

int t2k_overlay_toplevel_snapshot(const struct t2k_overlay *ov,
                                 struct t2k_toplevel_entry *out, int max)
{
    if (!ov || !out || max <= 0) return 0;
    int n = 0;
    for (const struct t2k_ft_toplevel *t = ov->ft_toplevels;
         t && n < max; t = t->next) {
        if (!t->handle) continue;
        if (!strcmp(t->app_id, "io.touch2key.Editor") ||
            !strcmp(t->title, "Touch2Key Editor") ||
            !strcmp(t->title, "Touch2Key Menu") ||
            !strcmp(t->title, "Touch2Key 编辑器") ||
            !strcmp(t->title, "Touch2Key 菜单"))
            continue;
        struct t2k_toplevel_entry *e = &out[n++];
        memset(e, 0, sizeof(*e));
        e->id = t->id;
        e->activated = t->activated;
        e->minimized = t->minimized;
        snprintf(e->title, sizeof(e->title), "%s", t->title);
        snprintf(e->app_id, sizeof(e->app_id), "%s", t->app_id);
    }
    return n;
}

bool t2k_overlay_activate_toplevel_id(struct t2k_overlay *ov, uint64_t id)
{
    if (!ov || !id || !ov->n_seat_ctx) return false;
    const struct ovl_seat_ctx *ctx = ov->seat_ctx[0];
    if (!ctx || !ctx->seat) return false;
    for (struct t2k_ft_toplevel *t = ov->ft_toplevels; t; t = t->next) {
        if (t->id != id || !t->handle) continue;
        zwlr_foreign_toplevel_handle_v1_activate(t->handle, ctx->seat);
        wl_display_flush(ov->display);
        return true;
    }
    return false;
}

bool t2k_overlay_menu_target_focused(const struct t2k_overlay *ov)
{
    const struct t2k_ft_toplevel *t = ov->menu_target;
    return t && t == ov->ft_active_toplevel && t->activated && !t->minimized &&
           !ov->input_suppressed && (!ov->target_output || t->on_target);
}

bool t2k_overlay_mark_menu_target(struct t2k_overlay *ov)
{
    ov->menu_target = ov->ft_active_toplevel;
    if (t2k_overlay_editor_focused(ov) || !t2k_overlay_menu_target_focused(ov))
        ov->menu_target = NULL;
    if (ov->menu_target)
        x11_prepare_focus_restore(ov->menu_target->title,
                                  ov->menu_target->app_id);
    return ov->menu_target != NULL;
}

uint64_t t2k_overlay_focus_seq(const struct t2k_overlay *ov)
{
    return ov ? ov->focus_seq : 0;
}

void t2k_overlay_release_buttons(struct t2k_overlay *ov)
{
    if (!ov) return;
    while (ov->n_vptr_down_buttons > 0) {
        uint32_t code = ov->vptr_down_buttons[ov->n_vptr_down_buttons - 1];
        t2k_overlay_vpointer_button(ov, code, false);
    }
}

void t2k_overlay_reset_touch_state(struct t2k_overlay *ov)
{
    if (!ov) return;
    ov->active_touch_count = 0;
    ov->last_touch_ms = 0;
    ov->ext_pointer_active = false;
    ov->touch_camera = false;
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
    ov->pointer_region_pending = false;
}

void t2k_overlay_set_compositor_cursor(struct t2k_overlay *ov, bool use)
{
    if (!ov) return;
    ov->compositor_cursor = use;
    if (use) {
        destroy_soft_cursor(ov);
        ov->cursor_last_motion_ms = t2k_mono_ms();
        ov->compositor_cursor_auto_hidden = false;
    }
}

void t2k_overlay_set_output_layout(struct t2k_overlay *ov,
                                   int overlay_x, int overlay_y,
                                   int layout_x, int layout_y,
                                   int layout_w, int layout_h)
{
    if (!ov) return;
    if (layout_w <= 0 || layout_h <= 0) {
        ov->output_layout_valid = false;
        return;
    }
    if (ov->output_layout_valid &&
        ov->output_origin_x == overlay_x &&
        ov->output_origin_y == overlay_y &&
        ov->output_layout_x == layout_x &&
        ov->output_layout_y == layout_y &&
        ov->output_layout_w == layout_w &&
        ov->output_layout_h == layout_h)
        return;
    ov->output_layout_valid = true;
    ov->output_origin_x = overlay_x;
    ov->output_origin_y = overlay_y;
    ov->output_layout_x = layout_x;
    ov->output_layout_y = layout_y;
    ov->output_layout_w = layout_w;
    ov->output_layout_h = layout_h;
    T2K_INFO("overlay: output layout local_origin=%d,%d total=%dx%d",
             overlay_x - layout_x, overlay_y - layout_y,
             ov->output_layout_w, ov->output_layout_h);
}

/* Tree hit tests use global logical coordinates, including negative origins. */
void t2k_overlay_to_sway_point(const struct t2k_overlay *ov, double x, double y,
                               double *gx, double *gy)
{
    *gx = native_to_surface_x(ov, x) + (ov->output_layout_valid ? ov->output_origin_x : 0);
    *gy = native_to_surface_y(ov, y) + (ov->output_layout_valid ? ov->output_origin_y : 0);
}

void t2k_overlay_set_xwayland_focus_guard(struct t2k_overlay *ov, bool guard)
{
    if (!ov || !ov->cursor_shm || !ov->cursor_shm_size) return;
    struct t2k_nested_cursor_shm *shm =
        (struct t2k_nested_cursor_shm *)ov->cursor_shm;
    __atomic_store_n(&shm->guard_xwayland_focus, guard ? 1u : 0u,
                     __ATOMIC_RELEASE);
}

int t2k_overlay_enable_nested_input(struct t2k_overlay *ov, const char *shm_path)
{
    if (!ov || !shm_path || !*shm_path) return -1;
    int fd = open(shm_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    size_t sz = sizeof(struct t2k_nested_cursor_shm);
    if (ftruncate(fd, (off_t)sz) < 0) {
        close(fd);
        return -1;
    }
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return -1;
    if (ov->cursor_shm && ov->cursor_shm_size)
        munmap(ov->cursor_shm, ov->cursor_shm_size);
    memset(p, 0, sz);
    ov->cursor_shm = p;
    ov->cursor_shm_size = sz;
    ov->nested_input = true;
    /* Start with the software cursor hidden; it appears on the first real
     * pointer movement and auto-hides again after idle timeout. */
    ov->soft_cursor_auto_hidden = true;
    if (!ov->soft_cursor_hidden) hide_soft_cursor(ov);
    if (ov->soft_pos_valid)
        nested_cursor_publish(ov, ov->soft_x, ov->soft_y);
    refresh_input_region(ov);
    T2K_INFO("overlay: nested input forwarding active (shm=%s)", shm_path);
    return 0;
}

bool t2k_overlay_get_cursor_pos(const struct t2k_overlay *ov, double *x, double *y)
{
    if (!ov || !ov->soft_pos_valid) return false;
    if (x) *x = ov->soft_x;
    if (y) *y = ov->soft_y;
    return true;
}

void t2k_overlay_inject_touch_down(struct t2k_overlay *ov, int id, double x, double y)
{
    if (!ov) return;
    handle_touch_down(ov, id, x, y);
}

void t2k_overlay_inject_touch_move(struct t2k_overlay *ov, int id, double x, double y)
{
    if (!ov) return;
    handle_touch_move(ov, id, x, y);
}

void t2k_overlay_inject_touch_up(struct t2k_overlay *ov, int id)
{
    if (!ov) return;
    handle_touch_up(ov, id);
}

void t2k_overlay_inject_touch_cancel(struct t2k_overlay *ov)
{
    if (!ov) return;
    handle_touch_cancel(ov);
}

void t2k_overlay_inject_touch_frame(struct t2k_overlay *ov)
{
    if (!ov) return;
    handle_touch_frame(ov);
}

void t2k_overlay_hide_soft_cursor(struct t2k_overlay *ov)
{
    if (!ov) return;
    ov->soft_cursor_touch_hidden = true;
    hide_soft_cursor(ov);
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

void t2k_overlay_set_direct_touch(struct t2k_overlay *ov, bool enable)
{
    if (!ov || ov->direct_touch == enable) return;
    ov->direct_touch = enable;
    refresh_input_region(ov);
}

void t2k_overlay_set_touch_anchor(struct t2k_overlay *ov, double x, double y)
{
    if (!ov) return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (ov->width > 0 && x > ov->width - 1) x = ov->width - 1;
    if (ov->height > 0 && y > ov->height - 1) y = ov->height - 1;
    ov->touch_anchor_valid = true;
    ov->touch_anchor_x = x;
    ov->touch_anchor_y = y;
    if (ov->have_ptr_pos) {
        ov->touch_anchor_host_x = ov->last_ptr_x;
        ov->touch_anchor_host_y = ov->last_ptr_y;
        ov->touch_anchor_have_host = true;
    } else {
        ov->touch_anchor_have_host = false;
    }
}

void t2k_overlay_set_direct_touch_active(struct t2k_overlay *ov, bool active)
{
    if (!ov || ov->direct_touch_active == active) return;
    ov->direct_touch_active = active;
    if (!ov->configured || ov->closed || ov->failed || !ov->surface) return;
    ov->pointer_region_pending = true;
    commit_pointer_region(ov);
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

static void set_pointer_hole_impl(struct t2k_overlay *ov, bool active,
                                 double x, double y,
                                 bool extra_active, double extra_x, double extra_y)
{
    if (!ov || !ov->configured || ov->closed || ov->failed) return;
    if (ov->pointer_hole_suppressed) {
        active = false;
        extra_active = false;
    }
    bool want_extra = active && extra_active;
    bool active_changed = ov->pointer_hole_active != active ||
                          ov->pointer_extra_active != want_extra;
    bool changed = active_changed ||
                   (active && (!ov->pointer_hole_active ||
                               fabs(ov->pointer_region_x - x) >= POINTER_REGION_STEP ||
                               fabs(ov->pointer_region_y - y) >= POINTER_REGION_STEP)) ||
                   (want_extra &&
                    (!ov->pointer_extra_active ||
                     fabs(ov->pointer_region_extra_x - extra_x) >= POINTER_REGION_STEP ||
                     fabs(ov->pointer_region_extra_y - extra_y) >= POINTER_REGION_STEP));
    ov->pointer_hole_active = active;
    ov->pointer_hole_x = x;
    ov->pointer_hole_y = y;
    if (active) ov->pointer_hole_pos_valid = true;
    ov->pointer_extra_active = want_extra;
    ov->pointer_extra_x = extra_x;
    ov->pointer_extra_y = extra_y;
    if (!changed) return;
    ov->pointer_region_x = x;
    ov->pointer_region_y = y;
    ov->pointer_region_extra_x = extra_x;
    ov->pointer_region_extra_y = extra_y;
    ov->pointer_region_pending = true;
    /* A moved aperture must keep up with the pointer. A delayed input-region
     * update leaves the overlay catching events intended for the app and feels
     * like an invisible wall when the pointer crosses its edge. */
    commit_pointer_region(ov);
}

void t2k_overlay_set_pointer_hole(struct t2k_overlay *ov, bool active, double x, double y)
{
    set_pointer_hole_impl(ov, active, x, y, false, 0.0, 0.0);
}

void t2k_overlay_set_pointer_hole_pair(struct t2k_overlay *ov, bool active,
                                       double x, double y,
                                       double extra_x, double extra_y)
{
    set_pointer_hole_impl(ov, active, x, y, true, extra_x, extra_y);
}

void t2k_overlay_set_pointer_hole_suppressed(struct t2k_overlay *ov, bool suppressed)
{
    if (!ov || ov->pointer_hole_suppressed == suppressed) return;
    double x = ov->pointer_hole_x, y = ov->pointer_hole_y;
    bool was_valid = ov->pointer_hole_pos_valid;
    ov->pointer_hole_suppressed = suppressed;
    if (suppressed) {
        set_pointer_hole_impl(ov, false, x, y, false, 0.0, 0.0);
        ov->pointer_hole_x = x;
        ov->pointer_hole_y = y;
        ov->pointer_hole_pos_valid = was_valid;
    } else {
        set_pointer_hole_impl(ov, was_valid, x, y, false, 0.0, 0.0);
    }
    T2K_INFO("overlay: pointer hole suppressed=%d", suppressed ? 1 : 0);
}

void t2k_overlay_set_input_suppressed(struct t2k_overlay *ov, bool suppressed)
{
    if (!ov || ov->input_suppressed == suppressed) return;
    ov->input_suppressed = suppressed;
    if (suppressed) {
        t2k_overlay_touch_gate_clear(ov);
        ov->active_touch_count = 0;
        ov->ext_pointer_active = false;
        ov->touch_handoff_pending = false;
        ov->wayland_pointer_offset_active = false;
    }
    T2K_INFO("overlay: input suppressed=%d", suppressed ? 1 : 0);
}

void t2k_overlay_hide_compositor_cursor(struct t2k_overlay *ov,
                                        double x, double y)
{
    if (!ov || !ov->configured || ov->closed || ov->failed ||
        !ov->compositor_cursor)
        return;
    /* Capturing pointer focus on the overlay hides Sway's effective cursor,
     * but also sends wl_pointer.leave to the focused application and would
     * flicker its hover state during a touch gesture.  Use capture only when
     * the touch point is on the Sway desktop (no visible application view
     * covers it); over an application keep the hole and hide the XWayland
     * cursor through XFixes instead.  Querying layout geometry avoids the
     * stale foreign-toplevel activation race of checking keyboard focus. */
    bool over_view = true;
    if (ov->width > 0 && ov->height > 0 && ov->surface_w > 0 &&
        ov->surface_h > 0) {
        double gx, gy;
        t2k_overlay_to_sway_point(ov, x, y, &gx, &gy);
        over_view = t2k_sway_point_over_view(gx, gy);
    }
    if (over_view)
        return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (ov->width > 0 && x > ov->width - 1) x = ov->width - 1;
    if (ov->height > 0 && y > ov->height - 1) y = ov->height - 1;
    /* Keep the logical cursor position in pointer_hole_* but remove the
     * pass-through hole so the overlay owns pointer focus.  Rebase both Sway
     * seats without moving them: the overlay then receives wl_pointer.enter
     * and can set a NULL cursor image, hiding the effective seat0 cursor and
     * any leftover host-seat ghost cursor even when no pointer motion occurs
     * after a touch gesture. */
    t2k_overlay_set_pointer_hole(ov, false, x, y);
    ov->pointer_hole_x = x;
    ov->pointer_hole_y = y;
    ov->pointer_hole_pos_valid = true;
    ov->compositor_capture_hidden = true;
    ov->touch_probe_pending = false;
    if (ov->display)
        wl_display_roundtrip((struct wl_display *)ov->display);
    bool r0 = t2k_sway_seat_cursor_move("seat0", 0, 0);
    bool r1 = t2k_sway_seat_cursor_move("touch2key-mouse", 0, 0);
    T2K_INFO("overlay: compositor capture hide x=%.1f y=%.1f r0=%d r1=%d",
             x, y, r0 ? 1 : 0, r1 ? 1 : 0);
}

bool t2k_overlay_query_xwayland_pointer_native(struct t2k_overlay *ov,
                                               double *x, double *y)
{
    if (!ov || !x || !y || !init_xfixes() || !g_x11_display ||
        !g_x11_get_input_focus || !g_x11_query_pointer ||
        !g_x11_default_root_window)
        return false;
    unsigned long focus = 0;
    int revert = 0;
    g_x11_get_input_focus(g_x11_display, &focus, &revert);
    if (focus <= 1) return false;
    unsigned long root = g_x11_default_root_window(g_x11_display);
    if (!root) return false;
    unsigned long rr = 0, cr = 0;
    int rx = 0, ry = 0, wx = 0, wy = 0;
    unsigned int mask = 0;
    if (!g_x11_query_pointer(g_x11_display, root, &rr, &cr,
                             &rx, &ry, &wx, &wy, &mask))
        return false;
    /* Keyboard focus can stay on X11 after the pointer reaches the Sway
     * desktop. Its stale root coordinates must never pull the hole back. */
    if (!cr) return false;
    g_xptr_x = rx;
    g_xptr_y = ry;
    g_xptr_valid = true;
    double sx = (ov->width > 0 && ov->surface_w > 0)
        ? (double)ov->width / (double)ov->surface_w : 1.0;
    double sy = (ov->height > 0 && ov->surface_h > 0)
        ? (double)ov->height / (double)ov->surface_h : 1.0;
    double nx = rx * sx, ny = ry * sy;
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    if (ov->width > 0 && nx > ov->width - 1) nx = ov->width - 1;
    if (ov->height > 0 && ny > ov->height - 1) ny = ov->height - 1;
    *x = nx;
    *y = ny;
    return true;
}

void t2k_overlay_track_cursor(struct t2k_overlay *ov, double x, double y)
{
    if (!ov || ov->compositor_cursor) return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > ov->width - 1) x = ov->width - 1;
    if (y > ov->height - 1) y = ov->height - 1;
    ov->soft_x = x;
    ov->soft_y = y;
    ov->soft_pos_valid = true;
    nested_cursor_publish(ov, x, y);
}

void t2k_overlay_track_cursor_relative(struct t2k_overlay *ov, double dx, double dy)
{
    if (!ov || ov->compositor_cursor) return;
    if (!ov->soft_pos_valid) {
        ov->soft_x = ov->width > 0 ? ov->width / 2.0 : 0.0;
        ov->soft_y = ov->height > 0 ? ov->height / 2.0 : 0.0;
        ov->soft_pos_valid = true;
    }
    double x = ov->soft_x + dx;
    double y = ov->soft_y + dy;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (ov->width > 0 && x > ov->width - 1) x = ov->width - 1;
    if (ov->height > 0 && y > ov->height - 1) y = ov->height - 1;
    update_soft_cursor_ex(ov, x, y, true);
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
     * spurious relative-motion delta on pointer-locked compositors.
     * wlr_virtual_pointer_v1.motion_absolute normalizes across the whole
     * output-layout bounding box; translate overlay-local logical
     * coordinates with the output's layout origin when known. */
    const double q = 256.0;
    uint32_t num_x, num_y, ext_x, ext_y;
    if (ov->output_layout_valid && ov->output_layout_w > 0 &&
        ov->output_layout_h > 0) {
        double gx, gy;
        t2k_overlay_to_sway_point(ov, x, y, &gx, &gy);
        /* Only the virtual pointer uses the bounding box as its origin. */
        gx -= ov->output_layout_x;
        gy -= ov->output_layout_y;
        double ew = (double)ov->output_layout_w;
        double eh = (double)ov->output_layout_h;
        if (gx < 0.0) gx = 0.0;
        if (gy < 0.0) gy = 0.0;
        if (gx > ew) gx = ew;
        if (gy > eh) gy = eh;
        num_x = (uint32_t)llround(gx * q);
        num_y = (uint32_t)llround(gy * q);
        ext_x = (uint32_t)llround(ew * q);
        ext_y = (uint32_t)llround(eh * q);
    } else {
        num_x = (uint32_t)llround(x * q);
        num_y = (uint32_t)llround(y * q);
        ext_x = (uint32_t)(ov->width * q);
        ext_y = (uint32_t)(ov->height * q);
    }
    uint32_t t = (uint32_t)t2k_mono_ms();
    zwlr_virtual_pointer_v1_motion_absolute((struct zwlr_virtual_pointer_v1 *)ov->vpointer,
                                            t, num_x, num_y, ext_x, ext_y);
    zwlr_virtual_pointer_v1_frame((struct zwlr_virtual_pointer_v1 *)ov->vpointer);
    wl_display_flush((struct wl_display *)ov->display);
    double sx = (ov->width > 0 && ov->surface_w > 0)
        ? (double)ov->surface_w / (double)ov->width : 1.0;
    double sy = (ov->height > 0 && ov->surface_h > 0)
        ? (double)ov->surface_h / (double)ov->height : 1.0;
    if (ov->vptr_expected_valid) {
        double old_x = ov->vptr_expected_x;
        double old_y = ov->vptr_expected_y;
        note_vptr_sent_delta(ov, x - old_x, y - old_y, sx, sy);
    }
    note_vptr_target(ov, x, y);
    update_soft_cursor(ov, x, y);
}

/* Touch-down absolute placement for touchscreen mode. XWayland games keep an
 * X11 pointer grab/SetCapture active and ignore absolute virtual-pointer
 * warps; relative motion still moves the grabbed pointer. When XWayland has
 * input focus and the real X cursor is visible, pre-position with a relative
 * delta from the actual X pointer, then fall back to the absolute request. */
void t2k_overlay_vpointer_touch_down_absolute(struct t2k_overlay *ov,
                                              double x, double y)
{
    if (!ov || !ov->vpointer) return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > ov->width) x = ov->width;
    if (y > ov->height) y = ov->height;
    if (ov->compositor_cursor && !ov->nested_input) {
        /* Native Sway: Sway's virtual-pointer absolute request synthesizes a
         * relative-pointer delta equal to the whole warp distance.  Pointer
         * locked games turn that into a violent camera snap and relative
         * stream tests see a spike.  Use Sway's seat cursor command instead:
         * it warps and rebases pointer focus without emitting a relative
         * delta to the application. */
        double sx = (ov->width > 0 && ov->surface_w > 0)
            ? (double)ov->surface_w / (double)ov->width : 1.0;
        double sy = (ov->height > 0 && ov->surface_h > 0)
            ? (double)ov->surface_h / (double)ov->height : 1.0;
        if (t2k_sway_seat_cursor_set("seat0", x * sx, y * sy)) {
            note_vptr_target(ov, x, y);
            return;
        }
    }
    if (ov->nested_input && !ov->x_cursor_hidden &&
        xwayland_has_input_focus()) {
        double curx = 0.0, cury = 0.0;
        if (xwayland_query_pointer_pos(&curx, &cury)) {
            double dx = x - curx;
            double dy = y - cury;
            if (fabs(dx) >= 0.5 || fabs(dy) >= 0.5) {
                t2k_overlay_vpointer_motion_relative(ov, dx, dy);
                note_vptr_target(ov, x, y);
                update_soft_cursor(ov, x, y);
                return;
            }
        }
    }
    t2k_overlay_vpointer_motion_absolute(ov, x, y);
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
    note_vptr_sent_delta(ov, dx, dy, sx, sy);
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
    T2K_INFO("vpointer button code=0x%x %s down=%d", button,
             pressed ? "down" : "up", ov->n_vptr_down_buttons);
    if (pressed) {
        bool known = false;
        for (int i = 0; i < ov->n_vptr_down_buttons; i++)
            if (ov->vptr_down_buttons[i] == button) known = true;
        if (!known && ov->n_vptr_down_buttons <
                      (int)(sizeof(ov->vptr_down_buttons) / sizeof(ov->vptr_down_buttons[0])))
            ov->vptr_down_buttons[ov->n_vptr_down_buttons++] = button;
    } else {
        for (int i = 0; i < ov->n_vptr_down_buttons; i++) {
            if (ov->vptr_down_buttons[i] == button) {
                ov->vptr_down_buttons[i] =
                    ov->vptr_down_buttons[--ov->n_vptr_down_buttons];
                break;
            }
        }
    }
    uint32_t t = (uint32_t)t2k_mono_ms();
    zwlr_virtual_pointer_v1_button((struct zwlr_virtual_pointer_v1 *)ov->vpointer,
                                   t, button, pressed ? 1 : 0);
    zwlr_virtual_pointer_v1_frame((struct zwlr_virtual_pointer_v1 *)ov->vpointer);
    wl_display_flush((struct wl_display *)ov->display);
    ov->last_vptr_button_ms = t2k_mono_ms();
    vptr_echo_record(ov, button, pressed);
}

/* EV_REL wheel units are detents. Passing them through the smooth axis
 * path makes XWayland accumulate fractional steps across separate taps. */
void t2k_overlay_vpointer_wheel(struct t2k_overlay *ov, uint32_t axis, int steps)
{
    if (!ov || !ov->vpointer || !steps) return;
    struct zwlr_virtual_pointer_v1 *vp = ov->vpointer;
    uint64_t now = t2k_mono_ms();
    zwlr_virtual_pointer_v1_axis_source(vp, WL_POINTER_AXIS_SOURCE_WHEEL);
    zwlr_virtual_pointer_v1_axis_discrete(vp, (uint32_t)now, axis,
                                          wl_fixed_from_double(10.0 * steps), steps);
    zwlr_virtual_pointer_v1_frame(vp);
    wl_display_flush(ov->display);
    ov->last_vptr_axis_ms = now;
}

void t2k_overlay_vpointer_axis(struct t2k_overlay *ov, uint32_t axis, double value)
{
    if (!ov || !ov->vpointer) return;
    uint32_t t = (uint32_t)t2k_mono_ms();
    zwlr_virtual_pointer_v1_axis((struct zwlr_virtual_pointer_v1 *)ov->vpointer,
                                 t, axis, wl_fixed_from_double(value));
    zwlr_virtual_pointer_v1_frame((struct zwlr_virtual_pointer_v1 *)ov->vpointer);
    wl_display_flush((struct wl_display *)ov->display);
    ov->last_vptr_axis_ms = t2k_mono_ms();
}

bool t2k_overlay_has_pending(const struct t2k_overlay *ov)
{
    return ov->pending_redraw && ov->configured && !ov->closed && !ov->failed;
}
