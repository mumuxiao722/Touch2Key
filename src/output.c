/* Virtual keyboard/gamepad outputs, USBIP helper backends, reference counting.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#define _GNU_SOURCE
#include "output.h"
#include "haptic.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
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

static int pad_dev_index(int pi)
{
    if (pi <= 0) return 1;
    return 3 + (pi - 1);
}

static void write_ev(int fd, int type, int code, int value)
{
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
            break;
        }
        if (n == 0) break;
        p += n;
        left -= (size_t)n;
    }
}

static void pad_emit_event(struct t2k_outputs *o, struct t2k_pad_output *pad,
                           int pi, int type, int code, int value)
{
    /* SDL/Steam's Linux evdev mapping for Xbox controllers expects the X
     * face button on BTN_X (BTN_NORTH / 0x133) and Y on BTN_Y
     * (BTN_WEST / 0x134). Our layout semantics are positional (west=Xbox X,
     * north=Xbox Y), so swap them only for the Xbox uinput backend. USBIP
     * profiles encode positional bits directly in their own reports. */
    if (type == EV_KEY && pad->backend == T2K_PAD_BACKEND_UINPUT &&
        strcmp(pad->type, "xbox") == 0) {
        if (code == BTN_WEST) code = BTN_NORTH;
        else if (code == BTN_NORTH) code = BTN_WEST;
    }
    if (o->record_only) {
        rec_emit(o, pad_dev_index(pi), type, code, value);
        return;
    }
    if (pad->backend == T2K_PAD_BACKEND_UINPUT && pad->pad_fd >= 0)
        write_ev(pad->pad_fd, type, code, value);
}

static void pad_emit_sync(struct t2k_outputs *o, struct t2k_pad_output *pad,
                          int pi)
{
    pad_emit_event(o, pad, pi, EV_SYN, SYN_REPORT, 0);
}

static uint32_t button_bit_for_code(int code)
{
    switch (code) {
    case BTN_SOUTH: return T2K_PAD_BTN_SOUTH;
    case BTN_EAST: return T2K_PAD_BTN_EAST;
    case BTN_WEST: return T2K_PAD_BTN_WEST;
    case BTN_NORTH: return T2K_PAD_BTN_NORTH;
    case BTN_TL: return T2K_PAD_BTN_LB;
    case BTN_TR: return T2K_PAD_BTN_RB;
    case BTN_TL2: return T2K_PAD_BTN_LT;
    case BTN_TR2: return T2K_PAD_BTN_RT;
    case BTN_SELECT:
    case BTN_BACK: return T2K_PAD_BTN_BACK;
    case BTN_START: return T2K_PAD_BTN_START;
    case BTN_MODE: return T2K_PAD_BTN_GUIDE;
    case BTN_THUMBL: return T2K_PAD_BTN_L3;
    case BTN_THUMBR: return T2K_PAD_BTN_R3;
    case BTN_TOUCH: return T2K_PAD_BTN_TOUCHPAD;
    case KEY_MICMUTE: return T2K_PAD_BTN_MISC1;
    default: return 0;
    }
}

static uint8_t pad_calc_hat(const struct t2k_pad_output *pad)
{
    int x = pad->hat_x;
    int y = pad->hat_y;
    if (x == 0 && y == 0) return T2K_USBIP_HAT_NONE;
    if (y < 0) return x < 0 ? 7 : (x > 0 ? 1 : 0);
    if (y > 0) return x < 0 ? 5 : (x > 0 ? 3 : 4);
    return x < 0 ? 6 : 2;
}

static void pad_send_usbip(struct t2k_outputs *o, struct t2k_pad_output *pad)
{
    pad->usb_state.buttons = pad->usb_buttons;
    pad->usb_state.lt = pad->trigger_ref[0] > 0 ? 255 : 0;
    pad->usb_state.rt = pad->trigger_ref[1] > 0 ? 255 : 0;
    pad->usb_state.lx = (int16_t)pad->joy_x;
    pad->usb_state.ly = (int16_t)pad->joy_y;
    pad->usb_state.rx = (int16_t)pad->joy_rx;
    pad->usb_state.ry = (int16_t)pad->joy_ry;
    pad->usb_state.hat = pad_calc_hat(pad);
    pad->usb_state.reserved = 0;
    if (pad->backend == T2K_PAD_BACKEND_USBIP && !o->record_only && pad->helper_w >= 0) {
        if (t2k_usbip_send_state(pad->helper_w, &pad->usb_state) != 0)
            o->errors++;
    }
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
        if (err) t2k_format_uinput_open_error(err, errlen,
                                              "cannot open /dev/uinput for keyboard",
                                              errno);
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

static int open_gamepad_uinput(int *out_fd, char *err, size_t errlen)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (err) t2k_format_uinput_open_error(err, errlen,
                                              "cannot open /dev/uinput for gamepad",
                                              errno);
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
    int neutral_axes[] = { ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y };
    for (size_t i = 0; i < sizeof(neutral_axes) / sizeof(neutral_axes[0]); i++)
        write_ev(fd, EV_ABS, neutral_axes[i], 0);
    write_ev(fd, EV_SYN, SYN_REPORT, 0);
    *out_fd = fd;
    return 0;
}

