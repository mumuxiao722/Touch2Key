/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "session.h"
#include "t2k-config.h"
#ifdef T2K_ENABLE_NESTED_FALLBACK
#include "appchooser.h"
#endif
#ifdef T2K_HAVE_LIBINPUT
#include "blocked_touch.h"
#endif
#include "config.h"
#include "editor.h"
#include "haptic.h"
#include "input.h"
#include "nested_input.h"
#include "output.h"
#include "overlay.h"
#include "probe.h"
#include "state.h"
#include "sway.h"
#include "usbip.h"
#include "util.h"
#include "vtouch.h"
#include "worker.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

static volatile sig_atomic_t g_signal = 0, g_reload = 0;

static void on_signal(int sig)
{
    if (sig == SIGHUP) g_reload = 1;
    else g_signal = sig;
}

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

static const char *runtime_dir(void)
{
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) return xdg;
    return "/tmp";
}

static int find_event_node(const char *name, char *out, size_t outlen)
{
    for (int i = 0; i < 128; i++) {
        char path[128];
        snprintf(path, sizeof(path), "/sys/class/input/event%d/device/name", i);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char buf[256] = "";
        if (!fgets(buf, sizeof(buf), f)) { fclose(f); continue; }
        fclose(f);
        buf[strcspn(buf, "\r\n")] = '\0';
        if (strcmp(buf, name) == 0) {
            if (out && outlen) snprintf(out, outlen, "/dev/input/event%d", i);
            return i;
        }
    }
    return -1;
}

static int wait_event_node(const char *name, char *out, size_t outlen, int timeout_ms)
{
    int elapsed = 0;
    for (;;) {
        int idx = find_event_node(name, out, outlen);
        if (idx >= 0) return idx;
        if (elapsed >= timeout_ms) return -1;
        usleep(20000);
        elapsed += 20;
    }
}

/* ---------------- inner session ---------------- */
struct inner_runtime {
    struct t2k_config cfg;
    struct t2k_state state;
    struct t2k_worker worker;
    struct t2k_outputs outputs;
    struct t2k_overlay overlay;
    struct t2k_input input;
    int mouse_fd;
    int nested_touch_fd;
    char nested_touch_path[512];
    char nested_shm_path[512];
    double vcur_x, vcur_y;
    bool vcur_init;
    struct { uint32_t button; bool pressed; uint64_t deadline_ms; } pbtn[8];
    int npbtn;
    bool defer_vpointer_on_touch;
    bool sway_touch_passthrough;
    bool use_compositor_cursor;
    bool native_layer_shell;
    bool native_initial_pointer_nudged;
    uint64_t redraw_deadline_ms;
    /* Managed single-finger actions share motion with the existing engines. */
    struct {
        int id, held;
        bool active, pending, second, moved, fired, camera;
        double x, y;
        uint64_t focus, deadline;
        const struct t2k_gesture *mapping;
    } gesture;
    bool direct_managed;
    bool direct_active;
    int direct_id;
    double direct_start_x, direct_start_y;
    double direct_last_x, direct_last_y;
    bool direct_moved;
    bool direct_long_fired;
    bool direct_camera;
    bool direct_left_down;
    bool direct_right_down;
    /* Background fingers tracked for mode-2 two-finger wheel scrolling. */
    struct {
        bool active;
        int id;
        double x, y;
    } direct_bg[8];
    bool direct_scroll_active;
    double direct_scroll_last_x, direct_scroll_last_y;
    double direct_scroll_acc_x, direct_scroll_acc_y;
    uint64_t direct_deadline_ms;
    uint64_t cursor_nudge_until_ms;
    uint64_t next_cursor_nudge_ms;
    struct t2k_vtouch vtouch;
    bool vtouch_opened;
    char focus_path[512];
    uint64_t last_focus_seq_file;
    int last_focus_state_file;
    struct {
        bool active;
        int wl_id;
        bool sent_down;
        bool pending_up;
        double down_x, down_y;
        double x, y;
    } fwd[T2K_VTOUCH_MAX_SLOTS];
    bool fwd_need_sync;
    pid_t game_pid;
    pid_t editor_pid;
    int editor_request; /* 1 layout, 2 settings, 3 quick menu, 4 confirm exit */
    bool launches_game;
    int menu_fd;
    char menu_command[PATH_MAX + 16];
    char pending_keys[128];
    uint64_t keys_deadline;
    char menu_error[512];
    char confirm_delete[PATH_MAX];
    int editor_touch;
    bool editor_pressed;
    bool editor_tap_valid;
    int editor_tap_id;
    double editor_tap_start_x, editor_tap_start_y;
    double editor_tap_x, editor_tap_y;
    uint64_t editor_tap_ms;
    bool editor_tap_moved;
    char windows_file[PATH_MAX];
    char panel_file[PATH_MAX];
    uint64_t windows_next_update_ms;
    uint64_t editor_refocus_ms;
    struct {
        struct t2k_control *ctl;
        int id, orientation;
        double start_x, start_y, x, y;
        bool moved;
    } drag;
};

static void request_exit_cb(void *ud)
{
    struct inner_runtime *rt = ud;
    rt->editor_request = 4;
}

static void ov_touch_flush(struct inner_runtime *rt)
{
    t2k_input_touch_frame(&rt->input, t2k_mono_ms());
}

static int fwd_find(struct inner_runtime *rt, int id)
{
    for (int i = 0; i < T2K_VTOUCH_MAX_SLOTS; i++)
        if (rt->fwd[i].active && rt->fwd[i].wl_id == id) return i;
    return -1;
}

static void flush_forward_pending(struct inner_runtime *rt)
{
    if (!rt->sway_touch_passthrough) return;
    while (rt->fwd_need_sync) {
        bool pending[T2K_VTOUCH_MAX_SLOTS];
        memset(pending, 0, sizeof(pending));
        bool any = false;
        for (int i = 0; i < T2K_VTOUCH_MAX_SLOTS; i++) {
            if (rt->fwd[i].active && !rt->fwd[i].sent_down) {
                pending[i] = true;
                any = true;
            }
        }
        rt->fwd_need_sync = false;
        if (!any) break;
        t2k_overlay_sync(&rt->overlay);
        double w = rt->overlay.width > 0 ? (double)rt->overlay.width : 1.0;
        double h = rt->overlay.height > 0 ? (double)rt->overlay.height : 1.0;
        for (int i = 0; i < T2K_VTOUCH_MAX_SLOTS; i++) {
            if (!pending[i] || !rt->fwd[i].active) continue;
            if (!rt->fwd[i].sent_down) {
                t2k_vtouch_down(&rt->vtouch, i, rt->fwd[i].down_x / w, rt->fwd[i].down_y / h);
                rt->fwd[i].sent_down = true;
            }
            if (rt->fwd[i].x != rt->fwd[i].down_x || rt->fwd[i].y != rt->fwd[i].down_y)
                t2k_vtouch_move(&rt->vtouch, i, rt->fwd[i].x / w, rt->fwd[i].y / h);
            if (rt->fwd[i].pending_up) {
                t2k_vtouch_up(&rt->vtouch, i);
                t2k_overlay_set_passthrough_hole(&rt->overlay, i, false, 0, 0);
                rt->fwd[i].active = false;
            }
        }
    }
}

static bool direct_touch_enabled(const struct inner_runtime *rt)
{
    return rt && !rt->sway_touch_passthrough &&
           rt->cfg.touch_mode == T2K_TOUCHSCREEN &&
           t2k_overlay_has_virtual_pointer(&rt->overlay);
}

static double direct_touch_slop(const struct inner_runtime *rt)
{
    /* 24 compositor-logical pixels: enough to absorb finger jitter on a tap or
     * long press without swallowing deliberate drags. */
    if (rt && rt->overlay.width > 0 && rt->overlay.surface_w > 0)
        return 24.0 * (double)rt->overlay.width / (double)rt->overlay.surface_w;
    return 24.0;
}

/* Motion stays with the touchpad worker or direct-touch engine. Only take
 * over button timing when a window mapping or delayed double tap needs it. */
static void gesture_cancel(struct inner_runtime *rt)
{
    if (rt->gesture.held)
        t2k_overlay_vpointer_button(&rt->overlay, rt->gesture.held, false);
    memset(&rt->gesture, 0, sizeof(rt->gesture));
}

static bool gesture_valid(struct inner_runtime *rt)
{
    const struct t2k_overlay *ov = &rt->overlay;
    return rt->gesture.focus == t2k_overlay_focus_seq(ov) &&
           rt->state.camera == rt->gesture.camera &&
           t2k_overlay_gesture(ov, rt->gesture.camera) == rt->gesture.mapping;
}

static bool gesture_target(struct inner_runtime *rt)
{
    if (!gesture_valid(rt)) return false;
    /* An unfocused window can be under the pointer even while the
     * configured window still owns the keyboard. Check before pressing. */
    if (!rt->native_layer_shell || !rt->gesture.mapping) return true;
    const struct t2k_overlay *ov = &rt->overlay;
    double x, y;
    if (!t2k_overlay_get_pointer_pos(ov, &x, &y) || ov->width <= 0 || ov->height <= 0)
        return false;
    double gx, gy;
    t2k_overlay_to_sway_point(ov, x, y, &gx, &gy);
    return t2k_sway_point_over_focused_view(gx, gy);
}

static void gesture_press(struct inner_runtime *rt, int button)
{
    if (!button || !gesture_target(rt)) return;
    t2k_overlay_vpointer_button(&rt->overlay, button, true);
    rt->gesture.held = button;
}

static void gesture_tick(struct inner_runtime *rt, uint64_t now)
{
    if (!rt->gesture.active && !rt->gesture.pending) return;
    if (!gesture_valid(rt)) {
        gesture_cancel(rt);
        return;
    }
    if (!rt->gesture.deadline || now < rt->gesture.deadline) return;
    rt->gesture.deadline = 0;
    if (rt->gesture.pending) {
        gesture_press(rt, BTN_LEFT);
        gesture_cancel(rt);
    } else {
        rt->gesture.fired = true;
        if (rt->gesture.mapping)
            gesture_press(rt, rt->gesture.mapping->hold);
        else if (rt->gesture.second && rt->cfg.pointer.tap_drag)
            gesture_press(rt, BTN_LEFT);
    }
}

static bool gesture_down(struct inner_runtime *rt, int id, double x, double y)
{
    const struct t2k_pointer_options *p = &rt->cfg.pointer;
    bool pad = rt->cfg.touch_mode == T2K_TOUCHPAD;
    uint64_t now = t2k_mono_ms();
    gesture_tick(rt, now);
    if (rt->gesture.active) {
        /* A second background finger belongs to the scroll engine. */
        gesture_cancel(rt);
        return true;
    }
    bool camera = rt->state.camera;
    const struct t2k_gesture *map = t2k_overlay_gesture(&rt->overlay, camera);
    if (!map && !(pad && p->tap_to_click && p->double_tap_right_click))
        return false;
    bool second = rt->gesture.pending &&
        hypot(x - rt->gesture.x, y - rt->gesture.y) <= 2 * direct_touch_slop(rt);
    if (rt->gesture.pending && !second)
        gesture_press(rt, BTN_LEFT);
    gesture_cancel(rt);
    rt->gesture.active = true;
    rt->gesture.mapping = map;
    rt->gesture.focus = t2k_overlay_focus_seq(&rt->overlay);
    rt->gesture.camera = camera;
    rt->gesture.id = id;
    rt->gesture.x = x;
    rt->gesture.y = y;
    rt->gesture.second = second;
    rt->gesture.deadline = now + (map ? map->hold_ms : p->double_tap_ms);
    return true;
}

static void gesture_move(struct inner_runtime *rt, int id, double x, double y)
{
    if (!rt->gesture.active || rt->gesture.id != id || rt->gesture.moved) return;
    gesture_tick(rt, t2k_mono_ms());
    if (!rt->gesture.active) return;
    double slop = direct_touch_slop(rt);
    if (rt->cfg.touch_mode == T2K_TOUCHPAD) slop *= 0.25;
    if (hypot(x - rt->gesture.x, y - rt->gesture.y) < slop) return;
    rt->gesture.moved = true;
    rt->gesture.deadline = 0;
    if (rt->gesture.second && !rt->gesture.fired && rt->cfg.pointer.tap_drag)
        gesture_press(rt, BTN_LEFT);
}

static void gesture_up(struct inner_runtime *rt, int id)
{
    if (!rt->gesture.active || rt->gesture.id != id) return;
    uint64_t now = t2k_mono_ms();
    gesture_tick(rt, now);
    if (!rt->gesture.active) return;
    if (!rt->gesture.moved && !rt->gesture.fired) {
        if (!rt->gesture.mapping && !rt->gesture.second) {
            rt->gesture.active = false;
            rt->gesture.pending = true;
            rt->gesture.deadline = now + rt->cfg.pointer.double_tap_ms;
            return;
        }
        gesture_press(rt, rt->gesture.mapping ? rt->gesture.mapping->tap : BTN_RIGHT);
    }
    /* A menu can warp during the hold. Keep both endpoints accessible
     * while XWayland ends its implicit grab. Re-hit-test the finger point
     * after release even if the compositor kept the same seat coordinates. */
    if (rt->gesture.fired && rt->gesture.held && rt->direct_active &&
        !rt->direct_camera && rt->native_layer_shell &&
        !t2k_overlay_camera_locked(&rt->overlay) && gesture_target(rt)) {
        double x = rt->direct_start_x, y = rt->direct_start_y;
        t2k_overlay_query_xwayland_pointer_native(&rt->overlay, &x, &y);
        t2k_overlay_set_pointer_hole_pair(&rt->overlay, true, rt->vcur_x, rt->vcur_y, x, y);
        gesture_cancel(rt);
        t2k_overlay_vpointer_touch_down_absolute(&rt->overlay, rt->vcur_x, rt->vcur_y);
        double nudge = rt->vcur_x < rt->overlay.width - 1 ? 1.0 : -1.0;
        t2k_overlay_vpointer_motion_absolute(&rt->overlay, rt->vcur_x + nudge, rt->vcur_y);
        t2k_overlay_vpointer_motion_absolute(&rt->overlay, rt->vcur_x, rt->vcur_y);
        return;
    }
    gesture_cancel(rt);
}

static int direct_bg_count(const struct inner_runtime *rt)
{
    int n = 0;
    for (int i = 0; i < 8; i++)
        if (rt->direct_bg[i].active) n++;
    return n;
}

static int direct_bg_find(const struct inner_runtime *rt, int id)
{
    for (int i = 0; i < 8; i++)
        if (rt->direct_bg[i].active && rt->direct_bg[i].id == id) return i;
    return -1;
}

static int direct_bg_add(struct inner_runtime *rt, int id, double x, double y)
{
    for (int i = 0; i < 8; i++) {
        if (rt->direct_bg[i].active) continue;
        rt->direct_bg[i].active = true;
        rt->direct_bg[i].id = id;
        rt->direct_bg[i].x = x;
        rt->direct_bg[i].y = y;
        return i;
    }
    return -1;
}

static void direct_bg_remove(struct inner_runtime *rt, int slot)
{
    if (slot < 0 || slot >= 8) return;
    rt->direct_bg[slot].active = false;
}

static void direct_scroll_clear(struct inner_runtime *rt)
{
    for (int i = 0; i < 8; i++)
        rt->direct_bg[i].active = false;
    rt->direct_scroll_active = false;
    rt->direct_scroll_acc_x = 0.0;
    rt->direct_scroll_acc_y = 0.0;
}

static void direct_scroll_rebase(struct inner_runtime *rt)
{
    int n = 0;
    double sx = 0.0, sy = 0.0;
    for (int i = 0; i < 8; i++) {
        if (!rt->direct_bg[i].active) continue;
        n++;
        sx += rt->direct_bg[i].x;
        sy += rt->direct_bg[i].y;
    }
    if (n >= 2) {
        rt->direct_scroll_last_x = sx / (double)n;
        rt->direct_scroll_last_y = sy / (double)n;
    }
    rt->direct_scroll_acc_x = 0.0;
    rt->direct_scroll_acc_y = 0.0;
}

static void direct_scroll_cancel_primary(struct inner_runtime *rt)
{
    if (rt->direct_left_down) {
        t2k_overlay_vpointer_button(&rt->overlay, BTN_LEFT, false);
        rt->direct_left_down = false;
    }
    if (rt->direct_right_down) {
        t2k_overlay_vpointer_button(&rt->overlay, BTN_RIGHT, false);
        rt->direct_right_down = false;
    }
    rt->direct_active = false;
    rt->direct_moved = false;
    rt->direct_long_fired = false;
}

static void direct_scroll_start(struct inner_runtime *rt)
{
    if (rt->direct_scroll_active) return;
    direct_scroll_cancel_primary(rt);
    rt->direct_scroll_active = true;
    direct_scroll_rebase(rt);
}

static void direct_scroll_update(struct inner_runtime *rt)
{
    if (!rt->direct_scroll_active) return;
    int n = direct_bg_count(rt);
    if (n < 2) return;
    double sx = 0.0, sy = 0.0;
    for (int i = 0; i < 8; i++) {
        if (!rt->direct_bg[i].active) continue;
        sx += rt->direct_bg[i].x;
        sy += rt->direct_bg[i].y;
    }
    double ax = sx / (double)n, ay = sy / (double)n;
    double dx = ax - rt->direct_scroll_last_x;
    double dy = ay - rt->direct_scroll_last_y;
    rt->direct_scroll_last_x = ax;
    rt->direct_scroll_last_y = ay;
    if (fabs(dx) < 0.01 && fabs(dy) < 0.01) return;
    rt->direct_scroll_acc_x += dx;
    rt->direct_scroll_acc_y += dy;
    const double step = 64.0;
    int wy = (int)(rt->direct_scroll_acc_y / step);
    int wx = (int)(rt->direct_scroll_acc_x / step);
    if (wy) {
        rt->direct_scroll_acc_y -= (double)wy * step;
        t2k_overlay_vpointer_axis(&rt->overlay, 0, -15.0 * wy);
    }
    if (wx) {
        rt->direct_scroll_acc_x -= (double)wx * step;
        t2k_overlay_vpointer_axis(&rt->overlay, 1, 15.0 * wx);
    }
}

static void direct_scroll_finish(struct inner_runtime *rt)
{
    if (!rt->direct_scroll_active) return;
    direct_scroll_clear(rt);
    if (!rt->direct_camera)
        t2k_overlay_set_pointer_hole(&rt->overlay, true,
                                     rt->vcur_x, rt->vcur_y);
    t2k_overlay_set_direct_touch_active(&rt->overlay, false);
    if (!rt->direct_camera && rt->overlay.compositor_cursor &&
        rt->overlay.soft_cursor_touch_hidden && rt->vcur_init) {
        t2k_overlay_hide_compositor_cursor(&rt->overlay,
                                           rt->vcur_x, rt->vcur_y);
    }
    rt->direct_camera = false;
}

static void direct_touch_check_long(struct inner_runtime *rt, uint64_t now)
{
    if (!rt->direct_active || rt->direct_long_fired || rt->direct_moved) return;
    if (now < rt->direct_deadline_ms) return;
    /* Delay the actual click until we know whether the finger starts moving:
     * stationary release = right click (GUI), long-press + slide = left drag
     * (GUI), and in camera/pointer-lock mode neither button is emitted. */
    rt->direct_long_fired = true;
}

static void direct_touch_down(struct inner_runtime *rt, int id, double x, double y)
{
    if (rt->direct_active) return;
    rt->direct_active = true;
    rt->direct_id = id;
    rt->direct_start_x = x;
    rt->direct_start_y = y;
    rt->direct_last_x = x;
    rt->direct_last_y = y;
    rt->direct_moved = false;
    rt->direct_long_fired = false;
    rt->direct_left_down = false;
    rt->direct_right_down = false;
    rt->direct_deadline_ms = t2k_mono_ms() + 500;
    rt->overlay.compositor_capture_hidden = false;
    rt->direct_camera = t2k_overlay_touch_in_camera(&rt->overlay);
    /* Cursor hiding is owned by handle_touch_down()/the touch visibility
     * policy.  Do not hide unconditionally here: at touch time the overlay
     * must still be able to move/show the software cursor immediately to the
     * finger position (native and nested labwc alike) when hiding is off. */
    /* Warp the pointer to the finger while the overlay still receives pointer
     * hit-testing (so GUI apps see the cursor enter at the finger position,
     * not a relative jump). Then shrink the overlay input region to visible
     * controls only during the gesture so clicks/drags reach the app or game
     * underneath while a second finger can still operate controls.
     * In camera/pointer-lock mode the app already owns/grab the pointer:
     * warping it to an arbitrary landing point is reported as a huge relative
     * camera delta, so leave the locked pointer and pass-through hole alone. */
    if (!rt->direct_camera) {
        t2k_overlay_set_pointer_hole(&rt->overlay, true, x, y);
        t2k_overlay_set_touch_anchor(&rt->overlay, x, y);
        rt->vcur_x = x;
        rt->vcur_y = y;
        rt->vcur_init = true;
    }
    /* Update the input region BEFORE warping the virtual pointer; otherwise
     * the warp itself makes the overlay the pointer focus and the subsequent
     * click is delivered back to the overlay instead of the app under the
     * finger. */
    t2k_overlay_set_direct_touch_active(&rt->overlay, true);
    if (!rt->direct_camera) {
        t2k_overlay_vpointer_touch_down_absolute(&rt->overlay, x, y);
        t2k_overlay_track_cursor(&rt->overlay, x, y);
        if (!rt->cfg.pointer.hide_on_touch)
            t2k_overlay_note_cursor_motion(&rt->overlay);
        /* Force the compositor to re-run pointer hit-testing after the overlay
         * leaves pointer hit-testing. An absolute motion to the same coordinate can
         * be a no-op; nudge 1px and return so the window under the finger receives
         * enter/motion at the exact touch position. */
        double nx = x;
        if (rt->overlay.width > 1)
            nx = (x < rt->overlay.width - 1) ? x + 1.0 : x - 1.0;
        t2k_overlay_vpointer_motion_absolute(&rt->overlay, nx, y);
        t2k_overlay_vpointer_motion_absolute(&rt->overlay, x, y);
    }
    /* If the active touch policy is hiding the cursor, re-hide it after the
     * warp in case the pointer entered a different XWayland window.  When
     * hiding is disabled, the absolute motion above
     * has already updated the software cursor to the touch point. */
    if (rt->overlay.soft_cursor_touch_hidden)
        t2k_overlay_hide_soft_cursor(&rt->overlay);
}

