/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "output.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int rec_emit(struct t2k_outputs *o, int dev, int type, int code, int value)
{
    if (o->nrec < T2K_MAX_REC) {
        struct t2k_out_rec *r = &o->rec[o->nrec++];
        r->ts_ms = t2k_mono_ms();
        r->dev = dev;
        r->type = type;
        r->code = code;
        r->value = value;
    }
    return 0;
}

static void dev_emit(struct t2k_outputs *o, int dev, int type, int code, int value)
{
    if (o->record_only) {
        rec_emit(o, dev, type, code, value);
        return;
    }
    int fd = (dev == 0) ? o->kbd_fd : o->pad_fd;
    if (fd < 0) return;
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = (uint16_t)type;
    ev.code = (uint16_t)code;
    ev.value = value;
    size_t left = sizeof(ev);
    const char *p = (const char *)&ev;
    while (left > 0) {
        ssize_t n = write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            o->errors++;
            break;
        }
        if (n == 0) break;
        p += n;
        left -= (size_t)n;
    }
}

static void dev_sync(struct t2k_outputs *o, int dev)
{
    dev_emit(o, dev, EV_SYN, SYN_REPORT, 0);
}

static void mouse_send(struct t2k_outputs *o, int button, int value)
{
    if (o->record_only) {
        rec_emit(o, 2, EV_KEY, button, value);
        return;
    }
    if (!o->worker) return;
    struct te_msg m = t2k_te_msg(TE_MSG_MOUSE_BUTTON);
    m.x = button;
    m.value = value;
    if (t2k_worker_send(o->worker, &m) < 0) o->errors++;
}

static int mouse_idx(int button)
{
    if (button == BTN_LEFT) return 0;
    if (button == BTN_RIGHT) return 1;
    if (button == BTN_MIDDLE) return 2;
    return -1;
}

static int open_keyboard(struct t2k_outputs *o, char *err, size_t errlen)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (err) snprintf(err, errlen, "cannot open /dev/uinput for keyboard: %s", strerror(errno));
        return -1;
    }
    if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 || ioctl(fd, UI_SET_EVBIT, EV_SYN) < 0) {
        if (err) snprintf(err, errlen, "UI_SET_EVBIT keyboard: %s", strerror(errno));
        close(fd);
        return -1;
    }
    for (char c = 'a'; c <= 'z'; c++) {
        char s[2] = { c, 0 };
        int code = semantics_keycode(s);
        if (code >= 0) ioctl(fd, UI_SET_KEYBIT, code);
    }
    for (char c = '0'; c <= '9'; c++) {
        char s[2] = { c, 0 };
        int code = semantics_keycode(s);
        if (code >= 0) ioctl(fd, UI_SET_KEYBIT, code);
    }
    static const char *names[] = {
        "space", "escape", "enter", "tab", "backspace", "delete", "insert",
        "home", "end", "pageup", "pagedown", "up", "down", "left", "right",
        "left_shift", "right_shift", "left_ctrl", "right_ctrl", "left_alt", "right_alt",
        "left_meta", "right_meta", "minus", "equal", "comma", "period", "slash",
        "semicolon", "apostrophe", "grave", "leftbrace", "rightbrace", "backslash",
        "f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9", "f10", "f11", "f12"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        int code = semantics_keycode(names[i]);
        if (code >= 0) ioctl(fd, UI_SET_KEYBIT, code);
    }
    struct uinput_setup us;
    memset(&us, 0, sizeof(us));
    snprintf(us.name, sizeof(us.name), "touch2key Virtual Keyboard");
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x1209;
    us.id.product = 0x0001;
    us.id.version = 1;
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        if (err) snprintf(err, errlen, "uinput keyboard create: %s", strerror(errno));
        close(fd);
        return -1;
    }
    o->kbd_fd = fd;
    return 0;
}

