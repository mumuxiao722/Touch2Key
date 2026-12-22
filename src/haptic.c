/* Reserved HapticService interface for parsed USBIP rumble updates.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "haptic.h"
#include "util.h"
#include <stdio.h>
#include <string.h>

static struct t2k_haptic_status g_status;
static bool g_last_valid;
static uint8_t g_last_left, g_last_right;

void t2k_haptic_init(bool enabled)
{
    memset(&g_status, 0, sizeof(g_status));
    g_status.enabled = enabled;
    snprintf(g_status.backend, sizeof(g_status.backend), "usbip-parse-only");
    g_last_valid = false;
    g_last_left = g_last_right = 0;
}

void t2k_haptic_set_enabled(bool enabled)
{
    g_status.enabled = enabled;
}

void t2k_haptic_rumble_update(uint32_t controller_index, uint8_t left, uint8_t right)
{
    (void)controller_index;
    if (!g_status.enabled) return;
    g_status.usbip_rumble_seen = true;
    g_status.left = left;
    g_status.right = right;
    g_status.updates++;
    if (!g_last_valid || g_last_left != left || g_last_right != right) {
        g_last_valid = true;
        g_last_left = left;
        g_last_right = right;
        T2K_INFO("haptic: usbip rumble parsed left=%u right=%u (parse-only, no motor backend)",
                 left, right);
    }
}

void t2k_haptic_get_status(struct t2k_haptic_status *out)
{
    if (out) *out = g_status;
}
