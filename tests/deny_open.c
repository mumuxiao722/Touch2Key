/* Test helper: LD_PRELOAD shim that makes open(path) fail with EACCES.
 * SPDX-License-Identifier: GPL-3.0-only
 * Used to exercise the mode-3 permission-denied branch without changing
 * root-owned /dev/input node permissions.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static int deny_path(const char *path)
{
    const char *deny = getenv("T2K_TEST_DENY_OPEN");
    return deny && *deny && path && strcmp(path, deny) == 0;
}

int open(const char *path, int flags, ...)
{
    static int (*real_open)(const char *, int, ...) = NULL;
    if (!real_open) real_open = dlsym(RTLD_NEXT, "open");
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if (deny_path(path)) {
        errno = EACCES;
        return -1;
    }
    return real_open(path, flags, mode);
}

int open64(const char *path, int flags, ...)
{
    static int (*real_open64)(const char *, int, ...) = NULL;
    if (!real_open64) real_open64 = dlsym(RTLD_NEXT, "open64");
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if (deny_path(path)) {
        errno = EACCES;
        return -1;
    }
    return real_open64(path, flags, mode);
}
