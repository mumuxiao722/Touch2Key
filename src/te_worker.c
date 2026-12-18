/*
 * touch2key TouchpadEmulator controlled worker.
 *
 * Forked from TouchpadEmulator.c (Adam Honse / CalcProgrammer1,
 * SPDX-License-Identifier: GPL-2.0-or-later). Changes for touch2key:
 *   - runs as a controlled worker receiving touchpad-region slot events over
 *     a Unix socket from the main process instead of opening/grabbing any
 *     real input device;
 *   - removed device discovery, volume-key handling, desktop keyboard, DBus
 *     OSK toggling, virtual button device and accelerometer rotation thread;
 *   - keeps the touchpad gesture state machine, tap/drag timers, two-finger
 *     right click / scroll, relative mouse output and the single virtual
 *     mouse uinput device;
 *   - accepts config updates (rotation/area max) and explicit mouse button
 *     commands; releases all held mouse buttons on shutdown;
 *   - exits when parent dies or IPC peer closes, disarms pending timers
 *     on shutdown so no mouse event is emitted after device destruction.
 *
 * License: GPL-2.0-or-later (see LICENSE.GPL-2.0 and LICENSE).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "te_ipc.h"

#define ABS_SLIDER 34

int rotation = 0;
int virtual_mouse_fd = 0;
int touchpad_enable = 0;
int dragging = 0;
int check_for_dragging = 0;
static int held_buttons = 0;

static int timer_ready = 0;
static timer_t drag_timer;
static struct itimerspec itime_start, itime_stop;
static struct input_absinfo max_x, max_y;

static void set_event_time(struct input_event *ie)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    ie->input_event_sec = tv.tv_sec;
    ie->input_event_usec = tv.tv_usec;
}

static void emit(int fd, int type, int code, int val)
{
    struct input_event ie;
    memset(&ie, 0, sizeof(ie));
    ie.type = type;
    ie.code = code;
    ie.value = val;
    if (fd > 0) {
        ssize_t n = write(fd, &ie, sizeof(ie));
        (void)n;
    }
}

static void open_virtual_mouse(void)
{
    if (virtual_mouse_fd != 0) return;
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { perror("te_worker: open /dev/uinput"); return; }
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_KEYBIT, BTN_LEFT);
    ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT);
    ioctl(fd, UI_SET_KEYBIT, BTN_MIDDLE);
    ioctl(fd, UI_SET_EVBIT, EV_REL);
    ioctl(fd, UI_SET_RELBIT, REL_X);
    ioctl(fd, UI_SET_RELBIT, REL_Y);
    ioctl(fd, UI_SET_RELBIT, REL_WHEEL);
    /* preserve upstream TouchpadEmulator mouse property */
    ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    usetup.id.bustype = BUS_USB;
    usetup.id.vendor = 0x1234;
    usetup.id.product = 0x5678;
    strcpy(usetup.name, "Touchpad Emulator");
    ioctl(fd, UI_DEV_SETUP, &usetup);
    if (ioctl(fd, UI_DEV_CREATE) < 0)
        perror("te_worker: UI_DEV_CREATE");
    virtual_mouse_fd = fd;
}

static void close_virtual_mouse(void)
{
    if (virtual_mouse_fd <= 0) return;
    ioctl(virtual_mouse_fd, UI_DEV_DESTROY);
    close(virtual_mouse_fd);
    virtual_mouse_fd = 0;
}

static void disable_touchpad(void)
{
    if (timer_ready) {
        struct itimerspec zero;
        memset(&zero, 0, sizeof(zero));
        timer_settime(drag_timer, 0, &zero, NULL);
        timer_ready = 0;
    }
    if (touchpad_enable) {
        /* release any held mouse button before closing */
        if (dragging) {
            emit(virtual_mouse_fd, EV_KEY, BTN_LEFT, 0);
            emit(virtual_mouse_fd, EV_SYN, SYN_REPORT, 0);
            dragging = 0;
        }
        for (int b = BTN_LEFT; b <= BTN_MIDDLE; b++) {
            if (held_buttons & (1 << (b - BTN_LEFT))) {
                emit(virtual_mouse_fd, EV_KEY, b, 0);
                emit(virtual_mouse_fd, EV_SYN, SYN_REPORT, 0);
            }
        }
        held_buttons = 0;
        close_virtual_mouse();
    }
    touchpad_enable = 0;
}

static void enable_touchpad(void)
{
    if (!touchpad_enable)
        open_virtual_mouse();
    touchpad_enable = 1;
}

