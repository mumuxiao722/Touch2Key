/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "input.h"
#include "util.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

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

void t2k_rotate_norm(double nx, double ny, int rotation, double *ox, double *oy)
{
    double x = nx, y = ny;
    switch (rotation) {
    case 90: x = 1.0 - ny; y = nx; break;
    case 180: x = 1.0 - nx; y = 1.0 - ny; break;
    case 270: x = ny; y = 1.0 - nx; break;
    default: break;
    }
    *ox = clampd(x, 0.0, 1.0);
    *oy = clampd(y, 0.0, 1.0);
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
    in->abs_x_min = 0; in->abs_x_max = 1;
    in->abs_y_min = 0; in->abs_y_max = 1;
}

void t2k_input_set_absinfo(struct t2k_input *in, int min_x, int max_x, int min_y, int max_y)
{
    in->abs_x_min = min_x;
    in->abs_x_max = (max_x > min_x) ? max_x : min_x + 1;
    in->abs_y_min = min_y;
    in->abs_y_max = (max_y > min_y) ? max_y : min_y + 1;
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

static void send_tp(struct t2k_input *in, uint32_t type, int slot, int x, int y)
{
    if (!in->worker || in->worker->fd < 0) return;
    struct te_msg m = t2k_te_msg(type);
    m.slot = slot;
    m.x = x;
    m.y = y;
    (void)t2k_worker_send(in->worker, &m);
}

static void raw_to_norm(struct t2k_input *in, int raw_x, int raw_y, int orient_idx,
                        double *nx, double *ny, double *fx, double *fy)
{
    double rx = (double)(raw_x - in->abs_x_min) / (double)(in->abs_x_max - in->abs_x_min);
    double ry = (double)(raw_y - in->abs_y_min) / (double)(in->abs_y_max - in->abs_y_min);
    rx = clampd(rx, 0.0, 1.0);
    ry = clampd(ry, 0.0, 1.0);
    int rot = 0;
    if (orient_idx >= 0 && orient_idx < in->cfg->n_orientations)
        rot = in->cfg->orientations[orient_idx].touch_rotation;
    t2k_rotate_norm(rx, ry, rot, nx, ny);
    *fx = *nx * (double)in->state->screen_w;
    *fy = *ny * (double)in->state->screen_h;
}

static int control_occupied_by_other(struct t2k_input *in, int slot_index, int rt_idx)
{
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        if (i == slot_index) continue;
        const struct t2k_finger *f = &in->slots[i].fg;
        if (in->slots[i].present && f->assigned && f->rt_idx == rt_idx) return 1;
    }
    return 0;
}

static void combo_release(struct t2k_input *in, struct t2k_finger *f)
{
    if (!f->combo.active) return;
    for (int i = f->combo.acquired - 1; i >= 0; i--) {
        if (f->ctl && i < f->ctl->action.combo_len)
            t2k_outputs_key_release(in->out, f->ctl->action.combo_keys[i]);
    }
    f->combo.acquired = 0;
    f->combo.next_idx = 0;
    f->combo.next_due_ms = 0;
    f->combo.active = false;
}

static void combo_start(struct t2k_input *in, struct t2k_finger *f, uint64_t now_ms)
{
    const struct action_spec *a = &f->ctl->action;
    memset(&f->combo, 0, sizeof(f->combo));
    if (a->kind != ACT_COMBO || a->combo_len <= 0) return;
    int delay = a->combo_delay_ms > 0 ? a->combo_delay_ms : in->cfg->combo_delay_ms;
    f->combo.active = true;
    f->combo.acquired = 1;
    f->combo.next_idx = 1;
    f->combo.next_due_ms = now_ms + (uint64_t)delay;
    t2k_outputs_key_press(in->out, a->combo_keys[0]);
}

