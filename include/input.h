/* Touch input engine: receives compositor-local touch events (surface pixels).
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_INPUT_H
#define T2K_INPUT_H

#include <stdbool.h>
#include <stdint.h>
#include "config.h"
#include "state.h"
#include "output.h"
#include "worker.h"

struct t2k_combo_run {
    bool active;
    int acquired;
    int next_idx;
    uint64_t next_due_ms;
    uint64_t repeat_due_ms;
};

struct t2k_finger {
    bool assigned;
    bool bg_touchpad;   /* touch started on empty area -> worker touchpad */
    bool output_pressed;
    bool canceled;
    int slot_index;
    int orient_idx;
    int layer_idx;
    int rt_idx;
    const struct t2k_control *ctl;
    double last_fx, last_fy;
    double origin_px, origin_py;
    int tip_last_lx, tip_last_ly;
    bool tip_last_valid;
    /* control behavior state */
    bool press_counted;         /* this finger currently owns cr->press_count */
    bool action_swipe_pending;      /* swipe control not yet past threshold */
    bool action_triggered;          /* action activation has fired for this touch */
    bool action_latched;            /* this touch latched a toggle control */
    bool action_follow_mouse;       /* relative worker slot active for follow_mouse */
    uint64_t action_repeat_due_ms;  /* next hold-repeat pulse, 0=none */
    struct t2k_combo_run combo;
};

struct t2k_slot {
    bool present;
    bool f_new_contact;
    bool f_up;
    bool f_cancel;
    bool f_pos_set;
    int touch_id;
    double x, y;        /* latest surface-local pixel coordinates */
    double down_x, down_y; /* coordinates at touch-down (hit test origin) */
    double last_x, last_y;
    struct t2k_finger fg;
};

#define T2K_MAX_JOY_ANIMS 8
#define T2K_JOY_RETURN_MS 120

struct t2k_joy_anim {
    bool active;
    bool started;
    struct action_spec action;
    double start_x, start_y;
    uint64_t start_ms;
};

struct t2k_ctl_action_state {
    bool toggled;
    struct t2k_combo_run combo;
};

struct t2k_input {
    const struct t2k_config *cfg;
    struct t2k_state *state;
    struct t2k_outputs *out;
    struct t2k_worker *worker;
    struct action_spec menu_keys;
    struct t2k_combo_run menu_run;
    struct action_spec menu_mouse_action;
    bool menu_mouse_active;
    uint64_t menu_mouse_release_ms;
    bool tap_managed;
    /* While the in-game UI is open in touchpad mode, every screen touch is
     * a touchpad gesture: never hit-test layout controls or emit game keys. */
    bool touchpad_only;
    bool action_cancel_pending;
    struct t2k_ctl_action_state actions[2][T2K_MAX_CONTROLS];
    struct t2k_slot slots[T2K_MAX_SLOTS];
    struct t2k_joy_anim joy_anims[T2K_MAX_JOY_ANIMS];
    uint64_t last_resize_seq;
    uint64_t frame_count;
    void (*request_exit)(void *ud);
    void *exit_ud;
    void (*notify)(void *ud);
    void *notify_ud;
};

void t2k_input_init(struct t2k_input *in, const struct t2k_config *cfg,
                    struct t2k_state *state, struct t2k_outputs *out,
                    struct t2k_worker *worker);
void t2k_input_set_exit_cb(struct t2k_input *in, void (*cb)(void *), void *ud);
void t2k_input_set_notify(struct t2k_input *in, void (*cb)(void *), void *ud);

/* Wayland wl_touch event mapping (surface-local logical pixel coordinates).
 * Events are accumulated until t2k_input_touch_frame(). */
void t2k_input_set_camera(struct t2k_input *in, bool camera);
void t2k_input_touch_down(struct t2k_input *in, int id, double x, double y);
void t2k_input_touch_move(struct t2k_input *in, int id, double x, double y);
void t2k_input_touch_up(struct t2k_input *in, int id);
void t2k_input_touch_cancel(struct t2k_input *in);
void t2k_input_touch_frame(struct t2k_input *in, uint64_t now_ms);
const struct t2k_control *t2k_input_control_at(struct t2k_input *in, double x, double y);
bool t2k_input_point_hits_control(struct t2k_input *in, double x, double y);

bool t2k_input_send_keys(struct t2k_input *in, const char *semantic, uint64_t now_ms);

/* Advance combo timers and resize detection; returns next due time (ms, 0=none). */
uint64_t t2k_input_tick(struct t2k_input *in, uint64_t now_ms);
/* Cancel all active touches and release all outputs/worker touchpad slots. */
void t2k_input_release_all(struct t2k_input *in);
/* Release held controls/gamepad buttons on focus loss while keeping an active
 * background touchpad gesture (empty-area swipe) alive, so crossing windows
 * does not interrupt pointer movement. */
void t2k_input_release_controls(struct t2k_input *in);
void t2k_input_toggle_controls(struct t2k_input *in);

#endif
