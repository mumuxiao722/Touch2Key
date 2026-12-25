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
#include <fcntl.h>
#include <math.h>
#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-client-protocol.h>
#include "xdg-shell-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "nested_input.h"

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
static bool g_forward_input;
static double g_sx = 1.0, g_sy = 1.0;
static int g_outer_w, g_outer_h;
static int g_inner_w, g_inner_h;
static struct t2k_nested_cursor_shm *g_cursor_shm;
static char g_touch_socket[512];
static int g_touch_fd = -1;
static bool g_host_ptr_valid;
static double g_host_ptr_x, g_host_ptr_y;
/* wlroots 0.20 already creates its own host relative-pointer object. We wrap
 * that listener (see relative_motion_w) instead of creating a second one:
 * relative deltas are scaled from host logical units to inner pixels, and the
 * same scaled delta advances the shared logical cursor used by the overlay. */
static bool g_host_rel_wrapped;

/* Fullscreen X11/GLFW games (such as Minecraft) auto-iconify themselves when
 * they receive an X11 FocusOut. Opening Touch2Key's in-game Wayland editor
 * normally deactivates the game's XWayland surface, which makes the game
 * disappear and hands focus to the launcher behind it. While the overlay UI
 * owns keyboard focus, suppress only the XWayland deactivation call; the
 * Wayland editor still gets normal keyboard/pointer focus and the game keeps
 * its fullscreen surface and X11 focus state. */
static void init_real(void);
typedef void (*wlr_xwayland_activate_fn)(void *xsurface, bool activated);
static wlr_xwayland_activate_fn g_real_xwayland_activate;
static bool g_xwayland_activate_resolved;
static bool g_focus_loss_suppressed;
/* Fullscreen GLFW/X11 games iconify themselves on FocusOut.  labwc normally
 * hides the view and publishes WM_STATE=Iconic; GLFW then drops fullscreen
 * monitor state and rejects the later restore attempt by re-iconifying.  The
 * compositor view still gets minimized by labwc itself, so keep the X11
 * metadata state Normal and let the next activation restore the same window. */
typedef void (*wlr_xwayland_set_minimized_fn)(void *xsurface, bool minimized);
static wlr_xwayland_set_minimized_fn g_real_xwayland_set_minimized;
static bool g_xwayland_set_minimized_resolved;
static bool g_minimize_suppress_logged;
static void *g_recent_activated_surface;
static uint64_t g_recent_activated_ms;

static uint64_t shim_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* wlroots emits request_minimize from the XWM idle handler.  When a minimized
 * fullscreen GLFW window is activated, labwc can briefly deliver FocusOut
 * before the queued X11 SetInputFocus reaches XWayland (the pointer-follows-
 * focus race).  GLFW then calls XIconifyWindow and asks to minimize itself
 * right after being restored.  Drop such a minimize request that arrives
 * immediately after activation; the view stays restored and focused. */
typedef void (*wl_signal_emit_mutable_fn)(void *signal, void *data);
static wl_signal_emit_mutable_fn g_real_wl_signal_emit_mutable;
static bool g_wl_signal_emit_resolved;

void wl_signal_emit_mutable(void *signal, void *data)
{
    if (!g_wl_signal_emit_resolved) {
        g_wl_signal_emit_resolved = true;
        g_real_wl_signal_emit_mutable = (wl_signal_emit_mutable_fn)
            dlsym(RTLD_NEXT, "wl_signal_emit_mutable");
    }
    if (g_is_labwc && g_recent_activated_surface && data &&
        shim_mono_ms() - g_recent_activated_ms < 500u) {
        struct { void *surface; bool minimize; } *ev = data;
        if (ev->surface == g_recent_activated_surface && ev->minimize) {
            fprintf(stderr,
                    "[touch2key-wlscale] dropping duplicate FocusOut minimize after activate\n");
            return;
        }
    }
    if (g_real_wl_signal_emit_mutable)
        g_real_wl_signal_emit_mutable(signal, data);
}

