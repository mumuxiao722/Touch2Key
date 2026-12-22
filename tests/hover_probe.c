/* Minimal Wayland hover diagnostic window.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Opens a fullscreen xdg_toplevel with one large central "button", changes
 * its colour while the pointer hovers it, and logs pointer enter/leave/motion
 * and hover transitions with monotonic timestamps.  Used to reproduce and
 * verify repeated hover/unhover events under the touch2key overlay.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"

struct probe {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct zwp_relative_pointer_manager_v1 *relative_manager;
    struct zwp_relative_pointer_v1 *relative_pointer;
    struct zwp_pointer_constraints_v1 *constraints;
    struct zwp_locked_pointer_v1 *locked_pointer;
    bool use_lock;
    bool locked;
    uint64_t n_rel;
    double rel_dx, rel_dy;
    struct xdg_wm_base *wm_base;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    int width, height;
    int ready_w, ready_h;
    bool configured;
    bool fullscreen;
    bool inside;
    bool hover;
    bool pressed;
    bool log_motion;
    double px, py;
    uint32_t n_enter, n_leave, n_motion, n_hover_on, n_hover_off;
    struct wl_buffer *busy_buffer;
    void *busy_data;
    size_t busy_size;
    bool pending_draw;
    bool draw_logged;
    bool closing;
    /* Optional camera -> GUI automation mode (--camera-auto). */
    bool camera_auto;
    bool camera_mode;
    int camera_cycles;
    int camera_done;
    double auto_gui_ms;
    double auto_camera_ms;
    double camera_gui_start_ms;
    double camera_enter_ms;
    uint32_t pointer_serial;
    struct wl_surface *blank_cursor_surface;
    struct wl_buffer *blank_cursor_buffer;
    void *blank_cursor_data;
    size_t blank_cursor_size;
};

static double mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void log_event(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stdout, "EVENT t=%.3f ", mono_ms());
    vfprintf(stdout, fmt, ap);
    fputc('\n', stdout);
    fflush(stdout);
    va_end(ap);
}

static void probe_log(const char *fmt, ...);

static bool in_button(const struct probe *p, double x, double y)
{
    if (!p->width || !p->height) return false;
    double bw = (double)p->width * 0.60;
    double bh = (double)p->height * 0.30;
    double bx = ((double)p->width - bw) * 0.5;
    double by = ((double)p->height - bh) * 0.5;
    return x >= bx && x <= bx + bw && y >= by && y <= by + bh;
}

static void update_hover(struct probe *p)
{
    bool h = p->inside && in_button(p, p->px, p->py);
    if (h == p->hover) return;
    p->hover = h;
    if (h) p->n_hover_on++;
    else p->n_hover_off++;
    log_event("HOVER %d enters=%u leaves=%u motions=%u on=%u off=%u",
              h ? 1 : 0, p->n_enter, p->n_leave, p->n_motion,
              p->n_hover_on, p->n_hover_off);
}

