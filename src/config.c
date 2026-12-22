/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "config.h"
#include "json.h"
#include "util.h"
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/input-event-codes.h>

static void seterr(char *err, size_t errlen, const char *fmt, ...)
{
    if (!err || !errlen || err[0]) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static int copy_str(char *dst, size_t dstlen, const char *src)
{
    if (!src) return -1;
    if (strlen(src) >= dstlen) return -1;
    snprintf(dst, dstlen, "%s", src);
    return 0;
}

static bool option_bool(const struct json_value *o, const char *name, bool *dst,
                        char *err, size_t n)
{
    if (!json_object_get(o, name) || json_get_bool(o, name, dst)) return true;
    seterr(err, n, "%s must be a boolean", name);
    return false;
}

static bool option_ms(const struct json_value *o, const char *name, int *dst,
                      int lo, int hi, char *err, size_t n)
{
    if (!json_object_get(o, name)) return true;
    if (json_get_int(o, name, dst) && *dst >= lo && *dst <= hi) return true;
    seterr(err, n, "%s must be integer %d..%d ms", name, lo, hi);
    return false;
}

static bool gesture_button(const struct json_value *o, const char *name, int *dst,
                           char *err, size_t n)
{
    if (!json_object_get(o, name)) return true;
    const char *s = json_get_string(o, name);
    if (s && !strcmp(s, "left")) *dst = BTN_LEFT;
    else if (s && !strcmp(s, "right")) *dst = BTN_RIGHT;
    else if (s && !strcmp(s, "none")) *dst = 0;
    else {
        seterr(err, n, "gesture %s must be left, right or none", name);
        return false;
    }
    return true;
}

static bool parse_gesture(const struct json_value *parent, const char *name,
                          struct t2k_gesture *g, char *err, size_t n)
{
    const struct json_value *o = json_object_get(parent, name);
    if (!o) return true;
    if (o->type != JSON_OBJECT) {
        seterr(err, n, "gesture %s must be an object", name);
        return false;
    }
    g->enabled = true;
    return option_bool(o, "enabled", &g->enabled, err, n) &&
           gesture_button(o, "tap", &g->tap, err, n) &&
           gesture_button(o, "hold", &g->hold, err, n) &&
           option_ms(o, "hold_ms", &g->hold_ms, 50, 10000, err, n);
}

static bool parse_pointer(const struct json_value *root, struct t2k_pointer_options *p,
                          char *err, size_t n)
{
    p->cursor_idle_hide_ms = 3000;
    p->hide_on_touch = p->tap_to_click = p->two_finger_right_click = p->tap_drag = true;
    p->double_tap_ms = 250;
    if (!option_ms(root, "cursor_idle_hide_ms", &p->cursor_idle_hide_ms, 0, 3600000, err, n) ||
        !option_bool(root, "touchscreen_hide_cursor", &p->hide_on_touch, err, n)) return false;
    const struct json_value *tp = json_object_get(root, "touchpad");
    if (tp && tp->type != JSON_OBJECT) {
        seterr(err, n, "touchpad must be an object");
        return false;
    }
    if (tp && (!option_bool(tp, "tap_to_click", &p->tap_to_click, err, n) ||
               !option_bool(tp, "two_finger_right_click", &p->two_finger_right_click, err, n) ||
               !option_bool(tp, "double_tap_right_click", &p->double_tap_right_click, err, n) ||
               !option_bool(tp, "tap_drag", &p->tap_drag, err, n) ||
               !option_ms(tp, "double_tap_ms", &p->double_tap_ms, 100, 1000, err, n)))
        return false;

    const struct json_value *g = json_object_get(root, "gestures");
    if (!g) return true;
    if (g->type != JSON_OBJECT) {
        seterr(err, n, "gestures must be an object");
        return false;
    }
    p->defaults.gui.hold_ms = p->defaults.camera.hold_ms = 500;
    if (!option_bool(g, "enabled", &p->gestures_enabled, err, n) ||
        !parse_gesture(g, "gui", &p->defaults.gui, err, n) ||
        !parse_gesture(g, "camera", &p->defaults.camera, err, n)) return false;
    const struct json_value *list = json_object_get(g, "windows");
    if (!list) return true;
    if (list->type != JSON_ARRAY || list->u.array.count > T2K_MAX_GESTURE_WINDOWS) {
        seterr(err, n, "gestures.windows must be an array of up to %d rules", T2K_MAX_GESTURE_WINDOWS);
        return false;
    }
    for (size_t i = 0; i < list->u.array.count; i++) {
        const struct json_value *o = list->u.array.items[i];
        struct t2k_gesture_rule *r = &p->windows[p->n_windows++];
        *r = p->defaults;
        const char *app = json_get_string(o, "app_id");
        const char *title = json_get_string(o, "title");
        if ((!app && !title) ||
            (json_object_get(o, "app_id") && (!app || !*app || copy_str(r->app_id, sizeof(r->app_id), app))) ||
            (json_object_get(o, "title") && (!title || !*title || copy_str(r->title, sizeof(r->title), title)))) {
            seterr(err, n, "gestures.windows[%zu] needs a nonempty app_id or title (max 127 bytes)", i);
            return false;
        }
        if (!parse_gesture(o, "gui", &r->gui, err, n) ||
            !parse_gesture(o, "camera", &r->camera, err, n)) return false;
    }
    return true;
}

const struct t2k_gesture *t2k_gesture_for(const struct t2k_pointer_options *p,
                                         const char *app_id, const char *title, bool camera)
{
    if (!p->gestures_enabled) return NULL;
    const struct t2k_gesture_rule *r = &p->defaults;
    for (int i = 0; i < p->n_windows; i++) {
        const struct t2k_gesture_rule *candidate = &p->windows[i];
        if (candidate->app_id[0] && (!app_id || strcmp(candidate->app_id, app_id))) continue;
        if (candidate->title[0] && (!title || strcmp(candidate->title, title))) continue;
        r = candidate;
        break;
    }
    const struct t2k_gesture *g = camera ? &r->camera : &r->gui;
    return g->enabled ? g : NULL;
}

static int parse_rect(const struct json_value *v, struct t2k_rect_n *r,
                      char *err, size_t errlen, const char *where)
{
    if (!v || v->type != JSON_OBJECT) {
        seterr(err, errlen, "%s: missing rect object", where);
        return -1;
    }
    double x, y, w, h;
    if (!json_get_number(v, "x", &x) || !json_get_number(v, "y", &y) ||
        !json_get_number(v, "w", &w) || !json_get_number(v, "h", &h)) {
        seterr(err, errlen, "%s: rect needs numeric x,y,w,h", where);
        return -1;
    }
    if (!isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h) ||
        x < 0.0 || x >= 1.0 || y < 0.0 || y >= 1.0 || w <= 0.0 || h <= 0.0 ||
        w > 1.5 || h > 1.5) {
        seterr(err, errlen, "%s: rect out of range (x/y in 0..1, w/h > 0 relative to short edge)", where);
        return -1;
    }
    const char *srt = json_get_string(v, "size_relative_to");
    if (srt && strcmp(srt, "short_edge") != 0) {
        seterr(err, errlen, "%s: unsupported size_relative_to '%s' (only short_edge)", where, srt);
        return -1;
    }
    r->x = x; r->y = y; r->w = w; r->h = h;
    return 0;
}