void wlr_xwayland_surface_set_minimized(void *xsurface, bool minimized)
{
    init_real();
    if (!g_xwayland_set_minimized_resolved) {
        g_xwayland_set_minimized_resolved = true;
        g_real_xwayland_set_minimized = (wlr_xwayland_set_minimized_fn)
            dlsym(RTLD_NEXT, "wlr_xwayland_surface_set_minimized");
    }
    if (minimized && g_is_labwc) {
        if (!g_minimize_suppress_logged) {
            g_minimize_suppress_logged = true;
            fprintf(stderr,
                    "[touch2key-wlscale] keeping XWayland WM_STATE normal while view is minimized\n");
        }
        return;
    }
    if (g_real_xwayland_set_minimized)
        g_real_xwayland_set_minimized(xsurface, minimized);
}

void wlr_xwayland_surface_activate(void *xsurface, bool activated)
{
    init_real();
    if (!g_xwayland_activate_resolved) {
        g_xwayland_activate_resolved = true;
        g_real_xwayland_activate = (wlr_xwayland_activate_fn)
            dlsym(RTLD_NEXT, "wlr_xwayland_surface_activate");
    }
    bool guard = !activated && g_is_labwc && g_cursor_shm &&
        __atomic_load_n(&g_cursor_shm->guard_xwayland_focus,
                        __ATOMIC_ACQUIRE);
    if (guard) {
        if (!g_focus_loss_suppressed) {
            g_focus_loss_suppressed = true;
            fprintf(stderr,
                    "[touch2key-wlscale] preserving XWayland focus while Touch2Key UI is open\n");
        }
        return;
    }
    g_focus_loss_suppressed = false;
    if (g_real_xwayland_activate)
        g_real_xwayland_activate(xsurface, activated);
    if (g_is_labwc) {
        if (activated) {
            g_recent_activated_surface = xsurface;
            g_recent_activated_ms = shim_mono_ms();
        } else if (g_recent_activated_surface == xsurface) {
            g_recent_activated_surface = NULL;
        }
    }
}

static struct wl_proxy *g_viewporter;
static struct wl_proxy *g_viewport;
static struct wl_surface *g_output_surface;
static bool g_dest_set;
static bool g_logged_viewport;
static char g_focus_path[512];
static bool g_outer_tl_active = true;
static bool g_outer_kb_focus = true;
static int g_last_focus_state = -1;
static uint64_t g_focus_seq = 0;
/* Mutter hides the host pointer on a touch edge. A click that brings
 * it back can arrive as enter + release, with no button press. */
static struct wl_surface *g_touch_surface;
static uint32_t g_touch_serial;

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
        fprintf(stderr, "[touch2key-wlscale] FATAL: cannot resolve libwayland-client symbols\n");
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