static void direct_touch_move(struct inner_runtime *rt, int id, double x, double y)
{
    if (!rt->direct_active || rt->direct_id != id) return;
    direct_touch_check_long(rt, t2k_mono_ms());
    if (!rt->direct_moved) {
        double dx = x - rt->direct_start_x;
        double dy = y - rt->direct_start_y;
        if (hypot(dx, dy) < direct_touch_slop(rt)) return;
        rt->direct_moved = true;
        if (!rt->direct_managed && !rt->direct_camera && rt->direct_long_fired &&
            !rt->direct_left_down) {
            /* Long-press followed by sliding is a left-button drag in GUI
             * mode.  In camera/pointer-lock mode the hold timeout never turns
             * into a click and the slide continues as camera look. */
            t2k_overlay_vpointer_button(&rt->overlay, BTN_LEFT, true);
            rt->direct_left_down = true;
        }
    }
    /* Drag is relative motion only (no button), starting from the touch-down
     * origin so the first reported delta never jumps between tap positions. */
    double step_x = x - rt->direct_last_x;
    double step_y = y - rt->direct_last_y;
    rt->direct_last_x = x;
    rt->direct_last_y = y;
    if (step_x == 0.0 && step_y == 0.0) return;
    /* Drag is relative motion only. Sending an absolute warp here breaks
     * pointer-locked games (and races the relative motion); keep the aperture
     * and input-region hole under the finger so the virtual pointer stays over
     * the app/game even when the finger slides across a control. */
    if (!rt->direct_camera) {
        /* Sway checks confinement at the current seat position before
         * applying the delta. Keep that point open through this step so
         * the overlay cannot take focus midway through a GUI drag. */
        if (rt->native_layer_shell)
            t2k_overlay_set_pointer_hole_pair(&rt->overlay, true, x, y,
                                              rt->vcur_x, rt->vcur_y);
        else
            t2k_overlay_set_pointer_hole(&rt->overlay, true, x, y);
    }
    t2k_overlay_vpointer_motion_relative(&rt->overlay, step_x, step_y);
    if (!rt->direct_camera) {
        t2k_overlay_track_cursor(&rt->overlay, x, y);
        rt->vcur_x = x;
        rt->vcur_y = y;
    }
}

static void direct_touch_finish(struct inner_runtime *rt)
{
    if (rt->direct_left_down) {
        /* Sway may hit-test the original grab point on release. Keep
         * both endpoints over the application until the seat is rebased. */
        if (rt->native_layer_shell && !rt->direct_camera)
            t2k_overlay_set_pointer_hole_pair(&rt->overlay, true,
                                              rt->vcur_x, rt->vcur_y,
                                              rt->direct_start_x, rt->direct_start_y);
        t2k_overlay_vpointer_button(&rt->overlay, BTN_LEFT, false);
        /* XWayland can restore the pre-drag seat position when it drops
         * a grab. Rebase Sway at the release point after delivering up,
         * without injecting a relative camera delta. */
        if (rt->native_layer_shell && !rt->direct_camera) {
            t2k_overlay_vpointer_touch_down_absolute(&rt->overlay,
                                                     rt->vcur_x, rt->vcur_y);
        }
        rt->direct_left_down = false;
    }
    if (rt->direct_right_down) {
        t2k_overlay_vpointer_button(&rt->overlay, BTN_RIGHT, false);
        rt->direct_right_down = false;
    }
    if (!rt->direct_camera)
        t2k_overlay_set_pointer_hole(&rt->overlay, true, rt->vcur_x, rt->vcur_y);
    t2k_overlay_set_direct_touch_active(&rt->overlay, false);
    if (!rt->direct_camera && rt->overlay.compositor_cursor &&
        rt->overlay.soft_cursor_touch_hidden &&
        rt->vcur_init) {
        t2k_overlay_hide_compositor_cursor(&rt->overlay, rt->vcur_x, rt->vcur_y);
    }
    rt->direct_active = false;
    rt->direct_moved = false;
    rt->direct_long_fired = false;
    rt->direct_camera = false;
}

static void direct_touch_up(struct inner_runtime *rt, int id)
{
    if (!rt->direct_active || rt->direct_id != id) return;
    direct_touch_check_long(rt, t2k_mono_ms());
    if (!rt->direct_managed && !rt->direct_moved) {
        if (rt->direct_long_fired) {
            /* Stationary long press is a right click in GUI mode only. */
            if (!rt->direct_camera) {
                t2k_overlay_vpointer_button(&rt->overlay, BTN_RIGHT, true);
                t2k_overlay_vpointer_button(&rt->overlay, BTN_RIGHT, false);
            }
        } else {
            /* A short tap is a left click at the touch-down origin. */
            t2k_overlay_vpointer_button(&rt->overlay, BTN_LEFT, true);
            t2k_overlay_vpointer_button(&rt->overlay, BTN_LEFT, false);
        }
    }
    direct_touch_finish(rt);
}

static bool read_editor_panel_rect(const struct inner_runtime *rt,
                                   double *x0, double *y0,
                                   double *x1, double *y1)
{
    if (!rt || !rt->panel_file[0]) return false;
    FILE *f = fopen(rt->panel_file, "r");
    if (!f) return false;
    int a = 0, b = 0, c = 0, d = 0;
    int n = fscanf(f, "%d %d %d %d", &a, &b, &c, &d);
    fclose(f);
    if (n != 4 || c <= a || d <= b) return false;
    if (x0) *x0 = a;
    if (y0) *y0 = b;
    if (x1) *x1 = c;
    if (y1) *y1 = d;
    return true;
}

static void ov_touch_down(void *ud, int id, double x, double y)
{
    struct inner_runtime *rt = ud;
    if (rt->editor_pid || rt->editor_request) {
        /* Isolated and nested touchscreens do not reach GTK directly. Use
         * one pointer only while the editor owns the active output. */
        if (!rt->editor_pid) return;
        if (!rt->native_layer_shell &&
            !t2k_overlay_editor_focused(&rt->overlay)) {
            if (rt->nested_touch_fd >= 0)
                t2k_overlay_reactivate_editor(&rt->overlay);
            return;
        }
        if (rt->cfg.touch_mode == T2K_TOUCHPAD) {
            double px0 = 0, py0 = 0, px1 = 0, py1 = 0;
            bool on_panel = read_editor_panel_rect(rt, &px0, &py0, &px1, &py1) &&
                            x >= px0 && x <= px1 && y >= py0 && y <= py1;
            if (on_panel) {
                /* Touches on the QuickMenu side panel act as direct touches on
                 * its buttons. */
                if (rt->editor_pressed) return;
                rt->editor_touch = id;
                rt->editor_pressed = true;
                rt->vcur_x = x;
                rt->vcur_y = y;
                rt->vcur_init = true;
                t2k_overlay_vpointer_motion_absolute(&rt->overlay, x, y);
                t2k_overlay_track_cursor(&rt->overlay, x, y);
                t2k_overlay_note_cursor_motion(&rt->overlay);
                t2k_overlay_vpointer_button(&rt->overlay, BTN_LEFT, true);
                return;
            }
            /* The rest of the screen is the touchpad: relative cursor motion
             * and tap/drag/scroll via the touchpad worker, so a tap clicks at
             * the visible cursor position rather than under the finger. */
            rt->input.touchpad_only = true;
            rt->input.tap_managed = false;
            t2k_input_touch_down(&rt->input, id, x, y);
            ov_touch_flush(rt);
            return;
        }
        if (rt->editor_pressed) return;
        rt->editor_touch = id;
        rt->editor_pressed = true;
        rt->vcur_x = x;
        rt->vcur_y = y;
        rt->vcur_init = true;
        t2k_overlay_vpointer_motion_absolute(&rt->overlay, x, y);
        t2k_overlay_track_cursor(&rt->overlay, x, y);
        t2k_overlay_note_cursor_motion(&rt->overlay);
        t2k_overlay_vpointer_button(&rt->overlay, BTN_LEFT, true);
        return;
    }
    const struct t2k_control *control = t2k_input_control_at(&rt->input, x, y);
    if (control && (control->draggable || !strcmp(control->action_name, "open_menu") ||
                    !strcmp(control->action_name, "toggle_gui") ||
                    !strncmp(control->action_name, "edit_", 5))) {
        if (!rt->drag.ctl) {
            rt->drag.ctl = (struct t2k_control *)control;
            rt->drag.id = id;
            rt->drag.orientation = rt->state.orient_idx;
            rt->drag.x = control->rect.x;
            rt->drag.y = control->rect.y;
            rt->drag.start_x = x;
            rt->drag.start_y = y;
            rt->drag.moved = false;
        }
        return;
    }
    T2K_INFO("touch down id=%d x=%.0f y=%.0f control=%d", id, x, y, control != NULL);
    bool pad = rt->cfg.touch_mode == T2K_TOUCHPAD &&
               (!control || control->type == CTL_TOUCHPAD);
    if (!pad && rt->gesture.pending) gesture_cancel(rt);
    rt->input.tap_managed = pad && gesture_down(rt, id, x, y);
    if (rt->sway_touch_passthrough && !control) {
        for (int i = 0; i < T2K_VTOUCH_MAX_SLOTS; i++) {
            if (rt->fwd[i].active) continue;
            rt->fwd[i].active = true;
            rt->fwd[i].wl_id = id;
            rt->fwd[i].sent_down = false;
            rt->fwd[i].pending_up = false;
            rt->fwd[i].down_x = rt->fwd[i].x = x;
            rt->fwd[i].down_y = rt->fwd[i].y = y;
            t2k_overlay_set_passthrough_hole(&rt->overlay, i, true, x, y);
            rt->fwd_need_sync = true;
            return;
        }
        return;
    }
    if (direct_touch_enabled(rt) && !control) {
        if (direct_bg_find(rt, id) >= 0) return;
        int before = direct_bg_count(rt);
        if (before == 0) {
            direct_scroll_clear(rt);
            direct_bg_add(rt, id, x, y);
            rt->direct_managed = gesture_down(rt, id, x, y);
            direct_touch_down(rt, id, x, y);
        } else {
            gesture_cancel(rt);
            direct_bg_add(rt, id, x, y);
            if (!rt->direct_scroll_active)
                direct_scroll_start(rt);
            else
                direct_scroll_rebase(rt);
        }
        return;
    }
    t2k_input_touch_down(&rt->input, id, x, y);
    ov_touch_flush(rt);
}
static void ov_touch_move(void *ud, int id, double x, double y)
{
    struct inner_runtime *rt = ud;
    if (rt->editor_pid || rt->editor_request) {
        if (rt->editor_pid && rt->cfg.touch_mode == T2K_TOUCHPAD) {
            if (rt->editor_pressed && rt->editor_touch == id) {
                rt->vcur_x = x;
                rt->vcur_y = y;
                rt->vcur_init = true;
                t2k_overlay_vpointer_motion_absolute(&rt->overlay, x, y);
                t2k_overlay_track_cursor(&rt->overlay, x, y);
                t2k_overlay_note_cursor_motion(&rt->overlay);
                return;
            }
            t2k_input_touch_move(&rt->input, id, x, y);
            ov_touch_flush(rt);
            return;
        }
        if (rt->editor_pressed && rt->editor_touch == id &&
            (rt->native_layer_shell ||
             t2k_overlay_editor_focused(&rt->overlay))) {
            rt->vcur_x = x;
            rt->vcur_y = y;
            rt->vcur_init = true;
            t2k_overlay_vpointer_motion_absolute(&rt->overlay, x, y);
            t2k_overlay_track_cursor(&rt->overlay, x, y);
            t2k_overlay_note_cursor_motion(&rt->overlay);
        }
        return;
    }
    if (rt->drag.ctl && rt->drag.id == id) {
        double dx = x - rt->drag.start_x, dy = y - rt->drag.start_y;
        double w = rt->overlay.width, h = rt->overlay.height, edge = fmin(w, h);
        if (!rt->drag.moved && hypot(dx, dy) < fmax(8, edge * .012)) return;
        rt->drag.moved = true;
        if (!rt->drag.ctl->draggable || edge <= 0) return;
        if (rt->drag.ctl == &rt->state.menu) {
            t2k_state_move_menu(&rt->state, rt->drag.x + dx / w, rt->drag.y + dy / h);
            return;
        }
        struct t2k_rect_n *r = &rt->drag.ctl->rect;
        r->x = fmax(0, fmin(1 - r->w * edge / w, rt->drag.x + dx / w));
        r->y = fmax(0, fmin(1 - r->h * edge / h, rt->drag.y + dy / h));
        rt->state.seq++;
        return;
    }
    gesture_move(rt, id, x, y);
    if (direct_touch_enabled(rt)) {
        int bi = direct_bg_find(rt, id);
        if (bi >= 0) {
            rt->direct_bg[bi].x = x;
            rt->direct_bg[bi].y = y;
            if (rt->direct_scroll_active) {
                if (direct_bg_count(rt) >= 2)
                    direct_scroll_update(rt);
                return;
            }
            if (rt->direct_active && rt->direct_id == id) {
                direct_touch_move(rt, id, x, y);
                return;
            }
            return;
        }
    }
    if (rt->sway_touch_passthrough) {
        int fi = fwd_find(rt, id);
        if (fi >= 0) {
            rt->fwd[fi].x = x;
            rt->fwd[fi].y = y;
            if (rt->fwd[fi].sent_down && !rt->fwd[fi].pending_up) {
                double w = rt->overlay.width > 0 ? (double)rt->overlay.width : 1.0;
                double h = rt->overlay.height > 0 ? (double)rt->overlay.height : 1.0;
                t2k_vtouch_move(&rt->vtouch, fi, x / w, y / h);
            }
            return;
        }
    }
    t2k_input_touch_move(&rt->input, id, x, y);
    ov_touch_flush(rt);
}
static void restore_compositor_cursor(struct inner_runtime *rt)
{
    if (!rt->use_compositor_cursor || !rt->vcur_init) return;
    /* Native Sway moves the physical touch device to a separate seat; touching
     * controls must not synthesize pointer motion on the main seat (Sway also
     * turns absolute motion into a relative delta). */
    if (rt->native_layer_shell) return;
    if (!t2k_overlay_has_virtual_pointer(&rt->overlay)) return;
    /* Reassert the pointer at its current virtual position.  Re-sending an
     * absolute warp makes the compositor re-run pointer focus/cursor
     * handling (notably after touch input hid the cursor) without moving
     * the visible cursor. */
    t2k_overlay_set_pointer_hole(&rt->overlay, true, rt->vcur_x, rt->vcur_y);
    t2k_overlay_vpointer_motion_absolute(&rt->overlay, rt->vcur_x, rt->vcur_y);
}

static void ov_touch_up(void *ud, int id)
{
    struct inner_runtime *rt = ud;
    T2K_INFO("touch up id=%d", id);
    if (rt->editor_pid || rt->editor_request) {
        if (rt->editor_pid && rt->cfg.touch_mode == T2K_TOUCHPAD) {
            if (rt->editor_pressed && rt->editor_touch == id) {
                t2k_overlay_vpointer_button(&rt->overlay, BTN_LEFT, false);
                rt->editor_pressed = false;
                return;
            }
            t2k_input_touch_up(&rt->input, id);
            ov_touch_flush(rt);
            return;
        }
        if (rt->editor_pressed && rt->editor_touch == id) {
            t2k_overlay_vpointer_button(&rt->overlay, BTN_LEFT, false);
            rt->editor_pressed = false;
        }
        return;
    }
    if (rt->drag.ctl && rt->drag.id == id) {
        const struct t2k_control *ctl = rt->drag.ctl;
        rt->drag.ctl = NULL;
        if (rt->drag.moved || rt->drag.orientation != rt->state.orient_idx) return;
        if (t2k_input_control_at(&rt->input, rt->drag.start_x, rt->drag.start_y) != ctl) return;
        if (!strcmp(ctl->action_name, "toggle_gui"))
            t2k_input_toggle_controls(&rt->input);
        else if (ctl == &rt->state.menu)
            rt->editor_request = 3;
        else if (!strcmp(ctl->action_name, "edit_layout"))
            rt->editor_request = 1;
        else if (!strcmp(ctl->action_name, "edit_settings"))
            rt->editor_request = 2;
        else {
            t2k_input_touch_down(&rt->input, id, rt->drag.start_x, rt->drag.start_y);
            ov_touch_flush(rt);
            t2k_input_touch_up(&rt->input, id);
            ov_touch_flush(rt);
        }
        return;
    }
    gesture_up(rt, id);
    if (direct_touch_enabled(rt)) {
        int bi = direct_bg_find(rt, id);
        if (rt->direct_scroll_active) {
            if (bi >= 0) direct_bg_remove(rt, bi);
            if (direct_bg_count(rt) == 0) {
                direct_scroll_finish(rt);
            } else {
                direct_scroll_rebase(rt);
            }
            return;
        }
        if (rt->direct_active && rt->direct_id == id) {
            if (bi >= 0) direct_bg_remove(rt, bi);
            direct_touch_up(rt, id);
            direct_scroll_clear(rt);
            return;
        }
        if (bi >= 0) {
            direct_bg_remove(rt, bi);
            return;
        }
    }
    if (rt->sway_touch_passthrough) {
        int fi = fwd_find(rt, id);
        if (fi >= 0) {
            if (rt->fwd[fi].sent_down) {
                t2k_vtouch_up(&rt->vtouch, fi);
                t2k_overlay_set_passthrough_hole(&rt->overlay, fi, false, 0, 0);
                rt->fwd[fi].active = false;
            } else {
                rt->fwd[fi].pending_up = true;
            }
            restore_compositor_cursor(rt);
            return;
        }
    }
    t2k_input_touch_up(&rt->input, id);
    ov_touch_flush(rt);
    restore_compositor_cursor(rt);
    if (rt->overlay.compositor_cursor &&
        rt->overlay.soft_cursor_touch_hidden &&
        rt->overlay.active_touch_count == 0) {
        t2k_overlay_hide_compositor_cursor(&rt->overlay,
                                           rt->vcur_x, rt->vcur_y);
    }
}
static void ov_touch_cancel(void *ud)
{
    struct inner_runtime *rt = ud;
    rt->drag.ctl = NULL;
    if (rt->editor_pressed) t2k_overlay_release_buttons(&rt->overlay);
    rt->editor_pressed = false;
    rt->editor_tap_valid = false;
    gesture_cancel(rt);
    if (direct_touch_enabled(rt)) {
        if (rt->direct_scroll_active)
            direct_scroll_finish(rt);
        else if (rt->direct_active)
            direct_touch_finish(rt);
        direct_scroll_clear(rt);
    }
    if (rt->sway_touch_passthrough) {
        for (int i = 0; i < T2K_VTOUCH_MAX_SLOTS; i++) {
            if (!rt->fwd[i].active) continue;
            if (rt->fwd[i].sent_down) t2k_vtouch_up(&rt->vtouch, i);
            t2k_overlay_set_passthrough_hole(&rt->overlay, i, false, 0, 0);
            rt->fwd[i].active = false;
        }
        rt->fwd_need_sync = false;
    }
    t2k_input_touch_cancel(&rt->input);
    ov_touch_flush(rt);
    restore_compositor_cursor(rt);
}
static void ov_touch_frame(void *ud)
{
    struct inner_runtime *rt = ud;
    /* Most events are flushed immediately above because the compositor does
     * not always emit wl_touch.frame after up; frame is a harmless flush. */
    ov_touch_flush(rt);
}

