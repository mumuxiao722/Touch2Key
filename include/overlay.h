/* Read-only transparent layer-shell overlay client.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_OVERLAY_H
#define T2K_OVERLAY_H

#include <stdbool.h>
#include <stdint.h>
#include "config.h"
#include "state.h"

struct t2k_overlay {
    const struct t2k_config *cfg;
    struct t2k_state *state;
    void *display;
    void *registry;
    void *compositor;
    void *shm;
    void *layer_shell;
    void *surface;
    void *layer_surface;
    void *bufs[8];
    int cur_buf;
    int width, height;
    bool configured;
    bool closed;
    bool failed;
    bool pending_redraw;
    bool started;
};

/* Connect to current WAYLAND_DISPLAY, create overlay layer surface and wait
 * for first configure. Returns 0 on success, 3 if layer-shell unavailable. */
int t2k_overlay_start(struct t2k_overlay *ov, const struct t2k_config *cfg,
                      struct t2k_state *state);
void t2k_overlay_destroy(struct t2k_overlay *ov);
/* Wayland poll integration: prepare returns wl fd (or -1), poll_result after poll. */
int t2k_overlay_prepare_poll(struct t2k_overlay *ov);
int t2k_overlay_poll_result(struct t2k_overlay *ov, bool readable);
/* Redraw if configured and a buffer is free; sets pending_redraw if busy. */
void t2k_overlay_redraw(struct t2k_overlay *ov);
bool t2k_overlay_has_pending(const struct t2k_overlay *ov);

#endif
