/*
 * touch2key nested Wayland output scale shim (loaded only into inner labwc).
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * wlroots' nested Wayland backend creates an xdg_toplevel whose buffer size
 * equals the inner output mode and assumes the host compositor maps one
 * buffer pixel to one logical surface unit.  When the host compositor uses
 * fractional or integer scaling (e.g. GNOME 200%), that makes a native-mode
 * nested output larger than the host logical output.
 *
 * This shim is loaded with LD_PRELOAD into the labwc process only.  It:
 *   1. attaches a wp_viewport to labwc's outer output surface with
 *      destination = host logical size (works for any scale, including
 *      fractional scaling);
 *   2. converts host wl_touch / wl_pointer surface-local coordinates and
 *      xdg_toplevel configure sizes from host logical units to inner
 *      native-mode units using floating-point ratios (not a hardcoded x2).
 *
 * All protocol calls are forwarded through libwayland's exported API.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-client-protocol.h>
#include "xdg-shell-client-protocol.h"

struct wl_proxy *(*real_marshal_flags)(struct wl_proxy *, uint32_t,
                                       const struct wl_interface *, uint32_t,
                                       uint32_t, ...);
struct wl_proxy *(*real_marshal_array_flags)(struct wl_proxy *, uint32_t,
                                             const struct wl_interface *,
                                             uint32_t, uint32_t,
                                             union wl_argument *);
int (*real_add_listener)(struct wl_proxy *, void (**)(void), void *);

static bool g_inited;
static bool g_active;
static bool g_is_labwc;
static bool g_hide_cursor;
static double g_sx = 1.0, g_sy = 1.0;
static int g_outer_w, g_outer_h;

static struct wl_proxy *g_viewporter;
static struct wl_proxy *g_viewport;
static struct wl_surface *g_output_surface;
static bool g_dest_set;
static bool g_logged_viewport;

/* Minimal local wp_viewport interface metadata for the proxy we create from
 * the host compositor's wp_viewporter.  We only issue set_destination. */
static const struct wl_message t2k_viewport_methods[] = {
    { "destroy", "", (const struct wl_interface *[]){ NULL } },
    { "set_source", "ffff", (const struct wl_interface *[]){ NULL, NULL, NULL, NULL } },
    { "set_destination", "ii", (const struct wl_interface *[]){ NULL, NULL } },
};
static const struct wl_interface t2k_viewport_interface = {
    "wp_viewport", 1, 3, t2k_viewport_methods, 0, NULL,
};

static void init_real(void)
{
    if (g_inited) return;
    real_marshal_flags = dlsym(RTLD_NEXT, "wl_proxy_marshal_flags");
    real_marshal_array_flags = dlsym(RTLD_NEXT, "wl_proxy_marshal_array_flags");
    real_add_listener = dlsym(RTLD_NEXT, "wl_proxy_add_listener");
    if (!real_marshal_flags || !real_marshal_array_flags || !real_add_listener) {
        fprintf(stderr, "[t2k-wlscale] FATAL: cannot resolve libwayland-client symbols\n");
        _exit(127);
    }
    g_inited = true;
}

static bool proc_name_is_labwc(void)
{
    FILE *f = fopen("/proc/self/comm", "r");
    if (!f) return false;
    char buf[64] = "";
    bool ok = false;
    if (fgets(buf, sizeof(buf), f)) {
        buf[strcspn(buf, "\r\n")] = '\0';
        ok = (strcmp(buf, "labwc") == 0);
    }
    fclose(f);
    return ok;
}

