/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "input.h"
#include "util.h"
#include <math.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <string.h>

static double clampd(double v, double lo, double hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static bool joy_anim_matches(const struct t2k_joy_anim *ja, const struct action_spec *a)
{
    return ja->action.pad_index == a->pad_index &&
           ja->action.joy_axis_x == a->joy_axis_x &&
           ja->action.joy_axis_y == a->joy_axis_y;
}

static bool joy_anim_active_for(const struct t2k_input *in, const struct action_spec *a)
{
    for (int i = 0; i < T2K_MAX_JOY_ANIMS; i++)
        if (in->joy_anims[i].active && joy_anim_matches(&in->joy_anims[i], a))
            return true;
    return false;
}

static void joy_anim_cancel_for(struct t2k_input *in, const struct action_spec *a)
{
    for (int i = 0; i < T2K_MAX_JOY_ANIMS; i++)
        if (in->joy_anims[i].active && joy_anim_matches(&in->joy_anims[i], a))
            in->joy_anims[i].active = false;
}

static void joy_anim_start(struct t2k_input *in, const struct action_spec *a,
                           int x, int y)
{
    joy_anim_cancel_for(in, a);
    if (x == 0 && y == 0) {
        t2k_outputs_set_joystick(in->out, a, 0, 0);
        return;
    }
    for (int i = 0; i < T2K_MAX_JOY_ANIMS; i++) {
        struct t2k_joy_anim *ja = &in->joy_anims[i];
        if (ja->active) continue;
        ja->active = true;
        ja->started = false;
        ja->action = *a;
        ja->start_x = x;
        ja->start_y = y;
        ja->start_ms = 0;
        return;
    }
    t2k_outputs_set_joystick(in->out, a, 0, 0);
}

void t2k_input_init(struct t2k_input *in, const struct t2k_config *cfg,
                    struct t2k_state *state, struct t2k_outputs *out,
                    struct t2k_worker *worker)
{
    memset(in, 0, sizeof(*in));
    in->cfg = cfg;
    in->state = state;
    in->out = out;
    in->worker = worker;
}

void t2k_input_set_exit_cb(struct t2k_input *in, void (*cb)(void *), void *ud)
{
    in->request_exit = cb;
    in->exit_ud = ud;
}

void t2k_input_set_notify(struct t2k_input *in, void (*cb)(void *), void *ud)
{
    in->notify = cb;
    in->notify_ud = ud;
}

static void send_tp_flags(struct t2k_input *in, uint32_t type, int slot,
                          int x, int y, int force_flags)
{
    if (!in->worker || in->worker->fd < 0) return;
    struct te_msg m = t2k_te_msg(type);
    if (type == TE_MSG_SLOT_DOWN) {
        const struct t2k_pointer_options *p = &in->cfg->pointer;
        if (!p->tap_to_click || in->tap_managed)
            m.value |= TE_NO_SINGLE;
        if (!p->tap_to_click || !p->two_finger_right_click)
            m.value |= TE_NO_TWO_FINGER;
        if (!p->tap_drag || (m.value & TE_NO_SINGLE))
            m.value |= TE_NO_TAP_DRAG;
        m.value |= force_flags;
    }
    m.slot = slot;
    m.x = x;
    m.y = y;
    (void)t2k_worker_send(in->worker, &m);
}

static void send_tp(struct t2k_input *in, uint32_t type, int slot, int x, int y)
{
    send_tp_flags(in, type, slot, x, y, 0);
}

static void send_wheel(struct t2k_input *in, int delta)
{
    if (!in->worker || in->worker->fd < 0 || delta == 0) return;
    struct te_msg m = t2k_te_msg(TE_MSG_MOUSE_WHEEL);
    m.x = REL_WHEEL;
    m.value = delta;
    (void)t2k_worker_send(in->worker, &m);
}

static int control_occupied_by_other(struct t2k_input *in, int slot_index, int rt_idx)
{
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        if (i == slot_index) continue;
        const struct t2k_finger *f = &in->slots[i].fg;
        if (in->slots[i].present && f->assigned && !f->bg_touchpad && f->rt_idx == rt_idx) return 1;
    }
    return 0;
}

static void combo_run_release(struct t2k_input *in, const struct action_spec *a,
                              struct t2k_combo_run *r)
{
    if (!r->active && r->acquired == 0) return;
    for (int i = r->acquired - 1; i >= 0; i--) {
        if (i >= 0 && i < a->combo_len)
            t2k_outputs_key_release(in->out, a->combo_keys[i]);
    }
    memset(r, 0, sizeof(*r));
}

static void combo_run_begin(struct t2k_input *in, const struct action_spec *a,
                            struct t2k_combo_run *r, uint64_t now_ms)
{
    int delay = a->combo_delay_ms > 0 ? a->combo_delay_ms : in->cfg->combo_delay_ms;
    r->active = true;
    r->acquired = 1;
    r->next_idx = 1;
    r->next_due_ms = now_ms + (uint64_t)delay;
    r->repeat_due_ms = 0;
    t2k_outputs_key_press(in->out, a->combo_keys[0]);
}

static void combo_run_start(struct t2k_input *in, const struct action_spec *a,
                            struct t2k_combo_run *r, uint64_t now_ms)
{
    memset(r, 0, sizeof(*r));
    if (a->kind != ACT_COMBO || a->combo_len <= 0) return;
    combo_run_begin(in, a, r, now_ms);
}

static void combo_run_advance(struct t2k_input *in, const struct action_spec *a,
                              struct t2k_combo_run *r, uint64_t now_ms,
                              int repeat_ms)
{
    if (!r->active || a->kind != ACT_COMBO) return;
    int delay = a->combo_delay_ms > 0 ? a->combo_delay_ms : in->cfg->combo_delay_ms;
    while (r->active && r->next_idx < a->combo_len &&
           now_ms >= r->next_due_ms) {
        t2k_outputs_key_press(in->out, a->combo_keys[r->next_idx]);
        r->acquired++;
        r->next_idx++;
        if (r->next_idx >= a->combo_len) {
            r->next_due_ms = 0;
            if (repeat_ms > 0)
                r->repeat_due_ms = now_ms + (uint64_t)repeat_ms;
            break;
        }
        r->next_due_ms += (uint64_t)delay;
    }
    if (r->active && repeat_ms > 0 && r->repeat_due_ms > 0 &&
        now_ms >= r->repeat_due_ms) {
        for (int i = r->acquired - 1; i >= 0; i--) {
            if (i >= 0 && i < a->combo_len)
                t2k_outputs_key_release(in->out, a->combo_keys[i]);
        }
        r->acquired = 0;
        r->next_idx = 0;
        r->next_due_ms = 0;
        r->repeat_due_ms = 0;
        combo_run_begin(in, a, r, now_ms);
    }
}

/* The quick menu owns no layout control. Use the normal keyboard output,
 * reference counts and combo timer for a single bounded press. */
