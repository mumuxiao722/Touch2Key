/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "session.h"
#include "config.h"
#include "input.h"
#include "output.h"
#include "overlay.h"
#include "probe.h"
#include "state.h"
#include "util.h"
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

/* ---------------- input thread ---------------- */
struct input_ctx {
    struct t2k_input engine;
    int ts_fd;
    int timerfd;
    int wake_fd;
    int notify_fd;
    atomic_int running;
    atomic_int fatal;
    char fatal_reason[160];
    pthread_t thread;
    bool thread_started;
};

static void input_notify(void *ud)
{
    struct input_ctx *ctx = ud;
    uint64_t one = 1;
    ssize_t n = write(ctx->notify_fd, &one, sizeof(one));
    (void)n;
}

static void arm_timer(int timerfd, uint64_t now_ms, uint64_t next_ms)
{
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    if (next_ms > 0) {
        uint64_t delta = next_ms > now_ms ? next_ms - now_ms : 0;
        if (delta < 1) delta = 1;
        its.it_value.tv_sec = (time_t)(delta / 1000);
        its.it_value.tv_nsec = (long)((delta % 1000) * 1000000ull);
    }
    timerfd_settime(timerfd, 0, &its, NULL);
}

static void *input_thread_main(void *arg)
{
    struct input_ctx *ctx = arg;
    struct pollfd pfds[3];
    while (atomic_load(&ctx->running)) {
        uint64_t now = t2k_mono_ms();
        uint64_t next = t2k_input_tick(&ctx->engine, now);
        arm_timer(ctx->timerfd, now, next);
        int timeout = 100;
        if (next > 0) {
            uint64_t d = next > now ? next - now : 1;
            if (d < (uint64_t)timeout) timeout = (int)d;
            if (timeout < 1) timeout = 1;
        }
        pfds[0].fd = ctx->ts_fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = ctx->timerfd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        pfds[2].fd = ctx->wake_fd;
        pfds[2].events = POLLIN;
        pfds[2].revents = 0;
        int pr = poll(pfds, 3, timeout);
        if (pr < 0) {
            if (errno == EINTR) continue;
            snprintf(ctx->fatal_reason, sizeof(ctx->fatal_reason), "poll failed: %s", strerror(errno));
            atomic_store(&ctx->fatal, 1);
            break;
        }
        if (pfds[2].revents & POLLIN) {
            uint64_t v;
            while (read(ctx->wake_fd, &v, sizeof(v)) > 0) {}
            if (!atomic_load(&ctx->running)) break;
        }
        if (pfds[1].revents & POLLIN) {
            uint64_t v;
            while (read(ctx->timerfd, &v, sizeof(v)) > 0) {}
            t2k_input_tick(&ctx->engine, t2k_mono_ms());
        }
        if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            snprintf(ctx->fatal_reason, sizeof(ctx->fatal_reason), "touchscreen device error/hangup");
            atomic_store(&ctx->fatal, 1);
            break;
        }
        if (pfds[0].revents & POLLIN) {
            struct input_event evs[64];
            for (;;) {
                ssize_t n = read(ctx->ts_fd, evs, sizeof(evs));
                if (n > 0) {
                    size_t count = (size_t)n / sizeof(struct input_event);
                    for (size_t i = 0; i < count; i++)
                        t2k_input_handle_event(&ctx->engine, &evs[i], t2k_mono_ms());
                    if (count > 0) continue;
                    break;
                }
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                if (n == 0) {
                    snprintf(ctx->fatal_reason, sizeof(ctx->fatal_reason), "touchscreen EOF");
                } else {
                    snprintf(ctx->fatal_reason, sizeof(ctx->fatal_reason), "touchscreen read: %s", strerror(errno));
                }
                atomic_store(&ctx->fatal, 1);
                break;
            }
            if (atomic_load(&ctx->fatal)) break;
        }
    }
    t2k_input_release_all(&ctx->engine);
    input_notify(ctx);
    return NULL;
}

/* ---------------- inner session ---------------- */
struct inner_runtime {
    struct t2k_config cfg;
    struct t2k_state state;
    struct t2k_worker worker;
    struct t2k_outputs outputs;
    struct t2k_overlay overlay;
    struct input_ctx input;
    int ts_fd;
    pid_t game_pid;
    atomic_int exit_requested;
    char exit_reason[128];
};