__attribute__((constructor))
static void wlscale_init(void)
{
    init_real();
    const char *eow = getenv("T2K_WLSCALE_OUTER_W");
    const char *eoh = getenv("T2K_WLSCALE_OUTER_H");
    const char *eiw = getenv("T2K_WLSCALE_INNER_W");
    const char *eih = getenv("T2K_WLSCALE_INNER_H");
    g_is_labwc = proc_name_is_labwc();
    const char *ehide = getenv("T2K_WLSCALE_HIDE_CURSOR");
    g_hide_cursor = g_is_labwc && ehide && strcmp(ehide, "0") != 0;
    if (g_hide_cursor) {
        fprintf(stderr, "[t2k-wlscale] hiding host cursor surface (overlay draws software cursor)\n");
    }
    if (g_is_labwc && eow && eoh && eiw && eih) {
        int ow = atoi(eow), oh = atoi(eoh);
        int iw = atoi(eiw), ih = atoi(eih);
        if (ow > 0 && oh > 0 && iw > 0 && ih > 0) {
            g_outer_w = ow; g_outer_h = oh;
            g_sx = (double)iw / (double)ow;
            g_sy = (double)ih / (double)oh;
            g_active = true;
            fprintf(stderr,
                    "[t2k-wlscale] active outer=%dx%d inner=%dx%d sx=%.6f sy=%.6f\n",
                    ow, oh, iw, ih, g_sx, g_sy);
        }
    } else if (!g_is_labwc) {
        g_active = false;
    }

    /* The shim is only for the labwc process itself.  Do not let labwc's
     * children (Xwayland, Steam, games) inherit it. */
    if (g_is_labwc) {
        const char *preload = getenv("LD_PRELOAD");
        if (preload) {
            const char *colon = strchr(preload, ':');
            if (colon) {
                const char *rest = colon + 1;
                while (*rest == ':') rest++;
                if (*rest) setenv("LD_PRELOAD", rest, 1);
                else unsetenv("LD_PRELOAD");
            } else {
                unsetenv("LD_PRELOAD");
            }
        }
        unsetenv("T2K_WLSCALE_OUTER_W");
        unsetenv("T2K_WLSCALE_OUTER_H");
        unsetenv("T2K_WLSCALE_INNER_W");
        unsetenv("T2K_WLSCALE_INNER_H");
        unsetenv("T2K_WLSCALE_HIDE_CURSOR");
    }
}

static inline wl_fixed_t scale_fixed(wl_fixed_t v, double s)
{
    if (s == 1.0) return v;
    double r = (double)v * s;
    if (r > 2147483000.0) r = 2147483000.0;
    if (r < -2147483000.0) r = -2147483000.0;
    return (wl_fixed_t)llround(r);
}

static void parse_va_args(const struct wl_message *msg, union wl_argument *args,
                          va_list ap)
{
    int ai = 0;
    for (const char *p = msg->signature; *p && ai < 20; p++) {
        switch (*p) {
        case 'i': args[ai++].i = va_arg(ap, int32_t); break;
        case 'u': args[ai++].u = va_arg(ap, uint32_t); break;
        case 'f': args[ai++].f = va_arg(ap, wl_fixed_t); break;
        case 's': args[ai++].s = va_arg(ap, const char *); break;
        case 'o': args[ai++].o = va_arg(ap, struct wl_object *); break;
        case 'n': args[ai++].o = va_arg(ap, struct wl_object *); break;
        case 'a': args[ai++].a = va_arg(ap, struct wl_array *); break;
        case 'h': args[ai++].h = va_arg(ap, int32_t); break;
        default: break;
        }
    }
}

/* xdg_surface proxy -> underlying wl_surface mapping, used to identify the
 * nested output surface when wlroots creates its xdg_toplevel. */
struct surface_map { struct wl_proxy *xdg_surface; struct wl_surface *surface; };
static struct surface_map g_smap[32];
static int g_smap_len;

static void smap_add(struct wl_proxy *xo, struct wl_surface *s)
{
    if (g_smap_len >= (int)(sizeof(g_smap) / sizeof(g_smap[0]))) return;
    g_smap[g_smap_len].xdg_surface = xo;
    g_smap[g_smap_len].surface = s;
    g_smap_len++;
}

static struct wl_surface *smap_get(struct wl_proxy *xo)
{
    for (int i = 0; i < g_smap_len; i++)
        if (g_smap[i].xdg_surface == xo) return g_smap[i].surface;
    return NULL;
}

static void ensure_viewport(void)
{
    if (!g_active || !g_viewporter || !g_output_surface) return;
    if (!g_viewport) {
        union wl_argument args[2];
        memset(args, 0, sizeof(args));
        args[0].o = NULL;
        args[1].o = (struct wl_object *)(void *)g_output_surface;
        g_viewport = real_marshal_array_flags(g_viewporter, 1,
                                              &t2k_viewport_interface, 1, 0,
                                              args);
        if (!g_viewport) return;
        g_dest_set = false;
        if (!g_logged_viewport) {
            fprintf(stderr, "[t2k-wlscale] attached viewport destination=%dx%d\n",
                    g_outer_w, g_outer_h);
            g_logged_viewport = true;
        }
    }
    if (!g_dest_set) {
        union wl_argument args[2];
        memset(args, 0, sizeof(args));
        args[0].i = g_outer_w;
        args[1].i = g_outer_h;
        real_marshal_array_flags(g_viewport, 2, NULL, 1, 0, args);
        g_dest_set = true;
    }
}