static int nested_touch_open(struct inner_runtime *rt)
{
    if (!rt->nested_touch_path[0]) return 0;
    unlink(rt->nested_touch_path);
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(rt->nested_touch_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", rt->nested_touch_path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    rt->nested_touch_fd = fd;
    T2K_INFO("nested touch socket ready: %s", rt->nested_touch_path);
    return 0;
}

static bool nested_touch_drain(struct inner_runtime *rt)
{
    bool cursor_wake = false;
    if (rt->nested_touch_fd < 0) return false;
    for (;;) {
        struct t2k_nested_touch_msg msg;
        ssize_t n = recv(rt->nested_touch_fd, &msg, sizeof(msg), MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n != (ssize_t)sizeof(msg) || msg.magic != T2K_NESTED_TOUCH_MAGIC)
            continue;
        switch (msg.type) {
        case T2K_NESTED_TOUCH_DOWN:
            t2k_overlay_inject_touch_down(&rt->overlay, msg.id, msg.x, msg.y);
            break;
        case T2K_NESTED_TOUCH_MOTION:
            t2k_overlay_inject_touch_move(&rt->overlay, msg.id, msg.x, msg.y);
            break;
        case T2K_NESTED_TOUCH_UP:
            t2k_overlay_inject_touch_up(&rt->overlay, msg.id);
            break;
        case T2K_NESTED_TOUCH_CANCEL:
            t2k_overlay_inject_touch_cancel(&rt->overlay);
            break;
        case T2K_NESTED_TOUCH_FRAME:
            t2k_overlay_inject_touch_frame(&rt->overlay);
            break;
        case T2K_NESTED_TOUCH_CURSOR:
            cursor_wake = true;
            break;
        default:
            break;
        }
    }
    return cursor_wake;
}

static void spawn_launch(struct inner_runtime *rt, const char *cmd)
{
    pid_t pid = fork();
    if (pid < 0) {
        T2K_ERR("fork launch failed: %s", strerror(errno));
        return;
    }
    if (pid == 0) {
        t2k_child_setup();
        setenv("T2K_LAUNCH_CMD", cmd, 1);
        /* Keep the shell alive as a process-group leader so a TERM from
         * parent-death kills the whole game process group reliably. */
        execl("/bin/sh", "sh", "-c",
              "trap 'kill -KILL -- -$$ 2>/dev/null; exit 137' TERM HUP INT; "
              "eval \"$T2K_LAUNCH_CMD\" & child=$!; wait \"$child\"",
              (char *)NULL);
        _exit(127);
    }
    rt->game_pid = pid;
    rt->cursor_nudge_until_ms = t2k_mono_ms() + 20000;
    rt->next_cursor_nudge_ms = t2k_mono_ms() + 300;
    T2K_INFO("launch spawned pid=%d cmd=%s", (int)pid, cmd);
    printf("GAME_SPAWNED pid=%d\n", (int)pid);
    fflush(stdout);
}

static void stop_game(struct inner_runtime *rt)
{
    if (rt->game_pid <= 0) return;
    pid_t pid = rt->game_pid;
    t2k_kill_descendants(pid, SIGTERM);
    kill(-pid, SIGTERM);
    kill(pid, SIGTERM);
    int st = 0;
    if (!t2k_wait_pid(pid, &st, 1500)) {
        t2k_kill_descendants(pid, SIGKILL);
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        t2k_wait_pid(pid, &st, 1000);
    }
    rt->game_pid = -1;
}

/* Cancel active contacts, release every simulated button/axis and seal the
 * pointer aperture.  Used for mode-3 isolation loss, non-mode-3 hotplug loss,
 * and session lock/inactivity across every touch mode. */
static void session_cancel_release_seal(struct inner_runtime *rt)
{
    rt->keys_deadline = 0;
    t2k_overlay_touch_gate_clear(&rt->overlay);
    t2k_overlay_inject_touch_cancel(&rt->overlay);
    gesture_cancel(rt);
    rt->npbtn = 0;
    t2k_overlay_release_buttons(&rt->overlay);
    t2k_input_release_all(&rt->input);
    t2k_outputs_release_all(&rt->outputs);
    t2k_overlay_set_pointer_hole_suppressed(&rt->overlay, true);
}

#ifdef T2K_HAVE_LIBINPUT
struct iso_ui_state {
    enum t2k_touch_iso_state state;
    char detail[768];
    bool sealed;
    bool launch_done;
};

static void iso_status_print(const struct t2k_blocked_touch *blocked)
{
    enum t2k_touch_iso_state st = t2k_blocked_touch_state(blocked);
    const char *detail = t2k_blocked_touch_detail(blocked);
    printf("TOUCH_ISOLATION state=%s grabbed=%d present=%d detail=%s\n",
           t2k_touch_iso_state_name(st),
           t2k_blocked_touch_grabbed(blocked),
           t2k_blocked_touch_present(blocked),
           detail && *detail ? detail : "-");
    fflush(stdout);
}

static int iso_query_outputs(struct t2k_touch_output *outs, int max,
                             const char *want_name,
                             struct t2k_touch_output *overlay_out,
                             char *err, size_t errlen)
{
    if (err && errlen) err[0] = '\0';
    struct t2k_sway_output so[T2K_MAX_SWAY_OUTPUTS];
    int n = t2k_sway_get_outputs(so, T2K_MAX_SWAY_OUTPUTS);
    if (n <= 0) {
        if (err && errlen)
            snprintf(err, errlen, "cannot query Sway output layout through IPC");
        return -1;
    }
    int on = n > max ? max : n;
    for (int i = 0; i < on; i++) {
        memset(&outs[i], 0, sizeof(outs[i]));
        size_t nn = strnlen(so[i].name, sizeof(outs[i].name) - 1);
        memcpy(outs[i].name, so[i].name, nn);
        outs[i].name[nn] = '\0';
        outs[i].x = so[i].x;
        outs[i].y = so[i].y;
        outs[i].width = so[i].width;
        outs[i].height = so[i].height;
        outs[i].scale = so[i].scale;
        outs[i].transform = so[i].transform;
        outs[i].active = so[i].active;
        outs[i].focused = so[i].focused;
    }
    int chosen = -1;
    if (want_name && *want_name) {
        for (int i = 0; i < on; i++)
            if (strcmp(outs[i].name, want_name) == 0) { chosen = i; break; }
        if (chosen < 0) {
            /* Keep the intended overlay output name even when it vanished.
             * Callers must degrade/seal rather than switch to another output
             * or keep injecting through the stale layout. */
            if (overlay_out) {
                memset(overlay_out, 0, sizeof(*overlay_out));
                size_t nn = strnlen(want_name, sizeof(overlay_out->name) - 1);
                memcpy(overlay_out->name, want_name, nn);
                overlay_out->name[nn] = '\0';
                overlay_out->active = false;
            }
            if (err && errlen)
                snprintf(err, errlen, "overlay output '%s' disappeared", want_name);
            return on;
        }
    } else {
        for (int i = 0; i < on; i++)
            if (outs[i].active && outs[i].focused) { chosen = i; break; }
        if (chosen < 0)
            for (int i = 0; i < on; i++)
                if (outs[i].active) { chosen = i; break; }
        if (chosen < 0) {
            if (err && errlen)
                snprintf(err, errlen, "no active Sway output for touch isolation");
            return -1;
        }
    }
    if (overlay_out) *overlay_out = outs[chosen];
    return on;
}

static void iso_apply_output_layout(struct inner_runtime *rt,
                                    const struct t2k_touch_output *outs, int n,
                                    const struct t2k_touch_output *ov)
{
    if (!rt || !outs || !ov || n <= 0) return;
    bool first = true;
    int minx = 0, miny = 0, maxx = 0, maxy = 0;
    for (int i = 0; i < n; i++) {
        if (!outs[i].active || outs[i].width <= 0 || outs[i].height <= 0)
            continue;
        int x0 = outs[i].x, y0 = outs[i].y;
        int x1 = x0 + outs[i].width, y1 = y0 + outs[i].height;
        if (first) {
            minx = x0; miny = y0; maxx = x1; maxy = y1;
            first = false;
        } else {
            if (x0 < minx) minx = x0;
            if (y0 < miny) miny = y0;
            if (x1 > maxx) maxx = x1;
            if (y1 > maxy) maxy = y1;
        }
    }
    if (!first && maxx > minx && maxy > miny)
        t2k_overlay_set_output_layout(&rt->overlay,
                                      ov->x, ov->y, minx, miny,
                                      maxx - minx, maxy - miny);
}

/* Reconciliation for every libinput isolation mode.  Whenever the blocked
 * touch manager is not ACTIVE (unplugged, degraded, suspended, waiting) the
 * caller keeps the manager alive, cancels touches, releases simulated
 * controls and seals the pointer aperture; recovery re-verifies and restores
 * only after every bound target is exclusively grabbed again.  Strict mode 3
 * additionally defers its game launch until that active+unpaused state. */
static void iso_sync_blocked(struct inner_runtime *rt,
                             struct t2k_blocked_touch *blocked,
                             struct iso_ui_state *ui,
                             const char *launch_cmd,
                             bool strict_mode3,
                             bool session_suspended)
{
    if (!blocked) return;
    enum t2k_touch_iso_state st = t2k_blocked_touch_state(blocked);
    const char *detail = t2k_blocked_touch_detail(blocked);
    bool active = st == T2K_TOUCH_ISO_ACTIVE;
    bool was_active = ui->state == T2K_TOUCH_ISO_ACTIVE;
    if (was_active && !active) {
        session_cancel_release_seal(rt);
        ui->sealed = true;
        if (st == T2K_TOUCH_ISO_SUSPENDED || session_suspended) {
            T2K_INFO("touch isolation paused (%s): touches cancelled, controls released, pointer hole sealed; game process kept running",
                     detail && *detail ? detail : "session locked or inactive");
        } else {
            T2K_WARN("touch isolation interrupted (%s): touches cancelled, simulated controls released, pointer hole sealed, game process kept running",
                     detail && *detail ? detail : t2k_touch_iso_state_name(st));
        }
    } else if (active && !session_suspended &&
               (!was_active || ui->sealed)) {
        if (ui->sealed) {
            t2k_overlay_set_pointer_hole_suppressed(&rt->overlay, false);
            ui->sealed = false;
        }
        T2K_INFO("touch isolation restored: %d/%d target touchscreen(s) exclusively grabbed",
                 t2k_blocked_touch_grabbed(blocked),
                 t2k_blocked_touch_present(blocked));
    }
    if (!active && !ui->sealed) {
        session_cancel_release_seal(rt);
        ui->sealed = true;
    }
    bool changed = ui->state != st ||
        strcmp(ui->detail, detail ? detail : "") != 0;
    ui->state = st;
    snprintf(ui->detail, sizeof(ui->detail), "%s", detail ? detail : "");
    if (changed) iso_status_print(blocked);
    if (strict_mode3 && !ui->launch_done && launch_cmd && *launch_cmd &&
        active && !session_suspended) {
        spawn_launch(rt, launch_cmd);
        ui->launch_done = true;
    }
    if (!launch_cmd || !*launch_cmd) ui->launch_done = true;
}
#endif /* T2K_HAVE_LIBINPUT */

/* Enter the unified paused state: cancel/release simulated input, seal the
 * pointer hole, suspend the libinput isolation manager (releasing exclusive
 * grabs), and keep the game process alive.  Safe to call repeatedly when
 * pause reasons overlap; only the first call logs/tears down input. */
static void session_begin_pause(struct inner_runtime *rt,
                                void *blocked_v, void *iso_ui_v,
                                const char *launch_cmd, bool mode3_native,
                                bool *session_paused, bool *session_sealed,
                                char *session_pause_reason, size_t reason_len,
                                const char *reason)
{
#ifdef T2K_HAVE_LIBINPUT
    struct t2k_blocked_touch *blocked = (struct t2k_blocked_touch *)blocked_v;
    struct iso_ui_state *iso_ui = (struct iso_ui_state *)iso_ui_v;
#else
    (void)blocked_v; (void)iso_ui_v; (void)launch_cmd; (void)mode3_native;
#endif
    if (!*session_paused) {
        snprintf(session_pause_reason, reason_len, "%s",
                 reason && *reason ? reason : "session paused");
        *session_paused = true;
        T2K_WARN("%s: pausing input injection, cancelling touches and releasing simulated controls",
                 session_pause_reason);
        session_cancel_release_seal(rt);
        t2k_overlay_set_input_suppressed(&rt->overlay, true);
        *session_sealed = true;
    }
#ifdef T2K_HAVE_LIBINPUT
    if (blocked) {
        if (t2k_blocked_touch_state(blocked) != T2K_TOUCH_ISO_SUSPENDED) {
            const char *r = session_pause_reason[0] ? session_pause_reason :
                            (reason && *reason ? reason : "session paused");
            t2k_blocked_touch_set_suspended(blocked, true, r);
        }
        if (iso_ui) {
            iso_ui->sealed = true;
            iso_sync_blocked(rt, blocked, iso_ui, launch_cmd,
                             mode3_native, true);
        }
    }
#endif
}

static void sync_pointer_before_button(struct inner_runtime *rt)
{
    if (rt->native_layer_shell || rt->overlay.editing ||
        t2k_overlay_camera_locked(&rt->overlay))
        return;
    t2k_overlay_set_pointer_hole(&rt->overlay, true, rt->vcur_x, rt->vcur_y);
    /* XWayland may ignore an absolute warp while the app has an X11 pointer
     * grab; use the same relative-preposition fallback as direct touch so a
     * touchpad click always lands at the displayed cursor position. */
    t2k_overlay_vpointer_touch_down_absolute(&rt->overlay,
                                             rt->vcur_x, rt->vcur_y);
}

static void flush_pending_buttons(struct inner_runtime *rt)
{
    if (rt->npbtn <= 0) return;
    if (rt->defer_vpointer_on_touch) {
        if (t2k_overlay_touch_active(&rt->overlay)) return;
        sync_pointer_before_button(rt);
        for (int i = 0; i < rt->npbtn; i++)
            t2k_overlay_vpointer_button(&rt->overlay, rt->pbtn[i].button, rt->pbtn[i].pressed);
        rt->npbtn = 0;
        return;
    }
    if (rt->cfg.touch_mode == T2K_TOUCHPAD &&
        t2k_overlay_touch_active(&rt->overlay)) {
        bool has_right = false;
        for (int i = 0; i < rt->npbtn; i++)
            if (rt->pbtn[i].button == BTN_RIGHT) has_right = true;
        /* Two-finger tap right click is produced while one finger may still be
         * physically down. Injecting the right button immediately races the
         * remaining touch up (Sway can drop it), leaving a stale touch point
         * that blocks the next single-finger drag. Deliver it after all
         * fingers have lifted. */
        if (has_right) return;
    }
    /* Re-anchor the pass-through hole at the virtual cursor before
     * delivering mouse buttons; never defer a button release waiting for
     * focus changes, which could otherwise leave a click stuck down.
     * Pointer-locked games treat an absolute warp as a camera jump. */
    sync_pointer_before_button(rt);
    for (int i = 0; i < rt->npbtn; i++)
        t2k_overlay_vpointer_button(&rt->overlay, rt->pbtn[i].button, rt->pbtn[i].pressed);
    rt->npbtn = 0;
}

/* Send accumulated worker relative motion through the virtual pointer's
 * relative request so labwc emits relative-pointer events for games that use
 * pointer-lock/raw-motion look.  The input-region hole and software cursor are
 * kept at the clamped touch cursor position. */
static void flush_touch_relative(struct inner_runtime *rt, double *rel_dx,
                                 double *rel_dy, bool *dirty)
{
    if (!*dirty && *rel_dx == 0.0 && *rel_dy == 0.0) return;
    /* Send relative motion while the old hole still gives pointer focus to
     * the game: compositors emit relative-pointer events before updating
     * focus, and those events are delivered to the currently focused client.
     * In nested labwc we then move the hole under the new cursor position
     * and re-anchor focus with an absolute request at the same coordinate.
     * In native layer-shell (Sway), absolute motion also synthesizes a
     * relative delta and breaks pointer locks; instead the hole follows the
     * actual cursor position reported by overlay wl_pointer enter/motion
     * probe events, while a locked cursor stays on the old hole. */
    if (rt->native_layer_shell && rt->cfg.touch_mode == T2K_TOUCHPAD &&
        (*rel_dx != 0.0 || *rel_dy != 0.0)) {
        t2k_overlay_note_cursor_motion(&rt->overlay);
        /* Native Sway touchpad: keep the pass-through aperture under the
         * predicted cursor position BEFORE moving the virtual pointer, just
         * like the isolated external-mouse path. The virtual pointer applies
         * our raw deltas without acceleration, so predicting the exact target
         * keeps application pointer focus continuous (no leave/enter hover
         * flicker) while unlocked. When an app holds a pointer lock the real
         * cursor stays at the locked point while relative events still reach
         * the focused client; the aperture is re-synchronized on the first
         * motion after lock release. */
        if (!t2k_overlay_camera_locked(&rt->overlay)) {
            double hx = rt->vcur_x, hy = rt->vcur_y;
            if (t2k_overlay_get_pointer_pos(&rt->overlay, &hx, &hy)) {
                if (t2k_overlay_prepare_xwayland_relative_motion(&rt->overlay,
                                                                 &hx, &hy)) {
                    rt->vcur_x = hx;
                    rt->vcur_y = hy;
                    rt->vcur_init = true;
                }
                double ox = hx, oy = hy;
                hx += *rel_dx;
                hy += *rel_dy;
                if (hx < 0) hx = 0;
                if (hy < 0) hy = 0;
                if (rt->overlay.width > 0 && hx > rt->overlay.width - 1)
                    hx = rt->overlay.width - 1;
                if (rt->overlay.height > 0 && hy > rt->overlay.height - 1)
                    hy = rt->overlay.height - 1;
                rt->vcur_x = hx;
                rt->vcur_y = hy;
                rt->vcur_init = true;
                /* Keep the old position open during this relative step so a
                 * compositor pointer constraint (e.g. XWayland XGrabPointer
                 * confinement) still sees the app under the cursor before moving. */
                t2k_overlay_set_pointer_hole_pair(&rt->overlay, true, hx, hy, ox, oy);
            }
        }
    }
    bool camera_locked = t2k_overlay_camera_locked(&rt->overlay);
    if (*rel_dx != 0.0 || *rel_dy != 0.0) {
        t2k_overlay_vpointer_motion_relative(&rt->overlay, *rel_dx, *rel_dy);
        if (!rt->native_layer_shell && !camera_locked) {
            /* Nested labwc: keep the software cursor and logical position in
             * step with the relative pointer stream without injecting an
             * absolute warp.  An absolute warp after every relative event is
             * seen by pointer-locked games as a second camera delta and makes
             * the view shake/tear; while locked, keep the logical cursor
             * frozen so leaving the camera returns it to the same place. */
            t2k_overlay_track_cursor_relative(&rt->overlay, *rel_dx, *rel_dy);
            t2k_overlay_set_pointer_hole(&rt->overlay, true,
                                         rt->vcur_x, rt->vcur_y);
        }
    }
    if (*rel_dx != 0.0 || *rel_dy != 0.0)
        t2k_overlay_note_cursor_motion(&rt->overlay);
    *rel_dx = 0.0;
    *rel_dy = 0.0;
    *dirty = false;
}

static int read_focus_state_file(const char *path, uint64_t *seq, int *state)
{
    if (!path || !*path) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[64];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    int st = -1;
    unsigned long long sq = 0;
    if (sscanf(buf, "%d %llu", &st, &sq) != 2) return 0;
    if (seq) *seq = (uint64_t)sq;
    if (state) *state = st;
    return 1;
}

static bool layout_needs_isolation(const struct t2k_config *cfg)
{
    const struct t2k_pointer_options *p = &cfg->pointer;
    return cfg->touch_mode == T2K_TOUCHSCREEN_BLOCKED || p->gestures_enabled ||
        (cfg->touch_mode == T2K_TOUCHPAD && (!p->tap_to_click ||
         p->double_tap_right_click || !p->tap_drag || !p->two_finger_right_click));
}

/* Follow atomic replacements as well as in-place edits. Wait for a stable
 * file before parsing; failed revisions never replace the running controls. */
struct layout_watch {
    struct stat seen;
    bool pending;
    uint64_t next_check;
};

static const char *watch_template_copy(const char *path, char buf[PATH_MAX])
{
    const char *target = t2k_edit_target(path);
    if (!target || target == path) return NULL;
    snprintf(buf, PATH_MAX, "%s", target);
    return buf;
}

static bool layout_changed(struct layout_watch *watch, const char *path,
                           uint64_t now, bool force)
{
    if (!force && now < watch->next_check) return false;
    watch->next_check = now + 200;
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode)) return false;
    const struct stat *prev = &watch->seen;
    if (!force && (st.st_ino != prev->st_ino || st.st_dev != prev->st_dev ||
            st.st_size != prev->st_size || st.st_mtim.tv_sec != prev->st_mtim.tv_sec ||
            st.st_mtim.tv_nsec != prev->st_mtim.tv_nsec ||
            st.st_ctim.tv_sec != prev->st_ctim.tv_sec || st.st_ctim.tv_nsec != prev->st_ctim.tv_nsec)) {
        watch->seen = st;
        watch->pending = true;
        return false;
    }
    if (!force && !watch->pending) return false;
    watch->pending = false;
    watch->seen = st;
    return true;
}

static void release_layout_inputs(struct inner_runtime *rt)
{
    rt->keys_deadline = 0;
    t2k_overlay_touch_gate_clear(&rt->overlay);
    ov_touch_cancel(rt);
    t2k_input_release_all(&rt->input);
    t2k_outputs_release_all(&rt->outputs);
    t2k_overlay_release_buttons(&rt->overlay);
    rt->npbtn = 0;
}

static int build_windows_text(const struct t2k_overlay *ov, char *buf, size_t cap)
{
    struct t2k_toplevel_entry wins[T2K_OVERLAY_TOPLEVEL_MAX];
    int nw = t2k_overlay_toplevel_snapshot(ov, wins, T2K_OVERLAY_TOPLEVEL_MAX);
    size_t woff = 0;
    if (cap) buf[0] = '\0';
    for (int wi = 0; wi < nw; wi++) {
        char title[128], app[128];
        snprintf(title, sizeof(title), "%s", wins[wi].title);
        snprintf(app, sizeof(app), "%s", wins[wi].app_id);
        for (char *p = title; *p; p++)
            if ((unsigned char)*p < 0x20) *p = ' ';
        for (char *p = app; *p; p++)
            if ((unsigned char)*p < 0x20) *p = ' ';
        int wrote = snprintf(buf + woff, cap - woff,
                             "%llu\t%d\t%s\t%s\n",
                             (unsigned long long)wins[wi].id,
                             (wins[wi].activated ? 1 : 0) |
                             (wins[wi].minimized ? 2 : 0),
                             app, title);
        if (wrote < 0 || (size_t)wrote >= cap - woff) break;
        woff += (size_t)wrote;
    }
    return (int)woff;
}

static void write_windows_file(struct inner_runtime *rt, const char *text)
{
    if (!rt || !rt->windows_file[0]) return;
    char tmp[PATH_MAX + 8];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", rt->windows_file) >= (int)sizeof(tmp))
        return;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    size_t len = strlen(text);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, text + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += (size_t)n;
    }
    close(fd);
    if (rename(tmp, rt->windows_file) < 0) unlink(tmp);
}

static void edit_begin(struct inner_runtime *rt, const char *path)
{
    bool settings = rt->editor_request == 2;
    bool confirm_exit = rt->editor_request == 4;
    bool menu = rt->editor_request == 3 || confirm_exit;
    rt->editor_request = 0;
    rt->windows_file[0] = '\0';
    rt->panel_file[0] = '\0';
    const char *dest = t2k_edit_target(path);
    if (!dest && !menu) { T2K_ERR("editor: no writable layout path"); return; }
    int pair[2] = { -1, -1 };
    if (menu && socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0) {
        T2K_ERR("menu: %s", strerror(errno));
        return;
    }
    release_layout_inputs(rt);
    bool menu_target = t2k_overlay_mark_menu_target(&rt->overlay);
    bool send_keys = menu && menu_target;
    char winbuf[8192];
    winbuf[0] = '\0';
    if (menu) {
        build_windows_text(&rt->overlay, winbuf, sizeof(winbuf));
        snprintf(rt->windows_file, sizeof(rt->windows_file),
                 "%s/touch2key-windows-%d.txt", runtime_dir(),
                 (int)getpid());
        snprintf(rt->panel_file, sizeof(rt->panel_file),
                 "%s/touch2key-panel-%d.txt", runtime_dir(),
                 (int)getpid());
        unlink(rt->panel_file);
        write_windows_file(rt, winbuf);
        rt->windows_next_update_ms = t2k_mono_ms() + 120;
    }
    pid_t pid = fork();
    if (!pid) {
        t2k_child_setup();
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        unsetenv("T2K_QUICK_FD");
        unsetenv("T2K_CONFIRM_DELETE");
        unsetenv("T2K_LIVE_ORIENTATION");
        unsetenv("T2K_LIVE_LAYER");
        if (menu) {
            close(pair[0]);
            if (fcntl(pair[1], F_SETFD, 0) < 0) _exit(1);
            char fd[32];
            snprintf(fd, sizeof(fd), "%d", pair[1]);
            setenv("T2K_QUICK_FD", fd, 1);
            setenv("T2K_SEND_KEYS", send_keys ? "1" : "0", 1);
            setenv("T2K_EDITOR_WRITABLE", dest ? "1" : "0", 1);
            setenv("T2K_MENU_ERROR", rt->menu_error, 1);
            setenv("T2K_CONFIRM_EXIT", confirm_exit ? "1" : "0", 1);
            if (rt->confirm_delete[0])
                setenv("T2K_CONFIRM_DELETE", rt->confirm_delete, 1);
            setenv("T2K_WINDOWS", winbuf, 1);
            setenv("T2K_WINDOWS_FILE", rt->windows_file, 1);
            setenv("T2K_PANEL_FILE", rt->panel_file, 1);
        }
        setenv("T2K_EDITOR_NESTED", rt->nested_touch_fd >= 0 ? "1" : "", 1);
        setenv("T2K_LAUNCHES_GAME", rt->launches_game ? "1" : "0", 1);
        setenv("T2K_LIVE_MODE", t2k_touch_mode_name(rt->cfg.touch_mode), 1);
        setenv("T2K_LIVE_SCENE", rt->state.camera ? "camera" : "gui", 1);
        int oi = rt->state.orient_idx;
        if (oi >= 0) {
            const struct t2k_orientation *o = &rt->cfg.orientations[oi];
            setenv("T2K_LIVE_ORIENTATION", o->name, 1);
            setenv("T2K_LIVE_LAYER", o->layers[rt->state.current_layer[oi]].id, 1);
        }
        _exit(t2k_editor_exec(path, dest ? dest : path, true, settings));
    }
    if (menu) close(pair[1]);
    if (pid < 0) {
        if (menu) close(pair[0]);
        if (rt->windows_file[0]) {
            unlink(rt->windows_file);
            rt->windows_file[0] = '\0';
        }
        if (rt->panel_file[0]) {
            unlink(rt->panel_file);
            rt->panel_file[0] = '\0';
        }
        T2K_ERR("editor: fork failed: %s", strerror(errno));
        return;
    }
    rt->menu_fd = pair[0];
    rt->menu_error[0] = 0;
    rt->confirm_delete[0] = 0;
    rt->editor_pid = pid;
    rt->editor_pressed = false;
    rt->editor_touch = -1;
    rt->editor_tap_valid = false;
    rt->editor_tap_moved = false;
    rt->input.touchpad_only = (rt->cfg.touch_mode == T2K_TOUCHPAD);
    rt->overlay.editing = true;
    rt->overlay.editing_cursor_synced = false;
    if (rt->cfg.touch_mode == T2K_TOUCHSCREEN_BLOCKED ||
        (rt->cfg.touch_mode == T2K_TOUCHSCREEN &&
         rt->cfg.pointer.hide_on_touch)) {
        rt->overlay.soft_cursor_auto_hidden = false;
        t2k_overlay_hide_soft_cursor(&rt->overlay);
    } else {
        rt->overlay.soft_cursor_hidden = false;
        rt->overlay.soft_cursor_auto_hidden = false;
        rt->overlay.soft_cursor_touch_hidden = false;
    }
    rt->overlay.cursor_last_motion_ms = t2k_mono_ms();
    t2k_overlay_set_xwayland_focus_guard(&rt->overlay, true);
    t2k_overlay_redraw(&rt->overlay);
    T2K_INFO("editor opened pid=%d settings=%d", (int)pid, settings);
}