static void request_exit_cb(void *ud)
{
    struct inner_runtime *rt = ud;
    atomic_store(&rt->exit_requested, 1);
    snprintf(rt->exit_reason, sizeof(rt->exit_reason), "exit input button");
    struct input_ctx *ic = &rt->input;
    uint64_t one = 1;
    ssize_t n = write(ic->notify_fd, &one, sizeof(one));
    (void)n;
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
        /* eval in this process group; a TERM from parent-death kills the
         * whole group (including grandchildren of pipelines/launchers). */
        execl("/bin/sh", "sh", "-c",
              "trap 'kill -KILL -- -$$ 2>/dev/null; exit 137' TERM HUP INT; "
              "eval \"$T2K_GAME_CMD\" & child=$!; wait \"$child\"",
              (char *)NULL);
        _exit(127);
    }
    rt->game_pid = pid;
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

static int run_inner(struct t2k_run_opts opts, bool inside_process)
{
    (void)inside_process;
    struct inner_runtime *rt = calloc(1, sizeof(*rt));
    if (!rt) return 1;
    rt->ts_fd = -1;
    rt->game_pid = -1;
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
    t2k_state_init(&rt->state, &rt->cfg);

    bool started_worker = false, opened_outputs = false, started_overlay = false;
    bool grabbed = false, started_thread = false;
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

    /* 3. read-only overlay (requires zwlr_layer_shell_v1; no fallback) */
    int ovrc = t2k_overlay_start(&rt->overlay, &rt->cfg, &rt->state);
    if (ovrc != 0) {
        T2K_ERR("overlay start failed rc=%d", ovrc);
        snprintf(exit_reason, sizeof(exit_reason), "overlay unavailable");
        goto cleanup;
    }
    started_overlay = true;

    /* 4. touchscreen discovery + exclusive grab */
    struct t2k_touchscreen_info tsi;
    if (t2k_probe_touchscreen(&tsi, opts.test_touchscreen) < 0) {
        T2K_ERR("touchscreen probe failed: %s", tsi.error[0] ? tsi.error : "unknown");
        snprintf(exit_reason, sizeof(exit_reason), "touchscreen unavailable");
        goto cleanup;
    }
    rt->ts_fd = open(tsi.devnode, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (rt->ts_fd < 0) {
        T2K_ERR("open touchscreen %s failed: %s", tsi.devnode, strerror(errno));
        snprintf(exit_reason, sizeof(exit_reason), "touchscreen open failed");
        goto cleanup;
    }
    int one = 1;
    if (ioctl(rt->ts_fd, EVIOCGRAB, one) < 0) {
        T2K_ERR("EVIOCGRAB %s failed: %s", tsi.devnode, strerror(errno));
        snprintf(exit_reason, sizeof(exit_reason), "touchscreen grab failed");
        goto cleanup;
    }
    grabbed = true;
    T2K_INFO("touchscreen grabbed %s protocol_b=1 x=%d..%d y=%d..%d slots=%d",
             tsi.devnode, tsi.abs_min_x, tsi.abs_max_x, tsi.abs_min_y, tsi.abs_max_y, tsi.slot_count);
    printf("TOUCHSCREEN_GRABBED node=%s\n", tsi.devnode);
    fflush(stdout);

    /* 5. input engine + event thread */
    t2k_input_init(&rt->input.engine, &rt->cfg, &rt->state, &rt->outputs, &rt->worker);
    t2k_input_set_absinfo(&rt->input.engine, tsi.abs_min_x, tsi.abs_max_x,
                          tsi.abs_min_y, tsi.abs_max_y);
    t2k_input_set_exit_cb(&rt->input.engine, request_exit_cb, rt);
    t2k_input_set_notify(&rt->input.engine, input_notify, &rt->input);
    rt->input.ts_fd = rt->ts_fd;
    rt->input.timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    rt->input.wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    rt->input.notify_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (rt->input.timerfd < 0 || rt->input.wake_fd < 0 || rt->input.notify_fd < 0) {
        T2K_ERR("timerfd/eventfd creation failed: %s", strerror(errno));
        snprintf(exit_reason, sizeof(exit_reason), "eventfd failed");
        goto cleanup;
    }
    atomic_init(&rt->input.running, 1);
    atomic_init(&rt->input.fatal, 0);
    if (pthread_create(&rt->input.thread, NULL, input_thread_main, &rt->input) != 0) {
        T2K_ERR("pthread_create input failed");
        snprintf(exit_reason, sizeof(exit_reason), "input thread failed");
        goto cleanup;
    }
    started_thread = true;

    /* 6. launch game after devices, overlay and input grab are ready */
    if (opts.game_cmd && *opts.game_cmd) spawn_game(rt, opts.game_cmd);

    printf("SESSION_READY backend_inside=1 overlay=%dx%d touchscreen=%s\n",
           rt->overlay.width, rt->overlay.height, tsi.devnode);
    fflush(stdout);
    T2K_INFO("session ready (inputs, overlay, touchscreen grabbed)");
    rc = 0;

    /* 7. main event loop: overlay Wayland + input notify + child exit + signals */
    for (;;) {
        if (g_signal) {
            snprintf(exit_reason, sizeof(exit_reason), "signal %d", (int)g_signal);
            break;
        }
        if (atomic_load(&rt->exit_requested)) {
            snprintf(exit_reason, sizeof(exit_reason), "%s", rt->exit_reason[0] ? rt->exit_reason : "exit requested");
            break;
        }
        if (atomic_load(&rt->input.fatal)) {
            T2K_ERR("input thread fatal: %s", rt->input.fatal_reason);
            snprintf(exit_reason, sizeof(exit_reason), "input device error");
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
        wlfd = t2k_overlay_prepare_poll(&rt->overlay);
        if (wlfd < 0) {
            snprintf(exit_reason, sizeof(exit_reason), "compositor disconnected");
            break;
        }
        struct pollfd pfds[2];
        pfds[0].fd = wlfd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = rt->input.notify_fd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        int pr = poll(pfds, 2, 100);
        if (pr < 0 && errno != EINTR) {
            snprintf(exit_reason, sizeof(exit_reason), "poll error");
            break;
        }
        bool wl_readable = (pr > 0) && ((pfds[0].revents & POLLIN) != 0);
        if (t2k_overlay_poll_result(&rt->overlay, wl_readable) < 0) {
            snprintf(exit_reason, sizeof(exit_reason), "compositor disconnected");
            break;
        }
        if (pr > 0 && (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL))) {
            snprintf(exit_reason, sizeof(exit_reason), "compositor disconnected");
            break;
        }
        if (pr > 0 && (pfds[1].revents & POLLIN)) {
            uint64_t v;
            while (read(rt->input.notify_fd, &v, sizeof(v)) > 0) {}
            t2k_overlay_redraw(&rt->overlay);
        }
        if (rt->overlay.closed || rt->overlay.failed) {
            snprintf(exit_reason, sizeof(exit_reason), "overlay closed");
            break;
        }
        if (t2k_overlay_has_pending(&rt->overlay)) t2k_overlay_redraw(&rt->overlay);
    }

cleanup:
    if (g_signal && exit_reason[0] && strcmp(exit_reason, "normal") == 0)
        snprintf(exit_reason, sizeof(exit_reason), "signal %d", (int)g_signal);
    T2K_INFO("cleaning up: reason=%s", exit_reason);
    atomic_store(&rt->exit_requested, 1);
    if (started_thread) {
        atomic_store(&rt->input.running, 0);
        uint64_t onew = 1;
        ssize_t n = write(rt->input.wake_fd, &onew, sizeof(onew));
        (void)n;
        pthread_join(rt->input.thread, NULL);
        started_thread = false;
    }
    stop_game(rt);
    if (grabbed && rt->ts_fd >= 0) {
        int zero = 0;
        if (ioctl(rt->ts_fd, EVIOCGRAB, zero) < 0) {
            T2K_WARN("EVIOCGRAB release failed: %s", strerror(errno));
            rc = 2;
        }
        grabbed = false;
    }
    if (rt->ts_fd >= 0) {
        close(rt->ts_fd);
        rt->ts_fd = -1;
    }
    if (started_overlay || rt->overlay.started) t2k_overlay_destroy(&rt->overlay);
    if (started_thread || rt->input.wake_fd > 0) {
        /* input thread exited before cleanup; release any remaining outputs */
        t2k_outputs_release_all(&rt->outputs);
    }
    if (opened_outputs) t2k_outputs_close(&rt->outputs);
    if (started_worker) t2k_worker_stop(&rt->worker);
    if (rt->input.timerfd > 0) close(rt->input.timerfd);
    if (rt->input.wake_fd > 0) close(rt->input.wake_fd);
    if (rt->input.notify_fd > 0) close(rt->input.notify_fd);
    t2k_state_destroy(&rt->state);
    t2k_config_free(&rt->cfg);
    bool clean = (rt->game_pid <= 0) && !grabbed && rt->ts_fd < 0 && !t2k_pid_alive(rt->worker.pid) &&
                 rt->outputs.kbd_fd < 0 && rt->outputs.pad_fd < 0;
    if (rc == 0) rc = 0;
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
    if (opts->test_touchscreen && *opts->test_touchscreen) {
        argv[n++] = (char *)"--test-touchscreen";
        argv[n++] = (char *)opts->test_touchscreen;
    }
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
    if (opts->test_touchscreen && *opts->test_touchscreen) {
        heap_inner[hn++] = strdup("--test-touchscreen");
        heap_inner[hn++] = strdup(opts->test_touchscreen);
    }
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

static int run_nested_sway(const struct t2k_run_opts *opts)
{
    char *self = read_self_exe();
    char conf[512], logpath[512], sockname[128] = "";
    snprintf(conf, sizeof(conf), "%s/touch2key-sway-%d.conf", runtime_dir(), (int)getpid());
    snprintf(logpath, sizeof(logpath), "%s/touch2key-session-sway-%d.log", runtime_dir(), (int)getpid());
    FILE *cf = fopen(conf, "w");
    if (!cf) {
        T2K_ERR("cannot create sway config: %s", strerror(errno));
        free(self);
        return 1;
    }
    fprintf(cf, "output * bg #000000 solid_color\n");
    fclose(cf);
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
    pid_t pid = fork();
    if (pid < 0) {
        T2K_ERR("fork sway failed: %s", strerror(errno));
        free(self);
        return 1;
    }
    if (pid == 0) {
        t2k_child_setup();
        setenv("WLR_BACKENDS", "wayland", 1);
        setenv("WLR_RENDERER", "pixman", 1);
        setenv("WLR_LIBINPUT_NO_DEVICES", "1", 1);
        int logfd = open(logpath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (logfd >= 0) {
            dup2(logfd, STDOUT_FILENO);
            dup2(logfd, STDERR_FILENO);
            close(logfd);
        }
        execlp("sway", "sway", "-c", conf, (char *)NULL);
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
        T2K_ERR("nested sway did not create an inner Wayland socket (log=%s)", logpath);
        terminate_child_tree(pid);
        unlink(conf);
        free(self);
        return 1;
    }
    T2K_INFO("nested sway started pid=%d inner_display=%s log=%s", (int)pid, sockname, logpath);
    char *iargv[20];
    int iargc = 0;
    build_inner_argv(opts, self, iargv, &iargc, 20);
    pid_t inner = fork();
    if (inner < 0) {
        T2K_ERR("fork inner failed: %s", strerror(errno));
        terminate_child_tree(pid);
        unlink(conf);
        free(self);
        return 1;
    }
    if (inner == 0) {
        t2k_child_setup();
        setenv("WAYLAND_DISPLAY", sockname, 1);
        unsetenv("DISPLAY");
        int logfd = open(logpath, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (logfd >= 0) {
            dup2(logfd, STDOUT_FILENO);
            dup2(logfd, STDERR_FILENO);
            close(logfd);
        }
        execv(self, iargv);
        _exit(127);
    }
    int st = 0;
    for (;;) {
        if (g_signal) {
            terminate_child_tree(inner);
            terminate_child_tree(pid);
            unlink(conf);
            free(self);
            return 0;
        }
        int ist = 0;
        pid_t r = waitpid(inner, &ist, WNOHANG);
        if (r == inner) {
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
    unlink(conf);
    free(self);
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return 1;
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
        struct t2k_run_opts inner = *opts;
        inner.inside = true;
        return run_inner(inner, false);
    }
    if (backend == T2K_BACKEND_NESTED_GAMESCOPE)
        return run_nested_gamescope(opts, &pr);
    if (backend == T2K_BACKEND_NESTED_SWAY)
        return run_nested_sway(opts);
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
    printf("gamescope.installed=%d\n", pr.gamescope_installed ? 1 : 0);
    printf("gamescope.version=%s\n", pr.gamescope_version);
    printf("gamescope.meets_min_3_17=%d\n", pr.gamescope_meets_min ? 1 : 0);
    printf("sway.installed=%d\n", pr.sway_installed ? 1 : 0);
    printf("sway.version=%s\n", pr.sway_version);
    printf("output.logical=%dx%d\n", pr.outer_w, pr.outer_h);
    printf("backend.auto=%s\n", t2k_backend_name(sel));
    if (reason[0]) printf("backend.reason=%s\n", reason);
    bool core_ok = pr.ts.found && pr.ts.accessible && pr.ts.protocol_b &&
                   pr.uinput_available && sel != T2K_BACKEND_UNAVAILABLE;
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
