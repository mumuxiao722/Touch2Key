/* Sway runtime touch-seat setup for native layer-shell sessions.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_SWAY_H
#define T2K_SWAY_H

#include <stdbool.h>

struct t2k_sway_state {
    bool is_sway;
    bool active;
    bool modified;
    int fd;
    char sock_path[512];
};

void t2k_sway_init(struct t2k_sway_state *st);
void t2k_sway_prepare(struct t2k_sway_state *st, bool move_touch_devices);
bool t2k_sway_cleanup(struct t2k_sway_state *st);
bool t2k_sway_restore_socket(const char *sock_path);

#endif