static void combo_advance(struct t2k_input *in, struct t2k_finger *f, uint64_t now_ms)
{
    if (!f->combo.active || !f->ctl) return;
    const struct action_spec *a = &f->ctl->action;
    int delay = a->combo_delay_ms > 0 ? a->combo_delay_ms : in->cfg->combo_delay_ms;
    while (f->combo.active && f->combo.next_idx < a->combo_len &&
           now_ms >= f->combo.next_due_ms) {
        t2k_outputs_key_press(in->out, a->combo_keys[f->combo.next_idx]);
        f->combo.acquired++;
        f->combo.next_idx++;
        f->combo.next_due_ms += (uint64_t)delay;
        if (f->combo.next_idx >= a->combo_len) {
            f->combo.next_due_ms = 0;
            break;
        }
    }
}

static void release_finger_action(struct t2k_input *in, int slot_idx, bool cancel)
{
    struct t2k_slot *slot = &in->slots[slot_idx];
    struct t2k_finger *f = &slot->fg;
    if (!f->assigned || !f->ctl) return;
    const struct t2k_control *c = f->ctl;
    struct t2k_orient_rt *rt = &in->state->orients[f->orient_idx];
    struct t2k_ctl_rt *cr = &rt->ctls[f->rt_idx];
    const struct action_spec *a = &c->action;

    if (c->type == CTL_JOYSTICK || a->kind == ACT_JOYSTICK) {
        if (cr->joy_active) {
            t2k_outputs_set_joystick(in->out, a, 0, 0);
            cr->joy_active = false;
            cr->knob_dx = cr->knob_dy = 0;
        }
    } else if (c->type == CTL_DPAD && a->kind == ACT_DPAD) {
        if (cr->dpad_active) {
            t2k_outputs_set_analog_dpad(in->out, 0, 0);
            cr->dpad_active = false;
            cr->dir_x = cr->dir_y = 0;
            cr->knob_dx = cr->knob_dy = 0;
        }
    } else if (a->kind == ACT_TOUCHPAD) {
        send_tp(in, cancel ? TE_MSG_SLOT_CANCEL : TE_MSG_SLOT_UP, slot_idx, 0, 0);
        if (cr->tp_count > 0) cr->tp_count--;
    } else if (a->kind == ACT_COMBO) {
        combo_release(in, f);
        if (!f->canceled && cr->press_count > 0) cr->press_count--;
        f->output_pressed = false;
    } else if (a->kind == ACT_EXIT) {
        if (!f->canceled && cr->press_count > 0) cr->press_count--;
        f->output_pressed = false;
    } else if (c->type == CTL_LAYER_SWITCH) {
        if (!f->canceled && cr->press_count > 0) cr->press_count--;
        f->output_pressed = false;
    } else if (f->output_pressed) {
        t2k_outputs_release(in->out, a);
        if (cr->press_count > 0) cr->press_count--;
        f->output_pressed = false;
    }
    if (cr->active_count > 0) cr->active_count--;
    f->assigned = false;
    f->ctl = NULL;
    f->canceled = false;
    memset(&f->combo, 0, sizeof(f->combo));
}

static void cancel_hidden_fingers(struct t2k_input *in, int oi)
{
    const struct t2k_orientation *o = &in->cfg->orientations[oi];
    int cur = in->state->current_layer[oi];
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_finger *f = &in->slots[i].fg;
        if (!in->slots[i].present || !f->assigned || f->orient_idx != oi) continue;
        if (!t2k_layer_visible(o, f->layer_idx, cur)) {
            f->canceled = true;
            release_finger_action(in, i, true);
        }
    }
}