static void write_outer_focus(void)
{
    bool focused = g_outer_tl_active && g_outer_kb_focus;
    int state = focused ? 1 : 0;
    if (state == g_last_focus_state) return;
    g_last_focus_state = state;
    g_focus_seq++;
    g_touch_surface = NULL;
    if (g_focus_path[0]) {
        char tmp[640];
        snprintf(tmp, sizeof(tmp), "%s.tmp", g_focus_path);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd >= 0) {
            char buf[64];
            int n = snprintf(buf, sizeof(buf), "%d %llu\n", state,
                             (unsigned long long)g_focus_seq);
            ssize_t wr = write(fd, buf, (size_t)n);
            (void)wr;
            close(fd);
            rename(tmp, g_focus_path);
        }
    }
    fprintf(stderr, "[touch2key-wlscale] outer focus=%d (toplevel_active=%d keyboard_focus=%d)\n",
            state, g_outer_tl_active, g_outer_kb_focus);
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
    const char *efocus = getenv("T2K_WLSCALE_FOCUS_FILE");
    if (g_is_labwc && efocus && *efocus)
        snprintf(g_focus_path, sizeof(g_focus_path), "%s", efocus);
    const char *ehide = getenv("T2K_WLSCALE_HIDE_CURSOR");
    g_hide_cursor = g_is_labwc && ehide && strcmp(ehide, "0") != 0;
    if (g_hide_cursor) {
        fprintf(stderr, "[touch2key-wlscale] hiding host cursor surface (overlay draws software cursor)\n");
    }
    if (g_is_labwc && eow && eoh && eiw && eih) {
        int ow = atoi(eow), oh = atoi(eoh);
        int iw = atoi(eiw), ih = atoi(eih);
        if (ow > 0 && oh > 0 && iw > 0 && ih > 0) {
            g_outer_w = ow; g_outer_h = oh;
            g_inner_w = iw; g_inner_h = ih;
            g_sx = (double)iw / (double)ow;
            g_sy = (double)ih / (double)oh;
            /* Only attach the viewport when the inner mode differs from the
             * host logical size; same-size sessions still use the scale
             * ratios (1.0) for pointer/touch forwarding. */
            g_active = (iw != ow || ih != oh);
            if (g_active) {
                fprintf(stderr,
                        "[touch2key-wlscale] active outer=%dx%d inner=%dx%d sx=%.6f sy=%.6f\n",
                        ow, oh, iw, ih, g_sx, g_sy);
            }
        }
    }
    if (g_is_labwc) {
        const char *shm_path = getenv("T2K_WLSCALE_CURSOR_SHM");
        const char *touch_path = getenv("T2K_WLSCALE_TOUCH_SOCKET");
        if (shm_path && *shm_path) {
            int fd = open(shm_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
            if (fd >= 0) {
                size_t sz = sizeof(struct t2k_nested_cursor_shm);
                if (ftruncate(fd, (off_t)sz) == 0) {
                    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE,
                                   MAP_SHARED, fd, 0);
                    if (p != MAP_FAILED)
                        g_cursor_shm = p;
                }
                close(fd);
            }
        }
        if (touch_path && *touch_path)
            snprintf(g_touch_socket, sizeof(g_touch_socket), "%s", touch_path);
        g_forward_input = (g_cursor_shm != NULL) || (g_touch_socket[0] != '\0');
        if (g_forward_input) {
            fprintf(stderr,
                    "[touch2key-wlscale] forwarding host input to touch2key (cursor_shm=%d touch_socket=%d)\n",
                    g_cursor_shm != NULL, g_touch_socket[0] != '\0');
        }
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
        unsetenv("T2K_WLSCALE_FOCUS_FILE");
        unsetenv("T2K_WLSCALE_CURSOR_SHM");
        unsetenv("T2K_WLSCALE_TOUCH_SOCKET");
    }
    if (g_is_labwc && g_active && g_focus_path[0]) {
        g_last_focus_state = -1;
        write_outer_focus();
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
            fprintf(stderr, "[touch2key-wlscale] attached viewport destination=%dx%d\n",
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

/* Optional host-cursor suppression for legacy software-cursor sessions.
 * Current sessions use compositor-managed cursor surfaces. */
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
    struct wl_surface *touch_leave;
    uint64_t focus_seq;
    uint32_t enter_serial;
    unsigned buttons;
    bool check_release;
};
struct relative_wrap {
    struct zwp_relative_pointer_v1_listener orig;
    struct zwp_relative_pointer_v1_listener wrapped;
    void *orig_data;
};
struct keyboard_wrap {
    struct wl_keyboard_listener orig;
    struct wl_keyboard_listener wrapped;
    void *orig_data;
};
struct toplevel_wrap {
    struct xdg_toplevel_listener orig;
    struct xdg_toplevel_listener wrapped;
    void *orig_data;
};

static bool touch_forwarding(void)
{
    return g_is_labwc && g_touch_socket[0] != '\0';
}

static bool pointer_forwarding(void)
{
    return g_is_labwc && g_cursor_shm != NULL;
}

static void send_nested_touch(int32_t type, int32_t id, double x, double y)
{
    if (!g_touch_socket[0]) return;
    if (g_touch_fd < 0) {
        int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) return;
        g_touch_fd = fd;
    }
    struct t2k_nested_touch_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = T2K_NESTED_TOUCH_MAGIC;
    msg.type = type;
    msg.id = id;
    msg.x = x;
    msg.y = y;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(g_touch_socket) >= sizeof(addr.sun_path)) return;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_touch_socket);
    (void)sendto(g_touch_fd, &msg, sizeof(msg), MSG_DONTWAIT,
                 (struct sockaddr *)&addr, sizeof(addr));
}