static struct t2k_pad_output *pad_for_action(struct t2k_outputs *o,
                                             const struct action_spec *a,
                                             int *pi_out)
{
    if (!o || o->n_pads <= 0) return NULL;
    int pi = 0;
    if (a && a->pad_index >= 0 && a->pad_index < o->n_pads) pi = a->pad_index;
    if (pi_out) *pi_out = pi;
    return &o->pads[pi];
}

static void cleanup_open_pads(struct t2k_outputs *o)
{
    for (int i = 0; i < o->n_pads; i++) {
        struct t2k_pad_output *p = &o->pads[i];
        if (p->backend == T2K_PAD_BACKEND_UINPUT && p->pad_fd >= 0) {
            ioctl(p->pad_fd, UI_DEV_DESTROY);
            close(p->pad_fd);
            p->pad_fd = -1;
        } else if (p->backend == T2K_PAD_BACKEND_USBIP) {
            t2k_usbip_stop(&p->helper_pid, &p->helper_w, &p->helper_r, &p->vhci_port);
            p->helper_pid = -1;
        }
    }
    o->pad_fd = -1;
}

int t2k_outputs_open_cfg(struct t2k_outputs *o, const struct t2k_config *cfg,
                         struct t2k_worker *worker, bool record_only,
                         char *err, size_t errlen)
{
    memset(o, 0, sizeof(*o));
    o->kbd_fd = o->pad_fd = -1;
    o->worker = worker;
    o->cfg = cfg;
    o->record_only = record_only;
    if (err && errlen) err[0] = '\0';

    /* Collect gamepad controller configurations in slot order. */
    struct {
        int pi;
        const char *type;
        const char *backend;
    } padcfg[T2K_MAX_GAMEPADS];
    int npads = 0;
    if (cfg) {
        int next = 0;
        for (int i = 0; i < cfg->n_controllers; i++) {
            const struct t2k_controller_cfg *c = &cfg->controllers[i];
            if (c->kind != DEV_PAD) continue;
            int pi = c->pad_index >= 0 ? c->pad_index : next;
            if (pi >= T2K_MAX_GAMEPADS) pi = next;
            if (pi >= T2K_MAX_GAMEPADS) break;
            padcfg[npads].pi = pi;
            padcfg[npads].type = c->type;
            padcfg[npads].backend = c->backend;
            npads++;
            next = pi + 1;
        }
    } else {
        padcfg[0].pi = 0;
        padcfg[0].type = "xbox";
        padcfg[0].backend = "uinput";
        npads = 1;
    }
    int max_pi = -1;
    for (int i = 0; i < npads; i++)
        if (padcfg[i].pi > max_pi) max_pi = padcfg[i].pi;
    o->n_pads = max_pi + 1;
    for (int i = 0; i < o->n_pads; i++) {
        o->pads[i].pad_fd = -1;
        o->pads[i].helper_pid = -1;
        o->pads[i].helper_w = o->pads[i].helper_r = -1;
        o->pads[i].vhci_port = -1;
        o->pads[i].usb_state.hat = T2K_USBIP_HAT_NONE;
    }

    if (record_only) {
        for (int i = 0; i < npads; i++) {
            int pi = padcfg[i].pi;
            struct t2k_pad_output *p = &o->pads[pi];
            snprintf(p->type, sizeof(p->type), "%s", padcfg[i].type ? padcfg[i].type : "xbox");
            snprintf(p->backend_name, sizeof(p->backend_name), "%s", padcfg[i].backend ? padcfg[i].backend : "uinput");
            p->backend = (strcmp(p->backend_name, "usbip") == 0)
                ? T2K_PAD_BACKEND_USBIP : T2K_PAD_BACKEND_UINPUT;
        }
        o->opened = true;
        return 0;
    }

    if (open_keyboard(o, err, errlen) < 0) return -1;
    for (int i = 0; i < npads; i++) {
        int pi = padcfg[i].pi;
        struct t2k_pad_output *p = &o->pads[pi];
        snprintf(p->type, sizeof(p->type), "%s", padcfg[i].type ? padcfg[i].type : "xbox");
        snprintf(p->backend_name, sizeof(p->backend_name), "%s",
                 padcfg[i].backend ? padcfg[i].backend : "uinput");
        if (strcmp(p->backend_name, "usbip") == 0) {
            p->backend = T2K_PAD_BACKEND_USBIP;
            char busid[32];
            snprintf(busid, sizeof(busid), "1-%d", pi + 1);
            char uerr[256] = "";
            bool loaded_vhci = false, loaded_core = false;
            if (t2k_usbip_start(p->type, busid, 1, (uint32_t)(pi + 1),
                                &p->helper_pid, &p->helper_w, &p->helper_r,
                                &p->vhci_port, &loaded_vhci, &loaded_core,
                                uerr, sizeof(uerr)) != 0) {
                if (err) snprintf(err, errlen, "controller pad%d (%s/usbip): %s",
                                  pi, p->type, uerr);
                cleanup_open_pads(o);
                if (o->kbd_fd >= 0) {
                    ioctl(o->kbd_fd, UI_DEV_DESTROY);
                    close(o->kbd_fd);
                    o->kbd_fd = -1;
                }
                return -1;
            }
            p->usb_state.hat = T2K_USBIP_HAT_NONE;
            if (loaded_vhci) o->usbip_loaded_vhci = true;
            if (loaded_core) o->usbip_loaded_core = true;
            pad_send_usbip(o, p);
        } else {
            p->backend = T2K_PAD_BACKEND_UINPUT;
            if (strcmp(p->type, "xbox") != 0) {
                if (err) snprintf(err, errlen, "controller pad%d: %s requires usbip backend",
                                  pi, p->type);
                cleanup_open_pads(o);
                if (o->kbd_fd >= 0) {
                    ioctl(o->kbd_fd, UI_DEV_DESTROY);
                    close(o->kbd_fd);
                    o->kbd_fd = -1;
                }
                return -1;
            }
            if (open_gamepad_uinput(&p->pad_fd, err, errlen) < 0) {
                cleanup_open_pads(o);
                if (o->kbd_fd >= 0) {
                    ioctl(o->kbd_fd, UI_DEV_DESTROY);
                    close(o->kbd_fd);
                    o->kbd_fd = -1;
                }
                return -1;
            }
            if (pi == 0) o->pad_fd = p->pad_fd;
        }
    }
    o->opened = true;
    return 0;
}