static void buffer_release(void *data, struct wl_buffer *buffer)
{
    struct probe *p = data;
    wl_buffer_destroy(buffer);
    if (p->busy_buffer == buffer) {
        p->busy_buffer = NULL;
        if (p->busy_data) munmap(p->busy_data, p->busy_size);
        p->busy_data = NULL;
        p->busy_size = 0;
    }
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static uint32_t argb(uint8_t r, uint8_t g, uint8_t b)
{
    return 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

static void draw(struct probe *p)
{
    if (!p->configured || !p->surface || p->width <= 0 || p->height <= 0) return;
    if (p->busy_buffer) {
        p->pending_draw = true;
        return;
    }
    int w = p->width, h = p->height;
    int stride = w * 4;
    size_t size = (size_t)stride * (size_t)h;
    int fd = memfd_create("hover-probe", MFD_CLOEXEC);
    if (fd < 0) return;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return;
    }
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(p->shm, fd, (int32_t)size);
    close(fd);
    if (!pool) {
        munmap(data, size);
        return;
    }
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
                                                       WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!buf) {
        munmap(data, size);
        return;
    }
    uint32_t *px = data;
    uint32_t bg = p->camera_auto ? argb(24, 160, 120) : argb(24, 30, 48);
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) px[i] = bg;
    int bw = 0, bh = 0, bx = 0, by = 0;
    if (!p->camera_auto) {
        bw = (int)lround((double)w * 0.60);
        bh = (int)lround((double)h * 0.30);
        bx = (w - bw) / 2;
        by = (h - bh) / 2;
        uint32_t fill = p->hover ? argb(40, 200, 90) : argb(95, 105, 125);
        if (p->pressed) fill = argb(40, 140, 230);
        for (int y = by; y < by + bh && y < h; y++) {
            if (y < 0) continue;
            for (int x = bx; x < bx + bw && x < w; x++) {
                if (x < 0) continue;
                bool border = x < bx + 6 || x >= bx + bw - 6 ||
                              y < by + 6 || y >= by + bh - 6;
                px[(size_t)y * (size_t)w + (size_t)x] =
                    border ? argb(235, 235, 235) : fill;
            }
        }
        if (p->inside) {
            int cx = (int)lround(p->px), cy = (int)lround(p->py);
            uint32_t mark = argb(255, 180, 30);
            for (int d = -12; d <= 12; d++) {
                int x = cx + d, y = cy;
                if (x >= 0 && x < w && y >= 0 && y < h)
                    px[(size_t)y * (size_t)w + (size_t)x] = mark;
                x = cx;
                y = cy + d;
                if (x >= 0 && x < w && y >= 0 && y < h)
                    px[(size_t)y * (size_t)w + (size_t)x] = mark;
            }
        }
    }

    wl_buffer_add_listener(buf, &buffer_listener, p);
    p->busy_buffer = buf;
    p->busy_data = data;
    p->busy_size = size;
    wl_surface_attach(p->surface, buf, 0, 0);
    wl_surface_damage(p->surface, 0, 0, w, h);
    wl_surface_commit(p->surface);
    wl_display_flush(p->display);
    if (!p->draw_logged || w != p->ready_w || h != p->ready_h) {
        p->draw_logged = true;
        p->ready_w = w;
        p->ready_h = h;
        if (p->camera_auto) {
            p->camera_gui_start_ms = mono_ms();
            fprintf(stdout,
                    "READY W=%d H=%d cx=0 cy=0 cw=%d ch=%d bg=24,160,120\n",
                    w, h, w, h);
            fflush(stdout);
            probe_log("PROBE_MODE mode=gui x=%.1f y=%.1f shown=1",
                      p->px, p->py);
        } else {
            fprintf(stdout, "READY %dx%d button=%d,%d %dx%d hover=%d\n",
                    w, h, bx, by, bw, bh, p->hover ? 1 : 0);
            fflush(stdout);
        }
    }
}

static void probe_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static void ensure_blank_cursor(struct probe *p)
{
    if (p->blank_cursor_surface) return;
    int fd = memfd_create("probe-blank-cursor", MFD_CLOEXEC);
    if (fd < 0) return;
    if (ftruncate(fd, 4) < 0) {
        close(fd);
        return;
    }
    void *data = mmap(NULL, 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return;
    }
    memset(data, 0, 4);
    struct wl_shm_pool *pool = wl_shm_create_pool(p->shm, fd, 4);
    close(fd);
    if (!pool) {
        munmap(data, 4);
        return;
    }
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!buf) {
        munmap(data, 4);
        return;
    }
    p->blank_cursor_buffer = buf;
    p->blank_cursor_data = data;
    p->blank_cursor_size = 4;
    p->blank_cursor_surface = wl_compositor_create_surface(p->compositor);
    if (!p->blank_cursor_surface) return;
    wl_surface_attach(p->blank_cursor_surface, buf, 0, 0);
    wl_surface_damage(p->blank_cursor_surface, 0, 0, 1, 1);
    wl_surface_commit(p->blank_cursor_surface);
}