static void touch_down_w(void *d, struct wl_touch *t, uint32_t serial,
                         uint32_t time, struct wl_surface *surface, int32_t id,
                         wl_fixed_t x, wl_fixed_t y)
{
    if (touch_forwarding()) {
        g_touch_surface = surface;
        g_touch_serial = serial;
        send_nested_touch(T2K_NESTED_TOUCH_DOWN, id,
                          wl_fixed_to_double(scale_fixed(x, g_sx)),
                          wl_fixed_to_double(scale_fixed(y, g_sy)));
        return;
    }
    struct touch_wrap *w = d;
    if (w->orig.down)
        w->orig.down(w->orig_data, t, serial, time, surface, id,
                     scale_fixed(x, g_sx), scale_fixed(y, g_sy));
}
static void touch_up_w(void *d, struct wl_touch *t, uint32_t serial,
                       uint32_t time, int32_t id)
{
    if (touch_forwarding()) {
        g_touch_serial = serial;
        send_nested_touch(T2K_NESTED_TOUCH_UP, id, 0.0, 0.0);
        return;
    }
    struct touch_wrap *w = d;
    if (w->orig.up) w->orig.up(w->orig_data, t, serial, time, id);
}
static void touch_motion_w(void *d, struct wl_touch *t, uint32_t time,
                           int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    if (touch_forwarding()) {
        send_nested_touch(T2K_NESTED_TOUCH_MOTION, id,
                          wl_fixed_to_double(scale_fixed(x, g_sx)),
                          wl_fixed_to_double(scale_fixed(y, g_sy)));
        return;
    }
    struct touch_wrap *w = d;
    if (w->orig.motion)
        w->orig.motion(w->orig_data, t, time, id,
                       scale_fixed(x, g_sx), scale_fixed(y, g_sy));
}
static void touch_frame_w(void *d, struct wl_touch *t)
{
    if (touch_forwarding()) {
        send_nested_touch(T2K_NESTED_TOUCH_FRAME, 0, 0.0, 0.0);
        return;
    }
    struct touch_wrap *w = d;
    if (w->orig.frame) w->orig.frame(w->orig_data, t);
}
static void touch_cancel_w(void *d, struct wl_touch *t)
{
    if (touch_forwarding()) {
        g_touch_surface = NULL;
        send_nested_touch(T2K_NESTED_TOUCH_CANCEL, 0, 0.0, 0.0);
        return;
    }
    struct touch_wrap *w = d;
    if (w->orig.cancel) w->orig.cancel(w->orig_data, t);
}
static void touch_shape_w(void *d, struct wl_touch *t, int32_t id,
                          wl_fixed_t major, wl_fixed_t minor)
{
    if (touch_forwarding()) return;
    struct touch_wrap *w = d;
    if (w->orig.shape)
        w->orig.shape(w->orig_data, t, id, scale_fixed(major, g_sx),
                      scale_fixed(minor, g_sy));
}
static void touch_orientation_w(void *d, struct wl_touch *t, int32_t id,
                                wl_fixed_t orientation)
{
    if (touch_forwarding()) return;
    struct touch_wrap *w = d;
    if (w->orig.orientation)
        w->orig.orientation(w->orig_data, t, id, orientation);
}