bool t2k_input_send_keys(struct t2k_input *in, const char *semantic, uint64_t now_ms)
{
    struct action_spec action;
    char error[128];
    if (in->menu_run.active || in->menu_mouse_active) return false;
    if (semantic && !strncmp(semantic, "mouse:", 6)) {
        if (semantics_resolve(DEV_MOUSE, semantic + 6,
                              in->cfg->combo_delay_ms, &action,
                              error, sizeof(error)))
            return false;
        if (action.kind == ACT_MOUSE_WHEEL) {
            if (action.wheel_delta == 0) return false;
            send_wheel(in, action.wheel_delta);
            return true;
        }
        if (action.kind != ACT_MOUSE_BTN) return false;
        in->menu_mouse_action = action;
        in->menu_mouse_active = true;
        in->menu_mouse_release_ms = now_ms + 35;
        t2k_outputs_acquire(in->out, &action);
        return true;
    }
    if (semantics_resolve(DEV_KBD, semantic, in->cfg->combo_delay_ms, &action, error, sizeof(error)))
        return false;
    if (action.kind == ACT_KEY) {
        action.kind = ACT_COMBO;
        action.combo_keys[0] = action.key_code;
        action.combo_len = 1;
    }
    if (action.kind != ACT_COMBO) return false;
    for (int i = 1; i < action.combo_len; i++)
        for (int j = 0; j < i; j++)
            if (action.combo_keys[i] == action.combo_keys[j]) return false;
    in->menu_keys = action;
    combo_run_start(in, &in->menu_keys, &in->menu_run, now_ms);
    if (action.combo_len == 1) in->menu_run.next_due_ms = now_ms + 35;
    return true;
}

static void combo_start(struct t2k_input *in, struct t2k_finger *f, uint64_t now_ms)
{
    if (!f->ctl) return;
    combo_run_start(in, &f->ctl->action, &f->combo, now_ms);
}

static void combo_advance(struct t2k_input *in, struct t2k_finger *f, uint64_t now_ms)
{
    if (!f->ctl) return;
    combo_run_advance(in, &f->ctl->action, &f->combo, now_ms, f->ctl->repeat_ms);
}

static bool action_is_acquirable(const struct action_spec *a)
{
    return a->kind == ACT_KEY || a->kind == ACT_PAD_KEY ||
           a->kind == ACT_TRIGGER || a->kind == ACT_HAT_DIR ||
           a->kind == ACT_MOUSE_BTN;
}

/* Drop the old direction first. Key refcounts let a separate button hold W
 * while a joystick changes direction or returns to its dead zone. */
static void set_wasd(struct t2k_input *in, const struct action_spec *a,
                     struct t2k_ctl_rt *cr, int x, int y)
{
    int up = a->directions[0], down = a->directions[1];
    int left = a->directions[2], right = a->directions[3];
    if (x != cr->dir_x && cr->dir_x)
        t2k_outputs_key_release(in->out, cr->dir_x < 0 ? left : right);
    if (y != cr->dir_y && cr->dir_y)
        t2k_outputs_key_release(in->out, cr->dir_y < 0 ? up : down);
    if (x != cr->dir_x && x)
        t2k_outputs_key_press(in->out, x < 0 ? left : right);
    if (y != cr->dir_y && y)
        t2k_outputs_key_press(in->out, y < 0 ? up : down);
    cr->dir_x = x;
    cr->dir_y = y;
}

static struct t2k_ctl_action_state *action_state(struct t2k_input *in, int oi, int rt_idx)
{
    if (oi < 0 || oi >= 2 || rt_idx < 0 || rt_idx >= T2K_MAX_CONTROLS)
        return NULL;
    return &in->actions[oi][rt_idx];
}

static void action_toggle_release_ctl(struct t2k_input *in, int oi, int rt_idx,
                                  const struct t2k_control *c, bool clear_visual)
{
    struct t2k_ctl_action_state *ps = action_state(in, oi, rt_idx);
    if (!ps || !ps->toggled || !c) return;
    if (c->action.kind == ACT_COMBO) {
        combo_run_release(in, &c->action, &ps->combo);
    } else if (c->action.kind != ACT_NONE) {
        t2k_outputs_release(in->out, &c->action);
    }
    ps->toggled = false;
    memset(&ps->combo, 0, sizeof(ps->combo));
    if (clear_visual && oi >= 0 && oi < in->cfg->n_orientations) {
        struct t2k_orient_rt *rt = &in->state->orients[oi];
        if (rt_idx >= 0 && rt_idx < rt->n_controls &&
            rt->ctls[rt_idx].press_count > 0)
            rt->ctls[rt_idx].press_count--;
    }
}

static bool action_release_all_latches_locked(struct t2k_input *in, int only_oi)
{
    bool any = false;
    for (int oi = 0; oi < in->cfg->n_orientations; oi++) {
        if (only_oi >= 0 && oi != only_oi) continue;
        const struct t2k_orientation *o = &in->cfg->orientations[oi];
        struct t2k_orient_rt *rt = &in->state->orients[oi];
        for (int li = 0; li < o->n_layers; li++) {
            const struct t2k_layer *l = &o->layers[li];
            for (int ci = 0; ci < l->n_controls; ci++) {
                const struct t2k_control *c = &l->controls[ci];
                if (!c->toggle) continue;
                int rt_idx = rt->layer_first[li] + ci;
                struct t2k_ctl_action_state *ps = action_state(in, oi, rt_idx);
                if (ps && ps->toggled) {
                    action_toggle_release_ctl(in, oi, rt_idx, c, true);
                    any = true;
                }
            }
        }
    }
    return any;
}

static void action_prune_hidden_latches_locked(struct t2k_input *in, int oi)
{
    if (oi < 0 || oi >= in->cfg->n_orientations) return;
    const struct t2k_orientation *o = &in->cfg->orientations[oi];
    struct t2k_orient_rt *rt = &in->state->orients[oi];
    int cur = in->state->current_layer[oi];
    for (int li = 0; li < o->n_layers; li++) {
        const struct t2k_layer *l = &o->layers[li];
        for (int ci = 0; ci < l->n_controls; ci++) {
            const struct t2k_control *c = &l->controls[ci];
            if (!c->toggle) continue;
            int rt_idx = rt->layer_first[li] + ci;
            if (!t2k_layer_visible(o, li, cur, in->state->camera) ||
                !t2k_control_visible(c, in->state->camera))
                action_toggle_release_ctl(in, oi, rt_idx, c, true);
        }
    }
}