int t2k_outputs_open(struct t2k_outputs *o, struct t2k_worker *worker,
                     bool record_only, char *err, size_t errlen)
{
    return t2k_outputs_open_cfg(o, NULL, worker, record_only, err, errlen);
}

struct t2k_pad_desired {
    bool present;
    int pi;
    char type[16];
    char backend[24];
};

static bool desired_is_usbip(const struct t2k_pad_desired *d)
{
    return strcmp(d->backend, "usbip") == 0;
}

static int collect_desired_pads(const struct t2k_config *cfg,
                                struct t2k_pad_desired desired[T2K_MAX_GAMEPADS],
                                int *out_n_pads, char *err, size_t errlen)
{
    for (int i = 0; i < T2K_MAX_GAMEPADS; i++) {
        memset(&desired[i], 0, sizeof(desired[i]));
        desired[i].pi = i;
    }
    if (!cfg) {
        if (err) snprintf(err, errlen, "missing config");
        return -1;
    }
    if (cfg->n_controllers < 0 || cfg->n_controllers > T2K_MAX_CONTROLLERS) {
        if (err) snprintf(err, errlen, "invalid controller count %d", cfg->n_controllers);
        return -1;
    }
    int npads = 0;
    int next_slot = 0;
    int max_pi = -1;
    for (int ci = 0; ci < cfg->n_controllers; ci++) {
        const struct t2k_controller_cfg *c = &cfg->controllers[ci];
        if (c->kind != DEV_PAD) continue;
        if (npads >= T2K_MAX_GAMEPADS) {
            if (err) snprintf(err, errlen, "too many gamepads (max %d)",
                              T2K_MAX_GAMEPADS);
            return -1;
        }
        int pi = c->pad_index >= 0 ? c->pad_index : next_slot;
        if (pi < 0 || pi >= T2K_MAX_GAMEPADS)
            pi = next_slot;
        if (pi < 0 || pi >= T2K_MAX_GAMEPADS) {
            if (err) snprintf(err, errlen, "too many gamepads (max %d)",
                              T2K_MAX_GAMEPADS);
            return -1;
        }
        if (desired[pi].present) {
            if (err) snprintf(err, errlen, "duplicate gamepad pad_index %d", pi);
            return -1;
        }
        const char *type = c->type[0] ? c->type : "xbox";
        const char *backend = c->backend[0] ? c->backend : "uinput";
        if (strlen(type) >= sizeof(desired[pi].type) ||
            strlen(backend) >= sizeof(desired[pi].backend)) {
            if (err) snprintf(err, errlen, "controller '%s': type/backend too long",
                              c->id);
            return -1;
        }
        if (strcmp(backend, "uinput") != 0 && strcmp(backend, "usbip") != 0) {
            if (err) snprintf(err, errlen,
                              "controller '%s': unsupported gamepad backend '%s'",
                              c->id, backend);
            return -1;
        }
        if (strcmp(backend, "uinput") == 0 && strcmp(type, "xbox") != 0) {
            if (err) snprintf(err, errlen,
                              "controller pad%d: %s requires usbip backend",
                              pi, type);
            return -1;
        }
        if (strcmp(backend, "usbip") == 0 &&
            strcmp(type, "xbox") != 0 && strcmp(type, "ps4") != 0 &&
            strcmp(type, "ps5") != 0 && strcmp(type, "switch") != 0) {
            if (err) snprintf(err, errlen,
                              "controller '%s': unsupported gamepad type '%s'",
                              c->id, type);
            return -1;
        }
        desired[pi].present = true;
        desired[pi].pi = pi;
        snprintf(desired[pi].type, sizeof(desired[pi].type), "%s", type);
        snprintf(desired[pi].backend, sizeof(desired[pi].backend), "%s", backend);
        if (pi > max_pi) max_pi = pi;
        next_slot = pi + 1;
        npads++;
    }
    *out_n_pads = max_pi + 1;
    return 0;
}

