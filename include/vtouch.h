/* Virtual touchscreen for Sway touchscreen-mode passthrough.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_VTOUCH_H
#define T2K_VTOUCH_H

#include <stdbool.h>
#include <stddef.h>

#define T2K_VTOUCH_NAME "touch2key Virtual Touchscreen"
#define T2K_VTOUCH_MAX_SLOTS 16

struct t2k_vtouch {
    int fd;
    int active_count;
    int next_tid;
    bool slot_active[T2K_VTOUCH_MAX_SLOTS];
};

int t2k_vtouch_open(struct t2k_vtouch *v, char *err, size_t errlen);
void t2k_vtouch_down(struct t2k_vtouch *v, int slot, double nx, double ny);
void t2k_vtouch_move(struct t2k_vtouch *v, int slot, double nx, double ny);
void t2k_vtouch_up(struct t2k_vtouch *v, int slot);
void t2k_vtouch_release_all(struct t2k_vtouch *v);
void t2k_vtouch_close(struct t2k_vtouch *v);

#endif
