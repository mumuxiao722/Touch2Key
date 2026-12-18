/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "probe.h"
#include "util.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libudev.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-output-unstable-v1-client-protocol.h"

static bool test_bit(const unsigned long *bits, int bit)
{
    int idx = bit / (8 * (int)sizeof(unsigned long));
    int off = bit % (8 * (int)sizeof(unsigned long));
    return (bits[idx] >> off) & 1UL;
}

static void probe_devnode(const char *node, struct t2k_touchscreen_info *info,
                          const char *name_hint)
{
    snprintf(info->devnode, sizeof(info->devnode), "%s", node);
    if (name_hint) snprintf(info->name, sizeof(info->name), "%s", name_hint);
    int fd = open(node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        info->accessible = false;
        snprintf(info->error, sizeof(info->error), "open %s: %s", node, strerror(errno));
        return;
    }
    info->accessible = true;
    unsigned long absbits[(ABS_MAX / (8 * sizeof(unsigned long))) + 2];
    memset(absbits, 0, sizeof(absbits));
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) < 0) {
        snprintf(info->error, sizeof(info->error), "EVIOCGBIT(EV_ABS): %s", strerror(errno));
        close(fd);
        return;
    }
    bool has_slot = ABS_MT_SLOT < ABS_MAX && test_bit(absbits, ABS_MT_SLOT);
    bool has_tid = ABS_MT_TRACKING_ID < ABS_MAX && test_bit(absbits, ABS_MT_TRACKING_ID);
    bool has_x = ABS_MT_POSITION_X < ABS_MAX && test_bit(absbits, ABS_MT_POSITION_X);
    bool has_y = ABS_MT_POSITION_Y < ABS_MAX && test_bit(absbits, ABS_MT_POSITION_Y);
    info->protocol_b = has_slot && has_tid && has_x && has_y;
    struct input_absinfo xi, yi, si;
    memset(&xi, 0, sizeof(xi));
    memset(&yi, 0, sizeof(yi));
    memset(&si, 0, sizeof(si));
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &xi) == 0 &&
        ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &yi) == 0) {
        info->abs_min_x = xi.minimum; info->abs_max_x = xi.maximum;
        info->abs_min_y = yi.minimum; info->abs_max_y = yi.maximum;
    }
    if (has_slot && ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &si) == 0)
        info->slot_count = si.maximum + 1;
    char name[256] = "";
    if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) > 0)
        snprintf(info->name, sizeof(info->name), "%s", name);
    if (!info->protocol_b)
        snprintf(info->error, sizeof(info->error), "device does not expose protocol-B MT event codes");
    close(fd);
}

int t2k_probe_touchscreen(struct t2k_touchscreen_info *info, const char *override_devnode)
{
    memset(info, 0, sizeof(*info));
    if (override_devnode && *override_devnode) {
        info->found = true;
        probe_devnode(override_devnode, info, NULL);
        if (!info->accessible) return -1;
        if (!info->protocol_b) return -1;
        return 0;
    }
    struct udev *udev = udev_new();
    if (!udev) {
        snprintf(info->error, sizeof(info->error), "udev_new failed");
        return -1;
    }
    struct udev_enumerate *en = udev_enumerate_new(udev);
    if (!en) {
        snprintf(info->error, sizeof(info->error), "udev_enumerate_new failed");
        udev_unref(udev);
        return -1;
    }
    udev_enumerate_add_match_subsystem(en, "input");
    udev_enumerate_scan_devices(en);
    struct udev_list_entry *first = udev_enumerate_get_list_entry(en);
    struct t2k_touchscreen_info fallback;
    memset(&fallback, 0, sizeof(fallback));
    bool found_any = false;
    for (struct udev_list_entry *e = first; e; e = udev_list_entry_get_next(e)) {
        const char *syspath = udev_list_entry_get_name(e);
        struct udev_device *dev = udev_device_new_from_syspath(udev, syspath);
        if (!dev) continue;
        struct t2k_touchscreen_info tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.found = true;
        const char *node = udev_device_get_devnode(dev);
        const char *prop = udev_device_get_property_value(dev, "ID_INPUT_TOUCHSCREEN");
        if (node && strncmp(node, "/dev/input/event", 16) == 0 && prop && strcmp(prop, "1") == 0) {
            probe_devnode(node, &tmp, udev_device_get_sysname(dev));
            found_any = true;
            if (tmp.accessible && tmp.protocol_b) {
                *info = tmp;
                udev_device_unref(dev);
                break;
            }
            if (info->devnode[0] == '\0' || (tmp.accessible && !fallback.accessible))
                fallback = tmp;
        }
        udev_device_unref(dev);
    }
    udev_enumerate_unref(en);
    udev_unref(udev);
    if (!found_any) {
        snprintf(info->error, sizeof(info->error), "no input device with udev property ID_INPUT_TOUCHSCREEN=1");
        return -1;
    }
    if (info->devnode[0] == '\0' || !info->accessible || !info->protocol_b) {
        *info = fallback;
        info->found = true;
        if (!info->accessible || !info->protocol_b) return -1;
    }
    info->found = true;
    return 0;
}