static void drag_timeout(union sigval val)
{
    (void)val;
    if (check_for_dragging) {
        dragging = 1;
        check_for_dragging = 0;
        emit(virtual_mouse_fd, EV_KEY, BTN_LEFT, 1);
        emit(virtual_mouse_fd, EV_SYN, SYN_REPORT, 0);
    }
}

/* ---- retained TouchpadEmulator gesture state machine ---- */
static int touch_active = 0;
static int fingers = 0;
static int active_mt_slot = 0;
static int check_for_click = 0;
static int check_for_tap_drag = 0;
static int init_prev_x = 0, init_prev_y = 0;
static int init_prev_wheel_x = 0, init_prev_wheel_y = 0;
static int prev_x = 0, prev_y = 0, prev_wheel_x = 0, prev_wheel_y = 0;
static struct timeval time_active, time_release, two_finger_time_active;

static void te_process_event(struct input_event touchscreen_event)
{
    if (!touchpad_enable) { fingers = 0; return; }

    if (touchscreen_event.type == EV_KEY && touchscreen_event.value == 1 && touchscreen_event.code == BTN_TOUCH) {
        touch_active = 1;
        struct timeval cur_time;
        cur_time.tv_sec = touchscreen_event.input_event_sec;
        cur_time.tv_usec = touchscreen_event.input_event_usec;
        time_active = cur_time;
        struct timeval ret_time;
        timersub(&cur_time, &time_release, &ret_time);
        if (check_for_tap_drag && ret_time.tv_sec == 0 && ret_time.tv_usec < 150000) {
            dragging = 1;
            check_for_tap_drag = 0;
            emit(virtual_mouse_fd, EV_KEY, BTN_LEFT, 1);
            emit(virtual_mouse_fd, EV_SYN, SYN_REPORT, 0);
        } else if (fingers <= 1) {
            check_for_dragging = 1;
            if (timer_ready) timer_settime(drag_timer, 0, &itime_start, NULL);
        }
        init_prev_x = 1;
        init_prev_y = 1;
        check_for_click = 1;
        check_for_tap_drag = 1;
    }

    if (touchscreen_event.type == EV_KEY && touchscreen_event.value == 0 && touchscreen_event.code == BTN_TOUCH) {
        touch_active = 0;
        struct timeval cur_time;
        cur_time.tv_sec = touchscreen_event.input_event_sec;
        cur_time.tv_usec = touchscreen_event.input_event_usec;
        time_release = cur_time;
        struct timeval ret_time;
        timersub(&cur_time, &time_active, &ret_time);
        if (check_for_click == 1 && ret_time.tv_sec == 0 && ret_time.tv_usec < 150000) {
            check_for_click = 0;
            emit(virtual_mouse_fd, EV_KEY, BTN_LEFT, 1);
            emit(virtual_mouse_fd, EV_SYN, SYN_REPORT, 0);
            emit(virtual_mouse_fd, EV_KEY, BTN_LEFT, 0);
        }
        if (dragging) {
            emit(virtual_mouse_fd, EV_KEY, BTN_LEFT, 0);
            dragging = 0;
        }
        check_for_dragging = 0;
        if (timer_ready) timer_settime(drag_timer, 0, &itime_stop, NULL);
    }

    if (touchscreen_event.type == EV_ABS && touchscreen_event.code == ABS_MT_TRACKING_ID && touchscreen_event.value >= 0) {
        fingers++;
        if (fingers > 1) {
            check_for_dragging = 0;
            if (timer_ready) timer_settime(drag_timer, 0, &itime_stop, NULL);
            check_for_click = 0;
            check_for_tap_drag = 0;
        }
        if (fingers == 2) {
            two_finger_time_active.tv_sec = touchscreen_event.input_event_sec;
            two_finger_time_active.tv_usec = touchscreen_event.input_event_usec;
            init_prev_wheel_x = 1;
            init_prev_wheel_y = 1;
        }
    }

    if (touchscreen_event.type == EV_ABS && touchscreen_event.code == ABS_MT_TRACKING_ID && touchscreen_event.value == -1) {
        if (fingers == 2) {
            struct timeval cur_time;
            cur_time.tv_sec = touchscreen_event.input_event_sec;
            cur_time.tv_usec = touchscreen_event.input_event_usec;
            struct timeval ret_time;
            timersub(&cur_time, &two_finger_time_active, &ret_time);
            if (ret_time.tv_sec == 0 && ret_time.tv_usec < 150000) {
                emit(virtual_mouse_fd, EV_KEY, BTN_RIGHT, 1);
                emit(virtual_mouse_fd, EV_SYN, SYN_REPORT, 0);
                emit(virtual_mouse_fd, EV_KEY, BTN_RIGHT, 0);
            }
            init_prev_x = 1;
            init_prev_y = 1;
        }
        check_for_dragging = 0;
        if (timer_ready) timer_settime(drag_timer, 0, &itime_stop, NULL);
        if (fingers > 1) {
            check_for_click = 0;
            check_for_tap_drag = 0;
        }
        fingers--;
        if (fingers < 0) fingers = 0;
    }

    if (touchscreen_event.type == EV_ABS && (touchscreen_event.code == ABS_X || touchscreen_event.code == ABS_MT_POSITION_X)) {
        if (!(active_mt_slot > 0 && touchscreen_event.code == ABS_MT_POSITION_X)) {
            if (touch_active && (!init_prev_x && touchscreen_event.value != prev_x)) {
                check_for_dragging = 0;
                if (timer_ready) timer_settime(drag_timer, 0, &itime_stop, NULL);
                check_for_click = 0;
                check_for_tap_drag = 0;
            }
            if (rotation == 90 || rotation == 180)
                touchscreen_event.value = max_x.maximum - touchscreen_event.value;
            if (touch_active) {
                if (fingers == 1) {
                    if (!init_prev_x) {
                        if (rotation == 0 || rotation == 180)
                            emit(virtual_mouse_fd, EV_REL, REL_X, touchscreen_event.value - prev_x);
                        else if (rotation == 90 || rotation == 270)
                            emit(virtual_mouse_fd, EV_REL, REL_Y, touchscreen_event.value - prev_x);
                    }
                    prev_x = touchscreen_event.value;
                    init_prev_x = 0;
                } else if (fingers == 2) {
                    if (init_prev_wheel_x) {
                        prev_wheel_x = touchscreen_event.value;
                        init_prev_wheel_x = 0;
                    } else if (rotation == 90 || rotation == 270) {
                        int accumulator_wheel_x = touchscreen_event.value;
                        if (abs(accumulator_wheel_x - prev_wheel_x) > 15) {
                            emit(virtual_mouse_fd, EV_REL, REL_WHEEL, (accumulator_wheel_x - prev_wheel_x) / 10);
                            prev_wheel_x = accumulator_wheel_x;
                        }
                    }
                }
            }
        }
    }

    if (touchscreen_event.type == EV_ABS && (touchscreen_event.code == ABS_Y || touchscreen_event.code == ABS_MT_POSITION_Y)) {
        if (!(active_mt_slot > 0 && touchscreen_event.code == ABS_MT_POSITION_Y)) {
            if (touch_active && (!init_prev_y && touchscreen_event.value != prev_y)) {
                check_for_dragging = 0;
                if (timer_ready) timer_settime(drag_timer, 0, &itime_stop, NULL);
                check_for_click = 0;
                check_for_tap_drag = 0;
            }
            if (rotation == 180 || rotation == 270)
                touchscreen_event.value = max_y.maximum - touchscreen_event.value;
            if (touch_active) {
                if (fingers == 1) {
                    if (!init_prev_y) {
                        if (rotation == 0 || rotation == 180)
                            emit(virtual_mouse_fd, EV_REL, REL_Y, touchscreen_event.value - prev_y);
                        else if (rotation == 90 || rotation == 270)
                            emit(virtual_mouse_fd, EV_REL, REL_X, touchscreen_event.value - prev_y);
                    }
                    prev_y = touchscreen_event.value;
                    init_prev_y = 0;
                } else if (fingers == 2) {
                    if (init_prev_wheel_y) {
                        prev_wheel_y = touchscreen_event.value;
                        init_prev_wheel_y = 0;
                    } else if (rotation == 0 || rotation == 180) {
                        int accumulator_wheel_y = touchscreen_event.value;
                        if (abs(accumulator_wheel_y - prev_wheel_y) > 15) {
                            emit(virtual_mouse_fd, EV_REL, REL_WHEEL, (accumulator_wheel_y - prev_wheel_y) / 10);
                            prev_wheel_y = accumulator_wheel_y;
                        }
                    }
                }
            }
        }
    }

    if (touchscreen_event.type == EV_SYN && touchscreen_event.code == SYN_REPORT)
        emit(virtual_mouse_fd, EV_SYN, SYN_REPORT, 0);

    if (touchscreen_event.type == EV_ABS && touchscreen_event.code == ABS_MT_SLOT)
        active_mt_slot = touchscreen_event.value;
}

