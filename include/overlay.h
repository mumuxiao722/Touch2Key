/* Read-only transparent layer-shell overlay client.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_OVERLAY_H
#define T2K_OVERLAY_H

#include <stdbool.h>
#include <stdint.h>
#include "config.h"
#include "state.h"

struct t2k_ft_toplevel;

#define T2K_OVERLAY_GATE_EVENTS 128
#define T2K_OVERLAY_GATE_FRAMES 16

enum t2k_overlay_gate_kind {
    T2K_GATE_TOUCH_DOWN = 1,
    T2K_GATE_TOUCH_MOVE,
    T2K_GATE_TOUCH_UP,
    T2K_GATE_TOUCH_CANCEL,
    T2K_GATE_TOUCH_FRAME,
};

struct t2k_overlay_gate_event {
    int kind;
    int id;
    double x, y;
    uint32_t token;
    uint64_t enqueue_ms;
};

struct t2k_overlay_gate_cb {
    void *ov;
    void *cb;
    uint32_t token;
    uint64_t request_ms;
    bool sync;
    uint64_t focus_seq;
};

struct t2k_overlay_touch_cb {
    void *ud;
    void (*down)(void *ud, int id, double x, double y);
    void (*move)(void *ud, int id, double x, double y);
    void (*up)(void *ud, int id);
    void (*cancel)(void *ud);
    void (*frame)(void *ud);
};

#define T2K_OVERLAY_TOPLEVEL_MAX 32
struct t2k_toplevel_entry {
    uint64_t id;
    char title[128];
    char app_id[128];
    bool activated;
    bool minimized;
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
    void *relative_pointer_manager;
    void *soft_sub;
    void *soft_surface;
    void *soft_buffer;
    void *soft_data;
    size_t soft_size;
    void *theme_cursor_surface;
    void *theme_cursor_buffer;
    void *theme_cursor_data;
    size_t theme_cursor_size;
    int theme_cursor_w, theme_cursor_h;
    int theme_cursor_hx, theme_cursor_hy;
    bool theme_cursor_ready;
    void *blank_cursor_surface;
    void *blank_cursor_buffer;
    void *blank_cursor_data;
    size_t blank_cursor_size;
    bool blank_cursor_ready;
    int soft_w, soft_h, soft_hx, soft_hy;
    int soft_px, soft_py;
    bool soft_cursor_mapped;
    bool soft_cursor_hidden;
    /* Separate reason bit: hidden by a touchscreen gesture (mode 2/3) versus
     * hidden because XWayland reports a hidden/1x1 game cursor.  Returning to
     * the GUI must restore the cursor even if touchpad movement is the next
     * input and the shared cursor coordinates did not change from the old
     * logical position. */
    bool soft_cursor_touch_hidden;
    bool xptr_sync_pending;
    /* Software cursor auto-hide policy (nested sessions): stay hidden until
     * the first actual pointer motion after startup / camera return, then
     * hide again after a period without pointer motion. */
    bool soft_cursor_auto_hidden;
    uint64_t cursor_last_motion_ms;
    uint64_t cursor_idle_hide_ms;
    uint64_t last_cursor_update_ms;
    double soft_x, soft_y;
    bool soft_pos_valid;
    unsigned long soft_serial;
    bool soft_serial_valid;
    uint64_t last_soft_poll_ms;
    bool pointer_on_overlay;
    bool pointer_hole_active;
    bool pointer_hole_suppressed;
    /* Session lock/inactivity: ignore all incoming touch/pointer/relative
     * events so no new simulated injection or control action can be emitted
     * while paused.  Render heartbeat callbacks continue to be processed. */
    bool input_suppressed;
    bool editing;
    bool ext_pointer_active;
    bool pointer_region_pending;
    bool touch_handoff_pending;
    bool wayland_pointer_offset_active;
    uint64_t last_touch_ms;
    bool touch_probe_mode;
    bool touch_probe_pending;
    double touch_probe_x, touch_probe_y;
    double vptr_expected_x, vptr_expected_y;
    bool vptr_expected_valid;
    uint64_t last_vptr_ms;
    /* Recent virtual-pointer targets. Queued self pointer events can arrive
     * after several touch-move updates; match against every recent target so
     * a stale event is not mistaken for an external mouse movement. */
    double vptr_hist_x[64], vptr_hist_y[64];
    uint64_t vptr_hist_ms[64];
    int vptr_hist_head;
    /* Recent deltas sent through the virtual pointer. The compositor echoes
     * these back through zwp_relative_pointer_v1 on the same seat; ignore
     * them so they are not mistaken for external mouse movement. */
    double vptr_sent_dx[64], vptr_sent_dy[64];
    uint64_t vptr_sent_ms[64];
    int vptr_sent_head;
    uint64_t last_vptr_button_ms;
    uint64_t last_vptr_axis_ms;
    bool compositor_cursor;
    bool forward_touch;
    bool nested_input;
    void *cursor_shm;
    size_t cursor_shm_size;
    bool direct_touch;
    bool direct_touch_active;
    bool xptr_seen_valid;
    int xptr_seen_x, xptr_seen_y;
    uint64_t last_overlay_ptr_ms;
    bool direct_touch_pointer_seen;
    bool direct_touch_initial_enter_skipped;
    bool touch_anchor_valid;
    bool touch_anchor_have_host;
    double touch_anchor_host_x, touch_anchor_host_y;
    double touch_anchor_x, touch_anchor_y;
    bool x_cursor_hidden;
    bool xwayland_input_focus;
    bool editing_cursor_synced;
    /* Native Sway compositor-cursor mode: track XWayland cursor visibility
     * so the first movement after a camera grab starts at the GUI cursor,
     * even if the user waits before moving. */
    bool app_camera;
    bool xwayland_cursor_hidden;
    bool xwayland_reanchor_pending;
    bool compositor_cursor_auto_hidden;
    bool touch_camera;
    bool compositor_capture_hidden;
    bool pointer_hole_pos_valid;
    /* Shared nested-cursor sequence at the moment a touchscreen tap hid the
     * cursor.  Shim cursor updates already queued before the tap must not
     * immediately re-show the cursor; only a newer host-mouse motion does. */
    uint32_t touch_hide_cursor_shm_seq;
    bool touch_hide_cursor_shm_valid;
    void *ft_manager;
    struct t2k_ft_toplevel *ft_toplevels;
    void *ft_active_toplevel;
    struct t2k_ft_toplevel *menu_target;
    uint64_t next_ft_id;
    uint64_t focus_seq;
    uint32_t vptr_down_buttons[8];
    int n_vptr_down_buttons;
    struct {
        uint32_t button;
        bool pressed;
        uint64_t ms;
    } vptr_echo[16];
    int n_vptr_echo;
    struct { bool active; double x, y; } passthrough_holes[16];
    int active_touch_count;
    double pointer_hole_x, pointer_hole_y;
    double pointer_region_x, pointer_region_y;
    /* Optional second aperture at the previous cursor position. Relative
     * virtual-pointer motion updates the main hole to the predicted target;
     * keeping the previous point open too lets pointer-constraint checks at
     * the old position pass (XWayland confine grabs etc.) while the app keeps
     * pointer focus through the move. */
    bool pointer_extra_active;
    double pointer_extra_x, pointer_extra_y;
    double pointer_region_extra_x, pointer_region_extra_y;
    double last_ptr_x, last_ptr_y; /* last external pointer pos in native pixels */
    bool have_ptr_pos;
    /* Native Sway multi-output layout: virtual-pointer absolute requests use
     * normalized coordinates across the whole output layout bounding box.
     * These store the overlay output's origin and total layout bounds in
     * compositor logical coordinates. */
    bool output_layout_valid;
    int output_origin_x, output_origin_y; /* absolute Sway tree coordinates */
    int output_layout_x, output_layout_y, output_layout_w, output_layout_h;
    /* Sway 1.12 stops rendering the normal overlay during a session lock.
     * Other render stalls also pause input until we receive a fresh frame. */
    bool heartbeat_enabled;
    bool want_session_heartbeat;
    bool hb_configured;
    bool hb_started;
    bool hb_cb_pending;
    bool hb_have_cb;
    bool hb_stalled;
    bool hb_require_fresh;
    uint64_t hb_started_ms;
    uint64_t hb_last_cb_ms;
    uint64_t hb_last_commit_ms;
    void *hb_surface;
    void *hb_layer_surface;
    void *hb_buffer;
    void *hb_callback;
    void *hb_data;
    size_t hb_size;
    /* Native Sway output binding and layer-surface loss recovery.  Losing the
     * overlay's output closes only that output's layer surfaces; the Wayland
     * connection stays alive and the session waits for the same output name
     * to return before rebuilding the main and heartbeat layers on it. */
    char target_output_name[64];
    void *target_output;
    void *outputs;
    bool output_lost;
    bool output_cleanup_pending;
    bool output_recovery_pending;
    /* Sway: use an ordered sync while the active view is visible on our
     * output. Without that evidence require a newly rendered frame. */
    bool gate_invalidated;
    bool gate_raw_seen;
    uint64_t gate_discard_before_us;
    uint64_t gate_last_ok_ms;
    struct t2k_overlay_gate_event gate_q[T2K_OVERLAY_GATE_EVENTS];
    int gate_head;
    int gate_count;
    uint32_t gate_token_counter;
    uint32_t gate_open_token;
    bool gate_open_requested;
    uint32_t gate_validated_token;
    bool gate_overflow;
    struct t2k_overlay_gate_cb gate_cbs[T2K_OVERLAY_GATE_FRAMES];
    void *bufs[8];
    void *main_bufs[2];
    bool force_full_redraw;
    int cur_buf;
    uint32_t *master_px;
    size_t master_size;
    int master_w, master_h;
    struct t2k_snap master_snap;
    bool master_have_snap;
    bool master_editing_clean;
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
/* Native Sway: remember the output name this session's layers belong to. */
void t2k_overlay_set_target_output(struct t2k_overlay *ov, const char *name);
/* True while the main layer surface is absent because its output/layer was
 * closed by the compositor.  The Wayland connection remains healthy. */