static void set_wayland_cursor_hidden(struct probe *p)
{
    if (!p->pointer) return;
    ensure_blank_cursor(p);
    if (!p->blank_cursor_surface) return;
    wl_pointer_set_cursor(p->pointer, p->pointer_serial,
                          p->blank_cursor_surface, 0, 0);
    wl_display_flush(p->display);
}

static void set_wayland_cursor_default(struct probe *p)
{
    if (!p->pointer) return;
    /* Passing NULL unsets the client cursor surface so the compositor falls
     * back to its normal cursor. */
    wl_pointer_set_cursor(p->pointer, p->pointer_serial, NULL, 0, 0);
    wl_display_flush(p->display);
}

static void enter_camera(struct probe *p);
static void exit_camera(struct probe *p);

static void pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy)
{
    (void)pointer;
    struct probe *p = data;
    if (surface != p->surface) return;
    p->pointer_serial = serial;
    if (p->camera_auto) {
        p->inside = true;
        p->px = wl_fixed_to_double(sx);
        p->py = wl_fixed_to_double(sy);
        if (p->camera_mode) set_wayland_cursor_hidden(p);
        return;
    }
    p->inside = true;
    p->px = wl_fixed_to_double(sx);
    p->py = wl_fixed_to_double(sy);
    p->n_enter++;
    log_event("ENTER x=%.1f y=%.1f enters=%u leaves=%u motions=%u",
              p->px, p->py, p->n_enter, p->n_leave, p->n_motion);
    update_hover(p);
    draw(p);
}

static void pointer_leave(void *data, struct wl_pointer *pointer,
                          uint32_t serial, struct wl_surface *surface)
{
    (void)pointer;
    (void)serial;
    struct probe *p = data;
    if (surface != p->surface) return;
    p->inside = false;
    if (p->camera_auto) return;
    p->n_leave++;
    log_event("LEAVE enters=%u leaves=%u motions=%u hover=%d",
              p->n_enter, p->n_leave, p->n_motion, p->hover ? 1 : 0);
    update_hover(p);
    draw(p);
}

static void pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time,
                           wl_fixed_t sx, wl_fixed_t sy)
{
    (void)pointer;
    (void)time;
    struct probe *p = data;
    p->px = wl_fixed_to_double(sx);
    p->py = wl_fixed_to_double(sy);
    if (p->camera_auto) {
        if (p->camera_mode) return;
        probe_log("PROBE_MOTION x=%.1f y=%.1f mode=gui", p->px, p->py);
        return;
    }
    p->n_motion++;
    bool h = p->inside && in_button(p, p->px, p->py);
    if (p->log_motion || h != p->hover || (p->n_motion <= 20))
        log_event("MOTION x=%.1f y=%.1f hover=%d enters=%u leaves=%u motions=%u",
                  p->px, p->py, h ? 1 : 0, p->n_enter, p->n_leave, p->n_motion);
    update_hover(p);
    draw(p);
}

static void pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial,
                           uint32_t time, uint32_t button, uint32_t state)
{
    (void)pointer;
    (void)time;
    struct probe *p = data;
    bool down = state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (p->camera_auto) {
        p->pointer_serial = serial;
        probe_log("PROBE_BUTTON b=0x%x state=%s x=%.1f y=%.1f",
                  button, down ? "down" : "up", p->px, p->py);
        return;
    }
    (void)serial;
    p->pressed = down;
    log_event("BUTTON b=0x%x state=%s x=%.1f y=%.1f hover=%d",
              button, down ? "down" : "up", p->px, p->py, p->hover ? 1 : 0);
    draw(p);
}