/* ---- slot mapping + IPC feeding ---- */
struct in_slot {
    int active;
    int local;      /* local slot index 0..N-1 fed to TE */
    int x, y;
    int last_x, last_y;
    int moved;
    int tracking_id;
    int down_pending;
    int up_pending;
};
static struct in_slot in_slots[16];
static int local_to_in[16];
static int next_tid = 1;

static struct input_event make_ev(int type, int code, int value)
{
    struct input_event ie;
    memset(&ie, 0, sizeof(ie));
    ie.type = type;
    ie.code = code;
    ie.value = value;
    set_event_time(&ie);
    return ie;
}
static void feed_and_sync(int type, int code, int value)
{
    struct input_event ie = make_ev(type, code, value);
    te_process_event(ie);
}

static void worker_handle_msg(const struct te_msg *m)
{
    if (m->magic != TE_IPC_MAGIC) return;
    switch (m->type) {
    case TE_MSG_CONFIG:
        rotation = m->rotation;
        max_x.maximum = m->max_x;
        max_y.maximum = m->max_y;
        fprintf(stderr, "te_worker: config rotation=%d max_x=%d max_y=%d\n", rotation, max_x.maximum, max_y.maximum);
        break;
    case TE_MSG_SLOT_DOWN: {
        if (m->slot < 0 || m->slot >= 16) break;
        struct in_slot *s = &in_slots[m->slot];
        if (s->active) break;
        int local = -1;
        for (int i = 0; i < 16; i++) if (local_to_in[i] < 0) { local = i; break; }
        if (local < 0) break;
        s->active = 1;
        s->local = local;
        s->x = s->last_x = m->x;
        s->y = s->last_y = m->y;
        s->moved = 0;
        s->tracking_id = next_tid++;
        s->down_pending = 1;
        s->up_pending = 0;
        local_to_in[local] = m->slot;
        break;
    }
    case TE_MSG_SLOT_MOVE: {
        if (m->slot < 0 || m->slot >= 16) break;
        struct in_slot *s = &in_slots[m->slot];
        if (!s->active) break;
        s->x = m->x; s->y = m->y;
        s->moved = 1;
        break;
    }
    case TE_MSG_SLOT_UP:
    case TE_MSG_SLOT_CANCEL: {
        if (m->slot < 0 || m->slot >= 16) break;
        struct in_slot *s = &in_slots[m->slot];
        if (!s->active) break;
        s->up_pending = 1;
        break;
    }
    case TE_MSG_MOUSE_BUTTON: {
        int btn = m->x;
        if (btn != BTN_LEFT && btn != BTN_RIGHT && btn != BTN_MIDDLE) break;
        int bit = 1 << (btn - BTN_LEFT);
        if (m->value) held_buttons |= bit; else held_buttons &= ~bit;
        emit(virtual_mouse_fd, EV_KEY, btn, m->value ? 1 : 0);
        emit(virtual_mouse_fd, EV_SYN, SYN_REPORT, 0);
        break;
    }
    case TE_MSG_SHUTDOWN:
        /* handled in main loop */
        break;
    }

    /* Flush state changes to TE in deterministic order: first releases,
       then downs, then moves. This keeps finger count sensible when a slot
       goes up and another goes down in the same batch. */
    int sent_up_touch = 0;
    for (int p = 0; p < 16; p++) {
        struct in_slot *s = &in_slots[p];
        if (!s->active || !s->up_pending) continue;
        /* release: tracking id -1, then BTN_TOUCH 0 when last finger */
        feed_and_sync(EV_ABS, ABS_MT_SLOT, s->local);
        feed_and_sync(EV_ABS, ABS_MT_TRACKING_ID, -1);
        int remaining = 0;
        for (int q = 0; q < 16; q++)
            if (in_slots[q].active && !in_slots[q].up_pending) remaining++;
        if (remaining == 0 && !sent_up_touch) {
            feed_and_sync(EV_KEY, BTN_TOUCH, 0);
            sent_up_touch = 1;
        }
        feed_and_sync(EV_SYN, SYN_REPORT, 0);
        local_to_in[s->local] = -1;
        s->active = 0;
        s->up_pending = 0;
        s->down_pending = 0;
    }
    int sent_down_touch = 0;
    for (int p = 0; p < 16; p++) {
        struct in_slot *s = &in_slots[p];
        if (!s->active || !s->down_pending) continue;
        int any_before = 0;
        for (int q = 0; q < 16; q++)
            if (in_slots[q].active && !in_slots[q].down_pending) any_before++;
        if (any_before == 0 && !sent_down_touch) {
            feed_and_sync(EV_KEY, BTN_TOUCH, 1);
            sent_down_touch = 1;
        }
        feed_and_sync(EV_ABS, ABS_MT_SLOT, s->local);
        feed_and_sync(EV_ABS, ABS_MT_TRACKING_ID, s->tracking_id);
        feed_and_sync(EV_ABS, ABS_MT_POSITION_X, s->x);
        feed_and_sync(EV_ABS, ABS_MT_POSITION_Y, s->y);
        feed_and_sync(EV_SYN, SYN_REPORT, 0);
        s->down_pending = 0;
        s->last_x = s->x;
        s->last_y = s->y;
        s->moved = 0;
    }
    for (int p = 0; p < 16; p++) {
        struct in_slot *s = &in_slots[p];
        if (!s->active || !s->moved) continue;
        if (s->x != s->last_x || s->y != s->last_y) {
            feed_and_sync(EV_ABS, ABS_MT_SLOT, s->local);
            feed_and_sync(EV_ABS, ABS_MT_POSITION_X, s->x);
            feed_and_sync(EV_ABS, ABS_MT_POSITION_Y, s->y);
            feed_and_sync(EV_SYN, SYN_REPORT, 0);
            s->last_x = s->x;
            s->last_y = s->y;
        }
        s->moved = 0;
    }
}