bool t2k_overlay_output_lost(struct t2k_overlay *ov);
/* Rebuild main + heartbeat layers bound to the original output name once that
 * output is active again.  Returns 1 if a rebuild was started, 0 if already
 * pending/recovered, or -1 if the target output is not available yet (caller
 * retries). */
int t2k_overlay_recover_output(struct t2k_overlay *ov);
/* Wayland poll integration: prepare returns wl fd (or -1), poll_result after poll. */
int t2k_overlay_prepare_poll(struct t2k_overlay *ov);
int t2k_overlay_poll_result(struct t2k_overlay *ov, bool readable);
/* Redraw if configured and a buffer is free; sets pending_redraw if busy. */
void t2k_overlay_redraw(struct t2k_overlay *ov);
/* Poll the active XWayland cursor image for the nested-compositor software
 * cursor mirror (no-op when using the compositor cursor). */
void t2k_overlay_poll_soft_cursor(struct t2k_overlay *ov);
/* Update only the software-cursor position from the shared nested cursor
 * state without waiting for the 8ms polling interval or touching XFixes. */
void t2k_overlay_poll_soft_cursor_now(struct t2k_overlay *ov);
bool t2k_overlay_has_pending(const struct t2k_overlay *ov);

/* Pure-Wayland pointer injection (zwlr_virtual_pointer_v1) into inner compositor. */
bool t2k_overlay_has_virtual_pointer(const struct t2k_overlay *ov);
bool t2k_overlay_pointer_on_overlay(const struct t2k_overlay *ov);
bool t2k_overlay_touch_active(const struct t2k_overlay *ov);
bool t2k_overlay_app_camera(const struct t2k_overlay *ov);
const struct t2k_gesture *t2k_overlay_gesture(const struct t2k_overlay *ov, bool camera);
uint64_t t2k_overlay_focus_seq(const struct t2k_overlay *ov);
void t2k_overlay_release_buttons(struct t2k_overlay *ov);
bool t2k_overlay_editor_focused(const struct t2k_overlay *ov);
bool t2k_overlay_reactivate_editor(struct t2k_overlay *ov);
bool t2k_overlay_mark_menu_target(struct t2k_overlay *ov);
bool t2k_overlay_menu_target_focused(const struct t2k_overlay *ov);
bool t2k_overlay_restore_menu_target(struct t2k_overlay *ov);
void t2k_overlay_poll_focus_restore(struct t2k_overlay *ov, uint64_t now);
int t2k_overlay_toplevel_snapshot(const struct t2k_overlay *ov,
                                 struct t2k_toplevel_entry *out, int max);