void t2k_probe_uinput(bool *available, char *err, size_t errlen)
{
    *available = false;
    if (err && errlen) err[0] = '\0';
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (err) snprintf(err, errlen, "/dev/uinput: %s", strerror(errno));
        return;
    }
    close(fd);
    *available = true;
}

struct reg_probe {
    bool compositor, shm, layer_shell, output, virtual_pointer;
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version)
{
    (void)reg; (void)name; (void)version;
    struct reg_probe *p = data;
    if (strcmp(iface, "wl_compositor") == 0) p->compositor = true;
    else if (strcmp(iface, "wl_shm") == 0) p->shm = true;
    else if (strcmp(iface, "zwlr_layer_shell_v1") == 0) p->layer_shell = true;
    else if (strcmp(iface, "wl_output") == 0) p->output = true;
    else if (strcmp(iface, "zwlr_virtual_pointer_manager_v1") == 0) p->virtual_pointer = true;
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

void t2k_probe_layer_shell(const char *display_name, bool *available,
                           bool *has_required, bool *virtual_pointer,
                           char *detail, size_t detail_len)
{
    *available = false;
    *has_required = false;
    if (virtual_pointer) *virtual_pointer = false;
    if (detail && detail_len) detail[0] = '\0';
    struct wl_display *dpy = wl_display_connect(display_name);
    if (!dpy) {
        if (detail) snprintf(detail, detail_len, "cannot connect to Wayland display '%s'",
                             display_name ? display_name : getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "wayland-0");
        return;
    }
    struct reg_probe rp;
    memset(&rp, 0, sizeof(rp));
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &reg_listener, &rp);
    if (wl_display_roundtrip(dpy) < 0) {
        if (detail) snprintf(detail, detail_len, "Wayland roundtrip failed");
        wl_registry_destroy(reg);
        wl_display_disconnect(dpy);
        return;
    }
    *available = rp.layer_shell;
    *has_required = rp.compositor && rp.shm && rp.layer_shell && rp.output;
    if (virtual_pointer) *virtual_pointer = rp.virtual_pointer;
    if (detail) {
        snprintf(detail, detail_len, "compositor=%d shm=%d output=%d layer_shell=%d virtual_pointer=%d",
                 rp.compositor, rp.shm, rp.output, rp.layer_shell, rp.virtual_pointer);
    }
    wl_registry_destroy(reg);
    wl_display_disconnect(dpy);
}

struct output_query {
    int mode_w, mode_h;
    int current_w, current_h;
    int preferred_w, preferred_h;
    int scale;
    int transform;
    bool mode_seen;
    bool done;
    int xdg_logical_w, xdg_logical_h;
};

static void oq_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                        int32_t pw, int32_t ph, int32_t subpixel, const char *make,
                        const char *model, int32_t transform)
{
    (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)subpixel;
    (void)make; (void)model;
    ((struct output_query *)data)->transform = transform;
}

