/* SPDX-License-Identifier: GPL-3.0-only */
/* Minimal sd-login test double for the isolated Sway subprocess only. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>
#include <stdio.h>

struct sd_login_monitor { int fd; };

int sd_pid_get_session(pid_t pid, char **id)
{
    const char *expected = getenv("T2K_TEST_SWAY_PID");
    if (!expected || pid != atoi(expected)) return -1;
    *id = strdup("c42");
    return *id ? 0 : -1;
}

int sd_session_is_active(const char *id)
{
    if (strcmp(id, "c42")) return -1;
    FILE *fp = fopen(getenv("T2K_TEST_SESSION_STATE"), "r");
    if (!fp) return -1;
    int ch = fgetc(fp);
    fclose(fp);
    return ch == '1';
}

int sd_login_monitor_new(const char *category, struct sd_login_monitor **out)
{
    if (strcmp(category, "session")) return -1;
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) return -1;
    if (inotify_add_watch(fd, getenv("T2K_TEST_SESSION_STATE"), IN_CLOSE_WRITE) < 0 ||
        !(*out = malloc(sizeof(**out)))) {
        close(fd);
        return -1;
    }
    (*out)->fd = fd;
    return 0;
}

int sd_login_monitor_get_fd(struct sd_login_monitor *m) { return m->fd; }

int sd_login_monitor_flush(struct sd_login_monitor *m)
{
    char buf[4096];
    while (read(m->fd, buf, sizeof(buf)) > 0) {}
    return 0;
}

struct sd_login_monitor *sd_login_monitor_unref(struct sd_login_monitor *m)
{
    close(m->fd);
    free(m);
    return NULL;
}
