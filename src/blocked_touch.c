/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "t2k-config.h"
#include "blocked_touch.h"
#include "overlay.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <libinput.h>
#include <libudev.h>
#include <linux/input.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define BT_MAX_OUTPUTS 16
#define BT_MAX_TARGETS 32
#define BT_MAX_SLOTS 32
#define BT_MAX_SCANNED 64
#define BT_SCAN_INTERVAL_MS 250
#define BT_REVERIFY_DELAY_MS 50

/* A wl_surface input region is shared by all seats. Even a tiny aperture
 * for the physical mouse lets touches at that position reach the game. In
 * mode 3 (touchscreen_blocked) native Sway the target touchscreen is therefore
 * exclusively grabbed with EVIOCGRAB, its events are mapped through the bound
 * output layout and injected into the existing touch/control engine. When
 * isolation is lost the caller cancels touches, releases simulated controls
 * and seals the pointer aperture while retaining the game process. */

struct bt_scanned {
    char devnode[128];
    char sysname[64];
    char name[128];
    dev_t rdev;
    struct udev_device *dev; /* owned until bt_build_targets finishes */
};

struct bt_target {
    char devnode[128];
    char sysname[64];
    char name[128];
    dev_t rdev;
    struct t2k_touch_output out;
    bool opened;
    bool grabbed;
    int fd;
    int open_error;
    bool slots[BT_MAX_SLOTS];
};

struct t2k_blocked_touch {
    struct udev *udev;
    struct udev_monitor *monitor;
    struct libinput *input;
    bool strict;
    char physical_seat[64];
    struct t2k_touchscreen_binding bindings[T2K_MAX_TOUCHSCREEN_BINDINGS];
    int nbindings;
    struct t2k_touch_output outputs[BT_MAX_OUTPUTS];
    int noutputs;
    struct t2k_touch_output overlay_out;
    bool have_overlay_out;
    struct bt_target targets[BT_MAX_TARGETS];
    int ntargets;
    int present;
    int grabbed;
    enum t2k_touch_iso_state state;
    bool suspended;
    char suspend_reason[160];
    char detail[768];
    uint64_t next_scan_ms;
    bool scan_pending;
};

const char *t2k_touch_iso_state_name(enum t2k_touch_iso_state state)
{
    switch (state) {
    case T2K_TOUCH_ISO_FATAL: return "fatal";
    case T2K_TOUCH_ISO_WAITING: return "waiting";
    case T2K_TOUCH_ISO_ACTIVE: return "active";
    case T2K_TOUCH_ISO_DEGRADED: return "degraded";
    case T2K_TOUCH_ISO_SUSPENDED: return "suspended";
    }
    return "unknown";
}