static void oq_mode(void *data, struct wl_output *o, uint32_t flags,
                    int32_t width, int32_t height, int32_t refresh)
{
    (void)o; (void)refresh;
    struct output_query *q = data;
    long long area = (long long)width * (long long)height;
    long long best_area = (long long)q->mode_w * (long long)q->mode_h;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        q->current_w = width;
        q->current_h = height;
    }
    if (flags & WL_OUTPUT_MODE_PREFERRED) {
        q->preferred_w = width;
        q->preferred_h = height;
    }
    if (!q->mode_seen || area > best_area) {
        q->mode_w = width;
        q->mode_h = height;
        q->mode_seen = true;
    }
}

static void oq_done(void *data, struct wl_output *o)
{
    (void)o;
    ((struct output_query *)data)->done = true;
}

static void oq_scale(void *data, struct wl_output *o, int32_t factor)
{
    (void)o;
    ((struct output_query *)data)->scale = factor > 0 ? factor : 1;
}

static void oq_name(void *data, struct wl_output *o, const char *name)
{
    (void)data; (void)o; (void)name;
}

static void oq_description(void *data, struct wl_output *o, const char *desc)
{
    (void)data; (void)o; (void)desc;
}

static const struct wl_output_listener oq_listener = {
    .geometry = oq_geometry,
    .mode = oq_mode,
    .done = oq_done,
    .scale = oq_scale,
    .name = oq_name,
    .description = oq_description,
};

static void xo_logical_position(void *data, struct zxdg_output_v1 *xo,
                                int32_t x, int32_t y)
{
    (void)data; (void)xo; (void)x; (void)y;
}

static void xo_logical_size(void *data, struct zxdg_output_v1 *xo,
                            int32_t w, int32_t h)
{
    (void)xo;
    struct output_query *q = data;
    q->xdg_logical_w = w;
    q->xdg_logical_h = h;
}

static void xo_done(void *data, struct zxdg_output_v1 *xo)
{
    (void)xo;
    ((struct output_query *)data)->done = true;
}

static void xo_name(void *data, struct zxdg_output_v1 *xo, const char *name)
{
    (void)data; (void)xo; (void)name;
}

static void xo_description(void *data, struct zxdg_output_v1 *xo, const char *desc)
{
    (void)data; (void)xo; (void)desc;
}

static const struct zxdg_output_v1_listener xo_listener = {
    .logical_position = xo_logical_position,
    .logical_size = xo_logical_size,
    .done = xo_done,
    .name = xo_name,
    .description = xo_description,
};

struct oq_globals {
    struct wl_output *output;
    uint32_t version;
    struct zxdg_output_manager_v1 *xdg_mgr;
    bool has_viewporter;
};

static void oq_reg_global(void *data, struct wl_registry *reg, uint32_t name,
                          const char *iface, uint32_t version)
{
    struct oq_globals *g = data;
    if (!g->output && strcmp(iface, "wl_output") == 0) {
        uint32_t v = version < 4 ? version : 4;
        g->version = v;
        g->output = wl_registry_bind(reg, name, &wl_output_interface, v);
    } else if (!g->xdg_mgr && strcmp(iface, "zxdg_output_manager_v1") == 0) {
        uint32_t v = version < 3 ? version : 3;
        if (v < 1) v = 1;
        g->xdg_mgr = wl_registry_bind(reg, name,
                                      &zxdg_output_manager_v1_interface, v);
    } else if (strcmp(iface, "wp_viewporter") == 0) {
        g->has_viewporter = true;
    }
}

static void oq_reg_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener oq_reg_listener = {
    .global = oq_reg_global,
    .global_remove = oq_reg_remove,
};