static bool pad_keepable(const struct t2k_outputs *o,
                         const struct t2k_pad_output *p,
                         const struct t2k_pad_desired *d)
{
    if (!d->present || p->backend == T2K_PAD_BACKEND_NONE) return false;
    enum t2k_pad_backend want = desired_is_usbip(d)
        ? T2K_PAD_BACKEND_USBIP : T2K_PAD_BACKEND_UINPUT;
    if (p->backend != want) return false;
    if (strcmp(p->type, d->type) != 0) return false;
    if (strcmp(p->backend_name, d->backend) != 0) return false;
    if (p->dead) return false;
    if (!o->record_only) {
        if (p->backend == T2K_PAD_BACKEND_UINPUT && p->pad_fd < 0) return false;
        if (p->backend == T2K_PAD_BACKEND_USBIP &&
            (p->helper_pid <= 0 || p->helper_w < 0 || p->helper_r < 0 ||
             p->vhci_port < 0))
            return false;
    }
    return true;
}

static void close_pad_resources(struct t2k_outputs *o, struct t2k_pad_output *p)
{
    if (!o || !p || o->record_only) return;
    if (p->backend == T2K_PAD_BACKEND_UINPUT) {
        if (p->pad_fd >= 0) {
            ioctl(p->pad_fd, UI_DEV_DESTROY);
            close(p->pad_fd);
            p->pad_fd = -1;
        }
    } else if (p->backend == T2K_PAD_BACKEND_USBIP) {
        t2k_usbip_stop(&p->helper_pid, &p->helper_w, &p->helper_r,
                       &p->vhci_port);
        p->helper_pid = -1;
        p->helper_w = p->helper_r = -1;
        p->vhci_port = -1;
    }
    p->pad_fd = -1;
}

static int open_pad_from_desired(struct t2k_outputs *o, int pi,
                                 const struct t2k_pad_desired *d,
                                 struct t2k_pad_output *p,
                                 bool *loaded_vhci, bool *loaded_core,
                                 char *err, size_t errlen)
{
    memset(p, 0, sizeof(*p));
    p->pad_fd = -1;
    p->helper_pid = -1;
    p->helper_w = p->helper_r = -1;
    p->vhci_port = -1;
    p->usb_state.hat = T2K_USBIP_HAT_NONE;
    snprintf(p->type, sizeof(p->type), "%s", d->type);
    snprintf(p->backend_name, sizeof(p->backend_name), "%s", d->backend);

    if (desired_is_usbip(d)) {
        p->backend = T2K_PAD_BACKEND_USBIP;
        if (o->record_only) return 0;
        char busid[32];
        snprintf(busid, sizeof(busid), "1-%d", pi + 1);
        char uerr[256] = "";
        bool lvhci = false, lcore = false;
        if (t2k_usbip_start(p->type, busid, 1, (uint32_t)(pi + 1),
                            &p->helper_pid, &p->helper_w, &p->helper_r,
                            &p->vhci_port, &lvhci, &lcore,
                            uerr, sizeof(uerr)) != 0) {
            if (err) snprintf(err, errlen, "controller pad%d (%s/usbip): %s",
                              pi, p->type, uerr);
            p->helper_pid = -1;
            p->helper_w = p->helper_r = -1;
            p->vhci_port = -1;
            return -1;
        }
        if (loaded_vhci && lvhci) *loaded_vhci = true;
        if (loaded_core && lcore) *loaded_core = true;
        /* Mirror the uinput initial neutral frame: send centered sticks,
         * released triggers/buttons and neutral hat immediately on create. */
        pad_send_usbip(o, p);
        return 0;
    }

    p->backend = T2K_PAD_BACKEND_UINPUT;
    if (strcmp(d->type, "xbox") != 0) {
        if (err) snprintf(err, errlen,
                          "controller pad%d: %s requires usbip backend",
                          pi, d->type);
        return -1;
    }
    if (o->record_only) return 0;
    if (open_gamepad_uinput(&p->pad_fd, err, errlen) < 0) {
        p->pad_fd = -1;
        return -1;
    }
    return 0;
}