static int open_gamepad(struct t2k_outputs *o, char *err, size_t errlen)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (err) snprintf(err, errlen, "cannot open /dev/uinput for gamepad: %s", strerror(errno));
        return -1;
    }
    if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_ABS) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_SYN) < 0) {
        if (err) snprintf(err, errlen, "UI_SET_EVBIT gamepad: %s", strerror(errno));
        close(fd);
        return -1;
    }
    int keys[] = { BTN_SOUTH, BTN_EAST, BTN_WEST, BTN_NORTH,
                   BTN_TL, BTN_TR, BTN_SELECT, BTN_START, BTN_MODE,
                   BTN_THUMBL, BTN_THUMBR };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (ioctl(fd, UI_SET_KEYBIT, keys[i]) < 0) {
            if (err) snprintf(err, errlen, "UI_SET_KEYBIT gamepad: %s", strerror(errno));
            close(fd);
            return -1;
        }
    }
    struct { int code, min, max; } axes[] = {
        { ABS_X, -32768, 32767 }, { ABS_Y, -32768, 32767 },
        { ABS_RX, -32768, 32767 }, { ABS_RY, -32768, 32767 },
        { ABS_Z, 0, 255 }, { ABS_RZ, 0, 255 },
        { ABS_HAT0X, -1, 1 }, { ABS_HAT0Y, -1, 1 },
    };
    for (size_t i = 0; i < sizeof(axes) / sizeof(axes[0]); i++) {
        if (ioctl(fd, UI_SET_ABSBIT, axes[i].code) < 0) {
            if (err) snprintf(err, errlen, "UI_SET_ABSBIT gamepad: %s", strerror(errno));
            close(fd);
            return -1;
        }
        struct uinput_abs_setup as;
        memset(&as, 0, sizeof(as));
        as.code = (uint16_t)axes[i].code;
        as.absinfo.minimum = axes[i].min;
        as.absinfo.maximum = axes[i].max;
        if (ioctl(fd, UI_ABS_SETUP, &as) < 0) {
            if (err) snprintf(err, errlen, "UI_ABS_SETUP gamepad: %s", strerror(errno));
            close(fd);
            return -1;
        }
    }
    struct uinput_setup us;
    memset(&us, 0, sizeof(us));
    snprintf(us.name, sizeof(us.name), "Microsoft X-Box 360 pad");
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x045e;
    us.id.product = 0x028e;
    us.id.version = 0x0114;
    us.ff_effects_max = 0;
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        if (err) snprintf(err, errlen, "uinput gamepad create: %s", strerror(errno));
        close(fd);
        return -1;
    }
    o->pad_fd = fd;
    return 0;
}

int t2k_outputs_open(struct t2k_outputs *o, struct t2k_worker *worker,
                     bool record_only, char *err, size_t errlen)
{
    memset(o, 0, sizeof(*o));
    o->kbd_fd = o->pad_fd = -1;
    o->worker = worker;
    o->record_only = record_only;
    if (err && errlen) err[0] = '\0';
    if (record_only) {
        o->opened = true;
        return 0;
    }
    if (open_keyboard(o, err, errlen) < 0) return -1;
    if (open_gamepad(o, err, errlen) < 0) {
        ioctl(o->kbd_fd, UI_DEV_DESTROY);
        close(o->kbd_fd);
        o->kbd_fd = -1;
        return -1;
    }
    /* Emit explicit neutral state once. */
    int neutral_axes[] = { ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y };
    for (size_t i = 0; i < sizeof(neutral_axes) / sizeof(neutral_axes[0]); i++)
        dev_emit(o, 1, EV_ABS, neutral_axes[i], 0);
    dev_sync(o, 1);
    o->opened = true;
    return 0;
}

void t2k_outputs_close(struct t2k_outputs *o)
{
    if (!o->opened) return;
    if (!o->record_only) {
        if (o->kbd_fd >= 0) {
            ioctl(o->kbd_fd, UI_DEV_DESTROY);
            close(o->kbd_fd);
            o->kbd_fd = -1;
        }
        if (o->pad_fd >= 0) {
            ioctl(o->pad_fd, UI_DEV_DESTROY);
            close(o->pad_fd);
            o->pad_fd = -1;
        }
    }
    o->opened = false;
}

