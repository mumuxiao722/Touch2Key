/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "util.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

uint64_t t2k_mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

uint64_t t2k_mono_ms(void)
{
    return t2k_mono_us() / 1000ull;
}

void t2k_log(const char *level, const char *fmt, ...)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    fprintf(stderr, "[%02ld:%02ld:%02ld.%03ld] [touch2key %s] ",
            (long)(ts.tv_sec % 86400) / 3600,
            (long)((ts.tv_sec % 3600) / 60),
            (long)(ts.tv_sec % 60),
            (long)(ts.tv_nsec / 1000000), level);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

char *t2k_read_file(const char *path, size_t *out_len, char *err, size_t errlen)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err) snprintf(err, errlen, "cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) {
        if (err) snprintf(err, errlen, "fstat %s: %s", path, strerror(errno));
        close(fd);
        return NULL;
    }
    if (st.st_size > 16 * 1024 * 1024) {
        if (err) snprintf(err, errlen, "%s too large", path);
        close(fd);
        return NULL;
    }
    size_t cap = st.st_size > 0 ? (size_t)st.st_size + 1 : 4096;
    char *buf = malloc(cap);
    if (!buf) {
        if (err) snprintf(err, errlen, "out of memory");
        close(fd);
        return NULL;
    }
    size_t used = 0;
    for (;;) {
        if (used + 1 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                close(fd);
                if (err) snprintf(err, errlen, "out of memory");
                return NULL;
            }
            buf = nb;
        }
        ssize_t n = read(fd, buf + used, cap - used - 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (err) snprintf(err, errlen, "read %s: %s", path, strerror(errno));
            free(buf);
            close(fd);
            return NULL;
        }
        if (n == 0) break;
        used += (size_t)n;
    }
    close(fd);
    buf[used] = '\0';
    if (out_len) *out_len = used;
    return buf;
}

/* Collect children of pid from one /proc snapshot, then signal recursively. */
static void kill_desc_rec(pid_t pid, int sig, int depth)
{
    if (depth > 16) return;
    pid_t kids[128];
    int nkids = 0;
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char *end = NULL;
        long v = strtol(de->d_name, &end, 10);
        if (!end || *end || v <= 1) continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%ld/stat", v);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char buf[1024];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        buf[n] = '\0';
        char *rp = strrchr(buf, ')');
        if (!rp) continue;
        char state = 0;
        long ppid = 0;
        if (sscanf(rp + 1, " %c %ld", &state, &ppid) != 2) continue;
        if ((pid_t)ppid == pid && nkids < 128)
            kids[nkids++] = (pid_t)v;
    }
    closedir(d);
    for (int i = 0; i < nkids; i++)
        kill_desc_rec(kids[i], sig, depth + 1);
    for (int i = 0; i < nkids; i++)
        kill(kids[i], sig);
}

int t2k_kill_descendants(pid_t pid, int sig)
{
    if (pid <= 1) return -1;
    kill_desc_rec(pid, sig, 0);
    return 0;
}

bool t2k_pid_alive(pid_t pid)
{
    if (pid <= 0) return false;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    char *rp = strrchr(buf, ')');
    if (!rp) return true;
    char state = '?';
    sscanf(rp + 1, " %c", &state);
    return state != 'Z' && state != 'X';
}

bool t2k_wait_pid(pid_t pid, int *status, int timeout_ms)
{
    if (pid <= 0) return true;
    int elapsed = 0;
    for (;;) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            if (status) *status = st;
            return true;
        }
        if (r < 0 && errno != EINTR) {
            if (status) *status = 0;
            return true;
        }
        if (elapsed >= timeout_ms) return false;
        usleep(20000);
        elapsed += 20;
    }
}

void t2k_child_setup(void)
{
    setpgid(0, 0);
    prctl(PR_SET_PDEATHSIG, SIGTERM);
}

void t2k_self_dir(char *buf, size_t buflen)
{
    char path[4096];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n <= 0) {
        snprintf(buf, buflen, ".");
        return;
    }
    path[n] = '\0';
    char *slash = strrchr(path, '/');
    if (slash) *slash = '\0';
    snprintf(buf, buflen, "%s", path);
}

bool t2k_user_in_group(const char *name)
{
    if (!name || !*name) return false;
    struct group *gr = getgrnam(name);
    if (!gr) return false;
    gid_t want = gr->gr_gid;
    if (getgid() == want || getegid() == want) return true;
    int n = getgroups(0, NULL);
    if (n <= 0) return false;
    gid_t *groups = malloc((size_t)n * sizeof(*groups));
    if (!groups) return false;
    int got = getgroups(n, groups);
    bool found = false;
    for (int i = 0; i < got; i++) {
        if (groups[i] == want) {
            found = true;
            break;
        }
    }
    free(groups);
    return found;
}

bool t2k_user_in_uinput_group(void)
{
    return t2k_user_in_group("uinput");
}

void t2k_format_group_open_error(char *buf, size_t len, const char *what,
                                 const char *group, int err)
{
    if (!buf || len == 0) return;
    const char *reason = err ? strerror(err) : "unknown error";
    if ((err == EACCES || err == EPERM) && group && !t2k_user_in_group(group))
        snprintf(buf, len,
                 "%s: %s (current user is not in the '%s' group; run 'sudo usermod -aG %s $USER' and log in again)",
                 what, reason, group, group);
    else
        snprintf(buf, len, "%s: %s", what, reason);
}

void t2k_format_uinput_open_error(char *buf, size_t len,
                                  const char *what, int err)
{
    t2k_format_group_open_error(buf, len, what, "uinput", err);
}

int t2k_parse_resolution(const char *s, int *w, int *h)
{
    if (!s) return -1;
    char *end = NULL;
    long a = strtol(s, &end, 10);
    if (!end || (*end != 'x' && *end != 'X')) return -1;
    char *end2 = NULL;
    long b = strtol(end + 1, &end2, 10);
    if (!end2 || *end2 || a < 160 || b < 120 || a > 8192 || b > 8192) return -1;
    *w = (int)a;
    *h = (int)b;
    return 0;
}