int t2k_outputs_reconfigure(struct t2k_outputs *o, const struct t2k_config *next,
                            char *err, size_t errlen)
{
    if (err && errlen) err[0] = '\0';
    if (!o) {
        if (err && errlen) snprintf(err, errlen, "outputs not initialized");
        return -1;
    }
    if (!o->opened) {
        if (err && errlen) snprintf(err, errlen, "outputs not open");
        return -1;
    }

    struct t2k_pad_desired desired[T2K_MAX_GAMEPADS];
    int new_n_pads = 0;
    if (collect_desired_pads(next, desired, &new_n_pads, err, errlen) < 0)
        return -1;

    struct t2k_pad_output *new_pads =
        calloc(T2K_MAX_GAMEPADS, sizeof(*new_pads));
    if (!new_pads) {
        if (err && errlen) snprintf(err, errlen, "out of memory");
        return -1;
    }
    for (int i = 0; i < T2K_MAX_GAMEPADS; i++) {
        new_pads[i].pad_fd = -1;
        new_pads[i].helper_pid = -1;
        new_pads[i].helper_w = new_pads[i].helper_r = -1;
        new_pads[i].vhci_port = -1;
        new_pads[i].usb_state.hat = T2K_USBIP_HAT_NONE;
    }

    int old_n_pads = o->n_pads;
    if (old_n_pads < 0) old_n_pads = 0;
    if (old_n_pads > T2K_MAX_GAMEPADS) old_n_pads = T2K_MAX_GAMEPADS;
    bool old_used[T2K_MAX_GAMEPADS] = { false };

    /* Keep pads whose slot, type and backend still match. */
    for (int i = 0; i < new_n_pads; i++) {
        if (!desired[i].present || i >= old_n_pads) continue;
        if (pad_keepable(o, &o->pads[i], &desired[i])) {
            new_pads[i] = o->pads[i];
            old_used[i] = true;
        }
    }
    /* Reuse surviving pads that moved to a different slot after removals or
     * reordering so unchanged devices are not torn down unnecessarily. */
    for (int i = 0; i < new_n_pads; i++) {
        if (!desired[i].present ||
            new_pads[i].backend != T2K_PAD_BACKEND_NONE)
            continue;
        for (int j = 0; j < old_n_pads; j++) {
            if (old_used[j]) continue;
            if (pad_keepable(o, &o->pads[j], &desired[i])) {
                new_pads[i] = o->pads[j];
                old_used[j] = true;
                break;
            }
        }
    }

    bool opened_temp[T2K_MAX_GAMEPADS] = { false };
    bool attempt_loaded_vhci = false;
    bool attempt_loaded_core = false;
    for (int i = 0; i < new_n_pads; i++) {
        if (!desired[i].present ||
            new_pads[i].backend != T2K_PAD_BACKEND_NONE)
            continue;
        if (open_pad_from_desired(o, i, &desired[i], &new_pads[i],
                                  &attempt_loaded_vhci, &attempt_loaded_core,
                                  err, errlen) < 0) {
            for (int k = 0; k < new_n_pads; k++) {
                if (opened_temp[k])
                    close_pad_resources(o, &new_pads[k]);
            }
            if (!o->record_only &&
                (attempt_loaded_vhci || attempt_loaded_core)) {
                char uerr[256] = "";
                if (t2k_usbip_unload(attempt_loaded_vhci, attempt_loaded_core,
                                     uerr, sizeof(uerr)) == 0) {
                    T2K_INFO("usbip: unloaded modules from failed reconfigure");
                } else {
                    T2K_WARN("usbip: unload after failed reconfigure: %s", uerr);
                    if (attempt_loaded_vhci) o->usbip_loaded_vhci = true;
                    if (attempt_loaded_core) o->usbip_loaded_core = true;
                }
            }
            free(new_pads);
            return -1;
        }
        if (!o->record_only) opened_temp[i] = true;
    }

    /* Commit: close old pads that were not carried over, then swap arrays. */
    for (int j = 0; j < old_n_pads; j++) {
        if (!old_used[j])
            close_pad_resources(o, &o->pads[j]);
    }
    memcpy(o->pads, new_pads, sizeof(o->pads));
    free(new_pads);
    o->n_pads = new_n_pads;
    o->pad_fd = (new_n_pads > 0) ? o->pads[0].pad_fd : -1;
    if (!o->record_only) {
        for (int i = 0; i < new_n_pads; i++) {
            if (opened_temp[i] &&
                o->pads[i].backend == T2K_PAD_BACKEND_USBIP)
                pad_send_usbip(o, &o->pads[i]);
        }
    }

    if (!o->record_only) {
        if (attempt_loaded_vhci) o->usbip_loaded_vhci = true;
        if (attempt_loaded_core) o->usbip_loaded_core = true;
        bool any_usbip = false;
        for (int i = 0; i < o->n_pads; i++) {
            if (o->pads[i].backend == T2K_PAD_BACKEND_USBIP) {
                any_usbip = true;
                break;
            }
        }
        if (!any_usbip && (o->usbip_loaded_vhci || o->usbip_loaded_core)) {
            char uerr[256] = "";
            bool owned_vhci = o->usbip_loaded_vhci;
            bool owned_core = o->usbip_loaded_core;
            if (t2k_usbip_unload(owned_vhci, owned_core, uerr, sizeof(uerr)) == 0) {
                T2K_INFO("usbip: unloaded on-demand modules after pad removal vhci=%d core=%d",
                         owned_vhci ? 1 : 0, owned_core ? 1 : 0);
                o->usbip_loaded_vhci = false;
                o->usbip_loaded_core = false;
            } else {
                T2K_WARN("usbip: module unload after pad removal failed: %s", uerr);
            }
        }
    }
    return 0;
}