static int controller_by_id(const struct t2k_config *cfg, const char *id)
{
    for (int i = 0; i < cfg->n_controllers; i++)
        if (strcmp(cfg->controllers[i].id, id) == 0) return i;
    return -1;
}

static int parse_controllers(const struct json_value *root, struct t2k_config *cfg,
                             char *err, size_t errlen)
{
    const struct json_value *arr = json_object_get(root, "controllers");
    if (!arr || arr->type != JSON_ARRAY) {
        seterr(err, errlen, "missing controllers array");
        return -1;
    }
    if (arr->u.array.count > T2K_MAX_CONTROLLERS) {
        seterr(err, errlen, "too many controllers (max %d)", T2K_MAX_CONTROLLERS);
        return -1;
    }
    int pad_count = 0, kbd_count = 0, mouse_count = 0, primary_pads = 0;
    cfg->gamepad_controller = -1;
    cfg->kbd_controller = -1;
    cfg->mouse_controller = -1;
    for (size_t i = 0; i < arr->u.array.count; i++) {
        const struct json_value *o = arr->u.array.items[i];
        if (!o || o->type != JSON_OBJECT) {
            seterr(err, errlen, "controllers[%zu]: not an object", i);
            return -1;
        }
        const char *id = json_get_string(o, "id");
        const char *type = json_get_string(o, "type");
        const char *backend = json_get_string(o, "backend");
        if (!id || !type || !backend) {
            seterr(err, errlen, "controllers[%zu]: needs id,type,backend", i);
            return -1;
        }
        if (controller_by_id(cfg, id) >= 0) {
            seterr(err, errlen, "duplicate controller id '%s'", id);
            return -1;
        }
        struct t2k_controller_cfg *c = &cfg->controllers[cfg->n_controllers];
        if (copy_str(c->id, sizeof(c->id), id) < 0 ||
            copy_str(c->type, sizeof(c->type), type) < 0 ||
            copy_str(c->backend, sizeof(c->backend), backend) < 0) {
            seterr(err, errlen, "controller '%s': string too long", id);
            return -1;
        }
        json_get_bool(o, "primary", &c->primary);
        json_get_bool(o, "experimental", &c->experimental);
        c->kind = semantics_controller_kind(type);
        c->pad_index = -1;
        if (c->kind == DEV_UNKNOWN) {
            seterr(err, errlen, "controller '%s': unknown type '%s'", id, type);
            return -1;
        }
        if (strcmp(type, "xbox") == 0 || strcmp(type, "ps4") == 0 ||
            strcmp(type, "ps5") == 0 || strcmp(type, "switch") == 0) {
            bool is_xbox = strcmp(type, "xbox") == 0;
            if (is_xbox) {
                if (strcmp(backend, "uinput") != 0 && strcmp(backend, "usbip") != 0) {
                    seterr(err, errlen, "controller '%s': xbox backend must be uinput or usbip (got '%s')", id, backend);
                    return -1;
                }
            } else {
                if (strcmp(backend, "usbip") != 0) {
                    seterr(err, errlen, "controller '%s': %s requires backend usbip (got '%s')", id, type, backend);
                    return -1;
                }
            }
            c->pad_index = pad_count++;
            if (c->primary) primary_pads++;
            if (cfg->gamepad_controller < 0) cfg->gamepad_controller = cfg->n_controllers;
        } else if (strcmp(type, "keyboard") == 0) {
            if (strcmp(backend, "uinput") != 0) {
                seterr(err, errlen, "controller '%s': keyboard backend must be uinput", id);
                return -1;
            }
            kbd_count++;
            if (cfg->kbd_controller < 0) cfg->kbd_controller = cfg->n_controllers;
        } else if (strcmp(type, "mouse") == 0) {
            if (strcmp(backend, "touchpad-worker") != 0 && strcmp(backend, "uinput") != 0) {
                seterr(err, errlen, "controller '%s': mouse backend must be touchpad-worker", id);
                return -1;
            }
            mouse_count++;
            if (cfg->mouse_controller < 0) cfg->mouse_controller = cfg->n_controllers;
        }
        cfg->n_controllers++;
    }
    if (primary_pads > 1) {
        seterr(err, errlen, "more than one primary gamepad");
        return -1;
    }
    if (pad_count > 1) {
        for (int i = 0; i < cfg->n_controllers; i++) {
            struct t2k_controller_cfg *cc = &cfg->controllers[i];
            if (cc->kind == DEV_PAD && !cc->primary && !cc->experimental) {
                seterr(err, errlen, "controller '%s': multiple gamepad layouts require experimental=true on non-primary pads", cc->id);
                return -1;
            }
        }
    }
    if (kbd_count > 1) {
        seterr(err, errlen, "only a single virtual keyboard controller is supported");
        return -1;
    }
    if (mouse_count > 1) {
        seterr(err, errlen, "only a single virtual mouse controller is supported");
        return -1;
    }
    if (pad_count == 1 && primary_pads == 0)
        cfg->controllers[cfg->gamepad_controller].primary = true;
    return 0;
}

static int parse_directions(const struct json_value *v, struct action_spec *a,
                            const char *where, char *err, size_t errlen)
{
    if (!v) return 0;
    if (a->kind != ACT_WASD) {
        seterr(err, errlen, "%s: directions requires keyboard semantic wasd", where);
        return -1;
    }
    if (v->type != JSON_ARRAY || v->u.array.count != 4) {
        seterr(err, errlen,
               "%s: directions must be an array of 4 key names (up, down, left, right)",
               where);
        return -1;
    }
    for (size_t i = 0; i < 4; i++) {
        const struct json_value *it = v->u.array.items[i];
        if (!it || it->type != JSON_STRING) {
            seterr(err, errlen, "%s: directions[%zu] must be a key name string", where, i);
            return -1;
        }
        int code = semantics_keycode(it->u.string);
        if (code < 0) {
            seterr(err, errlen, "%s: unknown key '%s' in directions[%zu]",
                   where, it->u.string, i);
            return -1;
        }
        a->directions[i] = code;
    }
    return 0;
}