int t2k_query_output_info(const char *display_name, struct t2k_output_info *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    struct wl_display *dpy = wl_display_connect(display_name);
    if (!dpy) return -1;
    struct oq_globals g;
    memset(&g, 0, sizeof(g));
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &oq_reg_listener, &g);
    if (wl_display_roundtrip(dpy) < 0 || !g.output) {
        if (g.xdg_mgr) zxdg_output_manager_v1_destroy(g.xdg_mgr);
        wl_registry_destroy(reg);
        wl_display_disconnect(dpy);
        return -1;
    }
    struct output_query q;
    memset(&q, 0, sizeof(q));
    q.scale = 1;
    wl_output_add_listener(g.output, &oq_listener, &q);
    struct zxdg_output_v1 *xo = NULL;
    if (g.xdg_mgr) {
        xo = zxdg_output_manager_v1_get_xdg_output(g.xdg_mgr, g.output);
        if (xo) zxdg_output_v1_add_listener(xo, &xo_listener, &q);
    }
    /* Two or three roundtrips: initial wl_output state and xdg-output
     * logical size may be split across wl_output.done boundaries. */
    for (int i = 0; i < 4; i++) {
        if (wl_display_roundtrip(dpy) < 0) break;
        if (q.mode_seen && (!xo || (q.xdg_logical_w > 0 && q.xdg_logical_h > 0)))
            break;
    }
    if (q.preferred_w > 0 && q.preferred_h > 0) {
        q.mode_w = q.preferred_w;
        q.mode_h = q.preferred_h;
    }
    bool ok = (q.mode_w > 0 && q.mode_h > 0);
    if (ok) {
        bool swap = (q.transform == WL_OUTPUT_TRANSFORM_90 ||
                     q.transform == WL_OUTPUT_TRANSFORM_270 ||
                     q.transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 ||
                     q.transform == WL_OUTPUT_TRANSFORM_FLIPPED_270);
        out->mode_w = swap ? q.mode_h : q.mode_w;
        out->mode_h = swap ? q.mode_w : q.mode_h;
        out->scale = q.scale > 0 ? q.scale : 1;
        if (q.xdg_logical_w > 0 && q.xdg_logical_h > 0) {
            out->logical_w = q.xdg_logical_w;
            out->logical_h = q.xdg_logical_h;
            out->has_xdg_output = true;
        } else {
            out->logical_w = out->mode_w / out->scale;
            out->logical_h = out->mode_h / out->scale;
        }
        out->has_viewporter = g.has_viewporter;
    }
    if (xo) zxdg_output_v1_destroy(xo);
    if (g.xdg_mgr) zxdg_output_manager_v1_destroy(g.xdg_mgr);
    wl_output_destroy(g.output);
    wl_registry_destroy(reg);
    wl_display_disconnect(dpy);
    return ok ? 0 : -1;
}

int t2k_query_output_size(const char *display_name, int *w, int *h)
{
    struct t2k_output_info info;
    if (t2k_query_output_info(display_name, &info) < 0) return -1;
    *w = info.logical_w;
    *h = info.logical_h;
    return 0;
}