/* Called between poll batches. The output devices and all references to
 * rt->cfg retain their addresses. Only the input engine and visual state
 * have per-control indices that must be rebuilt. */
static void edit_apply(struct inner_runtime *rt, const struct t2k_config *next, bool mode_only)
{
    bool camera = rt->state.camera;
    struct t2k_rect_n menu_rect = rt->state.menu.rect;
    bool menu_moved = rt->state.menu_moved, hidden = rt->state.controls_hidden;
    int layers[2];
    memcpy(layers, rt->state.current_layer, sizeof(layers));
    release_layout_inputs(rt);
    rt->overlay.gate_discard_before_us = t2k_mono_us();
    t2k_overlay_reset_touch_state(&rt->overlay);
    rt->overlay.pending_redraw = true;
    rt->overlay.force_full_redraw = true;
    t2k_state_destroy(&rt->state);
    rt->cfg = *next;
    t2k_haptic_set_enabled(rt->cfg.vibration);
    t2k_state_init(&rt->state, &rt->cfg);
    rt->state.menu.rect = menu_rect;
    rt->state.menu_moved = menu_moved;
    rt->state.controls_hidden = hidden;
    if (mode_only)
        memcpy(rt->state.current_layer, layers, sizeof(layers));
    t2k_state_set_screen(&rt->state, &rt->cfg, rt->overlay.width, rt->overlay.height);
    t2k_input_init(&rt->input, &rt->cfg, &rt->state, &rt->outputs, &rt->worker);
    rt->input.touchpad_only = rt->overlay.editing &&
                              rt->cfg.touch_mode == T2K_TOUCHPAD;
    t2k_input_set_exit_cb(&rt->input, request_exit_cb, rt);
    t2k_input_set_camera(&rt->input, camera);
    t2k_input_tick(&rt->input, t2k_mono_ms());
    rt->overlay.cursor_idle_hide_ms = rt->cfg.pointer.cursor_idle_hide_ms;
    if (rt->cfg.touch_mode == T2K_TOUCHSCREEN_BLOCKED ||
        (rt->cfg.touch_mode == T2K_TOUCHSCREEN &&
         rt->cfg.pointer.hide_on_touch)) {
        rt->overlay.soft_cursor_auto_hidden = false;
        t2k_overlay_hide_soft_cursor(&rt->overlay);
    } else {
        rt->overlay.soft_cursor_touch_hidden = false;
        t2k_overlay_note_cursor_motion(&rt->overlay);
    }
    t2k_overlay_set_direct_touch(&rt->overlay, direct_touch_enabled(rt));
    t2k_overlay_set_touch_probe_mode(&rt->overlay, rt->native_layer_shell && !direct_touch_enabled(rt));
    T2K_INFO("layout applied touch_mode=%s name=%s", t2k_touch_mode_name(rt->cfg.touch_mode), rt->cfg.name);
}

static bool edit_finish(struct inner_runtime *rt)
{
    int status = 0;
    pid_t result = waitpid(rt->editor_pid, &status, WNOHANG);
    if (result == 0 || (result < 0 && errno == EINTR)) return false;
    rt->editor_pid = 0;
    rt->overlay.editing = false;
    rt->overlay.pending_redraw = true;
    t2k_overlay_set_xwayland_focus_guard(&rt->overlay, false);
    t2k_input_release_all(&rt->input);
    rt->input.touchpad_only = false;
    rt->overlay.pending_redraw = true;
    rt->editor_pressed = false;
    rt->editor_tap_valid = false;
    rt->npbtn = 0;
    t2k_overlay_release_buttons(&rt->overlay);
    t2k_overlay_touch_gate_clear(&rt->overlay);
    rt->overlay.gate_discard_before_us = t2k_mono_us();
    t2k_overlay_reset_touch_state(&rt->overlay);
    if (rt->windows_file[0]) {
        unlink(rt->windows_file);
        rt->windows_file[0] = '\0';
    }
    if (rt->panel_file[0]) {
        unlink(rt->panel_file);
        rt->panel_file[0] = '\0';
    }
    if (rt->menu_fd >= 0) {
        /* Read one complete command only after a deliberate menu choice.
         * Closing, crashing or saving from the editor cannot switch files. */
        if (result > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 3) {
            ssize_t n = recv(rt->menu_fd, rt->menu_command, sizeof(rt->menu_command),
                             MSG_DONTWAIT | MSG_TRUNC);
            if (n > 0 && (size_t)n < sizeof(rt->menu_command) &&
                !memchr(rt->menu_command, 0, n)) rt->menu_command[n] = 0;
            else rt->menu_command[0] = 0;
        }
        close(rt->menu_fd);
        rt->menu_fd = -1;
        if (rt->menu_command[0]) {
            /* A window switch activates the chosen toplevel directly; do not
             * first reactivate the previous window (that re-focus race makes
             * a minimized game flash back up and immediately minimize). */
            if (strncmp(rt->menu_command, "window ", 7))
                t2k_overlay_restore_menu_target(&rt->overlay);
            return false;
        }
    }
    t2k_overlay_restore_menu_target(&rt->overlay);
    if (result < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        T2K_INFO("editor closed without applying (status=%d)", status);
        return false;
    }
    return true;
}

static void set_exit_labels(struct t2k_config *cfg, bool launches_game)
{
    for (int oi = 0; oi < cfg->n_orientations; oi++) {
        struct t2k_orientation *o = &cfg->orientations[oi];
        for (int li = 0; li < o->n_layers; li++) {
            struct t2k_layer *layer = &o->layers[li];
            for (int ci = 0; ci < layer->n_controls; ci++) {
                struct t2k_control *c = &layer->controls[ci];
                if (c->auto_exit_label)
                    snprintf(c->label, sizeof(c->label), "%s",
                             launches_game ? "结束游戏并退出 Touch2Key" : "退出 Touch2Key");
            }
        }
    }
}

static struct t2k_config *load_live_layout(struct inner_runtime *rt, const char *path)
{
    struct t2k_config *next = calloc(1, sizeof(*next));
    char err[384] = "";
    if (!next || !path || t2k_config_load(path, next, err, sizeof(err)) < 0 ||
        next->n_touchscreens != rt->cfg.n_touchscreens ||
        memcmp(next->touchscreens, rt->cfg.touchscreens, sizeof(next->touchscreens))) {
        T2K_ERR("live reload rejected for %s: %s", path, *err ? err : next ? "touchscreen mapping changed; restart required" : "out of memory");
        free(next);
        return NULL;
    }
    set_exit_labels(next, rt->launches_game);
    return next;
}