static void relative_motion_w(void *d, struct zwp_relative_pointer_v1 *rel,
                              uint32_t utime_hi, uint32_t utime_lo,
                              wl_fixed_t dx, wl_fixed_t dy,
                              wl_fixed_t dx_unaccel, wl_fixed_t dy_unaccel)
{
    struct relative_wrap *w = d;
    double rdx = wl_fixed_to_double(dx) * g_sx;
    double rdy = wl_fixed_to_double(dy) * g_sy;
    double rdxu = wl_fixed_to_double(dx_unaccel) * g_sx;
    double rdyu = wl_fixed_to_double(dy_unaccel) * g_sy;
    if (pointer_forwarding() && g_cursor_shm) {
        double bx = 0.0, by = 0.0;
        if (t2k_cursor_shm_read(g_cursor_shm, &bx, &by)) {
            double cx = bx + rdx;
            double cy = by + rdy;
            double max_x = g_inner_w > 1 ? (double)(g_inner_w - 1) : 0.0;
            double max_y = g_inner_h > 1 ? (double)(g_inner_h - 1) : 0.0;
            if (cx < 0.0) cx = 0.0;
            if (cy < 0.0) cy = 0.0;
            if (cx > max_x) cx = max_x;
            if (cy > max_y) cy = max_y;
            t2k_cursor_shm_write(g_cursor_shm, cx, cy);
            send_nested_touch(T2K_NESTED_TOUCH_CURSOR, 0, 0.0, 0.0);
        }
    }
    if (w->orig.relative_motion) {
        w->orig.relative_motion(w->orig_data, rel, utime_hi, utime_lo,
                                wl_fixed_from_double(rdx),
                                wl_fixed_from_double(rdy),
                                wl_fixed_from_double(rdxu),
                                wl_fixed_from_double(rdyu));
    }
}

static const struct zwp_relative_pointer_v1_listener relative_listener_wrapped = {
    .relative_motion = relative_motion_w,
};