static int validate_control_options(const struct t2k_control *c,
                                    const char *where, char *err, size_t errlen)
{
    const struct action_spec *a = &c->action;
    bool menu = !strcmp(c->action_name, "open_menu");
    bool fixed_gui = !strcmp(c->action_name, "toggle_gui");
    if (c->draggable && ((c->type != CTL_LAYER_SWITCH && !menu && !fixed_gui) || c->swipe)) {
        seterr(err, errlen, "%s: draggable requires a layer switch without swipe or a menu button", where);
        return -1;
    }
    if (c->swipe && (menu || fixed_gui || !strncmp(c->action_name, "edit_", 5))) {
        seterr(err, errlen, "%s: editor commands cannot use swipe", where);
        return -1;
    }
    if (c->follow_mouse) {
        if (c->type != CTL_BUTTON || a->kind != ACT_MOUSE_BTN) {
            seterr(err, errlen, "%s: follow_mouse requires a mouse button control", where);
            return -1;
        }
        if (c->toggle) {
            seterr(err, errlen, "%s: follow_mouse cannot be combined with toggle", where);
            return -1;
        }
        if (c->repeat_ms > 0) {
            seterr(err, errlen, "%s: follow_mouse cannot be combined with repeat_ms", where);
            return -1;
        }
    }
    if (c->toggle) {
        if (c->type != CTL_BUTTON) {
            seterr(err, errlen, "%s: toggle is only valid on button controls", where);
            return -1;
        }
        if (a->kind != ACT_KEY && a->kind != ACT_PAD_KEY && a->kind != ACT_TRIGGER &&
            a->kind != ACT_HAT_DIR && a->kind != ACT_MOUSE_BTN && a->kind != ACT_COMBO) {
            seterr(err, errlen, "%s: toggle is not supported for this semantic", where);
            return -1;
        }
    }
    if (c->repeat_ms > 0) {
        if (c->type != CTL_BUTTON) {
            seterr(err, errlen, "%s: repeat_ms is only valid on button controls", where);
            return -1;
        }
        if (c->toggle) {
            seterr(err, errlen, "%s: repeat_ms cannot be combined with toggle", where);
            return -1;
        }
        if (c->follow_mouse) {
            seterr(err, errlen, "%s: repeat_ms cannot be combined with follow_mouse", where);
            return -1;
        }
        if (a->kind != ACT_KEY && a->kind != ACT_PAD_KEY && a->kind != ACT_TRIGGER &&
            a->kind != ACT_HAT_DIR && a->kind != ACT_MOUSE_BTN &&
            a->kind != ACT_MOUSE_WHEEL && a->kind != ACT_COMBO) {
            seterr(err, errlen, "%s: repeat_ms is not supported for this semantic", where);
            return -1;
        }
    }
    if (c->swipe && c->type != CTL_BUTTON && c->type != CTL_LAYER_SWITCH) {
        seterr(err, errlen,
               "%s: swipe is only valid on button or layer_switch_button controls", where);
        return -1;
    }
    return 0;
}

