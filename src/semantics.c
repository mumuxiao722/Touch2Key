/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "semantics.h"
#include <ctype.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <string.h>

enum device_kind semantics_controller_kind(const char *type)
{
    if (!type) return DEV_UNKNOWN;
    if (strcmp(type, "xbox") == 0 || strcmp(type, "ps4") == 0 ||
        strcmp(type, "ps5") == 0 || strcmp(type, "switch") == 0)
        return DEV_PAD;
    if (strcmp(type, "keyboard") == 0) return DEV_KBD;
    if (strcmp(type, "mouse") == 0) return DEV_MOUSE;
    return DEV_UNKNOWN;
}

int semantics_keycode(const char *name)
{
    if (!name || !*name) return -1;
    if (name[1] == '\0') {
        char c = (char)tolower((unsigned char)name[0]);
        static const int letters[26] = {
            KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I,
            KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R,
            KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z
        };
        static const int digits[10] = {
            KEY_0, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9
        };
        if (c >= 'a' && c <= 'z') return letters[c - 'a'];
        if (c >= '0' && c <= '9') return digits[c - '0'];
    }
    struct kv { const char *name; int code; };
    static const struct kv table[] = {
        {"space", KEY_SPACE}, {"escape", KEY_ESC}, {"esc", KEY_ESC},
        {"enter", KEY_ENTER}, {"return", KEY_ENTER}, {"tab", KEY_TAB},
        {"backspace", KEY_BACKSPACE}, {"delete", KEY_DELETE}, {"insert", KEY_INSERT},
        {"home", KEY_HOME}, {"end", KEY_END}, {"pageup", KEY_PAGEUP}, {"pagedown", KEY_PAGEDOWN},
        {"up", KEY_UP}, {"down", KEY_DOWN}, {"left", KEY_LEFT}, {"right", KEY_RIGHT},
        {"left_shift", KEY_LEFTSHIFT}, {"right_shift", KEY_RIGHTSHIFT},
        {"left_ctrl", KEY_LEFTCTRL}, {"left_control", KEY_LEFTCTRL},
        {"right_ctrl", KEY_RIGHTCTRL}, {"right_control", KEY_RIGHTCTRL},
        {"left_alt", KEY_LEFTALT}, {"right_alt", KEY_RIGHTALT},
        {"left_meta", KEY_LEFTMETA}, {"right_meta", KEY_RIGHTMETA},
        {"minus", KEY_MINUS}, {"equal", KEY_EQUAL}, {"comma", KEY_COMMA},
        {"period", KEY_DOT}, {"dot", KEY_DOT}, {"slash", KEY_SLASH},
        {"semicolon", KEY_SEMICOLON}, {"apostrophe", KEY_APOSTROPHE},
        {"grave", KEY_GRAVE}, {"leftbrace", KEY_LEFTBRACE}, {"rightbrace", KEY_RIGHTBRACE},
        {"backslash", KEY_BACKSLASH},
        {"f1", KEY_F1}, {"f2", KEY_F2}, {"f3", KEY_F3}, {"f4", KEY_F4},
        {"f5", KEY_F5}, {"f6", KEY_F6}, {"f7", KEY_F7}, {"f8", KEY_F8},
        {"f9", KEY_F9}, {"f10", KEY_F10}, {"f11", KEY_F11}, {"f12", KEY_F12},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (strcmp(name, table[i].name) == 0) return table[i].code;
    }
    return -1;
}

static int resolve_combo(const char *rest, int default_delay,
                         struct action_spec *out, char *err, size_t errlen)
{
    char buf[128];
    if (strlen(rest) >= sizeof(buf)) {
        snprintf(err, errlen, "combo semantic too long");
        return -1;
    }
    snprintf(buf, sizeof(buf), "%s", rest);
    out->kind = ACT_COMBO;
    out->combo_len = 0;
    out->combo_delay_ms = default_delay;
    char *save = NULL;
    char *tok = strtok_r(buf, "+", &save);
    while (tok) {
        while (*tok == ' ') tok++;
        int code = semantics_keycode(tok);
        if (code < 0) {
            snprintf(err, errlen, "unknown key '%s' in combo", tok);
            return -1;
        }
        if (out->combo_len >= T2K_MAX_COMBO_KEYS) {
            snprintf(err, errlen, "combo has too many keys (max %d)", T2K_MAX_COMBO_KEYS);
            return -1;
        }
        out->combo_keys[out->combo_len++] = code;
        tok = strtok_r(NULL, "+", &save);
    }
    if (out->combo_len < 2) {
        snprintf(err, errlen, "combo needs at least 2 keys");
        return -1;
    }
    return 0;
}