bool t2k_overlay_activate_toplevel_id(struct t2k_overlay *ov, uint64_t id);
void t2k_overlay_set_xwayland_focus_guard(struct t2k_overlay *ov, bool guard);
void t2k_overlay_reset_touch_state(struct t2k_overlay *ov);
void t2k_overlay_set_pointer_hole(struct t2k_overlay *ov, bool active, double x, double y);
void t2k_overlay_set_pointer_hole_pair(struct t2k_overlay *ov, bool active,
                                       double x, double y,
                                       double extra_x, double extra_y);
/* Mode-3 isolation degraded safety: force all pointer apertures closed so
 * touches cannot fall through to the application/game while the physical
 * touchscreen is no longer exclusively grabbed. Restores the saved aperture
 * position when cleared. */
void t2k_overlay_set_pointer_hole_suppressed(struct t2k_overlay *ov, bool suppressed);
void t2k_overlay_set_input_suppressed(struct t2k_overlay *ov, bool suppressed);
/* Native compositor-cursor hide: capture pointer focus on the overlay with
 * the pass-through hole disabled and clear the seat0/host-seat cursor images.
 * Restored by the next real relative motion through the hole pair handoff. */
void t2k_overlay_hide_compositor_cursor(struct t2k_overlay *ov,
                                        double x, double y);
