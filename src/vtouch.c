/* Virtual touchscreen for Sway touchscreen-mode passthrough.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#define _GNU_SOURCE
#include "vtouch.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define VTOUCH_MAX 32767

static void emit(int fd, int type, int code, int val)
{
    if (fd < 0) return;
    struct input_event ie;
    memset(&ie, 0, sizeof(ie));
    ie.type = (uint16_t)type;
    ie.code = (uint16_t)code;
    ie.value = val;
    ssize_t n = write(fd, &ie, sizeof(ie));
    (void)n;
}

static void abs_setup(int fd, int code, int min, int max)
{
    ioctl(fd, UI_SET_ABSBIT, code);
    struct uinput_abs_setup as;
    memset(&as, 0, sizeof(as));
    as.code = (uint16_t)code;
    as.absinfo.minimum = min;
    as.absinfo.maximum = max;
    ioctl(fd, UI_ABS_SETUP, &as);
}

int t2k_vtouch_open(struct t2k_vtouch *v, char *err, size_t errlen)
{
    memset(v, 0, sizeof(*v));
    v->fd = -1;
    v->next_tid = 1;
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (err && errlen)
            t2k_format_uinput_open_error(err, errlen, "open /dev/uinput", errno);
        return -1;
    }
    if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_ABS) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_SYN) < 0 ||
        ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH) < 0) {
        if (err && errlen) snprintf(err, errlen, "uinput vtouch bits: %s", strerror(errno));
        close(fd);
        return -1;
    }
    abs_setup(fd, ABS_X, 0, VTOUCH_MAX);
    abs_setup(fd, ABS_Y, 0, VTOUCH_MAX);
    abs_setup(fd, ABS_MT_SLOT, 0, T2K_VTOUCH_MAX_SLOTS - 1);
    abs_setup(fd, ABS_MT_TRACKING_ID, 0, 65535);
    abs_setup(fd, ABS_MT_POSITION_X, 0, VTOUCH_MAX);
    abs_setup(fd, ABS_MT_POSITION_Y, 0, VTOUCH_MAX);
    ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);
    struct uinput_setup us;
    memset(&us, 0, sizeof(us));
    snprintf(us.name, sizeof(us.name), "%s", T2K_VTOUCH_NAME);
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x1209;
    us.id.product = 0x0002;
    us.id.version = 1;
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        if (err && errlen) snprintf(err, errlen, "vtouch create: %s", strerror(errno));
        close(fd);
        return -1;
    }
    v->fd = fd;
    return 0;
}

static int norm_coord(double n)
{
    if (n < 0.0) n = 0.0;
    if (n > 1.0) n = 1.0;
    int v = (int)(n * (double)VTOUCH_MAX + 0.5);
    if (v < 0) v = 0;
    if (v > VTOUCH_MAX) v = VTOUCH_MAX;
    return v;
}

void t2k_vtouch_down(struct t2k_vtouch *v, int slot, double nx, double ny)
{
    if (!v || v->fd < 0 || slot < 0 || slot >= T2K_VTOUCH_MAX_SLOTS || v->slot_active[slot])
        return;
    int x = norm_coord(nx), y = norm_coord(ny);
    if (v->active_count == 0) emit(v->fd, EV_KEY, BTN_TOUCH, 1);
    emit(v->fd, EV_ABS, ABS_MT_SLOT, slot);
    emit(v->fd, EV_ABS, ABS_MT_TRACKING_ID, v->next_tid++);
    emit(v->fd, EV_ABS, ABS_MT_POSITION_X, x);
    emit(v->fd, EV_ABS, ABS_MT_POSITION_Y, y);
    emit(v->fd, EV_SYN, SYN_REPORT, 0);
    v->slot_active[slot] = true;
    v->active_count++;
}

void t2k_vtouch_move(struct t2k_vtouch *v, int slot, double nx, double ny)
{
    if (!v || v->fd < 0 || slot < 0 || slot >= T2K_VTOUCH_MAX_SLOTS || !v->slot_active[slot])
        return;
    emit(v->fd, EV_ABS, ABS_MT_SLOT, slot);
    emit(v->fd, EV_ABS, ABS_MT_POSITION_X, norm_coord(nx));
    emit(v->fd, EV_ABS, ABS_MT_POSITION_Y, norm_coord(ny));
    emit(v->fd, EV_SYN, SYN_REPORT, 0);
}

void t2k_vtouch_up(struct t2k_vtouch *v, int slot)
{
    if (!v || v->fd < 0 || slot < 0 || slot >= T2K_VTOUCH_MAX_SLOTS || !v->slot_active[slot])
        return;
    emit(v->fd, EV_ABS, ABS_MT_SLOT, slot);
    emit(v->fd, EV_ABS, ABS_MT_TRACKING_ID, -1);
    if (v->active_count == 1) emit(v->fd, EV_KEY, BTN_TOUCH, 0);
    emit(v->fd, EV_SYN, SYN_REPORT, 0);
    v->slot_active[slot] = false;
    if (v->active_count > 0) v->active_count--;
}

void t2k_vtouch_release_all(struct t2k_vtouch *v)
{
    if (!v || v->fd < 0) return;
    for (int i = 0; i < T2K_VTOUCH_MAX_SLOTS; i++) {
        if (v->slot_active[i]) t2k_vtouch_up(v, i);
    }
}

void t2k_vtouch_close(struct t2k_vtouch *v)
{
    if (!v) return;
    if (v->fd >= 0) {
        t2k_vtouch_release_all(v);
        ioctl(v->fd, UI_DEV_DESTROY);
        close(v->fd);
    }
    memset(v, 0, sizeof(*v));
    v->fd = -1;
}