static int parse_control(const struct json_value *o, struct t2k_control *c,
                         const struct t2k_config *cfg, struct t2k_orientation *orient,
                         char *err, size_t errlen)
{
    if (!o || o->type != JSON_OBJECT) {
        seterr(err, errlen, "control must be an object");
        return -1;
    }
    const char *id = json_get_string(o, "id");
    const char *uuid = json_get_string(o, "uuid");
    const char *type_s = json_get_string(o, "type");
    if (!id || !uuid || !type_s) {
        seterr(err, errlen, "control needs id, uuid, type");
        return -1;
    }
    if (copy_str(c->id, sizeof(c->id), id) < 0 ||
        copy_str(c->uuid, sizeof(c->uuid), uuid) < 0) {
        seterr(err, errlen, "control '%s': id/uuid too long", id);
        return -1;
    }
    char where[160];
    snprintf(where, sizeof(where), "%s/%s", orient->name, id);
    for (int i = 0; i < orient->n_layers; i++) {
        for (int j = 0; j < orient->layers[i].n_controls; j++) {
            if (strcmp(orient->layers[i].controls[j].id, id) == 0) {
                seterr(err, errlen, "%s: duplicate control id in orientation", where);
                return -1;
            }
            if (strcmp(orient->layers[i].controls[j].uuid, uuid) == 0) {
                seterr(err, errlen, "%s: duplicate control uuid in orientation", where);
                return -1;
            }
        }
    }
    if (strcmp(type_s, "button") == 0) c->type = CTL_BUTTON;
    else if (strcmp(type_s, "joystick") == 0) c->type = CTL_JOYSTICK;
    else if (strcmp(type_s, "dpad") == 0) c->type = CTL_DPAD;
    else if (strcmp(type_s, "touchpad") == 0) c->type = CTL_TOUCHPAD;
    else if (strcmp(type_s, "layer_switch_button") == 0 ||
             strcmp(type_s, "layer_switch") == 0) c->type = CTL_LAYER_SWITCH;
    else {
        seterr(err, errlen, "%s: unknown control type '%s'", where, type_s);
        return -1;
    }
    if (json_object_get(o, "visible_when")) {
        const char *v = json_get_string(o, "visible_when");
        if (v && !strcmp(v, "camera")) c->visibility = T2K_CAMERA_ONLY;
        else if (v && !strcmp(v, "gui")) c->visibility = T2K_GUI_ONLY;
        else if (!v || strcmp(v, "always")) {
            seterr(err, errlen, "%s: visible_when must be always, gui or camera", where);
            return -1;
        }
    }
    c->bold = true;
    c->draggable = !strcmp(id, "menu") && c->type == CTL_LAYER_SWITCH;
    if (!option_bool(o, "bold", &c->bold, err, errlen) ||
        !option_bool(o, "italic", &c->italic, err, errlen) ||
        !option_bool(o, "draggable", &c->draggable, err, errlen)) return -1;
    if (json_object_get(o, "corners")) {
        if (!json_get_int(o, "corners", &c->corners) || c->corners < 0 || c->corners > 15) {
            seterr(err, errlen, "%s: corners must be a mask from 0 to 15", where);
            return -1;
        }
        c->has_corners = true;
    }
    if (json_object_get(o, "text_rotation")) {
        if (!json_get_int(o, "text_rotation", &c->text_rotation) ||
            c->text_rotation < 0 || c->text_rotation > 270 || c->text_rotation % 90 ||
            (c->text_rotation && c->type != CTL_BUTTON && c->type != CTL_LAYER_SWITCH)) {
            seterr(err, errlen, "%s: text_rotation requires a button and 0/90/180/270 degrees", where);
            return -1;
        }
    }
    if (json_object_get(o, "text_align")) {
        const char *align = json_get_string(o, "text_align");
        if (align && !strcmp(align, "left")) c->text_align = -1;
        else if (align && !strcmp(align, "right")) c->text_align = 1;
        else if (!align || strcmp(align, "center")) {
            seterr(err, errlen, "%s: invalid text_align", where);
            return -1;
        }
    }
    const char *label = json_get_string(o, "label");
    if (label) {
        if (copy_str(c->label, sizeof(c->label), label) < 0) {
            seterr(err, errlen, "%s: label too long", where);
            return -1;
        }
    } else {
        snprintf(c->label, sizeof(c->label), "%s", id);
    }
    if (parse_rect(json_object_get(o, "rect"), &c->rect, err, errlen, where) < 0)
        return -1;

    c->sensitivity = 1.0;
    c->deadzone = (c->type == CTL_DPAD) ? 0.30 : 0.08;
    c->slip_margin = 0.04;
    c->hysteresis_deg = 12.0;
    if (json_get_number(o, "sensitivity", &c->sensitivity)) {
        if (c->sensitivity < 0.1 || c->sensitivity > 4.0) {
            seterr(err, errlen, "%s: sensitivity out of range 0.1..4.0", where);
            return -1;
        }
    }
    if (json_get_number(o, "deadzone", &c->deadzone)) {
        if (c->deadzone < 0.0 || c->deadzone > 0.9) {
            seterr(err, errlen, "%s: deadzone out of range 0..0.9", where);
            return -1;
        }
    }
    if (json_get_number(o, "slip_margin", &c->slip_margin)) {
        if (c->slip_margin < 0.0 || c->slip_margin > 0.5) {
            seterr(err, errlen, "%s: slip_margin out of range 0..0.5", where);
            return -1;
        }
    }
    if (json_get_number(o, "hysteresis_deg", &c->hysteresis_deg)) {
        if (c->hysteresis_deg < 0.0 || c->hysteresis_deg > 45.0) {
            seterr(err, errlen, "%s: hysteresis_deg out of range 0..45", where);
            return -1;
        }
    }
    if (!option_bool(o, "toggle", &c->toggle, err, errlen) ||
        !option_bool(o, "follow_mouse", &c->follow_mouse, err, errlen) ||
        !option_bool(o, "swipe", &c->swipe, err, errlen))
        return -1;
    if (json_object_get(o, "repeat_ms")) {
        int repeat_ms = 0;
        if (!json_get_int(o, "repeat_ms", &repeat_ms) ||
            (repeat_ms != 0 && (repeat_ms < 50 || repeat_ms > 2000))) {
            seterr(err, errlen, "%s: repeat_ms must be integer 0 or 50..2000", where);
            return -1;
        }
        c->repeat_ms = repeat_ms;
    }

    const char *action_s = json_get_string(o, "action");
    const struct json_value *bind = json_object_get(o, "bind");
    if (c->type == CTL_LAYER_SWITCH) {
        if (bind || action_s) {
            seterr(err, errlen, "%s: layer_switch_button must not have bind/action", where);
            return -1;
        }
        if (json_object_get(o, "directions")) {
            seterr(err, errlen, "%s: directions requires keyboard semantic wasd", where);
            return -1;
        }
        const char *target = json_get_string(o, "target_layer");
        if (!target) {
            seterr(err, errlen, "%s: layer_switch_button needs target_layer", where);
            return -1;
        }
        if (copy_str(c->target_layer, sizeof(c->target_layer), target) < 0) {
            seterr(err, errlen, "%s: target_layer too long", where);
            return -1;
        }
        /* Upgrade only the original shipped MENU shortcuts. User-defined
         * layer switches (including other buttons named menu) stay manual. */
        if (!c->swipe && !strcmp(id, "menu") && !strcmp(target, "gui") &&
            (!strcmp(uuid, "t2k-menu") || !strcmp(uuid, "t2k-pmenu"))) {
            c->type = CTL_BUTTON;
            copy_str(c->action_name, sizeof(c->action_name), "open_menu");
            c->target_layer[0] = 0;
        }
        c->action.kind = ACT_NONE;
        return validate_control_options(c, where, err, errlen);
    }
    if (action_s) {
        if (bind) {
            seterr(err, errlen, "%s: cannot have both bind and action", where);
            return -1;
        }
        if (json_object_get(o, "directions")) {
            seterr(err, errlen, "%s: directions requires keyboard semantic wasd", where);
            return -1;
        }
        if (c->type == CTL_BUTTON && (!strcmp(action_s, "edit_layout") ||
                                      !strcmp(action_s, "edit_settings") ||
                                      !strcmp(action_s, "open_menu") ||
                                      !strcmp(action_s, "toggle_gui"))) {
            if (!strcmp(action_s, "open_menu") && !json_object_get(o, "draggable"))
                c->draggable = true;
            copy_str(c->action_name, sizeof(c->action_name), action_s);
            c->action.kind = ACT_NONE; /* Session commands never inject input. */
            if (!strcmp(action_s, "toggle_gui")) {
                if (!label) snprintf(c->label, sizeof(c->label), "%s", "GUI");
                c->draggable = false;
                c->has_corners = true;
                c->corners = 15;
            }
            return validate_control_options(c, where, err, errlen);
        }
        if (strcmp(action_s, "exit_session") != 0 && strcmp(action_s, "exit") != 0) {
            seterr(err, errlen, "%s: unknown action '%s'", where, action_s);
            return -1;
        }
        if (c->type != CTL_BUTTON) {
            seterr(err, errlen, "%s: exit_session action only valid on button", where);
            return -1;
        }
        copy_str(c->action_name, sizeof(c->action_name), action_s);
        c->action.kind = ACT_EXIT;
        c->auto_exit_label = !label || (!strcmp(label, "EXIT") &&
            (!strcmp(uuid, "t2k-exit") || !strcmp(uuid, "t2k-pexit")));
        json_get_bool(o, "auto_label", &c->auto_exit_label);
        c->action.dev_kind = DEV_SESSION;
        c->dev_kind = DEV_SESSION;
        return validate_control_options(c, where, err, errlen);
    }
    if (!bind || bind->type != JSON_OBJECT) {
        seterr(err, errlen, "%s: missing bind object", where);
        return -1;
    }
    const char *dev = json_get_string(bind, "device");
    const char *sem = json_get_string(bind, "semantic");
    if (!dev || !sem) {
        seterr(err, errlen, "%s: bind needs device and semantic", where);
        return -1;
    }
    int ci = controller_by_id(cfg, dev);
    if (ci < 0) {
        seterr(err, errlen, "%s: bind references unknown controller '%s'", where, dev);
        return -1;
    }
    if (copy_str(c->device_id, sizeof(c->device_id), dev) < 0 ||
        copy_str(c->semantic, sizeof(c->semantic), sem) < 0) {
        seterr(err, errlen, "%s: bind string too long", where);
        return -1;
    }
    c->dev_kind = cfg->controllers[ci].kind;
    if (semantics_resolve(c->dev_kind, sem, cfg->combo_delay_ms, &c->action, err, errlen) < 0) {
        char inner[256];
        snprintf(inner, sizeof(inner), "%s: %s", where, err ? err : "bad semantic");
        if (err && errlen) snprintf(err, errlen, "%s", inner);
        return -1;
    }
    c->action.controller_index = ci;
    c->action.pad_index = cfg->controllers[ci].pad_index;
    /* control type vs semantic compatibility */
    switch (c->type) {
    case CTL_JOYSTICK:
        if (c->action.kind != ACT_JOYSTICK && c->action.kind != ACT_WASD) {
            seterr(err, errlen, "%s: joystick control must bind left_stick, right_stick or keyboard wasd", where);
            return -1;
        }
        break;
    case CTL_TOUCHPAD:
        if (c->action.kind != ACT_TOUCHPAD) {
            seterr(err, errlen, "%s: touchpad control must bind touchpad", where);
            return -1;
        }
        break;
    case CTL_DPAD:
        if (c->action.kind != ACT_DPAD && c->action.kind != ACT_HAT_DIR &&
            c->action.kind != ACT_WASD) {
            seterr(err, errlen, "%s: dpad control must bind dpad, dpad_* or keyboard wasd", where);
            return -1;
        }
        if (c->action.kind == ACT_HAT_DIR) {
            /* directional-zone dpad acts like a button on one hat direction */
            c->action.kind = ACT_HAT_DIR;
        }
        break;
    case CTL_BUTTON:
        if (c->action.kind == ACT_TOUCHPAD || c->action.kind == ACT_WASD || c->action.kind == ACT_JOYSTICK || c->action.kind == ACT_DPAD) {
            seterr(err, errlen, "%s: button cannot bind touchpad/stick/dpad analog semantic", where);
            return -1;
        }
        break;
    default:
        break;
    }

    const struct json_value *dirs = json_object_get(o, "directions");
    const struct json_value *bind_dirs = json_object_get(bind, "directions");
    if (dirs && bind_dirs) {
        seterr(err, errlen, "%s: directions specified both on control and bind", where);
        return -1;
    }
    if (!dirs) dirs = bind_dirs;
    if (parse_directions(dirs, &c->action, where, err, errlen) < 0)
        return -1;
    return validate_control_options(c, where, err, errlen);
}

