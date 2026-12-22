/* Session launcher (native / Sway / nested labwc) and inner session.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_SESSION_H
#define T2K_SESSION_H

#include <stdbool.h>
#include "probe.h"

struct t2k_run_opts {
    const char *config_path;
    const char *launch_cmd;
    enum t2k_backend backend;
    int width, height;          /* --resolution override for nested compositor */
    int touch_mode;             /* -1 = config default, else enum t2k_touch_mode */
    bool inside;                /* internal: already inside target compositor */
    bool defer_vpointer_on_touch; /* Sway native touchscreen: flush clicks after touch up */
    bool use_compositor_cursor; /* native layer-shell: let compositor/game own single cursor */
    bool wayland_pointer;        /* force the pure-Wayland pointer path */
    bool native_layer_shell;    /* native layer-shell: probe actual cursor via overlay pointer events */
    bool sway_touch_passthrough; /* Sway touchscreen: forward empty touches via virtual touchscreen */
    bool sway_seat_isolated;    /* native Sway: temporary persistent seat is active */
    char sway_fallback_seat[64]; /* original Sway logical seat for virtual outputs */
    const char *test_touchscreen; /* diagnostic/test-only devnode override */
};

int t2k_session_run(const struct t2k_run_opts *opts);
int t2k_cmd_probe(const char *test_touchscreen);
int t2k_cmd_validate(const char *config_path);

#endif