static int run_inner(struct t2k_run_opts opts, bool inside_process)
{
    (void)inside_process;
    struct inner_runtime *rt = calloc(1, sizeof(*rt));
    if (!rt) return 1;
    rt->game_pid = -1;
    rt->menu_fd = -1;
    rt->mouse_fd = -1;
    rt->nested_touch_fd = -1;
    int blocked_fd = -1;
#ifdef T2K_HAVE_LIBINPUT
    struct t2k_blocked_touch *blocked = NULL;
    struct iso_ui_state iso_ui;
    memset(&iso_ui, 0, sizeof(iso_ui));
    iso_ui.state = T2K_TOUCH_ISO_FATAL;
    struct t2k_touch_output touch_outs[T2K_MAX_SWAY_OUTPUTS];
    struct t2k_touch_output overlay_out;
    memset(touch_outs, 0, sizeof(touch_outs));
    memset(&overlay_out, 0, sizeof(overlay_out));
    int n_touch_outs = 0;
    bool have_overlay_out = false;
#else
    void *blocked = NULL, *iso_ui = NULL;
#endif
    {
        const char *nts = getenv("T2K_NESTED_TOUCH_SOCKET");
        if (nts && *nts)
            snprintf(rt->nested_touch_path, sizeof(rt->nested_touch_path), "%s", nts);
        const char *nshm = getenv("T2K_NESTED_CURSOR_SHM");
        if (nshm && *nshm)
            snprintf(rt->nested_shm_path, sizeof(rt->nested_shm_path), "%s", nshm);
        unsetenv("T2K_NESTED_TOUCH_SOCKET");
        unsetenv("T2K_NESTED_CURSOR_SHM");
    }
    rt->defer_vpointer_on_touch = opts.defer_vpointer_on_touch;
    rt->sway_touch_passthrough = opts.sway_touch_passthrough;
    rt->use_compositor_cursor = opts.use_compositor_cursor;
    rt->native_layer_shell = opts.native_layer_shell;
    const char *focus_env = getenv("T2K_FOCUS_FILE");
    if (focus_env && *focus_env)
        snprintf(rt->focus_path, sizeof(rt->focus_path), "%s", focus_env);
    unsetenv("T2K_FOCUS_FILE");
    rt->vtouch.fd = -1;
    rt->worker.fd = -1;
    rt->worker.pid = -1;
    rt->outputs.kbd_fd = -1;
    rt->outputs.pad_fd = -1;
    install_signals();
    g_signal = 0;

    char err[512] = "";
    struct layout_watch layout_watch = {0};
    char active_path[PATH_MAX];
    bool editor_saved = false;
    /* t2k_edit_target may reuse a static template path. Own both strings
     * so a failed layout pick cannot redirect the active file or watcher. */
    if (snprintf(active_path, sizeof(active_path), "%s", opts.config_path) >= (int)sizeof(active_path)) {
        free(rt);
        return 1;
    }
    opts.config_path = active_path;
    char watched_copy[PATH_MAX];
    const char *save_path = watch_template_copy(active_path, watched_copy);
    (void)stat(opts.config_path, &layout_watch.seen);
    struct stat applied_file = layout_watch.seen;
    if (t2k_config_load(opts.config_path, &rt->cfg, err, sizeof(err)) < 0) {
        T2K_ERR("config error: %s", err);
        free(rt);
        return 1;
    }
    rt->launches_game = opts.launch_cmd && *opts.launch_cmd;
    set_exit_labels(&rt->cfg, rt->launches_game);
    if (opts.touch_mode >= 0) rt->cfg.touch_mode = (enum t2k_touch_mode)opts.touch_mode;
    t2k_state_init(&rt->state, &rt->cfg);
    t2k_haptic_init(rt->cfg.vibration);
    if (t2k_config_pad_count(&rt->cfg) > 1)
        T2K_WARN("experimental multi-gamepad layout active (%d gamepad slots)",
                 t2k_config_pad_count(&rt->cfg));

    bool started_worker = false, opened_outputs = false, started_overlay = false;
    struct t2k_session_watch *watch = NULL;
    bool session_paused = false;
    bool session_sealed = false;
    char session_pause_reason[160] = "";
    int rc = 1;
    char exit_reason[128] = "normal";
    int wlfd = -1;

    nested_touch_open(rt);

    /* Authorize privileged vhci attach/detach once for this session; later
     * layout switches reuse the broker without further pkexec prompts. */
    t2k_usbip_preauthorize();

    /* 1. touchpad worker (creates single virtual mouse) */
    if (t2k_worker_start(&rt->worker, runtime_dir(), err, sizeof(err)) < 0) {
        T2K_ERR("worker start failed: %s", err);
        snprintf(exit_reason, sizeof(exit_reason), "worker failed");
        goto cleanup;
    }
    started_worker = true;
    char mouse_node[64] = "";
    int mouse_idx = wait_event_node("Touchpad Emulator", mouse_node, sizeof(mouse_node), 1500);
    T2K_INFO("worker started pid=%d mouse=%s", (int)rt->worker.pid, mouse_idx >= 0 ? mouse_node : "(not found)");
    if (mouse_idx >= 0) {
        /* udev sets node permissions asynchronously; retry briefly. */
        for (int attempt = 0; attempt < 100 && rt->mouse_fd < 0; attempt++) {
            rt->mouse_fd = open(mouse_node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (rt->mouse_fd < 0) usleep(10000);
        }
        if (rt->mouse_fd >= 0) {
            int grab = 1;
            if (ioctl(rt->mouse_fd, EVIOCGRAB, grab) < 0)
                T2K_WARN("cannot grab worker virtual mouse %s: %s", mouse_node, strerror(errno));
            else
                T2K_INFO("worker virtual mouse grabbed by main (routed via pure-Wayland virtual pointer)");
        } else {
            if (rt->mouse_fd < 0 && errno == EACCES)
                T2K_WARN("cannot open worker mouse %s: Permission denied (current user is not in the 'input' group; run 'sudo usermod -aG input $USER' and log in again)", mouse_node);
            else
                T2K_WARN("cannot open worker mouse %s: %s", mouse_node, strerror(errno));
        }
    }

    /* 2. keyboard + xbox gamepad outputs */
    if (t2k_outputs_open_cfg(&rt->outputs, &rt->cfg, &rt->worker, false,
                             err, sizeof(err)) < 0) {
        T2K_ERR("uinput outputs failed: %s", err);
        snprintf(exit_reason, sizeof(exit_reason), "uinput failed");
        goto cleanup;
    }
    opened_outputs = true;
    bool has_uinput_pad = false;
    int n_usbip_pads = 0;
    for (int ci = 0; ci < rt->cfg.n_controllers; ci++) {
        const struct t2k_controller_cfg *cc = &rt->cfg.controllers[ci];
        if (cc->kind != DEV_PAD) continue;
        if (strcmp(cc->backend, "usbip") == 0) n_usbip_pads++;
        else has_uinput_pad = true;
    }
    char kbd_node[64] = "", pad_node[64] = "";
    int ki = wait_event_node("touch2key Virtual Keyboard", kbd_node, sizeof(kbd_node), 1500);
    int pi = has_uinput_pad
        ? wait_event_node("Microsoft X-Box 360 pad", pad_node, sizeof(pad_node), 1500)
        : -1;
    if (has_uinput_pad) {
        T2K_INFO("output devices: keyboard=%s gamepad=%s usbip_pads=%d",
                 ki >= 0 ? kbd_node : "(not found)",
                 pi >= 0 ? pad_node : "(not found)", n_usbip_pads);
    } else {
        T2K_INFO("output devices: keyboard=%s gamepad=usbip usbip_pads=%d",
                 ki >= 0 ? kbd_node : "(not found)", n_usbip_pads);
    }
    if (opts.sway_seat_isolated) {
        const char *pin_seat = opts.sway_fallback_seat[0]
            ? opts.sway_fallback_seat : "seat0";
        const char *pin_names[3];
        size_t n_pin = 0;
        pin_names[n_pin++] = "Touchpad Emulator";
        pin_names[n_pin++] = "touch2key Virtual Keyboard";
        if (has_uinput_pad) pin_names[n_pin++] = "Microsoft X-Box 360 pad";
        int pinned = t2k_sway_pin_devices_to_seat(pin_seat,
                                                  pin_names, n_pin, 800);
        if (pinned > 0)
            T2K_INFO("sway: pinned %d touch2key output device(s) to original logical seat %s",
                     pinned, pin_seat);
        else
            T2K_WARN("sway: could not pin touch2key outputs to logical seat %s",
                     pin_seat);
    }

    /* 3. input engine bound to overlay touch callbacks (no EVIOCGRAB) */
    t2k_input_init(&rt->input, &rt->cfg, &rt->state, &rt->outputs, &rt->worker);
    rt->input.touchpad_only = rt->overlay.editing &&
                              rt->cfg.touch_mode == T2K_TOUCHPAD;
    t2k_input_set_exit_cb(&rt->input, request_exit_cb, rt);
    struct t2k_overlay_touch_cb tcb;
    memset(&tcb, 0, sizeof(tcb));
    tcb.ud = rt;
    tcb.down = ov_touch_down;
    tcb.move = ov_touch_move;
    tcb.up = ov_touch_up;
    tcb.cancel = ov_touch_cancel;
    tcb.frame = ov_touch_frame;
    t2k_overlay_set_touch_callbacks(&rt->overlay, &tcb);

    /* Decide isolation policy and snapshot the Sway output layout before the
     * overlay is mapped.  Sway auto-assigns the layer surface to the focused
     * workspace's output; keeping that same output name for device bindings
     * avoids a mismatch if the initial virtual-pointer positioning later
     * moves focus in a multi-output layout. */
    bool mode3_native = rt->native_layer_shell &&
                        rt->cfg.touch_mode == T2K_TOUCHSCREEN_BLOCKED;
    bool isolate = layout_needs_isolation(&rt->cfg);
#ifdef T2K_HAVE_LIBINPUT
    if (rt->native_layer_shell) {
        char pre_iso_err[768] = "";
        int pre_out_rc = iso_query_outputs(touch_outs, T2K_MAX_SWAY_OUTPUTS,
                                           NULL, &overlay_out,
                                           pre_iso_err, sizeof(pre_iso_err));
        if (pre_out_rc > 0) {
            n_touch_outs = pre_out_rc;
            have_overlay_out = true;
        }
    }
#endif

    /* 4. read-only overlay; Wayland wl_touch supplies surface-local coords. */
    rt->overlay.want_session_heartbeat = rt->native_layer_shell;
#ifdef T2K_HAVE_LIBINPUT
    if (rt->native_layer_shell && have_overlay_out && overlay_out.name[0])
        t2k_overlay_set_target_output(&rt->overlay, overlay_out.name);
#endif
    int ovrc = t2k_overlay_start(&rt->overlay, &rt->cfg, &rt->state);
    if (ovrc != 0) {
        T2K_ERR("overlay start failed rc=%d", ovrc);
        snprintf(exit_reason, sizeof(exit_reason), "overlay unavailable");
        goto cleanup;
    }
    started_overlay = true;
#ifdef T2K_HAVE_LIBINPUT
    if (rt->native_layer_shell && have_overlay_out && n_touch_outs > 0)
        iso_apply_output_layout(rt, touch_outs, n_touch_outs, &overlay_out);
#endif
    if (rt->native_layer_shell) {
        bool hb_ok =
            t2k_overlay_enable_session_heartbeat(&rt->overlay) == 0;
        bool unlocked = false;
        if (hb_ok) {
            unlocked = t2k_overlay_session_heartbeat_prime(&rt->overlay, 900);
        } else {
            T2K_WARN("overlay: session-lock render heartbeat unavailable; lock detection degraded");
        }
        watch = t2k_session_watch_open(wl_display_get_fd(rt->overlay.display));
        bool sess_active = t2k_sway_session_active(watch);
        if (!sess_active || (hb_ok && !unlocked)) {
            session_paused = true;
            snprintf(session_pause_reason, sizeof(session_pause_reason),
                     "%s", !sess_active ? "session inactive" :
                     "session locked (render heartbeat unavailable)");
            T2K_WARN("session starts %s; starting paused with input injection disabled",
                     session_pause_reason);
            t2k_overlay_set_input_suppressed(&rt->overlay, true);
        }
    }
    if (opts.use_compositor_cursor)
        t2k_overlay_set_compositor_cursor(&rt->overlay, true);
    if (rt->nested_shm_path[0] &&
        t2k_overlay_enable_nested_input(&rt->overlay, rt->nested_shm_path) < 0)
        T2K_WARN("nested cursor shm unavailable: %s", rt->nested_shm_path);
    if (direct_touch_enabled(rt)) {
        t2k_overlay_set_direct_touch(&rt->overlay, true);
        /* Start with the software cursor and logical anchor at screen center. */
        if (rt->overlay.width > 0 && rt->overlay.height > 0) {
            double cx = rt->overlay.width / 2.0;
            double cy = rt->overlay.height / 2.0;
            rt->vcur_x = cx;
            rt->vcur_y = cy;
            rt->vcur_init = true;
            t2k_overlay_set_pointer_hole(&rt->overlay, true, cx, cy);
            t2k_overlay_set_touch_anchor(&rt->overlay, cx, cy);
            t2k_overlay_vpointer_motion_absolute(&rt->overlay, cx, cy);
        }
    } else if (rt->cfg.touch_mode == T2K_TOUCHSCREEN_BLOCKED ||
               (rt->native_layer_shell &&
                rt->cfg.touch_mode == T2K_TOUCHSCREEN)) {
        /* touchscreen_blocked (and native-Sway touchscreen passthrough)
         * starts with the logical pointer/pass-through hole at center. */
        if (rt->overlay.width > 0 && rt->overlay.height > 0) {
            double cx = rt->overlay.width / 2.0;
            double cy = rt->overlay.height / 2.0;
            rt->vcur_x = cx;
            rt->vcur_y = cy;
            rt->vcur_init = true;
            t2k_overlay_set_pointer_hole(&rt->overlay, true, cx, cy);
            t2k_overlay_set_touch_anchor(&rt->overlay, cx, cy);
            t2k_overlay_vpointer_motion_absolute(&rt->overlay, cx, cy);
        }
    }
    /* Direct touch owns its absolute coordinates. A pointer enter queued
     * by a drag release may still contain the old grab origin. */
    if (rt->native_layer_shell && !direct_touch_enabled(rt))
        t2k_overlay_set_touch_probe_mode(&rt->overlay, true);
    if (t2k_overlay_has_virtual_pointer(&rt->overlay) &&
        rt->cfg.touch_mode == T2K_TOUCHPAD) {
        /* Seed one software cursor at the center and keep the game under its
         * pass-through hole. */
        rt->vcur_x = rt->overlay.width / 2.0;
        rt->vcur_y = rt->overlay.height / 2.0;
        rt->vcur_init = true;
        t2k_overlay_set_pointer_hole(&rt->overlay, true, rt->vcur_x, rt->vcur_y);
        t2k_overlay_vpointer_motion_absolute(&rt->overlay, rt->vcur_x, rt->vcur_y);
    }
    if (rt->sway_touch_passthrough) {
        t2k_overlay_set_forward_touch(&rt->overlay, true);
        char verr[256] = "";
        if (t2k_vtouch_open(&rt->vtouch, verr, sizeof(verr)) < 0) {
            T2K_ERR("sway touch passthrough: virtual touchscreen failed: %s", verr);
            snprintf(exit_reason, sizeof(exit_reason), "vtouch failed");
            goto cleanup;
        }
        rt->vtouch_opened = true;
        char vnode[64] = "";
        int vi = wait_event_node(T2K_VTOUCH_NAME, vnode, sizeof(vnode), 1500);
        usleep(200000);
        T2K_INFO("sway touch passthrough: virtual touchscreen node=%s",
                 vi >= 0 ? vnode : "(not found)");
    }
    if (!t2k_overlay_has_virtual_pointer(&rt->overlay))
        T2K_WARN("compositor has no wlr virtual pointer; touchpad/pointer injection into game disabled");
    /* keep worker coordinate bounds in sync (rotation=0; mainly diagnostics) */
    {
        struct te_msg cfgm = t2k_te_msg(TE_MSG_CONFIG);
        cfgm.rotation = 0;
        cfgm.max_x = rt->overlay.width;
        cfgm.max_y = rt->overlay.height;
        t2k_worker_send(&rt->worker, &cfgm);
    }
    /* initialize resize baseline for the input engine */
    t2k_input_tick(&rt->input, t2k_mono_ms());

    /* Touching the exact pointer position otherwise bypasses the overlay.
     * Keep legacy mode 1/2 sessions on wl_touch unless they opt into a
     * policy that must intercept those taps. */
    if (rt->native_layer_shell && isolate) {
#ifdef T2K_HAVE_LIBINPUT
        char iso_err[768] = "";
        if (!have_overlay_out) {
            int out_rc = iso_query_outputs(touch_outs, T2K_MAX_SWAY_OUTPUTS,
                                           NULL, &overlay_out,
                                           iso_err, sizeof(iso_err));
            if (out_rc > 0) {
                n_touch_outs = out_rc;
                have_overlay_out = true;
            }
        } else {
            iso_err[0] = '\0';
        }
        if (have_overlay_out) {
            const char *seat_env = getenv("XDG_SEAT");
            char open_err[768] = "";
            int brc = t2k_blocked_touch_open(&blocked, &rt->cfg,
                                             seat_env && *seat_env ? seat_env : "seat0",
                                             touch_outs, n_touch_outs,
                                             &overlay_out, mode3_native,
                                             session_paused ? session_pause_reason : NULL,
                                             open_err, sizeof(open_err));
            if (brc < 0) {
                if (mode3_native) {
                    T2K_ERR("mode3 touch isolation failed: %s", open_err);
                    fprintf(stderr,
                            "touch2key: mode3 touch isolation failed: %s\n",
                            open_err[0] ? open_err : "cannot exclusively isolate touchscreen");
                    printf("TOUCH_ISOLATION state=failed grabbed=0 present=0 detail=%s\n",
                           open_err[0] ? open_err : "cannot exclusively isolate touchscreen");
                    fflush(stdout);
                    snprintf(exit_reason, sizeof(exit_reason),
                             "touch isolation failed");
                    goto cleanup;
                }
                T2K_WARN("touch isolation unavailable: %s; touches under the pointer can reach the app",
                         open_err[0] ? open_err : "unknown error");
                blocked = NULL;
            }
        } else if (mode3_native) {
            const char *detail = iso_err[0] ? iso_err : "no active Sway output";
            T2K_ERR("mode3 touch isolation failed: %s", detail);
            fprintf(stderr, "touch2key: mode3 touch isolation failed: %s\n",
                    detail);
            printf("TOUCH_ISOLATION state=failed grabbed=0 present=0 detail=%s\n",
                   detail);
            fflush(stdout);
            snprintf(exit_reason, sizeof(exit_reason), "touch isolation failed");
            goto cleanup;
        } else if (iso_err[0]) {
            T2K_WARN("touch isolation outputs unavailable: %s", iso_err);
        }
        if (session_paused) {
            session_cancel_release_seal(rt);
            session_sealed = true;
        }
        if (mode3_native) {
            if (!blocked) {
                T2K_ERR("mode3 touch isolation failed to initialize");
                fprintf(stderr, "touch2key: mode3 touch isolation failed to initialize\n");
                printf("TOUCH_ISOLATION state=failed grabbed=0 present=0 detail=initialization failed\n");
                fflush(stdout);
                snprintf(exit_reason, sizeof(exit_reason), "touch isolation failed");
                goto cleanup;
            }
            iso_ui.state = t2k_blocked_touch_state(blocked);
            snprintf(iso_ui.detail, sizeof(iso_ui.detail), "%s",
                     t2k_blocked_touch_detail(blocked));
            if (iso_ui.state != T2K_TOUCH_ISO_ACTIVE) {
                /* Session is started but isolation is not active yet.  Seal
                 * the aperture and defer the game launch until the target
                 * touchscreen is present and exclusively grabbed. */
                t2k_overlay_set_pointer_hole_suppressed(&rt->overlay, true);
                iso_ui.sealed = true;
            }
            iso_status_print(blocked);
        }
#else
        if (mode3_native) {
            T2K_ERR("mode3 touch isolation failed: built without libinput support");
            fprintf(stderr,
                    "touch2key: mode3 touch isolation failed: built without libinput support\n");
            printf("TOUCH_ISOLATION state=failed grabbed=0 present=0 detail=libinput unavailable\n");
            fflush(stdout);
            snprintf(exit_reason, sizeof(exit_reason), "touch isolation failed");
            goto cleanup;
        }
        T2K_WARN("touch isolation unavailable: built without libinput support");
#endif
    } else if (mode3_native) {
        T2K_WARN("mode3 touch isolation requires native Sway layer-shell; using Wayland touch");
    }
    if (session_paused && !session_sealed) {
        session_cancel_release_seal(rt);
        session_sealed = true;
#ifdef T2K_HAVE_LIBINPUT
        if (blocked) iso_ui.sealed = true;
#endif
    }

    /* 5. launch the requested application after devices and overlay are ready.
     * In strict native mode 3 the launch is deferred until isolation is
     * verified active; a known target that cannot be grabbed never reaches
     * this point. */
    const char *touch_source = "wayland_touch";
#ifdef T2K_HAVE_LIBINPUT
    if (mode3_native) {
        enum t2k_touch_iso_state st = t2k_blocked_touch_state(blocked);
        if (st == T2K_TOUCH_ISO_ACTIVE) {
            touch_source = "libinput";
            if (opts.launch_cmd && *opts.launch_cmd) {
                spawn_launch(rt, opts.launch_cmd);
                iso_ui.launch_done = true;
            } else {
                iso_ui.launch_done = true;
            }
        } else {
            touch_source = "waiting";
            T2K_INFO("mode3 touch isolation waiting for target touchscreen; game launch deferred");
        }
    } else {
        if (blocked && t2k_blocked_touch_fd(blocked) >= 0)
            touch_source = "libinput";
        if (blocked) {
            iso_ui.state = t2k_blocked_touch_state(blocked);
            snprintf(iso_ui.detail, sizeof(iso_ui.detail), "%s",
                     t2k_blocked_touch_detail(blocked));
            if (iso_ui.state != T2K_TOUCH_ISO_ACTIVE) {
                session_cancel_release_seal(rt);
                iso_ui.sealed = true;
                session_sealed = true;
            }
            iso_status_print(blocked);
        }
        if (opts.launch_cmd && *opts.launch_cmd) spawn_launch(rt, opts.launch_cmd);
        iso_ui.launch_done = true;
    }
#else
    if (opts.launch_cmd && *opts.launch_cmd) spawn_launch(rt, opts.launch_cmd);
#endif
    printf("SESSION_READY backend_inside=1 overlay=%dx%d touch_mode=%s input=%s\n",
           rt->overlay.width, rt->overlay.height,
           t2k_touch_mode_name(rt->cfg.touch_mode), touch_source);
    fflush(stdout);
    T2K_INFO("session ready (inputs, overlay, touch_mode=%s, input=%s)",
             t2k_touch_mode_name(rt->cfg.touch_mode), touch_source);
    rc = 0;
    uint64_t last_seq = rt->state.seq;
    uint64_t last_focus_seq = t2k_overlay_focus_seq(&rt->overlay);
    rt->last_focus_seq_file = 0;
    rt->last_focus_state_file = -1;
    read_focus_state_file(rt->focus_path, &rt->last_focus_seq_file,
                          &rt->last_focus_state_file);
    uint64_t next_session_active_check_ms = 0;
    bool logind_inactive = false;
#ifdef T2K_HAVE_LIBINPUT
    uint64_t next_output_refresh_ms = t2k_mono_ms() + 750;
#endif

    /* 6. main loop: Wayland (touch/configure) + combo timers + game/worker */
    for (;;) {
        if (g_signal) {
            snprintf(exit_reason, sizeof(exit_reason), "signal %d", (int)g_signal);
            break;
        }
        if (!t2k_worker_alive(&rt->worker)) {
            T2K_ERR("touchpad worker exited unexpectedly");
            snprintf(exit_reason, sizeof(exit_reason), "worker exited");
            break;
        }
        if (rt->game_pid > 0) {
            int st = 0;
            pid_t r = waitpid(rt->game_pid, &st, WNOHANG);
            if (r == rt->game_pid) {
                T2K_INFO("launch exited pid=%d status=%d", (int)r, st);
                rt->game_pid = -1;
                snprintf(exit_reason, sizeof(exit_reason), "launch exited");
                break;
            }
        }
        uint64_t now = t2k_mono_ms();

        /* Sway stops rendering normal layers on lock even on empty workspaces. */
        if (rt->native_layer_shell && rt->overlay.heartbeat_enabled)
            t2k_overlay_poll_session_heartbeat(&rt->overlay, now);
        if (now >= next_session_active_check_ms) {
            next_session_active_check_ms = now + 200;
            bool was_inactive = logind_inactive;
            logind_inactive = !t2k_sway_session_active(watch);
            if (was_inactive && !logind_inactive)
                t2k_overlay_require_fresh_frame_probe(&rt->overlay, now);
        }
        bool render_locked = rt->native_layer_shell &&
            rt->overlay.heartbeat_enabled &&
            t2k_overlay_session_stalled(&rt->overlay);
        bool output_lost = rt->native_layer_shell &&
            t2k_overlay_output_lost(&rt->overlay);
        bool gate_timeout = rt->native_layer_shell &&
            t2k_overlay_touch_gate_needs_pause(&rt->overlay, now);
        bool want_pause = render_locked || logind_inactive || output_lost ||
                          gate_timeout;
        if (want_pause) {
            if (!session_paused ||
#ifdef T2K_HAVE_LIBINPUT
                (blocked && t2k_blocked_touch_state(blocked) !=
                            T2K_TOUCH_ISO_SUSPENDED)
#else
                false
#endif
            ) {
                const char *reason = render_locked
                    ? "session locked (compositor render heartbeat stalled)"
                    : (logind_inactive ? "session inactive"
                       : (output_lost ? "overlay output lost" :
                          "touch input validation timed out (session locked or compositor not rendering)"));
                session_begin_pause(rt, blocked, &iso_ui, opts.launch_cmd,
                                    mode3_native, &session_paused,
                                    &session_sealed, session_pause_reason,
                                    sizeof(session_pause_reason), reason);
                if (gate_timeout && !render_locked)
                    t2k_overlay_require_fresh_frame_probe(&rt->overlay, now);
            }
        } else if (session_paused) {
            /* Resume only after every pause reason clears, the target output
             * layout is re-validated, and the isolation manager is active
             * again.  If a device is still missing, stay paused but leave the
             * manager unsuspended so its rescan can recover it. */
            bool ready = true;
#ifdef T2K_HAVE_LIBINPUT
            if (rt->native_layer_shell && have_overlay_out) {
                struct t2k_touch_output fresh[T2K_MAX_SWAY_OUTPUTS];
                struct t2k_touch_output fresh_ov;
                char oerr[256] = "";
                int on = iso_query_outputs(fresh, T2K_MAX_SWAY_OUTPUTS,
                                           overlay_out.name, &fresh_ov,
                                           oerr, sizeof(oerr));
                if (on <= 0 || !fresh_ov.active) {
                    ready = false;
                } else {
                    bool changed = false;
                    if (blocked)
                        changed = t2k_blocked_touch_set_outputs(blocked, fresh,
                                                                on, &fresh_ov);
                    overlay_out = fresh_ov;
                    n_touch_outs = on;
                    memcpy(touch_outs, fresh, sizeof(touch_outs));
                    iso_apply_output_layout(rt, fresh, on, &fresh_ov);
                    if (changed)
                        T2K_INFO("touch isolation: outputs revalidated before resume (overlay %s rect=%d,%d %dx%d scale=%.2f transform=%d)",
                                 overlay_out.name, overlay_out.x, overlay_out.y,
                                 overlay_out.width, overlay_out.height,
                                 overlay_out.scale, overlay_out.transform);
                }
            }
            if (ready && blocked) {
                t2k_blocked_touch_set_suspended(blocked, false, NULL);
                t2k_blocked_touch_tick(blocked, now);
                if (t2k_blocked_touch_state(blocked) != T2K_TOUCH_ISO_ACTIVE)
                    ready = false;
            }
#endif
            if (ready) {
                session_paused = false;
                session_pause_reason[0] = '\0';
                t2k_overlay_set_input_suppressed(&rt->overlay, false);
                T2K_INFO("session lock/inactivity cleared: resuming and re-verifying input isolation");
#ifdef T2K_HAVE_LIBINPUT
                if (blocked)
                    iso_sync_blocked(rt, blocked, &iso_ui, opts.launch_cmd,
                                     mode3_native, false);
                else
#endif
                if (session_sealed) {
                    t2k_overlay_set_pointer_hole_suppressed(&rt->overlay, false);
                    session_sealed = false;
                }
            }
        }

#ifdef T2K_HAVE_LIBINPUT
        /* Output layout/transform refresh for every isolation mode, not just
         * mode 3.  A vanished overlay output keeps its name with active=false
         * so the manager degrades/seals instead of using stale mappings or
         * silently switching to another output. */
        if (rt->native_layer_shell && have_overlay_out &&
            now >= next_output_refresh_ms) {
            bool was_output_lost = t2k_overlay_output_lost(&rt->overlay);
            next_output_refresh_ms = now + (was_output_lost ? 100 : 750);
            struct t2k_touch_output fresh[T2K_MAX_SWAY_OUTPUTS];
            struct t2k_touch_output fresh_ov;
            char oerr[256] = "";
            int on = iso_query_outputs(fresh, T2K_MAX_SWAY_OUTPUTS,
                                       overlay_out.name, &fresh_ov,
                                       oerr, sizeof(oerr));
            if (on > 0) {
                bool was_active = overlay_out.active;
                bool changed = false;
                if (blocked)
                    changed = t2k_blocked_touch_set_outputs(blocked, fresh,
                                                            on, &fresh_ov);
                overlay_out = fresh_ov;
                n_touch_outs = on;
                memcpy(touch_outs, fresh, sizeof(touch_outs));
                if (fresh_ov.active) {
                    iso_apply_output_layout(rt, fresh, on, &fresh_ov);
                    if (was_output_lost) {
                        int rrc = t2k_overlay_recover_output(&rt->overlay);
                        if (rrc == 1)
                            T2K_INFO("touch isolation: target output %s active; rebuilding overlay layers",
                                     overlay_out.name);
                    }
                }
                if (changed || (was_active && !fresh_ov.active)) {
                    if (!fresh_ov.active)
                        T2K_WARN("touch isolation: overlay output unavailable (%s); input sealed pending valid output",
                                 oerr[0] ? oerr : "target output inactive");
                    else
                        T2K_INFO("touch isolation: output layout/transform refreshed (overlay %s rect=%d,%d %dx%d scale=%.2f transform=%d)",
                                 overlay_out.name, overlay_out.x, overlay_out.y,
                                 overlay_out.width, overlay_out.height,
                                 overlay_out.scale, overlay_out.transform);
                }
                if (blocked) {
                    /* Observe active->degraded and seal before the next tick
                     * rebuilds with the new output geometry. */
                    iso_sync_blocked(rt, blocked, &iso_ui, opts.launch_cmd,
                                     mode3_native, session_paused);
                }
            } else if (was_output_lost) {
                /* Target output still absent; retry soon. */
                next_output_refresh_ms = now + 100;
            }
        }
        if (blocked) {
            t2k_blocked_touch_tick(blocked, now);
            iso_sync_blocked(rt, blocked, &iso_ui, opts.launch_cmd,
                             mode3_native, session_paused);
        }
#endif
        if (rt->editor_request && !session_paused && !rt->editor_pid)
            edit_begin(rt, opts.config_path);
        if (rt->editor_pid && edit_finish(rt)) editor_saved = true;
        if (rt->editor_pid && rt->windows_file[0] &&
            now >= rt->windows_next_update_ms) {
            rt->windows_next_update_ms = now + 120;
            char winbuf[8192];
            build_windows_text(&rt->overlay, winbuf, sizeof(winbuf));
            write_windows_file(rt, winbuf);
        }
        if (rt->editor_pid > 0 && !session_paused && !rt->editor_request &&
            !t2k_overlay_editor_focused(&rt->overlay) && now >= rt->editor_refocus_ms) {
            rt->editor_refocus_ms = now + 250;
            if (t2k_overlay_reactivate_editor(&rt->overlay))
                T2K_INFO("editor: reactivated after focus change");
        }
        if (!rt->editor_pid && !session_paused) {
            const char *cmd = rt->menu_command;
            if (!strncmp(cmd, "window ", 7)) {
                unsigned long long wid = strtoull(cmd + 7, NULL, 10);
                if (!t2k_overlay_activate_toplevel_id(&rt->overlay, wid))
                    T2K_WARN("window switch failed id=%llu", wid);
                else
                    T2K_INFO("window switch id=%llu", wid);
            }
            if (!strcmp(cmd, rt->launches_game ? "exit-game" : "exit-tool")) {
                snprintf(exit_reason, sizeof(exit_reason), "confirmed %s", rt->launches_game ? "exit-game" : "exit-tool");
                break;
            }
            if (!strncmp(cmd, "keys ", 5) && strlen(cmd + 5) < sizeof(rt->pending_keys)) {
                memcpy(rt->pending_keys, cmd + 5, strlen(cmd + 5) + 1);
                rt->keys_deadline = now + 1200;
            }
            bool replacing = !strncmp(cmd, "replace /", 9);
            const char *picked = replacing ? cmd + 8 : !strncmp(cmd, "layout /", 8) ? cmd + 7 : NULL;
            bool pick = picked && strlen(picked) < sizeof(active_path);
            enum t2k_touch_mode mode;
            bool change_mode = !strncmp(cmd, "mode ", 5) && !t2k_parse_touch_mode(cmd + 5, &mode);
            const char *dest = opts.config_path;
            struct layout_watch candidate_watch = {0};
            struct t2k_config *next = NULL;
            bool explicit_change = pick || change_mode || editor_saved;
            if (change_mode) {
                /* Keep live positions. Persist the mode after input setup succeeds. */
                dest = t2k_edit_target(opts.config_path);
                next = malloc(sizeof(*next));
                if (next) {
                    *next = rt->cfg;
                    next->touch_mode = mode;
                }
            } else if (pick || editor_saved) {
                dest = pick ? picked : t2k_edit_target(opts.config_path);
                if (dest && strlen(dest) < sizeof(active_path) &&
                    layout_changed(&candidate_watch, dest, now, true))
                    next = load_live_layout(rt, dest);
            } else {
                bool force = g_reload != 0;
                if (force) g_reload = 0;
                if (save_path && save_path != dest && (force || now >= layout_watch.next_check) &&
                    access(save_path, R_OK) == 0) dest = save_path;
                if (layout_changed(&layout_watch, dest, now, force))
                    next = load_live_layout(rt, dest);
            }
            /* A failed same-file save must not be retried by the watcher
             * immediately after the user dismisses the error. */
            if (editor_saved && dest && candidate_watch.seen.st_ino &&
                (!strcmp(dest, opts.config_path) || (save_path && !strcmp(dest, save_path))))
                layout_watch = candidate_watch;
            if (explicit_change && !next) {
                snprintf(rt->menu_error, sizeof(rt->menu_error),
                         "未应用更改。请检查布局文件和物理触摸屏映射，当前配置已保留。");
                rt->editor_request = 3;
            }
            if (next) {
                bool strict = rt->native_layer_shell && next->touch_mode == T2K_TOUCHSCREEN_BLOCKED;
                bool need = rt->native_layer_shell && layout_needs_isolation(next);
                bool ready = true;
                bool devices_changed = next->n_controllers != rt->cfg.n_controllers ||
                    memcmp(next->controllers, rt->cfg.controllers, sizeof(next->controllers)) != 0;
                char detail[512] = "";
#ifdef T2K_HAVE_LIBINPUT
                struct t2k_blocked_touch *candidate = NULL;
                if (need && !blocked) {
                    const char *seat = getenv("XDG_SEAT");
                    ready = have_overlay_out &&
                        t2k_blocked_touch_open(&candidate, next, seat && *seat ? seat : "seat0",
                            touch_outs, n_touch_outs, &overlay_out, strict,
                            NULL, detail, sizeof(detail)) == 0;
                }
                if (explicit_change && ready && need &&
                    t2k_blocked_touch_state(candidate ? candidate : blocked) != T2K_TOUCH_ISO_ACTIVE) {
                    ready = false;
                    snprintf(detail, sizeof(detail), "尚未取得目标触摸屏的独占输入。");
                }
#else
                ready = !need;
#endif
                if (ready && change_mode) {
                    if (!dest || strlen(dest) >= sizeof(active_path) || layout_watch.pending) {
                        snprintf(detail, sizeof(detail), "布局目录不可写或正在重新加载，请稍后重试。");
                        ready = false;
                    } else if (t2k_save_touch_mode(opts.config_path, dest, &applied_file,
                                                   mode, detail, sizeof(detail)) != 0) {
                        ready = false;
                    } else {
                        layout_changed(&candidate_watch, dest, now, true);
                    }
                }
                /* Acquire touch isolation first. Do not retire old outputs
                 * until every new device is ready. The keyboard and mouse
                 * are shared by all layouts and keep their existing fds. */
                if (ready && devices_changed) {
                    release_layout_inputs(rt);
                    ready = t2k_outputs_reconfigure(&rt->outputs, next, detail, sizeof(detail)) == 0;
                    if (ready && opts.sway_seat_isolated) {
                        for (int i = 0; i < rt->outputs.n_pads; ++i) {
                            if (rt->outputs.pads[i].backend != T2K_PAD_BACKEND_UINPUT) continue;
                            const char *names[] = { "Microsoft X-Box 360 pad" };
                            t2k_sway_pin_devices_to_seat(opts.sway_fallback_seat[0] ?
                                opts.sway_fallback_seat : "seat0", names, 1, 800);
                            break;
                        }
                    }
                }
#ifdef T2K_HAVE_LIBINPUT
                if (!ready && candidate) {
                    t2k_blocked_touch_close(candidate);
                } else if (ready && candidate) {
                    blocked = candidate;
                    iso_ui.state = t2k_blocked_touch_state(blocked);
                    iso_ui.launch_done = rt->game_pid > 0 || !opts.launch_cmd || !*opts.launch_cmd;
                    if (iso_ui.state != T2K_TOUCH_ISO_ACTIVE) {
                        session_cancel_release_seal(rt);
                        iso_ui.sealed = true;
                    }
                    iso_status_print(blocked);
                } else if (ready && !need && blocked) {
                    t2k_blocked_touch_close(blocked);
                    blocked = NULL;
                    iso_ui.sealed = false;
                    t2k_overlay_set_pointer_hole_suppressed(&rt->overlay, false);
                    if (!iso_ui.launch_done && opts.launch_cmd && *opts.launch_cmd) {
                        spawn_launch(rt, opts.launch_cmd);
                        iso_ui.launch_done = true;
                    }
                }
#endif
                if (ready) {
                    mode3_native = strict;
                    if (pick || editor_saved || change_mode) {
                        /* Only offer to trash the old document after successful
                         * device setup. The GTK confirmation owns the file operation. */
                        if (pick && replacing && realpath(opts.config_path, rt->confirm_delete))
                            rt->editor_request = 3;
                        else
                            rt->confirm_delete[0] = 0;
                        /* Commit the new watch only once all devices are ready. */
                        if (dest != active_path)
                            memcpy(active_path, dest, strlen(dest) + 1);
                        save_path = pick ? watch_template_copy(active_path, watched_copy) : NULL;
                        layout_watch = candidate_watch;
                    } else if (dest != active_path) {
                        memcpy(active_path, dest, strlen(dest) + 1);
                        save_path = NULL;
                    }
                    applied_file = layout_watch.seen;
                    edit_apply(rt, next, change_mode);
                } else {
                    if (explicit_change) {
                        snprintf(rt->menu_error, sizeof(rt->menu_error), "切换失败，保留原配置。%.400s",
                                 *detail ? detail : "无法独占触摸屏");
                        rt->editor_request = 3;
                    }
                    T2K_ERR("live reload rejected, previous layout retained: %s",
                            *detail ? detail : "touch isolation unavailable");
                }
                free(next);
            }
            rt->menu_command[0] = 0;
            editor_saved = false;
        }
        bool injection_paused = session_paused || rt->editor_pid || rt->editor_request;
        /* Closing GTK and the compositor restoring focus are asynchronous.
         * Match the original window handle, even when two games share a title. */
        if (rt->keys_deadline) {
            if (injection_paused || now >= rt->keys_deadline || !rt->overlay.menu_target ||
                rt->last_focus_state_file == 0) {
                rt->keys_deadline = 0;
                T2K_WARN("menu key send cancelled: original window unavailable");
            } else if (t2k_overlay_menu_target_focused(&rt->overlay) &&
                       last_focus_seq == t2k_overlay_focus_seq(&rt->overlay)) {
                rt->keys_deadline = 0;
                if (!t2k_input_send_keys(&rt->input, rt->pending_keys, now))
                    T2K_WARN("menu key send rejected");
            }
        }
        if (!injection_paused) flush_pending_buttons(rt);
        if (!injection_paused) gesture_tick(rt, now);
        if (!injection_paused && direct_touch_enabled(rt))
            direct_touch_check_long(rt, now);
        if (!injection_paused && rt->use_compositor_cursor && rt->vcur_init &&
            rt->game_pid > 0 && now < rt->cursor_nudge_until_ms &&
            now >= rt->next_cursor_nudge_ms) {
            restore_compositor_cursor(rt);
            rt->next_cursor_nudge_ms = now + 500;
        }
        t2k_overlay_poll_focus_restore(&rt->overlay, now);
        uint64_t next = injection_paused ? 0 : t2k_input_tick(&rt->input, now);
        int timeout = rt->overlay.gate_raw_seen && rt->overlay.active_touch_count ? 20 : 100;
        /* The software cursor mirrors XWayland's pointer through XFixes.
         * Keep the idle poll short enough for external mouse motion to feel
         * continuous even when there are no touch or worker events. */
        if (!rt->use_compositor_cursor)
            timeout = 8;
        if (rt->npbtn > 0) {
            uint64_t dl = rt->pbtn[0].deadline_ms;
            int rem = dl > now ? (int)(dl - now) : 1;
            if (rem < timeout) timeout = rem;
        }
        if (direct_touch_enabled(rt) && rt->direct_active &&
            !rt->direct_long_fired && !rt->direct_moved) {
            int rem = rt->direct_deadline_ms > now
                ? (int)(rt->direct_deadline_ms - now) : 1;
            if (rem < timeout) timeout = rem;
        }
        if (rt->gesture.deadline && (!next || rt->gesture.deadline < next))
            next = rt->gesture.deadline;
        if (next > 0) {
            uint64_t d = next > now ? next - now : 1;
            if (d < (uint64_t)timeout) timeout = (int)d;
            if (timeout < 1) timeout = 1;
        }
        if (rt->redraw_deadline_ms) {
            uint64_t rem = rt->redraw_deadline_ms > now ? rt->redraw_deadline_ms - now : 0;
            if (!rt->overlay.gate_count && rem > 4) rem = 4;
            if (rem < (uint64_t)timeout) timeout = (int)rem;
        }
        if (rt->native_layer_shell) {
            uint64_t rem = t2k_overlay_touch_gate_remaining_ms(&rt->overlay, now);
            if (rem < (uint64_t)timeout)
                timeout = rem > 0 ? (int)(rem + 1) : 1;
        }
        wlfd = t2k_overlay_prepare_poll(&rt->overlay);
        if (wlfd < 0) {
            snprintf(exit_reason, sizeof(exit_reason), "compositor disconnected");
            break;
        }
        int monitor_fd = -1;
#ifdef T2K_HAVE_LIBINPUT
        blocked_fd = blocked ? t2k_blocked_touch_fd(blocked) : -1;
        monitor_fd = blocked ? t2k_blocked_touch_monitor_fd(blocked) : -1;
#else
        blocked_fd = -1;
#endif
        struct pollfd pfds[7];
        pfds[0].fd = wlfd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = rt->mouse_fd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        pfds[2].fd = rt->nested_touch_fd;
        pfds[2].events = POLLIN;
        pfds[2].revents = 0;
        pfds[3] = (struct pollfd){ .fd = blocked_fd, .events = POLLIN };
        pfds[4] = (struct pollfd){ .fd = monitor_fd, .events = POLLIN };
        pfds[5] = (struct pollfd){ .fd = t2k_session_monitor_fd(watch), .events = POLLIN };
        pfds[6] = (struct pollfd){ .fd = t2k_session_vt_fd(watch), .events = POLLPRI };
        int pr = poll(pfds, 7, timeout);
        if (pr < 0 && errno != EINTR) {
            snprintf(exit_reason, sizeof(exit_reason), "poll error");
            break;
        }
        /* Process VT loss before any input or validation callback from this
         * poll batch. A round trip through another VT can coalesce into a
         * single notification, so discard pending touches even on return. */
        if (pr > 0 && (pfds[5].revents || pfds[6].revents)) {
            bool was_inactive = logind_inactive;
            logind_inactive = !t2k_sway_session_active(watch);
            if (was_inactive && !logind_inactive)
                t2k_overlay_require_fresh_frame_probe(&rt->overlay, t2k_mono_ms());
            if (logind_inactive || pfds[6].revents) {
                session_begin_pause(rt, blocked, &iso_ui, opts.launch_cmd,
                                    mode3_native, &session_paused, &session_sealed,
                                    session_pause_reason, sizeof(session_pause_reason),
                                    "session inactive or VT changed");
                t2k_overlay_require_fresh_frame_probe(&rt->overlay, t2k_mono_ms());
            }
        }
        bool wl_readable = (pr > 0) && ((pfds[0].revents & POLLIN) != 0);
        if (t2k_overlay_poll_result(&rt->overlay, wl_readable) < 0) {
            snprintf(exit_reason, sizeof(exit_reason), "compositor disconnected");
            break;
        }
        if (rt->native_layer_shell && t2k_overlay_output_lost(&rt->overlay)) {
            /* Layer closed/removed for our output, not a display failure.
             * Pause and release grabs before dispatching any input events in
             * this same loop iteration. */
            if (!session_paused) {
                session_begin_pause(rt, blocked, &iso_ui, opts.launch_cmd,
                                    mode3_native, &session_paused,
                                    &session_sealed, session_pause_reason,
                                    sizeof(session_pause_reason),
                                    "overlay output lost");
            }
#ifdef T2K_HAVE_LIBINPUT
            if (blocked) {
                if (t2k_blocked_touch_state(blocked) != T2K_TOUCH_ISO_SUSPENDED) {
                    t2k_blocked_touch_set_suspended(blocked, true,
                                                    "overlay output lost");
                    iso_ui.sealed = true;
                }
                iso_sync_blocked(rt, blocked, &iso_ui, opts.launch_cmd,
                                 mode3_native, true);
            }
            next_output_refresh_ms = 0;
#endif
        }
        if (rt->native_layer_shell && !session_paused &&
            t2k_overlay_touch_gate_needs_pause(&rt->overlay, t2k_mono_ms())) {
            session_begin_pause(rt, blocked, &iso_ui, opts.launch_cmd,
                                mode3_native, &session_paused,
                                &session_sealed, session_pause_reason,
                                sizeof(session_pause_reason),
                                "touch input validation timed out (session locked or compositor not rendering)");
            t2k_overlay_require_fresh_frame_probe(&rt->overlay, t2k_mono_ms());
        }
        bool gate_released = t2k_overlay_touch_gate_pump(&rt->overlay);
#ifdef T2K_HAVE_LIBINPUT
        if (!session_paused && pr > 0 && blocked && pfds[3].revents) {
            if (pfds[3].revents & (POLLERR | POLLHUP | POLLNVAL))
                t2k_blocked_touch_invalidate(blocked,
                                             "libinput fd poll error");
            if (pfds[3].revents &
                (POLLIN | POLLERR | POLLHUP | POLLNVAL))
                (void)t2k_blocked_touch_dispatch(blocked, &rt->overlay);
            if (mode3_native) {
                iso_sync_blocked(rt, blocked, &iso_ui, opts.launch_cmd, true,
                                 session_paused);
            } else {
                iso_sync_blocked(rt, blocked, &iso_ui, opts.launch_cmd, false,
                                 session_paused);
            }
        }
        if (pr > 0 && blocked && pfds[4].revents) {
            t2k_blocked_touch_monitor_notify(blocked);
            t2k_blocked_touch_tick(blocked, now);
            if (mode3_native) {
                iso_sync_blocked(rt, blocked, &iso_ui, opts.launch_cmd, true,
                                 session_paused);
            } else {
                iso_sync_blocked(rt, blocked, &iso_ui, opts.launch_cmd, false,
                                 session_paused);
            }
        }
#endif
        if (!session_paused)
            t2k_overlay_touch_gate_kick(&rt->overlay);
        bool iso_pause_injection = session_paused;
        if (pr > 0 && rt->nested_touch_fd >= 0 &&
            (pfds[2].revents & POLLIN)) {
            if (iso_pause_injection) {
                char discard[512];
                while (read(rt->nested_touch_fd, discard, sizeof(discard)) > 0) {}
            } else if (nested_touch_drain(rt)) {
                t2k_overlay_poll_soft_cursor_now(&rt->overlay);
            }
        }
        if (!iso_pause_injection) {
        {
            uint64_t fseq = t2k_overlay_focus_seq(&rt->overlay);
            if (fseq != last_focus_seq) {
                last_focus_seq = fseq;
                rt->drag.ctl = NULL;
                rt->editor_pressed = false;
                gesture_cancel(rt);
                rt->npbtn = 0;
                if (direct_touch_enabled(rt) && rt->direct_active)
                    direct_touch_finish(rt);
                t2k_overlay_release_buttons(&rt->overlay);
                t2k_input_release_controls(&rt->input);
                T2K_INFO("toplevel focus changed: released active controls");
                /* Native Sway touchpad mode: the first mapped application
                 * window may appear under an already stationary virtual
                 * pointer.  Re-assert the current logical pointer once after
                 * the window becomes active so Sway runs hit-testing and
                 * delivers pointer enter/focus without waiting for physical
                 * motion.  Do not repeat this after the session is live. */
                if (!rt->native_initial_pointer_nudged &&
                    rt->native_layer_shell &&
                    rt->cfg.touch_mode == T2K_TOUCHPAD &&
                    rt->game_pid > 0) {
                    rt->native_initial_pointer_nudged = true;
                    double px = 0.0, py = 0.0;
                    if (t2k_overlay_get_pointer_pos(&rt->overlay, &px, &py)) {
                        t2k_overlay_set_pointer_hole(&rt->overlay, true, px, py);
                        t2k_overlay_vpointer_motion_absolute(&rt->overlay, px, py);
                    }
                }
            }
        }
        {
            uint64_t fseq = 0;
            int fstate = -1;
            if (read_focus_state_file(rt->focus_path, &fseq, &fstate) &&
                fseq != rt->last_focus_seq_file) {
                bool lost = (fstate == 0) ||
                            (rt->last_focus_state_file == 1 && fseq > rt->last_focus_seq_file + 1);
                uint64_t prev_seq = rt->last_focus_seq_file;
                rt->last_focus_seq_file = fseq;
                rt->last_focus_state_file = fstate;
                if (lost) {
                    rt->keys_deadline = 0;
                    gesture_cancel(rt);
                    rt->npbtn = 0;
                    if (direct_touch_enabled(rt) && rt->direct_active)
                        direct_touch_finish(rt);
                    t2k_overlay_release_buttons(&rt->overlay);
                    t2k_overlay_reset_touch_state(&rt->overlay);
                    t2k_input_release_controls(&rt->input);
                    T2K_INFO("outer focus lost: released active controls (seq %llu->%llu)",
                             (unsigned long long)prev_seq, (unsigned long long)fseq);
                }
            }
        }
        {
            double px = 0, py = 0;
            if (t2k_overlay_take_touch_probe_pos(&rt->overlay, &px, &py)) {
                rt->vcur_x = px;
                rt->vcur_y = py;
                rt->vcur_init = true;
                t2k_overlay_set_pointer_hole(&rt->overlay, true, px, py);
                t2k_overlay_vpointer_motion_absolute(&rt->overlay, px, py);
                if (rt->cfg.touch_mode == T2K_TOUCHPAD ||
                    !t2k_overlay_touch_active(&rt->overlay))
                    t2k_overlay_note_cursor_motion(&rt->overlay);
                if (rt->native_layer_shell &&
                    rt->cfg.touch_mode == T2K_TOUCHPAD) {
                    /* The cursor momentarily stepped outside the tiny
                     * pass-through hole, so Sway moved pointer focus to the
                     * overlay. Re-entering the application after moving the
                     * hole delivers only a pointer enter at the corrected
                     * position. A sub-pixel in-hole nudge and return makes
                     * Sway emit real wl_pointer.motion events at that position
                     * (and keeps net cursor movement zero). */
                    t2k_overlay_vpointer_motion_relative(&rt->overlay, 0.25, 0.0);
                    t2k_overlay_vpointer_motion_relative(&rt->overlay, -0.25, 0.0);
                }
            }
        }
        t2k_overlay_poll_soft_cursor(&rt->overlay);
        bool camera = t2k_overlay_app_camera(&rt->overlay);
        if (!rt->editor_pid && !rt->editor_request && camera != rt->state.camera) {
            gesture_cancel(rt);
            t2k_input_set_camera(&rt->input, camera);
            if (rt->drag.ctl && rt->drag.ctl != &rt->state.menu &&
                (!t2k_control_visible(rt->drag.ctl, camera) ||
                    !t2k_layer_visible(&rt->cfg.orientations[rt->drag.orientation],
                        rt->drag.ctl->layer_index, rt->state.current_layer[rt->drag.orientation], camera)))
                rt->drag.ctl = NULL;
        }
        if (rt->nested_shm_path[0]) {
            double cx = 0.0, cy = 0.0;
            if (t2k_overlay_get_cursor_pos(&rt->overlay, &cx, &cy)) {
                rt->vcur_x = cx;
                rt->vcur_y = cy;
                rt->vcur_init = true;
            }
        }
        flush_forward_pending(rt);
        }
        if (!t2k_outputs_poll(&rt->outputs)) {
            snprintf(exit_reason, sizeof(exit_reason), "usbip helper exited");
            break;
        }
        if (pr > 0 && (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL))) {
            snprintf(exit_reason, sizeof(exit_reason), "compositor disconnected");
            break;
        }
        if (!iso_pause_injection) flush_pending_buttons(rt);
        if (pr > 0 && rt->mouse_fd >= 0 && (pfds[1].revents & POLLIN)) {
            bool editor_touchpad = rt->editor_pid &&
                                   rt->cfg.touch_mode == T2K_TOUCHPAD;
            if (iso_pause_injection || (rt->editor_pid && !editor_touchpad)) {
                struct input_event discard[64];
                while (read(rt->mouse_fd, discard, sizeof(discard)) > 0) {}
            } else {
            struct input_event mevs[64];
            bool vcur_dirty = false;
            double rel_dx = 0.0, rel_dy = 0.0;
            {
                double curx = 0, cury = 0;
                if (t2k_overlay_get_pointer_pos(&rt->overlay, &curx, &cury)) {
                    rt->vcur_x = curx;
                    rt->vcur_y = cury;
                    rt->vcur_init = true;
                }
            }
            for (;;) {
                ssize_t mn = read(rt->mouse_fd, mevs, sizeof(mevs));
                if (mn < 0 && errno == EINTR) continue;
                if (mn <= 0) break;
                size_t cnt = (size_t)mn / sizeof(struct input_event);
                for (size_t mi = 0; mi < cnt; mi++) {
                    struct input_event *me = &mevs[mi];
                    if (me->type == EV_REL && (me->code == REL_X || me->code == REL_Y)) {
                        if (!rt->vcur_init) {
                            rt->vcur_x = rt->overlay.width / 2.0;
                            rt->vcur_y = rt->overlay.height / 2.0;
                            rt->vcur_init = true;
                        }
                        bool camera_locked =
                            t2k_overlay_camera_locked(&rt->overlay);
                        if (me->code == REL_X) {
                            if (!rt->native_layer_shell && !camera_locked)
                                rt->vcur_x += me->value;
                            rel_dx += me->value;
                        } else {
                            if (!rt->native_layer_shell && !camera_locked)
                                rt->vcur_y += me->value;
                            rel_dy += me->value;
                        }
                        if (rt->vcur_x < 0) rt->vcur_x = 0;
                        if (rt->vcur_y < 0) rt->vcur_y = 0;
                        if (rt->vcur_x > rt->overlay.width - 1) rt->vcur_x = rt->overlay.width - 1;
                        if (rt->vcur_y > rt->overlay.height - 1) rt->vcur_y = rt->overlay.height - 1;
                        vcur_dirty = true;
                    } else if (me->type == EV_SYN && me->code == SYN_REPORT) {
                        flush_touch_relative(rt, &rel_dx, &rel_dy, &vcur_dirty);
                    } else if (me->type == EV_REL &&
                               (me->code == REL_WHEEL || me->code == REL_HWHEEL)) {
                        if (!rt->vcur_init) {
                            rt->vcur_x = rt->overlay.width / 2.0;
                            rt->vcur_y = rt->overlay.height / 2.0;
                            rt->vcur_init = true;
                        }
                        flush_touch_relative(rt, &rel_dx, &rel_dy, &vcur_dirty);
                        if (!rt->native_layer_shell &&
                            !t2k_overlay_camera_locked(&rt->overlay)) {
                            t2k_overlay_set_pointer_hole(&rt->overlay, true, rt->vcur_x, rt->vcur_y);
                            t2k_overlay_vpointer_motion_absolute(&rt->overlay, rt->vcur_x, rt->vcur_y);
                        }
                        if (me->code == REL_WHEEL)
                            t2k_overlay_vpointer_wheel(&rt->overlay, 0, -me->value);
                        else
                            t2k_overlay_vpointer_wheel(&rt->overlay, 1, me->value);
                    } else if (me->type == EV_KEY &&
                               (me->code == BTN_LEFT || me->code == BTN_RIGHT || me->code == BTN_MIDDLE)) {
                        if (!rt->vcur_init) {
                            rt->vcur_x = rt->overlay.width / 2.0;
                            rt->vcur_y = rt->overlay.height / 2.0;
                            rt->vcur_init = true;
                        }
                        flush_touch_relative(rt, &rel_dx, &rel_dy, &vcur_dirty);
                        /* Touch input hides labwc's cursor and clears pointer
                         * focus; re-warp into the hole before every button
                         * event so the game regains pointer focus.  Native
                         * layer-shell keeps the hole on the real cursor (or
                         * locked position), so never synthesize an absolute
                         * delta there. */
                        if (!rt->native_layer_shell &&
                            !t2k_overlay_camera_locked(&rt->overlay)) {
                            t2k_overlay_set_pointer_hole(&rt->overlay, true, rt->vcur_x, rt->vcur_y);
                            t2k_overlay_vpointer_motion_absolute(&rt->overlay, rt->vcur_x, rt->vcur_y);
                        }
                        T2K_INFO("worker mouse button code=0x%x value=%d", me->code, me->value);
                        if (rt->npbtn < 8) {
                            rt->pbtn[rt->npbtn].button = (uint32_t)me->code;
                            rt->pbtn[rt->npbtn].pressed = me->value != 0;
                            rt->pbtn[rt->npbtn].deadline_ms = t2k_mono_ms() + 250;
                            rt->npbtn++;
                        }
                    }
                }
                if ((size_t)mn < sizeof(mevs)) break;
            }
            flush_touch_relative(rt, &rel_dx, &rel_dy, &vcur_dirty);
            }
        }
        /* Deliver buttons produced by the worker in this iteration before a
         * potentially expensive overlay redraw; right-click deferral still
         * waits while a touch contact is physically active. */
        if (!iso_pause_injection) flush_pending_buttons(rt);
        if (!iso_pause_injection &&
            (rt->state.seq != last_seq ||
             t2k_overlay_has_pending(&rt->overlay))) {
            /* Give worker events one poll and let an arriving touch-up get
             * validated before a costly full-screen redraw. Bound the delay
             * across batches so continuous motion cannot starve rendering. */
            uint64_t draw_now = t2k_mono_ms();
            if ((gate_released || rt->overlay.gate_count) && !rt->redraw_deadline_ms)
                rt->redraw_deadline_ms = draw_now + 20;
            else if (!rt->overlay.gate_count || draw_now >= rt->redraw_deadline_ms) {
                t2k_overlay_redraw(&rt->overlay);
                rt->redraw_deadline_ms = 0;
                if (rt->state.seq != last_seq)
                    last_seq = rt->state.seq;
            }
        } else {
            rt->redraw_deadline_ms = 0;
        }
    }

cleanup:
    if (g_signal && exit_reason[0] && strcmp(exit_reason, "normal") == 0)
        snprintf(exit_reason, sizeof(exit_reason), "signal %d", (int)g_signal);
    T2K_INFO("cleaning up: reason=%s", exit_reason);
    if (started_overlay) gesture_cancel(rt);
    if (started_overlay && direct_touch_enabled(rt)) {
        if (rt->direct_scroll_active)
            direct_scroll_finish(rt);
        else if (rt->direct_active)
            direct_touch_finish(rt);
    }
#ifdef T2K_HAVE_LIBINPUT
    t2k_blocked_touch_close(blocked);
#endif
    if (started_overlay) t2k_input_release_all(&rt->input);
    if (rt->menu_fd >= 0) close(rt->menu_fd);
    if (rt->editor_pid > 0) {
        kill(rt->editor_pid, SIGTERM);
        if (!t2k_wait_pid(rt->editor_pid, NULL, 1200)) {
            kill(rt->editor_pid, SIGKILL);
            waitpid(rt->editor_pid, NULL, 0);
        }
    }
    stop_game(rt);
    if (rt->mouse_fd >= 0) {
        int zero = 0;
        ioctl(rt->mouse_fd, EVIOCGRAB, zero);
        close(rt->mouse_fd);
        rt->mouse_fd = -1;
    }
    if (rt->nested_touch_fd >= 0) {
        close(rt->nested_touch_fd);
        rt->nested_touch_fd = -1;
    }
    if (rt->nested_touch_path[0]) unlink(rt->nested_touch_path);
    t2k_session_watch_close(watch);
    if (started_overlay) t2k_overlay_destroy(&rt->overlay);
    if (rt->nested_shm_path[0]) unlink(rt->nested_shm_path);
    if (rt->vtouch_opened) {
        t2k_vtouch_close(&rt->vtouch);
        rt->vtouch_opened = false;
    }
    if (opened_outputs) {
        t2k_outputs_release_all(&rt->outputs);
        t2k_outputs_close(&rt->outputs);
    }
    if (started_worker) t2k_worker_stop(&rt->worker);
    t2k_usbip_shutdown();
    t2k_state_destroy(&rt->state);
    t2k_config_free(&rt->cfg);
    bool clean = (rt->game_pid <= 0) && !t2k_pid_alive(rt->worker.pid) &&
                 rt->outputs.kbd_fd < 0 && rt->outputs.pad_fd < 0 && !rt->overlay.started &&
                 rt->vtouch.fd < 0;
    T2K_INFO("cleanup complete clean=%d reason=%s", clean ? 1 : 0, exit_reason);
    if (clean) {
        printf("SESSION_CLEANUP_OK reason=\"%s\"\n", exit_reason);
        fflush(stdout);
    } else {
        printf("SESSION_CLEANUP_INCOMPLETE\n");
        fflush(stdout);
        if (rc == 0) rc = 3;
    }
    if (g_signal) rc = 0;
    free(rt);
    return rc;
}