static void action_toggle_activate_locked(struct t2k_input *in, int slot_idx,
                                      uint64_t now_ms)
{
    struct t2k_finger *f = &in->slots[slot_idx].fg;
    const struct t2k_control *c = f->ctl;
    if (!c) return;
    const struct action_spec *a = &c->action;
    struct t2k_orient_rt *rt = &in->state->orients[f->orient_idx];
    struct t2k_ctl_rt *cr = &rt->ctls[f->rt_idx];
    struct t2k_ctl_action_state *ps = action_state(in, f->orient_idx, f->rt_idx);
    if (!ps) return;
    if (ps->toggled) {
        action_toggle_release_ctl(in, f->orient_idx, f->rt_idx, c, true);
        f->action_latched = false;
        return;
    }
    ps->toggled = true;
    cr->press_count++;
    if (a->kind == ACT_COMBO)
        combo_run_start(in, a, &ps->combo, now_ms);
    else if (a->kind != ACT_NONE)
        t2k_outputs_acquire(in->out, a);
    f->action_latched = true;
}

static void release_finger_action(struct t2k_input *in, int slot_idx, bool cancel)
{
    struct t2k_slot *slot = &in->slots[slot_idx];
    struct t2k_finger *f = &slot->fg;
    if (!f->assigned) return;
    if (f->bg_touchpad) {
        send_tp(in, cancel ? TE_MSG_SLOT_CANCEL : TE_MSG_SLOT_UP, slot_idx, 0, 0);
        f->assigned = false;
        f->bg_touchpad = false;
        memset(&f->combo, 0, sizeof(f->combo));
        return;
    }
    if (!f->ctl) {
        f->assigned = false;
        memset(&f->combo, 0, sizeof(f->combo));
        return;
    }
    const struct t2k_control *c = f->ctl;
    struct t2k_orient_rt *rt = &in->state->orients[f->orient_idx];
    struct t2k_ctl_rt *cr = &rt->ctls[f->rt_idx];
    const struct action_spec *a = &c->action;

    if (f->action_follow_mouse) {
        send_tp(in, cancel ? TE_MSG_SLOT_CANCEL : TE_MSG_SLOT_UP, slot_idx, 0, 0);
        f->action_follow_mouse = false;
        f->tip_last_valid = false;
    }
    f->action_repeat_due_ms = 0;

    if (a->kind == ACT_WASD) {
        set_wasd(in, a, cr, 0, 0);
        cr->joy_active = false;
        cr->dpad_active = false;
        cr->knob_dx = cr->knob_dy = 0;
    } else if (c->type == CTL_JOYSTICK || a->kind == ACT_JOYSTICK) {
        int cx = 0, cy = 0;
        if (t2k_layer_visible(&in->cfg->orientations[f->orient_idx], f->layer_idx,
                              in->state->current_layer[f->orient_idx], in->state->camera) &&
            t2k_control_visible(c, in->state->camera) &&
            t2k_outputs_get_joystick(in->out, a, &cx, &cy) &&
            (cx != 0 || cy != 0)) {
            joy_anim_start(in, a, cx, cy);
        } else {
            joy_anim_cancel_for(in, a);
            t2k_outputs_set_joystick(in->out, a, 0, 0);
        }
        cr->joy_active = false;
        cr->knob_dx = cr->knob_dy = 0;
    } else if (c->type == CTL_DPAD && (a->kind == ACT_DPAD || a->kind == ACT_WASD)) {
        if (cr->dpad_active) {
            t2k_outputs_set_analog_dpad(in->out, a, 0, 0);
            cr->dpad_active = false;
            cr->dir_x = cr->dir_y = 0;
            cr->knob_dx = cr->knob_dy = 0;
        }
    } else if (a->kind == ACT_TOUCHPAD) {
        send_tp(in, cancel ? TE_MSG_SLOT_CANCEL : TE_MSG_SLOT_UP, slot_idx, 0, 0);
        if (cr->tp_count > 0) cr->tp_count--;
    } else if (c->toggle) {
        if (cancel && f->action_latched)
            action_toggle_release_ctl(in, f->orient_idx, f->rt_idx, c, true);
        f->action_latched = false;
        f->output_pressed = false;
    } else {
        if (a->kind == ACT_COMBO)
            combo_run_release(in, a, &f->combo);
        if (f->output_pressed && action_is_acquirable(a))
            t2k_outputs_release(in->out, a);
        f->output_pressed = false;
        if (f->press_counted) {
            if (cr->press_count > 0) cr->press_count--;
            f->press_counted = false;
        }
    }
    if (f->press_counted) {
        if (cr->press_count > 0) cr->press_count--;
        f->press_counted = false;
    }
    if (cr->active_count > 0) cr->active_count--;
    f->assigned = false;
    f->ctl = NULL;
    f->canceled = false;
    f->action_swipe_pending = false;
    f->action_triggered = false;
    f->action_latched = false;
    f->action_follow_mouse = false;
    f->action_repeat_due_ms = 0;
    memset(&f->combo, 0, sizeof(f->combo));
}

static void cancel_hidden_fingers(struct t2k_input *in, int oi)
{
    const struct t2k_orientation *o = &in->cfg->orientations[oi];
    int cur = in->state->current_layer[oi];
    action_prune_hidden_latches_locked(in, oi);
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_finger *f = &in->slots[i].fg;
        if (!in->slots[i].present || !f->assigned || f->bg_touchpad || f->orient_idx != oi) continue;
        if (!t2k_layer_visible(o, f->layer_idx, cur, in->state->camera) ||
            !t2k_control_visible(f->ctl, in->state->camera)) {
            release_finger_action(in, i, true);
        }
    }
}

void t2k_input_set_camera(struct t2k_input *in, bool camera)
{
    struct t2k_state *st = in->state;
    pthread_mutex_lock(&st->lock);
    if (st->camera != camera) {
        st->camera = camera;
        if (st->orient_idx >= 0)
            cancel_hidden_fingers(in, st->orient_idx);
        st->seq++;
    }
    pthread_mutex_unlock(&st->lock);
}

static bool hit_test_locked(struct t2k_input *in, int oi, double fx, double fy,
                            int *out_layer, int *out_local, int *out_rt,
                            const struct t2k_control **out_ctl)
{
    bool hidden = in->state->controls_hidden;
    const struct t2k_orientation *o = &in->cfg->orientations[oi];
    struct t2k_orient_rt *rt = &in->state->orients[oi];
    int cur = in->state->current_layer[oi];
    int w = in->state->screen_w, h = in->state->screen_h;
    for (int li = o->n_layers - 1; li >= 0; li--) {
        if (!hidden && !t2k_layer_visible(o, li, cur, in->state->camera)) continue;
        const struct t2k_layer *layer = &o->layers[li];
        for (int ci = layer->n_controls - 1; ci >= 0; ci--) {
            const struct t2k_control *c = &layer->controls[ci];
            if (hidden) {
                if (strcmp(c->action_name, "toggle_gui")) continue;
            } else if (!t2k_control_visible(c, in->state->camera)) {
                continue;
            }
            double rx, ry, rw, rh;
            t2k_ctl_rect(c, w, h, &rx, &ry, &rw, &rh);
            if (fx >= rx && fx < rx + rw && fy >= ry && fy < ry + rh) {
                *out_layer = li;
                *out_local = ci;
                *out_rt = rt->layer_first[li] + ci;
                *out_ctl = c;
                return true;
            }
        }
    }
    return false;
}