static bool parse_touchscreens(const struct json_value *root,
                               struct t2k_config *cfg,
                               char *err, size_t errlen)
{
    const struct json_value *arr = json_object_get(root, "touchscreens");
    if (!arr) return true;
    if (arr->type != JSON_ARRAY ||
        arr->u.array.count > T2K_MAX_TOUCHSCREEN_BINDINGS) {
        seterr(err, errlen, "touchscreens must be an array of up to %d entries",
               T2K_MAX_TOUCHSCREEN_BINDINGS);
        return false;
    }
    for (size_t i = 0; i < arr->u.array.count; i++) {
        const struct json_value *o = arr->u.array.items[i];
        if (!o || o->type != JSON_OBJECT) {
            seterr(err, errlen, "touchscreens[%zu] must be an object", i);
            return false;
        }
        const char *device = json_get_string(o, "device");
        const char *output = json_get_string(o, "output");
        if (!device || !*device || !output || !*output) {
            seterr(err, errlen,
                   "touchscreens[%zu] needs nonempty device and output strings", i);
            return false;
        }
        if (strlen(device) >= sizeof(cfg->touchscreens[0].device) ||
            strlen(output) >= sizeof(cfg->touchscreens[0].output)) {
            seterr(err, errlen, "touchscreens[%zu]: device/output too long", i);
            return false;
        }
        for (int j = 0; j < cfg->n_touchscreens; j++) {
            if (strcmp(cfg->touchscreens[j].device, device) == 0) {
                seterr(err, errlen,
                       "touchscreens[%zu]: duplicate device match '%s'", i, device);
                return false;
            }
        }
        snprintf(cfg->touchscreens[cfg->n_touchscreens].device,
                 sizeof(cfg->touchscreens[0].device), "%s", device);
        snprintf(cfg->touchscreens[cfg->n_touchscreens].output,
                 sizeof(cfg->touchscreens[0].output), "%s", output);
        cfg->n_touchscreens++;
    }
    return true;
}

/* Old bundled layouts used an overlay layer as the session menu. Only
 * migrate its known shortcuts, leaving unrelated custom layers intact. */
static void upgrade_menu_layer(struct t2k_orientation *orient)
{
    int index = t2k_config_find_layer(orient, "gui");
    if (index < 0) return;
    struct t2k_layer *gui = &orient->layers[index];
    if ((strcmp(gui->uuid, "t2k-lgui") && strcmp(gui->uuid, "t2k-plgui")) ||
        strcmp(gui->visible_when, "layer_active:gui")) return;
    int kept = 0;
    for (int i = 0; i < gui->n_controls; ++i) {
        struct t2k_control *c = &gui->controls[i];
        const char *u = c->uuid;
        if (((!strcmp(u, "t2k-resume") || !strcmp(u, "t2k-presume")) &&
             c->type == CTL_LAYER_SWITCH && !strcmp(c->target_layer, "main")) ||
            ((!strcmp(u, "t2k-exit") || !strcmp(u, "t2k-pexit")) &&
             (!strcmp(c->action_name, "exit_session") || !strcmp(c->action_name, "exit"))) ||
            ((!strcmp(u, "t2k-landscape-edit_layout") || !strcmp(u, "t2k-portrait-edit_layout")) &&
             !strcmp(c->action_name, "edit_layout")) ||
            ((!strcmp(u, "t2k-landscape-edit_settings") || !strcmp(u, "t2k-portrait-edit_settings")) &&
             !strcmp(c->action_name, "edit_settings"))) continue;
        if (c->visibility == T2K_ALWAYS) c->visibility = T2K_GUI_ONLY;
        c->local_index = kept;
        gui->controls[kept++] = *c;
    }
    orient->n_controls -= gui->n_controls - kept;
    gui->n_controls = kept;
    copy_str(gui->visible_when, sizeof(gui->visible_when), "always");
    for (int li = 0; li < orient->n_layers; ++li) {
        struct t2k_layer *l = &orient->layers[li];
        for (int i = 0; i < l->n_controls; ++i) {
            struct t2k_control *c = &l->controls[i];
            if (c->type != CTL_LAYER_SWITCH || strcmp(c->target_layer, "gui")) continue;
            c->type = CTL_BUTTON;
            c->swipe = false;
            c->target_layer[0] = 0;
            copy_str(c->action_name, sizeof(c->action_name), "open_menu");
        }
    }
}