/* The overlay draws the single software cursor inside the nested output.
 * Suppress wlroots' host cursor with wl_pointer.set_cursor(NULL); a
 * transparent cursor surface can flicker the outer compositor's cursor plane
 * on GNOME. */
struct wl_proxy *wl_proxy_marshal_flags(struct wl_proxy *proxy, uint32_t opcode,
                                        const struct wl_interface *interface,
                                        uint32_t version, uint32_t flags, ...)
{
    init_real();
    const struct wl_interface *iface = wl_proxy_get_interface(proxy);
    if (!iface || opcode >= (uint32_t)iface->method_count) {
        /* Should not happen for valid generated calls; fall back safely. */
        return real_marshal_flags(proxy, opcode, interface, version, flags);
    }
    union wl_argument args[20];
    memset(args, 0, sizeof(args));
    va_list ap;
    va_start(ap, flags);
    parse_va_args(&iface->methods[opcode], args, ap);
    va_end(ap);

    bool is_output_commit = (g_active && iface == &wl_surface_interface &&
                             opcode == WL_SURFACE_COMMIT &&
                             (struct wl_surface *)proxy == g_output_surface);
    if (is_output_commit) ensure_viewport();

    /* The overlay draws the single software cursor inside the nested output.
     * Suppress wlroots' host cursor surface (which the outer GNOME would
     * otherwise show at a second, differently sized position, and would hide
     * on touch input).  Setting surface=NULL hides the host cursor. */
    if (g_is_labwc && g_hide_cursor &&
        iface == &wl_pointer_interface && opcode == WL_POINTER_SET_CURSOR) {
        args[1].o = NULL;
        args[2].i = 0;
        args[3].i = 0;
    }

    struct wl_proxy *ret = real_marshal_array_flags(proxy, opcode, interface,
                                                    version, flags, args);
    if (!g_active) return ret;

    if (iface == &wl_registry_interface && opcode == 0 && interface &&
        strcmp(interface->name, "wp_viewporter") == 0 && ret) {
        g_viewporter = ret;
        ensure_viewport();
    } else if (strcmp(iface->name, "xdg_wm_base") == 0 && opcode == 2 && ret) {
        /* xdg_wm_base.get_xdg_surface(xdg_surface new_id, wl_surface) */
        if (args[1].o) smap_add(ret, (struct wl_surface *)(void *)args[1].o);
    } else if (strcmp(iface->name, "xdg_surface") == 0 && opcode == 1 && ret) {
        /* xdg_surface.get_toplevel(xdg_toplevel new_id) */
        struct wl_surface *s = smap_get(proxy);
        if (s) {
            g_output_surface = s;
            ensure_viewport();
        }
    }
    return ret;
}

/* ---- listener wrappers ---- */
struct touch_wrap {
    struct wl_touch_listener orig;
    struct wl_touch_listener wrapped;
    void *orig_data;
};
struct pointer_wrap {
    struct wl_pointer_listener orig;
    struct wl_pointer_listener wrapped;
    void *orig_data;
};
struct toplevel_wrap {
    struct xdg_toplevel_listener orig;
    struct xdg_toplevel_listener wrapped;
    void *orig_data;
};

static void touch_down_w(void *d, struct wl_touch *t, uint32_t serial,
                         uint32_t time, struct wl_surface *surface, int32_t id,
                         wl_fixed_t x, wl_fixed_t y)
{
    struct touch_wrap *w = d;
    if (w->orig.down)
        w->orig.down(w->orig_data, t, serial, time, surface, id,
                     scale_fixed(x, g_sx), scale_fixed(y, g_sy));
}
static void touch_up_w(void *d, struct wl_touch *t, uint32_t serial,
                       uint32_t time, int32_t id)
{
    struct touch_wrap *w = d;
    if (w->orig.up) w->orig.up(w->orig_data, t, serial, time, id);
}
static void touch_motion_w(void *d, struct wl_touch *t, uint32_t time,
                           int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    struct touch_wrap *w = d;
    if (w->orig.motion)
        w->orig.motion(w->orig_data, t, time, id,
                       scale_fixed(x, g_sx), scale_fixed(y, g_sy));
}
static void touch_frame_w(void *d, struct wl_touch *t)
{
    struct touch_wrap *w = d;
    if (w->orig.frame) w->orig.frame(w->orig_data, t);
}
static void touch_cancel_w(void *d, struct wl_touch *t)
{
    struct touch_wrap *w = d;
    if (w->orig.cancel) w->orig.cancel(w->orig_data, t);
}
static void touch_shape_w(void *d, struct wl_touch *t, int32_t id,
                          wl_fixed_t major, wl_fixed_t minor)
{
    struct touch_wrap *w = d;
    if (w->orig.shape)
        w->orig.shape(w->orig_data, t, id, scale_fixed(major, g_sx),
                      scale_fixed(minor, g_sy));
}
static void touch_orientation_w(void *d, struct wl_touch *t, int32_t id,
                                wl_fixed_t orientation)
{
    struct touch_wrap *w = d;
    if (w->orig.orientation)
        w->orig.orientation(w->orig_data, t, id, orientation);
}

