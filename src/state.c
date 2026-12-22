/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "state.h"
#include <math.h>
#include <string.h>

void t2k_ctl_rect(const struct t2k_control *c, int w, int h,
                  double *rx, double *ry, double *rw, double *rh)
{
    double short_edge = (w < h) ? (double)w : (double)h;
    *rx = c->rect.x * (double)w;
    *ry = c->rect.y * (double)h;
    *rw = c->rect.w * short_edge;
    *rh = c->rect.h * short_edge;
}

int t2k_initial_layer(const struct t2k_orientation *o)
{
    int idx = t2k_config_find_layer(o, "main");
    if (idx >= 0) return idx;
    return 0;
}

void t2k_state_init(struct t2k_state *st, const struct t2k_config *cfg)
{
    memset(st, 0, sizeof(*st));
    pthread_mutex_init(&st->lock, NULL);
    st->menu = (struct t2k_control){
        .type = CTL_BUTTON, .action_name = "open_menu", .draggable = true,
        .layer_index = -1, .rect = {.w = .064, .h = .064}
    };
    st->orient_idx = cfg->n_orientations > 0 ? 0 : -1;
    for (int oi = 0; oi < cfg->n_orientations; oi++) {
        const struct t2k_orientation *o = &cfg->orientations[oi];
        struct t2k_orient_rt *rt = &st->orients[oi];
        rt->n_layers = o->n_layers;
        rt->n_controls = o->n_controls;
        int idx = 0;
        for (int li = 0; li < o->n_layers; li++) {
            rt->layer_first[li] = idx;
            rt->layer_count[li] = o->layers[li].n_controls;
            idx += o->layers[li].n_controls;
            for (int ci = 0; ci < o->layers[li].n_controls; ci++) {
                struct t2k_ctl_rt *cr = &rt->ctls[rt->layer_first[li] + ci];
                memset(cr, 0, sizeof(*cr));
            }
        }
        st->current_layer[oi] = t2k_initial_layer(o);
    }
}

void t2k_state_destroy(struct t2k_state *st)
{
    pthread_mutex_destroy(&st->lock);
}

bool t2k_control_visible(const struct t2k_control *ctl, bool camera)
{
    return t2k_scene_matches(ctl->visibility, camera);
}

bool t2k_layer_visible(const struct t2k_orientation *o, int layer_idx, int current_layer, bool camera)
{
    if (layer_idx < 0 || layer_idx >= o->n_layers) return false;
    return t2k_layer_matches(&o->layers[layer_idx], current_layer, camera);
}

int t2k_rt_find_ctl(const struct t2k_orientation *o, const struct t2k_orient_rt *rt,
                    int layer_idx, int local_idx, int *out_rt_idx)
{
    (void)o;
    if (layer_idx < 0 || layer_idx >= rt->n_layers) return -1;
    if (local_idx < 0 || local_idx >= rt->layer_count[layer_idx]) return -1;
    int idx = rt->layer_first[layer_idx] + local_idx;
    if (out_rt_idx) *out_rt_idx = idx;
    return idx;
}

static void position_menu(struct t2k_state *st, int w, int h, double x, double y)
{
    if (w <= 0 || h <= 0) return;
    struct t2k_rect_n *r = &st->menu.rect;
    double edge = fmin(w, h);
    double mx = 1 - r->w * edge / w, my = 1 - r->h * edge / h;
    r->x = st->menu_moved ? fmax(0, fmin(mx, x)) : mx * .5;
    r->y = st->menu_moved ? fmax(0, fmin(my, y)) : .012 * edge / h;
}

void t2k_state_move_menu(struct t2k_state *st, double x, double y)
{
    pthread_mutex_lock(&st->lock);
    st->menu_moved = true;
    position_menu(st, st->screen_w, st->screen_h, x, y);
    st->seq++;
    pthread_mutex_unlock(&st->lock);
}

void t2k_state_set_screen(struct t2k_state *st, const struct t2k_config *cfg, int w, int h)
{
    pthread_mutex_lock(&st->lock);
    int new_oi = t2k_config_orientation_index(cfg, w, h);
    if (st->screen_w != w || st->screen_h != h || st->orient_idx != new_oi) {
        position_menu(st, w, h, st->menu.rect.x, st->menu.rect.y);
        st->screen_w = w;
        st->screen_h = h;
        st->orient_idx = new_oi;
        st->resize_seq++;
        st->seq++;
    }
    pthread_mutex_unlock(&st->lock);
}

void t2k_state_reset_visual(struct t2k_orient_rt *rt)
{
    if (!rt) return;
    for (int i = 0; i < rt->n_controls; i++) memset(&rt->ctls[i], 0, sizeof(rt->ctls[i]));
}

void t2k_state_snapshot(struct t2k_state *st, const struct t2k_config *cfg, struct t2k_snap *snap)
{
    memset(snap, 0, sizeof(*snap));
    pthread_mutex_lock(&st->lock);
    int oi = st->orient_idx;
    snap->w = st->screen_w;
    snap->h = st->screen_h;
    snap->orient_idx = oi;
    if (oi < 0 || oi >= cfg->n_orientations) {
        pthread_mutex_unlock(&st->lock);
        return;
    }
    const struct t2k_orientation *o = &cfg->orientations[oi];
    const struct t2k_orient_rt *rt = &st->orients[oi];
    snap->menu.cfg = &st->menu;
    t2k_ctl_rect(&st->menu, snap->w, snap->h, &snap->menu.rx, &snap->menu.ry,
                 &snap->menu.rw, &snap->menu.rh);
    snap->controls_hidden = st->controls_hidden;
    snap->n_layers = o->n_layers;
    int cur = st->current_layer[oi];
    for (int li = 0; li < o->n_layers; li++) {
        snap->layer_visible[li] = t2k_layer_visible(o, li, cur, st->camera);
        int first = rt->layer_first[li];
        for (int ci = 0; ci < rt->layer_count[li]; ci++) {
            const struct t2k_control *ctl_cfg = &o->layers[li].controls[ci];
            bool fixed_gui = !strcmp(ctl_cfg->action_name, "toggle_gui");
            if (st->controls_hidden) {
                if (!fixed_gui) continue;
            } else if (!t2k_control_visible(ctl_cfg, st->camera)) {
                continue;
            }
            int ridx = first + ci;
            if (snap->n_controls >= T2K_MAX_CONTROLS) break;
            struct t2k_snap_ctl *sc = &snap->ctls[snap->n_controls++];
            sc->cfg = &o->layers[li].controls[ci];
            sc->layer_idx = li;
            sc->ctl_idx = ci;
            t2k_ctl_rect(sc->cfg, snap->w, snap->h, &sc->rx, &sc->ry, &sc->rw, &sc->rh);
            const struct t2k_ctl_rt *cr = &rt->ctls[ridx];
            sc->press_count = cr->press_count;
            sc->active_count = cr->active_count;
            sc->canceled_count = cr->canceled_count;
            sc->joy_active = cr->joy_active;
            sc->dpad_active = cr->dpad_active;
            sc->knob_dx = cr->knob_dx;
            sc->knob_dy = cr->knob_dy;
            sc->dir_x = cr->dir_x;
            sc->dir_y = cr->dir_y;
            sc->tp_count = cr->tp_count;
        }
    }
    pthread_mutex_unlock(&st->lock);
}
