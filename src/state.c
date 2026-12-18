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

bool t2k_layer_visible(const struct t2k_orientation *o, int layer_idx, int current_layer)
{
    if (layer_idx < 0 || layer_idx >= o->n_layers) return false;
    const struct t2k_layer *l = &o->layers[layer_idx];
    if (l->visible_trigger_layer < 0) return true;
    return l->visible_trigger_layer == current_layer;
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

void t2k_state_set_screen(struct t2k_state *st, const struct t2k_config *cfg, int w, int h)
{
    pthread_mutex_lock(&st->lock);
    int new_oi = t2k_config_orientation_index(cfg, w, h);
    if (st->screen_w != w || st->screen_h != h || st->orient_idx != new_oi) {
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
    snap->n_layers = o->n_layers;
    int cur = st->current_layer[oi];
    for (int li = 0; li < o->n_layers; li++) {
        snap->layer_visible[li] = t2k_layer_visible(o, li, cur);
        int first = rt->layer_first[li];
        for (int ci = 0; ci < rt->layer_count[li]; ci++) {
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
            sc->base_nx = cr->base_nx;
            sc->base_ny = cr->base_ny;
            sc->knob_dx = cr->knob_dx;
            sc->knob_dy = cr->knob_dy;
            sc->dir_x = cr->dir_x;
            sc->dir_y = cr->dir_y;
            sc->tp_count = cr->tp_count;
        }
    }
    pthread_mutex_unlock(&st->lock);
}