/* ---------------- outer launcher ---------------- */
#ifdef T2K_ENABLE_NESTED_FALLBACK
static char *read_self_exe(void)
{
    char path[4096];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n <= 0) return strdup("touch2key");
    path[n] = '\0';
    return strdup(path);
}

static void build_inner_argv(const struct t2k_run_opts *opts, const char *self,
                             char **argv, int *argc, int maxargs)
{
    int n = 0;
    argv[n++] = (char *)self;
    argv[n++] = (char *)"run";
    argv[n++] = (char *)"--inside";
    if (opts->launch_cmd && *opts->launch_cmd) {
        argv[n++] = (char *)"--launch";
        argv[n++] = (char *)opts->launch_cmd;
    }
    if (n < maxargs) argv[n] = NULL;
    *argc = n;
}

static void terminate_child_tree(pid_t pid)
{
    if (pid <= 0) return;
    t2k_kill_descendants(pid, SIGTERM);
    kill(-pid, SIGTERM);
    kill(pid, SIGTERM);
    int st = 0;
    if (!t2k_wait_pid(pid, &st, 2000)) {
        t2k_kill_descendants(pid, SIGKILL);
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        t2k_wait_pid(pid, &st, 1000);
    }
    t2k_kill_descendants(pid, SIGKILL);
}