void t2k_outputs_close(struct t2k_outputs *o)
{
    if (!o || !o->opened) return;
    if (!o->record_only) {
        if (o->kbd_fd >= 0) {
            ioctl(o->kbd_fd, UI_DEV_DESTROY);
            close(o->kbd_fd);
            o->kbd_fd = -1;
        }
        cleanup_open_pads(o);
        if (o->usbip_loaded_vhci || o->usbip_loaded_core) {
            char uerr[256] = "";
            if (t2k_usbip_unload(o->usbip_loaded_vhci, o->usbip_loaded_core,
                                 uerr, sizeof(uerr)) == 0) {
                T2K_INFO("usbip: unloaded on-demand modules vhci=%d core=%d",
                         o->usbip_loaded_vhci ? 1 : 0,
                         o->usbip_loaded_core ? 1 : 0);
            } else {
                T2K_WARN("usbip: best-effort module unload skipped/failed: %s", uerr);
            }
            o->usbip_loaded_vhci = false;
            o->usbip_loaded_core = false;
        }
    }
    o->opened = false;
}

static void update_hat(struct t2k_outputs *o, struct t2k_pad_output *pad,
                       int pi)
{
    int x = pad->analog_dpad_x + pad->hat_count[3] - pad->hat_count[2];
    int y = pad->analog_dpad_y + pad->hat_count[1] - pad->hat_count[0];
    if (x < -1) x = -1;
    if (x > 1) x = 1;
    if (y < -1) y = -1;
    if (y > 1) y = 1;
    int changed = 0;
    if (x != pad->hat_x) {
        pad->hat_x = x;
        pad_emit_event(o, pad, pi, EV_ABS, ABS_HAT0X, x);
        changed = 1;
    }
    if (y != pad->hat_y) {
        pad->hat_y = y;
        pad_emit_event(o, pad, pi, EV_ABS, ABS_HAT0Y, y);
        changed = 1;
    }
    if (changed) {
        pad_emit_sync(o, pad, pi);
        pad_send_usbip(o, pad);
    }
}

void t2k_outputs_key_press(struct t2k_outputs *o, int keycode)
{
    if (keycode < 0 || keycode >= KEY_CNT) return;
    if (o->key_ref[keycode]++ == 0) {
        if (o->record_only) {
            rec_emit(o, 0, EV_KEY, keycode, 1);
            rec_emit(o, 0, EV_SYN, SYN_REPORT, 0);
        } else if (o->kbd_fd >= 0) {
            write_ev(o->kbd_fd, EV_KEY, keycode, 1);
            write_ev(o->kbd_fd, EV_SYN, SYN_REPORT, 0);
        }
    }
}

void t2k_outputs_key_release(struct t2k_outputs *o, int keycode)
{
    if (keycode < 0 || keycode >= KEY_CNT) return;
    if (o->key_ref[keycode] <= 0) return;
    if (--o->key_ref[keycode] == 0) {
        if (o->record_only) {
            rec_emit(o, 0, EV_KEY, keycode, 0);
            rec_emit(o, 0, EV_SYN, SYN_REPORT, 0);
        } else if (o->kbd_fd >= 0) {
            write_ev(o->kbd_fd, EV_KEY, keycode, 0);
            write_ev(o->kbd_fd, EV_SYN, SYN_REPORT, 0);
        }
    }
}