static int parse_orientation(const struct json_value *orient_val, const char *name,
                             struct t2k_orientation *orient,
                             const struct t2k_config *cfg, char *err, size_t errlen)
{
    memset(orient, 0, sizeof(*orient));
    snprintf(orient->name, sizeof(orient->name), "%s", name);
    if (!orient_val || orient_val->type != JSON_OBJECT) {
        seterr(err, errlen, "orientation '%s': not an object", name);
        return -1;
    }
    orient->touch_rotation = strcmp(name, "portrait") == 0 ? 90 : 0;
    if (json_object_get(orient_val, "touch_rotation")) {
        int rot = 0;
        if (!json_get_int(orient_val, "touch_rotation", &rot) ||
            (rot != 0 && rot != 90 && rot != 180 && rot != 270)) {
            seterr(err, errlen, "orientation '%s': touch_rotation must be 0/90/180/270", name);
            return -1;
        }
        orient->touch_rotation = rot;
    }
    const struct json_value *layers = json_object_get(orient_val, "layers");
    if (!layers || layers->type != JSON_ARRAY || layers->u.array.count == 0) {
        seterr(err, errlen, "orientation '%s': missing non-empty layers array", name);
        return -1;
    }
    if (layers->u.array.count > T2K_MAX_LAYERS) {
        seterr(err, errlen, "orientation '%s': too many layers (max %d)", name, T2K_MAX_LAYERS);
        return -1;
    }
    for (size_t li = 0; li < layers->u.array.count; li++) {
        const struct json_value *lo = layers->u.array.items[li];
        if (!lo || lo->type != JSON_OBJECT) {
            seterr(err, errlen, "orientation '%s': layer[%zu] not object", name, li);
            return -1;
        }
        struct t2k_layer *layer = &orient->layers[orient->n_layers];
        const char *id = json_get_string(lo, "id");
        const char *uuid = json_get_string(lo, "uuid");
        if (!id || !uuid) {
            seterr(err, errlen, "orientation '%s': layer[%zu] needs id and uuid", name, li);
            return -1;
        }
        if (copy_str(layer->id, sizeof(layer->id), id) < 0 ||
            copy_str(layer->uuid, sizeof(layer->uuid), uuid) < 0) {
            seterr(err, errlen, "orientation '%s': layer id/uuid too long", name);
            return -1;
        }
        for (int k = 0; k < orient->n_layers; k++) {
            if (strcmp(orient->layers[k].id, id) == 0) {
                seterr(err, errlen, "orientation '%s': duplicate layer id '%s'", name, id);
                return -1;
            }
        }
        const char *vis = json_get_string(lo, "visible_when");
        if (!vis) vis = "always";
        if (copy_str(layer->visible_when, sizeof(layer->visible_when), vis) < 0) {
            seterr(err, errlen, "orientation '%s': layer '%s': visible_when too long", name, id);
            return -1;
        }
        layer->visible_trigger_layer = -1;
        layer->n_controls = 0;
        const struct json_value *ctls = json_object_get(lo, "controls");
        if (!ctls || ctls->type != JSON_ARRAY) {
            seterr(err, errlen, "orientation '%s': layer '%s': missing controls array", name, id);
            return -1;
        }
        if (ctls->u.array.count > T2K_MAX_CONTROLS / 2) {
            seterr(err, errlen, "orientation '%s': layer '%s': too many controls", name, id);
            return -1;
        }
        for (size_t ci = 0; ci < ctls->u.array.count; ci++) {
            if (orient->n_controls >= T2K_MAX_CONTROLS) {
                seterr(err, errlen, "orientation '%s': too many controls (max %d)", name, T2K_MAX_CONTROLS);
                return -1;
            }
            struct t2k_control *c = &layer->controls[layer->n_controls];
            const struct json_value *co = ctls->u.array.items[ci];
            const char *cid = (co && co->type == JSON_OBJECT) ? json_get_string(co, "id") : NULL;
            const char *cuuid = (co && co->type == JSON_OBJECT) ? json_get_string(co, "uuid") : NULL;
            if (cid && cuuid) {
                for (int ck = 0; ck < layer->n_controls; ck++) {
                    if (strcmp(layer->controls[ck].id, cid) == 0) {
                        seterr(err, errlen, "orientation '%s': duplicate control id '%s' in layer '%s'",
                               name, cid, layer->id);
                        return -1;
                    }
                    if (strcmp(layer->controls[ck].uuid, cuuid) == 0) {
                        seterr(err, errlen, "orientation '%s': duplicate control uuid '%s' in layer '%s'",
                               name, cuuid, layer->id);
                        return -1;
                    }
                }
            }
            if (parse_control(co, c, cfg, orient, err, errlen) < 0)
                return -1;
            bool auto_label = false;
            json_get_bool(co, "auto_label", &auto_label);
            if (!strcmp(c->semantic, "start") && !strcmp(c->label, "Xbox Menu") &&
                auto_label && c->action.controller_index >= 0 &&
                !strcmp(cfg->controllers[c->action.controller_index].type, "xbox"))
                copy_str(c->label, sizeof(c->label), "Menu");
            c->layer_index = orient->n_layers;
            c->local_index = layer->n_controls;
            layer->n_controls++;
            orient->n_controls++;
        }
        orient->n_layers++;
    }
    upgrade_menu_layer(orient);
    /* Legacy menu shortcuts are replaced by one session-owned icon. */
    for (int li = 0; li < orient->n_layers; ++li) {
        struct t2k_layer *layer = &orient->layers[li];
        int kept = 0;
        for (int ci = 0; ci < layer->n_controls; ++ci) {
            struct t2k_control *c = &layer->controls[ci];
            if (!strcmp(c->action_name, "open_menu")) continue;
            c->local_index = kept;
            if (ci != kept) layer->controls[kept] = *c;
            ++kept;
        }
        orient->n_controls -= layer->n_controls - kept;
        layer->n_controls = kept;
    }
    /* Resolve layer visibility references and validation of targets */
    for (int li = 0; li < orient->n_layers; li++) {
        struct t2k_layer *layer = &orient->layers[li];
        if (!strcmp(layer->visible_when, "camera")) {
            layer->visibility = T2K_CAMERA_ONLY;
        } else if (!strcmp(layer->visible_when, "gui")) {
            layer->visibility = T2K_GUI_ONLY;
        } else if (strcmp(layer->visible_when, "always") != 0) {
            if (strncmp(layer->visible_when, "layer_active:", 13) != 0) {
                seterr(err, errlen, "orientation '%s': layer '%s': visible_when must be always, camera, gui or layer_active:<id>",
                       name, layer->id);
                return -1;
            }
            const char *want = layer->visible_when + 13;
            int found = -1;
            for (int k = 0; k < orient->n_layers; k++)
                if (strcmp(orient->layers[k].id, want) == 0) { found = k; break; }
            if (found < 0) {
                seterr(err, errlen, "orientation '%s': layer '%s': visible_when references unknown layer '%s'",
                       name, layer->id, want);
                return -1;
            }
            layer->visible_trigger_layer = found;
        }
        for (int ci = 0; ci < layer->n_controls; ci++) {
            struct t2k_control *c = &layer->controls[ci];
            if (c->type == CTL_LAYER_SWITCH) {
                int target = -1;
                for (int k = 0; k < orient->n_layers; k++)
                    if (strcmp(orient->layers[k].id, c->target_layer) == 0) { target = k; break; }
                if (target < 0) {
                    seterr(err, errlen, "orientation '%s': control '%s': target_layer '%s' not found",
                           name, c->id, c->target_layer);
                    return -1;
                }
            }
        }
    }
    /* Exclusive axes may be reused across mutually exclusive scenes, but
     * never by two controls visible at the same time. */
    for (int active = 0; active < orient->n_layers; active++) {
        for (int camera = 0; camera <= 1; camera++) {
            unsigned used[T2K_MAX_CONTROLLERS] = {0};
            for (int li = 0; li < orient->n_layers; li++) {
                const struct t2k_layer *layer = &orient->layers[li];
                if (!t2k_layer_matches(layer, active, camera))
                    continue;
                for (int ci = 0; ci < layer->n_controls; ci++) {
                    const struct t2k_control *c = &layer->controls[ci];
                    if (!t2k_scene_matches(c->visibility, camera)) continue;
                    unsigned bit;
                    if (c->action.kind == ACT_JOYSTICK)
                        bit = c->action.joy_axis_x == ABS_X ? 1u : 2u;
                    else if (c->action.kind == ACT_DPAD) bit = 4u;
                    else if (c->action.kind == ACT_TOUCHPAD) bit = 8u;
                    else continue;
                    int slot = c->action.controller_index;
                    if (slot < 0 || slot >= T2K_MAX_CONTROLLERS) return -1;
                    if (used[slot] & bit) {
                        seterr(err, errlen, "orientation '%s': duplicate stick/dpad/touchpad control binding at %s/%s (%s, %s)",
                               name, layer->id, c->id, c->device_id, c->semantic);
                        return -1;
                    }
                    used[slot] |= bit;
                }
            }
        }
    }
    return 0;
}