static bool wayland_socket_owned_by(const char *dir, const char *name, pid_t pid)
{
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int len = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s", dir, name);
    if (len < 0 || (size_t)len >= sizeof(addr.sun_path)) return false;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    struct ucred peer;
    socklen_t size = sizeof(peer);
    bool match = connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
        getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.pid == pid;
    close(fd);
    return match;
}

static int list_xwayland_pids(pid_t *out, int max)
{
    int n = 0;
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%s/comm", de->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char buf[64] = "";
        if (!fgets(buf, sizeof(buf), f)) { fclose(f); continue; }
        fclose(f);
        buf[strcspn(buf, "\r\n")] = '\0';
        if (strcmp(buf, "Xwayland") == 0) out[n++] = (pid_t)atoi(de->d_name);
    }
    closedir(d);
    return n;
}

static bool xwayland_display_from_pid(pid_t pid, char *out, size_t outlen)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[1024];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    for (ssize_t i = 0; i < n; ) {
        const char *arg = buf + i;
        size_t alen = strlen(arg);
        if (arg[0] == ':' && arg[1] >= '0' && arg[1] <= '9') {
            size_t j = 1;
            while (j < alen && arg[j] >= '0' && arg[j] <= '9') j++;
            if (j < outlen) {
                memcpy(out, arg, j);
                out[j] = '\0';
                return true;
            }
        }
        i += (ssize_t)alen + 1;
    }
    return false;
}

static pid_t find_new_xwayland(const pid_t *before, int nbefore,
                               char *display, size_t dlen)
{
    pid_t cur[64];
    int n = list_xwayland_pids(cur, 64);
    for (int i = 0; i < n; i++) {
        bool known = false;
        for (int k = 0; k < nbefore; k++)
            if (before[k] == cur[i]) { known = true; break; }
        if (known) continue;
        if (xwayland_display_from_pid(cur[i], display, dlen))
            return cur[i];
    }
    return -1;
}

static int run_wlr_randr_mode(const char *display, const char *mode)
{
    pid_t p = fork();
    if (p < 0) return -1;
    if (p == 0) {
        t2k_child_setup();
        setenv("WAYLAND_DISPLAY", display, 1);
        unsetenv("DISPLAY");
        execlp("wlr-randr", "wlr-randr", "--output", "WL-1",
               "--custom-mode", mode, (char *)NULL);
        _exit(127);
    }
    int st = 0;
    if (!t2k_wait_pid(p, &st, 1500)) return -1;
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static bool pid_is_ibus_daemon(long pid)
{
    if (pid <= 1) return false;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/comm", pid);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char buf[64] = "";
    bool ok = fgets(buf, sizeof(buf), f) != NULL;
    fclose(f);
    if (!ok) return false;
    buf[strcspn(buf, "\r\n")] = '\0';
    return strcmp(buf, "ibus-daemon") == 0;
}

static const char *find_ibus_wayland_bin(void)
{
    static const char *candidates[] = {
        "/usr/libexec/ibus-wayland",
        "/usr/lib/ibus/ibus-wayland",
        "/usr/lib/ibus-wayland/ibus-wayland",
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (access(candidates[i], X_OK) == 0) return candidates[i];
    }
    return NULL;
}

/* IBus stores its private bus address in ~/.config/ibus/bus/<machine>-unix-*.
 * Find the file for the outer desktop session whose ibus-daemon is alive. */
static bool resolve_ibus_address(char *out, size_t outlen, int *daemon_pid)
{
    out[0] = '\0';
    if (daemon_pid) *daemon_pid = -1;
    const char *env = getenv("IBUS_ADDRESS");
    if (env && *env) {
        snprintf(out, outlen, "%s", env);
        return true;
    }
    const char *home = getenv("HOME");
    if (!home || !*home) return false;
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/.config/ibus/bus", home);
    DIR *d = opendir(dir);
    if (!d) return false;
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *disp = getenv("DISPLAY");
    char wlsuf[128] = "", dispsuf[128] = "";
    if (wl && *wl) snprintf(wlsuf, sizeof(wlsuf), "-unix-%s", wl);
    if (disp && *disp)
        snprintf(dispsuf, sizeof(dispsuf), "-unix-%s", disp[0] == ':' ? disp + 1 : disp);
    int best_score = -1;
    time_t best_mtime = 0;
    char best_addr[512] = "";
    long best_pid = -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char path[768];
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char line[512], addr[512] = "";
        long pid = -1;
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = '\0';
            if (strncmp(line, "IBUS_ADDRESS=", 13) == 0)
                snprintf(addr, sizeof(addr), "%s", line + 13);
            else if (strncmp(line, "IBUS_DAEMON_PID=", 16) == 0)
                pid = strtol(line + 16, NULL, 10);
        }
        fclose(f);
        if (!addr[0]) continue;
        if (pid > 0 && !pid_is_ibus_daemon(pid)) continue;
        int score = 0;
        size_t nl = strlen(de->d_name), sl;
        if (wlsuf[0]) {
            sl = strlen(wlsuf);
            if (nl >= sl && strcmp(de->d_name + nl - sl, wlsuf) == 0) score += 100;
        }
        if (dispsuf[0]) {
            sl = strlen(dispsuf);
            if (nl >= sl && strcmp(de->d_name + nl - sl, dispsuf) == 0) score += 80;
        }
        if (pid > 0) score += 10;
        struct stat st;
        time_t mt = 0;
        if (stat(path, &st) == 0) mt = st.st_mtime;
        if (score > best_score || (score == best_score && mt > best_mtime)) {
            best_score = score;
            best_mtime = mt;
            snprintf(best_addr, sizeof(best_addr), "%s", addr);
            best_pid = pid;
        }
    }
    closedir(d);
    if (!best_addr[0]) return false;
    snprintf(out, outlen, "%s", best_addr);
    if (daemon_pid && best_pid > 0) *daemon_pid = (int)best_pid;
    return true;
}

