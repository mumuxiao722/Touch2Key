/* touch2key - Linux Wayland touch layout input system
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_UTIL_H
#define T2K_UTIL_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

uint64_t t2k_mono_ms(void);
uint64_t t2k_mono_us(void);
void t2k_log(const char *level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define T2K_INFO(...) t2k_log("INFO", __VA_ARGS__)
#define T2K_WARN(...) t2k_log("WARN", __VA_ARGS__)
#define T2K_ERR(...)  t2k_log("ERROR", __VA_ARGS__)

/* Read whole file into malloc'd NUL-terminated buffer. Returns NULL on error. */
char *t2k_read_file(const char *path, size_t *out_len, char *err, size_t errlen);

/* Recursively send signal to all descendants of pid (via /proc). */
int t2k_kill_descendants(pid_t pid, int sig);

/* Check whether process exists (not zombie). */
bool t2k_pid_alive(pid_t pid);

/* Wait for pid up to timeout_ms; returns true if exited, stores status. */
bool t2k_wait_pid(pid_t pid, int *status, int timeout_ms);

/* Create a new process group and set PDEATHSIG in a forked child (call in child). */
void t2k_child_setup(void);

/* Strip path dirname / join path. */
void t2k_self_dir(char *buf, size_t buflen);

/* Parse "WxH" resolution; returns 0 on success. */
int t2k_parse_resolution(const char *s, int *w, int *h);

/* True when the current process credentials include the named system group. */
bool t2k_user_in_group(const char *name);
/* True when the current process credentials include the system uinput group. */
bool t2k_user_in_uinput_group(void);
/* Format an open failure, adding a group-membership hint on EACCES/EPERM. */
void t2k_format_group_open_error(char *buf, size_t len, const char *what,
                                 const char *group, int err);
void t2k_format_uinput_open_error(char *buf, size_t len,
                                  const char *what, int err);

#endif
