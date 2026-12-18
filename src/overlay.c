/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "overlay.h"
#include "render.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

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

static void render_now(struct t2k_overlay *ov);

static void ls_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                         uint32_t serial, uint32_t width, uint32_t height)
{
    struct t2k_overlay *ov = data;
    if (width == 0 || height == 0) {
        if (ov->width <= 0 || ov->height <= 0) {
            width = width ? width : 1280;
            height = height ? height : 720;
        } else {
            width = (uint32_t)ov->width;
            height = (uint32_t)ov->height;
        }
    }
    bool resized = ((int)width != ov->width || (int)height != ov->height);
    if (resized) {
        destroy_buffers(ov);
        ov->width = (int)width;
        ov->height = (int)height;
        t2k_state_set_screen(ov->state, ov->cfg, ov->width, ov->height);
    }
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    bool first = !ov->configured;
    ov->configured = true;
    render_now(ov);
    if (first) {
        T2K_INFO("overlay READY %dx%d", ov->width, ov->height);
        printf("OVERLAY_READY %dx%d\n", ov->width, ov->height);
        fflush(stdout);
    } else {
        T2K_INFO("overlay resized %dx%d", ov->width, ov->height);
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

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version)
{
    struct t2k_overlay *ov = data;
    if (strcmp(iface, "wl_compositor") == 0 && !ov->compositor) {
        ov->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, "wl_shm") == 0 && !ov->shm) {
        ov->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, "zwlr_layer_shell_v1") == 0 && !ov->layer_shell) {
        ov->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, version < 4 ? version : 4);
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
    ov->pending_redraw = false;
    wl_surface_attach((struct wl_surface *)ov->surface, b->buffer, 0, 0);
    wl_surface_damage_buffer((struct wl_surface *)ov->surface, 0, 0, ov->width, ov->height);
    wl_surface_commit((struct wl_surface *)ov->surface);
    wl_display_flush((struct wl_display *)ov->display);
}

int t2k_overlay_start(struct t2k_overlay *ov, const struct t2k_config *cfg,
                      struct t2k_state *state)
{
    memset(ov, 0, sizeof(*ov));
    ov->cfg = cfg;
    ov->state = state;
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
    struct wl_surface *surface = wl_compositor_create_surface((struct wl_compositor *)ov->compositor);
    ov->surface = surface;
    struct zwlr_layer_surface_v1 *ls = zwlr_layer_shell_v1_get_layer_surface(
        (struct zwlr_layer_shell_v1 *)ov->layer_shell, surface, NULL,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "touch2key-overlay");
    ov->layer_surface = ls;
    zwlr_layer_surface_v1_add_listener(ls, &ls_listener, ov);
    zwlr_layer_surface_v1_set_size(ls, 0, 0);
    zwlr_layer_surface_v1_set_anchor(ls,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(ls, 0);
    zwlr_layer_surface_v1_set_keyboard_interactivity(ls,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    struct wl_region *empty = wl_compositor_create_region((struct wl_compositor *)ov->compositor);
    wl_region_add(empty, 0, 0, 0, 0);
    wl_surface_set_input_region(surface, empty);
    wl_region_destroy(empty);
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

bool t2k_overlay_has_pending(const struct t2k_overlay *ov)
{
    return ov->pending_redraw && ov->configured && !ov->closed && !ov->failed;
}