const struct t2k_control *t2k_input_control_at(struct t2k_input *in, double x, double y)
{
    if (!in || !in->state || !in->cfg) return NULL;
    const struct t2k_control *hit = NULL;
    pthread_mutex_lock(&in->state->lock);
    int oi = in->state->orient_idx;
    if (oi >= 0 && oi < in->cfg->n_orientations &&
        in->state->screen_w > 0 && in->state->screen_h > 0) {
        int li = -1, local = -1, rt = -1;
        double mx, my, mw, mh;
        t2k_ctl_rect(&in->state->menu, in->state->screen_w, in->state->screen_h,
                     &mx, &my, &mw, &mh);
        if (x >= mx && x < mx + mw && y >= my && y < my + mh)
            hit = &in->state->menu;
        if (!hit)
            hit_test_locked(in, oi, x, y, &li, &local, &rt, &hit);
    }
    pthread_mutex_unlock(&in->state->lock);
    return hit;
}

bool t2k_input_point_hits_control(struct t2k_input *in, double x, double y)
{
    return t2k_input_control_at(in, x, y) != NULL;
}

static void process_dpad(struct t2k_input *in, struct t2k_finger *f,
                         double fx, double fy, int w, int h, bool initial);

static void process_joystick(struct t2k_input *in, struct t2k_finger *f,
                             double fx, double fy, int w, int h, bool initial)
{
    const struct t2k_control *c = f->ctl;
    struct t2k_orient_rt *rt = &in->state->orients[f->orient_idx];
    struct t2k_ctl_rt *cr = &rt->ctls[f->rt_idx];
    double rx, ry, rw, rh;
    t2k_ctl_rect(c, w, h, &rx, &ry, &rw, &rh);
    double radius = 0.5 * (rw < rh ? rw : rh);
    if (radius <= 0.5) radius = 0.5;
    if (c->action.kind == ACT_WASD) {
        process_dpad(in, f, fx, fy, w, h, initial);
        return;
    }
    double dx = fx - f->origin_px;
    double dy = fy - f->origin_py;
    double dist = sqrt(dx * dx + dy * dy);
    double mag = dist / radius;
    double dead = c->deadzone;
    int ax = 0, ay = 0;
    if (mag > dead && dist > 0.0) {
        double scaled = (mag - dead) / (1.0 - dead);
        scaled *= c->sensitivity;
        if (scaled > 1.0) scaled = 1.0;
        if (scaled < 0.0) scaled = 0.0;
        double ux = dx / dist, uy = dy / dist;
        ax = (int)lround(ux * scaled * 32767.0);
        ay = (int)lround(uy * scaled * 32767.0);
    }
    joy_anim_cancel_for(in, &c->action);
    t2k_outputs_set_joystick(in->out, &c->action, clampi(ax, -32768, 32767), clampi(ay, -32768, 32767));
    if (dist > radius) {
        dx = dx * radius / dist;
        dy = dy * radius / dist;
    }
    cr->knob_dx = dx;
    cr->knob_dy = dy;
}

static double dir_angle_deg(int dx, int dy)
{
    double deg = atan2((double)dy, (double)dx) * 180.0 / M_PI;
    if (deg < 0) deg += 360.0;
    return deg;
}