void t2k_outputs_acquire(struct t2k_outputs *o, const struct action_spec *a)
{
    if (!o || !a) return;
    switch (a->kind) {
    case ACT_KEY:
        t2k_outputs_key_press(o, a->key_code);
        break;
    case ACT_PAD_KEY: {
        int pi = 0;
        struct t2k_pad_output *pad = pad_for_action(o, a, &pi);
        if (!pad || a->key_code < 0 || a->key_code >= KEY_CNT) break;
        if (pad->key_ref[a->key_code]++ == 0) {
            uint32_t bit = button_bit_for_code(a->key_code);
            pad->usb_buttons |= bit;
            pad_emit_event(o, pad, pi, EV_KEY, a->key_code, 1);
            pad_emit_sync(o, pad, pi);
            pad_send_usbip(o, pad);
        }
        break;
    }
    case ACT_TRIGGER: {
        int pi = 0;
        struct t2k_pad_output *pad = pad_for_action(o, a, &pi);
        if (!pad) break;
        int ti = (a->axis_code == ABS_RZ) ? 1 : 0;
        if (pad->trigger_ref[ti]++ == 0) {
            pad_emit_event(o, pad, pi, EV_ABS, a->axis_code, 255);
            pad_emit_sync(o, pad, pi);
            pad_send_usbip(o, pad);
        }
        break;
    }
    case ACT_HAT_DIR: {
        int pi = 0;
        struct t2k_pad_output *pad = pad_for_action(o, a, &pi);
        if (!pad) break;
        int hi;
        if (a->axis_code == ABS_HAT0Y) hi = (a->hat_val < 0) ? 0 : 1;
        else hi = (a->hat_val < 0) ? 2 : 3;
        pad->hat_count[hi]++;
        update_hat(o, pad, pi);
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
    if (!o || !a) return;
    switch (a->kind) {
    case ACT_KEY:
        t2k_outputs_key_release(o, a->key_code);
        break;
    case ACT_PAD_KEY: {
        int pi = 0;
        struct t2k_pad_output *pad = pad_for_action(o, a, &pi);
        if (!pad || a->key_code < 0 || a->key_code >= KEY_CNT) break;
        if (pad->key_ref[a->key_code] > 0 && --pad->key_ref[a->key_code] == 0) {
            pad->usb_buttons &= ~button_bit_for_code(a->key_code);
            pad_emit_event(o, pad, pi, EV_KEY, a->key_code, 0);
            pad_emit_sync(o, pad, pi);
            pad_send_usbip(o, pad);
        }
        break;
    }
    case ACT_TRIGGER: {
        int pi = 0;
        struct t2k_pad_output *pad = pad_for_action(o, a, &pi);
        if (!pad) break;
        int ti = (a->axis_code == ABS_RZ) ? 1 : 0;
        if (pad->trigger_ref[ti] > 0 && --pad->trigger_ref[ti] == 0) {
            pad_emit_event(o, pad, pi, EV_ABS, a->axis_code, 0);
            pad_emit_sync(o, pad, pi);
            pad_send_usbip(o, pad);
        }
        break;
    }
    case ACT_HAT_DIR: {
        int pi = 0;
        struct t2k_pad_output *pad = pad_for_action(o, a, &pi);
        if (!pad) break;
        int hi;
        if (a->axis_code == ABS_HAT0Y) hi = (a->hat_val < 0) ? 0 : 1;
        else hi = (a->hat_val < 0) ? 2 : 3;
        if (pad->hat_count[hi] > 0) pad->hat_count[hi]--;
        update_hat(o, pad, pi);
        break;
    }
    case ACT_MOUSE_BTN: {
        int mi = mouse_idx(a->mouse_button);
        if (mi >= 0 && o->mouse_ref[mi] > 0) {
            if (o->mouse_ref[mi] == 1) mouse_send(o, a->mouse_button, 0);
            o->mouse_ref[mi]--;
        }
        break;
    }
    default:
        break;
    }
}

bool t2k_outputs_get_joystick(const struct t2k_outputs *o, const struct action_spec *a,
                              int *x, int *y)
{
    if (!o || !a) return false;
    int pi = 0;
    struct t2k_pad_output *pad = pad_for_action((struct t2k_outputs *)o, a, &pi);
    if (!pad) return false;
    if (a->joy_axis_x == ABS_X) {
        if (x) *x = pad->joy_x;
        if (y) *y = pad->joy_y;
    } else {
        if (x) *x = pad->joy_rx;
        if (y) *y = pad->joy_ry;
    }
    return true;
}

void t2k_outputs_set_joystick(struct t2k_outputs *o, const struct action_spec *a, int x, int y)
{
    if (!o || !a) return;
    if (x < -32768) x = -32768;
    if (x > 32767) x = 32767;
    if (y < -32768) y = -32768;
    if (y > 32767) y = 32767;
    int pi = 0;
    struct t2k_pad_output *pad = pad_for_action(o, a, &pi);
    if (!pad) return;
    int changed = 0;
    if (a->joy_axis_x == ABS_X) {
        if (x != pad->joy_x) {
            pad->joy_x = x;
            pad_emit_event(o, pad, pi, EV_ABS, ABS_X, x);
            changed = 1;
        }
        if (y != pad->joy_y) {
            pad->joy_y = y;
            pad_emit_event(o, pad, pi, EV_ABS, ABS_Y, y);
            changed = 1;
        }
    } else {
        if (x != pad->joy_rx) {
            pad->joy_rx = x;
            pad_emit_event(o, pad, pi, EV_ABS, ABS_RX, x);
            changed = 1;
        }
        if (y != pad->joy_ry) {
            pad->joy_ry = y;
            pad_emit_event(o, pad, pi, EV_ABS, ABS_RY, y);
            changed = 1;
        }
    }
    if (changed) {
        pad_emit_sync(o, pad, pi);
        pad_send_usbip(o, pad);
    }
}

void t2k_outputs_set_analog_dpad(struct t2k_outputs *o, const struct action_spec *a,
                                 int dx, int dy)
{
    if (!o) return;
    int pi = 0;
    struct t2k_pad_output *pad = pad_for_action(o, a, &pi);
    if (!pad) return;
    dx = dx < -1 ? -1 : (dx > 1 ? 1 : dx);
    dy = dy < -1 ? -1 : (dy > 1 ? 1 : dy);
    if (dx == pad->analog_dpad_x && dy == pad->analog_dpad_y) return;
    pad->analog_dpad_x = dx;
    pad->analog_dpad_y = dy;
    update_hat(o, pad, pi);
}

static void usbip_msg_cb(void *ud, uint32_t type, const void *payload, uint32_t len)
{
    struct t2k_pad_output *pad = ud;
    if (type == T2K_USBIP_MSG_RUMBLE && len == sizeof(struct t2k_usbip_rumble_msg)) {
        struct t2k_usbip_rumble_msg msg;
        memcpy(&msg, payload, sizeof(msg));
        if (msg.valid) {
            pad->rumble_left = msg.left;
            pad->rumble_right = msg.right;
            pad->rumble_updates++;
            t2k_haptic_rumble_update(0, msg.left, msg.right);
        }
    }
}

bool t2k_outputs_poll(struct t2k_outputs *o)
{
    if (!o || !o->opened) return true;
    for (int i = 0; i < o->n_pads; i++) {
        struct t2k_pad_output *p = &o->pads[i];
        if (p->backend != T2K_PAD_BACKEND_USBIP || o->record_only) continue;
        if (p->helper_pid > 0) {
            int st = 0;
            pid_t r = waitpid((pid_t)p->helper_pid, &st, WNOHANG);
            if (r == (pid_t)p->helper_pid) {
                T2K_ERR("usbip helper for pad%d exited status=%d", i, st);
                p->dead = true;
                p->helper_pid = -1;
            }
        }
        if (p->helper_r >= 0) {
            int rr = t2k_usbip_read_msgs(&p->helper_reader, p->helper_r,
                                         usbip_msg_cb, p);
            if (rr < 0) {
                T2K_ERR("usbip helper IPC closed for pad%d", i);
                p->dead = true;
            }
        }
    }
    return t2k_outputs_healthy(o);
}

bool t2k_outputs_healthy(const struct t2k_outputs *o)
{
    if (!o) return false;
    for (int i = 0; i < o->n_pads; i++)
        if (o->pads[i].dead) return false;
    return true;
}

static void outputs_release_all_impl(struct t2k_outputs *o, bool keep_joysticks)
{
    if (!o) return;
    int kbd_changed = 0;
    for (int code = 0; code < KEY_CNT; code++) {
        if (o->key_ref[code] > 0) {
            o->key_ref[code] = 0;
            if (o->record_only) rec_emit(o, 0, EV_KEY, code, 0);
            else if (o->kbd_fd >= 0) write_ev(o->kbd_fd, EV_KEY, code, 0);
            kbd_changed = 1;
        }
    }
    if (kbd_changed) {
        if (o->record_only) rec_emit(o, 0, EV_SYN, SYN_REPORT, 0);
        else if (o->kbd_fd >= 0) write_ev(o->kbd_fd, EV_SYN, SYN_REPORT, 0);
    }
    for (int pi = 0; pi < o->n_pads; pi++) {
        struct t2k_pad_output *pad = &o->pads[pi];
        int changed = 0;
        for (int code = 0; code < KEY_CNT; code++) {
            if (pad->key_ref[code] > 0) {
                pad->key_ref[code] = 0;
                pad_emit_event(o, pad, pi, EV_KEY, code, 0);
                changed = 1;
            }
        }
        pad->usb_buttons = 0;
        for (int i = 0; i < 2; i++) {
            if (pad->trigger_ref[i] > 0) {
                pad->trigger_ref[i] = 0;
                pad_emit_event(o, pad, pi, EV_ABS, i == 0 ? ABS_Z : ABS_RZ, 0);
                changed = 1;
            }
        }
        if (!keep_joysticks) {
            if (pad->joy_x != 0) { pad->joy_x = 0; pad_emit_event(o, pad, pi, EV_ABS, ABS_X, 0); changed = 1; }
            if (pad->joy_y != 0) { pad->joy_y = 0; pad_emit_event(o, pad, pi, EV_ABS, ABS_Y, 0); changed = 1; }
            if (pad->joy_rx != 0) { pad->joy_rx = 0; pad_emit_event(o, pad, pi, EV_ABS, ABS_RX, 0); changed = 1; }
            if (pad->joy_ry != 0) { pad->joy_ry = 0; pad_emit_event(o, pad, pi, EV_ABS, ABS_RY, 0); changed = 1; }
        }
        for (int i = 0; i < 4; i++) pad->hat_count[i] = 0;
        pad->analog_dpad_x = pad->analog_dpad_y = 0;
        if (pad->hat_x != 0) { pad->hat_x = 0; pad_emit_event(o, pad, pi, EV_ABS, ABS_HAT0X, 0); changed = 1; }
        if (pad->hat_y != 0) { pad->hat_y = 0; pad_emit_event(o, pad, pi, EV_ABS, ABS_HAT0Y, 0); changed = 1; }
        if (changed) {
            pad_emit_sync(o, pad, pi);
        }
        pad_send_usbip(o, pad);
    }
    int buttons[3] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
    for (int i = 0; i < 3; i++) {
        if (o->mouse_ref[i] > 0) {
            o->mouse_ref[i] = 0;
            mouse_send(o, buttons[i], 0);
        }
    }
}

void t2k_outputs_release_all(struct t2k_outputs *o)
{
    outputs_release_all_impl(o, false);
}

void t2k_outputs_release_all_keep_joysticks(struct t2k_outputs *o)
{
    outputs_release_all_impl(o, true);
}

int t2k_outputs_rec_count(const struct t2k_outputs *o)
{
    return o ? o->nrec : 0;
}

void t2k_outputs_rec_clear(struct t2k_outputs *o)
{
    if (o) o->nrec = 0;
}