static bool hit_test_locked(struct t2k_input *in, int oi, double fx, double fy,
                            int *out_layer, int *out_local, int *out_rt,
                            const struct t2k_control **out_ctl)
{
    const struct t2k_orientation *o = &in->cfg->orientations[oi];
    struct t2k_orient_rt *rt = &in->state->orients[oi];
    int cur = in->state->current_layer[oi];
    int w = in->state->screen_w, h = in->state->screen_h;
    for (int li = o->n_layers - 1; li >= 0; li--) {
        if (!t2k_layer_visible(o, li, cur)) continue;
        const struct t2k_layer *layer = &o->layers[li];
        for (int ci = layer->n_controls - 1; ci >= 0; ci--) {
            const struct t2k_control *c = &layer->controls[ci];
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
    if (initial) {
        f->origin_px = fx;
        f->origin_py = fy;
        cr->base_nx = fx / (double)w;
        cr->base_ny = fy / (double)h;
        cr->knob_dx = cr->knob_dy = 0;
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
        if (mag < release_thr) {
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
        cr->dir_x = newx;
        cr->dir_y = newy;
        t2k_outputs_set_analog_dpad(in->out, newx, newy);
    }
    double kdx = dx, kdy = dy;
    if (dist > radius) {
        kdx = dx * radius / dist;
        kdy = dy * radius / dist;
    }
    cr->knob_dx = kdx;
    cr->knob_dy = kdy;
}

static void finger_down_locked(struct t2k_input *in, int slot_idx, uint64_t now_ms)
{
    struct t2k_slot *slot = &in->slots[slot_idx];
    struct t2k_finger *f = &slot->fg;
    int oi = in->state->orient_idx;
    if (oi < 0 || oi >= in->cfg->n_orientations) return;
    if (in->state->screen_w <= 0 || in->state->screen_h <= 0) return;
    double nx, ny, fx, fy;
    raw_to_norm(in, slot->raw_x, slot->raw_y, oi, &nx, &ny, &fx, &fy);
    int li = -1, local = -1, rt_idx = -1;
    const struct t2k_control *c = NULL;
    if (!hit_test_locked(in, oi, fx, fy, &li, &local, &rt_idx, &c)) return;
    const struct action_spec *a = &c->action;
    if (c->type == CTL_JOYSTICK || (c->type == CTL_DPAD && a->kind == ACT_DPAD) ||
        c->type == CTL_LAYER_SWITCH) {
        if (control_occupied_by_other(in, slot_idx, rt_idx)) return;
    }
    if (a->kind == ACT_EXIT && control_occupied_by_other(in, slot_idx, rt_idx)) return;

    f->assigned = true;
    f->output_pressed = false;
    f->canceled = false;
    f->slot_index = slot_idx;
    f->orient_idx = oi;
    f->layer_idx = li;
    f->rt_idx = rt_idx;
    f->ctl = c;
    f->last_fx = fx;
    f->last_fy = fy;
    f->last_raw_x = slot->raw_x;
    f->last_raw_y = slot->raw_y;
    f->origin_px = fx;
    f->origin_py = fy;
    f->tip_last_valid = false;
    memset(&f->combo, 0, sizeof(f->combo));

    struct t2k_orient_rt *ort = &in->state->orients[oi];
    struct t2k_ctl_rt *cr = &ort->ctls[rt_idx];
    int w = in->state->screen_w, h = in->state->screen_h;

    if (c->type == CTL_LAYER_SWITCH) {
        cr->press_count++;
        cr->active_count++;
        int target = t2k_config_find_layer(&in->cfg->orientations[oi], c->target_layer);
        if (target >= 0) {
            int old_layer = in->state->current_layer[oi];
            in->state->current_layer[oi] = target;
            T2K_INFO("layer switch: %s -> %s (control %s)", in->cfg->orientations[oi].layers[old_layer].id,
                     in->cfg->orientations[oi].layers[target].id, c->id);
            cancel_hidden_fingers(in, oi);
        }
        return;
    }
    if (c->type == CTL_JOYSTICK || a->kind == ACT_JOYSTICK) {
        cr->active_count++;
        cr->joy_active = true;
        process_joystick(in, f, fx, fy, w, h, true);
        return;
    }
    if (c->type == CTL_DPAD && a->kind == ACT_DPAD) {
        cr->active_count++;
        cr->dpad_active = true;
        cr->dir_x = cr->dir_y = 0;
        process_dpad(in, f, fx, fy, w, h, true);
        return;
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
        return;
    }
    if (a->kind == ACT_EXIT) {
        cr->active_count++;
        cr->press_count++;
        f->output_pressed = true;
        T2K_INFO("exit button pressed: control %s", c->id);
        if (in->request_exit) in->request_exit(in->exit_ud);
        return;
    }
    /* press-based button actions: key/pad/trigger/hat dir/mouse/combo */
    cr->active_count++;
    cr->press_count++;
    f->output_pressed = true;
    if (a->kind == ACT_COMBO) {
        combo_start(in, f, now_ms);
    } else if (a->kind != ACT_NONE) {
        t2k_outputs_acquire(in->out, a);
    }
}

static void finger_move_locked(struct t2k_input *in, int slot_idx, uint64_t now_ms)
{
    struct t2k_slot *slot = &in->slots[slot_idx];
    struct t2k_finger *f = &slot->fg;
    if (!f->assigned || !f->ctl) return;
    if (f->orient_idx != in->state->orient_idx) return;
    if (in->state->screen_w <= 0 || in->state->screen_h <= 0) return;
    double nx, ny, fx, fy;
    raw_to_norm(in, slot->raw_x, slot->raw_y, f->orient_idx, &nx, &ny, &fx, &fy);
    f->last_fx = fx;
    f->last_fy = fy;
    f->last_raw_x = slot->raw_x;
    f->last_raw_y = slot->raw_y;
    const struct t2k_control *c = f->ctl;
    const struct action_spec *a = &c->action;
    struct t2k_orient_rt *rt = &in->state->orients[f->orient_idx];
    struct t2k_ctl_rt *cr = &rt->ctls[f->rt_idx];
    int w = in->state->screen_w, h = in->state->screen_h;

    if (c->type == CTL_LAYER_SWITCH || a->kind == ACT_EXIT) {
        if (!f->canceled) {
            double rx, ry, rw, rh;
            t2k_ctl_rect(c, w, h, &rx, &ry, &rw, &rh);
            double margin = c->slip_margin * (double)(w < h ? w : h);
            if (fx < rx - margin || fx > rx + rw + margin || fy < ry - margin || fy > ry + rh + margin) {
                f->canceled = true;
                if (cr->press_count > 0) cr->press_count--;
            }
        }
        return;
    }
    if (c->type == CTL_JOYSTICK || a->kind == ACT_JOYSTICK) {
        process_joystick(in, f, fx, fy, w, h, false);
        return;
    }
    if (c->type == CTL_DPAD && a->kind == ACT_DPAD) {
        process_dpad(in, f, fx, fy, w, h, false);
        return;
    }
    if (a->kind == ACT_TOUCHPAD) {
        double rx, ry, rw, rh;
        t2k_ctl_rect(c, w, h, &rx, &ry, &rw, &rh);
        int lx = (int)lround(fx - rx);
        int ly = (int)lround(fy - ry);
        if (!f->tip_last_valid || lx != f->tip_last_lx || ly != f->tip_last_ly) {
            struct te_msg m = t2k_te_msg(TE_MSG_SLOT_MOVE);
            m.slot = slot_idx;
            m.x = lx;
            m.y = ly;
            if (in->worker && in->worker->fd >= 0) (void)t2k_worker_send(in->worker, &m);
            f->tip_last_lx = lx;
            f->tip_last_ly = ly;
            f->tip_last_valid = true;
        }
        return;
    }
    /* press-based actions: slip cancel */
    if (!f->canceled) {
        double rx, ry, rw, rh;
        t2k_ctl_rect(c, w, h, &rx, &ry, &rw, &rh);
        double margin = c->slip_margin * (double)(w < h ? w : h);
        if (fx < rx - margin || fx > rx + rw + margin || fy < ry - margin || fy > ry + rh + margin) {
            f->canceled = true;
            if (a->kind == ACT_COMBO) combo_release(in, f);
            else if (f->output_pressed && a->kind != ACT_NONE) t2k_outputs_release(in->out, a);
            f->output_pressed = false;
            if (cr->press_count > 0) cr->press_count--;
        }
    }
    (void)now_ms;
}

static void finger_up_locked(struct t2k_input *in, int slot_idx)
{
    struct t2k_slot *slot = &in->slots[slot_idx];
    struct t2k_finger *f = &slot->fg;
    if (f->assigned) release_finger_action(in, slot_idx, false);
    memset(f, 0, sizeof(*f));
}

static void cancel_resize_locked(struct t2k_input *in)
{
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
    }
    if (next_due) *next_due = nd;
}

void t2k_input_handle_event(struct t2k_input *in, const struct input_event *ev, uint64_t now_ms)
{
    switch (ev->type) {
    case EV_ABS:
        if (ev->code == ABS_MT_SLOT) {
            if (ev->value >= 0 && ev->value < T2K_MAX_SLOTS) in->cur_slot = ev->value;
        } else if (ev->code == ABS_MT_TRACKING_ID) {
            struct t2k_slot *s = &in->slots[in->cur_slot];
            if (ev->value >= 0) {
                if (s->present && s->tid != ev->value) s->f_up = true;
                s->present = true;
                s->tid = ev->value;
                s->f_new_contact = true;
            } else {
                if (s->present) s->f_up = true;
                s->present = false;
                s->tid = -1;
                s->f_new_contact = false;
            }
        } else if (ev->code == ABS_MT_POSITION_X) {
            in->slots[in->cur_slot].raw_x = ev->value;
            in->slots[in->cur_slot].f_pos_set = true;
        } else if (ev->code == ABS_MT_POSITION_Y) {
            in->slots[in->cur_slot].raw_y = ev->value;
            in->slots[in->cur_slot].f_pos_set = true;
        }
        break;
    case EV_SYN:
        if (ev->code == SYN_REPORT || ev->code == SYN_DROPPED)
            t2k_input_flush_frame(in, now_ms);
        break;
    default:
        break;
    }
}

void t2k_input_flush_frame(struct t2k_input *in, uint64_t now_ms)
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
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_slot *s = &in->slots[i];
        if (s->f_up) {
            finger_up_locked(in, i);
            s->f_up = false;
            s->f_pos_set = false;
            changed = true;
        }
    }
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_slot *s = &in->slots[i];
        if (s->f_new_contact && s->present) {
            finger_down_locked(in, i, now_ms);
            s->f_new_contact = false;
            s->f_pos_set = false;
            changed = true;
        }
    }
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_slot *s = &in->slots[i];
        struct t2k_finger *f = &s->fg;
        if (!s->present || !f->assigned) {
            s->f_pos_set = false;
            continue;
        }
        if (s->raw_x != f->last_raw_x || s->raw_y != f->last_raw_y) {
            finger_move_locked(in, i, now_ms);
            changed = true;
        }
        s->f_pos_set = false;
        if (f->combo.active) combo_advance(in, f, now_ms);
    }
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
    process_active_combos_locked(in, now_ms, &next);
    pthread_mutex_unlock(&in->state->lock);
    if (call_notify && in->notify) in->notify(in->notify_ud);
    return next;
}

void t2k_input_release_all(struct t2k_input *in)
{
    pthread_mutex_lock(&in->state->lock);
    for (int i = 0; i < T2K_MAX_SLOTS; i++) {
        struct t2k_slot *s = &in->slots[i];
        if (s->fg.assigned) {
            s->fg.canceled = true;
            release_finger_action(in, i, true);
        }
        s->f_new_contact = false;
        s->f_up = false;
        s->f_pos_set = false;
        memset(&s->fg, 0, sizeof(s->fg));
    }
    for (int oi = 0; oi < in->cfg->n_orientations; oi++)
        t2k_state_reset_visual(&in->state->orients[oi]);
    in->state->seq++;
    pthread_mutex_unlock(&in->state->lock);
    t2k_outputs_release_all(in->out);
    if (in->notify) in->notify(in->notify_ud);
}