int t2k_config_parse(const char *json_text, struct t2k_config *cfg, char *err, size_t errlen)
{
    memset(cfg, 0, sizeof(*cfg));
    if (err && errlen) err[0] = '\0';
    cfg->gamepad_controller = cfg->kbd_controller = cfg->mouse_controller = -1;
    cfg->touch_mode = T2K_TOUCHPAD;
    char jerr[256] = "";
    struct json_value *root = json_parse(json_text, jerr, sizeof(jerr));
    if (!root) {
        seterr(err, errlen, "%s", jerr[0] ? jerr : "invalid JSON");
        return -1;
    }
    if (root->type != JSON_OBJECT) {
        seterr(err, errlen, "layout root must be an object");
        json_free(root);
        return -1;
    }
    const char *schema = json_get_string(root, "schema");
    if (!schema) schema = "touch2key.layout";
    if (strcmp(schema, "touch2key.layout") != 0) {
        seterr(err, errlen, "unsupported schema '%s'", schema);
        json_free(root);
        return -1;
    }
    copy_str(cfg->schema, sizeof(cfg->schema), schema);
    int version = 0;
    if (!json_get_int(root, "version", &version) || version != 1) {
        seterr(err, errlen, "missing or unsupported version (expected 1)");
        json_free(root);
        return -1;
    }
    cfg->version = version;
    const char *name = json_get_string(root, "name");
    copy_str(cfg->name, sizeof(cfg->name), name ? name : "unnamed");
    const char *skin = json_get_string(root, "hint_skin");
    if (!skin) skin = "xbox";
    if (strcmp(skin, "xbox") != 0 && strcmp(skin, "ps4") != 0 &&
        strcmp(skin, "ps5") != 0 && strcmp(skin, "switch") != 0) {
        seterr(err, errlen, "unsupported hint_skin '%s'", skin);
        json_free(root);
        return -1;
    }
    copy_str(cfg->hint_skin, sizeof(cfg->hint_skin), skin);
    const char *tmode = json_get_string(root, "touch_mode");
    if (json_object_get(root, "touch_mode") && !tmode) {
        seterr(err, errlen, "touch_mode must be a string");
        json_free(root);
        return -1;
    }
    if (!parse_pointer(root, &cfg->pointer, err, errlen)) {
        json_free(root);
        return -1;
    }
    if (tmode) {
        enum t2k_touch_mode parsed;
        if (t2k_parse_touch_mode(tmode, &parsed) < 0) {
            seterr(err, errlen, "touch_mode must be 'touchpad', 'touchscreen', or 'touchscreen_blocked' (got '%s')", tmode);
            json_free(root);
            return -1;
        }
        cfg->touch_mode = parsed;
    }
    cfg->combo_delay_ms = 30;
    if (json_object_get(root, "combo_delay_ms")) {
        int cd = 30;
        if (!json_get_int(root, "combo_delay_ms", &cd) || cd < 1 || cd > 1000) {
            seterr(err, errlen, "combo_delay_ms must be integer 1..1000");
            json_free(root);
            return -1;
        }
        cfg->combo_delay_ms = cd;
    }
    bool vibration = true;
    if (!option_bool(root, "vibration", &vibration, err, errlen)) {
        json_free(root);
        return -1;
    }
    if (!parse_touchscreens(root, cfg, err, errlen)) {
        json_free(root);
        t2k_config_free(cfg);
        return -1;
    }
    if (parse_controllers(root, cfg, err, errlen) < 0) {
        json_free(root);
        t2k_config_free(cfg);
        return -1;
    }
    cfg->vibration = vibration && t2k_config_supports_vibration(cfg);
    const struct json_value *ors = json_object_get(root, "orientations");
    if (!ors || ors->type != JSON_OBJECT) {
        seterr(err, errlen, "missing orientations object");
        json_free(root);
        t2k_config_free(cfg);
        return -1;
    }
    const struct json_value *land = json_object_get(ors, "landscape");
    const struct json_value *port = json_object_get(ors, "portrait");
    if (!land && !port) {
        seterr(err, errlen, "orientations needs landscape and/or portrait");
        json_free(root);
        t2k_config_free(cfg);
        return -1;
    }
    if (land) {
        if (parse_orientation(land, "landscape", &cfg->orientations[cfg->n_orientations], cfg, err, errlen) < 0) {
            json_free(root);
            t2k_config_free(cfg);
            return -1;
        }
        cfg->n_orientations++;
    }
    if (port) {
        if (parse_orientation(port, "portrait", &cfg->orientations[cfg->n_orientations], cfg, err, errlen) < 0) {
            json_free(root);
            t2k_config_free(cfg);
            return -1;
        }
        cfg->n_orientations++;
    }
    /* cross-orientation uuid uniqueness */
    for (int oi = 0; oi < cfg->n_orientations; oi++) {
        struct t2k_orientation *o = &cfg->orientations[oi];
        for (int li = 0; li < o->n_layers; li++) {
            struct t2k_layer *l = &o->layers[li];
            for (int ci = 0; ci < l->n_controls; ci++) {
                struct t2k_control *c = &l->controls[ci];
                for (int oj = oi; oj < cfg->n_orientations; oj++) {
                    struct t2k_orientation *o2 = &cfg->orientations[oj];
                    for (int lj = (oj == oi ? li : 0); lj < o2->n_layers; lj++) {
                        struct t2k_layer *l2 = &o2->layers[lj];
                        for (int cj = (oj == oi && lj == li ? ci + 1 : 0); cj < l2->n_controls; cj++) {
                            if (strcmp(l2->controls[cj].uuid, c->uuid) == 0) {
                                seterr(err, errlen, "duplicate control uuid '%s' across layout", c->uuid);
                                json_free(root);
                                t2k_config_free(cfg);
                                return -1;
                            }
                        }
                    }
                }
            }
        }
    }
    json_free(root);
    return 0;
}