int semantics_resolve(enum device_kind dev, const char *semantic,
                      int default_combo_delay_ms,
                      struct action_spec *out, char *err, size_t errlen)
{
    memset(out, 0, sizeof(*out));
    out->dev_kind = dev;
    if (!semantic || !*semantic) {
        snprintf(err, errlen, "missing semantic");
        return -1;
    }
    if (strcmp(semantic, "exit_session") == 0 || strcmp(semantic, "exit") == 0) {
        out->kind = ACT_EXIT;
        out->dev_kind = DEV_SESSION;
        return 0;
    }
    if (strncmp(semantic, "combo:", 6) == 0) {
        if (dev != DEV_KBD) {
            snprintf(err, errlen, "combo semantic is only supported on keyboard devices");
            return -1;
        }
        if (resolve_combo(semantic + 6, default_combo_delay_ms, out, err, errlen) < 0)
            return -1;
        return 0;
    }
    if (dev == DEV_KBD) {
        if (strcmp(semantic, "wasd") == 0) {
            out->kind = ACT_WASD;
            out->directions[0] = KEY_W;
            out->directions[1] = KEY_S;
            out->directions[2] = KEY_A;
            out->directions[3] = KEY_D;
            return 0;
        }
        int code = semantics_keycode(semantic);
        if (code < 0) {
            snprintf(err, errlen, "unknown keyboard semantic '%s'", semantic);
            return -1;
        }
        out->kind = ACT_KEY;
        out->key_code = code;
        return 0;
    }
    if (dev == DEV_PAD) {
        if (strcmp(semantic, "south") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_SOUTH; return 0; }
        if (strcmp(semantic, "east") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_EAST; return 0; }
        if (strcmp(semantic, "west") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_WEST; return 0; }
        if (strcmp(semantic, "north") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_NORTH; return 0; }
        if (strcmp(semantic, "left_bumper") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_TL; return 0; }
        if (strcmp(semantic, "right_bumper") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_TR; return 0; }
        if (strcmp(semantic, "back") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_SELECT; return 0; }
        if (strcmp(semantic, "start") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_START; return 0; }
        if (strcmp(semantic, "guide") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_MODE; return 0; }
        if (strcmp(semantic, "left_stick_click") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_THUMBL; return 0; }
        if (strcmp(semantic, "right_stick_click") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_THUMBR; return 0; }
        if (strcmp(semantic, "touchpad_click") == 0) { out->kind = ACT_PAD_KEY; out->key_code = BTN_TOUCH; return 0; }
        if (strcmp(semantic, "mic_mute") == 0) { out->kind = ACT_PAD_KEY; out->key_code = KEY_MICMUTE; return 0; }
        /* Switch Pro's Capture button shares MISC1 with DualSense mic mute. */
        if (strcmp(semantic, "capture") == 0) { out->kind = ACT_PAD_KEY; out->key_code = KEY_MICMUTE; return 0; }
        if (strcmp(semantic, "left_trigger") == 0) { out->kind = ACT_TRIGGER; out->axis_code = ABS_Z; return 0; }
        if (strcmp(semantic, "right_trigger") == 0) { out->kind = ACT_TRIGGER; out->axis_code = ABS_RZ; return 0; }
        if (strcmp(semantic, "left_stick") == 0) {
            out->kind = ACT_JOYSTICK; out->joy_axis_x = ABS_X; out->joy_axis_y = ABS_Y; return 0;
        }
        if (strcmp(semantic, "right_stick") == 0) {
            out->kind = ACT_JOYSTICK; out->joy_axis_x = ABS_RX; out->joy_axis_y = ABS_RY; return 0;
        }
        if (strcmp(semantic, "dpad") == 0) { out->kind = ACT_DPAD; return 0; }
        if (strcmp(semantic, "dpad_up") == 0) { out->kind = ACT_HAT_DIR; out->axis_code = ABS_HAT0Y; out->hat_val = -1; return 0; }
        if (strcmp(semantic, "dpad_down") == 0) { out->kind = ACT_HAT_DIR; out->axis_code = ABS_HAT0Y; out->hat_val = 1; return 0; }
        if (strcmp(semantic, "dpad_left") == 0) { out->kind = ACT_HAT_DIR; out->axis_code = ABS_HAT0X; out->hat_val = -1; return 0; }
        if (strcmp(semantic, "dpad_right") == 0) { out->kind = ACT_HAT_DIR; out->axis_code = ABS_HAT0X; out->hat_val = 1; return 0; }
        snprintf(err, errlen, "unknown gamepad semantic '%s'", semantic);
        return -1;
    }
    if (dev == DEV_MOUSE) {
        if (strcmp(semantic, "left_button") == 0) { out->kind = ACT_MOUSE_BTN; out->mouse_button = BTN_LEFT; return 0; }
        if (strcmp(semantic, "right_button") == 0) { out->kind = ACT_MOUSE_BTN; out->mouse_button = BTN_RIGHT; return 0; }
        if (strcmp(semantic, "middle_button") == 0) { out->kind = ACT_MOUSE_BTN; out->mouse_button = BTN_MIDDLE; return 0; }
        if (strcmp(semantic, "wheel_up") == 0) { out->kind = ACT_MOUSE_WHEEL; out->wheel_delta = 1; return 0; }
        if (strcmp(semantic, "wheel_down") == 0) { out->kind = ACT_MOUSE_WHEEL; out->wheel_delta = -1; return 0; }
        if (strcmp(semantic, "touchpad") == 0) { out->kind = ACT_TOUCHPAD; return 0; }
        snprintf(err, errlen, "unknown mouse semantic '%s'", semantic);
        return -1;
    }
    snprintf(err, errlen, "unknown device semantic combination");
    return -1;
}
