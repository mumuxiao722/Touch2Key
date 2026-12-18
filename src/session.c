/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "session.h"
#include "config.h"
#include "input.h"
#include "output.h"
#include "overlay.h"
#include "probe.h"
#include "state.h"
#include "sway.h"
#include "util.h"
#include "vtouch.h"
#include "worker.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libudev.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_signal = 0;

static void on_signal(int sig)
{
    g_signal = sig;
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
    double vcur_x, vcur_y;
    bool vcur_init;
    struct { uint32_t button; bool pressed; uint64_t deadline_ms; } pbtn[8];
    int npbtn;
    bool defer_vpointer_on_touch;
    bool sway_touch_passthrough;
    bool use_compositor_cursor;
    bool native_layer_shell;
    uint64_t cursor_nudge_until_ms;
    uint64_t next_cursor_nudge_ms;
    struct t2k_vtouch vtouch;
    bool vtouch_opened;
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
    atomic_int exit_requested;
    char exit_reason[128];
};

static void request_exit_cb(void *ud)
{
    struct inner_runtime *rt = ud;
    atomic_store(&rt->exit_requested, 1);
    snprintf(rt->exit_reason, sizeof(rt->exit_reason), "exit input button");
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

static void ov_touch_down(void *ud, int id, double x, double y)
{
    struct inner_runtime *rt = ud;
    if (rt->sway_touch_passthrough &&
        !t2k_input_point_hits_control(&rt->input, x, y)) {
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
    t2k_input_touch_down(&rt->input, id, x, y);
    ov_touch_flush(rt);
}
static void ov_touch_move(void *ud, int id, double x, double y)
{
    struct inner_runtime *rt = ud;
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
}
static void ov_touch_cancel(void *ud)
{
    struct inner_runtime *rt = ud;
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
    /* Most events are flushed immediately above because gamescope does not
     * always emit wl_touch.frame after up; frame is a harmless extra flush. */
    ov_touch_flush(rt);
}

static void spawn_game(struct inner_runtime *rt, const char *cmd)
{
    pid_t pid = fork();
    if (pid < 0) {
        T2K_ERR("fork game failed: %s", strerror(errno));
        return;
    }
    if (pid == 0) {
        t2k_child_setup();
        setenv("T2K_GAME_CMD", cmd, 1);
        /* Keep the shell alive as a process-group leader so a TERM from
         * parent-death kills the whole game process group reliably. */
        execl("/bin/sh", "sh", "-c",
              "trap 'kill -KILL -- -$$ 2>/dev/null; exit 137' TERM HUP INT; "
              "eval \"$T2K_GAME_CMD\" & child=$!; wait \"$child\"",
              (char *)NULL);
        _exit(127);
    }
    rt->game_pid = pid;
    rt->cursor_nudge_until_ms = t2k_mono_ms() + 20000;
    rt->next_cursor_nudge_ms = t2k_mono_ms() + 300;
    T2K_INFO("game spawned pid=%d cmd=%s", (int)pid, cmd);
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

static void flush_pending_buttons(struct inner_runtime *rt)
{
    if (rt->npbtn <= 0) return;
    if (rt->defer_vpointer_on_touch) {
        if (t2k_overlay_touch_active(&rt->overlay)) return;
        t2k_overlay_set_pointer_hole(&rt->overlay, true, rt->vcur_x, rt->vcur_y);
        t2k_overlay_vpointer_motion_absolute(&rt->overlay, rt->vcur_x, rt->vcur_y);
        for (int i = 0; i < rt->npbtn; i++)
            t2k_overlay_vpointer_button(&rt->overlay, rt->pbtn[i].button, rt->pbtn[i].pressed);
        rt->npbtn = 0;
        return;
    }
    uint64_t now = t2k_mono_ms();
    bool on_overlay = t2k_overlay_pointer_on_overlay(&rt->overlay);
    bool expired = now >= rt->pbtn[0].deadline_ms;
    if (on_overlay && !expired) return;
    if (!on_overlay) {
        if (rt->native_layer_shell) {
            /* Re-anchor pointer focus at the current cursor position before
             * delivering explicit mouse-button actions; absolute motion at
             * the same position produces a zero relative delta. */
            t2k_overlay_set_pointer_hole(&rt->overlay, true, rt->vcur_x, rt->vcur_y);
            t2k_overlay_vpointer_motion_absolute(&rt->overlay, rt->vcur_x, rt->vcur_y);
        }
        for (int i = 0; i < rt->npbtn; i++)
            t2k_overlay_vpointer_button(&rt->overlay, rt->pbtn[i].button, rt->pbtn[i].pressed);
    }
    /* if expired while pointer never left overlay (cursor over a control),
     * drop the click rather than leaking it to the overlay */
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
    if (*rel_dx != 0.0 || *rel_dy != 0.0)
        t2k_overlay_vpointer_motion_relative(&rt->overlay, *rel_dx, *rel_dy);
    if (!rt->native_layer_shell) {
        t2k_overlay_set_pointer_hole(&rt->overlay, true, rt->vcur_x, rt->vcur_y);
        t2k_overlay_vpointer_motion_absolute(&rt->overlay, rt->vcur_x, rt->vcur_y);
    }
    *rel_dx = 0.0;
    *rel_dy = 0.0;
    *dirty = false;
}

static int run_inner(struct t2k_run_opts opts, bool inside_process)
{
    (void)inside_process;
    struct inner_runtime *rt = calloc(1, sizeof(*rt));
    if (!rt) return 1;
    rt->game_pid = -1;
    rt->mouse_fd = -1;
    rt->defer_vpointer_on_touch = opts.defer_vpointer_on_touch;
    rt->sway_touch_passthrough = opts.sway_touch_passthrough;
    rt->use_compositor_cursor = opts.use_compositor_cursor;
    rt->native_layer_shell = opts.native_layer_shell;
    rt->vtouch.fd = -1;
    rt->worker.fd = -1;
    rt->worker.pid = -1;
    rt->outputs.kbd_fd = -1;
    rt->outputs.pad_fd = -1;
    atomic_init(&rt->exit_requested, 0);
    install_signals();
    g_signal = 0;

    char err[512] = "";
    if (t2k_config_load(opts.config_path, &rt->cfg, err, sizeof(err)) < 0) {
        T2K_ERR("config error: %s", err);
        free(rt);
        return 1;
    }
    if (opts.touch_mode >= 0) rt->cfg.touch_mode = (enum t2k_touch_mode)opts.touch_mode;
    t2k_state_init(&rt->state, &rt->cfg);

    bool started_worker = false, opened_outputs = false, started_overlay = false;
    int rc = 1;
    char exit_reason[128] = "normal";
    int wlfd = -1;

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
            T2K_WARN("cannot open worker mouse %s: %s", mouse_node, strerror(errno));
        }
    }

    /* 2. keyboard + xbox gamepad outputs */
    if (t2k_outputs_open(&rt->outputs, &rt->worker, false, err, sizeof(err)) < 0) {
        T2K_ERR("uinput outputs failed: %s", err);
        snprintf(exit_reason, sizeof(exit_reason), "uinput failed");
        goto cleanup;
    }
    opened_outputs = true;
    char kbd_node[64] = "", pad_node[64] = "";
    int ki = wait_event_node("touch2key Virtual Keyboard", kbd_node, sizeof(kbd_node), 1500);
    int pi = wait_event_node("Microsoft X-Box 360 pad", pad_node, sizeof(pad_node), 1500);
    T2K_INFO("output devices: keyboard=%s gamepad=%s", ki >= 0 ? kbd_node : "(not found)",
             pi >= 0 ? pad_node : "(not found)");

    /* 3. input engine bound to overlay touch callbacks (no EVIOCGRAB) */
    t2k_input_init(&rt->input, &rt->cfg, &rt->state, &rt->outputs, &rt->worker);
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

    /* 4. read-only overlay; Wayland wl_touch supplies surface-local coords. */
    int ovrc = t2k_overlay_start(&rt->overlay, &rt->cfg, &rt->state);
    if (ovrc != 0) {
        T2K_ERR("overlay start failed rc=%d", ovrc);
        snprintf(exit_reason, sizeof(exit_reason), "overlay unavailable");
        goto cleanup;
    }
    started_overlay = true;
    if (opts.use_compositor_cursor || rt->cfg.touch_mode == T2K_TOUCHSCREEN)
        t2k_overlay_set_compositor_cursor(&rt->overlay, true);
    if (rt->native_layer_shell)
        t2k_overlay_set_touch_probe_mode(&rt->overlay, true);
    if (t2k_overlay_has_virtual_pointer(&rt->overlay) &&
        rt->cfg.touch_mode != T2K_TOUCHSCREEN) {
        /* Start with the pointer over the underlying game (through the
         * overlay hole) so the game owns the visible cursor image.  In
         * touchscreen direct-touch mode there is no touchpad pointer, so do
         * not seed a persistent center cursor / hole. */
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

    /* 5. launch game after devices and overlay are ready */
    if (opts.game_cmd && *opts.game_cmd) spawn_game(rt, opts.game_cmd);

    printf("SESSION_READY backend_inside=1 overlay=%dx%d touch_mode=%s input=wayland_touch\n",
           rt->overlay.width, rt->overlay.height,
           rt->cfg.touch_mode == T2K_TOUCHSCREEN ? "touchscreen" : "touchpad");
    fflush(stdout);
    T2K_INFO("session ready (inputs, overlay, touch_mode=%s, no exclusive touchscreen grab)",
             rt->cfg.touch_mode == T2K_TOUCHSCREEN ? "touchscreen" : "touchpad");
    rc = 0;
    uint64_t last_seq = rt->state.seq;

    /* 6. main loop: Wayland (touch/configure) + combo timers + game/worker */
    for (;;) {
        if (g_signal) {
            snprintf(exit_reason, sizeof(exit_reason), "signal %d", (int)g_signal);
            break;
        }
        if (atomic_load(&rt->exit_requested)) {
            snprintf(exit_reason, sizeof(exit_reason), "%s", rt->exit_reason[0] ? rt->exit_reason : "exit requested");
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
                T2K_INFO("game exited pid=%d status=%d", (int)r, st);
                rt->game_pid = -1;
                snprintf(exit_reason, sizeof(exit_reason), "game exited");
                break;
            }
        }
        flush_pending_buttons(rt);
        uint64_t now = t2k_mono_ms();
        if (rt->use_compositor_cursor && rt->vcur_init &&
            rt->game_pid > 0 && now < rt->cursor_nudge_until_ms &&
            now >= rt->next_cursor_nudge_ms) {
            restore_compositor_cursor(rt);
            rt->next_cursor_nudge_ms = now + 500;
        }
        uint64_t next = t2k_input_tick(&rt->input, now);
        int timeout = 100;
        if (rt->npbtn > 0) {
            uint64_t dl = rt->pbtn[0].deadline_ms;
            int rem = dl > now ? (int)(dl - now) : 1;
            if (rem < timeout) timeout = rem;
        }
        if (next > 0) {
            uint64_t d = next > now ? next - now : 1;
            if (d < (uint64_t)timeout) timeout = (int)d;
            if (timeout < 1) timeout = 1;
        }
        wlfd = t2k_overlay_prepare_poll(&rt->overlay);
        if (wlfd < 0) {
            snprintf(exit_reason, sizeof(exit_reason), "compositor disconnected");
            break;
        }
        struct pollfd pfds[2];
        pfds[0].fd = wlfd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = rt->mouse_fd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        nfds_t npfds = rt->mouse_fd >= 0 ? 2 : 1;
        int pr = poll(pfds, npfds, timeout);
        if (pr < 0 && errno != EINTR) {
            snprintf(exit_reason, sizeof(exit_reason), "poll error");
            break;
        }
        bool wl_readable = (pr > 0) && ((pfds[0].revents & POLLIN) != 0);
        if (t2k_overlay_poll_result(&rt->overlay, wl_readable) < 0) {
            snprintf(exit_reason, sizeof(exit_reason), "compositor disconnected");
            break;
        }
        {
            double px = 0, py = 0;
            if (t2k_overlay_take_touch_probe_pos(&rt->overlay, &px, &py)) {
                rt->vcur_x = px;
                rt->vcur_y = py;
                rt->vcur_init = true;
                t2k_overlay_set_pointer_hole(&rt->overlay, true, px, py);
                t2k_overlay_vpointer_motion_absolute(&rt->overlay, px, py);
            }
        }
        t2k_overlay_poll_soft_cursor(&rt->overlay);
        flush_forward_pending(rt);
        if (pr > 0 && (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL))) {
            snprintf(exit_reason, sizeof(exit_reason), "compositor disconnected");
            break;
        }
        flush_pending_buttons(rt);
        if (pr > 0 && npfds == 2 && (pfds[1].revents & POLLIN)) {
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
                        if (me->code == REL_X) {
                            if (!rt->native_layer_shell) rt->vcur_x += me->value;
                            rel_dx += me->value;
                        } else {
                            if (!rt->native_layer_shell) rt->vcur_y += me->value;
                            rel_dy += me->value;
                        }
                        if (rt->vcur_x < 0) rt->vcur_x = 0;
                        if (rt->vcur_y < 0) rt->vcur_y = 0;
                        if (rt->vcur_x > rt->overlay.width - 1) rt->vcur_x = rt->overlay.width - 1;
                        if (rt->vcur_y > rt->overlay.height - 1) rt->vcur_y = rt->overlay.height - 1;
                        vcur_dirty = true;
                    } else if (me->type == EV_SYN && me->code == SYN_REPORT) {
                        flush_touch_relative(rt, &rel_dx, &rel_dy, &vcur_dirty);
                    } else if (me->type == EV_REL && me->code == REL_WHEEL) {
                        if (!rt->vcur_init) {
                            rt->vcur_x = rt->overlay.width / 2.0;
                            rt->vcur_y = rt->overlay.height / 2.0;
                            rt->vcur_init = true;
                        }
                        flush_touch_relative(rt, &rel_dx, &rel_dy, &vcur_dirty);
                        if (!rt->native_layer_shell) {
                            t2k_overlay_set_pointer_hole(&rt->overlay, true, rt->vcur_x, rt->vcur_y);
                            t2k_overlay_vpointer_motion_absolute(&rt->overlay, rt->vcur_x, rt->vcur_y);
                        }
                        t2k_overlay_vpointer_axis(&rt->overlay, 0, -15.0 * me->value);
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
                        if (!rt->native_layer_shell) {
                            t2k_overlay_set_pointer_hole(&rt->overlay, true, rt->vcur_x, rt->vcur_y);
                            t2k_overlay_vpointer_motion_absolute(&rt->overlay, rt->vcur_x, rt->vcur_y);
                        }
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
        if (rt->state.seq != last_seq) {
            t2k_overlay_redraw(&rt->overlay);
            last_seq = rt->state.seq;
        } else if (t2k_overlay_has_pending(&rt->overlay)) {
            t2k_overlay_redraw(&rt->overlay);
        }
    }

cleanup:
    if (g_signal && exit_reason[0] && strcmp(exit_reason, "normal") == 0)
        snprintf(exit_reason, sizeof(exit_reason), "signal %d", (int)g_signal);
    T2K_INFO("cleaning up: reason=%s", exit_reason);
    atomic_store(&rt->exit_requested, 1);
    if (started_overlay) t2k_input_release_all(&rt->input);
    stop_game(rt);
    if (rt->mouse_fd >= 0) {
        int zero = 0;
        ioctl(rt->mouse_fd, EVIOCGRAB, zero);
        close(rt->mouse_fd);
        rt->mouse_fd = -1;
    }
    if (started_overlay) t2k_overlay_destroy(&rt->overlay);
    if (rt->vtouch_opened) {
        t2k_vtouch_close(&rt->vtouch);
        rt->vtouch_opened = false;
    }
    if (opened_outputs) {
        t2k_outputs_release_all(&rt->outputs);
        t2k_outputs_close(&rt->outputs);
    }
    if (started_worker) t2k_worker_stop(&rt->worker);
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
    argv[n++] = (char *)"--config";
    argv[n++] = (char *)opts->config_path;
    if (opts->game_cmd && *opts->game_cmd) {
        argv[n++] = (char *)"--game";
        argv[n++] = (char *)opts->game_cmd;
    }
    if (opts->touch_mode >= 0) {
        argv[n++] = (char *)"--touch-mode";
        argv[n++] = (char *)(opts->touch_mode == T2K_TOUCHSCREEN ? "touchscreen" : "touchpad");
    }
    if (opts->use_compositor_cursor)
        argv[n++] = (char *)"--compositor-cursor";
    if (n < maxargs) argv[n] = NULL;
    *argc = n;
}

static pid_t find_inner_touch2key(void)
{
    DIR *d = opendir("/proc");
    if (!d) return 0;
    pid_t found = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char *end = NULL;
        long v = strtol(de->d_name, &end, 10);
        if (!end || *end || v <= 1) continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%ld/cmdline", v);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char buf[512];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        buf[n] = '\0';
        bool has_inside = false;
        const char *argv0 = buf;
        size_t a0len = strlen(argv0);
        bool self_exe = (strcmp(argv0, "touch2key") == 0) ||
                        (a0len >= 10 && strcmp(argv0 + a0len - 10, "/touch2key") == 0);
        for (ssize_t i = 0; i < n; ) {
            const char *arg = buf + i;
            size_t len = strlen(arg);
            if (len == 0) { i++; continue; }
            if (strcmp(arg, "--inside") == 0) has_inside = true;
            i += (ssize_t)len + 1;
        }
        if (has_inside && self_exe) { found = (pid_t)v; break; }
    }
    closedir(d);
    return found;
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

static int run_nested_gamescope(const struct t2k_run_opts *opts,
                                const struct t2k_probe_result *pr)
{
    int w = opts->width, h = opts->height;
    if (w <= 0 || h <= 0) {
        if (pr->outer_w >= 320 && pr->outer_h >= 240) {
            w = pr->outer_w;
            h = pr->outer_h;
        } else {
            w = 1280;
            h = 720;
        }
    }
    if (w % 2) w++;
    if (h % 2) h++;
    char sw[16], sh[16];
    snprintf(sw, sizeof(sw), "%d", w);
    snprintf(sh, sizeof(sh), "%d", h);
    char *self = read_self_exe();
    char *heap_inner[16];
    int hn = 0;
    heap_inner[hn++] = self;
    heap_inner[hn++] = strdup("run");
    heap_inner[hn++] = strdup("--inside");
    heap_inner[hn++] = strdup("--config");
    heap_inner[hn++] = strdup(opts->config_path);
    if (opts->game_cmd && *opts->game_cmd) {
        heap_inner[hn++] = strdup("--game");
        heap_inner[hn++] = strdup(opts->game_cmd);
    }
    if (opts->touch_mode >= 0) {
        heap_inner[hn++] = strdup("--touch-mode");
        heap_inner[hn++] = strdup(opts->touch_mode == T2K_TOUCHSCREEN ? "touchscreen" : "touchpad");
    }
    if (opts->use_compositor_cursor)
        heap_inner[hn++] = strdup("--compositor-cursor");
    heap_inner[hn] = NULL;
    char logpath[512];
    snprintf(logpath, sizeof(logpath), "%s/touch2key-session-gamescope-%d.log", runtime_dir(), (int)getpid());
    int logfd = open(logpath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (logfd < 0) logfd = STDERR_FILENO;

    pid_t pid = fork();
    if (pid < 0) {
        T2K_ERR("fork gamescope failed: %s", strerror(errno));
        if (logfd != STDERR_FILENO) close(logfd);
        for (int i = 0; i < hn; i++) free(heap_inner[i]);
        return 1;
    }
    if (pid == 0) {
        t2k_child_setup();
        /* if outer launcher itself is SIGKILLed, kill gamescope immediately
         * so inner clients detect compositor disconnect and clean up */
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (logfd != STDERR_FILENO) {
            dup2(logfd, STDOUT_FILENO);
            dup2(logfd, STDERR_FILENO);
            close(logfd);
        }
        char *gargv[32];
        int n = 0;
        gargv[n++] = "gamescope";
        gargv[n++] = "--backend";
        gargv[n++] = "wayland";
        gargv[n++] = "--expose-wayland";
        gargv[n++] = "--force-windows-fullscreen";
        gargv[n++] = "-f";
        gargv[n++] = "--default-touch-mode";
        gargv[n++] = "4";
        gargv[n++] = "-W"; gargv[n++] = sw;
        gargv[n++] = "-H"; gargv[n++] = sh;
        gargv[n++] = "-w"; gargv[n++] = sw;
        gargv[n++] = "-h"; gargv[n++] = sh;
        gargv[n++] = "-r"; gargv[n++] = "60";
        gargv[n++] = "--";
        for (int i = 0; i < hn; i++) gargv[n++] = heap_inner[i];
        gargv[n] = NULL;
        execvp("gamescope", gargv);
        dprintf(STDERR_FILENO, "touch2key: exec gamescope failed: %s\n", strerror(errno));
        _exit(127);
    }
    if (logfd != STDERR_FILENO) close(logfd);
    for (int i = 0; i < hn; i++) free(heap_inner[i]);
    T2K_INFO("nested gamescope started pid=%d resolution=%dx%d log=%s", (int)pid, w, h, logpath);
    printf("NESTED_GAMESCOPE pid=%d resolution=%dx%d log=%s\n", (int)pid, w, h, logpath);
    fflush(stdout);
    bool got_signal = false;
    int st = 0;
    bool exited = false;
    pid_t inner_seen = 0;
    while (!exited) {
        if (g_signal) { got_signal = true; break; }
        int lst = 0;
        pid_t r = waitpid(pid, &lst, WNOHANG);
        if (r == pid) { st = lst; exited = true; break; }
        if (r < 0 && errno != EINTR) { exited = true; break; }
        if (inner_seen == 0) {
            inner_seen = find_inner_touch2key();
            if (inner_seen > 0) T2K_INFO("outer tracking inner pid=%d", (int)inner_seen);
        } else if (!t2k_pid_alive(inner_seen)) {
            T2K_INFO("outer detected inner pid=%d gone", (int)inner_seen);
            /* inner session was killed (e.g. SIGKILL); gamescope normally
             * exits on child shutdown, but some builds keep running. */
            for (int i = 0; i < 25 && !exited; i++) {
                int lst2 = 0;
                pid_t r2 = waitpid(pid, &lst2, WNOHANG);
                if (r2 == pid) { st = lst2; exited = true; break; }
                usleep(20000);
            }
            if (!exited) {
                T2K_WARN("inner session ended while gamescope still running; stopping gamescope");
                terminate_child_tree(pid);
                return 1;
            }
            break;
        }
        usleep(50000);
    }
    if (got_signal) {
        T2K_INFO("outer received signal %d; stopping gamescope session", (int)g_signal);
        terminate_child_tree(pid);
        int dummy;
        t2k_wait_pid(pid, &dummy, 500);
        return 0;
    }
    /* make sure no descendant (game) lingers after gamescope exited */
    t2k_kill_descendants(pid, SIGKILL);
    if (WIFEXITED(st)) {
        T2K_INFO("nested gamescope exited status=%d", WEXITSTATUS(st));
        return WEXITSTATUS(st);
    }
    T2K_INFO("nested gamescope terminated by signal %d", WIFSIGNALED(st) ? WTERMSIG(st) : 0);
    return 1;
}

static bool wayland_socket_exists(const char *dir, const char *name)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    struct stat st;
    return stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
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
        T2K_INFO("nested labwc: ibus-wayland not installed; native Wayland text-input IME bridge unavailable");
        return -1;
    }
    if (!ibus_addr || !*ibus_addr) {
        T2K_WARN("nested labwc: ibus-wayland present (%s) but no running IBus daemon address found", bin);
        return -1;
    }
    pid_t p = fork();
    if (p < 0) {
        T2K_WARN("nested labwc: fork ibus-wayland failed: %s", strerror(errno));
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
    T2K_INFO("nested labwc ibus-wayland started pid=%d ibus_daemon_pid=%d log=%s",
             (int)p, ibus_daemon_pid, logpath);
    return p;
}

static int run_nested_labwc(const struct t2k_run_opts *opts)
{
    char *self = read_self_exe();
    char confdir[512], rcpath[600], logpath[512], ibuslog[512], sockname[128] = "";
    snprintf(confdir, sizeof(confdir), "%s/touch2key-labwc-%d", runtime_dir(), (int)getpid());
    snprintf(rcpath, sizeof(rcpath), "%s/rc.xml", confdir);
    snprintf(logpath, sizeof(logpath), "%s/touch2key-session-labwc-%d.log", runtime_dir(), (int)getpid());
    snprintf(ibuslog, sizeof(ibuslog), "%s/touch2key-session-ibus-%d.log", runtime_dir(), (int)getpid());
    unlink(logpath);
    unlink(ibuslog);
    mkdir(confdir, 0700);
    FILE *rf = fopen(rcpath, "w");
    if (rf) {
        /* Enable persistent Xwayland for Steam/Wine/Proton clients while
         * keeping the overlay and pointer injection pure Wayland. */
        fprintf(rf, "<?xml version=\"1.0\"?>\n"
                    "<labwc_config>\n"
                    "  <core><xwaylandPersistence>yes</xwaylandPersistence></core>\n"
                    "  <windowRules>\n"
                    "    <windowRule type=\"dialog\">\n"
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
    /* snapshot existing wayland sockets */
    char before[64][64];
    int nbefore = 0;
    const char *rdir = runtime_dir();
    DIR *d = opendir(rdir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && nbefore < 64) {
            if (strncmp(de->d_name, "wayland-", 8) == 0 && !strchr(de->d_name, '.')) {
                snprintf(before[nbefore], sizeof(before[nbefore]), "%s", de->d_name);
                nbefore++;
            }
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
        setenv("WLR_LIBINPUT_NO_DEVICES", "1", 1);
        unsetenv("DISPLAY");
        if (have_shim) {
            const char *oldpre = getenv("LD_PRELOAD");
            char pre[4096];
            snprintf(pre, sizeof(pre), "%s%s%s", shim_path,
                     (oldpre && *oldpre) ? ":" : "", oldpre ? oldpre : "");
            setenv("LD_PRELOAD", pre, 1);
            /* Hide wlroots' host cursor surface in touchpad mode: the inner
             * overlay draws the single software cursor.  In touchscreen
             * direct-touch mode the overlay has no cursor over app surfaces,
             * so let the compositor own the cursor there. */
            setenv("T2K_WLSCALE_HIDE_CURSOR",
                   opts->touch_mode == T2K_TOUCHSCREEN ? "0" : "1", 1);
        } else {
            unsetenv("T2K_WLSCALE_HIDE_CURSOR");
        }
        if (use_shim) {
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
                bool known = false;
                for (int k = 0; k < nbefore; k++)
                    if (strcmp(before[k], de->d_name) == 0) { known = true; break; }
                if (!known && wayland_socket_exists(rdir, de->d_name)) {
                    snprintf(sockname, sizeof(sockname), "%s", de->d_name);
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
        if (have_ibus_addr)
            setenv("IBUS_ADDRESS", ibus_addr, 1);
        if (use_shim) {
            char cscale[32];
            snprintf(cscale, sizeof(cscale), "%.6f", (double)tw / (double)ow);
            setenv("T2K_CURSOR_SCALE", cscale, 1);
        } else {
            unsetenv("T2K_CURSOR_SCALE");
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

static pid_t spawn_sway_guard(const char *sock_path, int *write_fd)
{
    int p[2];
    if (pipe(p) < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        close(p[1]);
        prctl(PR_SET_NAME, "t2k-sway-guard", 0, 0, 0);
        for (int fd = 3; fd < 256; fd++)
            if (fd != p[0]) close(fd);
        char ch = 0;
        ssize_t n;
        do {
            n = read(p[0], &ch, 1);
        } while (n < 0 && errno == EINTR);
        close(p[0]);
        if (n <= 0 || ch != 'C') {
            if (t2k_sway_restore_socket(sock_path))
                T2K_INFO("sway: guard restored seat config");
            else
                T2K_WARN("sway: guard failed to restore seat config");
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
    T2K_INFO("touch_mode=%s", mode == T2K_TOUCHSCREEN ? "touchscreen" : "touchpad");
    t2k_config_free(&cfg);
    struct t2k_probe_result pr;
    t2k_probe_all(&pr, opts->test_touchscreen);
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
        inner.sway_touch_passthrough = (sway.is_sway && mode == T2K_TOUCHSCREEN);
        pid_t guard_pid = -1;
        int guard_w = -1;
        if (sway.modified)
            guard_pid = spawn_sway_guard(sway.sock_path, &guard_w);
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
    if (backend == T2K_BACKEND_NESTED_GAMESCOPE)
        return run_nested_gamescope(opts, &pr);
    if (backend == T2K_BACKEND_NESTED_LABWC) {
        struct t2k_run_opts nested = *opts;
        nested.touch_mode = (int)mode;
        return run_nested_labwc(&nested);
    }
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
    printf("gamescope.installed=%d\n", pr.gamescope_installed ? 1 : 0);
    printf("gamescope.version=%s\n", pr.gamescope_version);
    printf("gamescope.meets_min_3_17=%d\n", pr.gamescope_meets_min ? 1 : 0);
    printf("labwc.installed=%d\n", pr.labwc_installed ? 1 : 0);
    printf("labwc.version=%s\n", pr.labwc_version);
    printf("output.logical=%dx%d\n", pr.outer_w, pr.outer_h);
    printf("output.native=%dx%d\n", pr.outer_mode_w, pr.outer_mode_h);
    printf("output.scale=%d\n", pr.outer_scale > 0 ? pr.outer_scale : 1);
    printf("backend.auto=%s\n", t2k_backend_name(sel));
    if (reason[0]) printf("backend.reason=%s\n", reason);
    /* The overlay uses Wayland wl_touch inside the overlay surface (no evdev grab), so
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
    printf("layout.touch_mode=%s\n", cfg.touch_mode == T2K_TOUCHSCREEN ? "touchscreen" : "touchpad");
    printf("layout.controllers=%d\n", cfg.n_controllers);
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