static void update_hat(struct t2k_outputs *o)
{
    int x = o->analog_dpad_x + o->hat_count[3] - o->hat_count[2];
    int y = o->analog_dpad_y + o->hat_count[1] - o->hat_count[0];
    if (x < -1) x = -1;
    if (x > 1) x = 1;
    if (y < -1) y = -1;
    if (y > 1) y = 1;
    int changed = 0;
    if (x != o->hat_x) {
        o->hat_x = x;
        dev_emit(o, 1, EV_ABS, ABS_HAT0X, x);
        changed = 1;
    }
    if (y != o->hat_y) {
        o->hat_y = y;
        dev_emit(o, 1, EV_ABS, ABS_HAT0Y, y);
        changed = 1;
    }
    if (changed) dev_sync(o, 1);
}

void t2k_outputs_key_press(struct t2k_outputs *o, int keycode)
{
    if (keycode < 0 || keycode >= KEY_CNT) return;
    if (o->key_ref[keycode]++ == 0) {
        dev_emit(o, 0, EV_KEY, keycode, 1);
        dev_sync(o, 0);
    }
}

void t2k_outputs_key_release(struct t2k_outputs *o, int keycode)
{
    if (keycode < 0 || keycode >= KEY_CNT) return;
    if (o->key_ref[keycode] <= 0) return;
    if (--o->key_ref[keycode] == 0) {
        dev_emit(o, 0, EV_KEY, keycode, 0);
        dev_sync(o, 0);
    }
}

void t2k_outputs_acquire(struct t2k_outputs *o, const struct action_spec *a)
{
    switch (a->kind) {
    case ACT_KEY:
        t2k_outputs_key_press(o, a->key_code);
        break;
    case ACT_PAD_KEY:
        if (a->key_code >= 0 && a->key_code < KEY_CNT) {
            if (o->pad_key_ref[a->key_code]++ == 0) {
                dev_emit(o, 1, EV_KEY, a->key_code, 1);
                dev_sync(o, 1);
            }
        }
        break;
    case ACT_TRIGGER: {
        int ti = (a->axis_code == ABS_RZ) ? 1 : 0;
        if (o->trigger_ref[ti]++ == 0) {
            dev_emit(o, 1, EV_ABS, a->axis_code, 255);
            dev_sync(o, 1);
        }
        break;
    }
    case ACT_HAT_DIR: {
        int hi = 0;
        if (a->axis_code == ABS_HAT0Y) hi = (a->hat_val < 0) ? 0 : 1;
        else hi = (a->hat_val < 0) ? 2 : 3;
        o->hat_count[hi]++;
        update_hat(o);
        break;
    }
    case ACT_MOUSE_BTN: {
        int mi = mouse_idx(a->mouse_button);
        if (mi >= 0) {
            if (o->mouse_ref[mi]++ == 0) mouse_send(o, a->mouse_button, 1);
        }
        break;
    }
    default:
        break;
    }
}

void t2k_outputs_release(struct t2k_outputs *o, const struct action_spec *a)
{
    switch (a->kind) {
    case ACT_KEY:
        t2k_outputs_key_release(o, a->key_code);
        break;
    case ACT_PAD_KEY:
        if (a->key_code >= 0 && a->key_code < KEY_CNT && o->pad_key_ref[a->key_code] > 0) {
            if (--o->pad_key_ref[a->key_code] == 0) {
                dev_emit(o, 1, EV_KEY, a->key_code, 0);
                dev_sync(o, 1);
            }
        }
        break;
    case ACT_TRIGGER: {
        int ti = (a->axis_code == ABS_RZ) ? 1 : 0;
        if (o->trigger_ref[ti] > 0) {
            if (--o->trigger_ref[ti] == 0) {
                dev_emit(o, 1, EV_ABS, a->axis_code, 0);
                dev_sync(o, 1);
            }
        }
        break;
    }
    case ACT_HAT_DIR: {
        int hi = 0;
        if (a->axis_code == ABS_HAT0Y) hi = (a->hat_val < 0) ? 0 : 1;
        else hi = (a->hat_val < 0) ? 2 : 3;
        if (o->hat_count[hi] > 0) o->hat_count[hi]--;
        update_hat(o);
        break;
    }
    case ACT_MOUSE_BTN: {
        int mi = mouse_idx(a->mouse_button);
        if (mi >= 0 && o->mouse_ref[mi] > 0) {
            if (--o->mouse_ref[mi] == 0) mouse_send(o, a->mouse_button, 0);
        }
        break;
    }
    default:
        break;
    }
}

