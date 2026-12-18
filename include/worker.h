/* TouchpadEmulator worker process management + IPC.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_WORKER_H
#define T2K_WORKER_H

#include <stdbool.h>
#include <sys/types.h>
#include "te_ipc.h"

struct t2k_worker {
    pid_t pid;
    int fd;             /* connected IPC socket, -1 if none */
    char sock_path[160];
    bool started;
};

/* Spawn touch2key-te-worker and connect its Unix socket. Returns 0 on success. */
int t2k_worker_start(struct t2k_worker *w, const char *runtime_dir, char *err, size_t errlen);
/* Send one fixed-size IPC message. Returns 0 on success. */
int t2k_worker_send(struct t2k_worker *w, const struct te_msg *m);
/* Graceful shutdown with timeout, then SIGTERM/SIGKILL fallback; unlinks socket. */
int t2k_worker_stop(struct t2k_worker *w);
bool t2k_worker_alive(const struct t2k_worker *w);
/* Convenience filled message. */
struct te_msg t2k_te_msg(uint32_t type);

#endif
