/* Sway runtime touch-seat setup for native layer-shell sessions.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_SWAY_H
#define T2K_SWAY_H

#include <stdbool.h>
#include <stddef.h>

#define T2K_MAX_SWAY_OUTPUTS 16
#define T2K_MAX_FALLBACK_SEATS 8

struct t2k_sway_output {
    char name[64];
    int x, y, width, height; /* logical layout rectangle */
    double scale; /* compositor logical scale (rect is already logical) */
    int transform; /* wl_output_transform enum 0..7 */
    bool active;
    bool focused;
};

struct t2k_sway_state {
    bool is_sway;
    bool active;
    bool modified;
    bool pointer_moved;
    int fd;
    char sock_path[512];
    char fallback_seat[64]; /* primary original Sway logical seat */
    /* All original fallback seats discovered before isolation.  Sway can have
     * more than one fallback seat; all of them must be restored on exit/guard. */
    char fallback_seats[T2K_MAX_FALLBACK_SEATS][64];
    int n_fallback_seats;
};

void t2k_sway_init(struct t2k_sway_state *st);
bool t2k_sway_available(void);
void t2k_sway_prepare(struct t2k_sway_state *st, bool move_touch_devices);
bool t2k_sway_move_host_pointer(struct t2k_sway_state *st);
int t2k_sway_pin_devices_to_seat(const char *seat,
                                 const char *const *names, size_t n,
                                 int wait_ms);
bool t2k_sway_cleanup(struct t2k_sway_state *st);
bool t2k_sway_restore_socket(const char *sock_path,
                             const char *const *fallback_seats,
                             int n_fallback_seats);
int t2k_sway_get_outputs(struct t2k_sway_output *out, int max);
bool t2k_sway_session_locked(void);
struct t2k_session_watch;
struct t2k_session_watch *t2k_session_watch_open(int display_fd);
int t2k_session_monitor_fd(const struct t2k_session_watch *watch);
int t2k_session_vt_fd(const struct t2k_session_watch *watch);
bool t2k_sway_session_active(struct t2k_session_watch *watch);
void t2k_session_watch_close(struct t2k_session_watch *watch);
/* Move a Sway seat cursor to layout-local pixel coordinates through IPC.
 * Unlike virtual-pointer absolute motion this does not synthesize a fake
 * relative-pointer delta for pointer-locked games. */
bool t2k_sway_seat_cursor_set(const char *seat, double x, double y);
bool t2k_sway_seat_cursor_move(const char *seat, int dx, int dy);
/* Whether Sway's layout tree has a visible application view covering the
 * given layout-local logical point.  Returns true on query failure so callers
 * conservatively keep the pass-through hole instead of stealing focus. */
bool t2k_sway_point_over_view(double x, double y);
bool t2k_sway_point_over_focused_view(double x, double y);

#endif
