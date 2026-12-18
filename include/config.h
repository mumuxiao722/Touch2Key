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
    T2K_TOUCHSCREEN = 1   /* empty areas pass touch through to the application */
};

struct t2k_rect_n {
    double x, y, w, h; /* x/y normalized to screen; w/h relative to short edge */
};

struct t2k_control {
    char id[64];
    char uuid[64];
    char label[32];
    enum control_type type;
    struct t2k_rect_n rect;
    char device_id[32];   /* bind.device, empty for action/layer switch */
    char semantic[96];    /* bind.semantic */
    char target_layer[64];
    char action_name[32];
    double sensitivity;
    double deadzone;
    double slip_margin;
    double hysteresis_deg;
    /* resolved binding */
    enum device_kind dev_kind;
    struct action_spec action;
    int layer_index;
    int local_index;
};

struct t2k_layer {
    char id[64];
    char uuid[64];
    char visible_when[96]; /* "always" or "layer_active:<layer-id>" */
    int visible_trigger_layer; /* -1 = always, else layer index in this orientation */
    struct t2k_control controls[T2K_MAX_CONTROLS / 2];
    int n_controls;
};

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
};

struct t2k_config {
    char schema[64];
    char name[128];
    char hint_skin[32];
    int version;
    int combo_delay_ms;
    enum t2k_touch_mode touch_mode;
    struct t2k_controller_cfg controllers[T2K_MAX_CONTROLLERS];
    int n_controllers;
    struct t2k_orientation orientations[2];
    int n_orientations;
    int gamepad_controller; /* index or -1 */
    int kbd_controller;
    int mouse_controller;
};

int t2k_config_load(const char *path, struct t2k_config *cfg, char *err, size_t errlen);
int t2k_config_parse(const char *json_text, struct t2k_config *cfg, char *err, size_t errlen);
void t2k_config_free(struct t2k_config *cfg);
int t2k_config_orientation_index(const struct t2k_config *cfg, int screen_w, int screen_h);
int t2k_config_find_layer(const struct t2k_orientation *o, const char *id);
const char *t2k_control_type_name(enum control_type t);
bool t2k_action_is_press_based(const struct action_spec *a);

#endif
