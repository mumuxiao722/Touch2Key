/* Semantic action tables for touch2key.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Semantics are independently defined from the mapping notes; Linux key
 * codes come from linux/input-event-codes.h.
 */
#ifndef T2K_SEMANTICS_H
#define T2K_SEMANTICS_H

#include <stddef.h>

enum device_kind {
    DEV_UNKNOWN = 0,
    DEV_KBD,
    DEV_PAD,
    DEV_MOUSE,
    DEV_SESSION
};

enum action_kind {
    ACT_NONE = 0,
    ACT_KEY,         /* keyboard EV_KEY */
    ACT_PAD_KEY,     /* gamepad EV_KEY button */
    ACT_TRIGGER,     /* gamepad absolute trigger 0/255 via button */
    ACT_HAT_DIR,     /* single direction on ABS_HAT0X/Y */
    ACT_DPAD,        /* analog 8-way dpad with hysteresis */
    ACT_WASD,        /* eight-way keyboard joystick */
    ACT_JOYSTICK,    /* absolute stick axes */
    ACT_MOUSE_BTN,   /* explicit mouse button via worker IPC */
    ACT_MOUSE_WHEEL, /* mouse wheel tick via worker IPC */
    ACT_TOUCHPAD,    /* relative pointer region routed to worker */
    ACT_COMBO,       /* ordered keyboard key chord with delay */
    ACT_EXIT         /* exit session */
};

#define T2K_MAX_COMBO_KEYS 4

struct action_spec {
    enum action_kind kind;
    enum device_kind dev_kind;
    int controller_index;  /* index in cfg.controllers[], resolved by config.c */
    int pad_index;         /* gamepad slot 0..n-1, or -1 */
    int key_code;          /* ACT_KEY / ACT_PAD_KEY */
    int axis_code;         /* ACT_TRIGGER / ACT_HAT_DIR */
    int axis_code2;        /* unused */
    int hat_val;           /* ACT_HAT_DIR: -1 or +1 */
    int joy_axis_x;        /* ACT_JOYSTICK */
    int joy_axis_y;
    int mouse_button;      /* ACT_MOUSE_BTN */
    int directions[4];     /* ACT_WASD: up, down, left, right key codes */
    int wheel_delta;       /* ACT_MOUSE_WHEEL: +1 up, -1 down */
    int combo_keys[T2K_MAX_COMBO_KEYS];
    int combo_len;
    int combo_delay_ms;    /* -1 means use config default */
};

enum device_kind semantics_controller_kind(const char *type);
int semantics_resolve(enum device_kind dev, const char *semantic,
                      int default_combo_delay_ms,
                      struct action_spec *out, char *err, size_t errlen);
/* Map a keyboard semantic token (without combo: prefix) to key code. */
int semantics_keycode(const char *name);

#endif
