/* Touchscreen protocol-B input engine (testable, no thread dependency).
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_INPUT_H
#define T2K_INPUT_H

#include <linux/input.h>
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
};

struct t2k_finger {
    bool assigned;
    bool output_pressed;
    bool canceled;
    int slot_index;
    int orient_idx;
    int layer_idx;
    int rt_idx;
    const struct t2k_control *ctl;
    double last_fx, last_fy;
    double origin_px, origin_py;
    int last_raw_x, last_raw_y;
    int tip_last_lx, tip_last_ly;
    bool tip_last_valid;
    struct t2k_combo_run combo;
};

struct t2k_slot {
    bool present;
    int tid;
    int raw_x, raw_y;
    bool f_new_contact;
    bool f_up;
    bool f_pos_set;
    struct t2k_finger fg;
};

struct t2k_input {
    const struct t2k_config *cfg;
    struct t2k_state *state;
    struct t2k_outputs *out;
    struct t2k_worker *worker;
    int cur_slot;
    struct t2k_slot slots[T2K_MAX_SLOTS];
    int abs_x_min, abs_x_max;
    int abs_y_min, abs_y_max;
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
void t2k_input_set_absinfo(struct t2k_input *in, int min_x, int max_x, int min_y, int max_y);
void t2k_input_set_exit_cb(struct t2k_input *in, void (*cb)(void *), void *ud);
void t2k_input_set_notify(struct t2k_input *in, void (*cb)(void *), void *ud);
/* Feed one evdev event. Frame work happens on SYN_REPORT (or explicit flush). */
void t2k_input_handle_event(struct t2k_input *in, const struct input_event *ev, uint64_t now_ms);
void t2k_input_flush_frame(struct t2k_input *in, uint64_t now_ms);
/* Advance combo timers and resize detection; returns next due time (ms, 0=none). */
uint64_t t2k_input_tick(struct t2k_input *in, uint64_t now_ms);
/* Cancel all active fingers and release all outputs/worker touchpad slots. */
void t2k_input_release_all(struct t2k_input *in);
/* Rotate normalized coordinates for orientation touch_rotation. */
void t2k_rotate_norm(double nx, double ny, int rotation, double *ox, double *oy);

#endif