static void pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time,
                         uint32_t axis, wl_fixed_t value)
{
    struct probe *p = data;
    (void)pointer;
    (void)time;
    if (p->camera_auto)
        probe_log("PROBE_AXIS axis=%u value=%.3f", axis, wl_fixed_to_double(value));
    else
        log_event("AXIS axis=%u value=%.3f", axis, wl_fixed_to_double(value));
}

static void pointer_frame(void *data, struct wl_pointer *pointer)
{
    (void)data;
    (void)pointer;
}

static void pointer_axis_source(void *data, struct wl_pointer *pointer, uint32_t source)
{
    (void)data;
    (void)pointer;
    (void)source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *pointer,
                              uint32_t time, uint32_t axis)
{
    (void)data;
    (void)pointer;
    (void)time;
    (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *pointer,
                                  uint32_t axis, int32_t discrete)
{
    (void)data;
    (void)pointer;
    (void)axis;
    (void)discrete;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
};

static void relative_motion(void *data, struct zwp_relative_pointer_v1 *rel,
                            uint32_t utime_hi, uint32_t utime_lo,
                            wl_fixed_t dx, wl_fixed_t dy,
                            wl_fixed_t dx_unaccel, wl_fixed_t dy_unaccel)
{
    (void)rel;
    (void)utime_hi;
    (void)utime_lo;
    (void)dx_unaccel;
    (void)dy_unaccel;
    struct probe *p = data;
    double ldx = wl_fixed_to_double(dx);
    double ldy = wl_fixed_to_double(dy);
    p->n_rel++;
    p->rel_dx += ldx;
    p->rel_dy += ldy;
    if (p->camera_auto) {
        p->px += ldx;
        p->py += ldy;
        if (p->camera_mode) {
            probe_log("PROBE_CAMERA dx=%.3f dy=%.3f x=%.1f y=%.1f",
                      ldx, ldy, p->px, p->py);
        }
        return;
    }
    log_event("REL dx=%.3f dy=%.3f nrel=%llu sumdx=%.3f sumdy=%.3f",
              ldx, ldy, (unsigned long long)p->n_rel, p->rel_dx, p->rel_dy);
}

static const struct zwp_relative_pointer_v1_listener relative_listener = {
    .relative_motion = relative_motion,
};

static void setup_relative_pointer(struct probe *p)
{
    if (!p->relative_manager || !p->pointer || p->relative_pointer) return;
    p->relative_pointer =
        zwp_relative_pointer_manager_v1_get_relative_pointer(p->relative_manager,
                                                              p->pointer);
    if (p->relative_pointer)
        zwp_relative_pointer_v1_add_listener(p->relative_pointer,
                                             &relative_listener, p);
}

static void locked_pointer_locked(void *data, struct zwp_locked_pointer_v1 *lp)
{
    (void)lp;
    struct probe *p = data;
    p->locked = true;
    if (!p->camera_auto) log_event("LOCKED");
}

static void locked_pointer_unlocked(void *data, struct zwp_locked_pointer_v1 *lp)
{
    (void)lp;
    struct probe *p = data;
    p->locked = false;
    if (!p->camera_auto) log_event("UNLOCKED");
}

static const struct zwp_locked_pointer_v1_listener locked_listener = {
    .locked = locked_pointer_locked,
    .unlocked = locked_pointer_unlocked,
};

static void enter_camera(struct probe *p)
{
    if (p->camera_mode) return;
    p->camera_mode = true;
    p->camera_enter_ms = mono_ms();
    set_wayland_cursor_hidden(p);
    if (p->constraints && p->pointer &&
        p->surface && !p->locked_pointer) {
        p->locked_pointer = zwp_pointer_constraints_v1_lock_pointer(
            p->constraints, p->surface, p->pointer, NULL,
            ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
        if (p->locked_pointer)
            zwp_locked_pointer_v1_add_listener(p->locked_pointer,
                                               &locked_listener, p);
    }
    probe_log("PROBE_MODE mode=camera x=%.1f y=%.1f shown=0", p->px, p->py);
}

static void exit_camera(struct probe *p)
{
    if (!p->camera_mode) return;
    p->camera_mode = false;
    if (p->locked_pointer) {
        zwp_locked_pointer_v1_set_cursor_position_hint(
            p->locked_pointer,
            wl_fixed_from_double(p->px), wl_fixed_from_double(p->py));
        wl_surface_commit(p->surface);
        zwp_locked_pointer_v1_destroy(p->locked_pointer);
        p->locked_pointer = NULL;
        p->locked = false;
    }
    set_wayland_cursor_default(p);
    draw(p);
    if (p->display) wl_display_roundtrip(p->display);
    p->camera_done++;
    if (p->camera_cycles > 1 && p->camera_done < p->camera_cycles)
        p->camera_gui_start_ms = mono_ms();
    else
        p->camera_gui_start_ms = 0.0;
    probe_log("PROBE_MODE mode=gui x=%.1f y=%.1f shown=1", p->px, p->py);
}

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    struct probe *p = data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !p->pointer) {
        p->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(p->pointer, &pointer_listener, p);
        setup_relative_pointer(p);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && p->pointer) {
        wl_pointer_destroy(p->pointer);
        p->pointer = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data;
    (void)seat;
    (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

static void wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void xdg_surface_configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
    struct probe *p = data;
    xdg_surface_ack_configure(surface, serial);
    p->configured = true;
    draw(p);
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel,
                               int32_t width, int32_t height, struct wl_array *states)
{
    (void)toplevel;
    (void)states;
    struct probe *p = data;
    if (width > 0 && height > 0) {
        p->width = width;
        p->height = height;
    } else if (!p->width || !p->height) {
        p->width = 800;
        p->height = 600;
    }
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
    (void)toplevel;
    struct probe *p = data;
    log_event("CLOSE enters=%u leaves=%u motions=%u on=%u off=%u",
              p->n_enter, p->n_leave, p->n_motion, p->n_hover_on, p->n_hover_off);
    p->closing = true;
}

static void toplevel_configure_bounds(void *data, struct xdg_toplevel *toplevel,
                                      int32_t width, int32_t height)
{
    (void)data;
    (void)toplevel;
    (void)width;
    (void)height;
}

static void toplevel_wm_capabilities(void *data, struct xdg_toplevel *toplevel,
                                     struct wl_array *caps)
{
    (void)data;
    (void)toplevel;
    (void)caps;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities = toplevel_wm_capabilities,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version)
{
    struct probe *p = data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        p->compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
                                        version < 4 ? version : 4);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        p->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        p->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface,
                                      version < 1 ? version : 1);
        xdg_wm_base_add_listener(p->wm_base, &wm_base_listener, p);
    } else if (strcmp(interface, wl_seat_interface.name) == 0 && !p->seat) {
        p->seat = wl_registry_bind(registry, name, &wl_seat_interface,
                                   version < 4 ? version : 4);
        wl_seat_add_listener(p->seat, &seat_listener, p);
    } else if (strcmp(interface, zwp_relative_pointer_manager_v1_interface.name) == 0 &&
               !p->relative_manager) {
        p->relative_manager =
            wl_registry_bind(registry, name, &zwp_relative_pointer_manager_v1_interface, 1);
        setup_relative_pointer(p);
    } else if (strcmp(interface, zwp_pointer_constraints_v1_interface.name) == 0 &&
               !p->constraints) {
        p->constraints =
            wl_registry_bind(registry, name, &zwp_pointer_constraints_v1_interface, 1);
    }
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

