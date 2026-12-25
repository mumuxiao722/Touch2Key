/* Shared definitions between the nested-labwc wlscale shim and touch2key.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_NESTED_INPUT_H
#define T2K_NESTED_INPUT_H

#include <stdint.h>

#define T2K_NESTED_TOUCH_MAGIC 0x54324b54u

enum t2k_nested_touch_type {
    T2K_NESTED_TOUCH_DOWN = 1,
    T2K_NESTED_TOUCH_MOTION = 2,
    T2K_NESTED_TOUCH_UP = 3,
    T2K_NESTED_TOUCH_CANCEL = 4,
    T2K_NESTED_TOUCH_FRAME = 5,
    T2K_NESTED_TOUCH_CURSOR = 6,
};

struct t2k_nested_touch_msg {
    uint32_t magic;
    int32_t type;
    int32_t id;
    int32_t pad;
    double x;
    double y;
};

/* Logical cursor position shared between the shim (which converts physical
 * host pointer motion into relative motion from the current logical cursor)
 * and the overlay (which renders the software cursor). Coordinates are in
 * inner output native pixels, stored as 8.8 fixed point for tear-free atomic
 * access without floating-point races. */
struct t2k_nested_cursor_shm {
    uint32_t seq;
    int32_t valid;
    int32_t x_q8;
    int32_t y_q8;
    /* Set while Touch2Key's in-game UI owns keyboard focus.  The wlscale
     * shim then suppresses XWayland focus-loss notifications so fullscreen
     * GLFW/X11 games do not auto-iconify themselves while the overlay UI is
     * open.  Cleared after the UI closes so ordinary window switching
     * releases XWayland input focus and pointer locks. */
    uint32_t guard_xwayland_focus;
};

static inline void t2k_cursor_shm_write(struct t2k_nested_cursor_shm *c,
                                       double x, double y)
{
    if (!c) return;
    uint32_t s = __atomic_load_n(&c->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&c->seq, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    int32_t xq = (int32_t)(x >= 0.0 ? x * 256.0 + 0.5 : x * 256.0 - 0.5);
    int32_t yq = (int32_t)(y >= 0.0 ? y * 256.0 + 0.5 : y * 256.0 - 0.5);
    __atomic_store_n(&c->x_q8, xq, __ATOMIC_RELAXED);
    __atomic_store_n(&c->y_q8, yq, __ATOMIC_RELAXED);
    __atomic_store_n(&c->valid, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c->seq, s + 2u, __ATOMIC_RELEASE);
}

static inline int t2k_cursor_shm_read(const struct t2k_nested_cursor_shm *c,
                                      double *x, double *y)
{
    if (!c) return 0;
    for (int i = 0; i < 16; i++) {
        uint32_t s1 = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue;
        int32_t valid = __atomic_load_n(&c->valid, __ATOMIC_RELAXED);
        int32_t xq = __atomic_load_n(&c->x_q8, __ATOMIC_RELAXED);
        int32_t yq = __atomic_load_n(&c->y_q8, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE);
        if (s1 == s2 && valid) {
            if (x) *x = (double)xq / 256.0;
            if (y) *y = (double)yq / 256.0;
            return 1;
        }
    }
    return 0;
}

#endif