/* The quick menu changes just one field. Preserve the original document,
 * including unknown properties, formatting, and unsaved runtime positions. */
int t2k_save_touch_mode(const char *path, const char *dest, const struct stat *expected,
                        enum t2k_touch_mode mode, char *err, size_t errlen)
{
    if (err && errlen) err[0] = 0;
    if (!path || !expected || mode < T2K_TOUCHPAD || mode > T2K_TOUCHSCREEN_BLOCKED) {
        seterr(err, errlen, "无效的布局或触摸模式");
        return -1;
    }
    char resolved[PATH_MAX], tmp[PATH_MAX];
    bool same = dest && !strcmp(path, dest);
    if (same) dest = realpath(path, resolved);
    if (!dest || snprintf(tmp, sizeof(tmp), "%s.XXXXXX", dest) >= (int)sizeof(tmp)) {
        seterr(err, errlen, "布局保存路径不可用");
        return -1;
    }
    char *text = t2k_read_file(path, NULL, err, errlen);
    if (!text) return -1;
    int result = -1;
    struct json_value *root = json_parse(text, err, errlen);
    if (!root || root->type != JSON_OBJECT) {
        seterr(err, errlen, "布局文档无效");
        goto done;
    }
    const struct json_pair *field = NULL;
    for (size_t i = 0; i < root->u.object.count; ++i) {
        const struct json_pair *pair = &root->u.object.pairs[i];
        if (strcmp(pair->key, "touch_mode")) continue;
        if (field) {
            seterr(err, errlen, "布局中有重复的 touch_mode");
            goto done;
        }
        field = pair;
    }
    const char *name = t2k_touch_mode_name(mode);
    size_t begin = field ? field->value_start : (size_t)(strchr(text, '{') - text + 1);
    size_t end = field ? field->value_end : begin;
    int fd = mkstemp(tmp);
    if (fd < 0) goto io_error;
    bool ok = (!same || fchmod(fd, expected->st_mode & 0777) == 0) &&
        dprintf(fd, "%.*s%s\"%s\"%s%s", (int)begin, text,
                field ? "" : "\n  \"touch_mode\": ", name,
                field || !root->u.object.count ? "" : ",", text + end) >= 0 &&
        fsync(fd) == 0;
    if (close(fd)) ok = false;
    if (ok) {
        struct stat current;
        if (stat(path, &current) || current.st_dev != expected->st_dev ||
            current.st_ino != expected->st_ino || current.st_size != expected->st_size ||
            current.st_ctim.tv_sec != expected->st_ctim.tv_sec ||
            current.st_ctim.tv_nsec != expected->st_ctim.tv_nsec) {
            seterr(err, errlen, "布局文件已改变，请先重新加载");
        } else if (same ? rename(tmp, dest) == 0 : link(tmp, dest) == 0) {
            result = 0;
        }
    }
    int saved = errno;
    if (result || !same) unlink(tmp);
    errno = saved;
    if (result == 0) goto done;
io_error:
    seterr(err, errlen, "无法保存触摸模式：%s", strerror(errno));
done:
    json_free(root);
    free(text);
    return result;
}

int t2k_config_load(const char *path, struct t2k_config *cfg, char *err, size_t errlen)
{
    char ferr[256] = "";
    char *text = t2k_read_file(path, NULL, ferr, sizeof(ferr));
    if (!text) {
        seterr(err, errlen, "%s", ferr[0] ? ferr : "cannot read config");
        return -1;
    }
    int rc = t2k_config_parse(text, cfg, err, errlen);
    free(text);
    return rc;
}

void t2k_config_free(struct t2k_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
}

int t2k_config_orientation_index(const struct t2k_config *cfg, int screen_w, int screen_h)
{
    const char *want = (screen_h > screen_w) ? "portrait" : "landscape";
    for (int i = 0; i < cfg->n_orientations; i++)
        if (strcmp(cfg->orientations[i].name, want) == 0) return i;
    if (cfg->n_orientations > 0) return 0;
    return -1;
}

int t2k_config_find_layer(const struct t2k_orientation *o, const char *id)
{
    for (int i = 0; i < o->n_layers; i++)
        if (strcmp(o->layers[i].id, id) == 0) return i;
    return -1;
}

int t2k_config_pad_count(const struct t2k_config *cfg)
{
    if (!cfg) return 1;
    int n = 0;
    for (int i = 0; i < cfg->n_controllers; i++)
        if (cfg->controllers[i].kind == DEV_PAD) n++;
    return n;
}

bool t2k_config_requires_usbip(const struct t2k_config *cfg)
{
    if (!cfg) return false;
    for (int i = 0; i < cfg->n_controllers; i++) {
        const struct t2k_controller_cfg *c = &cfg->controllers[i];
        if (c->kind == DEV_PAD && strcmp(c->backend, "usbip") == 0) return true;
    }
    return false;
}

bool t2k_config_supports_vibration(const struct t2k_config *cfg)
{
    return t2k_config_requires_usbip(cfg);
}

const char *t2k_touch_mode_name(enum t2k_touch_mode m)
{
    switch (m) {
    case T2K_TOUCHPAD: return "touchpad";
    case T2K_TOUCHSCREEN: return "touchscreen";
    case T2K_TOUCHSCREEN_BLOCKED: return "touchscreen_blocked";
    default: return "unknown";
    }
}

int t2k_parse_touch_mode(const char *name, enum t2k_touch_mode *out)
{
    if (!name || !out) return -1;
    if (strcmp(name, "touchpad") == 0) { *out = T2K_TOUCHPAD; return 0; }
    if (strcmp(name, "touchscreen") == 0) { *out = T2K_TOUCHSCREEN; return 0; }
    if (strcmp(name, "touchscreen_blocked") == 0 ||
        strcmp(name, "touchscreen-blocked") == 0) {
        *out = T2K_TOUCHSCREEN_BLOCKED;
        return 0;
    }
    return -1;
}

const char *t2k_control_type_name(enum control_type t)
{
    switch (t) {
    case CTL_BUTTON: return "button";
    case CTL_JOYSTICK: return "joystick";
    case CTL_DPAD: return "dpad";
    case CTL_TOUCHPAD: return "touchpad";
    case CTL_LAYER_SWITCH: return "layer_switch_button";
    }
    return "?";
}

bool t2k_action_is_press_based(const struct action_spec *a)
{
    switch (a->kind) {
    case ACT_KEY:
    case ACT_PAD_KEY:
    case ACT_TRIGGER:
    case ACT_HAT_DIR:
    case ACT_MOUSE_BTN:
    case ACT_MOUSE_WHEEL:
    case ACT_COMBO:
    case ACT_EXIT:
        return true;
    default:
        return false;
    }
}