static void pointer_enter_w(void *d, struct wl_pointer *p, uint32_t serial,
                            struct wl_surface *surface, wl_fixed_t sx,
                            wl_fixed_t sy)
{
    struct pointer_wrap *w = d;
    w->check_release = surface && surface == w->touch_leave &&
        surface == g_touch_surface && w->focus_seq == g_focus_seq;
    w->enter_serial = serial;
    w->touch_leave = NULL;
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
    if (pointer_forwarding()) {
        double hx = wl_fixed_to_double(scale_fixed(sx, g_sx));
        double hy = wl_fixed_to_double(scale_fixed(sy, g_sy));
        g_host_ptr_x = hx;
        g_host_ptr_y = hy;
        g_host_ptr_valid = true;
        double cx = hx, cy = hy;
        if (t2k_cursor_shm_read(g_cursor_shm, &cx, &cy)) {
            /* Keep the inner seat pointer at the shared logical cursor on
             * outer pointer enter; relative motion drives it afterwards. */
        } else {
            cx = hx;
            cy = hy;
        }
        if (w->orig.enter)
            w->orig.enter(w->orig_data, p, serial, surface,
                          wl_fixed_from_double(cx), wl_fixed_from_double(cy));
        return;
    }
    if (w->orig.enter)
        w->orig.enter(w->orig_data, p, serial, surface,
                      scale_fixed(sx, g_sx), scale_fixed(sy, g_sy));
}
static void pointer_leave_w(void *d, struct wl_pointer *p, uint32_t serial,
                            struct wl_surface *surface)
{
    struct pointer_wrap *w = d;
    w->check_release = false;
    w->touch_leave = NULL;
    if (touch_forwarding() && g_outer_tl_active && g_outer_kb_focus &&
        !w->buttons && surface == g_touch_surface && serial == g_touch_serial + 1u) {
        w->touch_leave = surface;
        w->focus_seq = g_focus_seq;
    }
    if (pointer_forwarding()) g_host_ptr_valid = false;
    if (w->orig.leave) w->orig.leave(w->orig_data, p, serial, surface);
}
static void pointer_motion_w(void *d, struct wl_pointer *p, uint32_t time,
                             wl_fixed_t sx, wl_fixed_t sy)
{
    struct pointer_wrap *w = d;
    w->check_release = false;
    if (pointer_forwarding()) {
        double hx = wl_fixed_to_double(scale_fixed(sx, g_sx));
        double hy = wl_fixed_to_double(scale_fixed(sy, g_sy));
        if (g_host_rel_wrapped) {
            /* Outer relative-pointer events are authoritative. Forwarding
             * absolute host coordinates as well would warp the inner cursor
             * back toward the clamped host position and fight the relative
             * stream. Keep only the absolute delta baseline for fallback. */
            g_host_ptr_x = hx;
            g_host_ptr_y = hy;
            g_host_ptr_valid = true;
            return;
        }
        /* Fallback for compositors without relative-pointer support. */
        double dx = g_host_ptr_valid ? hx - g_host_ptr_x : 0.0;
        double dy = g_host_ptr_valid ? hy - g_host_ptr_y : 0.0;
        g_host_ptr_x = hx;
        g_host_ptr_y = hy;
        g_host_ptr_valid = true;
        double cx = hx, cy = hy, bx = 0.0, by = 0.0;
        if (t2k_cursor_shm_read(g_cursor_shm, &bx, &by)) {
            cx = bx + dx;
            cy = by + dy;
            double max_x = g_inner_w > 1 ? (double)(g_inner_w - 1) : 0.0;
            double max_y = g_inner_h > 1 ? (double)(g_inner_h - 1) : 0.0;
            if (cx < 0.0) cx = 0.0;
            if (cy < 0.0) cy = 0.0;
            if (cx > max_x) cx = max_x;
            if (cy > max_y) cy = max_y;
            t2k_cursor_shm_write(g_cursor_shm, cx, cy);
        }
        if (w->orig.motion)
            w->orig.motion(w->orig_data, p, time,
                           wl_fixed_from_double(cx), wl_fixed_from_double(cy));
        return;
    }
    if (w->orig.motion)
        w->orig.motion(w->orig_data, p, time,
                       scale_fixed(sx, g_sx), scale_fixed(sy, g_sy));
}
static void pointer_button_w(void *d, struct wl_pointer *p, uint32_t serial,
                             uint32_t time, uint32_t button, uint32_t state)
{
    struct pointer_wrap *w = d;
    unsigned bit = button >= BTN_LEFT && button <= BTN_MIDDLE
        ? 1u << (button - BTN_LEFT) : 0;
    /* Never infer a press on enter alone. Repair only an unmatched release
     * immediately following re-entry on the same focused output. A normal
     * press, motion, focus change or another leave cancels the repair. */
    if (w->check_release && bit && !w->buttons && w->orig.button &&
        state == WL_POINTER_BUTTON_STATE_RELEASED && serial == w->enter_serial + 1u &&
        w->focus_seq == g_focus_seq && g_outer_tl_active && g_outer_kb_focus &&
        g_touch_surface)
        w->orig.button(w->orig_data, p, serial, time, button, WL_POINTER_BUTTON_STATE_PRESSED);
    w->check_release = false;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) w->buttons |= bit;
    else w->buttons &= ~bit;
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
    bool activated = false, suspended = false;
    if (states && states->data) {
        const uint32_t *vals = (const uint32_t *)states->data;
        size_t n = states->size / sizeof(uint32_t);
        for (size_t i = 0; i < n; i++) {
            if (vals[i] == XDG_TOPLEVEL_STATE_ACTIVATED) activated = true;
            else if (vals[i] == XDG_TOPLEVEL_STATE_SUSPENDED) suspended = true;
        }
    }
    bool tl_active = activated && !suspended;
    if (tl_active != g_outer_tl_active) {
        g_outer_tl_active = tl_active;
        write_outer_focus();
    }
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

