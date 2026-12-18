/* SPDX-License-Identifier: GPL-3.0-only */
#define _GNU_SOURCE
#include "worker.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

struct te_msg t2k_te_msg(uint32_t type)
{
    struct te_msg m;
    memset(&m, 0, sizeof(m));
    m.magic = TE_IPC_MAGIC;
    m.type = type;
    return m;
}

bool t2k_worker_alive(const struct t2k_worker *w)
{
    return w->started && w->pid > 0 && t2k_pid_alive(w->pid);
}

int t2k_worker_start(struct t2k_worker *w, const char *runtime_dir, char *err, size_t errlen)
{
    memset(w, 0, sizeof(*w));
    w->fd = -1;
    w->pid = -1;
    if (runtime_dir && *runtime_dir) {
        snprintf(w->sock_path, sizeof(w->sock_path), "%s/touch2key-te-%d.sock",
                 runtime_dir, (int)getpid());
    } else {
        snprintf(w->sock_path, sizeof(w->sock_path), "/tmp/touch2key-te-%d.sock", (int)getpid());
    }
    unlink(w->sock_path);
    char dir[1400];
    t2k_self_dir(dir, sizeof(dir));
    char worker_path[1500];
    snprintf(worker_path, sizeof(worker_path), "%s/touch2key-te-worker", dir);
    if (access(worker_path, X_OK) != 0) {
        /* fallback to PATH lookup via execvp */
        snprintf(worker_path, sizeof(worker_path), "touch2key-te-worker");
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (err) snprintf(err, errlen, "fork worker failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        t2k_child_setup();
        /* close inherited fds except standard streams */
        for (int fd = 3; fd < 64; fd++) close(fd);
        execlp(worker_path, "touch2key-te-worker", "--socket", w->sock_path, (char *)NULL);
        fprintf(stderr, "touch2key: exec worker %s failed: %s\n", worker_path, strerror(errno));
        _exit(127);
    }
    w->pid = pid;
    w->started = true;

    int sfd = -1;
    for (int i = 0; i < 200; i++) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            if (err) snprintf(err, errlen, "worker exited early (status %d)", st);
            w->started = false;
            unlink(w->sock_path);
            return -1;
        }
        sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (sfd < 0) {
            if (err) snprintf(err, errlen, "socket: %s", strerror(errno));
            break;
        }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        if (strlen(w->sock_path) >= sizeof(addr.sun_path)) {
            close(sfd);
            sfd = -1;
            break;
        }
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", w->sock_path);
        if (connect(sfd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            w->fd = sfd;
            break;
        }
        close(sfd);
        sfd = -1;
        usleep(15000);
    }
    if (w->fd < 0) {
        if (err) snprintf(err, errlen, "worker did not accept IPC connection at %s", w->sock_path);
        t2k_worker_stop(w);
        return -1;
    }
    /* Worker creates its virtual mouse before/around accepting; send fresh config */
    struct te_msg cfg = t2k_te_msg(TE_MSG_CONFIG);
    cfg.rotation = 0;
    cfg.max_x = 32767;
    cfg.max_y = 32767;
    t2k_worker_send(w, &cfg);
    return 0;
}

int t2k_worker_send(struct t2k_worker *w, const struct te_msg *m)
{
    if (!w || w->fd < 0) return -1;
    const char *p = (const char *)m;
    size_t left = sizeof(*m);
    while (left > 0) {
        ssize_t n = send(w->fd, p, left, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += n;
        left -= (size_t)n;
    }
    return 0;
}

int t2k_worker_stop(struct t2k_worker *w)
{
    if (!w->started && w->fd < 0) return 0;
    if (w->fd >= 0) {
        struct te_msg m = t2k_te_msg(TE_MSG_SHUTDOWN);
        (void)t2k_worker_send(w, &m);
        close(w->fd);
        w->fd = -1;
    }
    if (w->pid > 0) {
        int st = 0;
        if (!t2k_wait_pid(w->pid, &st, 500)) {
            kill(w->pid, SIGTERM);
            if (!t2k_wait_pid(w->pid, &st, 500)) {
                kill(w->pid, SIGKILL);
                t2k_wait_pid(w->pid, &st, 500);
            }
        }
        w->pid = -1;
    }
    if (w->sock_path[0]) unlink(w->sock_path);
    w->started = false;
    return 0;
}