int main(int argc, char **argv)
{
    struct probe p;
    memset(&p, 0, sizeof(p));
    p.log_motion = false;
    p.fullscreen = true;
    p.auto_gui_ms = 1000.0;
    p.auto_camera_ms = 3000.0;
    p.camera_cycles = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--motion") == 0) p.log_motion = true;
        else if (strcmp(argv[i], "--no-fullscreen") == 0) p.fullscreen = false;
        else if (strcmp(argv[i], "--lock") == 0) p.use_lock = true;
        else if (strcmp(argv[i], "--camera-auto") == 0) p.camera_auto = true;
        else if (strcmp(argv[i], "--auto-gui-ms") == 0 && i + 1 < argc)
            p.auto_gui_ms = atof(argv[++i]);
        else if (strcmp(argv[i], "--auto-camera-ms") == 0 && i + 1 < argc)
            p.auto_camera_ms = atof(argv[++i]);
        else if (strcmp(argv[i], "--camera-cycles") == 0 && i + 1 < argc)
            p.camera_cycles = atoi(argv[++i]);
        else if (strcmp(argv[i], "--help") == 0) {
            printf("usage: %s [--motion] [--no-fullscreen] [--lock] [--camera-auto]\n", argv[0]);
            return 0;
        }
    }

    p.display = wl_display_connect(NULL);
    if (!p.display) {
        fprintf(stderr, "hover_probe: cannot connect to Wayland display: %s\n",
                strerror(errno));
        return 1;
    }
    struct wl_registry *registry = wl_display_get_registry(p.display);
    wl_registry_add_listener(registry, &registry_listener, &p);
    wl_display_roundtrip(p.display);
    wl_display_roundtrip(p.display);
    if (!p.compositor || !p.shm || !p.wm_base || !p.seat) {
        fprintf(stderr, "hover_probe: missing required Wayland globals\n");
        return 1;
    }
    p.surface = wl_compositor_create_surface(p.compositor);
    p.xdg_surface = xdg_wm_base_get_xdg_surface(p.wm_base, p.surface);
    xdg_surface_add_listener(p.xdg_surface, &xdg_surface_listener, &p);
    p.toplevel = xdg_surface_get_toplevel(p.xdg_surface);
    xdg_toplevel_add_listener(p.toplevel, &toplevel_listener, &p);
    xdg_toplevel_set_title(p.toplevel, "hover_probe");
    xdg_toplevel_set_app_id(p.toplevel, "touch2key-hover-probe");
    if (p.fullscreen) xdg_toplevel_set_fullscreen(p.toplevel, NULL);
    if (p.use_lock && p.constraints && p.pointer) {
        p.locked_pointer = zwp_pointer_constraints_v1_lock_pointer(
            p.constraints, p.surface, p.pointer, NULL,
            ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
        if (p.locked_pointer)
            zwp_locked_pointer_v1_add_listener(p.locked_pointer, &locked_listener, &p);
    }
    wl_surface_commit(p.surface);
    wl_display_flush(p.display);

    while (!p.closing) {
        if (p.camera_auto) {
            if (!p.camera_mode && p.draw_logged && p.camera_gui_start_ms > 0.0 &&
                mono_ms() - p.camera_gui_start_ms >= p.auto_gui_ms) {
                enter_camera(&p);
            } else if (p.camera_mode &&
                       mono_ms() - p.camera_enter_ms >= p.auto_camera_ms) {
                exit_camera(&p);
            }
            if (wl_display_prepare_read(p.display) == 0) {
                wl_display_flush(p.display);
                struct pollfd pfd;
                pfd.fd = wl_display_get_fd(p.display);
                pfd.events = POLLIN;
                pfd.revents = 0;
                int pr = poll(&pfd, 1, 25);
                if (pr > 0 && (pfd.revents & POLLIN)) {
                    if (wl_display_read_events(p.display) < 0) break;
                } else {
                    wl_display_cancel_read(p.display);
                }
            }
            if (wl_display_dispatch_pending(p.display) < 0) break;
        } else {
            if (wl_display_dispatch(p.display) < 0) break;
        }
        if (p.camera_auto && p.camera_mode &&
            mono_ms() - p.camera_enter_ms >= p.auto_camera_ms) {
            exit_camera(&p);
        }
        if (p.pending_draw && !p.closing) {
            p.pending_draw = false;
            draw(&p);
        }
    }
    return 0;
}
