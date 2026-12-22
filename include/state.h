/* Shared runtime state between input engine and overlay renderer.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_STATE_H
#define T2K_STATE_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include "config.h"

struct t2k_ctl_rt {
    int press_count;
    int active_count;
    int canceled_count;
    bool joy_active;
    bool dpad_active;
    double knob_dx, knob_dy;
    int dir_x, dir_y;
    int tp_count;
};

struct t2k_orient_rt {
    int n_layers;
    int n_controls;
    int layer_first[T2K_MAX_LAYERS];
    int layer_count[T2K_MAX_LAYERS];
    struct t2k_ctl_rt ctls[T2K_MAX_CONTROLS];
};

struct t2k_state {
    pthread_mutex_t lock;
    int screen_w, screen_h;
    bool camera;
    int orient_idx;       /* config orientation index, -1 if none */
    int current_layer[2]; /* active layer index per config orientation */
    struct t2k_orient_rt orients[2];
    /* Session UI lives outside the layout and its control limits. */
    struct t2k_control menu;
    bool menu_moved, controls_hidden;
    uint64_t seq;         /* incremented on any visual change */
    uint64_t resize_seq;  /* incremented on screen size/orientation change */
};

struct t2k_snap_ctl {
    const struct t2k_control *cfg;
    int layer_idx;
    int ctl_idx;
    double rx, ry, rw, rh;
    int press_count;
    int active_count;
    int canceled_count;
    bool joy_active;
    bool dpad_active;
    double knob_dx, knob_dy;
    int dir_x, dir_y;
    int tp_count;
};

struct t2k_snap {
    int w, h;
    int orient_idx;
    int n_layers;
    int n_controls;
    bool layer_visible[T2K_MAX_LAYERS];
    struct t2k_snap_ctl ctls[T2K_MAX_CONTROLS];
    struct t2k_snap_ctl menu;
    bool controls_hidden;
};

void t2k_state_init(struct t2k_state *st, const struct t2k_config *cfg);
void t2k_state_move_menu(struct t2k_state *st, double x, double y);
void t2k_state_destroy(struct t2k_state *st);
void t2k_ctl_rect(const struct t2k_control *c, int w, int h,
                  double *rx, double *ry, double *rw, double *rh);
bool t2k_control_visible(const struct t2k_control *ctl, bool camera);
bool t2k_layer_visible(const struct t2k_orientation *o, int layer_idx, int current_layer, bool camera);
int t2k_rt_find_ctl(const struct t2k_orientation *o, const struct t2k_orient_rt *rt,
                    int layer_idx, int local_idx, int *out_rt_idx);
int t2k_initial_layer(const struct t2k_orientation *o);
void t2k_state_set_screen(struct t2k_state *st, const struct t2k_config *cfg, int w, int h);
void t2k_state_snapshot(struct t2k_state *st, const struct t2k_config *cfg, struct t2k_snap *snap);
void t2k_state_reset_visual(struct t2k_orient_rt *rt);

#endif