static void keyboard_keymap_w(void *d, struct wl_keyboard *k, uint32_t format,
                               int32_t fd, uint32_t size)
{
    struct keyboard_wrap *w = d;
    if (w->orig.keymap) w->orig.keymap(w->orig_data, k, format, fd, size);
}
static void keyboard_enter_w(void *d, struct wl_keyboard *k, uint32_t serial,
                             struct wl_surface *surface, struct wl_array *keys)
{
    struct keyboard_wrap *w = d;
    g_outer_kb_focus = true;
    write_outer_focus();
    if (w->orig.enter) w->orig.enter(w->orig_data, k, serial, surface, keys);
}
static void keyboard_leave_w(void *d, struct wl_keyboard *k, uint32_t serial,
                             struct wl_surface *surface)
{
    struct keyboard_wrap *w = d;
    g_outer_kb_focus = false;
    write_outer_focus();
    if (w->orig.leave) w->orig.leave(w->orig_data, k, serial, surface);
}
static void keyboard_key_w(void *d, struct wl_keyboard *k, uint32_t serial,
                           uint32_t time, uint32_t key, uint32_t state)
{
    struct keyboard_wrap *w = d;
    if (w->orig.key) w->orig.key(w->orig_data, k, serial, time, key, state);
}
static void keyboard_modifiers_w(void *d, struct wl_keyboard *k, uint32_t serial,
                                 uint32_t depressed, uint32_t latched,
                                 uint32_t locked, uint32_t group)
{
    struct keyboard_wrap *w = d;
    if (w->orig.modifiers)
        w->orig.modifiers(w->orig_data, k, serial, depressed, latched, locked, group);
}
static void keyboard_repeat_info_w(void *d, struct wl_keyboard *k,
                                   int32_t rate, int32_t delay)
{
    struct keyboard_wrap *w = d;
    if (w->orig.repeat_info) w->orig.repeat_info(w->orig_data, k, rate, delay);
}

int wl_proxy_add_listener(struct wl_proxy *proxy, void (**implementation)(void),
                          void *data)
{
    init_real();
    if ((!g_active && !g_hide_cursor && !g_forward_input) || !implementation)
        return real_add_listener(proxy, implementation, data);

    const struct wl_interface *iface = wl_proxy_get_interface(proxy);
    if (iface && strcmp(iface->name, "zwp_relative_pointer_v1") == 0 &&
        g_is_labwc && g_forward_input) {
        struct relative_wrap *w = calloc(1, sizeof(*w));
        if (!w) return real_add_listener(proxy, implementation, data);
        memcpy(&w->orig, implementation, sizeof(w->orig));
        w->wrapped = w->orig;
        w->orig_data = data;
        w->wrapped.relative_motion = relative_motion_w;
        g_host_rel_wrapped = true;
        int rc = real_add_listener(proxy, (void (**)(void))&w->wrapped, w);
        if (rc != 0) free(w);
        return rc;
    }
    if (iface && strcmp(iface->name, "wl_keyboard") == 0) {
        struct keyboard_wrap *w = calloc(1, sizeof(*w));
        if (!w) return real_add_listener(proxy, implementation, data);
        memcpy(&w->orig, implementation, sizeof(w->orig));
        w->wrapped = w->orig;
        w->orig_data = data;
        w->wrapped.keymap = keyboard_keymap_w;
        w->wrapped.enter = keyboard_enter_w;
        w->wrapped.leave = keyboard_leave_w;
        w->wrapped.key = keyboard_key_w;
        w->wrapped.modifiers = keyboard_modifiers_w;
        w->wrapped.repeat_info = keyboard_repeat_info_w;
        int rc = real_add_listener(proxy, (void (**)(void))&w->wrapped, w);
        if (rc != 0) free(w);
        return rc;
    }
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
