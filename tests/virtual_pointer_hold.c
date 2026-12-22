/* Test helper: hold a wlr virtual pointer open on a named Sway seat.
 * SPDX-License-Identifier: GPL-3.0-only
 * Usage: virtual_pointer_hold [seat-name]
 * Prints VPTR_READY after creating the virtual pointer, then stays alive
 * until SIGTERM/SIGINT.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int s)
{
    (void)s;
    g_stop = 1;
}

struct state {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_seat *seat;
    const char *want_seat;
    struct zwlr_virtual_pointer_manager_v1 *manager;
    struct zwlr_virtual_pointer_v1 *pointer;
    struct wl_seat *found;
    int manager_version;
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
    (void)data; (void)seat; (void)caps;
}
static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)seat;
    struct state *st = data;
    if (!st->want_seat || !*st->want_seat) return;
    if (name && strcmp(name, st->want_seat) == 0)
        st->found = st->seat;
}
static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_caps,
    .name = seat_name,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version)
{
    struct state *st = data;
    if (strcmp(iface, "wl_seat") == 0 && !st->seat) {
        st->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                    version < 4 ? version : 4);
        wl_seat_add_listener(st->seat, &seat_listener, st);
    } else if (strcmp(iface, "zwlr_virtual_pointer_manager_v1") == 0 &&
               !st->manager) {
        st->manager_version = version < 2 ? (int)version : 2;
        st->manager = wl_registry_bind(reg, name,
            &zwlr_virtual_pointer_manager_v1_interface,
            version < 2 ? version : 2);
    }
}
static void reg_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

int main(int argc, char **argv)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);

    struct state st;
    memset(&st, 0, sizeof(st));
    if (argc > 1 && argv[1] && *argv[1] && strcmp(argv[1], "-") != 0)
        st.want_seat = argv[1];
    st.display = wl_display_connect(NULL);
    if (!st.display) {
        fprintf(stderr, "virtual_pointer_hold: cannot connect Wayland\n");
        return 1;
    }
    st.registry = wl_display_get_registry(st.display);
    wl_registry_add_listener(st.registry, &reg_listener, &st);
    if (wl_display_roundtrip(st.display) < 0 ||
        wl_display_roundtrip(st.display) < 0) {
        fprintf(stderr, "virtual_pointer_hold: roundtrip failed\n");
        return 1;
    }
    if (!st.manager) {
        fprintf(stderr, "virtual_pointer_hold: no virtual pointer manager\n");
        return 1;
    }
    struct wl_seat *suggest = st.want_seat ? st.found : NULL;
    if (st.want_seat && !suggest) {
        fprintf(stderr, "virtual_pointer_hold: seat '%s' not found\n",
                st.want_seat);
        return 1;
    }
    st.pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(
        st.manager, suggest);
    wl_display_flush(st.display);
    if (wl_display_roundtrip(st.display) < 0) {
        fprintf(stderr, "virtual_pointer_hold: create roundtrip failed\n");
        return 1;
    }
    printf("VPTR_READY seat=%s\n", st.want_seat ? st.want_seat : "(default)");
    fflush(stdout);

    int wlfd = wl_display_get_fd(st.display);
    bool stdin_open = true;
    char cmdbuf[512];
    size_t cmdlen = 0;
    while (!g_stop) {
        struct pollfd pfds[2];
        pfds[0].fd = wlfd; pfds[0].events = POLLIN; pfds[0].revents = 0;
        pfds[1].fd = STDIN_FILENO;
        pfds[1].events = POLLIN; pfds[1].revents = 0;
        int nfds = stdin_open ? 2 : 1;
        int pr = poll(pfds, nfds, 100);
        if (pr < 0 && errno != EINTR) break;
        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            if (wl_display_dispatch(st.display) < 0) break;
        } else {
            wl_display_dispatch_pending(st.display);
        }
        if (stdin_open && pr > 0 && (pfds[1].revents & (POLLIN | POLLHUP))) {
            char buf[256];
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n <= 0) {
                stdin_open = false;
            } else {
                if (cmdlen + (size_t)n >= sizeof(cmdbuf)) cmdlen = 0;
                memcpy(cmdbuf + cmdlen, buf, (size_t)n);
                cmdlen += (size_t)n;
                cmdbuf[cmdlen] = '\0';
                char *nl;
                while ((nl = strchr(cmdbuf, '\n')) != NULL) {
                    *nl = '\0';
                    char cmd[32];
                    int a = 0, b = 0, c = 0, d = 0;
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    uint32_t t = (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
                    if (st.pointer && sscanf(cmdbuf, "%31s", cmd) == 1) {
                        if (strcmp(cmd, "move") == 0 &&
                            sscanf(cmdbuf, "%*s %d %d", &a, &b) == 2) {
                            zwlr_virtual_pointer_v1_motion(st.pointer, t,
                                wl_fixed_from_double(a), wl_fixed_from_double(b));
                            zwlr_virtual_pointer_v1_frame(st.pointer);
                        } else if (strcmp(cmd, "button") == 0 &&
                                   sscanf(cmdbuf, "%*s %i %d", &a, &b) == 2) {
                            zwlr_virtual_pointer_v1_button(st.pointer, t,
                                (uint32_t)a, (uint32_t)b);
                            zwlr_virtual_pointer_v1_frame(st.pointer);
                        } else if (strcmp(cmd, "abs") == 0 &&
                                   sscanf(cmdbuf, "%*s %d %d %d %d",
                                          &a, &b, &c, &d) == 4 &&
                                   c > 0 && d > 0) {
                            zwlr_virtual_pointer_v1_motion_absolute(
                                st.pointer, t, (uint32_t)a, (uint32_t)b,
                                (uint32_t)c, (uint32_t)d);
                            zwlr_virtual_pointer_v1_frame(st.pointer);
                        }
                        wl_display_flush(st.display);
                    }
                    size_t used = (size_t)(nl - cmdbuf) + 1;
                    memmove(cmdbuf, cmdbuf + used, cmdlen - used);
                    cmdlen -= used;
                    cmdbuf[cmdlen] = '\0';
                }
            }
        }
        wl_display_flush(st.display);
    }
    if (st.pointer) zwlr_virtual_pointer_v1_destroy(st.pointer);
    if (st.manager) zwlr_virtual_pointer_manager_v1_destroy(st.manager);
    if (st.seat) wl_seat_destroy(st.seat);
    if (st.registry) wl_registry_destroy(st.registry);
    if (st.display) wl_display_disconnect(st.display);
    return 0;
}