static void dir_from_idx(int idx, int *dx, int *dy)
{
    static const int dx8[8] = { 1, 1, 0, -1, -1, -1, 0, 1 };
    static const int dy8[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
    idx = ((idx % 8) + 8) % 8;
    *dx = dx8[idx];
    *dy = dy8[idx];
}

static void process_dpad(struct t2k_input *in, struct t2k_finger *f,
                         double fx, double fy, int w, int h, bool initial)
{
    const struct t2k_control *c = f->ctl;
    struct t2k_orient_rt *rt = &in->state->orients[f->orient_idx];
    struct t2k_ctl_rt *cr = &rt->ctls[f->rt_idx];
    double rx, ry, rw, rh;
    t2k_ctl_rect(c, w, h, &rx, &ry, &rw, &rh);
    double cx = rx + rw * 0.5, cy = ry + rh * 0.5;
    double radius = 0.5 * (rw < rh ? rw : rh);
    if (radius <= 0.5) radius = 0.5;
    /* A keyboard stick starts neutral. A d-pad uses its drawn arrows. */
    if (c->type == CTL_JOYSTICK && c->action.kind == ACT_WASD) {
        cx = f->origin_px;
        cy = f->origin_py;
    }
    double dx = fx - cx, dy = fy - cy;
    double dist = sqrt(dx * dx + dy * dy);
    double mag = dist / radius;
    double engage = c->deadzone;
    double release_thr = engage * 0.6;
    int curx = initial ? 0 : cr->dir_x;
    int cury = initial ? 0 : cr->dir_y;
    int newx = curx, newy = cury;
    if (curx == 0 && cury == 0) {
        if (mag >= engage && dist > 0.0) {
            double deg = dir_angle_deg((int)lround(dx * 1000.0), (int)lround(dy * 1000.0));
            dir_from_idx(((int)lround(deg / 45.0)) % 8, &newx, &newy);
        } else {
            newx = newy = 0;
        }
    } else {
        if (mag <= release_thr) {
            newx = newy = 0;
        } else if (dist > 0.0) {
            double deg = dir_angle_deg((int)lround(dx * 1000.0), (int)lround(dy * 1000.0));
            double cur_ang = dir_angle_deg(curx, cury);
            double diff = fabs(deg - cur_ang);
            if (diff > 180.0) diff = 360.0 - diff;
            if (diff > 22.5 + c->hysteresis_deg) {
                int idx = ((int)lround(deg / 45.0)) % 8;
                dir_from_idx(idx, &newx, &newy);
            }
        }
    }
    if (newx != curx || newy != cury || initial) {
        if (c->action.kind == ACT_WASD) {
            set_wasd(in, &c->action, cr, newx, newy);
        } else {
            cr->dir_x = newx;
            cr->dir_y = newy;
            t2k_outputs_set_analog_dpad(in->out, &c->action, newx, newy);
        }
    }
    double kdx = dx, kdy = dy;
    if (dist > radius) {
        kdx = dx * radius / dist;
        kdy = dy * radius / dist;
    }
    cr->knob_dx = kdx;
    cr->knob_dy = kdy;
}

static void finger_activate_locked(struct t2k_input *in, int slot_idx,
                                   uint64_t now_ms)
{
    struct t2k_finger *f = &in->slots[slot_idx].fg;
    if (!f->ctl) return;
    const struct t2k_control *c = f->ctl;
    const struct action_spec *a = &c->action;
    struct t2k_orient_rt *rt = &in->state->orients[f->orient_idx];
    struct t2k_ctl_rt *cr = &rt->ctls[f->rt_idx];

    f->action_swipe_pending = false;
    f->action_triggered = true;

    if (c->type == CTL_LAYER_SWITCH) {
        cr->press_count++;
        f->press_counted = true;
        f->output_pressed = true;
        int target = t2k_config_find_layer(&in->cfg->orientations[f->orient_idx],
                                           c->target_layer);
        if (target >= 0) {
            int old_layer = in->state->current_layer[f->orient_idx];
            in->state->current_layer[f->orient_idx] = target;
            T2K_INFO("layer switch: %s -> %s (control %s)",
                     in->cfg->orientations[f->orient_idx].layers[old_layer].id,
                     in->cfg->orientations[f->orient_idx].layers[target].id, c->id);
            action_prune_hidden_latches_locked(in, f->orient_idx);
            cancel_hidden_fingers(in, f->orient_idx);
        }
        return;
    }
    if (a->kind == ACT_EXIT) {
        cr->press_count++;
        f->press_counted = true;
        f->output_pressed = true;
        T2K_INFO("exit button pressed: control %s", c->id);
        if (in->request_exit) in->request_exit(in->exit_ud);
        return;
    }
    if (c->toggle) {
        action_toggle_activate_locked(in, slot_idx, now_ms);
        return;
    }
    cr->press_count++;
    f->press_counted = true;
    f->output_pressed = true;
    if (c->repeat_ms > 0 && a->kind != ACT_COMBO)
        f->action_repeat_due_ms = now_ms + (uint64_t)c->repeat_ms;
    if (a->kind == ACT_COMBO) {
        combo_start(in, f, now_ms);
    } else if (a->kind == ACT_MOUSE_WHEEL) {
        send_wheel(in, a->wheel_delta);
    } else if (a->kind != ACT_NONE) {
        t2k_outputs_acquire(in->out, a);
        if (c->follow_mouse && a->kind == ACT_MOUSE_BTN) {
            int lx = (int)lround(f->last_fx);
            int ly = (int)lround(f->last_fy);
            send_tp_flags(in, TE_MSG_SLOT_DOWN, slot_idx, lx, ly,
                          TE_NO_SINGLE | TE_NO_TWO_FINGER | TE_NO_TAP_DRAG);
            f->action_follow_mouse = true;
            f->tip_last_lx = lx;
            f->tip_last_ly = ly;
            f->tip_last_valid = true;
        }
    }
}

static bool finger_down_locked(struct t2k_input *in, int slot_idx, uint64_t now_ms)
{
    struct t2k_slot *slot = &in->slots[slot_idx];
    struct t2k_finger *f = &slot->fg;
    int oi = in->state->orient_idx;
    if (oi < 0 || oi >= in->cfg->n_orientations) return false;
    if (in->state->screen_w <= 0 || in->state->screen_h <= 0) return false;
    double fx = slot->down_x, fy = slot->down_y;
    int li = -1, local = -1, rt_idx = -1;
    const struct t2k_control *c = NULL;
    bool hit = !in->touchpad_only &&
               hit_test_locked(in, oi, fx, fy, &li, &local, &rt_idx, &c);
    if (!hit) {
        /* Empty-area touches only drive the touchpad worker in touchpad mode.
         * Direct touches are handled in the session. Blocked mode
         * delivers empty touches to the overlay and swallows
         * them here (no app passthrough, no mouse sliding). */
        if (in->cfg->touch_mode != T2K_TOUCHPAD) return false;
        /* Empty area acts as touchpad (relative mouse via worker), including
         * while another finger holds a joystick. */
        T2K_INFO("input: empty-area touchpad slot=%d at %.0f,%.0f", slot_idx, fx, fy);
        f->assigned = true;
        f->bg_touchpad = true;
        f->output_pressed = false;
        f->canceled = false;
        f->press_counted = false;
        f->action_swipe_pending = false;
        f->action_triggered = false;
        f->action_latched = false;
        f->action_follow_mouse = false;
        f->action_repeat_due_ms = 0;
        f->slot_index = slot_idx;
        f->orient_idx = oi;
        f->ctl = NULL;
        int lx = (int)lround(fx), ly = (int)lround(fy);
        send_tp(in, TE_MSG_SLOT_DOWN, slot_idx, lx, ly);
        f->tip_last_lx = lx;
        f->tip_last_ly = ly;
        f->tip_last_valid = true;
        return false;
    }
    const struct action_spec *a = &c->action;
    if (c->type == CTL_JOYSTICK ||
        (c->type == CTL_DPAD && (a->kind == ACT_DPAD || a->kind == ACT_WASD)) ||
        c->type == CTL_LAYER_SWITCH || c->follow_mouse) {
        if (control_occupied_by_other(in, slot_idx, rt_idx)) return false;
    }
    if ((a->kind == ACT_EXIT || c->toggle) &&
        control_occupied_by_other(in, slot_idx, rt_idx)) return false;

    T2K_INFO("input: control '%s' slot=%d at %.0f,%.0f", c->id, slot_idx, fx, fy);
    f->assigned = true;
    f->bg_touchpad = false;
    f->output_pressed = false;
    f->canceled = false;
    f->press_counted = false;
    f->action_swipe_pending = false;
    f->action_triggered = false;
    f->action_latched = false;
    f->action_follow_mouse = false;
    f->action_repeat_due_ms = 0;
    f->slot_index = slot_idx;
    f->orient_idx = oi;
    f->layer_idx = li;
    f->rt_idx = rt_idx;
    f->ctl = c;
    f->last_fx = fx;
    f->last_fy = fy;
    f->origin_px = fx;
    f->origin_py = fy;
    f->tip_last_valid = false;
    memset(&f->combo, 0, sizeof(f->combo));

    struct t2k_orient_rt *ort = &in->state->orients[oi];
    struct t2k_ctl_rt *cr = &ort->ctls[rt_idx];
    int w = in->state->screen_w, h = in->state->screen_h;

    if (c->type == CTL_LAYER_SWITCH) {
        cr->active_count++;
        if (c->swipe) {
            f->action_swipe_pending = true;
            return true;
        }
        finger_activate_locked(in, slot_idx, now_ms);
        return true;
    }
    if (c->type == CTL_JOYSTICK || a->kind == ACT_JOYSTICK) {
        cr->active_count++;
        cr->joy_active = true;
        process_joystick(in, f, fx, fy, w, h, true);
        return true;
    }
    if (c->type == CTL_DPAD && (a->kind == ACT_DPAD || a->kind == ACT_WASD)) {
        cr->active_count++;
        cr->dpad_active = true;
        cr->dir_x = cr->dir_y = 0;
        process_dpad(in, f, fx, fy, w, h, true);
        return true;
    }
    if (a->kind == ACT_TOUCHPAD) {
        double rx, ry, rw, rh;
        t2k_ctl_rect(c, w, h, &rx, &ry, &rw, &rh);
        int lx = (int)lround(fx - rx);
        int ly = (int)lround(fy - ry);
        send_tp(in, TE_MSG_SLOT_DOWN, slot_idx, lx, ly);
        f->tip_last_lx = lx;
        f->tip_last_ly = ly;
        f->tip_last_valid = true;
        cr->active_count++;
        cr->tp_count++;
        return true;
    }
    cr->active_count++;
    if (c->swipe) {
        f->action_swipe_pending = true;
        return true;
    }
    finger_activate_locked(in, slot_idx, now_ms);
    return true;
}

static bool finger_move_locked(struct t2k_input *in, int slot_idx, uint64_t now_ms)
{
    struct t2k_slot *slot = &in->slots[slot_idx];
    struct t2k_finger *f = &slot->fg;
    if (!f->assigned) return false;
    if (in->state->screen_w <= 0 || in->state->screen_h <= 0) return false;
    double fx = slot->x, fy = slot->y;
    if (f->bg_touchpad) {
        int lx = (int)lround(fx), ly = (int)lround(fy);
        if (!f->tip_last_valid || lx != f->tip_last_lx || ly != f->tip_last_ly) {
            send_tp(in, TE_MSG_SLOT_MOVE, slot_idx, lx, ly);
            f->tip_last_lx = lx;
            f->tip_last_ly = ly;
            f->tip_last_valid = true;
        }
        return false;
    }
    if (!f->ctl) return false;
    if (f->orient_idx != in->state->orient_idx) return false;
    f->last_fx = fx;
    f->last_fy = fy;
    const struct t2k_control *c = f->ctl;
    const struct action_spec *a = &c->action;
    struct t2k_orient_rt *rt = &in->state->orients[f->orient_idx];
    struct t2k_ctl_rt *cr = &rt->ctls[f->rt_idx];
    int w = in->state->screen_w, h = in->state->screen_h;

    if (f->action_follow_mouse) {
        int lx = (int)lround(fx), ly = (int)lround(fy);
        if (!f->tip_last_valid || lx != f->tip_last_lx || ly != f->tip_last_ly) {
            send_tp(in, TE_MSG_SLOT_MOVE, slot_idx, lx, ly);
            f->tip_last_lx = lx;
            f->tip_last_ly = ly;
            f->tip_last_valid = true;
        }
        return true;
    }
    if (f->action_swipe_pending) {
        double dx = fx - f->origin_px;
        double dy = fy - f->origin_py;
        double dist = sqrt(dx * dx + dy * dy);
        double thr = c->deadzone * (double)(w < h ? w : h);
        if (thr < 1.0) thr = 1.0;
        if (dist >= thr)
            finger_activate_locked(in, slot_idx, now_ms);
        return true;
    }
    if (c->type == CTL_LAYER_SWITCH || a->kind == ACT_EXIT) {
        if (!f->canceled && !c->swipe) {
            double rx, ry, rw, rh;
            t2k_ctl_rect(c, w, h, &rx, &ry, &rw, &rh);
            double margin = c->slip_margin * (double)(w < h ? w : h);
            if (fx < rx - margin || fx > rx + rw + margin || fy < ry - margin || fy > ry + rh + margin) {
                f->canceled = true;
                if (f->press_counted) {
                    if (cr->press_count > 0) cr->press_count--;
                    f->press_counted = false;
                }
            }
        }
        return true;
    }
    if (c->type == CTL_JOYSTICK || a->kind == ACT_JOYSTICK) {
        process_joystick(in, f, fx, fy, w, h, false);
        return true;
    }
    if (c->type == CTL_DPAD && (a->kind == ACT_DPAD || a->kind == ACT_WASD)) {
        process_dpad(in, f, fx, fy, w, h, false);
        return true;
    }
    if (a->kind == ACT_TOUCHPAD) {
        double rx, ry, rw, rh;
        t2k_ctl_rect(c, w, h, &rx, &ry, &rw, &rh);
        int lx = (int)lround(fx - rx);
        int ly = (int)lround(fy - ry);
        if (!f->tip_last_valid || lx != f->tip_last_lx || ly != f->tip_last_ly) {
            send_tp(in, TE_MSG_SLOT_MOVE, slot_idx, lx, ly);
            f->tip_last_lx = lx;
            f->tip_last_ly = ly;
            f->tip_last_valid = true;
        }
        return true;
    }
    if (!f->canceled && !c->swipe) {
        double rx, ry, rw, rh;
        t2k_ctl_rect(c, w, h, &rx, &ry, &rw, &rh);
        double margin = c->slip_margin * (double)(w < h ? w : h);
        if (fx < rx - margin || fx > rx + rw + margin || fy < ry - margin || fy > ry + rh + margin) {
            f->canceled = true;
            if (c->toggle) {
                if (f->action_latched) {
                    action_toggle_release_ctl(in, f->orient_idx, f->rt_idx, c, true);
                    f->action_latched = false;
                }
            } else {
                if (a->kind == ACT_COMBO)
                    combo_run_release(in, a, &f->combo);
                else if (f->output_pressed && action_is_acquirable(a))
                    t2k_outputs_release(in->out, a);
                f->output_pressed = false;
                f->action_repeat_due_ms = 0;
                if (f->press_counted) {
                    if (cr->press_count > 0) cr->press_count--;
                    f->press_counted = false;
                }
            }
        }
    }
    return true;
}

static void finger_up_locked(struct t2k_input *in, int slot_idx, bool cancel)
{
    struct t2k_slot *slot = &in->slots[slot_idx];
    struct t2k_finger *f = &slot->fg;
    if (f->assigned) {
        if (cancel) f->canceled = true;
        release_finger_action(in, slot_idx, cancel);
    }
    memset(f, 0, sizeof(*f));
}

static void cancel_resize_locked(struct t2k_input *in)
{
    combo_run_release(in, &in->menu_keys, &in->menu_run);
    action_release_all_latches_locked(in, -1);
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_slot *slot = &in->slots[i];
        if (slot->present && slot->fg.assigned) {
            slot->fg.canceled = true;
            release_finger_action(in, i, true);
        }
    }
    for (int oi = 0; oi < in->cfg->n_orientations; oi++)
        t2k_state_reset_visual(&in->state->orients[oi]);
    in->state->seq++;
}