static volatile sig_atomic_t running = 1;
static void on_signal(int sig) { (void)sig; running = 0; }

int main(int argc, char **argv)
{
    const char *sock_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) sock_path = argv[++i];
    }
    if (!sock_path) {
        fprintf(stderr, "usage: te_worker --socket <path>\n");
        return 2;
    }
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1) return 1;
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    for (int i = 0; i < 16; i++) local_to_in[i] = -1;
    memset(&max_x, 0, sizeof(max_x));
    memset(&max_y, 0, sizeof(max_y));
    max_x.maximum = 1000; max_y.maximum = 1000;

    /* hold-to-drag timer, as in upstream TouchpadEmulator */
    struct sigevent ev;
    memset(&ev, 0, sizeof(ev));
    ev.sigev_notify = SIGEV_THREAD;
    ev.sigev_notify_function = &drag_timeout;
    if (timer_create(CLOCK_MONOTONIC, &ev, &drag_timer) == 0) {
        timer_ready = 1;
        itime_start.it_value.tv_sec = 1;
        itime_start.it_value.tv_nsec = 0;
        itime_start.it_interval.tv_sec = 0;
        itime_start.it_interval.tv_nsec = 0;
        memset(&itime_stop, 0, sizeof(itime_stop));
    }

    unlink(sock_path);
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) { perror("socket"); return 1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) { fprintf(stderr, "socket path too long\n"); return 1; }
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); return 1; }
    if (listen(srv, 1) < 0) { perror("listen"); return 1; }

    enable_touchpad();
    if (virtual_mouse_fd <= 0) { fprintf(stderr, "te_worker: failed to open virtual mouse\n"); return 1; }
    printf("WORKER_READY socket=%s\n", sock_path);
    fflush(stdout);

    int conn = -1;
    while (running && conn < 0) {
        struct pollfd pfd = { .fd = srv, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr > 0 && (pfd.revents & POLLIN))
            conn = accept4(srv, NULL, NULL, SOCK_CLOEXEC);
    }
    close(srv);
    unlink(sock_path);
    if (conn >= 0) {
        while (running) {
            struct te_msg m;
            ssize_t got = 0;
            while (got < (ssize_t)sizeof(m) && running) {
                struct pollfd pfd = { .fd = conn, .events = POLLIN };
                int pr = poll(&pfd, 1, 200);
                if (pr == 0) continue;
                if (pr < 0) { if (errno == EINTR) continue; break; }
                ssize_t n = read(conn, ((char *)&m) + got, sizeof(m) - got);
                if (n <= 0) { running = 0; break; }
                got += n;
            }
            if (!running) break;
            if (m.magic != TE_IPC_MAGIC) { fprintf(stderr, "te_worker: bad magic\n"); break; }
            if (m.type == TE_MSG_SHUTDOWN) break;
            worker_handle_msg(&m);
        }
        close(conn);
    }
    disable_touchpad();
    return 0;
}