static void bt_copy_str(char *dst, size_t dstlen, const char *src)
{
    if (!dst || !dstlen) return;
    if (!src) src = "";
    size_t n = strnlen(src, dstlen - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void bt_set_detail(struct t2k_blocked_touch *bt, const char *msg)
{
    if (!bt) return;
    snprintf(bt->detail, sizeof(bt->detail), "%s", msg ? msg : "");
}

static void bt_set_state(struct t2k_blocked_touch *bt,
                         enum t2k_touch_iso_state state, const char *detail)
{
    if (!bt) return;
    const char *msg = detail ? detail : "";
    bool changed = bt->state != state || strcmp(bt->detail, msg) != 0;
    bt->state = state;
    bt_set_detail(bt, msg);
    if (!changed) return;
    if (state == T2K_TOUCH_ISO_ACTIVE) {
        T2K_INFO("touch isolation: active %d/%d target touchscreen(s) on physical seat %s",
                 bt->grabbed, bt->present, bt->physical_seat);
    } else if (state == T2K_TOUCH_ISO_DEGRADED) {
        T2K_WARN("touch isolation: degraded (%s)", bt->detail);
    } else if (state == T2K_TOUCH_ISO_SUSPENDED) {
        T2K_INFO("touch isolation: suspended (%s); exclusive grabs released",
                 bt->detail);
    } else if (state == T2K_TOUCH_ISO_WAITING) {
        T2K_INFO("touch isolation: %s", bt->detail);
    }
}

static struct bt_target *bt_find_target_path(struct t2k_blocked_touch *bt,
                                             const char *path)
{
    if (!bt || !path) return NULL;
    for (int i = 0; i < bt->ntargets; i++)
        if (strcmp(bt->targets[i].devnode, path) == 0)
            return &bt->targets[i];
    return NULL;
}

static struct bt_target *bt_find_target_fd(struct t2k_blocked_touch *bt, int fd)
{
    if (!bt || fd < 0) return NULL;
    for (int i = 0; i < bt->ntargets; i++)
        if (bt->targets[i].fd == fd)
            return &bt->targets[i];
    return NULL;
}

static struct bt_target *bt_find_target_sysname(struct t2k_blocked_touch *bt,
                                                const char *sysname)
{
    if (!bt || !sysname) return NULL;
    for (int i = 0; i < bt->ntargets; i++)
        if (strcmp(bt->targets[i].sysname, sysname) == 0)
            return &bt->targets[i];
    return NULL;
}

/* libinput calls this for each path device we add.  We open the node here,
 * verify it is still the same character device, and acquire the exclusive
 * EVIOCGRAB before handing the fd to libinput.  A failed open/grab is reported
 * to libinput as a negative errno; the caller verifies that every target has
 * opened and grabbed successfully before claiming isolation is active. */
static int bt_open_restricted(const char *path, int flags, void *data)
{
    struct t2k_blocked_touch *bt = data;
    struct bt_target *t = bt_find_target_path(bt, path);
    if (!t) return -ENODEV;
    t->opened = false;
    t->grabbed = false;
    t->fd = -1;
    t->open_error = 0;

    int fd = open(path, flags | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        t->open_error = errno;
        T2K_WARN("touch isolation: cannot open %s (%s): %s",
                 path, t->name, strerror(t->open_error));
        return -t->open_error;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISCHR(st.st_mode) || st.st_rdev != t->rdev) {
        t->open_error = ENODEV;
        close(fd);
        T2K_WARN("touch isolation: %s (%s) changed device identity", path,
                 t->name);
        return -ENODEV;
    }
    if (ioctl(fd, EVIOCGRAB, 1) < 0) {
        t->open_error = errno;
        int err = t->open_error;
        close(fd);
        T2K_WARN("touch isolation: cannot exclusively grab %s (%s): %s",
                 path, t->name, strerror(err));
        return -err;
    }
    t->fd = fd;
    t->opened = true;
    t->grabbed = true;
    t->open_error = 0;
    return fd;
}

static void bt_close_restricted(int fd, void *data)
{
    struct t2k_blocked_touch *bt = data;
    struct bt_target *t = bt_find_target_fd(bt, fd);
    if (t) {
        t->opened = false;
        t->grabbed = false;
        t->fd = -1;
        memset(t->slots, 0, sizeof(t->slots));
    }
    close(fd);
}

static void bt_destroy_context(struct t2k_blocked_touch *bt)
{
    if (!bt) return;
    if (bt->input) {
        libinput_unref(bt->input);
        bt->input = NULL;
    }
    for (int i = 0; i < bt->ntargets; i++) {
        if (bt->targets[i].fd >= 0)
            close(bt->targets[i].fd);
        bt->targets[i].opened = false;
        bt->targets[i].grabbed = false;
        bt->targets[i].fd = -1;
        bt->targets[i].open_error = 0;
        memset(bt->targets[i].slots, 0, sizeof(bt->targets[i].slots));
    }
    bt->grabbed = 0;
}

static const char *bt_prop(struct udev_device *dev, const char *key)
{
    const char *v = udev_device_get_property_value(dev, key);
    return v ? v : "";
}

static bool bt_physical_seat_matches(struct udev_device *dev, const char *seat)
{
    const char *ds = udev_device_get_property_value(dev, "ID_SEAT");
    if (ds && *ds) return strcmp(ds, seat) == 0;
    return strcmp(seat, "seat0") == 0;
}

static bool bt_is_touchscreen(struct udev_device *dev)
{
    const char *tag = udev_device_get_property_value(dev, "ID_INPUT_TOUCHSCREEN");
    if (!tag || strcmp(tag, "1") != 0) return false;
    if (strcmp(bt_prop(dev, "ID_INPUT_TOUCHPAD"), "1") == 0) return false;
    if (strcmp(bt_prop(dev, "ID_INPUT_KEYBOARD"), "1") == 0) return false;
    const char *node = udev_device_get_devnode(dev);
    return node && strstr(node, "/dev/input/event") == node;
}

static void bt_get_dev_name(struct udev_device *dev, char *out, size_t outlen)
{
    if (!out || !outlen) return;
    out[0] = '\0';
    if (!dev) return;
    struct udev_device *parent =
        udev_device_get_parent_with_subsystem_devtype(dev, "input", NULL);
    const char *name = parent
        ? udev_device_get_sysattr_value(parent, "name") : NULL;
    if (!name || !*name)
        name = udev_device_get_sysattr_value(dev, "name");
    if (!name || !*name)
        name = bt_prop(dev, "NAME");
    if (name) snprintf(out, outlen, "%s", name);
    out[strcspn(out, "\r\n")] = '\0';
}

/* Accept an exact devnode (/dev/input/eventN), sysname (eventN), evdev name
 * string, or udev property KEY=VALUE. */
static bool bt_device_matches_binding(struct udev_device *dev, const char *spec)
{
    if (!dev || !spec || !*spec) return false;
    const char *node = udev_device_get_devnode(dev);
    const char *sysname = udev_device_get_sysname(dev);
    char name[128] = "";
    bt_get_dev_name(dev, name, sizeof(name));
    if (node && strcmp(spec, node) == 0) return true;
    if (sysname && strcmp(spec, sysname) == 0) return true;
    if (name[0] && strcmp(spec, name) == 0) return true;
    const char *eq = strchr(spec, '=');
    if (eq && eq != spec) {
        char key[128];
        size_t klen = (size_t)(eq - spec);
        if (klen < sizeof(key)) {
            memcpy(key, spec, klen);
            key[klen] = '\0';
            const char *v = udev_device_get_property_value(dev, key);
            if (v && strcmp(v, eq + 1) == 0) return true;
        }
    }
    return false;
}

static const struct t2k_touch_output *bt_output_by_name(
        const struct t2k_blocked_touch *bt, const char *name)
{
    if (!bt || !name) return NULL;
    for (int i = 0; i < bt->noutputs; i++)
        if (strcmp(bt->outputs[i].name, name) == 0) return &bt->outputs[i];
    return NULL;
}

static int bt_enumerate_scanned(struct t2k_blocked_touch *bt,
                                struct bt_scanned *out, int max)
{
    struct udev_enumerate *en = udev_enumerate_new(bt->udev);
    if (!en) return 0;
    udev_enumerate_add_match_subsystem(en, "input");
    udev_enumerate_scan_devices(en);
    struct udev_list_entry *first = udev_enumerate_get_list_entry(en);
    struct udev_list_entry *entry;
    int count = 0;
    udev_list_entry_foreach(entry, first) {
        if (count >= max) break;
        const char *syspath = udev_list_entry_get_name(entry);
        struct udev_device *dev = udev_device_new_from_syspath(bt->udev, syspath);
        if (!dev) continue;
        if (!bt_is_touchscreen(dev) ||
            !bt_physical_seat_matches(dev, bt->physical_seat)) {
            udev_device_unref(dev);
            continue;
        }
        const char *node = udev_device_get_devnode(dev);
        const char *sysname = udev_device_get_sysname(dev);
        char name[128] = "";
        bt_get_dev_name(dev, name, sizeof(name));
        struct stat st;
        if (!node || !sysname || stat(node, &st) < 0 || !S_ISCHR(st.st_mode)) {
            udev_device_unref(dev);
            continue;
        }
        struct bt_scanned *s = &out[count++];
        memset(s, 0, sizeof(*s));
        bt_copy_str(s->devnode, sizeof(s->devnode), node);
        bt_copy_str(s->sysname, sizeof(s->sysname), sysname);
        bt_copy_str(s->name, sizeof(s->name), name);
        s->rdev = st.st_rdev;
        s->dev = dev;
    }
    udev_enumerate_unref(en);
    return count;
}

static void bt_free_scanned(struct bt_scanned *scanned, int n)
{
    for (int i = 0; i < n; i++) {
        if (scanned[i].dev) udev_device_unref(scanned[i].dev);
        scanned[i].dev = NULL;
    }
}

static int bt_target_cmp(const void *a, const void *b)
{
    const struct bt_target *ta = a;
    const struct bt_target *tb = b;
    return strcmp(ta->devnode, tb->devnode);
}

static void bt_copy_targets(struct t2k_blocked_touch *bt,
                            const struct bt_target *src, int n)
{
    bt_destroy_context(bt);
    if (n < 0) n = 0;
    if (n > BT_MAX_TARGETS) n = BT_MAX_TARGETS;
    memset(bt->targets, 0, sizeof(bt->targets));
    for (int i = 0; i < n; i++) {
        bt->targets[i] = src[i];
        bt->targets[i].opened = false;
        bt->targets[i].grabbed = false;
        bt->targets[i].fd = -1;
        bt->targets[i].open_error = 0;
        memset(bt->targets[i].slots, 0, sizeof(bt->targets[i].slots));
    }
    bt->ntargets = n;
    bt->present = n;
    bt->grabbed = 0;
}

/* Build the target device list under the configured scope/output rules.
 * Returns 0 on success (n may be zero = waiting for hotplug), -1 on a
 * configuration/binding error.  Only touchscreens explicitly bound to the
 * overlay's output are grabbed when bindings are configured; unbound devices
 * remain with the desktop. */
static int bt_build_targets(struct t2k_blocked_touch *bt,
                            struct bt_target *out, int max, int *nout,
                            char *err, size_t errlen)
{
    *nout = 0;
    struct bt_scanned scanned[BT_MAX_SCANNED];
    memset(scanned, 0, sizeof(scanned));
    int ns = bt_enumerate_scanned(bt, scanned, BT_MAX_SCANNED);
    int rc = 0;

    int active_count = 0;
    for (int i = 0; i < bt->noutputs; i++)
        if (bt->outputs[i].active) active_count++;
    if (active_count == 0) {
        snprintf(err, errlen, "no active output for touch isolation");
        rc = -1;
        goto done;
    }

    const struct t2k_touch_output *overlay = NULL;
    if (bt->have_overlay_out) {
        overlay = bt_output_by_name(bt, bt->overlay_out.name);
        if (!overlay) {
            snprintf(err, errlen, "overlay output '%s' not found",
                     bt->overlay_out.name);
            rc = -1;
            goto done;
        }
    } else {
        for (int i = 0; i < bt->noutputs; i++) {
            if (bt->outputs[i].active && bt->outputs[i].focused) {
                overlay = &bt->outputs[i];
                break;
            }
        }
        if (!overlay) {
            for (int i = 0; i < bt->noutputs; i++) {
                if (bt->outputs[i].active) {
                    overlay = &bt->outputs[i];
                    break;
                }
            }
        }
    }
    if (!overlay || !overlay->active) {
        snprintf(err, errlen, "overlay output '%s' is not active",
                 bt->have_overlay_out ? bt->overlay_out.name : "(unknown)");
        rc = -1;
        goto done;
    }
    bt->overlay_out = *overlay;
    bt->have_overlay_out = true;

    if (bt->nbindings == 0) {
        if (active_count > 1) {
            snprintf(err, errlen,
                     "multiple active outputs; configure touchscreens[].device/output to bind each touchscreen to an output");
            rc = -1;
            goto done;
        }
        for (int i = 0; i < ns && *nout < max; i++) {
            struct bt_target *t = &out[(*nout)++];
            memset(t, 0, sizeof(*t));
            bt_copy_str(t->devnode, sizeof(t->devnode), scanned[i].devnode);
            bt_copy_str(t->sysname, sizeof(t->sysname), scanned[i].sysname);
            bt_copy_str(t->name, sizeof(t->name), scanned[i].name);
            t->rdev = scanned[i].rdev;
            t->out = *overlay;
            t->fd = -1;
        }
        goto sorted;
    }

    for (int i = 0; i < bt->nbindings; i++) {
        const struct t2k_touch_output *o =
            bt_output_by_name(bt, bt->bindings[i].output);
        if (!o) {
            snprintf(err, errlen, "touchscreens[%d]: output '%s' not found",
                     i, bt->bindings[i].output);
            rc = -1;
            goto done;
        }
        if (!o->active) {
            snprintf(err, errlen, "touchscreens[%d]: output '%s' is inactive",
                     i, bt->bindings[i].output);
            rc = -1;
            goto done;
        }
    }

    int match_count[T2K_MAX_TOUCHSCREEN_BINDINGS];
    memset(match_count, 0, sizeof(match_count));
    int match_idx[BT_MAX_SCANNED];
    bool any_binding_for_overlay = false;
    for (int j = 0; j < bt->nbindings; j++)
        if (strcmp(bt->bindings[j].output, overlay->name) == 0)
            any_binding_for_overlay = true;

    for (int i = 0; i < ns; i++) {
        match_idx[i] = -1;
        int matches = 0;
        for (int j = 0; j < bt->nbindings; j++) {
            if (bt_device_matches_binding(scanned[i].dev,
                                          bt->bindings[j].device)) {
                matches++;
                match_idx[i] = j;
                match_count[j]++;
            }
        }
        if (matches > 1) {
            snprintf(err, errlen,
                     "touchscreen %s (%s) matches multiple touchscreens entries; use a unique devnode or udev KEY=VALUE",
                     scanned[i].devnode, scanned[i].name);
            rc = -1;
            goto done;
        }
    }
    for (int j = 0; j < bt->nbindings; j++) {
        if (match_count[j] > 1) {
            snprintf(err, errlen,
                     "touchscreens[%d] device '%s' matches %d present touchscreens; use a unique devnode or udev KEY=VALUE",
                     j, bt->bindings[j].device, match_count[j]);
            rc = -1;
            goto done;
        }
    }
    if (active_count > 1 && !any_binding_for_overlay) {
        snprintf(err, errlen,
                 "multiple active outputs: no touchscreens binding targets overlay output '%s'; configure touchscreens[].device/output",
                 overlay->name);
        rc = -1;
        goto done;
    }

    for (int i = 0; i < ns && *nout < max; i++) {
        int j = match_idx[i];
        if (j < 0) continue;
        if (strcmp(bt->bindings[j].output, overlay->name) != 0) {
            /* Bound to another output: leave it entirely to the desktop so
             * touches on other windows/outputs are never hijacked. */
            continue;
        }
        struct bt_target *t = &out[(*nout)++];
        memset(t, 0, sizeof(*t));
        bt_copy_str(t->devnode, sizeof(t->devnode), scanned[i].devnode);
        bt_copy_str(t->sysname, sizeof(t->sysname), scanned[i].sysname);
        bt_copy_str(t->name, sizeof(t->name), scanned[i].name);
        t->rdev = scanned[i].rdev;
        t->out = *overlay;
        t->fd = -1;
    }

sorted:
    if (*nout > 1) qsort(out, (size_t)*nout, sizeof(*out), bt_target_cmp);
done:
    bt_free_scanned(scanned, ns);
    return rc;
}

static bool bt_output_equal(const struct t2k_touch_output *a,
                            const struct t2k_touch_output *b)
{
    return strcmp(a->name, b->name) == 0 &&
           a->x == b->x && a->y == b->y &&
           a->width == b->width && a->height == b->height &&
           fabs(a->scale - b->scale) < 0.0001 &&
           a->transform == b->transform && a->active == b->active;
}

static bool bt_same_targets(const struct bt_target *a, int na,
                            const struct bt_target *b, int nb)
{
    if (na != nb) return false;
    for (int i = 0; i < na; i++) {
        if (strcmp(a[i].devnode, b[i].devnode) != 0 ||
            strcmp(a[i].sysname, b[i].sysname) != 0 ||
            a[i].rdev != b[i].rdev ||
            !bt_output_equal(&a[i].out, &b[i].out))
            return false;
    }
    return true;
}

/* Try to open and EVIOCGRAB every present target through a libinput path
 * context.  A partial failure rolls back every acquired grab. */
static bool bt_rebuild_context(struct t2k_blocked_touch *bt)
{
    static const struct libinput_interface iface = {
        .open_restricted = bt_open_restricted,
        .close_restricted = bt_close_restricted,
    };
    bt_destroy_context(bt);
    bt->present = bt->ntargets;
    bt->grabbed = 0;
    if (bt->suspended) {
        bt_set_state(bt, T2K_TOUCH_ISO_SUSPENDED,
                     bt->suspend_reason[0] ? bt->suspend_reason :
                     "session locked or inactive");
        return false;
    }
    if (bt->ntargets == 0) {
        bt_set_state(bt, T2K_TOUCH_ISO_WAITING,
                     "waiting for target touchscreen hotplug");
        return false;
    }
    bt->input = libinput_path_create_context(&iface, bt);
    if (!bt->input) {
        bt_set_state(bt, T2K_TOUCH_ISO_DEGRADED,
                     "libinput path context creation failed");
        return false;
    }

    int fail_idx = -1;
    for (int i = 0; i < bt->ntargets; i++) {
        struct bt_target *t = &bt->targets[i];
        t->opened = false;
        t->grabbed = false;
        t->fd = -1;
        t->open_error = 0;
        memset(t->slots, 0, sizeof(t->slots));
        struct libinput_device *dev =
            libinput_path_add_device(bt->input, t->devnode);
        if (!dev) {
            fail_idx = i;
            break;
        }
    }

    bool libinput_dispatch_failed = false;
    bool removed_during_setup = false;
    if (fail_idx < 0) {
        if (libinput_dispatch(bt->input) < 0) {
            libinput_dispatch_failed = true;
        } else {
            for (int i = 0; i < bt->ntargets; i++) {
                struct bt_target *t = &bt->targets[i];
                if (!t->opened || !t->grabbed || t->fd < 0) {
                    fail_idx = i;
                    break;
                }
            }
            /* Drain initial DEVICE_ADDED events without injecting anything. */
            struct libinput_event *ev;
            while ((ev = libinput_get_event(bt->input))) {
                if (libinput_event_get_type(ev) == LIBINPUT_EVENT_DEVICE_REMOVED)
                    removed_during_setup = true;
                libinput_event_destroy(ev);
            }
        }
    }

    if (fail_idx >= 0 || libinput_dispatch_failed || removed_during_setup) {
        int opened_count = 0;
        for (int i = 0; i < bt->ntargets; i++)
            if (bt->targets[i].opened) opened_count++;
        char path[128] = "", name[128] = "";
        int hopen = 0;
        if (fail_idx >= 0 && fail_idx < bt->ntargets) {
            snprintf(path, sizeof(path), "%s", bt->targets[fail_idx].devnode);
            snprintf(name, sizeof(name), "%s", bt->targets[fail_idx].name);
            hopen = bt->targets[fail_idx].open_error;
        }
        char detail[768];
        if (libinput_dispatch_failed) {
            snprintf(detail, sizeof(detail),
                     "initial libinput dispatch failed while isolating %d touchscreen(s)",
                     bt->ntargets);
        } else if (removed_during_setup) {
            snprintf(detail, sizeof(detail),
                     "touchscreen removed during isolation setup; all grabs rolled back");
        } else if (hopen > 0) {
            snprintf(detail, sizeof(detail),
                     "cannot exclusively isolate %s (%s): %s%s",
                     path, name, strerror(hopen),
                     opened_count > 0 ? "; partial grabs rolled back" : "");
        } else {
            snprintf(detail, sizeof(detail),
                     "libinput rejected touchscreen %s (%s)%s",
                     path, name,
                     opened_count > 0 ? "; partial grabs rolled back" : "");
        }
        bt_destroy_context(bt);
        bt->present = bt->ntargets;
        bt->grabbed = 0;
        bt_set_state(bt, T2K_TOUCH_ISO_DEGRADED, detail);
        return false;
    }

    bt->grabbed = bt->ntargets;
    bt->present = bt->ntargets;
    bt_set_state(bt, T2K_TOUCH_ISO_ACTIVE, "");
    for (int i = 0; i < bt->ntargets; i++) {
        struct bt_target *t = &bt->targets[i];
        T2K_INFO("touch isolation: grabbed %s (%s) -> output %s rect=%d,%d %dx%d scale=%.2f transform=%d",
                 t->devnode, t->name, t->out.name,
                 t->out.x, t->out.y, t->out.width, t->out.height,
                 t->out.scale, t->out.transform);
    }
    return true;
}

static void bt_outputs_copy(struct t2k_blocked_touch *bt,
                            const struct t2k_touch_output *outputs, int n_outputs,
                            const struct t2k_touch_output *overlay_output)
{
    memset(bt->outputs, 0, sizeof(bt->outputs));
    bt->noutputs = n_outputs > BT_MAX_OUTPUTS ? BT_MAX_OUTPUTS : n_outputs;
    if (bt->noutputs < 0) bt->noutputs = 0;
    for (int i = 0; i < bt->noutputs; i++)
        bt->outputs[i] = outputs[i];
    if (overlay_output) {
        bt->overlay_out = *overlay_output;
        bt->have_overlay_out = true;
    }
}

static bool bt_outputs_changed(const struct t2k_blocked_touch *bt,
                               const struct t2k_touch_output *outputs, int n_outputs,
                               const struct t2k_touch_output *overlay_output)
{
    int n = n_outputs > BT_MAX_OUTPUTS ? BT_MAX_OUTPUTS : n_outputs;
    if (n < 0) n = 0;
    if (n != bt->noutputs) return true;
    for (int i = 0; i < n; i++)
        if (!bt_output_equal(&bt->outputs[i], &outputs[i])) return true;
    if (overlay_output) {
        if (!bt->have_overlay_out ||
            !bt_output_equal(&bt->overlay_out, overlay_output))
            return true;
    }
    return false;
}

bool t2k_blocked_touch_set_outputs(struct t2k_blocked_touch *bt,
                                   const struct t2k_touch_output *outputs,
                                   int n_outputs,
                                   const struct t2k_touch_output *overlay_output)
{
    if (!bt) return false;
    if (!bt_outputs_changed(bt, outputs, n_outputs, overlay_output)) return false;
    bt_outputs_copy(bt, outputs, n_outputs, overlay_output);
    bt->next_scan_ms = 0;
    bt->scan_pending = true;
    if (bt->state == T2K_TOUCH_ISO_ACTIVE) {
        bt_destroy_context(bt);
        bt->present = bt->ntargets;
        bt_set_state(bt, T2K_TOUCH_ISO_DEGRADED,
                     "display layout/output changed; re-verifying");
    }
    return true;
}

void t2k_blocked_touch_invalidate(struct t2k_blocked_touch *bt,
                                  const char *reason)
{
    if (!bt || bt->suspended || bt->state != T2K_TOUCH_ISO_ACTIVE) return;
    char detail[768];
    snprintf(detail, sizeof(detail), "%s; re-verifying",
             reason && *reason ? reason : "libinput context invalidated");
    bt_destroy_context(bt);
    bt->present = bt->ntargets;
    bt->grabbed = 0;
    bt->next_scan_ms = 0;
    bt->scan_pending = true;
    bt_set_state(bt, T2K_TOUCH_ISO_DEGRADED, detail);
}

void t2k_blocked_touch_set_suspended(struct t2k_blocked_touch *bt,
                                     bool suspended, const char *reason)
{
    if (!bt || bt->suspended == suspended) return;
    bt->suspended = suspended;
    if (suspended) {
        snprintf(bt->suspend_reason, sizeof(bt->suspend_reason), "%s",
                 reason && *reason ? reason : "session locked or inactive");
        bt_destroy_context(bt);
        bt->present = bt->ntargets;
        bt->grabbed = 0;
        bt->next_scan_ms = 0;
        bt_set_state(bt, T2K_TOUCH_ISO_SUSPENDED, bt->suspend_reason);
    } else {
        bt->suspend_reason[0] = '\0';
        bt->next_scan_ms = 0;
        bt->scan_pending = true;
        bt_set_state(bt, T2K_TOUCH_ISO_DEGRADED,
                     "resuming after session unlock/activate; re-verifying touchscreens");
        T2K_INFO("touch isolation: resuming, re-enumerating touchscreens");
    }
}

void t2k_blocked_touch_tick(struct t2k_blocked_touch *bt, uint64_t now_ms)
{
    if (!bt || bt->suspended) return;
    if (!bt->scan_pending) {
        if (bt->state == T2K_TOUCH_ISO_ACTIVE) {
            /* udev monitor events trigger immediate rescans; without a
             * monitor keep a slower safety poll so the input hot path is not
             * blocked by repeated udev enumeration. */
            if (bt->monitor) return;
            if (!bt->next_scan_ms || now_ms < bt->next_scan_ms) return;
        } else if (bt->next_scan_ms && now_ms < bt->next_scan_ms) {
            return;
        }
    }
    bt->scan_pending = false;
    bt->next_scan_ms = now_ms +
        (bt->state == T2K_TOUCH_ISO_ACTIVE && !bt->monitor
         ? 1500 : BT_SCAN_INTERVAL_MS);

    struct bt_target scanned[BT_MAX_TARGETS];
    memset(scanned, 0, sizeof(scanned));
    int n = 0;
    char err[768] = "";
    if (bt_build_targets(bt, scanned, BT_MAX_TARGETS, &n, err, sizeof(err)) < 0) {
        if (bt->state == T2K_TOUCH_ISO_ACTIVE) {
            bt_destroy_context(bt);
            bt->present = bt->ntargets;
            bt->grabbed = 0;
        }
        bt_set_state(bt, T2K_TOUCH_ISO_DEGRADED, err);
        return;
    }
    bool same = bt_same_targets(bt->targets, bt->ntargets, scanned, n);
    if (bt->state == T2K_TOUCH_ISO_ACTIVE) {
        if (!same) {
            /* Device hotplug/output change: drop grabs and let the caller
             * cancel touches/seal the hole before rebuilding on the next tick. */
            bt_copy_targets(bt, scanned, n);
            bt_set_state(bt, T2K_TOUCH_ISO_DEGRADED,
                         "touchscreen set changed; re-verifying");
            bt->next_scan_ms = now_ms + BT_REVERIFY_DELAY_MS;
        }
        return;
    }
    if (n == 0) {
        if (!same || bt->state != T2K_TOUCH_ISO_WAITING)
            bt_copy_targets(bt, scanned, n);
        bt_set_state(bt, T2K_TOUCH_ISO_WAITING,
                     "waiting for target touchscreen hotplug");
        return;
    }
    if (!same) bt_copy_targets(bt, scanned, n);
    bt_rebuild_context(bt);
}

int t2k_blocked_touch_open(struct t2k_blocked_touch **out,
                           const struct t2k_config *cfg,
                           const char *physical_seat,
                           const struct t2k_touch_output *outputs, int n_outputs,
                           const struct t2k_touch_output *overlay_output,
                           bool strict, const char *initial_pause_reason,
                           char *err, size_t errlen)
{
    if (err && errlen) err[0] = '\0';
    if (!out) return -1;
    *out = NULL;
    struct t2k_blocked_touch *bt = calloc(1, sizeof(*bt));
    if (!bt) {
        if (err && errlen) snprintf(err, errlen, "out of memory");
        return -1;
    }
    bt->strict = strict;
    bt->state = T2K_TOUCH_ISO_WAITING;
    bt->next_scan_ms = 0;
    snprintf(bt->physical_seat, sizeof(bt->physical_seat), "%s",
             physical_seat && *physical_seat ? physical_seat : "seat0");
    bt->udev = udev_new();
    if (!bt->udev) {
        if (err && errlen) snprintf(err, errlen, "udev context creation failed");
        free(bt);
        return -1;
    }
    bt->monitor = udev_monitor_new_from_netlink(bt->udev, "udev");
    if (bt->monitor) {
        udev_monitor_filter_add_match_subsystem_devtype(bt->monitor,
                                                        "input", NULL);
        if (udev_monitor_enable_receiving(bt->monitor) < 0) {
            udev_monitor_unref(bt->monitor);
            bt->monitor = NULL;
        }
    }
    if (cfg) {
        bt->nbindings = cfg->n_touchscreens;
        if (bt->nbindings > T2K_MAX_TOUCHSCREEN_BINDINGS)
            bt->nbindings = T2K_MAX_TOUCHSCREEN_BINDINGS;
        for (int i = 0; i < bt->nbindings; i++)
            bt->bindings[i] = cfg->touchscreens[i];
    }
    bt_outputs_copy(bt, outputs, n_outputs, overlay_output);
    if (initial_pause_reason) {
        /* Never take a touchscreen away from an already locked session. */
        t2k_blocked_touch_set_suspended(bt, true, initial_pause_reason);
        *out = bt;
        return 0;
    }

    struct bt_target scanned[BT_MAX_TARGETS];
    memset(scanned, 0, sizeof(scanned));
    int n = 0;
    char scan_err[768] = "";
    if (bt_build_targets(bt, scanned, BT_MAX_TARGETS, &n,
                         scan_err, sizeof(scan_err)) < 0) {
        if (err && errlen) snprintf(err, errlen, "%s", scan_err);
        bt_set_state(bt, T2K_TOUCH_ISO_FATAL, scan_err);
        if (strict)
            T2K_ERR("touch isolation configuration error: %s", scan_err);
        else
            T2K_WARN("touch isolation configuration error: %s", scan_err);
        t2k_blocked_touch_close(bt);
        return -1;
    }
    bt_copy_targets(bt, scanned, n);
    if (n == 0) {
        bt_set_state(bt, T2K_TOUCH_ISO_WAITING,
                     "waiting for target touchscreen hotplug");
        *out = bt;
        return 0;
    }
    if (!bt_rebuild_context(bt)) {
        char detail[768];
        snprintf(detail, sizeof(detail), "%s", bt->detail);
        if (err && errlen) snprintf(err, errlen, "%s", detail);
        bt_set_state(bt, T2K_TOUCH_ISO_FATAL, detail);
        if (strict)
            T2K_ERR("cannot activate mode-3 touch isolation: %s", detail);
        else
            T2K_WARN("touch isolation unavailable: %s", detail);
        t2k_blocked_touch_close(bt);
        return -1;
    }
    *out = bt;
    return 0;
}

void t2k_blocked_touch_close(struct t2k_blocked_touch *bt)
{
    if (!bt) return;
    bt_destroy_context(bt);
    if (bt->monitor) udev_monitor_unref(bt->monitor);
    if (bt->udev) udev_unref(bt->udev);
    free(bt);
}

enum t2k_touch_iso_state t2k_blocked_touch_state(
        const struct t2k_blocked_touch *bt)
{
    return bt ? bt->state : T2K_TOUCH_ISO_FATAL;
}

const char *t2k_blocked_touch_detail(const struct t2k_blocked_touch *bt)
{
    return bt ? bt->detail : "";
}

int t2k_blocked_touch_present(const struct t2k_blocked_touch *bt)
{
    return bt ? bt->present : 0;
}

int t2k_blocked_touch_grabbed(const struct t2k_blocked_touch *bt)
{
    return bt ? bt->grabbed : 0;
}

int t2k_blocked_touch_fd(const struct t2k_blocked_touch *bt)
{
    if (!bt || !bt->input || bt->state != T2K_TOUCH_ISO_ACTIVE ||
        bt->suspended)
        return -1;
    return libinput_get_fd(bt->input);
}

int t2k_blocked_touch_monitor_fd(const struct t2k_blocked_touch *bt)
{
    if (!bt || !bt->monitor) return -1;
    return udev_monitor_get_fd(bt->monitor);
}

void t2k_blocked_touch_monitor_notify(struct t2k_blocked_touch *bt)
{
    if (!bt || !bt->monitor) return;
    struct udev_device *dev;
    while ((dev = udev_monitor_receive_device(bt->monitor)) != NULL)
        udev_device_unref(dev);
    bt->scan_pending = true;
    bt->next_scan_ms = 0;
}

void t2k_touch_iso_map_point(int transform, double u, double v,
                             int out_x, int out_y, int out_w, int out_h,
                             int overlay_x, int overlay_y,
                             int overlay_w, int overlay_h,
                             double *local_x, double *local_y)
{
    if (u < 0.0) u = 0.0;
    if (u > 1.0) u = 1.0;
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    /* Matches wlroots apply_output_transform() in wlr_cursor.c for touch
     * events, using normalized native-orientation coordinates.  Sway's IPC
     * transform names are converted to the wl_output_transform enum before
     * this function; the Sway rect is already logical layout coordinates, so
     * output scale is reflected in its width/height. */
    double dx = u, dy = v;
    switch (transform) {
    case 0: /* WL_OUTPUT_TRANSFORM_NORMAL */
        dx = u;
        dy = v;
        break;
    case 1: /* WL_OUTPUT_TRANSFORM_90 */
        dx = 1.0 - v;
        dy = u;
        break;
    case 2: /* WL_OUTPUT_TRANSFORM_180 */
        dx = 1.0 - u;
        dy = 1.0 - v;
        break;
    case 3: /* WL_OUTPUT_TRANSFORM_270 */
        dx = v;
        dy = 1.0 - u;
        break;
    case 4: /* WL_OUTPUT_TRANSFORM_FLIPPED */
        dx = 1.0 - u;
        dy = v;
        break;
    case 5: /* WL_OUTPUT_TRANSFORM_FLIPPED_90 */
        dx = v;
        dy = u;
        break;
    case 6: /* WL_OUTPUT_TRANSFORM_FLIPPED_180 */
        dx = u;
        dy = 1.0 - v;
        break;
    case 7: /* WL_OUTPUT_TRANSFORM_FLIPPED_270 */
        dx = 1.0 - v;
        dy = 1.0 - u;
        break;
    default:
        dx = u;
        dy = v;
        break;
    }
    if (out_w <= 0) out_w = 1;
    if (out_h <= 0) out_h = 1;
    if (overlay_w <= 0) overlay_w = 1;
    if (overlay_h <= 0) overlay_h = 1;
    double layout_x = (double)out_x + dx * (double)out_w;
    double layout_y = (double)out_y + dy * (double)out_h;
    double lx = layout_x - (double)overlay_x;
    double ly = layout_y - (double)overlay_y;
    if (lx < 0.0) lx = 0.0;
    if (ly < 0.0) ly = 0.0;
    if (lx > (double)overlay_w - 1.0) lx = (double)overlay_w - 1.0;
    if (ly > (double)overlay_h - 1.0) ly = (double)overlay_h - 1.0;
    if (local_x) *local_x = lx;
    if (local_y) *local_y = ly;
}

bool t2k_blocked_touch_dispatch(struct t2k_blocked_touch *bt,
                                struct t2k_overlay *ov)
{
    if (!bt) return true;
    if (bt->suspended || bt->state != T2K_TOUCH_ISO_ACTIVE || !bt->input)
        return true;
    if (libinput_dispatch(bt->input) < 0) {
        bt_destroy_context(bt);
        bt->present = bt->ntargets;
        bt->grabbed = 0;
        bt->next_scan_ms = 0;
        bt->scan_pending = true;
        bt_set_state(bt, T2K_TOUCH_ISO_DEGRADED,
                     "libinput dispatch failed; re-verifying touchscreens");
        return false;
    }
    bool lost = false;
    char lost_dev[192] = "";
    struct libinput_event *event;
    while ((event = libinput_get_event(bt->input))) {
        enum libinput_event_type type = libinput_event_get_type(event);
        if (type == LIBINPUT_EVENT_DEVICE_REMOVED) {
            struct libinput_device *ldev = libinput_event_get_device(event);
            const char *sysname = ldev ? libinput_device_get_sysname(ldev) : NULL;
            const char *name = ldev ? libinput_device_get_name(ldev) : NULL;
            snprintf(lost_dev, sizeof(lost_dev), "%s (%s)",
                     sysname ? sysname : "touchscreen",
                     name ? name : "removed");
            lost = true;
        } else if (type == LIBINPUT_EVENT_TOUCH_DOWN ||
                   type == LIBINPUT_EVENT_TOUCH_MOTION ||
                   type == LIBINPUT_EVENT_TOUCH_UP) {
            if (lost) {
                libinput_event_destroy(event);
                continue;
            }
            struct libinput_device *ldev = libinput_event_get_device(event);
            const char *sysname = ldev ? libinput_device_get_sysname(ldev) : NULL;
            struct bt_target *t = bt_find_target_sysname(bt, sysname);
            if (!t) {
                libinput_event_destroy(event);
                continue;
            }
            struct libinput_event_touch *touch =
                libinput_event_get_touch_event(event);
            /* Wayland reconfiguration can be dispatched before input already
             * queued in the kernel. Do not resurrect that contact on resume. */
            if (type == LIBINPUT_EVENT_TOUCH_DOWN &&
                libinput_event_touch_get_time_usec(touch) <= ov->gate_discard_before_us) {
                libinput_event_destroy(event);
                continue;
            }
            int slot = libinput_event_touch_get_seat_slot(touch);
            if (slot < 0) slot = 0;
            if (slot >= BT_MAX_SLOTS) {
                libinput_event_destroy(event);
                continue;
            }
            int ti = (int)(t - bt->targets);
            int id = 0x10000 + ti * BT_MAX_SLOTS + slot;
            if (type == LIBINPUT_EVENT_TOUCH_UP) {
                if (t->slots[slot]) {
                    t2k_overlay_gate_touch_up(ov, id);
                    t->slots[slot] = false;
                }
            } else {
                double u = libinput_event_touch_get_x_transformed(touch, 1000000) / 1000000.0;
                double v = libinput_event_touch_get_y_transformed(touch, 1000000) / 1000000.0;
                int ovw = (ov->surface_w > 0) ? ov->surface_w
                         : (bt->have_overlay_out && bt->overlay_out.width > 0
                            ? bt->overlay_out.width : 1);
                int ovh = (ov->surface_h > 0) ? ov->surface_h
                         : (bt->have_overlay_out && bt->overlay_out.height > 0
                            ? bt->overlay_out.height : 1);
                int ovx = bt->have_overlay_out ? bt->overlay_out.x : 0;
                int ovy = bt->have_overlay_out ? bt->overlay_out.y : 0;
                double lx = 0, ly = 0;
                t2k_touch_iso_map_point(t->out.transform, u, v,
                                        t->out.x, t->out.y,
                                        t->out.width, t->out.height,
                                        ovx, ovy, ovw, ovh, &lx, &ly);
                double nx = (ov->width > 0 && ovw > 0)
                    ? lx * (double)ov->width / (double)ovw : lx;
                double ny = (ov->height > 0 && ovh > 0)
                    ? ly * (double)ov->height / (double)ovh : ly;
                if (type == LIBINPUT_EVENT_TOUCH_DOWN) {
                    if (t->slots[slot])
                        t2k_overlay_gate_touch_move(ov, id, nx, ny);
                    else {
                        t2k_overlay_gate_touch_down(ov, id, nx, ny);
                        t->slots[slot] = true;
                    }
                } else if (t->slots[slot]) {
                    t2k_overlay_gate_touch_move(ov, id, nx, ny);
                }
            }
        } else if (type == LIBINPUT_EVENT_TOUCH_CANCEL) {
            t2k_overlay_gate_touch_cancel(ov);
            for (int i = 0; i < bt->ntargets; i++)
                memset(bt->targets[i].slots, 0, sizeof(bt->targets[i].slots));
        } else if (type == LIBINPUT_EVENT_TOUCH_FRAME) {
            t2k_overlay_gate_touch_frame(ov);
        }
        libinput_event_destroy(event);
    }
    if (lost) {
        char detail[768];
        snprintf(detail, sizeof(detail),
                 "touchscreen removed (%s); re-verifying, injection stopped",
                 lost_dev[0] ? lost_dev : "device");
        bt_destroy_context(bt);
        bt->present = bt->ntargets;
        bt->grabbed = 0;
        bt->next_scan_ms = 0;
        bt->scan_pending = true;
        bt_set_state(bt, T2K_TOUCH_ISO_DEGRADED, detail);
        return false;
    }
    return true;
}