static void process_active_combos_locked(struct t2k_input *in, uint64_t now_ms, uint64_t *next_due)
{
    uint64_t nd = 0;
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_finger *f = &in->slots[i].fg;
        if (!in->slots[i].present || !f->assigned || !f->combo.active) continue;
        combo_advance(in, f, now_ms);
        if (f->combo.active && f->combo.next_due_ms > 0) {
            if (nd == 0 || f->combo.next_due_ms < nd) nd = f->combo.next_due_ms;
        }
        if (f->combo.active && f->combo.repeat_due_ms > 0) {
            if (nd == 0 || f->combo.repeat_due_ms < nd) nd = f->combo.repeat_due_ms;
        }
    }
    if (next_due && nd > 0 && (*next_due == 0 || nd < *next_due))
        *next_due = nd;
}

static void process_finger_repeats_locked(struct t2k_input *in, uint64_t now_ms,
                                          uint64_t *next_due)
{
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_finger *f = &in->slots[i].fg;
        if (!in->slots[i].present || !f->assigned || f->action_repeat_due_ms == 0)
            continue;
        if (f->canceled || !f->ctl || !f->action_triggered || f->action_swipe_pending) {
            f->action_repeat_due_ms = 0;
            continue;
        }
        const struct t2k_control *c = f->ctl;
        const struct action_spec *a = &c->action;
        if (c->repeat_ms <= 0 || c->toggle) {
            f->action_repeat_due_ms = 0;
            continue;
        }
        if (now_ms >= f->action_repeat_due_ms) {
            if (a->kind == ACT_MOUSE_WHEEL) {
                send_wheel(in, a->wheel_delta);
            } else if (action_is_acquirable(a) && f->output_pressed) {
                t2k_outputs_release(in->out, a);
                t2k_outputs_acquire(in->out, a);
            }
            f->action_repeat_due_ms = now_ms + (uint64_t)c->repeat_ms;
        }
        if (next_due && (*next_due == 0 || f->action_repeat_due_ms < *next_due))
            *next_due = f->action_repeat_due_ms;
    }
}