static void pointer_enter_w(void *d, struct wl_pointer *p, uint32_t serial,
                            struct wl_surface *surface, wl_fixed_t sx,
                            wl_fixed_t sy)
{
    struct pointer_wrap *w = d;
    if (g_is_labwc && g_hide_cursor) {
        union wl_argument args[4];
        memset(args, 0, sizeof(args));
        args[0].u = serial;
        args[1].o = NULL;
        args[2].i = 0;
        args[3].i = 0;
        real_marshal_array_flags((struct wl_proxy *)p, WL_POINTER_SET_CURSOR,
                                 NULL, wl_proxy_get_version((struct wl_proxy *)p),
                                 0, args);
    }
    if (w->orig.enter)
        w->orig.enter(w->orig_data, p, serial, surface,
                      scale_fixed(sx, g_sx), scale_fixed(sy, g_sy));
}
static void pointer_leave_w(void *d, struct wl_pointer *p, uint32_t serial,
                            struct wl_surface *surface)
{
    struct pointer_wrap *w = d;
    if (w->orig.leave) w->orig.leave(w->orig_data, p, serial, surface);
}
static void pointer_motion_w(void *d, struct wl_pointer *p, uint32_t time,
                             wl_fixed_t sx, wl_fixed_t sy)
{
    struct pointer_wrap *w = d;
    if (w->orig.motion)
        w->orig.motion(w->orig_data, p, time,
                       scale_fixed(sx, g_sx), scale_fixed(sy, g_sy));
}
static void pointer_button_w(void *d, struct wl_pointer *p, uint32_t serial,
                             uint32_t time, uint32_t button, uint32_t state)
{
    struct pointer_wrap *w = d;
    if (w->orig.button)
        w->orig.button(w->orig_data, p, serial, time, button, state);
}
static void pointer_axis_w(void *d, struct wl_pointer *p, uint32_t time,
                           uint32_t axis, wl_fixed_t value)
{
    struct pointer_wrap *w = d;
    if (w->orig.axis) w->orig.axis(w->orig_data, p, time, axis, value);
}
static void pointer_frame_w(void *d, struct wl_pointer *p)
{
    struct pointer_wrap *w = d;
    if (w->orig.frame) w->orig.frame(w->orig_data, p);
}
static void pointer_axis_source_w(void *d, struct wl_pointer *p, uint32_t src)
{
    struct pointer_wrap *w = d;
    if (w->orig.axis_source) w->orig.axis_source(w->orig_data, p, src);
}
static void pointer_axis_stop_w(void *d, struct wl_pointer *p, uint32_t time,
                                uint32_t axis)
{
    struct pointer_wrap *w = d;
    if (w->orig.axis_stop) w->orig.axis_stop(w->orig_data, p, time, axis);
}
static void pointer_axis_discrete_w(void *d, struct wl_pointer *p, uint32_t axis,
                                    int32_t discrete)
{
    struct pointer_wrap *w = d;
    if (w->orig.axis_discrete)
        w->orig.axis_discrete(w->orig_data, p, axis, discrete);
}
static void pointer_axis_value120_w(void *d, struct wl_pointer *p, uint32_t axis,
                                    int32_t value120)
{
    struct pointer_wrap *w = d;
    if (w->orig.axis_value120)
        w->orig.axis_value120(w->orig_data, p, axis, value120);
}
static void pointer_axis_relative_direction_w(void *d, struct wl_pointer *p,
                                              uint32_t axis, uint32_t dir)
{
    struct pointer_wrap *w = d;
    if (w->orig.axis_relative_direction)
        w->orig.axis_relative_direction(w->orig_data, p, axis, dir);
}

