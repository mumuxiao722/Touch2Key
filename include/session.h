/* Session launcher (native / nested gamescope / nested sway) and inner session.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_SESSION_H
#define T2K_SESSION_H

#include <stdbool.h>
#include "probe.h"

struct t2k_run_opts {
    const char *config_path;
    const char *game_cmd;
    enum t2k_backend backend;
    int width, height;          /* --resolution override for nested gamescope */
    bool inside;                /* internal: already inside target compositor */
    const char *test_touchscreen; /* diagnostic/test-only devnode override */
};

int t2k_session_run(const struct t2k_run_opts *opts);
int t2k_cmd_probe(const char *test_touchscreen);
int t2k_cmd_validate(const char *config_path);

#endif