void t2k_outputs_set_joystick(struct t2k_outputs *o, const struct action_spec *a, int x, int y)
{
    if (x < -32768) x = -32768;
    if (x > 32767) x = 32767;
    if (y < -32768) y = -32768;
    if (y > 32767) y = 32767;
    int changed = 0;
    if (a->joy_axis_x == ABS_X) {
        if (x != o->joy_x) { o->joy_x = x; dev_emit(o, 1, EV_ABS, ABS_X, x); changed = 1; }
        if (y != o->joy_y) { o->joy_y = y; dev_emit(o, 1, EV_ABS, ABS_Y, y); changed = 1; }
    } else {
        if (x != o->joy_rx) { o->joy_rx = x; dev_emit(o, 1, EV_ABS, ABS_RX, x); changed = 1; }
        if (y != o->joy_ry) { o->joy_ry = y; dev_emit(o, 1, EV_ABS, ABS_RY, y); changed = 1; }
    }
    if (changed) dev_sync(o, 1);
}

void t2k_outputs_set_analog_dpad(struct t2k_outputs *o, int dx, int dy)
{
    dx = dx < -1 ? -1 : (dx > 1 ? 1 : dx);
    dy = dy < -1 ? -1 : (dy > 1 ? 1 : dy);
    if (dx == o->analog_dpad_x && dy == o->analog_dpad_y) return;
    o->analog_dpad_x = dx;
    o->analog_dpad_y = dy;
    update_hat(o);
}

void t2k_outputs_release_all(struct t2k_outputs *o)
{
    int kbd_changed = 0;
    for (int code = 0; code < KEY_CNT; code++) {
        if (o->key_ref[code] > 0) {
            o->key_ref[code] = 0;
            dev_emit(o, 0, EV_KEY, code, 0);
            kbd_changed = 1;
        }
    }
    if (kbd_changed) dev_sync(o, 0);
    int pad_changed = 0;
    for (int code = 0; code < KEY_CNT; code++) {
        if (o->pad_key_ref[code] > 0) {
            o->pad_key_ref[code] = 0;
            dev_emit(o, 1, EV_KEY, code, 0);
            pad_changed = 1;
        }
    }
    for (int i = 0; i < 2; i++) {
        if (o->trigger_ref[i] > 0) {
            o->trigger_ref[i] = 0;
            dev_emit(o, 1, EV_ABS, i == 0 ? ABS_Z : ABS_RZ, 0);
            pad_changed = 1;
        }
    }
    if (o->joy_x != 0) { o->joy_x = 0; dev_emit(o, 1, EV_ABS, ABS_X, 0); pad_changed = 1; }
    if (o->joy_y != 0) { o->joy_y = 0; dev_emit(o, 1, EV_ABS, ABS_Y, 0); pad_changed = 1; }
    if (o->joy_rx != 0) { o->joy_rx = 0; dev_emit(o, 1, EV_ABS, ABS_RX, 0); pad_changed = 1; }
    if (o->joy_ry != 0) { o->joy_ry = 0; dev_emit(o, 1, EV_ABS, ABS_RY, 0); pad_changed = 1; }
    for (int i = 0; i < 4; i++) o->hat_count[i] = 0;
    o->analog_dpad_x = o->analog_dpad_y = 0;
    if (o->hat_x != 0) { o->hat_x = 0; dev_emit(o, 1, EV_ABS, ABS_HAT0X, 0); pad_changed = 1; }
    if (o->hat_y != 0) { o->hat_y = 0; dev_emit(o, 1, EV_ABS, ABS_HAT0Y, 0); pad_changed = 1; }
    if (pad_changed) dev_sync(o, 1);
    int buttons[3] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
    for (int i = 0; i < 3; i++) {
        if (o->mouse_ref[i] > 0) {
            o->mouse_ref[i] = 0;
            mouse_send(o, buttons[i], 0);
        }
    }
}

int t2k_outputs_rec_count(const struct t2k_outputs *o)
{
    return o->nrec;
}

void t2k_outputs_rec_clear(struct t2k_outputs *o)
{
    o->nrec = 0;
}