static void action_combos_advance_locked(struct t2k_input *in, uint64_t now_ms,
                                     uint64_t *next_due)
{
    for (int oi = 0; oi < in->cfg->n_orientations; oi++) {
        const struct t2k_orientation *o = &in->cfg->orientations[oi];
        struct t2k_orient_rt *rt = &in->state->orients[oi];
        for (int li = 0; li < o->n_layers; li++) {
            const struct t2k_layer *l = &o->layers[li];
            for (int ci = 0; ci < l->n_controls; ci++) {
                const struct t2k_control *c = &l->controls[ci];
                if (!c->toggle || c->action.kind != ACT_COMBO) continue;
                int rt_idx = rt->layer_first[li] + ci;
                struct t2k_ctl_action_state *ps = action_state(in, oi, rt_idx);
                if (!ps || !ps->toggled || !ps->combo.active) continue;
                combo_run_advance(in, &c->action, &ps->combo, now_ms, 0);
                if (ps->combo.active && ps->combo.next_due_ms > 0 &&
                    next_due &&
                    (*next_due == 0 || ps->combo.next_due_ms < *next_due))
                    *next_due = ps->combo.next_due_ms;
            }
        }
    }
}

static int find_touch_slot(struct t2k_input *in, int id)
{
    for (int i = 0; i < T2K_MAX_SLOTS; i++)
        if (in->slots[i].present && in->slots[i].touch_id == id) return i;
    return -1;
}

void t2k_input_touch_down(struct t2k_input *in, int id, double x, double y)
{
    int old_idx = find_touch_slot(in, id);
    if (old_idx >= 0) {
        /* A touch id must be unique among active contacts. If the compositor
         * reuses an id whose up event was lost, drop the stale contact so the
         * new touch starts cleanly instead of being ignored forever. */
        struct t2k_slot *old = &in->slots[old_idx];
        finger_up_locked(in, old_idx, true);
        old->present = false;
        old->f_up = false;
        old->f_cancel = false;
        old->f_new_contact = false;
        old->f_pos_set = false;
        old->touch_id = -1;
    }
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_slot *s = &in->slots[i];
        if (s->present || s->f_up || s->f_new_contact) continue;
        memset(s, 0, sizeof(*s));
        s->touch_id = id;
        s->present = true;
        s->f_new_contact = true;
        s->x = s->down_x = clampd(x, 0.0, in->state->screen_w > 0 ? (double)in->state->screen_w : 1e9);
        s->y = s->down_y = clampd(y, 0.0, in->state->screen_h > 0 ? (double)in->state->screen_h : 1e9);
        s->f_pos_set = true;
        return;
    }
}

void t2k_input_touch_move(struct t2k_input *in, int id, double x, double y)
{
    int idx = find_touch_slot(in, id);
    if (idx < 0) return;
    struct t2k_slot *s = &in->slots[idx];
    s->x = clampd(x, 0.0, in->state->screen_w > 0 ? (double)in->state->screen_w : 1e9);
    s->y = clampd(y, 0.0, in->state->screen_h > 0 ? (double)in->state->screen_h : 1e9);
    s->f_pos_set = true;
}

void t2k_input_touch_up(struct t2k_input *in, int id)
{
    int idx = find_touch_slot(in, id);
    if (idx < 0) return;
    struct t2k_slot *s = &in->slots[idx];
    s->present = false;
    s->f_up = true;
    s->f_cancel = false;
    s->f_new_contact = false;
}

void t2k_input_touch_cancel(struct t2k_input *in)
{
    in->action_cancel_pending = true;
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_slot *s = &in->slots[i];
        if (!s->present) continue;
        s->present = false;
        s->f_up = true;
        s->f_cancel = true;
        s->f_new_contact = false;
    }
}

void t2k_input_touch_frame(struct t2k_input *in, uint64_t now_ms)
{
    bool changed = false;
    bool call_notify = false;
    pthread_mutex_lock(&in->state->lock);
    if (in->state->resize_seq != in->last_resize_seq) {
        if (in->last_resize_seq != 0) {
            cancel_resize_locked(in);
            call_notify = true;
        }
        in->last_resize_seq = in->state->resize_seq;
    }
    if (in->action_cancel_pending) {
        in->action_cancel_pending = false;
        if (action_release_all_latches_locked(in, -1)) {
            in->state->seq++;
            call_notify = true;
        }
    }
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_slot *s = &in->slots[i];
        if (s->f_up) {
            bool was_visual = s->fg.assigned && !s->fg.bg_touchpad;
            finger_up_locked(in, i, s->f_cancel);
            s->f_up = false;
            s->f_cancel = false;
            s->touch_id = -1;
            s->f_pos_set = false;
            if (was_visual) changed = true;
        }
    }
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_slot *s = &in->slots[i];
        if (s->f_new_contact && s->present) {
            bool vis = finger_down_locked(in, i, now_ms);
            s->f_new_contact = false;
            s->last_x = s->down_x;
            s->last_y = s->down_y;
            s->f_pos_set = false;
            if (vis) changed = true;
        }
    }
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_slot *s = &in->slots[i];
        struct t2k_finger *f = &s->fg;
        if (!s->present || !f->assigned) {
            s->f_pos_set = false;
            s->last_x = s->x;
            s->last_y = s->y;
            continue;
        }
        if (s->x != s->last_x || s->y != s->last_y) {
            if (finger_move_locked(in, i, now_ms)) changed = true;
            s->last_x = s->x;
            s->last_y = s->y;
        }
        s->f_pos_set = false;
        if (f->combo.active) combo_advance(in, f, now_ms);
    }
    action_combos_advance_locked(in, now_ms, NULL);
    if (changed) {
        in->state->seq++;
        in->frame_count++;
        call_notify = true;
    }
    pthread_mutex_unlock(&in->state->lock);
    if (call_notify && in->notify) in->notify(in->notify_ud);
}