/* Query the real XWayland pointer (native canvas coordinates) while an X11
 * client owns input focus. Used to re-anchor the pass-through aperture when a
 * confined/locked XWayland pointer prevented it from following earlier GUI
 * moves (for example after leaving a camera/pointer-lock view). */
bool t2k_overlay_query_xwayland_pointer_native(struct t2k_overlay *ov,
                                               double *x, double *y);
/* Watch XWayland cursor visibility during relative motion. Normally returns
 * false and callers keep advancing from their own logical pointer state. If
 * an X cursor was hidden (pointer lock / camera) and just became visible
 * again, re-anchor once to the real XWayland pointer and return true. */
bool t2k_overlay_prepare_xwayland_relative_motion(struct t2k_overlay *ov,
                                                  double *base_x,
                                                  double *base_y);
void t2k_overlay_note_cursor_motion(struct t2k_overlay *ov);
void t2k_overlay_track_cursor(struct t2k_overlay *ov, double x, double y);
/* Move the software cursor by a relative delta (and publish nested cursor
 * state) without injecting an absolute virtual-pointer warp. */
void t2k_overlay_track_cursor_relative(struct t2k_overlay *ov, double dx, double dy);
void t2k_overlay_set_compositor_cursor(struct t2k_overlay *ov, bool use);
/* Supplying the Sway logical output layout lets absolute virtual-pointer
 * injection map overlay-local coordinates to the correct output in a
 * multi-monitor layout (without it, single-output/nested behavior is kept). */
void t2k_overlay_set_output_layout(struct t2k_overlay *ov,
                                   int overlay_x, int overlay_y,
                                   int layout_x, int layout_y,
                                   int layout_w, int layout_h);
void t2k_overlay_to_sway_point(const struct t2k_overlay *ov, double x, double y,
                               double *gx, double *gy);
/* Use a non-interactive 1x1 surface to monitor Sway rendering. */
int t2k_overlay_enable_session_heartbeat(struct t2k_overlay *ov);
bool t2k_overlay_poll_session_heartbeat(struct t2k_overlay *ov, uint64_t now_ms);
bool t2k_overlay_session_heartbeat_prime(struct t2k_overlay *ov,
                                         int timeout_ms);
bool t2k_overlay_session_stalled(const struct t2k_overlay *ov);
/* After a raw-touch validation timeout, require a fresh heartbeat frame
 * callback requested after this call before allowing resume again. */
