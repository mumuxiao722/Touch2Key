/* Reserved HapticService interface for parsed USBIP rumble updates.
 * Device motor actuation is intentionally not implemented (out of scope).
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_HAPTIC_H
#define T2K_HAPTIC_H

#include <stdbool.h>
#include <stdint.h>

struct t2k_haptic_status {
    bool enabled;
    bool usbip_rumble_seen;
    uint8_t left;
    uint8_t right;
    uint64_t updates;
    char backend[32];
};

void t2k_haptic_init(bool enabled);
void t2k_haptic_set_enabled(bool enabled);
void t2k_haptic_rumble_update(uint32_t controller_index, uint8_t left, uint8_t right);
void t2k_haptic_get_status(struct t2k_haptic_status *out);

#endif