static bool command_in_path(const char *name)
{
    const char *path = getenv("PATH");
    if (!path) return false;
    char buf[4096];
    const char *p = path;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        if (len > 0 && len + strlen(name) + 2 < sizeof(buf)) {
            memcpy(buf, p, len);
            buf[len] = '/';
            strcpy(buf + len + 1, name);
            if (access(buf, X_OK) == 0) return true;
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

static int run_capture(const char *cmd, char *out, size_t outlen)
{
    out[0] = '\0';
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    size_t used = 0;
    while (used + 1 < outlen) {
        size_t n = fread(out + used, 1, outlen - used - 1, fp);
        if (n == 0) break;
        used += n;
    }
    out[used] = '\0';
    int rc = pclose(fp);
    return rc;
}

static bool parse_version_triplet(const char *s, int *maj, int *min, int *pat)
{
    for (const char *p = s; *p; p++) {
        if (*p >= '0' && *p <= '9') {
            int a = 0, b = 0, c = 0;
            int n = sscanf(p, "%d.%d.%d", &a, &b, &c);
            if (n >= 2) {
                *maj = a; *min = b; *pat = n >= 3 ? c : 0;
                return true;
            }
        }
    }
    return false;
}

void t2k_detect_gamescope(bool *installed, bool *meets_min, char *version, size_t vlen)
{
    *installed = false;
    *meets_min = false;
    version[0] = '\0';
    if (!command_in_path("gamescope")) return;
    *installed = true;
    char buf[1024];
    run_capture("gamescope --version 2>&1", buf, sizeof(buf));
    /* Try direct "gamescope version X.Y.Z" anywhere in output */
    char *vp = strstr(buf, "gamescope version");
    int maj = 0, min = 0, pat = 0;
    bool ok = false;
    if (vp) {
        vp += strlen("gamescope version");
        while (*vp == ' ' || *vp == '\t') vp++;
        if (*vp == 'v') vp++;
        if (*vp >= '0' && *vp <= '9') {
            int n = sscanf(vp, "%d.%d.%d", &maj, &min, &pat);
            ok = (n == 3);
        }
    }
    if (ok) snprintf(version, vlen, "%d.%d.%d", maj, min, pat);
    if (!ok || strstr(version, "0.0.0")) {
        snprintf(version, vlen, "%s", "");
        run_capture("rpm -q --qf '%{VERSION}' gamescope 2>/dev/null", buf, sizeof(buf));
        if (buf[0] && strncmp(buf, "package ", 8) != 0 &&
            parse_version_triplet(buf, &maj, &min, &pat)) {
            snprintf(version, vlen, "%d.%d.%d", maj, min, pat);
            ok = true;
        }
    }
    if (!ok) {
        run_capture("dpkg-query -W -f='${Version}' gamescope 2>/dev/null", buf, sizeof(buf));
        if (buf[0] && parse_version_triplet(buf, &maj, &min, &pat)) {
            snprintf(version, vlen, "%d.%d.%d", maj, min, pat);
            ok = true;
        }
    }
    if (ok) *meets_min = (maj > 3) || (maj == 3 && min >= 17);
}

void t2k_detect_labwc(bool *installed, char *version, size_t vlen)
{
    *installed = command_in_path("labwc");
    version[0] = '\0';
    if (!*installed) return;
    char buf[512];
    run_capture("labwc --version 2>&1", buf, sizeof(buf));
    char *vp = strstr(buf, "labwc ");
    if (vp) {
        vp += strlen("labwc ");
        size_t i = 0;
        while (vp[i] && vp[i] != ' ' && vp[i] != '\n' && vp[i] != '\r' && i + 1 < vlen) {
            version[i] = vp[i];
            i++;
        }
        version[i] = '\0';
    }
}

void t2k_probe_all(struct t2k_probe_result *r, const char *touchscreen_override)
{
    memset(r, 0, sizeof(*r));
    t2k_probe_touchscreen(&r->ts, touchscreen_override);
    t2k_probe_uinput(&r->uinput_available, r->uinput_error, sizeof(r->uinput_error));
    const char *disp = getenv("WAYLAND_DISPLAY");
    t2k_probe_layer_shell(disp, &r->layer_shell_available, &r->layer_shell_has_required,
                          &r->virtual_pointer_available,
                          r->layer_shell_detail, sizeof(r->layer_shell_detail));
    t2k_detect_gamescope(&r->gamescope_installed, &r->gamescope_meets_min,
                         r->gamescope_version, sizeof(r->gamescope_version));
    t2k_detect_labwc(&r->labwc_installed, r->labwc_version, sizeof(r->labwc_version));
    struct t2k_output_info oi;
    if (t2k_query_output_info(disp, &oi) == 0) {
        r->outer_w = oi.logical_w;
        r->outer_h = oi.logical_h;
        r->outer_mode_w = oi.mode_w;
        r->outer_mode_h = oi.mode_h;
        r->outer_scale = oi.scale > 0 ? oi.scale : 1;
    } else if (t2k_query_output_size(disp, &r->outer_w, &r->outer_h) < 0) {
        r->outer_w = 0;
        r->outer_h = 0;
    }
}

static bool native_ready(const struct t2k_probe_result *r)
{
    return r->layer_shell_available && r->layer_shell_has_required &&
           r->virtual_pointer_available;
}

enum t2k_backend t2k_select_backend(enum t2k_backend requested,
                                    const struct t2k_probe_result *r,
                                    char *reason, size_t reason_len)
{
    if (reason && reason_len) reason[0] = '\0';
    if (requested == T2K_BACKEND_AUTO) {
        if (native_ready(r)) return T2K_BACKEND_NATIVE;
        if (r->labwc_installed) return T2K_BACKEND_NESTED_LABWC;
        if (r->gamescope_installed && r->gamescope_meets_min) return T2K_BACKEND_NESTED_GAMESCOPE;
        if (reason) {
            if (!r->layer_shell_available)
                snprintf(reason, reason_len, "current compositor lacks zwlr_layer_shell_v1; install labwc or gamescope >= 3.17.0 for a nested session");
            else if (!r->virtual_pointer_available)
                snprintf(reason, reason_len, "current compositor lacks zwlr_virtual_pointer_manager_v1 (required for touchpad pointer injection); install labwc for a nested session");
            else if (!r->gamescope_meets_min)
                snprintf(reason, reason_len, "gamescope version '%s' < 3.17.0 and labwc unavailable",
                         r->gamescope_version[0] ? r->gamescope_version : "not found");
            else
                snprintf(reason, reason_len, "no usable compositor backend");
        }
        return T2K_BACKEND_UNAVAILABLE;
    }
    if (requested == T2K_BACKEND_NATIVE) {
        if (native_ready(r)) return T2K_BACKEND_NATIVE;
        if (reason) {
            if (!r->layer_shell_available || !r->layer_shell_has_required)
                snprintf(reason, reason_len, "native layer-shell unavailable: %s", r->layer_shell_detail);
            else
                snprintf(reason, reason_len, "native layer-shell unavailable: compositor lacks zwlr_virtual_pointer_manager_v1 (required for touchpad pointer injection); use nested_labwc");
        }
        return T2K_BACKEND_UNAVAILABLE;
    }
    if (requested == T2K_BACKEND_NESTED_GAMESCOPE) {
        if (!r->gamescope_installed) {
            if (reason) snprintf(reason, reason_len, "gamescope executable not found");
            return T2K_BACKEND_UNAVAILABLE;
        }
        if (!r->gamescope_meets_min) {
            if (reason) snprintf(reason, reason_len, "gamescope '%s' < 3.17.0 (nested touch requires >= 3.17.0)",
                                 r->gamescope_version[0] ? r->gamescope_version : "unknown");
            return T2K_BACKEND_UNAVAILABLE;
        }
        return T2K_BACKEND_NESTED_GAMESCOPE;
    }
    if (requested == T2K_BACKEND_NESTED_LABWC) {
        if (!r->labwc_installed) {
            if (reason) snprintf(reason, reason_len, "labwc executable not found");
            return T2K_BACKEND_UNAVAILABLE;
        }
        return T2K_BACKEND_NESTED_LABWC;
    }
    return T2K_BACKEND_UNAVAILABLE;
}

const char *t2k_backend_name(enum t2k_backend b)
{
    switch (b) {
    case T2K_BACKEND_NATIVE: return "native_layer_shell";
    case T2K_BACKEND_NESTED_GAMESCOPE: return "nested_gamescope";
    case T2K_BACKEND_NESTED_LABWC: return "nested_labwc";
    case T2K_BACKEND_AUTO: return "auto";
    default: return "unavailable";
    }
}

int t2k_parse_backend(const char *name, enum t2k_backend *out)
{
    if (!name || strcmp(name, "auto") == 0) { *out = T2K_BACKEND_AUTO; return 0; }
    if (strcmp(name, "native_layer_shell") == 0 || strcmp(name, "native") == 0) { *out = T2K_BACKEND_NATIVE; return 0; }
    if (strcmp(name, "nested_gamescope") == 0) { *out = T2K_BACKEND_NESTED_GAMESCOPE; return 0; }
    if (strcmp(name, "nested_labwc") == 0) { *out = T2K_BACKEND_NESTED_LABWC; return 0; }
    return -1;
}