void t2k_overlay_require_fresh_frame_probe(struct t2k_overlay *ov,
                                           uint64_t now_ms);
/* True when the current touch gesture was started in an application camera /
 * pointer-lock state (hidden XWayland cursor at touch-down). */
bool t2k_overlay_touch_in_camera(const struct t2k_overlay *ov);
/* True when an application camera/pointer-lock cursor is active (or the
 * current direct-touch gesture started in camera mode). */
bool t2k_overlay_camera_locked(const struct t2k_overlay *ov);
/* Nested-labwc shim forwarding: the shim owns the physical host pointer/touch
 * and forwards touch events over IPC, while the cursor position is exchanged
 * through a small shared-memory file. The overlay becomes input-transparent. */
int t2k_overlay_enable_nested_input(struct t2k_overlay *ov, const char *shm_path);
bool t2k_overlay_get_cursor_pos(const struct t2k_overlay *ov, double *x, double *y);
void t2k_overlay_inject_touch_down(struct t2k_overlay *ov, int id, double x, double y);
void t2k_overlay_inject_touch_move(struct t2k_overlay *ov, int id, double x, double y);
void t2k_overlay_inject_touch_up(struct t2k_overlay *ov, int id);
void t2k_overlay_inject_touch_cancel(struct t2k_overlay *ov);
void t2k_overlay_inject_touch_frame(struct t2k_overlay *ov);
/* Raw libinput batches require a new compositor callback. Use ordered
 * sync with a visible active Sway view, or a rendered frame otherwise. */
void t2k_overlay_gate_touch_down(struct t2k_overlay *ov, int id, double x, double y);
void t2k_overlay_gate_touch_move(struct t2k_overlay *ov, int id, double x, double y);
void t2k_overlay_gate_touch_up(struct t2k_overlay *ov, int id);
void t2k_overlay_gate_touch_cancel(struct t2k_overlay *ov);
void t2k_overlay_gate_touch_frame(struct t2k_overlay *ov);
void t2k_overlay_touch_gate_kick(struct t2k_overlay *ov);
bool t2k_overlay_touch_gate_pump(struct t2k_overlay *ov);
void t2k_overlay_touch_gate_clear(struct t2k_overlay *ov);
bool t2k_overlay_touch_gate_needs_pause(struct t2k_overlay *ov, uint64_t now_ms);
uint64_t t2k_overlay_touch_gate_remaining_ms(const struct t2k_overlay *ov,
                                             uint64_t now_ms);
void t2k_overlay_hide_soft_cursor(struct t2k_overlay *ov);
void t2k_overlay_set_touch_probe_mode(struct t2k_overlay *ov, bool enable);
bool t2k_overlay_take_touch_probe_pos(struct t2k_overlay *ov, double *x, double *y);
void t2k_overlay_set_forward_touch(struct t2k_overlay *ov, bool enable);
void t2k_overlay_set_direct_touch(struct t2k_overlay *ov, bool enable);
void t2k_overlay_set_direct_touch_active(struct t2k_overlay *ov, bool active);
void t2k_overlay_set_touch_anchor(struct t2k_overlay *ov, double x, double y);
bool t2k_overlay_get_pointer_pos(const struct t2k_overlay *ov, double *x, double *y);
void t2k_overlay_set_passthrough_hole(struct t2k_overlay *ov, int slot, bool active, double x, double y);
void t2k_overlay_sync(struct t2k_overlay *ov);
void t2k_overlay_vpointer_motion_absolute(struct t2k_overlay *ov, double x, double y);
void t2k_overlay_vpointer_touch_down_absolute(struct t2k_overlay *ov, double x, double y);
void t2k_overlay_vpointer_motion_relative(struct t2k_overlay *ov, double dx, double dy);
void t2k_overlay_vpointer_button(struct t2k_overlay *ov, uint32_t button, bool pressed);
void t2k_overlay_vpointer_wheel(struct t2k_overlay *ov, uint32_t axis, int steps);
void t2k_overlay_vpointer_axis(struct t2k_overlay *ov, uint32_t axis, double value);

#endif