uint64_t t2k_input_tick(struct t2k_input *in, uint64_t now_ms)
{
    uint64_t next = 0;
    bool call_notify = false;
    pthread_mutex_lock(&in->state->lock);
    if (in->state->resize_seq != in->last_resize_seq) {
        if (in->last_resize_seq != 0) {
            cancel_resize_locked(in);
            call_notify = true;
        }
        in->last_resize_seq = in->state->resize_seq;
    }
    if (in->action_cancel_pending) {
        in->action_cancel_pending = false;
        if (action_release_all_latches_locked(in, -1)) {
            in->state->seq++;
            call_notify = true;
        }
    }
    if (in->menu_mouse_active && now_ms >= in->menu_mouse_release_ms) {
        t2k_outputs_release(in->out, &in->menu_mouse_action);
        in->menu_mouse_active = false;
        memset(&in->menu_mouse_action, 0, sizeof(in->menu_mouse_action));
    }
    if (in->menu_mouse_active) next = in->menu_mouse_release_ms;
    struct t2k_combo_run *run = &in->menu_run;
    if (run->active && now_ms >= run->next_due_ms) {
        if (run->acquired == in->menu_keys.combo_len) {
            combo_run_release(in, &in->menu_keys, run);
        } else {
            combo_run_advance(in, &in->menu_keys, run, now_ms, 0);
            if (run->acquired == in->menu_keys.combo_len)
                run->next_due_ms = now_ms + 35;
        }
    }
    if (run->active) next = run->next_due_ms;
    process_active_combos_locked(in, now_ms, &next);
    process_finger_repeats_locked(in, now_ms, &next);
    action_combos_advance_locked(in, now_ms, &next);
    /* Smoothly ease released joystick axes back to 0,0 instead of snapping. */
    uint64_t anim_next = 0;
    for (int i = 0; i < T2K_MAX_JOY_ANIMS; i++) {
        struct t2k_joy_anim *ja = &in->joy_anims[i];
        if (!ja->active) continue;
        if (!ja->started) {
            ja->started = true;
            ja->start_ms = now_ms;
        }
        uint64_t elapsed = now_ms >= ja->start_ms ? now_ms - ja->start_ms : 0;
        if (elapsed >= T2K_JOY_RETURN_MS) {
            ja->active = false;
            t2k_outputs_set_joystick(in->out, &ja->action, 0, 0);
            continue;
        }
        double t = (double)elapsed / (double)T2K_JOY_RETURN_MS;
        /* Quick initial return with a short smooth tail: responsive but
         * sampled in enough small steps to avoid a single-frame snap. */
        double ease = exp(-2.8 * t) * (1.0 - t);
        int x = (int)lround(ja->start_x * ease);
        int y = (int)lround(ja->start_y * ease);
        t2k_outputs_set_joystick(in->out, &ja->action, x, y);
        uint64_t due = now_ms + 8;
        if (!anim_next || due < anim_next) anim_next = due;
    }
    /* Keep idle joystick axes explicitly centered in the output state. This
     * is a cheap no-op unless a previous release was skipped or lost. */
    int oi = in->state->orient_idx;
    if (oi >= 0 && oi < in->cfg->n_orientations) {
        const struct t2k_orientation *o = &in->cfg->orientations[oi];
        const struct t2k_orient_rt *rt = &in->state->orients[oi];
        for (int li = 0; li < o->n_layers; li++) {
            const struct t2k_layer *l = &o->layers[li];
            for (int ci = 0; ci < l->n_controls; ci++) {
                const struct t2k_control *c = &l->controls[ci];
                if (c->action.kind != ACT_JOYSTICK ||
                    !t2k_layer_visible(o, li, in->state->current_layer[oi], in->state->camera) ||
                    !t2k_control_visible(c, in->state->camera))
                    continue;
                if (joy_anim_active_for(in, &c->action)) continue;
                int ridx = rt->layer_first[li] + ci;
                if (ridx >= 0 && ridx < rt->n_controls && !rt->ctls[ridx].joy_active)
                    t2k_outputs_set_joystick(in->out, &c->action, 0, 0);
            }
        }
    }
    pthread_mutex_unlock(&in->state->lock);
    if (call_notify && in->notify) in->notify(in->notify_ud);
    if (anim_next && (next == 0 || anim_next < next)) next = anim_next;
    return next;
}

static void release_slots_locked(struct t2k_input *in, bool keep_bg_touchpad)
{
    combo_run_release(in, &in->menu_keys, &in->menu_run);
    action_release_all_latches_locked(in, -1);
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_slot *s = &in->slots[i];
        if (keep_bg_touchpad && s->present && s->fg.assigned &&
            s->fg.bg_touchpad)
            continue;
        if (s->fg.assigned) {
            s->fg.canceled = true;
            release_finger_action(in, i, true);
        }
        s->present = false;
        s->f_new_contact = false;
        s->f_up = false;
        s->f_cancel = false;
        s->f_pos_set = false;
        s->touch_id = -1;
        memset(&s->fg, 0, sizeof(s->fg));
    }
    for (int oi = 0; oi < in->cfg->n_orientations; oi++)
        t2k_state_reset_visual(&in->state->orients[oi]);
    in->state->seq++;
}

void t2k_input_release_all(struct t2k_input *in)
{
    pthread_mutex_lock(&in->state->lock);
    release_slots_locked(in, false);
    pthread_mutex_unlock(&in->state->lock);
    t2k_outputs_release_all_keep_joysticks(in->out);
    if (in->notify) in->notify(in->notify_ud);
}

void t2k_input_toggle_controls(struct t2k_input *in)
{
    pthread_mutex_lock(&in->state->lock);
    bool hide = !in->state->controls_hidden;
    in->state->controls_hidden = hide;
    if (hide) {
        release_slots_locked(in, true);
        memset(in->joy_anims, 0, sizeof(in->joy_anims));
    } else {
        in->state->seq++;
    }
    pthread_mutex_unlock(&in->state->lock);
    if (hide) t2k_outputs_release_all(in->out);
    if (in->notify) in->notify(in->notify_ud);
}

void t2k_input_release_controls(struct t2k_input *in)
{
    pthread_mutex_lock(&in->state->lock);
    release_slots_locked(in, true);
    pthread_mutex_unlock(&in->state->lock);
    t2k_outputs_release_all_keep_joysticks(in->out);
    if (in->notify) in->notify(in->notify_ud);
}