static pid_t spawn_ibus_wayland(const char *sockname, const char *xdisplay,
                                const char *logpath, const char *ibus_addr,
                                int ibus_daemon_pid)
{
    const char *bin = find_ibus_wayland_bin();
    if (!bin) {
        T2K_INFO("nested compositor: ibus-wayland not installed; native Wayland text-input IME bridge unavailable");
        return -1;
    }
    if (!ibus_addr || !*ibus_addr) {
        T2K_WARN("nested compositor: ibus-wayland present (%s) but no running IBus daemon address found", bin);
        return -1;
    }
    pid_t p = fork();
    if (p < 0) {
        T2K_WARN("nested compositor: fork ibus-wayland failed: %s", strerror(errno));
        return -1;
    }
    if (p == 0) {
        t2k_child_setup();
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        setenv("WAYLAND_DISPLAY", sockname, 1);
        setenv("IBUS_ADDRESS", ibus_addr, 1);
        if (xdisplay && *xdisplay) setenv("DISPLAY", xdisplay, 1);
        else unsetenv("DISPLAY");
        int logfd = open(logpath, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (logfd >= 0) {
            dup2(logfd, STDOUT_FILENO);
            dup2(logfd, STDERR_FILENO);
            close(logfd);
        }
        execl(bin, "ibus-wayland", (char *)NULL);
        _exit(127);
    }
    T2K_INFO("nested compositor ibus-wayland started pid=%d ibus_daemon_pid=%d log=%s",
             (int)p, ibus_daemon_pid, logpath);
    return p;
}

static void gsettings_query_text(const char *key, char *out, size_t outlen)
{
    if (!out || outlen == 0) return;
    out[0] = '\0';
    char cmd[256];
    snprintf(cmd, sizeof(cmd),
             "gsettings get org.gnome.desktop.interface %s 2>/dev/null", key);
    FILE *f = popen(cmd, "r");
    if (!f) return;
    if (fgets(out, (int)outlen, f)) {
        out[strcspn(out, "\r\n")] = '\0';
        size_t n = strlen(out);
        if (n >= 2 && out[0] == '\'' && out[n - 1] == '\'') {
            memmove(out, out + 1, n - 2);
            out[n - 2] = '\0';
        }
    }
    pclose(f);
}

/* Let the nested compositor and XWayland/Steam pick their cursor size from the
 * user's desktop configuration, but do not force XCURSOR_THEME to Adwaita:
 * games may supply their own themed cursor surfaces. */
static void apply_system_xcursor_env(void)
{
    const char *e = getenv("XCURSOR_SIZE");
    if (!e || !*e) {
        char sz[32];
        gsettings_query_text("cursor-size", sz, sizeof(sz));
        if (sz[0]) setenv("XCURSOR_SIZE", sz, 1);
    }
}

#ifdef T2K_ENABLE_NESTED_LABWC
static int run_nested_labwc(const struct t2k_run_opts *opts)
{
    char *self = read_self_exe();
    apply_system_xcursor_env();
    char confdir[512], rcpath[600], logpath[512], ibuslog[512], sockname[128] = "";
    char focuspath[600], cursorshm[600], touchsock[600];
    snprintf(confdir, sizeof(confdir), "%s/touch2key-labwc-%d", runtime_dir(), (int)getpid());
    snprintf(rcpath, sizeof(rcpath), "%s/rc.xml", confdir);
    snprintf(logpath, sizeof(logpath), "%s/touch2key-session-labwc-%d.log", runtime_dir(), (int)getpid());
    snprintf(ibuslog, sizeof(ibuslog), "%s/touch2key-session-ibus-%d.log", runtime_dir(), (int)getpid());
    snprintf(focuspath, sizeof(focuspath), "%s/touch2key-focus-%d.state", runtime_dir(), (int)getpid());
    snprintf(cursorshm, sizeof(cursorshm), "%s/touch2key-cursor-%d.shm", runtime_dir(), (int)getpid());
    snprintf(touchsock, sizeof(touchsock), "%s/touch2key-touch-%d.sock", runtime_dir(), (int)getpid());
    unlink(logpath);
    unlink(ibuslog);
    unlink(focuspath);
    unlink(cursorshm);
    unlink(touchsock);
    mkdir(confdir, 0700);
    FILE *rf = fopen(rcpath, "w");
    if (rf) {
        /* Enable persistent Xwayland for Steam/Wine/Proton clients while
         * keeping the overlay and pointer injection pure Wayland. */
        fprintf(rf, "<?xml version=\"1.0\"?>\n"
                    "<labwc_config>\n"
                    "  <core><xwaylandPersistence>yes</xwaylandPersistence></core>\n"
                    "  <focus>\n"
                    "    <followMouse>no</followMouse>\n"
                    "    <raiseOnFocus>no</raiseOnFocus>\n"
                    "  </focus>\n"
                    "  <keyboard>\n"
                    "    <keybind key=\"A-Tab\"><action name=\"NextWindow\" /></keybind>\n"
                    "    <keybind key=\"A-S-Tab\"><action name=\"PreviousWindow\" /></keybind>\n"
                    "    <keybind key=\"A-Escape\"><action name=\"NextWindow\" /></keybind>\n"
                    "  </keyboard>\n"
                    "  <mouse>\n"
                    "    <default />\n"
                    "    <context name=\"Root\">\n"
                    "      <mousebind button=\"Left\" action=\"Press\">\n"
                    "        <action name=\"None\" />\n"
                    "      </mousebind>\n"
                    "      <mousebind button=\"Right\" action=\"Press\">\n"
                    "        <action name=\"None\" />\n"
                    "      </mousebind>\n"
                    "      <mousebind button=\"Middle\" action=\"Press\">\n"
                    "        <action name=\"None\" />\n"
                    "      </mousebind>\n"
                    "    </context>\n"
                    "    <context name=\"Client\">\n"
                    "      <mousebind button=\"Left\" action=\"Press\">\n"
                    "        <action name=\"None\" />\n"
                    "      </mousebind>\n"
                    "      <mousebind button=\"Left\" action=\"Release\">\n"
                    "        <action name=\"Focus\" />\n"
                    "        <action name=\"Raise\" />\n"
                    "      </mousebind>\n"
                    "    </context>\n"
                    "  </mouse>\n"
                    "  <windowRules>\n"
                    "    <windowRule type=\"dialog\" allowAlwaysOnTop=\"yes\" />\n"
                    "    <windowRule identifier=\"io.touch2key.Editor\">\n"
                    "      <action name=\"ToggleAlwaysOnTop\" />\n"
                    "    </windowRule>\n"
                    "  </windowRules>\n"
                    "</labwc_config>\n");
        fclose(rf);
    }
    int ow = 0, oh = 0;
    struct t2k_output_info oi;
    bool have_info = (t2k_query_output_info(NULL, &oi) == 0);
    if (have_info) {
        ow = oi.logical_w;
        oh = oi.logical_h;
    } else if (t2k_query_output_size(NULL, &ow, &oh) < 0) {
        ow = 0;
        oh = 0;
    }
    if (ow < 320 || oh < 240) {
        ow = 1280; oh = 720;
    }

    /* Prefer native physical output resolution inside the nested compositor
     * when the host has wp_viewporter.  A tiny LD_PRELOAD shim loaded only
     * into labwc maps the native inner surface to the host's logical output
     * size and converts input coordinates with floating-point ratios, so
     * this also works for fractional host scaling. */
    int tw = ow, th = oh;
    bool use_shim = false;
    char shim_path[600] = "";
    char selfdir[512];
    snprintf(selfdir, sizeof(selfdir), "%s", self);
    char *slash = strrchr(selfdir, '/');
    if (slash) *slash = '\0';
    else snprintf(selfdir, sizeof(selfdir), ".");
    snprintf(shim_path, sizeof(shim_path), "%s/libtouch2key-wlscale.so", selfdir);
    bool have_shim = (access(shim_path, R_OK) == 0);
    bool can_shim = (have_info && oi.has_viewporter && have_shim);
    if (opts->width > 0 && opts->height > 0) {
        if (can_shim) {
            tw = opts->width; th = opts->height;
            use_shim = (tw != ow || th != oh);
        } else {
            T2K_WARN("--resolution ignored for nested labwc: viewporter or scale shim unavailable");
        }
    } else if (have_info && oi.mode_w > 0 && oi.mode_h > 0 &&
               (oi.mode_w != ow || oi.mode_h != oh)) {
        if (can_shim) {
            tw = oi.mode_w; th = oi.mode_h;
            use_shim = true;
        } else {
            T2K_WARN("native nested mode unavailable (viewporter=%d shim=%s); using logical mode",
                     oi.has_viewporter ? 1 : 0, shim_path);
        }
    }
    /* labwc may replace a stale Wayland socket at the same path. Compare
     * file identities, then verify the listener belongs to our child. */
    struct stat before[64];
    int nbefore = 0;
    const char *rdir = runtime_dir();
    DIR *d = opendir(rdir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && nbefore < 64) {
            if (strncmp(de->d_name, "wayland-", 8) == 0 && !strchr(de->d_name, '.') &&
                fstatat(dirfd(d), de->d_name, &before[nbefore], AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISSOCK(before[nbefore].st_mode))
                nbefore++;
        }
        closedir(d);
    }
    pid_t xw_before[64];
    int nxw_before = list_xwayland_pids(xw_before, 64);
    pid_t pid = fork();
    if (pid < 0) {
        T2K_ERR("fork labwc failed: %s", strerror(errno));
        unlink(rcpath);
        rmdir(confdir);
        free(self);
        return 1;
    }
    if (pid == 0) {
        t2k_child_setup();
        prctl(PR_SET_PDEATHSIG, SIGKILL); /* no orphan wlroots window if launcher is SIGKILLed */
        setenv("WLR_BACKENDS", "wayland", 1);
        setenv("WLR_RENDERER", "gles2", 1);
        /* Nested wlroots explicit sync can flicker/tear with XWayland games
         * under the host compositor; fall back to implicit buffer sync. */
        setenv("WLR_RENDER_NO_EXPLICIT_SYNC", "1", 1);
        setenv("WLR_LIBINPUT_NO_DEVICES", "1", 1);
        unsetenv("DISPLAY");
        if (have_shim) {
            const char *oldpre = getenv("LD_PRELOAD");
            char pre[4096];
            snprintf(pre, sizeof(pre), "%s%s%s", shim_path,
                     (oldpre && *oldpre) ? ":" : "", oldpre ? oldpre : "");
            setenv("LD_PRELOAD", pre, 1);
            /* Use the single overlay software cursor for nested sessions.
             * The shim forces wl_pointer.set_cursor(NULL), avoiding the old
             * transparent-surface and host-cursor flicker. */
            setenv("T2K_WLSCALE_HIDE_CURSOR",
                   opts->use_compositor_cursor ? "0" : "1", 1);
            setenv("T2K_WLSCALE_FOCUS_FILE", focuspath, 1);
            /* Forward host touch events and relative pointer motion to the
             * inner touch2key process so the overlay does not have to steal
             * pointer focus from the application. */
            setenv("T2K_WLSCALE_CURSOR_SHM", cursorshm, 1);
            setenv("T2K_WLSCALE_TOUCH_SOCKET", touchsock, 1);
        } else {
            unsetenv("T2K_WLSCALE_HIDE_CURSOR");
            unsetenv("T2K_WLSCALE_CURSOR_SHM");
            unsetenv("T2K_WLSCALE_TOUCH_SOCKET");
        }
        if (have_shim) {
            char nbuf[32];
            snprintf(nbuf, sizeof(nbuf), "%d", ow);
            setenv("T2K_WLSCALE_OUTER_W", nbuf, 1);
            snprintf(nbuf, sizeof(nbuf), "%d", oh);
            setenv("T2K_WLSCALE_OUTER_H", nbuf, 1);
            snprintf(nbuf, sizeof(nbuf), "%d", tw);
            setenv("T2K_WLSCALE_INNER_W", nbuf, 1);
            snprintf(nbuf, sizeof(nbuf), "%d", th);
            setenv("T2K_WLSCALE_INNER_H", nbuf, 1);
        } else {
            unsetenv("T2K_WLSCALE_OUTER_W");
            unsetenv("T2K_WLSCALE_OUTER_H");
            unsetenv("T2K_WLSCALE_INNER_W");
            unsetenv("T2K_WLSCALE_INNER_H");
        }
        int logfd = open(logpath, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (logfd >= 0) {
            dup2(logfd, STDOUT_FILENO);
            dup2(logfd, STDERR_FILENO);
            close(logfd);
        }
        execlp("labwc", "labwc", "-C", confdir, (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 200 && !sockname[0]; i++) {
        DIR *rd = opendir(rdir);
        if (rd) {
            struct dirent *de;
            while ((de = readdir(rd)) != NULL) {
                if (strncmp(de->d_name, "wayland-", 8) != 0 || strchr(de->d_name, '.')) continue;
                struct stat st;
                if (fstatat(dirfd(rd), de->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0 ||
                    !S_ISSOCK(st.st_mode)) continue;
                bool known = false;
                for (int k = 0; k < nbefore; k++) {
                    if (before[k].st_dev == st.st_dev && before[k].st_ino == st.st_ino &&
                        before[k].st_ctim.tv_sec == st.st_ctim.tv_sec &&
                        before[k].st_ctim.tv_nsec == st.st_ctim.tv_nsec) {
                        known = true;
                        break;
                    }
                }
                if (!known && wayland_socket_owned_by(rdir, de->d_name, pid)) {
                    size_t n = strlen(de->d_name);
                    if (n >= sizeof(sockname)) continue;
                    memcpy(sockname, de->d_name, n + 1);
                    break;
                }
            }
            closedir(rd);
        }
        if (!sockname[0]) usleep(25000);
    }
    if (!sockname[0]) {
        T2K_ERR("nested labwc did not create an inner Wayland socket (log=%s)", logpath);
        terminate_child_tree(pid);
        unlink(rcpath);
        rmdir(confdir);
        free(self);
        return 1;
    }
    /* Resize the nested wlroots output to the outer logical size so overlay
     * surface coordinates cover the full tablet screen.  Retry briefly while
     * labwc creates its default output. */
    char mode[32];
    snprintf(mode, sizeof(mode), "%dx%d", tw, th);
    /* Give labwc a moment to finish its own initial output setup; configuring
     * a custom mode too early can be reset by the remaining startup work. */
    usleep(250000);
    bool mode_ok = false;
    for (int i = 0; i < 30; i++) {
        if (run_wlr_randr_mode(sockname, mode) == 0) {
            usleep(150000);
            int iw = 0, ih = 0;
            if (t2k_query_output_size(sockname, &iw, &ih) == 0 && iw == tw && ih == th) {
                mode_ok = true;
                break;
            }
        }
        usleep(100000);
    }
    if (!mode_ok)
        T2K_WARN("nested labwc could not set output mode %s", mode);
    char xdisplay[16] = "";
    pid_t xw_pid = -1;
    for (int i = 0; i < 100 && !xdisplay[0]; i++) {
        xw_pid = find_new_xwayland(xw_before, nxw_before, xdisplay, sizeof(xdisplay));
        if (!xdisplay[0]) usleep(20000);
    }
    if (!xdisplay[0]) xw_pid = -1;
    T2K_INFO("nested labwc started pid=%d inner_display=%s x_display=%s mode=%dx%d ok=%d log=%s",
             (int)pid, sockname, xdisplay[0] ? xdisplay : "(none)", tw, th, mode_ok ? 1 : 0, logpath);
    if (use_shim) {
        T2K_INFO("nested native scale shim active outer_logical=%dx%d inner_mode=%dx%d sx=%.6f sy=%.6f",
                 ow, oh, tw, th, (double)tw / (double)ow, (double)th / (double)oh);
    }
    char *iargv[20];
    int iargc = 0;
    build_inner_argv(opts, self, iargv, &iargc, 20);
    char ibus_addr[512] = "";
    int ibus_dpid = -1;
    bool have_ibus_addr = resolve_ibus_address(ibus_addr, sizeof(ibus_addr), &ibus_dpid);
    pid_t inner = fork();
    if (inner < 0) {
        T2K_ERR("fork inner failed: %s", strerror(errno));
        terminate_child_tree(pid);
        if (xw_pid > 0) kill(xw_pid, SIGTERM);
        unlink(rcpath);
        rmdir(confdir);
        free(self);
        return 1;
    }
    if (inner == 0) {
        t2k_child_setup();
        setenv("WAYLAND_DISPLAY", sockname, 1);
        if (xdisplay[0]) setenv("DISPLAY", xdisplay, 1);
        else unsetenv("DISPLAY");
        setenv("T2K_FOCUS_FILE", focuspath, 1);
        if (have_ibus_addr)
            setenv("IBUS_ADDRESS", ibus_addr, 1);
        if (have_shim) {
            setenv("T2K_NESTED_TOUCH_SOCKET", touchsock, 1);
            setenv("T2K_NESTED_CURSOR_SHM", cursorshm, 1);
        } else {
            unsetenv("T2K_NESTED_TOUCH_SOCKET");
            unsetenv("T2K_NESTED_CURSOR_SHM");
        }
        if (use_shim) {
            char cscale[32];
            snprintf(cscale, sizeof(cscale), "%.6f", (double)tw / (double)ow);
            setenv("T2K_CURSOR_SCALE", cscale, 1);
            /* Keep GTK chrome in host logical units even with a custom
             * resolution. Avoid stretching the UI for a different aspect. */
            snprintf(cscale, sizeof(cscale), "%.6f", fmin((double)tw / ow, (double)th / oh));
            setenv("T2K_UI_SCALE", cscale, 1);
        } else {
            unsetenv("T2K_CURSOR_SCALE");
            unsetenv("T2K_UI_SCALE");
        }
        int logfd = open(logpath, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (logfd >= 0) {
            dup2(logfd, STDOUT_FILENO);
            dup2(logfd, STDERR_FILENO);
            close(logfd);
        }
        execv(self, iargv);
        _exit(127);
    }
    pid_t ibus_pid = spawn_ibus_wayland(sockname, xdisplay, ibuslog,
                                         have_ibus_addr ? ibus_addr : NULL,
                                         ibus_dpid);
    int st = 0;
    for (;;) {
        if (g_reload) {
            g_reload = 0;
            kill(inner, SIGHUP);
        }
        if (g_signal) {
            terminate_child_tree(inner);
            break;
        }
        int ist = 0;
        pid_t ri = waitpid(inner, &ist, WNOHANG);
        if (ri == inner) {
            st = ist;
            break;
        }
        int sst = 0;
        pid_t rs = waitpid(pid, &sst, WNOHANG);
        if (rs == pid) {
            st = 1;
            break;
        }
        usleep(50000);
    }
    t2k_kill_descendants(inner, SIGTERM);
    terminate_child_tree(pid);
    if (ibus_pid > 0) {
        kill(ibus_pid, SIGTERM);
        int bst = 0;
        if (!t2k_wait_pid(ibus_pid, &bst, 1000)) {
            kill(ibus_pid, SIGKILL);
            t2k_wait_pid(ibus_pid, &bst, 500);
        }
    }
    if (xw_pid > 0) kill(xw_pid, SIGTERM);
    unlink(rcpath);
    rmdir(confdir);
    unlink(focuspath);
    unlink(cursorshm);
    unlink(touchsock);
    /* remove our nested Wayland socket/lock if left behind */
    char tmppath[512];
    snprintf(tmppath, sizeof(tmppath), "%s/%s", rdir, sockname);
    unlink(tmppath);
    snprintf(tmppath, sizeof(tmppath), "%s/%s.lock", rdir, sockname);
    unlink(tmppath);
    free(self);
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return 1;
}
#endif /* T2K_ENABLE_NESTED_LABWC */


#endif /* T2K_ENABLE_NESTED_FALLBACK */

static pid_t spawn_sway_guard(const char *sock_path,
                              const struct t2k_sway_state *sway,
                              int *write_fd)
{
    int p[2];
    /* A detached launcher must not keep the guard waiting for EOF. */
    if (pipe2(p, O_CLOEXEC) < 0) return -1;
    char restore_seats[T2K_MAX_FALLBACK_SEATS][64];
    int n_restore = 0;
    if (sway) {
        n_restore = sway->n_fallback_seats;
        if (n_restore > T2K_MAX_FALLBACK_SEATS)
            n_restore = T2K_MAX_FALLBACK_SEATS;
        for (int i = 0; i < n_restore; i++)
            snprintf(restore_seats[i], sizeof(restore_seats[i]), "%s",
                     sway->fallback_seats[i]);
        if (n_restore <= 0) {
            snprintf(restore_seats[0], sizeof(restore_seats[0]), "%s",
                     sway->fallback_seat[0] ? sway->fallback_seat : "seat0");
            n_restore = 1;
        }
    } else {
        snprintf(restore_seats[0], sizeof(restore_seats[0]), "seat0");
        n_restore = 1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        close(p[1]);
        prctl(PR_SET_NAME, "touch2key-guard", 0, 0, 0);
        for (int fd = 3; fd < 256; fd++)
            if (fd != p[0]) close(fd);
        char ch = 0;
        ssize_t n;
        do {
            n = read(p[0], &ch, 1);
        } while (n < 0 && errno == EINTR);
        close(p[0]);
        if (n <= 0 || ch != 'C') {
            const char *seats[T2K_MAX_FALLBACK_SEATS];
            for (int i = 0; i < n_restore; i++) seats[i] = restore_seats[i];
            char seat_desc[512] = "";
            size_t used = 0;
            for (int i = 0; i < n_restore && used + 2 < sizeof(seat_desc); i++) {
                int wrote = snprintf(seat_desc + used, sizeof(seat_desc) - used,
                                     "%s%s", i ? "," : "", restore_seats[i]);
                if (wrote < 0) break;
                used += (size_t)wrote;
            }
            if (t2k_sway_restore_socket(sock_path, seats, n_restore))
                T2K_INFO("sway: guard restored seat config (fallback seat %s)",
                         seat_desc);
            else
                T2K_WARN("sway: guard failed to restore seat config (fallback seat %s)",
                         seat_desc);
        }
        _exit(0);
    }
    close(p[0]);
    *write_fd = p[1];
    return pid;
}

int t2k_session_run(const struct t2k_run_opts *opts)
{
    if (opts->inside) return run_inner(*opts, false);
    install_signals();
    g_signal = 0;
    char err[512] = "";
    struct t2k_config cfg;
    if (t2k_config_load(opts->config_path, &cfg, err, sizeof(err)) < 0) {
        T2K_ERR("config error: %s", err);
        return 1;
    }
    enum t2k_touch_mode mode = opts->touch_mode >= 0 ? (enum t2k_touch_mode)opts->touch_mode : cfg.touch_mode;
    bool requires_usbip = t2k_config_requires_usbip(&cfg);
    int layout_pads = t2k_config_pad_count(&cfg);
    T2K_INFO("touch_mode=%s", t2k_touch_mode_name(mode));
    t2k_config_free(&cfg);
    struct t2k_probe_result pr;
    t2k_probe_all(&pr, opts->test_touchscreen);
    if (requires_usbip && !pr.usbip_available) {
        T2K_ERR("layout references USBIP gamepad controller(s), but USBIP backend is unavailable: %s",
                pr.usbip_detail[0] ? pr.usbip_detail : "not available");
        fprintf(stderr, "touch2key: USBIP unavailable: %s\n",
                pr.usbip_detail[0] ? pr.usbip_detail : "not available");
        return 5;
    }
    if (layout_pads > 1)
        T2K_WARN("experimental multi-gamepad layout: %d slots", layout_pads);
    char reason[256] = "";
    enum t2k_backend backend = t2k_select_backend(opts->backend, &pr, reason, sizeof(reason));
    if (backend == T2K_BACKEND_UNAVAILABLE) {
        T2K_ERR("cannot start session: %s", reason[0] ? reason : "no usable compositor backend");
        fprintf(stderr, "touch2key: %s\n", reason[0] ? reason : "no usable compositor backend");
        return 4;
    }
    T2K_INFO("selected backend=%s (requested=%s)", t2k_backend_name(backend), t2k_backend_name(opts->backend));
    printf("BACKEND=%s\n", t2k_backend_name(backend));
    fflush(stdout);
    if (backend == T2K_BACKEND_NATIVE) {
        if (opts->width > 0 || opts->height > 0)
            T2K_WARN("native layer-shell: --resolution belongs to the compositor/game; overlay uses native pixel canvas %dx%d",
                     pr.outer_mode_w, pr.outer_mode_h);
        struct t2k_run_opts inner = *opts;
        inner.inside = true;
        struct t2k_sway_state sway;
        t2k_sway_init(&sway);
        t2k_sway_prepare(&sway, true);
        inner.defer_vpointer_on_touch = false;
        inner.use_compositor_cursor = true;
        inner.native_layer_shell = true;
        /* Native Sway mode 2 uses the same direct-touch engine as nested
         * labwc (tap left click, long-press right click, relative drag with
         * pointer-lock friendly motion). The persistent isolated input seat
         * (touch2key-mouse) keeps touch input from blocking the seat0 virtual
         * pointer and separates physical mouse events from that pointer. */
        inner.sway_touch_passthrough = false;
        inner.sway_seat_isolated = sway.modified;
        snprintf(inner.sway_fallback_seat,
                 sizeof(inner.sway_fallback_seat), "%s",
                 sway.fallback_seat[0] ? sway.fallback_seat : "seat0");
        pid_t guard_pid = -1;
        int guard_w = -1;
        if (sway.modified)
            guard_pid = spawn_sway_guard(sway.sock_path, &sway, &guard_w);
        int rc = run_inner(inner, false);
        bool cleaned = t2k_sway_cleanup(&sway);
        if (guard_pid > 0) {
            if (cleaned && guard_w >= 0) {
                char c = 'C';
                ssize_t wr = write(guard_w, &c, 1);
                (void)wr;
            }
            if (guard_w >= 0) close(guard_w);
            int gst = 0;
            waitpid(guard_pid, &gst, 0);
        }
        return rc;
    }
#ifdef T2K_ENABLE_NESTED_LABWC
    if (backend == T2K_BACKEND_NESTED_LABWC) {
        struct t2k_run_opts nested = *opts;
        nested.touch_mode = (int)mode;
        char *chosen_app = NULL;
        if (!nested.launch_cmd || !*nested.launch_cmd) {
            char chooser_err[256] = "";
            chosen_app = t2k_choose_application(chooser_err, sizeof(chooser_err));
            if (!chosen_app) {
                T2K_ERR("nested labwc requires an application: %s",
                        chooser_err[0] ? chooser_err : "selection cancelled");
                fprintf(stderr, "touch2key: %s\n",
                        chooser_err[0] ? chooser_err : "selection cancelled");
                return 2;
            }
            nested.launch_cmd = chosen_app;
        }
        int rc = run_nested_labwc(&nested);
        free(chosen_app);
        return rc;
    }
#endif
    return 4;
}

int t2k_cmd_probe(const char *test_touchscreen)
{
    struct t2k_probe_result pr;
    t2k_probe_all(&pr, test_touchscreen);
    char reason[256] = "";
    enum t2k_backend sel = t2k_select_backend(T2K_BACKEND_AUTO, &pr, reason, sizeof(reason));
    printf("touchscreen.found=%d\n", pr.ts.found ? 1 : 0);
    printf("touchscreen.accessible=%d\n", pr.ts.accessible ? 1 : 0);
    printf("touchscreen.protocol_b=%d\n", pr.ts.protocol_b ? 1 : 0);
    printf("touchscreen.node=%s\n", pr.ts.devnode);
    printf("touchscreen.name=%s\n", pr.ts.name);
    printf("touchscreen.abs_x=%d..%d\n", pr.ts.abs_min_x, pr.ts.abs_max_x);
    printf("touchscreen.abs_y=%d..%d\n", pr.ts.abs_min_y, pr.ts.abs_max_y);
    printf("touchscreen.slots=%d\n", pr.ts.slot_count);
    printf("touchscreen.error=%s\n", pr.ts.error);
    printf("uinput.available=%d\n", pr.uinput_available ? 1 : 0);
    printf("uinput.error=%s\n", pr.uinput_error);
    printf("layer_shell.available=%d\n", pr.layer_shell_available ? 1 : 0);
    printf("layer_shell.required_globals=%d\n", pr.layer_shell_has_required ? 1 : 0);
    printf("layer_shell.detail=%s\n", pr.layer_shell_detail);
    printf("virtual_pointer.available=%d\n", pr.virtual_pointer_available ? 1 : 0);
    printf("sway.available=%d\n", pr.sway_available ? 1 : 0);
    printf("labwc.installed=%d\n", pr.labwc_installed ? 1 : 0);
    printf("labwc.version=%s\n", pr.labwc_version);
    printf("usbip.helper=%d\n", pr.usbip_helper ? 1 : 0);
    printf("usbip.helper_path=%s\n", pr.usbip_helper_path);
    printf("usbip.vhci=%d\n", pr.usbip_vhci ? 1 : 0);
    printf("usbip.vhci_loaded=%d\n", pr.usbip_vhci_loaded ? 1 : 0);
    printf("usbip.vhci_module_file=%d\n", pr.usbip_vhci_module_file ? 1 : 0);
    printf("usbip.usbip_core_loaded=%d\n", pr.usbip_core_loaded ? 1 : 0);
    printf("usbip.usbip_core_module_file=%d\n", pr.usbip_core_module_file ? 1 : 0);
    printf("usbip.loadable=%d\n", pr.usbip_loadable ? 1 : 0);
    printf("usbip.privileged=%d\n", pr.usbip_privileged ? 1 : 0);
    printf("usbip.pkexec=%d\n", pr.usbip_pkexec ? 1 : 0);
    printf("usbip.free_ports=%d\n", pr.usbip_free_ports);
    printf("usbip.available=%d\n", pr.usbip_available ? 1 : 0);
    printf("usbip.sysfs=%s\n", pr.usbip_sysfs);
    printf("usbip.detail=%s\n", pr.usbip_detail);
    printf("output.logical=%dx%d\n", pr.outer_w, pr.outer_h);
    printf("output.native=%dx%d\n", pr.outer_mode_w, pr.outer_mode_h);
    printf("output.scale=%d\n", pr.outer_scale > 0 ? pr.outer_scale : 1);
    printf("backend.auto=%s\n", t2k_backend_name(sel));
    if (reason[0]) printf("backend.reason=%s\n", reason);
    /* The overlay uses Wayland wl_touch (no evdev grab), so
     * a readable physical touchscreen is diagnostics only, not a prerequisite. */
    bool core_ok = pr.uinput_available && sel != T2K_BACKEND_UNAVAILABLE;
    printf("probe.result=%s\n", core_ok ? "ok" : "incomplete");
    fflush(stdout);
    return core_ok ? 0 : 1;
}

int t2k_cmd_validate(const char *config_path)
{
    char err[512] = "";
    struct t2k_config cfg;
    if (t2k_config_load(config_path, &cfg, err, sizeof(err)) < 0) {
        fprintf(stderr, "touch2key validate: %s: %s\n", config_path, err[0] ? err : "invalid layout");
        return 1;
    }
    printf("layout.name=%s\n", cfg.name);
    printf("layout.version=%d\n", cfg.version);
    printf("layout.hint_skin=%s\n", cfg.hint_skin);
    printf("layout.touch_mode=%s\n", t2k_touch_mode_name(cfg.touch_mode));
    printf("layout.vibration=%d\n", cfg.vibration ? 1 : 0);
    printf("layout.cursor_idle_hide_ms=%d\n", cfg.pointer.cursor_idle_hide_ms);
    printf("layout.touchscreen_hide_cursor=%d\n", cfg.pointer.hide_on_touch);
    printf("layout.touchpad.tap_to_click=%d\n", cfg.pointer.tap_to_click);
    printf("layout.touchpad.two_finger_right_click=%d\n", cfg.pointer.two_finger_right_click);
    printf("layout.touchpad.double_tap_right_click=%d\n", cfg.pointer.double_tap_right_click);
    printf("layout.touchpad.tap_drag=%d\n", cfg.pointer.tap_drag);
    printf("layout.touchpad.double_tap_ms=%d\n", cfg.pointer.double_tap_ms);
    printf("layout.gestures.enabled=%d\n", cfg.pointer.gestures_enabled);
    printf("layout.gestures.windows=%d\n", cfg.pointer.n_windows);
    printf("layout.controllers=%d\n", cfg.n_controllers);
    printf("layout.gamepads=%d\n", t2k_config_pad_count(&cfg));
    printf("layout.requires_usbip=%d\n", t2k_config_requires_usbip(&cfg) ? 1 : 0);
    printf("layout.orientations=%d\n", cfg.n_orientations);
    for (int oi = 0; oi < cfg.n_orientations; oi++) {
        struct t2k_orientation *o = &cfg.orientations[oi];
        printf("orientation.%s.layers=%d controls=%d touch_rotation=%d\n",
               o->name, o->n_layers, o->n_controls, o->touch_rotation);
        for (int li = 0; li < o->n_layers; li++) {
            struct t2k_layer *l = &o->layers[li];
            for (int ci = 0; ci < l->n_controls; ci++) {
                struct t2k_control *c = &l->controls[ci];
                printf("  %s/%s/%s type=%s device=%s semantic=%s target=%s\n",
                       o->name, l->id, c->id, t2k_control_type_name(c->type),
                       c->device_id, c->semantic, c->target_layer);
            }
        }
    }
    printf("validate.result=ok\n");
    t2k_config_free(&cfg);
    return 0;
}
