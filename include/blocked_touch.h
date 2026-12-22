/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef T2K_BLOCKED_TOUCH_H
#define T2K_BLOCKED_TOUCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct t2k_blocked_touch;
struct t2k_overlay;
struct t2k_config;

enum t2k_touch_iso_state {
    T2K_TOUCH_ISO_FATAL = -1,
    T2K_TOUCH_ISO_WAITING = 0,
    T2K_TOUCH_ISO_ACTIVE = 1,
    T2K_TOUCH_ISO_DEGRADED = 2,
    T2K_TOUCH_ISO_SUSPENDED = 3,
};

struct t2k_touch_output {
    char name[64];
    int x, y, width, height; /* compositor logical layout rectangle */
    double scale; /* compositor logical scale (rect is already logical) */
    int transform; /* wl_output_transform enum 0..7 */
    bool active;
    bool focused;
};

const char *t2k_touch_iso_state_name(enum t2k_touch_iso_state state);

/* Create the mode-3 isolation manager.  physical_seat is the udev/libinput
 * seat (XDG_SEAT, default seat0), distinct from Sway's logical seat names.
 * overlay_output is the logical output currently covered by the overlay.
 * strict=true is used for mode 3: an explicit configuration/output error or
 * a present target touchscreen that cannot be exclusively grabbed returns -1
 * with err filled, so the caller must not start the game in a claimed-active
 * state.  With zero target devices present this returns 0 in WAITING state so
 * the caller can wait for hotplug. A non-NULL initial_pause_reason starts
 * SUSPENDED, deferring device access until the first resume. */
int t2k_blocked_touch_open(struct t2k_blocked_touch **out,
                           const struct t2k_config *cfg,
                           const char *physical_seat,
                           const struct t2k_touch_output *outputs, int n_outputs,
                           const struct t2k_touch_output *overlay_output,
                           bool strict, const char *initial_pause_reason,
                           char *err, size_t errlen);
void t2k_blocked_touch_close(struct t2k_blocked_touch *bt);
int t2k_blocked_touch_fd(const struct t2k_blocked_touch *bt);
/* udev monitor fd for prompt hotplug detection without polling udev from the
 * input hot path; returns -1 if unavailable.  Call monitor_notify() when it is
 * readable to drain events and request a rescan on the next tick. */
int t2k_blocked_touch_monitor_fd(const struct t2k_blocked_touch *bt);
void t2k_blocked_touch_monitor_notify(struct t2k_blocked_touch *bt);
/* Periodically re-enumerate target devices (hotplug, recovery, configuration
 * scope checks).  Never injects while not ACTIVE. */
void t2k_blocked_touch_tick(struct t2k_blocked_touch *bt, uint64_t now_ms);
/* Update output layout/scale/transform data from Sway IPC.  Returns true when
 * the geometry or overlay output changed (active isolation is dropped and
 * re-verified by the next tick, so touches are cancelled and sealed first). */
bool t2k_blocked_touch_set_outputs(struct t2k_blocked_touch *bt,
                                   const struct t2k_touch_output *outputs,
                                   int n_outputs,
                                   const struct t2k_touch_output *overlay_output);
/* Force the current libinput context to be dropped and re-verified (used for
 * poll errors / device invalidation). */
void t2k_blocked_touch_invalidate(struct t2k_blocked_touch *bt,
                                  const char *reason);
/* Dispatch libinput events and inject mapped touches.  Returns false if the
 * libinput context was lost; isolation state becomes DEGRADED and the caller
 * should cancel active touches/release controls/seal the hole but keep the
 * game process. */
bool t2k_blocked_touch_dispatch(struct t2k_blocked_touch *bt,
                                struct t2k_overlay *ov);
/* Lock-screen/session inactivity: suspend releases all exclusive grabs and
 * stops injection; resume re-enumerates and re-grabs devices. */
void t2k_blocked_touch_set_suspended(struct t2k_blocked_touch *bt,
                                     bool suspended, const char *reason);
enum t2k_touch_iso_state t2k_blocked_touch_state(
        const struct t2k_blocked_touch *bt);
const char *t2k_blocked_touch_detail(const struct t2k_blocked_touch *bt);
int t2k_blocked_touch_present(const struct t2k_blocked_touch *bt);
int t2k_blocked_touch_grabbed(const struct t2k_blocked_touch *bt);

/* Map normalized calibrated touch coordinates (0..1 in the device's native
 * orientation) through a wl_output_transform and the logical output layout
 * into overlay-local logical coordinates.  Exported for unit tests. */
void t2k_touch_iso_map_point(int transform, double u, double v,
                             int out_x, int out_y, int out_w, int out_h,
                             int overlay_x, int overlay_y,
                             int overlay_w, int overlay_h,
                             double *local_x, double *local_y);
#endif
