/* Layout v1 configuration model for touch2key.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_CONFIG_H
#define T2K_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include "semantics.h"

#define T2K_MAX_CONTROLLERS 8
#define T2K_MAX_LAYERS 8
#define T2K_MAX_CONTROLS 96
#define T2K_MAX_SLOTS 16

enum control_type {
    CTL_BUTTON = 0,
    CTL_JOYSTICK,
    CTL_DPAD,
    CTL_TOUCHPAD,
    CTL_LAYER_SWITCH
};

enum t2k_touch_mode {
    T2K_TOUCHPAD = 0,     /* empty areas slide the virtual mouse (default) */
    T2K_TOUCHSCREEN = 1,  /* direct GUI positioning and relative camera motion */
    T2K_TOUCHSCREEN_BLOCKED = 2 /* like touchscreen cursor/mouse, but empty-area touches are swallowed by the overlay window (no app passthrough, no touchpad slide) */
};

enum t2k_visibility { T2K_ALWAYS, T2K_GUI_ONLY, T2K_CAMERA_ONLY };

#define T2K_MAX_GESTURE_WINDOWS 32
#define T2K_MAX_TOUCHSCREEN_BINDINGS 16

struct t2k_touchscreen_binding {
    char device[128]; /* device name, sysname/devnode, or udev KEY=VALUE */
    char output[64];  /* target output name */
};

struct t2k_gesture {
    bool enabled;
    int tap, hold;   /* BTN_LEFT, BTN_RIGHT or 0 */
    int hold_ms;
};

struct t2k_gesture_rule {
    char app_id[128], title[128];
    struct t2k_gesture gui, camera;
};

struct t2k_pointer_options {
    int cursor_idle_hide_ms;
    bool hide_on_touch;
    bool tap_to_click, two_finger_right_click, double_tap_right_click, tap_drag;
    int double_tap_ms;
    bool gestures_enabled;
    struct t2k_gesture_rule defaults;
    struct t2k_gesture_rule windows[T2K_MAX_GESTURE_WINDOWS];
    int n_windows;
};

const struct t2k_gesture *t2k_gesture_for(const struct t2k_pointer_options *opts,
                                         const char *app_id, const char *title, bool camera);

struct t2k_rect_n {
    double x, y, w, h; /* x/y normalized to screen; w/h relative to short edge */
};

struct t2k_control {
    char id[64];
    char uuid[64];
    char label[96];
    bool bold, italic, draggable, has_corners, auto_exit_label;
    int corners; /* TL=1 TR=2 BR=4 BL=8 */
    int text_rotation; /* clockwise degrees, rect and corners are screen-relative */
    int text_align; /* -1 left, 0 center, 1 right */
    enum control_type type;
    enum t2k_visibility visibility;
    struct t2k_rect_n rect;
    char device_id[32];   /* bind.device, empty for action/layer switch */
    char semantic[96];    /* bind.semantic */
    char target_layer[64];
    char action_name[32];
    double sensitivity;
    double deadzone;
    double slip_margin;
    double hysteresis_deg;
    /* optional control behavior */
    bool toggle;         /* tap latches on; next tap releases */
    bool follow_mouse;   /* keep mouse button held and move relatively when dragged */
    bool swipe;          /* trigger only after dragging past the deadzone threshold */
    int repeat_ms;       /* 0 = single-shot; 50..2000 = hold-to-repeat interval */
    /* resolved binding */
    enum device_kind dev_kind;
    struct action_spec action;
    int layer_index;
    int local_index;
};

struct t2k_layer {
    char id[64];
    char uuid[64];
    char visible_when[96]; /* always, camera, gui, or layer_active:<id> */
    enum t2k_visibility visibility;
    int visible_trigger_layer; /* -1 = independent of the manual layer */
    struct t2k_control controls[T2K_MAX_CONTROLS / 2];
    int n_controls;
};

static inline bool t2k_scene_matches(enum t2k_visibility visibility, bool camera)
{
    return visibility == T2K_ALWAYS ||
           visibility == (camera ? T2K_CAMERA_ONLY : T2K_GUI_ONLY);
}

static inline bool t2k_layer_matches(const struct t2k_layer *layer, int active, bool camera)
{
    return t2k_scene_matches(layer->visibility, camera) &&
           (layer->visible_trigger_layer < 0 || layer->visible_trigger_layer == active);
}

struct t2k_orientation {
    char name[16];
    int touch_rotation; /* 0/90/180/270 */
    struct t2k_layer layers[T2K_MAX_LAYERS];
    int n_layers;
    int n_controls;
};

struct t2k_controller_cfg {
    char id[32];
    char type[16];
    char backend[24];
    bool primary;
    bool experimental;
    enum device_kind kind;
    int pad_index; /* gamepad slot 0..n-1, -1 for non-gamepad */
};

struct t2k_config {
    char schema[64];
    char name[128];
    char hint_skin[32];
    int version;
    int combo_delay_ms;
    enum t2k_touch_mode touch_mode;
    bool vibration;
    struct t2k_pointer_options pointer;
    struct t2k_controller_cfg controllers[T2K_MAX_CONTROLLERS];
    int n_controllers;
    struct t2k_touchscreen_binding touchscreens[T2K_MAX_TOUCHSCREEN_BINDINGS];
    int n_touchscreens;
    struct t2k_orientation orientations[2];
    int n_orientations;
    int gamepad_controller; /* index or -1 */
    int kbd_controller;
    int mouse_controller;
};

struct stat;
int t2k_save_touch_mode(const char *path, const char *dest, const struct stat *expected,
                        enum t2k_touch_mode mode, char *err, size_t errlen);
int t2k_config_load(const char *path, struct t2k_config *cfg, char *err, size_t errlen);
int t2k_config_parse(const char *json_text, struct t2k_config *cfg, char *err, size_t errlen);
void t2k_config_free(struct t2k_config *cfg);
int t2k_config_orientation_index(const struct t2k_config *cfg, int screen_w, int screen_h);
int t2k_config_find_layer(const struct t2k_orientation *o, const char *id);
int t2k_config_pad_count(const struct t2k_config *cfg);
bool t2k_config_requires_usbip(const struct t2k_config *cfg);
bool t2k_config_supports_vibration(const struct t2k_config *cfg);
const char *t2k_control_type_name(enum control_type t);
const char *t2k_touch_mode_name(enum t2k_touch_mode m);
int t2k_parse_touch_mode(const char *name, enum t2k_touch_mode *out);
bool t2k_action_is_press_based(const struct action_spec *a);

#endif
