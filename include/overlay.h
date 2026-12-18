/* Read-only transparent layer-shell overlay client.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_OVERLAY_H
#define T2K_OVERLAY_H

#include <stdbool.h>
#include <stdint.h>
#include "config.h"
#include "state.h"

struct t2k_overlay_touch_cb {
    void *ud;
    void (*down)(void *ud, int id, double x, double y);
    void (*move)(void *ud, int id, double x, double y);
    void (*up)(void *ud, int id);
    void (*cancel)(void *ud);
    void (*frame)(void *ud);
};

struct t2k_overlay {
    const struct t2k_config *cfg;
    struct t2k_state *state;
    void *display;
    void *registry;
    void *compositor;
    void *subcompositor;
    void *shm;
    void *viewporter;
    void *viewport;
    void *layer_shell;
    void *surface;
    void *layer_surface;
    void *seat_ctx[8];
    int n_seat_ctx;
    void *vpointer_manager;
    void *vpointer;
    void *soft_sub;
    void *soft_surface;
    void *soft_buffer;
    void *soft_data;
    size_t soft_size;
    int soft_w, soft_h, soft_hx, soft_hy;
    int soft_px, soft_py;
    bool soft_cursor_mapped;
    double soft_x, soft_y;
    bool soft_pos_valid;
    unsigned long soft_serial;
    bool soft_serial_valid;
    uint64_t last_soft_poll_ms;
    bool pointer_on_overlay;
    bool pointer_hole_active;
    bool ext_pointer_active;
    uint64_t last_touch_ms;
    bool touch_probe_mode;
    bool touch_probe_pending;
    double touch_probe_x, touch_probe_y;
    double vptr_expected_x, vptr_expected_y;
    bool vptr_expected_valid;
    uint64_t last_vptr_ms;
    bool compositor_cursor;
    bool forward_touch;
    struct { bool active; double x, y; } passthrough_holes[16];
    int active_touch_count;
    double pointer_hole_x, pointer_hole_y;
    double last_ptr_x, last_ptr_y; /* last external pointer pos in native pixels */
    bool have_ptr_pos;
    void *bufs[8];
    int cur_buf;
    int width, height;          /* native-pixel layout/render canvas */
    int surface_w, surface_h;   /* compositor logical surface size */
    bool configured;
    bool closed;
    bool failed;
    bool pending_redraw;
    bool started;
    struct t2k_overlay_touch_cb touch_cb;
};

/* Connect to current WAYLAND_DISPLAY, create overlay layer surface and wait
 * for first configure. Returns 0 on success, 3 if layer-shell unavailable. */
void t2k_overlay_set_touch_callbacks(struct t2k_overlay *ov, const struct t2k_overlay_touch_cb *cb);
int t2k_overlay_start(struct t2k_overlay *ov, const struct t2k_config *cfg,
                      struct t2k_state *state);
void t2k_overlay_destroy(struct t2k_overlay *ov);
/* Wayland poll integration: prepare returns wl fd (or -1), poll_result after poll. */
int t2k_overlay_prepare_poll(struct t2k_overlay *ov);
int t2k_overlay_poll_result(struct t2k_overlay *ov, bool readable);
/* Redraw if configured and a buffer is free; sets pending_redraw if busy. */
void t2k_overlay_redraw(struct t2k_overlay *ov);
/* Poll the active XWayland cursor image for the nested-compositor software
 * cursor mirror (no-op when using the compositor cursor). */
void t2k_overlay_poll_soft_cursor(struct t2k_overlay *ov);
bool t2k_overlay_has_pending(const struct t2k_overlay *ov);

/* Pure-Wayland pointer injection (zwlr_virtual_pointer_v1) into inner compositor. */
bool t2k_overlay_has_virtual_pointer(const struct t2k_overlay *ov);
bool t2k_overlay_pointer_on_overlay(const struct t2k_overlay *ov);
bool t2k_overlay_touch_active(const struct t2k_overlay *ov);
void t2k_overlay_set_pointer_hole(struct t2k_overlay *ov, bool active, double x, double y);
void t2k_overlay_set_compositor_cursor(struct t2k_overlay *ov, bool use);
void t2k_overlay_set_touch_probe_mode(struct t2k_overlay *ov, bool enable);
bool t2k_overlay_take_touch_probe_pos(struct t2k_overlay *ov, double *x, double *y);
void t2k_overlay_set_forward_touch(struct t2k_overlay *ov, bool enable);
bool t2k_overlay_get_pointer_pos(const struct t2k_overlay *ov, double *x, double *y);
void t2k_overlay_set_passthrough_hole(struct t2k_overlay *ov, int slot, bool active, double x, double y);
void t2k_overlay_sync(struct t2k_overlay *ov);
void t2k_overlay_vpointer_motion_absolute(struct t2k_overlay *ov, double x, double y);
void t2k_overlay_vpointer_motion_relative(struct t2k_overlay *ov, double dx, double dy);
void t2k_overlay_vpointer_button(struct t2k_overlay *ov, uint32_t button, bool pressed);
void t2k_overlay_vpointer_axis(struct t2k_overlay *ov, uint32_t axis, double value);

#endif