static void toplevel_configure_w(void *d, struct xdg_toplevel *tl,
                                 int32_t width, int32_t height,
                                 struct wl_array *states)
{
    struct toplevel_wrap *w = d;
    int32_t nw = width;
    int32_t nh = height;
    if (width > 0 && g_sx != 1.0) nw = (int32_t)llround((double)width * g_sx);
    if (height > 0 && g_sy != 1.0) nh = (int32_t)llround((double)height * g_sy);
    if (w->orig.configure)
        w->orig.configure(w->orig_data, tl, nw, nh, states);
}
static void toplevel_close_w(void *d, struct xdg_toplevel *tl)
{
    struct toplevel_wrap *w = d;
    if (w->orig.close) w->orig.close(w->orig_data, tl);
}
static void toplevel_configure_bounds_w(void *d, struct xdg_toplevel *tl,
                                        int32_t width, int32_t height)
{
    struct toplevel_wrap *w = d;
    int32_t nw = width, nh = height;
    if (width > 0 && g_sx != 1.0) nw = (int32_t)llround((double)width * g_sx);
    if (height > 0 && g_sy != 1.0) nh = (int32_t)llround((double)height * g_sy);
    if (w->orig.configure_bounds)
        w->orig.configure_bounds(w->orig_data, tl, nw, nh);
}
static void toplevel_wm_capabilities_w(void *d, struct xdg_toplevel *tl,
                                       struct wl_array *caps)
{
    struct toplevel_wrap *w = d;
    if (w->orig.wm_capabilities)
        w->orig.wm_capabilities(w->orig_data, tl, caps);
}

int wl_proxy_add_listener(struct wl_proxy *proxy, void (**implementation)(void),
                          void *data)
{
    init_real();
    if ((!g_active && !g_hide_cursor) || !implementation)
        return real_add_listener(proxy, implementation, data);

    const struct wl_interface *iface = wl_proxy_get_interface(proxy);
    if (iface && strcmp(iface->name, "wl_touch") == 0) {
        struct touch_wrap *w = calloc(1, sizeof(*w));
        if (!w) return real_add_listener(proxy, implementation, data);
        memcpy(&w->orig, implementation, sizeof(w->orig));
        w->wrapped = w->orig;
        w->orig_data = data;
        w->wrapped.down = touch_down_w;
        w->wrapped.up = touch_up_w;
        w->wrapped.motion = touch_motion_w;
        w->wrapped.frame = touch_frame_w;
        w->wrapped.cancel = touch_cancel_w;
        w->wrapped.shape = touch_shape_w;
        w->wrapped.orientation = touch_orientation_w;
        int rc = real_add_listener(proxy, (void (**)(void))&w->wrapped, w);
        if (rc != 0) free(w);
        return rc;
    }
    if (iface && strcmp(iface->name, "wl_pointer") == 0) {
        struct pointer_wrap *w = calloc(1, sizeof(*w));
        if (!w) return real_add_listener(proxy, implementation, data);
        memcpy(&w->orig, implementation, sizeof(w->orig));
        w->wrapped = w->orig;
        w->orig_data = data;
        w->wrapped.enter = pointer_enter_w;
        w->wrapped.leave = pointer_leave_w;
        w->wrapped.motion = pointer_motion_w;
        w->wrapped.button = pointer_button_w;
        w->wrapped.axis = pointer_axis_w;
        w->wrapped.frame = pointer_frame_w;
        w->wrapped.axis_source = pointer_axis_source_w;
        w->wrapped.axis_stop = pointer_axis_stop_w;
        w->wrapped.axis_discrete = pointer_axis_discrete_w;
        w->wrapped.axis_value120 = pointer_axis_value120_w;
        w->wrapped.axis_relative_direction = pointer_axis_relative_direction_w;
        int rc = real_add_listener(proxy, (void (**)(void))&w->wrapped, w);
        if (rc != 0) free(w);
        return rc;
    }
    if (iface && strcmp(iface->name, "xdg_toplevel") == 0) {
        struct toplevel_wrap *w = calloc(1, sizeof(*w));
        if (!w) return real_add_listener(proxy, implementation, data);
        memcpy(&w->orig, implementation, sizeof(w->orig));
        w->wrapped = w->orig;
        w->orig_data = data;
        w->wrapped.configure = toplevel_configure_w;
        w->wrapped.close = toplevel_close_w;
        w->wrapped.configure_bounds = toplevel_configure_bounds_w;
        w->wrapped.wm_capabilities = toplevel_wm_capabilities_w;
        int rc = real_add_listener(proxy, (void (**)(void))&w->wrapped, w);
        if (rc != 0) free(w);
        return rc;
    }
    return real_add_listener(proxy, implementation, data);
}
